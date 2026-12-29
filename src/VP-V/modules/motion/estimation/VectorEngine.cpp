// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>
#include "VectorEngine.h"

#include <DebugLog.h>
#include <VP-V/modules/control/diagnostics/DiagnosticHistory.h>
#include <VP-V/modules/motion/consumers/DejudderPolicy.h>
#include <libplacebo/d3d11.h>
#include <VP-V/modules/motion/estimation/LaneAheadPolicy.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/OnDemandIssue.h>
#include <VP-V/modules/motion/estimation/MotionRecordPublish.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>
#include <VP-V/modules/input/source_analysis/P1AcquireSource.h>
#include <VP-V/modules/input/source_analysis/lane/P1CpuFill.h>
#include <VP-V/modules/input/source_analysis/lane/P1GpuFill.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/motion/estimation/VectorEngineFallbackSync.h>
#include <VP-V/modules/motion/estimation/scene_camera/CardCameraRunner.h>
#include <VP-V/core/AnalysisLane.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/core/ProductCatalog.h>
#include <VP-V/core/VramUsers.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace VpMotion
{
	namespace
	{
		// W2-C1: a validity epoch that moved this recently is a resync window (vectors invalid until the next pair); a time constant
		// of a recovery, not a rate.
		constexpr ULONGLONG kResyncWindowMs = 1000;

		std::mutex g_sustainRateMutex;
		int g_unmeasuredSustainEngines = 0;

		std::mutex g_p1MissDiagMutex;
		std::map<const void*, std::string> g_p1MissDiagByHost;
		void NoteLastP1AcquireMiss(const void* host, uint64_t seq, VpSkeleton::AcquireCause cause, const std::string& detail)
		{
			if (!host)
				return;
			std::string msg = std::string(VpSkeleton::Token(cause)) + "@" + std::to_string(seq);
			if (!detail.empty())
				msg += "(" + detail + ")";
			std::lock_guard<std::mutex> lock(g_p1MissDiagMutex);
			g_p1MissDiagByHost[host] = std::move(msg);
		}
		std::string ReadLastP1AcquireMiss(const void* host)
		{
			if (!host)
				return std::string();
			std::lock_guard<std::mutex> lock(g_p1MissDiagMutex);
			const auto it = g_p1MissDiagByHost.find(host);
			return it != g_p1MissDiagByHost.end() ? it->second : std::string();
		}
		void EraseLastP1AcquireMiss(const void* host)
		{
			if (!host)
				return;
			std::lock_guard<std::mutex> lock(g_p1MissDiagMutex);
			g_p1MissDiagByHost.erase(host);
		}

		// GEM-112 (VE-LIFECYCLE): race-free snapshot of a producer's liveness against HandleEngineFailureLocked (which
		// mutates `running` and `recovery` under the producer's mutex): reading Running() -> GetHealth() (locks mutex) ->
		// re-reading Running() guarantees neither running->recovering nor recovering->running tears into (!running && !recovering).
		struct ProducerSnapshot
		{
			bool exists = false;
			bool running = false;
			bool recovering = false;
			bool dead = false;       // exists && !running && !recovering (e.g. async CreateDevice failure)
			bool hasError = false;   // exists && dead && !Error().empty()
		};

		ProducerSnapshot SnapshotProducer(const std::shared_ptr<MotionAhead::Producer>& producer, bool readError = false)
		{
			ProducerSnapshot s;
			if (!producer)
				return s;
			s.exists = true;
			s.running = producer->Running();
			s.recovering = producer->GetHealth().recovering;
			if (!s.running && !s.recovering)
				s.running = producer->Running();
			s.dead = !s.running && !s.recovering;
			if (readError && s.dead)
				s.hasError = !producer->Error().empty();
			return s;
		}

		// W2-C1: the producer part of the engine facts (as PlanProducer leaves it), then the state. Render thread.
		void RefreshEngineStatus(VectorEngine& e, ULONGLONG nowMs)
		{
			VectorDemand::EngineFacts& f = e.motionEngineFacts;
			f.opticalFlow = e.motionOpticalFlow;
			f.lowLatency = e.motionLowLatency;
			f.lowLatencyNoVectors = e.motionLowLatencyNoVectors;
			f.latencyMode = e.motionLatencyMode;
			const ProducerSnapshot producerSnap = SnapshotProducer(e.motionProducer);
			f.producerRunning = producerSnap.running;
			f.producerRecovering = producerSnap.recovering;
			f.nvofStartError = e.motionProducerStartFailed || producerSnap.dead;   // sync start failure, or a live dead non-recovering producer (GEM-112)
			f.producerNotRunning = producerSnap.dead;                              // GEM-112: non-zero reason bit while a dead producer object is held
			f.vramRelease = e.motionVramRelease;
			const uint64_t epoch = e.motionValidity.Epoch();
			if (e.motionStatusEpoch == 0)
				e.motionStatusEpoch = epoch;   // the first refresh seeds the epoch (MotionValidity::kInitialEpoch): no resync window
			else if (epoch != e.motionStatusEpoch)
			{
				e.motionStatusEpoch = epoch;
				e.motionStatusEpochAtMs = nowMs;
			}
			f.resyncWindow = e.motionStatusEpochAtMs != 0 && nowMs - e.motionStatusEpochAtMs < kResyncWindowMs;
			e.motionEngineStatus = VectorDemand::DeriveEngineStatus(f);
			if (e.motionCameraGated)
				e.motionEngineStatus.affected |= 1u << static_cast<int>(VectorDemand::Consumer::CameraFit);
			if (e.motionCameraGated && e.motionEngineStatus.reasons == 0)
			{
				// A gated camera fit alone must not leave a blank reason (an empty "motion engine off: ;" entry): name the gate's cause.
				const auto r = e.motionOpticalFlow ? VectorDemand::MotionEngineReason::NvofUnavailable : VectorDemand::MotionEngineReason::OpticalFlowOff;
				e.motionEngineStatus.reasons = 1u << static_cast<int>(r);
				e.motionEngineStatus.reason = r;
			}
		}
	}

	// B-prereq (a): the P2 CPU form's reader. Any thread: the slot has its own mutex and the validity counts are atomics.
	bool VectorEngine::P2RecordEndingAt(uint64_t to, P2PairRecord& out, std::string& why) const
	{
		const P2View view = P2();
		if (!view.Bound())
		{
			why = "p2 cpu form: no pair store";
			return false;
		}
		uint64_t from = 0, pairGeneration = 0, computeEpoch = 0;
		const MotionAhead::FlowPtr flow = view.FindTo(to, from, pairGeneration, computeEpoch);
		if (!flow)
		{
			why = "p2 cpu form: no pair ahead for frame " + std::to_string(to) + " (generation " + std::to_string(view.Generation()) + ")";
			return false;
		}
		// C2a-F 2: the slot keeps a pair computed before a resync / seek / queue reset / format change until the producer's
		// asynchronous re-key; never serve its global.
		if (!motionValidity.PairGenerationCurrent(pairGeneration))
		{
			why = "p2 cpu form: pair from generation " + std::to_string(pairGeneration) + " (current "
				+ std::to_string(motionValidity.StreamGeneration()) + ")";
			return false;
		}
		// MOA-4 / RA1-M3: a setting / source / mix / re-base move since the pair's compute start (or an unstamped pair) refuses it too.
		if (!motionValidity.PairEpochCurrent(computeEpoch))
		{
			why = computeEpoch == 0
				? "p2 cpu form: pair for frame " + std::to_string(to) + " has no compute epoch (unstamped)"
				: "p2 cpu form: pair for frame " + std::to_string(to) + " computed before a motion setting / source change";
			return false;
		}
		// GF-P4 S7 (b): the vector-validity rule for a P2 CPU reader (camera / C8-10). An adjacent pair is asked the one stamp form
		// (PairValidAt: stamps across (from, to] and the confirmed-cut veto, counted there). A gap pair (from + 1 < to) is refused when
		// any frame in (from, to] is a CONFIRMED cut (PairValidAt alone would refuse every gap pair: it requires adjacency).
		if (from >= to)
		{
			why = "p2 cpu form: pair " + std::to_string(from) + " -> " + std::to_string(to) + " is not a forward pair";
			return false;
		}
		if (from + 1u == to)
		{
			if (!motionValidity.PairValidAt(from, to))
			{
				why = "p2 cpu form: pair " + std::to_string(from) + " -> " + std::to_string(to) + " refused (stamps or confirmed cut)";
				return false;
			}
		}
		else
		{
			for (uint64_t seq = from + 1u; seq <= to; ++seq)
				if (motionValidity.IsConfirmedCut(seq))
				{
					motionValidity.NoteConfirmedCutRefusal();   // GF-P4 S-2: counted as PairValidAt counts an adjacent refusal
					why = "p2 cpu form: gap pair " + std::to_string(from) + " -> " + std::to_string(to) + " crosses a confirmed cut at "
						+ std::to_string(seq);
					return false;
				}
		}
		out = MakeP2PairRecord(from, to, pairGeneration, flow->global, flow->second, flow->globalSet, flow->globalGeneral);
		return true;
	}

	VectorDemand::MotionEngineWork VectorEngine::Work() const
	{
		VectorDemand::MotionEngineWork w = motionEngineWork;
		const std::shared_ptr<MotionAhead::Producer> producer = LoopProducer();
		w.producerPairs = motionEnginePairsBase + (producer ? producer->GetStats().pairs : 0ull);
		return w;
	}

	// docs/VP-nvof-ahead.md (owner 2026-10-16): the optical-flow depth for this frame - the configured
	// depth, off in low latency or without the engine, never more than the frames queued. Logged when
	// it changes (the matcher covers the rest). The expressions are the renderer's old inline block
	// (LibplaceboVideoRenderer::RenderLocked at cda5794e), decided by ProducerPlan.
	void VectorEngine::PlanProducer(const ProducerInputs& in)
	{
		// The producer runs while the de-judder does, with optical flow on, outside low latency and with a
		// depth set; it stops otherwise (the matcher covers all).
		laneDejudderPresent_ = in.dejudderPresent;   // CFA-3B: the slot's matcher facts (MatcherRunsForSlot)
		laneDejudderAcquiring_ = in.dejudderEstimating || in.dejudderCanEngage || in.tdNeedsForwardVectors;
		ProducerPlan::LifecycleInput life;
		life.lowLatency = in.lowLatency->load(std::memory_order_acquire);
		life.opticalFlow = in.opticalFlow;
		life.motionAheadFrames = in.motionAheadFrames;
		motionAheadSetting = in.motionAheadFrames;   // SK-MV: kept for the no-pair cause
		motionSourcePeriodMs = (in.sourceHz > 0.0 && std::isfinite(in.sourceHz)) ? 1000.0 / in.sourceHz : 0.0;   // MOA-8
		// Owner 2026-10-16: the producer stays alive once wanted (starting it again would cost a device on
		// every queue refill); with no frames queued ahead it gets no frames, so it computes nothing it
		// could not use - the startup fill and an emptied queue alike.
		// Vector engine on demand: also while a consumer of vectors is served (forward; the backward pairs are retired).
		life.vectorProducer = vectorDemand.producer;
		life.vectorLowLatencyAllowed = vectorDemand.lowLatencyAllowed;
		motionLowLatencyNoVectors = life.lowLatency && !vectorDemand.lowLatencyAllowed;
		motionOpticalFlow = in.opticalFlow;
		motionLowLatency = life.lowLatency;
		life.dejudderPresent = in.dejudderPresent;
		life.vectorDemandEnabled = in.vectorDemand;   // MOA-9
		const ProducerSnapshot producerSnap = SnapshotProducer(motionProducer, /*readError=*/true);
		life.producerExists = producerSnap.exists;
		life.producerRunning = producerSnap.running;
		life.producerRecovering = producerSnap.recovering;
		life.producerHasError = producerSnap.hasError;
		life.startFailedLatched = motionProducerStartFailed;
		const ULONGLONG nowMs = GetTickCount64();
		// W2-C1: a failed start is retried on the recovery back-off (5 s, then 60 s), not every frame and not only on a settings change.
		life.retryDue = motionProducerStartFailed && motionProducerStartRetry.Recovering() && nowMs >= motionProducerStartRetry.RetryAtMs();
		// ... and a latch cleared by an unwanted frame does not skip the back-off (a want flip never restarts it early).
		life.backoffActive = motionProducerStartRetry.Recovering() && nowMs < motionProducerStartRetry.RetryAtMs();
		const bool startFailureInjected = !producerStartFailureForTesting_.empty();   // C1-4 test seam: empty in the product
		life.gpuAvailable = in.gpu != nullptr || startFailureInjected;
		// W2-C5b: the setting the renderer noted this frame (ResolveMotionEngine; cold start and Apply alike), else the inputs'
		// (tests), published for the walk's stage. `on` only (auto starts nothing), and in low latency only with a queue ahead
		// (competitive stays motion-free).
		const OnDemand::Setting onDemand = hostOnDemandKnown_ ? hostOnDemand_ : in.onDemand;
		SetOnDemandSetting(onDemand);
		const VpSkeleton::Admission::LatencyMode effLatencyMode =
			(in.hasLatencyMode || in.latencyMode != VpSkeleton::Admission::LatencyMode::Standard || !hostLatencyModeKnown_)
			? in.latencyMode
			: (!life.lowLatency && hostLatencyMode_ == VpSkeleton::Admission::LatencyMode::Competitive
				? VpSkeleton::Admission::LatencyMode::Standard
				: hostLatencyMode_);
		motionLatencyMode = effLatencyMode;
		SetLatencyMode(effLatencyMode);
		life.queueAheadCapacity = queueAheadCapacity.load(std::memory_order_acquire);
		life.onDemandWanted = OnDemand::Wanted(onDemand, life.lowLatency, life.queueAheadCapacity, effLatencyMode);
		const ProducerPlan::LifecycleOutput act = ProducerPlan::Lifecycle(life);
		if (act.action == ProducerPlan::Action::Start)
		{
			pl_d3d11 d3d = startFailureInjected ? nullptr : pl_d3d11_get(in.gpu);
			auto producer = std::make_unique<MotionAhead::Producer>();
			// The slow (best) preset: off the render path, and on the 7 real clips the seed with it removed
			// 41.9% of the judder vs the matcher's 41.3% (damage 0.35 vs 0.40; medium 41.2%, 0.37). The
			// render-time fallback keeps the matcher's preset (medium).
			const NvOpticalFlow::Preset preset = NvOpticalFlow::Preset::Slow;
			producer->SetSlot(p2Slot);   // SK-MV: the producer publishes P2 into the engine's slot (it owns no store)
			producer->SetSceneCameraLumaWanted(sceneCameraLumaWanted_.load(std::memory_order_acquire));
			// B6 M-2 / HIGH-3: capture the compute-start Indicator stamp BEFORE pair estimation begins.
			{
				const void* stampHost = host_;
				producer->SetComputeEpochSource([this]() { return motionValidity.Epoch(); });   // MOA-4: the epoch at compute start
				producer->SetComputeStampSource([this, stampHost](uint64_t toSeq, VpIndicator::Stamp& out) {
					if (motionValidity.StampAt(toSeq, out))
						return true;
					if (stampHost) {
						if (Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand()) {
							const VpSkeleton::LaneLease lease = demand->LeaseFor(stampHost, VpSkeleton::kP2VectorPair);
							if (lease.indicator && !lease.indicator->HandedOver()) {
								out = lease.indicator->StampOf(toSeq);
								return !lease.indicator->HandedOver();
							}
						}
					}
					return false;
				});
			}
			// L-B4 (a) + D3 / FIX3-D6: the producer reads its engine luma from the skeleton's P1 (Acquire CPU form from its thread),
			// never recomputes it. When analysis_lane is OFF, NoteP1CpuDemand + OfferP1CpuSource serve P1 through the no-lane
			// CPU owner fill on the producer's own thread (zero render-thread wait; skipped when LaneBound()).
			// Standalone VectorEngine (host_ == nullptr) has no skeleton host/memo, so leave p1Source unbound.
			if (host_ != nullptr)
			{
				Vpv::FrameAnalysis::NoteP1CpuDemand(host_, true);
				const void* memoHost = host_;
				producer->SetP1Source(std::make_shared<VpFrameAnalysis::P1AcquireSource>(
					[memoHost](uint64_t seq) {
						const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::MemoForHost(memoHost, seq);
						if (fm.Valid())
						{
							const VpSkeleton::AcquireResult r = fm.memo->Acquire(VpSkeleton::kP1HalfLuma, seq, VpSkeleton::AcquireForm::Cpu);
							if (!r.Ok())
								NoteLastP1AcquireMiss(memoHost, seq, r.cause, fm.memo->LastCause(VpSkeleton::kP1HalfLuma));
							return r;
						}
						VpSkeleton::AcquireResult r;
						r.cause = VpSkeleton::AcquireCause::FrameReleased;
						return r;
					},
					VpFrameAnalysis::P1AcquireSource::kExactP1TapMsbShift,
					[memoHost](uint64_t seq, const VpvAnalysisLumaSource& src) {
						Vpv::FrameAnalysis::OfferP1CpuSource(memoHost, seq, src);
					}));
			}
			if (!startFailureInjected && d3d && d3d->device && producer->Start(d3d->device, preset))
			{
				motionProducerStartError.clear();
				motionProducerStartFailed = false;
				motionProducerStopLogged = false;
				if (motionProducerStartRetry.Recovering())
					motionProducerStartRetry.OnRestarted(nowMs);
				++motionEngineWork.producerStarts;
				if (motionProducer)
					DetachLongPairExecutor();
				motionProducerGeneration_ = NextGenerationToken();
				const std::shared_ptr<MotionAhead::Producer> startedProducer(std::move(producer));
				PublishProducer(startedProducer);   // hardening: atomic publish (HOOKS.md section 2)
				// Part D1 (DESIGN-4K-FEED.md section A): attach MotionFeed to the started producer and subscribe to P1 published.
				if (host_ != nullptr)
					EnsureMotionFeed()->Attach(host_, startedProducer);
			}
			else
			{
				if (host_ != nullptr)
					Vpv::FrameAnalysis::NoteP1CpuDemand(host_, false);
				const std::string startError = startFailureInjected ? producerStartFailureForTesting_ :
					producer->Error().empty() ? std::string("no render device") : producer->Error();
				// W2-C1 (lead 2026-11-11): logged once per failure episode (and when the reason changes), not at every retry.
				const bool logIt = !motionProducerStartFailed || startError != motionProducerStartError;
				motionProducerStartFailed = true;
				motionProducerStartError = startError;   // SK-MV: the real reason, shown
				const uint64_t retryMs = motionProducerStartRetry.OnStopped(nowMs);
				if (logIt)
					DebugLog::Log("Motion ahead: the producer did not start (%s); the de-judder takes the block searches (no optical-flow pair); retried in %llu s",
					startError.c_str(), static_cast<unsigned long long>(retryMs / 1000));
			}
		}
		else if (act.action == ProducerPlan::Action::Stop)
		{
			// Owner: the producer stays alive once wanted - kept while the settings still want it (a resync
			// or format change can take longer than any timer); stopped when they change.
			// GEM-112 (VE-LIFECYCLE): when act.latchStartFailed is true, an async start failure left a dead
			// non-recovering producer alive: capture its error, stop/release it, latch start failure + error, and back off.
			const std::string deadError = act.latchStartFailed
				? (motionProducer->Error().empty() ? std::string("producer stopped before running") : motionProducer->Error())
				: std::string();
			// Part D1 exact shutdown order: 1. unsubscribe-and-wait, 2. close feed & release buffers, 3. stop producer.
			if (const std::shared_ptr<MotionAhead::MotionFeed> feed = std::atomic_load(&motionFeed_))
			{
				feed->DetachSignal();
				feed->Close();
			}
			DetachLongPairExecutor();
			motionProducer->SetComputeEpochSource(nullptr);
			motionProducer->SetComputeStampSource(nullptr);   // B6 M-2: detach raw `this` before Stop / release
			motionProducer->Stop();
			motionEnginePairsBase += motionProducer->GetStats().pairs;   // L1-6: read post-Stop() once all workers are joined
			motionProducerGeneration_ = NextGenerationToken();
			PublishProducer(nullptr);   // hardening: a loop copy keeps the stopped producer alive until its use ends
			NoteFlowSourceSize(0, 0, 0, 0);   // GEM-110 (VE-SCALE): never carry a stopped session's raster / target size into a new stream
			Vpv::FrameAnalysis::NoteP1CpuDemand(host_, false);
			if (act.latchStartFailed)
			{
				const bool logIt = !motionProducerStartFailed || deadError != motionProducerStartError;
				motionProducerStartFailed = true;
				motionProducerStartError = deadError;
				motionProducerStopLogged = false;
				const uint64_t retryMs = motionProducerStartRetry.OnStopped(nowMs);
				if (logIt)
					DebugLog::Log("Motion ahead: the producer did not start (%s); the de-judder takes the block searches (no optical-flow pair); retried in %llu s",
						deadError.c_str(), static_cast<unsigned long long>(retryMs / 1000));
			}
		}
		// Audit 2026-10-16: a failure is retried once the producer is wanted again (optical flow off and on,
		// low latency and back), and the look-ahead re-engages only after the refill - never on a stale
		// engagement.
		if (act.clearStartFailed)
		{
			motionProducerStartFailed = false;   // W2-C1: the back-off (motionProducerStartRetry) is kept: it ends only on a start
			motionProducerStopLogged = false;
		}
		if (act.disengage)
			motionAheadEngaged = false;
		if (motionProducer && motionProducer->Running())
			motionProducerStopLogged = false;   // W2-C1: running again (its own restart): a later stop is logged again
		else if (motionProducer && !motionProducerStopLogged)
		{
			motionProducerStopLogged = true;
			DebugLog::Log("Motion ahead: the producer stopped (%s); the de-judder estimates at render time",
				motionProducer->Error().c_str());
		}
		// SK-MV: the runtime one-engine guard (NvOpticalFlow.h Sessions): a second Engine session on a GPU is logged (a bug, never silent).
		const unsigned long long nvofViolations = NvOpticalFlow::Sessions::Violations();
		if (nvofViolations != nvofViolationsSeen)
		{
			nvofViolationsSeen = nvofViolations;
			DebugLog::Log("NVOF guard: a second NvOpticalFlow::Engine session was opened on one GPU (%llu in total)"
				" - the vector engine's producer is the only one allowed",
				nvofViolations);
		}
		// SK-MV: the standing cost is visible. While the de-judder keeps the engine warm (it is a consumer by the estimating reasons or
		// the standing demand) the producer's pairs per second and ms per pair are a status line, every 5 s, and the accessor for Ctrl+I.
		{
			const bool standing = motionProducer && motionProducer->Running() && (in.dejudderEstimating || in.dejudderCanEngage) && in.dejudderPresent;
			const auto nowSteady = std::chrono::steady_clock::now();
			if (in.dejudderCanEngage)
				motionStandingHookSeen = true;
			if (!standing)
			{
				// Without the host's hook line (one line, the P5b Z3 turn) the standing demand cannot cover the reasons that precede Active
				// (UnknownRates, PlaneFormat); the engine is warm only for Active / NoNextFrame / NextFrameDiffers. Said, never silent.
				const bool waiting = !motionStandingHookSeen && in.dejudderPresent && in.opticalFlow && motionProducer &&
					motionProducer->Running();
				const std::string line = waiting ?
					"motion engine standing: waiting for host hook (P5b Z3 turn); warm for Active / NoNextFrame / NextFrameDiffers only" :
					std::string();
				if (line != motionStandingLine)
				{
					motionStandingLine = line;
					if (!line.empty())
						DebugLog::Log("%s", line.c_str());
				}
				motionStandingAt = nowSteady;
			}
			// the first figure after 1 s, then every 5 s
			else if (motionStandingAt.time_since_epoch().count() == 0 ||
				nowSteady - motionStandingAt >= std::chrono::seconds(motionStandingLine.empty() ? 1 : 5))
			{
				const MotionAhead::Producer::Stats ps = motionProducer->GetStats();
				if (motionStandingAt.time_since_epoch().count() != 0 && ps.pairs >= motionStandingPairs)
				{
					const double seconds = std::chrono::duration<double>(nowSteady - motionStandingAt).count();
					const unsigned long long pairs = ps.pairs - motionStandingPairs;
					const double sum = ps.pairMsSum - motionStandingMsSum;
					char line[160];
					std::snprintf(line, sizeof(line), "motion engine standing for de-judder: %.1f pairs/s, %.2f ms/pair", seconds > 0.0 ? pairs / seconds : 0.0,
						pairs ? sum / static_cast<double>(pairs) : 0.0);
					if (motionStandingLine != line)
						DebugLog::Log("%s", line);
					motionStandingLine = line;
				}
				motionStandingAt = nowSteady;
				motionStandingPairs = ps.pairs;
				motionStandingMsSum = ps.pairMsSum;
			}
		}
		// Frames are submitted only while a motion estimate runs for this source (the de-judder or the
		// interpolator); otherwise the producer stays alive, idle. Fixed-constant batch B3 2026-10-18
		// (general_rate_fixes): the depth as a time with a frame floor.
		ProducerPlan::DepthInput depth;
		depth.lowLatency = life.lowLatency;
		depth.opticalFlow = in.opticalFlow;
		depth.motionAheadFrames = in.motionAheadFrames;
		depth.generalRateFixes = in.generalRateFixes;
		depth.sourceHz = in.sourceHz;
		depth.vectorLowLatencyAllowed = vectorDemand.lowLatencyAllowed;
		depth.vectorProducer = vectorDemand.producer;
		depth.vectorDemandEnabled = in.vectorDemand;   // MOA-9
		depth.dejudderEstimating = in.dejudderEstimating;
		// SK-MV: the standing demand while the de-judder is enabled AND eligible (DejudderPolicy::CanEngage). The estimating reasons
		// (Active / NoNextFrame / NextFrameDiffers) are already a consumer through dejudderEstimating; this widens it to the reasons
		// that become Active at a transient (UnknownRates, PlaneFormat) once the host sets dejudderCanEngage. An idle matcher kept loaded
		// for hiccup repair (Off / IneligibleCadence / VideoRateMaskOnly) is NOT standing: the idle engine is not run.
		depth.dejudderStanding = in.dejudderPresent && in.opticalFlow && in.dejudderCanEngage;
		depth.producerRunning = motionProducer && motionProducer->Running();
		depth.queuedFutureFrames = in.queuedFutureFrames->load(std::memory_order_acquire);
		const ProducerPlan::DepthOutput plan = ProducerPlan::Depth(depth);
		if (motionProducer && motionProducer->Running())
		{
			// MOA-2: the ahead branch declares the LEAD the walk really takes (MotionAhead::LeadFor, B1: every queued frame, at most
			// kMaxLead), not the configured depth, so P1 is planned ahead for every frame the walk consumes. The on-demand branch is unchanged.
			const int rawDemand = plan.ahead.configured > 0
				? MotionAhead::LeadFor(plan.ahead.depth, depth.queuedFutureFrames)
				: (life.onDemandWanted ? VpMotion::kOnDemandMaxLookAhead : 0);
			if (rawDemand > 0)
				// VPV-FALLBACK motion_lookahead_capped: P1 ahead lead cap reported via FallbackCatalog::MotionLookaheadCapped
				SyncP1AheadDemand(static_cast<uint8_t>((std::min)(MotionAhead::kMaxLead, rawDemand)));
			else
				ClearP1AheadDemand();
		}
		else
		{
			ClearP1AheadDemand();
		}
		const MotionAhead::Decision& ahead = plan.ahead;
		motionAheadDepth.store(plan.storedDepth, std::memory_order_release);
		motionAheadConfigured.store(plan.storedConfigured, std::memory_order_release);
		if (motionProducer)   // fixed-constant batch B3/B4 2026-10-18; Slice 16 D1 measured period hand-over
		{
			motionProducer->SetDepth(ahead.configured);
			motionProducer->SetGeneralRates(in.generalRateFixes);
			const double measuredPeriodMs = (in.sourceHz > 0.0 && std::isfinite(in.sourceHz)) ? (1000.0 / in.sourceHz) : 0.0;
			motionProducer->SetSourcePeriodMs(measuredPeriodMs);
		}
		if (plan.disengage)
			motionAheadEngaged = false;   // no frames collected below: no stale engagement (audit 2026-10-16)
		char text[200];
		std::snprintf(text, sizeof(text), "Motion ahead: configured %d, queued ahead %d, depth %d, lead %d (%s)",
			ahead.configured, (std::min)(ahead.available, 99), ahead.depth, MotionAhead::LeadFor(ahead.depth, static_cast<size_t>((std::max)(0, ahead.available))),
			MotionAhead::Describe(ahead.reason));
		// Log the reason and depth, not every change of the queued count.
		char key[96];
		std::snprintf(key, sizeof(key), "%d|%d|%d", ahead.configured, ahead.depth, static_cast<int>(ahead.reason));
		// The queue level swings around the depth as frames arrive and are shown: an Active / ShallowQueue
		// flip is logged at most every 5 s (audit 2026-10-16: up to once per frame).
		const bool levelOnly = ahead.reason == MotionAhead::Reason::Active || ahead.reason == MotionAhead::Reason::ShallowQueue;
		const auto now = std::chrono::steady_clock::now();
		// refs/109 F1 / D3 #2: gate QuerySustainFrames on active vector demand (and non-Original pathway) so
		// "motion sustain thresholds" never false-fires when Motion is OFF or idle.
		const bool originalNow = host_ != nullptr && Vpv::Hub::ExtensionHub::Instance().OriginalPathway(host_);
		if (!in.vectorDemand || originalNow)
		{
			ReleaseSustainRateFallback();
			motionLeadCap.Note(0, 0, MotionAhead::SustainFramesUnreported(MotionAhead::kLeadCapReferenceFrames, motionSourcePeriodMs));
		}
		else
		{
			const bool leadCapActive = ahead.depth > 0 || motionLeadCap.atCeiling.sustained || motionLeadCap.shortOfDepth.sustained ||
				motionLeadCap.atCeiling.boundRun > 0 || motionLeadCap.shortOfDepth.boundRun > 0;
			if (leadCapActive)
			{
				motionLeadCap.Note(ahead.depth, static_cast<size_t>((std::max)(0, ahead.available)),
					QuerySustainFrames(MotionAhead::kLeadCapReferenceFrames, motionSourcePeriodMs));
			}
			else
			{
				motionLeadCap.Note(0, 0, MotionAhead::SustainFramesUnreported(MotionAhead::kLeadCapReferenceFrames, motionSourcePeriodMs));
				if (!motionProducer || !motionProducer->Running())
					ReleaseSustainRateFallback();
			}
		}
		if (motionAheadLogged != key && (!levelOnly || now - motionAheadLoggedAt >= std::chrono::seconds(5)))
		{
			motionAheadLogged = key;
			motionAheadLoggedAt = now;
			DebugLog::Log("%s", text);
		}
		RefreshEngineStatus(*this, nowMs);   // W2-C1: the published state is same-frame (VectorEngineState.h, the one-frame lag)
	}

	// ---- P5a-4 -------------------------------------------------------------------------------------------------
	void VectorEngine::UpdateVectorEngine(const VectorDemand::Input& input, const UpdateFacts& facts, IVectorEngineHost& host)
	{
		const int cameraFit = static_cast<int>(VectorDemand::Consumer::CameraFit);
		const ULONGLONG now = GetTickCount64();
		// W2-C1: the camera fit reads only the optical-flow seed (SeedFieldOf): with optical flow off, or while the producer's
		// failed start waits for its back-off, the matcher alone would give it nothing, so its want is not registered (its own
		// "camera fit needs the optical-flow seed" status shows; the "motion engine" entry names it).
		const bool cameraWanted = !facts.disableLegacyCameraStream &&
			(cameraFitWanted_.load(std::memory_order_acquire) || input.wants[cameraFit]);
		motionOpticalFlow = facts.opticalFlow;   // this frame's setting (PlanProducer refreshes it too)
		sceneCameraLumaWanted_.store(facts.sceneCameraModel, std::memory_order_release);
		hostLatencyMode_ = input.latencyMode;
		hostLatencyModeKnown_ = true;
		motionLatencyMode = input.latencyMode;
		SetLatencyMode(input.latencyMode);
		const bool cameraGatedBase = cameraWanted && (!motionOpticalFlow ||
			(motionProducerStartRetry.Recovering() && now < motionProducerStartRetry.RetryAtMs()));
		motionCameraGated = cameraGatedBase;
		// Audit-2 NIT 3: a gated camera fit (no optical flow / producer recovering) does not consume the stream, so the hints state
		// shown as "camera fit active" is cameraWanted && !motionCameraGated, exactly what the stream now serves.
		// Camfix R1 + audit MUST 1: one shared pair stream, so one hints state for ALL consumers: while the camera fit wants the
		// stream its setting (default off) governs every pair, otherwise the everyday setting (default on). The entry is built from
		// the producer's HintsInForce (the state HintsApply uses), so Ctrl+I shows the real state and why; synced on change only.
		{
			const std::shared_ptr<MotionAhead::Producer> producer = LoopProducer();
			// P-NVOF-SPLIT (owner decision 2026-12-05, supersedes the OD-15 one-shared-stream ruling): the camera fit's pairs run in their
			// own unhinted optical-flow session; every other consumer stays on the shared (everyday-hints) stream whether the camera is on or
			// not. The producer keeps consuming while its session is failed (a retry only on a false -> true change, never per frame): the
			// failure gates the camera fit here, visibly, and the shared stream is untouched.
			if (producer)
			{
				producer->SetSceneCameraLumaWanted(facts.sceneCameraModel);
				producer->SetCameraConsumes(cameraWanted && !cameraGatedBase);
			}
			const MotionAhead::Producer::HintsState hs = producer ? producer->HintsShown() : MotionAhead::Producer::HintsState();
			const bool sessionUnavailable = producer && cameraWanted && !cameraGatedBase &&
				(hs.camera == MotionAhead::CameraSessionState::Failed || hs.camera == MotionAhead::CameraSessionState::Shed);
			const std::string sessionError = sessionUnavailable ? producer->CameraSessionError() : std::string();
			motionCameraSessionFailed = sessionUnavailable;
			if (sessionUnavailable)
			{
				motionCameraGated = true;   // the camera fit has no pair without its own session: gated, shown (never the shared hinted pair)
				motionCameraGateWhy = "camera fit needs its own optical-flow session: " + sessionError;
			}
			else
				motionCameraGateWhy.clear();
			const int shown = (hs.cameraOn ? 1 : 0) | (hs.otherOn ? 2 : 0) | (hs.cameraActive ? 4 : 0) | (hs.inForce ? 8 : 0) |
				(static_cast<int>(hs.camera) << 4);
			// MO-22: the camera stream's mean cost per pair, shown on the same entry; resynced only when it moved by >= 0.1 ms.
			double cameraMs = 0.0;
			if (producer && hs.cameraActive && hs.camera == MotionAhead::CameraSessionState::Open)
			{
				const MotionAhead::Producer::Stats st = producer->GetStats();
				cameraMs = st.cameraPairs > 0 ? st.cameraPairMsSum / static_cast<double>(st.cameraPairs) : 0.0;
			}
			const bool costMoved = (cameraMs > 0.0) != (motionCameraMsShown > 0.0) || std::fabs(cameraMs - motionCameraMsShown) >= 0.1;
			if (shown != motionHintsShown || costMoved)
			{
				motionHintsShown = shown;
				motionCameraMsShown = cameraMs;
				host.SyncFallback(FallbackCatalog::NvofTemporalHints(hs.cameraActive, hs.inForce, hs.cameraOn, hs.otherOn,
					hs.camera == MotionAhead::CameraSessionState::Failed || hs.camera == MotionAhead::CameraSessionState::Shed, cameraMs));
			}
			// A camera seed the matcher could not make (its conversion failed) is shown on the same entry: the camera fit does not
			// gate on it (the ahead pair may still serve), but the cause is never log-only.
			const std::string seedError = (producer && cameraWanted && !cameraGatedBase && !sessionUnavailable && matcher_) ?
				matcher_->LiveCameraSeedError() : std::string();
			const bool entryShown = sessionUnavailable || !seedError.empty();
			const std::string entryError = sessionUnavailable ? sessionError :
				(seedError.empty() ? std::string() : "the camera seed could not be made: " + seedError);
			if (entryShown != motionCameraSessionShown || entryError != motionCameraSessionShownError)
			{
				motionCameraSessionShown = entryShown;
				motionCameraSessionShownError = entryError;
				host.SyncFallback(FallbackCatalog::NvofCameraSession(cameraWanted && !cameraGatedBase, !entryShown, entryError));
			}
		}
		// Batch B (plan-motion-engine-switch.md (b)): optical-flow pairs are EXPECTED when the optical-flow producer is configured and
		// has not failed to start (previous-frame facts: the planner's motion_ahead_frames, -1 = not planned yet = expected). With none
		// expected the field consumers use the matcher fallback and the statistics consumers are named unserved (VectorDemand::DecideForHost).
		// GEM-112 (VE-LIFECYCLE): a live dead non-recovering producer (e.g. async CreateDevice failure before PlanProducer releases it)
		// also means pairs are not expected, so field consumers take the matcher fallback immediately rather than silently starving.
		const ProducerSnapshot producerSnap = SnapshotProducer(motionProducer);
		VectorDemand::Input decided = input;
		decided.pairsExpected = facts.opticalFlow && !motionProducerStartFailed &&
			!motionEngineFacts.producerRecovering && !producerSnap.recovering && !producerSnap.dead &&
			motionAheadSetting != 0;
		decided.pairsDeliberatelyOff = !facts.opticalFlow || motionAheadSetting == 0;   // a setting, not a fault (M4)
		if (facts.disableLegacyCameraStream)
		{
			decided.wants[cameraFit] = false;
		}
		else if ((cameraWanted && !input.wants[cameraFit]) || (motionCameraGated && input.wants[cameraFit]))
		{
			decided.wants[cameraFit] = !motionCameraGated;   // the camera fit asked for the field: one more consumer of the same decision
		}
		vectorDemand = VectorDemand::DecideForHost(decided);   // the one decision; smooth motion and competitive low latency: Off with the reason (plan (b)/(d4))
		// W2-C1: the engine state is derived from this decision (batch B: no starter gate, no refused starts).
		motionEngineFacts.vectorDemand = facts.vectorDemandSetting;
		motionEngineFacts.decision = vectorDemand;
		motionEngineFacts.frame = ++motionEngineFrame;
		RefreshEngineStatus(*this, now);
		if (!facts.vectorDemandSetting)
		{
			if (!vectorEngineLogged.empty())
			{
				vectorEngineLogged.clear();
				VectorEngineFallbackSync::Release(host);
			}
			if (motionLeadCapShown)   // refs/109 F1: an engaged cap entry never outlives vector_demand
			{
				motionLeadCapShown = false;
				host.SyncFallback(FallbackCatalog::MotionLookaheadCapped(false, MotionAhead::kMaxLead));
			}
			if (motionProducerBehindShown)   // Slice 16 D1: an engaged behind entry never outlives vector_demand
			{
				motionProducerBehindShown = false;
				host.SyncFallback(FallbackCatalog::VectorProducerBehind(false, false, 0.0, 0.0));
			}
			motionAheadP1WaitSeq = 0;
			motionAheadP1WaitPasses = 0;
			motionAheadLastBypassedSeq = 0;
			motionAheadP1DeferStreak.store(0, std::memory_order_relaxed);
			if (motionAheadP1BypassShown || motionAheadP1DecodedInPlaceShown || motionAheadP1NoLaneShown)   // W6-CARBON MED-02 / S3: never outlive vector_demand=off
			{
				motionAheadP1BypassShown = false;
				motionAheadP1DecodedInPlaceShown = false;
				motionAheadP1NoLaneShown = false;
				host.SyncFallback(FallbackCatalog::MotionAheadP1Deferral(false, 0, 0));
			}
			ReleaseSustainRateFallback();   // D3 #2: never leak "motion sustain thresholds" when vector_demand is off
			return;
		}
		// What decides the output dither's want, logged when it changes (a dither that runs but is not served
		// is explained by one of the three).
		{
			const int ditherKey = (facts.sigmaDeltaRanLast ? 1 : 0) | (host.DitherVectorsSupported() ? 4 : 0);
			if (ditherKey != vectorDitherKeyLogged)
			{
				vectorDitherKeyLogged = ditherKey;
				DebugLog::Log("Vector engine: output dither inputs: sigma-delta ran %s, vectors supported %s",
					(ditherKey & 1) ? "yes" : "no", (ditherKey & 4) ? "yes" : "no");
			}
		}
		// refs/109 F1 + R3 (lead 12): while the forward look-ahead runs, the lead at the ceiling with more queued (sustained) is the
		// DESIGNED state: the status / Ctrl+I info text only. The "motion_lookahead_capped" entry is engaged only while the depth asks
		// for MORE than the ceiling gives (sustained). Synced only when it changes, outside VectorEngineFallbackSync (VectorEngineTests
		// pins that group's exact per-frame sync counts, WAIVER-T1-01).
		const bool forward = vectorDemand.mode == VectorDemand::Mode::Forward;
		const bool leadAtCeiling = motionLeadCap.InfoShown(forward);
		const bool leadShortShown = motionLeadCap.EntryShown(forward);
		if (leadShortShown != motionLeadCapShown)
		{
			motionLeadCapShown = leadShortShown;
			host.SyncFallback(FallbackCatalog::MotionLookaheadCapped(leadShortShown, MotionAhead::kMaxLead, motionLeadCap.asked));
		}
		const std::string line = VectorDemand::StatusLine(vectorDemand, leadAtCeiling ? MotionAhead::kMaxLead : 0);
		if (line != vectorEngineLogged)
		{
			vectorEngineLogged = line;
			DebugLog::Log("%s", line.c_str());
			DiagnosticHistory::Global().RecordDecision("vector-engine", line.c_str(),
				static_cast<int64_t>(vectorDemand.mode), static_cast<int64_t>(vectorDemand.served),
				static_cast<double>(vectorDemand.unserved), 0.0);
			host.PublishStatus(true);
		}
		// The producer's own P1 reads (L-B4-P1-COUNTERS-NO-CONSUMER): recorded when the count moves; the Config status / Ctrl+I
		// segment is VectorEngine::ProducerStatusSegment.
		if (motionProducer)
		{
			const MotionAhead::Producer::RequestStats p1Stats = motionProducer->GetRequestStats();
			if (p1Stats.p1OwnReads != producerP1OwnLogged)
			{
				producerP1OwnLogged = p1Stats.p1OwnReads;
				DiagnosticHistory::Global().RecordDecision("vector-engine", "engine luma read directly: P1 not available",
					static_cast<int64_t>(p1Stats.p1OwnReads), static_cast<int64_t>(p1Stats.p1Reads), 0.0, 0.0);
				host.PublishStatus(true);
			}
			if (p1Stats.p1MissSkipped != producerP1MissLogged)   // MOA-1: a bound P1 missed; the pair was skipped (never silent)
			{
				const unsigned long long prevMiss = producerP1MissLogged;
				producerP1MissLogged = p1Stats.p1MissSkipped;
				if (prevMiss == 0 || (p1Stats.p1MissSkipped >= 10 && prevMiss < 10))
				{
					const std::string p1Why = ReadLastP1AcquireMiss(host_);
					DebugLog::Log("Vector engine: P1 miss #%llu (%s)",
						static_cast<unsigned long long>(p1Stats.p1MissSkipped),
						p1Why.empty() ? "unknown" : p1Why.c_str());
				}
				DiagnosticHistory::Global().RecordDecision("vector-engine", "P1 miss: pair skipped, no private decode",
					static_cast<int64_t>(p1Stats.p1MissSkipped), static_cast<int64_t>(p1Stats.p1Reads), 0.0, 0.0);
				host.PublishStatus(true);
			}
		}
		// The look-ahead stores nothing for this size while pairs are submitted: sustained = visible.
		MotionAhead::Producer::Stats producerStats;
		bool producerActive = false;
		if (motionProducer && motionProducer->Running() && vectorDemand.producer)
		{
			producerActive = true;
			const uint64_t last = motionProducer->LastSubmitted();
			if (vectorProducerFirstSubmit == 0 && last != 0) vectorProducerFirstSubmit = last;
			producerStats = motionProducer->GetStats();
			if (producerStats.pairs > 0) vectorProducerSkipSustained = false;
			else if (vectorProducerFirstSubmit != 0 &&
				last >= vectorProducerFirstSubmit + QuerySustainFrames(MotionAhead::kProducerSkipReferenceFrames, motionSourcePeriodMs))
				vectorProducerSkipSustained = true;
		}
		else
		{
			vectorProducerFirstSubmit = 0;
			vectorProducerSkipSustained = false;
			motionAheadP1WaitSeq = 0;
			motionAheadP1WaitPasses = 0;
			motionAheadLastBypassedSeq = 0;
			motionAheadP1DeferStreak.store(0, std::memory_order_relaxed);
			if (motionAheadP1BypassShown || motionAheadP1DecodedInPlaceShown || motionAheadP1NoLaneShown)   // W6-CARBON MED-02 / S3: release when producer stops or becomes inactive
			{
				motionAheadP1BypassShown = false;
				motionAheadP1DecodedInPlaceShown = false;
				motionAheadP1NoLaneShown = false;
				host.SyncFallback(FallbackCatalog::MotionAheadP1Deferral(false, 0, 0));
			}
		}
		// Slice 16 D1: sustained late > 0 with service EMA > measured period is visible (synced on change only,
		// outside VectorEngineFallbackSync so its exact 5-entry group count stays unchanged).
		const bool behindShown = producerActive && producerStats.behind;
		if (behindShown != motionProducerBehindShown)
		{
			motionProducerBehindShown = behindShown;
			host.SyncFallback(FallbackCatalog::VectorProducerBehind(producerActive, behindShown,
				producerStats.serviceEmaMs, producerStats.periodMs, producerStats.late));
		}
		VectorEngineFallbackSync::Sync(*this, host);
		if (vectorDemand.mode != VectorDemand::Mode::Off && (vectorStatsTick == 0 || now - vectorStatsTick >= 5000))
		{
			vectorStatsTick = now;
			const unsigned long long p1Deferred = motionAheadP1Deferred.load(std::memory_order_relaxed);
			const unsigned long long shallowBack = vectorShallowBackwardPairs.load(std::memory_order_relaxed);
			std::string statsLine = "Vector engine: " + std::to_string(vectorPairs) +
				" pairs (ahead hits " + std::to_string(static_cast<unsigned long long>(motionAheadHits)) +
				", misses " + std::to_string(static_cast<unsigned long long>(motionAheadMisses));
			if (p1Deferred > 0)
				statsLine += ", P1 deferred " + std::to_string(p1Deferred);
			if (shallowBack > 0)
				statsLine += ", shallow backward " + std::to_string(shallowBack);
			statsLine += ")";
			DebugLog::Log("%s", statsLine.c_str());
			if (const std::shared_ptr<MotionAhead::MotionFeed> feed = std::atomic_load(&motionFeed_))
			{
				const std::string feedSeg = feed->StatusSegment();
				if (!feedSeg.empty())
					DebugLog::Log("%s; producer submits %llu, producer dups %llu",
						feedSeg.c_str(), producerStats.submits, producerStats.duplicateSubmits);
			}
			const FlowReadCounters fr = FlowReads();   // a CPU flow reader exists (FlowOf): its absences are visible, by reason
			if (fr.requests)
				DebugLog::Log("Vector engine: flow reads %llu, served %llu, absent %llu (no producer %llu, no pair %llu, invalidated %llu, size unknown %llu)",
					fr.requests, fr.served, fr.requests - fr.served, fr.noProducer, fr.noPair, fr.invalidated, fr.unscaled);
			if (P2CpuFormServed() + P2CpuFormDeclined())   // the P2 CPU form's reads (the declines feed the no-pair-ahead path)
				DebugLog::Log("Vector engine: P2 CPU form reads served %llu, declined %llu", P2CpuFormServed(), P2CpuFormDeclined());
			// BBP-A-COUNTS-CTRLALTD: the report's history gets the counts too (never log-only): once at the first read, then only when
			// the declines rose (served-only reads every frame would otherwise fill the decision ring every 5 s). The name fits the
			// history's 23-character field (DiagnosticHistory EventRecord::name[24]).
			const unsigned long long p2Served = P2CpuFormServed(), p2Declined = P2CpuFormDeclined();
			if ((!p2CpuFormRecordedAny_ && p2Served + p2Declined != 0) || p2Declined != p2CpuFormRecorded_)
			{
				p2CpuFormRecordedAny_ = true;
				p2CpuFormRecorded_ = p2Declined;
				// The text is built from the same snapshot as the two ints (the atomics may move off-thread meanwhile);
				// same wording as P2CpuFormStatusSegment().
				std::string p2Detail = "P2 CPU form served " + std::to_string(p2Served) + ", declined " + std::to_string(p2Declined);
				if (p2Declined != 0)
					p2Detail += " (last: " + P2CpuFormLastDecline() + ")";
				DiagnosticHistory::Global().RecordDecision("vector-p2-cpu-form", p2Detail.c_str(),
					static_cast<int64_t>(p2Served), static_cast<int64_t>(p2Declined), 0.0, 0.0);
			}
			if (p1Deferred > motionAheadP1DeferredRecorded_)
			{
				motionAheadP1DeferredRecorded_ = p1Deferred;
				const uint64_t lastSeq = motionAheadP1LastDeferredSeq.load(std::memory_order_relaxed);
				const unsigned long long maxStreak = motionAheadP1DeferMaxStreak.load(std::memory_order_relaxed);
				const unsigned long long epochDef = motionAheadP1DeferredEpoch.load(std::memory_order_relaxed);
				const unsigned long long laneDef = motionAheadP1DeferredLaneWait.load(std::memory_order_relaxed);
				const std::string detail = "NVOF ahead deferred (waiting for P1) " + std::to_string(p1Deferred) +
					" (last seq " + std::to_string(lastSeq) + ", max streak " + std::to_string(maxStreak) +
					", epoch " + std::to_string(epochDef) + ", lane " + std::to_string(laneDef) + ")";
				DiagnosticHistory::Global().RecordDecision("motion-p1-defer", detail.c_str(),
					static_cast<int64_t>(p1Deferred), static_cast<int64_t>(maxStreak), static_cast<double>(lastSeq), 0.0);
			}
			if (shallowBack > vectorShallowBackwardRecorded_)
			{
				vectorShallowBackwardRecorded_ = shallowBack;
				const std::string detail = "ForwardShallow backward pairs served " + std::to_string(shallowBack);
				DiagnosticHistory::Global().RecordDecision("vector-shallow-back", detail.c_str(),
					static_cast<int64_t>(shallowBack), static_cast<int64_t>(vectorPairs), 0.0, 0.0);
			}
		}
	}

	void VectorEngine::NoteGlobalPair(bool hit)
	{
		if (!vectorDemand.Serves(VectorDemand::Consumer::SourceMonitorPan) && !vectorDemand.Serves(VectorDemand::Consumer::MotionIntent))
		{
			vectorGlobalMisses = vectorGlobalHits = 0;
			vectorGlobalMissSustained = false;
			return;
		}
		const unsigned kRun = QuerySustainFrames(MotionAhead::kGlobalPairRunReferenceFrames, motionSourcePeriodMs);   // MOA-8: consecutive pairs (0.4 s), either way, before the entry changes
		if (hit) { ++vectorGlobalHits; vectorGlobalMisses = 0; if (vectorGlobalHits >= kRun) vectorGlobalMissSustained = false; }
		else { ++vectorGlobalMisses; vectorGlobalHits = 0; if (vectorGlobalMisses >= kRun) vectorGlobalMissSustained = true; }
	}

	void VectorEngine::NoteVectorsDelivered(const char* source)
	{
		if (vectorDeliveredLogged == 0)
			return;
		vectorDeliveredLogged = 0;
		DebugLog::Log("Vector engine: vectors delivered (forward, source %s)", source);
	}

	void VectorEngine::SizeFor(bool lowResSearch, int width, int height, int& engineW, int& engineH, int& halvings)
	{
		halvings = DejudderPolicy::SearchHalvingsFor(lowResSearch, height);
		engineW = (width + 1) / 2;
		engineH = (height + 1) / 2;
		for (int i = 0; i < halvings; ++i)
		{
			engineW = (engineW + 1) / 2;
			engineH = (engineH + 1) / 2;
		}
	}

	void VectorEngine::ServeStatistics(uint64_t sequence, uint64_t nextSequence, int width, int height, const ServeFacts& facts,
		IVectorEngineHost& host)
	{
		// Batch B fold: the forward statistics service only (the backward leg of competitive low latency is retired: competitive is
		// motion-free, VectorDemand::DecideForHost never decides a backward mode).
		const bool forwardStats = vectorDemand.mode == VectorDemand::Mode::Forward && !vectorDemand.estimate && !facts.legacyConsumer &&
			(vectorDemand.Serves(VectorDemand::Consumer::SourceMonitorPan) || vectorDemand.Serves(VectorDemand::Consumer::MotionIntent));
		if (!forwardStats || !motionProducer || !motionProducer->Running() ||
			sequence == 0 || sequence == vectorStatsSequence)
			return;
		vectorStatsSequence = sequence;
		int engineW = 0, engineH = 0, halvings = 0;
		SizeFor(facts.lowResSearch, width, height, engineW, engineH, halvings);
		NoteFlowSourceSize(width, height, engineW, engineH);
		motionProducer->SetTargetSize(engineW, engineH);
		MotionAhead::FlowPtr flow;
		uint64_t from = sequence, to = nextSequence;
		bool usedShallowBackward = false;
		if (nextSequence == sequence + 1 &&
			motionValidity.PairServes(from, to, motionValidity.EpochOfLastKept(), motionValidity.Epoch()))   // W1-C2a A1 / S2
			flow = FindCurrent(from, to);   // C2a-F 2: never a pair of another stream generation
		// ForwardShallow (games low-latency queue, target_frames = 2 / queueAheadCapacity = 1)
		// OR standard Forward with a 1-frame-ahead queue (queueAheadCapacity == 1, e.g.
		// queueSteadyPolicy = 2 when no deeper consumer raises the queue):
		// frame N+1 is submitted by RunQueueWalk milliseconds before ServeStatistics(N, N+1), so
		// async NVOF cannot finish (N, N+1) in the same dequeue tick without adding queue depth.
		// Fall back to the already-completed incoming pair (N-1, N) (same pair FlowOf(N) serves)
		// under the exact same motionValidity.PairServes epoch guard, so SourceMonitorPan / MotionIntent
		// receive real NVOF statistics with zero added queue latency.
		// Note: queueAheadCapacity == 0 is the unit-test default (normal deep queue without host
		// capacity wiring) or motion-free Competitive mode, so we match == 1 specifically.
		const bool shallowQueue = vectorDemand.reason == VectorDemand::Reason::ForwardShallow
			|| queueAheadCapacity.load(std::memory_order_acquire) == 1;
		if (!flow && shallowQueue && sequence > 1 &&
			motionValidity.PairServes(sequence - 1, sequence, motionValidity.EpochOfLastKept(), motionValidity.Epoch()))
		{
			flow = FindCurrent(sequence - 1, sequence);
			if (flow)
			{
				from = sequence - 1;
				to = sequence;
				usedShallowBackward = true;
			}
		}
		NoteGlobalPair(flow != nullptr);
		// SK-MV row 24: the frame-analysis record carries the shared engine's global, or "absent" (never a stale value). The store is
		// null while frame_analysis_store is off / the Original pathway runs.
		FrameAnalysis::Store* const recordStore = host_ ? VpFrameAnalysis::SourceFrameTap::StoreFor(host_) : nullptr;
		if (!flow)
		{
			++motionAheadMisses;
			if (recordStore && nextSequence > sequence)
				MotionRecord::Publish(recordStore, nextSequence, MotionRecord::Absent());
			PruneBehindRender(sequence);   // GEM VE-P2-LIFE: the one prune (3 pairs behind the render frame)
			return;
		}
		++motionAheadHits;
		++vectorPairs;
		if (usedShallowBackward)
			vectorShallowBackwardPairs.fetch_add(1, std::memory_order_relaxed);
		NoteVectorsDelivered("engine ahead");
		// W1-C4: the pair's ONE sample, read by the record and by the one feed (MotionRecordPublish.h).
		const MotionRecord::PairSample sample = MotionRecord::SampleOf(from, to, flow->global[0], halvings, facts.pictureHeight);
		{
			char pairLogBuf[8] = {};
			if (GetEnvironmentVariableA("VP_TEST_LOG_PAIR_MOTION", pairLogBuf, sizeof(pairLogBuf)) > 0 && pairLogBuf[0] == '1')
			{
				const FrameAnalysis::MotionSummary ms = MotionRecord::SummaryOf(true, sample);
				if (ms.vectorsValid)
					DebugLog::Log("VP_TEST_PAIR seq=%llu->%llu gx=%.2f gy=%.2f",
						static_cast<unsigned long long>(from),
						static_cast<unsigned long long>(to),
						ms.globalX,
						ms.globalY);
			}
		}
		if (recordStore)
			MotionRecord::Publish(recordStore, to, MotionRecord::SummaryOf(
				motionValidity.PairServes(from, to, motionValidity.EpochOfLastKept(), motionValidity.Epoch()), sample));   // W1-C2a A1 / S2
		MotionRecord::Feed(sample, vectorDemand.Serves(VectorDemand::Consumer::SourceMonitorPan),
			vectorDemand.Serves(VectorDemand::Consumer::MotionIntent), host);
		PruneBehindRender(sequence);   // GEM VE-P2-LIFE: the one prune (3 pairs behind the render frame)
	}

	void VectorEngine::MotionShadowCheck(bool deliveryRuns, uint64_t sequence, uint64_t nextSequence, bool hostLive)
	{
		// Modularity sweep 2026-10-25: no shadow state while the delivery slot is off (Original pathway).
		if (!deliveryRuns)
			return;
		const auto d = motionSegment.Fetch(VpMotion::Consumer::Interpolator, VpMotion::Direction::Forward,
			sequence, nextSequence, 0);
		++motionShadowChecks;
		if (static_cast<bool>(d) == hostLive)
			return;
		if (++motionShadowMismatches == 1 || motionShadowMismatches % 2400 == 0)
			DebugLog::Log("Motion segment (shadow): mismatch source=%llu next=%llu host=%d segment=%d (%s; %llu of %llu)",
				static_cast<unsigned long long>(sequence), static_cast<unsigned long long>(nextSequence), hostLive ? 1 : 0,
				d ? 1 : 0, VpMotion::Describe(d.miss), motionShadowMismatches, motionShadowChecks);
	}

	bool VectorEngine::TakeInvalidation(MotionValidity::Pending& pending)
	{
		pending = motionValidity.Consume(motionValiditySeen);
		if (!pending.changed)
			return false;
		ResetFieldRecords();
		motionInvalidations += pending.invalidations;
		// GEM-110 (VE-SCALE): a source format or rebase change invalidates the remembered source / target raster size so FlowOf never
		// applies a pre-switch size (e.g. 1080p) to a post-switch pair (e.g. 4K) even when both share the same engine size.
		if (pending.cause == MotionValidity::Cause::SourceFormatChange || pending.cause == MotionValidity::Cause::RebaseChange)
			NoteFlowSourceSize(0, 0, 0, 0);
		return true;
	}

	void VectorEngine::LogInvalidation(const MotionValidity::Pending& pending)
	{
		const int cause = static_cast<int>(pending.cause);
		const ULONGLONG now = GetTickCount64();
		if (motionInvalidations <= 50 || now - motionInvalidateLogTick >= 5000 || cause != motionInvalidateLoggedCause)
		{
			// The text as before the MotionValidity wiring (the harness reads it): a frame gap names its own cause
			// ("missed frames", "backlog flush", "queue overflow drop", "pulldown lock change"), and a release
			// pending with other causes reads as the resync it is (the strongest request names the line, as the
			// old flag did).
			const char* detail = pending.cause == MotionValidity::Cause::Gap ?
				motionGapDetail.load(std::memory_order_relaxed) : nullptr;
			const char* text = pending.release && !MotionValidity::ReleasesResources(pending.cause) ?
				MotionValidity::Describe(MotionValidity::Cause::Resync) : detail ? detail : MotionValidity::Describe(pending.cause);
			DebugLog::Log("De-judder: motion invalidated (%s; %llu in total); the vectors' users fall back until a fresh pair",
				text, static_cast<unsigned long long>(motionInvalidations));
			motionInvalidateLogTick = now;
			motionInvalidateLoggedCause = cause;
			motionRecoveryLogPending = true;
		}
	}

	// ---- P5a-5: the host -> engine directory (Query("vpv.vector_engine.v1")) --------------------------------------
	namespace
	{
		class EngineDirectory : public IVectorEngineDirectory
		{
		public:
			// The raw pointer outlives the lock by CONTRACT: the engine's destructor removes it (Remove) and a caller that uses the
			// pointer off the render thread relies on its workers having stopped before the renderer destroys its engine. A caller
			// that cannot rely on that uses WithEngine; the P2 CPU form's owner fill uses ReadP2Record (below, under the lock).
			IVectorEngine* EngineFor(const void* host) override
			{
				std::lock_guard<std::mutex> lock(mutex_);
				return Newest(host);
			}
			// GF-P4 S7 (a): the P2 CPU form's read under the lock (~VectorEngine's Remove waits for it): no raw pointer leaves.
			bool ReadP2Record(const void* host, uint64_t to, P2PairRecord& out, std::string& why) override
			{
				std::lock_guard<std::mutex> lock(mutex_);
				const VectorEngine* engine = Newest(host);
				if (engine == nullptr)
				{
					why = "p2 cpu form: engine absent";
					return false;
				}
				return ReadP2RecordOf(*engine, to, out, why);
			}
			bool P2PairsActive(const void* host) override
			{
				std::lock_guard<std::mutex> lock(mutex_);
				const VectorEngine* engine = Newest(host);
				if (engine == nullptr)
					return false;
				const P2View pairs = engine->P2Pairs();
				return pairs.Bound() && pairs.Generation() > 0 && engine->LoopProducer() != nullptr;
			}
			// f(engine) for the newest engine of `host`, under the lock (the engine cannot be removed meanwhile).
			template<class F>
			bool WithEngine(const void* host, F&& f)
			{
				std::lock_guard<std::mutex> lock(mutex_);
				VectorEngine* engine = Newest(host);
				if (!engine)
					return false;
				f(*engine);
				return true;
			}
			void Add(const void* host, VectorEngine* engine)
			{
				std::lock_guard<std::mutex> lock(mutex_);
				engines_.emplace_back(host, engine);
			}
			void Remove(const void* host, VectorEngine* engine)
			{
				std::lock_guard<std::mutex> lock(mutex_);
				for (auto it = engines_.begin(); it != engines_.end(); ++it)
					if (it->first == host && it->second == engine)
					{
						engines_.erase(it);
						return;
					}
			}

		private:
			// The newest registration of a host wins (a replacement renderer never shares its predecessor's key).
			VectorEngine* Newest(const void* host) const
			{
				for (auto it = engines_.rbegin(); it != engines_.rend(); ++it)
					if (it->first == host)
						return it->second;
				return nullptr;
			}

			std::mutex mutex_;
			std::vector<std::pair<const void*, VectorEngine*>> engines_;
		};

		EngineDirectory& Engines()
		{
			static EngineDirectory* directory = new EngineDirectory();   // never destroyed (see VectorEngine::Directory)
			return *directory;
		}
	}

	uint64_t VectorEngine::NextGenerationToken() noexcept
	{
		static std::atomic<uint64_t> next{ 1 };
		return next.fetch_add(1, std::memory_order_relaxed);
	}

	VectorEngine::VectorEngine(const void* host) : host_(host)
	{
		motionValidity.SetHost(host_);
		if (host_)
			Engines().Add(host_, this);
	}

	VectorEngine::VectorEngine(const void* host, InvalidateSink sink) : host_(host), invalidateSink_(sink)
	{
		motionValidity.SetHost(host_);
		if (host_)
			Engines().Add(host_, this);
	}

	void VectorEngine::SyncSceneDemand(const void* host, bool vectorsRunning)
	{
		if (vectorsRunning)
			sceneDemand_.Ensure(host, this, Vpv::Skeleton::kSceneDemandMotionCutVeto, "motion.cut_veto (scene cuts)",
				Vpv::Skeleton::kSceneDemandReasonMotionCutVeto);
		else
			sceneDemand_.Clear(this);
	}

	void VectorEngine::SyncP1AheadDemand(uint8_t aheadDepth)
	{
		if (host_ == nullptr || aheadDepth == 0 || Vpv::Hub::ExtensionHub::Instance().OriginalPathway(host_))
		{
			ClearP1AheadDemand();
			return;
		}
		Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand();
		if (demand == nullptr)
			return;
		const uint64_t erasures = demand->ExternalErasures(host_);
		if (p1AheadDeclared_ && p1AheadDepth_ == aheadDepth && p1AheadErasures_ == erasures)
			return;
		VpSkeleton::ConsumerDecl d;
		d.id = 0x0610;   // distinct from VectorDemand (0x0100), Camera (0x0200), Catalog (0x0300), LedDrive (0x0600)
		d.name = "motion ahead";
		VpSkeleton::AddConsume(d, VpSkeleton::kP1HalfLuma, 0);
		d.aheadDepth = aheadDepth;
		demand->SetExternalDemand(host_, &p1AheadDemandOwner_, std::vector<VpSkeleton::ConsumerDecl>(1, d), std::vector<VpSkeleton::ProductId>());
		p1AheadDeclared_ = true;
		p1AheadDepth_ = aheadDepth;
		p1AheadErasures_ = erasures;
	}

	void VectorEngine::ClearP1AheadDemand()
	{
		if (!p1AheadDeclared_)
			return;
		if (host_ != nullptr)
			if (Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand())
				demand->ClearExternalDemand(host_, &p1AheadDemandOwner_);
		p1AheadDeclared_ = false;
		p1AheadDepth_ = 0;
	}

	constexpr size_t VectorEngine::kFieldSlots;
	static_assert(VectorEngine::kFieldSlots == 1u + static_cast<size_t>(LaneAhead::kAheadCeilingLead),
		"VectorEngine::kFieldSlots must equal 1 + LaneAhead::kAheadCeilingLead");

	VectorEngine::~VectorEngine()
	{
		// Part D1 exact shutdown order: 1. unsubscribe-and-wait, 2. close feed, 3. stop producer.
		if (const std::shared_ptr<MotionAhead::MotionFeed> feed = std::atomic_load(&motionFeed_))
		{
			feed->DetachSignal();
			feed->Close();
		}
		// F44 / MO-03 / B4-MED-01: clear window board and release all flowLeases_ on renderer stop / engine destruction.
		SetQueueWindowBoard(nullptr);
		if (auto prod = LoopProducer())
		{
			prod->SetComputeEpochSource(nullptr);
			prod->SetComputeStampSource(nullptr);
		}
		if (p2Slot)
		{
			p2Slot->SetObserver(VpMotion::P2Slot::Observer());   // Y1b: no producer call may reach this engine after here
			p2Slot->SetEpochSource(VpMotion::P2Slot::EpochSource());   // RA1-M3: clear default epoch source before motionValidity goes
		}
		ReleaseAheadRingVram();   // Z3 (N#5): withdraw any declared ahead field ring VRAM on teardown
		ClearP1AheadDemand();
		if (laneAhead_)   // CFA-3B: the slot job leaves the host's SpareHost and its lane raise goes before the adapter does
		{
			WithdrawLaneAhead(*laneAhead_);
			SyncLaneAheadRaise(*laneAhead_, false);
		}
		sceneDemand_.Clear(this);
		// Contract (SetPreEstimateHook): the consumer clears its hook before the engine goes; say so if it did not.
		if (preEstimateHook_.load(std::memory_order_acquire) != nullptr)
			DebugLog::Log("Vector engine: destroyed with the pre-estimate hook still registered (the consumer must clear it first)");
		if (host_)
		{
			Engines().Remove(host_, this);
			EraseLastP1AcquireMiss(host_);
		}
		{
			std::shared_ptr<VpLongPair::Service> lpSvc;
			{
				std::lock_guard<std::mutex> lock(longPairMutex_);
				lpSvc = std::move(longPairService_);
			}
			if (lpSvc)
			{
				lpSvc->SetNvofExecutor(nullptr);
				lpSvc->SetEpochSource(nullptr);
			}
		}
		ReleaseSustainRateFallback();
	}

	void VectorEngine::DetachLongPairExecutor()
	{
		std::shared_ptr<VpLongPair::Service> svc;
		{
			std::lock_guard<std::mutex> lock(longPairMutex_);
			svc = longPairService_;
		}
		if (svc)
			svc->SetNvofExecutor(nullptr);
	}

	unsigned VectorEngine::QuerySustainFrames(unsigned referenceFrames, double periodMs)
	{
		std::lock_guard<std::mutex> lock(g_sustainRateMutex);
		const bool measured = periodMs > 0.0 && std::isfinite(periodMs);
		if (!measured)
		{
			if (!sustainRateAssumed_)
			{
				sustainRateAssumed_ = true;
				++g_unmeasuredSustainEngines;
			}
			return MotionAhead::SustainFramesFor(referenceFrames, periodMs);
		}
		if (sustainRateAssumed_)
		{
			sustainRateAssumed_ = false;
			if (g_unmeasuredSustainEngines > 0)
				--g_unmeasuredSustainEngines;
		}
		if (g_unmeasuredSustainEngines == 0)
			return MotionAhead::SustainFramesFor(referenceFrames, periodMs);
		return MotionAhead::SustainFramesUnreported(referenceFrames, periodMs);
	}

	void VectorEngine::ReleaseSustainRateFallback()
	{
		std::lock_guard<std::mutex> lock(g_sustainRateMutex);
		if (!sustainRateAssumed_)
			return;
		sustainRateAssumed_ = false;
		if (g_unmeasuredSustainEngines > 0 && --g_unmeasuredSustainEngines == 0)
			MotionAhead::ClearSustainRateFallback();
	}

	// PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract (CFA-4 / OD:1176)
	LongPairResult VectorEngine::SubmitLongPairPlanes(const uint8_t* lumaA, const uint8_t* lumaB, int w, int h,
		const VpLongPair::HintField* hint, uint64_t& ticket)
	{
		ticket = 0;
		const std::shared_ptr<MotionAhead::Producer> producer = LoopProducer();
		if (!producer || !producer->Running())
			return LongPairResult::Unavailable;   // no session to run on: the caller falls back, visibly (kLongPairFallbackText)
		std::shared_ptr<VpLongPair::Service> service;
		{
			std::lock_guard<std::mutex> lock(longPairMutex_);
			if (!longPairService_)
			{
				longPairService_ = std::make_shared<VpLongPair::Service>();
				longPairService_->SetEpochSource(&motionValidity);   // the resync contract: bound before the first submit
			}
			service = longPairService_;
		}
		service->SetNvofExecutor(producer);   // idempotent; follows a restarted producer (the old one is released when replaced)
		ticket = service->SubmitLongPair(lumaA, lumaB, w, h, hint);
		return ticket != 0 ? LongPairResult::Accepted : LongPairResult::Rejected;
	}

	bool VectorEngine::TakeLongPair(uint64_t ticket, VpLongPair::Result& out)
	{
		std::shared_ptr<VpLongPair::Service> service;
		{
			std::lock_guard<std::mutex> lock(longPairMutex_);
			service = longPairService_;
		}
		return service && service->TryTake(ticket, out);
	}

	VpLongPair::Stats VectorEngine::LongPairStats() const
	{
		std::shared_ptr<VpLongPair::Service> service;
		{
			std::lock_guard<std::mutex> lock(longPairMutex_);
			service = longPairService_;
		}
		return service ? service->GetStats() : VpLongPair::Stats();
	}

	std::string VectorEngine::LongPairStatusLine() const
	{
		std::shared_ptr<VpLongPair::Service> service;
		{
			std::lock_guard<std::mutex> lock(longPairMutex_);
			service = longPairService_;
		}
		return service ? service->StatusLine() : std::string();
	}

	FallbackCatalog::Decision VectorEngine::LongPairDecision() const
	{
		std::shared_ptr<VpLongPair::Service> service;
		{
			std::lock_guard<std::mutex> lock(longPairMutex_);
			service = longPairService_;
		}
		return service ? service->CurrentDecision() : FallbackCatalog::Released("motion long pair");
	}

	IVectorEngineDirectory& VectorEngine::Directory()
	{
		return Engines();
	}

	std::shared_ptr<MotionAhead::MotionFeed> VectorEngine::EnsureMotionFeed()
	{
		std::shared_ptr<MotionAhead::MotionFeed> cur = std::atomic_load(&motionFeed_);
		if (cur)
			return cur;
		auto created = std::make_shared<MotionAhead::MotionFeed>();
		std::shared_ptr<MotionAhead::MotionFeed> expected;
		if (std::atomic_compare_exchange_strong(&motionFeed_, &expected, created))
		{
			DebugLog::Log("Motion feed: created");
			return created;
		}
		return expected ? expected : std::atomic_load(&motionFeed_);
	}

	void VectorEngine::OnMotionFeedArrival(MotionAhead::MotionFeed::Entry entry)
	{
		if (const std::shared_ptr<MotionAhead::MotionFeed> feed = std::atomic_load(&motionFeed_))
			feed->OnArrival(std::move(entry));
	}

	void VectorEngine::OnMotionFeedTaken(uint64_t seq, uint64_t generation)
	{
		if (const std::shared_ptr<MotionAhead::MotionFeed> feed = std::atomic_load(&motionFeed_))
			feed->OnTaken(seq, generation);
	}

	void VectorEngine::OnMotionFeedQueueEventFor(const void* host, const RendererExtension::QueueFacts& f)
	{
		if (!host)
			return;
		std::shared_ptr<MotionAhead::MotionFeed> feed;
		Engines().WithEngine(host, [&](VectorEngine& engine) {
			feed = std::atomic_load(&engine.motionFeed_);
		});
		if (feed)
			feed->OnQueueEvent(f);
	}

	bool VectorEngine::RequestInvalidationFor(const void* host, MotionValidity::Cause cause, const char* gapDetail)
	{
		if (!host)
			return false;
		return Engines().WithEngine(host, [&](VectorEngine& engine) {
			if (cause == MotionValidity::Cause::Gap)   // stored even when null, as the old dequeue code did
				engine.motionGapDetail.store(gapDetail, std::memory_order_relaxed);   // why, for the log
			if (engine.invalidateSink_)
				engine.invalidateSink_(engine.host_, cause);
			else
				engine.motionValidity.Invalidate(cause);
		});
	}

	bool VectorEngine::RegisterResyncFor(const void* host, const std::shared_ptr<VpIndicator::Indicator>& indicator)
	{
		if (!host)
			return false;
		return Engines().WithEngine(host, [&](VectorEngine& engine) {
			VpMotionResync::RegisterOn(indicator, engine.motionValidity, engine.motionResyncReaders);
		});
	}

	bool VectorEngine::BindResyncFor(const void* host, const std::shared_ptr<VpIndicator::Indicator>& indicator)
	{
		if (!host)
			return false;
		return Engines().WithEngine(host, [&](VectorEngine& engine) {
			if (indicator)
				engine.motionValidity.Bind(indicator);
			else
				engine.motionValidity.Unbind();
		});
	}

	bool VectorEngine::ResyncBoundFor(const void* host)
	{
		bool bound = false;
		if (host)
			Engines().WithEngine(host, [&](VectorEngine& engine) { bound = engine.motionValidity.Driven(); });
		return bound;
	}

	bool VectorEngine::ReleaseProducerFor(const void* host)
	{
		std::shared_ptr<MotionAhead::Producer> producer;
		std::shared_ptr<MotionAhead::MotionFeed> feed;
		std::shared_ptr<VpLongPair::Service> lpSvc;
		uint64_t engineToken = 0;
		uint64_t detachedProducerGen = 0;
		if (host)
			Engines().WithEngine(host, [&](VectorEngine& engine) {
				engineToken = engine.engineGeneration_;
				feed = std::atomic_load(&engine.motionFeed_);
				producer = std::atomic_exchange(&engine.motionProducer, std::shared_ptr<MotionAhead::Producer>());
				detachedProducerGen = NextGenerationToken();
				engine.motionProducerGeneration_ = detachedProducerGen;
				{
					std::lock_guard<std::mutex> lpLock(engine.longPairMutex_);
					lpSvc = engine.longPairService_;
				}
				// W2-C1: a GPU release is a recovery event: both latches and the start back-off are cleared.
				engine.motionProducerStartFailed = false;
				engine.motionProducerStopLogged = false;
				engine.motionProducerStartRetry = MotionAhead::ProducerRecovery();
				engine.NoteFlowSourceSize(0, 0, 0, 0);
				// F44 / MO-03 / B4-MED-01: clear window board and drop all flowLeases_ on GPU release / device loss / teardown.
				engine.SetQueueWindowBoard(nullptr);
				engine.activeEstimatePixels_ = 0;
				engine.lastMatcherGpuPassMs_ = 0.0;
			});
		// Part D1 exact shutdown order: 1. unsubscribe-and-wait, 2. close feed & empty buffers, 3. stop producer.
		if (feed)
		{
			feed->DetachSignal();
			feed->Close();
		}
		if (host)
			Vpv::FrameAnalysis::NoteP1CpuDemand(host, false);
		// L1-3: drain long-pair executor strictly BEFORE clearing compute sources and calling producer->Stop().
		if (lpSvc)
			lpSvc->SetNvofExecutor(nullptr);
		uint64_t stoppedPairs = 0;
		if (producer)
		{
			producer->SetComputeEpochSource(nullptr);   // RA1-M3: barrier and detach raw `this` before Stop / external drop
			producer->SetComputeStampSource(nullptr);   // B6 M-2: barrier and detach raw `this` before Stop / external drop
			producer->Stop();   // joins its worker; a render-loop copy still held only sees a stopped producer
			stoppedPairs = producer->GetStats().pairs;   // L1-6: post-Stop() read
		}
		// Pass 2: lifetime-safe generation-checked re-entry (never dereferences stale/ABA-reused host pointer).
		if (host && engineToken != 0)
			Engines().WithEngine(host, [&](VectorEngine& engine) {
				if (engine.engineGeneration_ != engineToken)
					return;
				engine.motionEnginePairsBase += stoppedPairs;
				if (!engine.motionProducer && engine.motionProducerGeneration_ == detachedProducerGen)
				{
					engine.ReleaseAheadRingVram();
					engine.ReleaseSustainRateFallback();   // D3 #2: release sustain fallback only after Stop()
				}
			});
		return producer != nullptr;
	}

	// ---- P5a-5: records for IVectorEngine (render thread; CPU only, nothing logged) ----------------------------------
	void VectorEngine::NoteEstimated(bool done, uint64_t aSequence, uint64_t bSequence, uint64_t epochAtChoice)
	{
		const uint64_t priorSnapshotFrom = snapshotOfFrom_;
		snapshotOfFrom_ = 0;
		if (!done || aSequence == 0 || bSequence <= aSequence)
			return;
		// An invalidation that landed between the pair's choice and here: the field is of an older epoch, never
		// recorded (the old record stays and is no longer current either).
		if (epochAtChoice == 0 || epochAtChoice != motionValidity.Epoch())
			return;
		FieldRecord& live = RecordLive();
		bool hadCurrentEpoch = false;
		for (size_t i = 0; i < kFieldSlots; ++i)
		{
			if (fields_[i].from != 0 && motionValidity.Current(fields_[i].epoch))
			{
				hadCurrentEpoch = true;
				break;
			}
		}
		if (!hadCurrentEpoch || eraFirstFrom_ == 0 || aSequence < eraFirstFrom_)
			eraFirstFrom_ = aSequence;
		// Y1b: the old live record moves to the snapshot ring ONLY when the matcher's snapshot of exactly that pair succeeded
		// (the ahead estimate's SnapshotForWarp, told through NoteSnapshotTaken) and it is still of the current epoch;
		// otherwise it is gone, as before.
		if (priorSnapshotFrom != 0 && live.from == priorSnapshotFrom && motionValidity.Current(live.epoch))
		{
			// Evict any existing snapshot record occupying physical matcherSlot == 0 (matching NoteAheadField)
			// so overwritten slot-0 records never pile up and evict live matcherSlot >= 1 ahead records.
			for (size_t i = 1; i < kFieldSlots; ++i)
			{
				if (fields_[i].from != 0 && fields_[i].matcherSlot == 0)
				{
					for (size_t j = i; j + 1 < kFieldSlots; ++j)
						fields_[j] = fields_[j + 1];
					fields_[kFieldSlots - 1] = FieldRecord();
					--i;
				}
			}
			for (size_t i = kFieldSlots - 1; i > 0; --i)
				fields_[i] = fields_[i - 1];
			fields_[1].matcherSlot = 0;   // single-snapshot SnapshotForWarp occupies matcher slot 0
		}
		// Clear and compact any snapshot slot that previously held bSequence so FindByTo never sees a duplicate.
		for (size_t i = 1; i < kFieldSlots; ++i)
		{
			if (fields_[i].from != 0 && fields_[i].to == bSequence)
			{
				for (size_t j = i; j + 1 < kFieldSlots; ++j)
					fields_[j] = fields_[j + 1];
				fields_[kFieldSlots - 1] = FieldRecord();
				--i;
			}
		}
		live.from = aSequence;
		live.to = bSequence;
		live.epoch = epochAtChoice;
		live.matcherSlot = -1;
	}

	void VectorEngine::NoteAheadField(uint64_t from, uint64_t to, uint64_t epoch, int matcherSlot)
	{
		if (from == 0 || to <= from || matcherSlot < 0 || epoch == 0 || !motionValidity.Current(epoch))
			return;
		bool hadCurrentEpoch = false;
		for (size_t i = 0; i < kFieldSlots; ++i)
		{
			if (fields_[i].from != 0 && motionValidity.Current(fields_[i].epoch))
			{
				hadCurrentEpoch = true;
				break;
			}
		}
		if (!hadCurrentEpoch || eraFirstFrom_ == 0 || from < eraFirstFrom_)
			eraFirstFrom_ = from;
		// Remove any existing snapshot record occupying the same physical matcherSlot or the same `to` frame.
		for (size_t i = 1; i < kFieldSlots; ++i)
		{
			if (fields_[i].from != 0 && (fields_[i].matcherSlot == matcherSlot || fields_[i].to == to))
			{
				for (size_t j = i; j + 1 < kFieldSlots; ++j)
					fields_[j] = fields_[j + 1];
				fields_[kFieldSlots - 1] = FieldRecord();
				--i;
			}
		}
		// Insert newest snapshot/ahead record at slot 1 (slot 0 remains Live).
		for (size_t i = kFieldSlots - 1; i > 1; --i)
			fields_[i] = fields_[i - 1];
		fields_[1].from = from;
		fields_[1].to = to;
		fields_[1].epoch = epoch;
		fields_[1].matcherSlot = matcherSlot;
	}

	void VectorEngine::ResetFieldRecords()
	{
		for (size_t i = 0; i < kFieldSlots; ++i)
			fields_[i] = FieldRecord();
		snapshotOfFrom_ = 0;
		eraFirstFrom_ = 0;
		activeEstimatePixels_ = 0;
		lastMatcherGpuPassMs_ = 0.0;
		if (laneAhead_)
			laneAhead_->engine.ClearMade();
		ReleaseSustainRateFallback();
	}

	void VectorEngine::DeclareAheadRingVram(uint32_t width, uint32_t height, int depth)
	{
		if (width == 0 || height == 0 || depth <= 0)
		{
			ReleaseAheadRingVram();
			return;
		}
		const int clampedDepth = depth > LaneAhead::kAheadCeilingLead ? LaneAhead::kAheadCeilingLead : depth;
		const uint64_t bytes = LaneAhead::RingVramBytes(width, height, clampedDepth);
		if (bytes == 0)
		{
			ReleaseAheadRingVram();
			return;
		}
		VpSkeleton::VramUsers::Instance().DeclareStepped(
			&aheadRingVramBytes_,
			VpSkeleton::kUserMotionMatcher,
			bytes,
			VpSkeleton::Tier::T1,
			"ahead field ring off (render-time estimate runs)");
		VpSkeleton::VramUsers::Instance().MarkActive(&aheadRingVramBytes_, VpSkeleton::kUserMotionMatcher, true);
		aheadRingVramBytes_ = bytes;
	}

	void VectorEngine::ReleaseAheadRingVram()
	{
		VpSkeleton::VramUsers::Instance().Release(&aheadRingVramBytes_, VpSkeleton::kUserMotionMatcher);
		aheadRingVramBytes_ = 0;
	}

	uint64_t VectorEngine::AheadRingVramBytes() const
	{
		return aheadRingVramBytes_;
	}

	uint64_t VectorEngine::P2SlotGeneration() const { return p2Slot->Generation(); }
	void VectorEngine::NoteSnapshotTaken(uint64_t liveFrom) { snapshotOfFrom_ = liveFrom; }
	VectorEngine::FieldRecord& VectorEngine::RecordLive() { return fields_[0]; }
	const VectorEngine::FieldRecord& VectorEngine::RecordLive() const { return fields_[0]; }
	const VectorEngine::FieldRecord& VectorEngine::RecordSnapshot(size_t i) const { return fields_[i + 1 < kFieldSlots ? i + 1 : kFieldSlots - 1]; }
	size_t VectorEngine::FindByTo(uint64_t to) const
	{
		for (size_t i = 0; i < kFieldSlots; ++i)
			if (fields_[i].from != 0 && fields_[i].to == to)
				return i;
		return kFieldSlots;
	}

	void VectorEngine::SetP2PublishSink(std::function<void(const VpMotion::P2Published&)> sink)
	{
		if (!sink)
		{
			p2Slot->SetObserver(VpMotion::P2Slot::Observer());   // returns only when no call is in flight
			return;
		}
		// Runs on the producer worker (or R6 async extras thread), after the slot stored the pair, outside the store's mutex.
		// `this` is safe: ~VectorEngine clears the observer first. Only lock-free atomic reads are performed here
		// (motionValidity.Epoch() is a lock-free atomic acquire load; OpticalFlowTrust::GlobalUsable reads immutable Flow data).
		p2Slot->SetObserver([this, sink](const VpMotion::P2Published& info, const MotionAhead::FlowPtr& flow)
		{
			VpMotion::P2Published out = info;
			out.epoch = info.epoch != 0 ? info.epoch : motionValidity.Epoch();   // MOA-4: the compute-start epoch the slot recorded
			out.globalUsable = flow != nullptr && flow->globalSet && OpticalFlowTrust::GlobalUsable(flow->global[0]);
			sink(out);
		});
	}

	FallbackCatalog::Decision VectorEngine::NoteHookOutcome(bool failed, const std::string& what)
	{
		if (failed && (hookFailures_.failures < 20 || (hookFailures_.failures + 1) % 100 == 0))
			DebugLog::Log("Vector engine: the pre-estimate hook failed (%s; %llu failures); the plain estimate ran",
				what.c_str(), hookFailures_.failures + 1);
		return hookFailures_.Note(failed, what);
	}

	FallbackCatalog::Decision VectorEngine::ReleaseHookFailures()
	{
		hookFailures_.engaged = false;
		hookFailures_.goodSince = 0;
		return FallbackCatalog::Released(hookFailures_.id);
	}

	unsigned long long VectorEngine::PreEstimateHookFailures() const
	{
		return hookFailures_.failures;
	}

	bool VectorEngine::PreEstimateHooked() const
	{
		return preEstimateHook_.load(std::memory_order_acquire) != nullptr;
	}

	bool VectorEngine::CameraFitWanted() const
	{
		return cameraFitWanted_.load(std::memory_order_acquire);
	}

	std::shared_ptr<VpSkeleton::SkeletonMemo> VectorEngine::SkeletonMemoFor(uint64_t seq) const
	{
		const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::MemoForHost(host_, seq);
		return fm.Valid() ? fm.memo : std::shared_ptr<VpSkeleton::SkeletonMemo>();
	}

	void VectorEngine::NoteEngineGlobal(uint64_t from, uint64_t to, const float* global, int searchHalvings)
	{
		// A caller without the pair's sample: sampled here (usable does not depend on the picture height).
		NoteEngineGlobal(from, to, global, searchHalvings, global && from != 0 && to > from &&
			MotionRecord::SampleOf(from, to, global, searchHalvings, 0).global.usable);
	}

	void VectorEngine::NoteEngineGlobal(uint64_t from, uint64_t to, const float* global, int searchHalvings, bool usable)
	{
		if (from == 0 || to <= from)
			return;
		GlobalRecord& r = global_[to % kGlobalRing];
		r = GlobalRecord();
		r.from = from;
		r.to = to;   // no producer pair: the slot says so (valid false), an older pair's record is not served for it
		if (!global)
			return;
		double cellX = DejudderPolicy::EngineCellSourcePixels(searchHalvings);
		double cellY = cellX;
		{
			int srcW = 0, srcH = 0;
			{
				std::lock_guard<std::mutex> lock(flowMutex_);
				srcW = flowSize_.sourceW;
				srcH = flowSize_.sourceH;
			}
			if (srcW > 0 && srcH > 0 && searchHalvings >= 0 && searchHalvings <= 4)
			{
				int ew = (srcW + 1) / 2;
				int eh = (srcH + 1) / 2;
				for (int h = 0; h < searchHalvings; ++h)
				{
					ew = (ew + 1) / 2;
					eh = (eh + 1) / 2;
				}
				if (ew > 0 && eh > 0)
				{
					cellX = 4.0 * static_cast<double>(srcW) / static_cast<double>(ew);
					cellY = 4.0 * static_cast<double>(srcH) / static_cast<double>(eh);
				}
			}
		}
		r.epoch = motionValidity.Epoch();
		// Usable as the statistics consumers use it (W1-C4: the pair's one sample, MotionRecord::SampleOf: ambiguity z < 0.9).
		r.valid = usable;
		r.x = cellX * static_cast<double>(global[0]);
		r.y = cellY * static_cast<double>(global[1]);
	}

	// ---- P5a-5: IVectorEngine from today's state ---------------------------------------------------------------------
	uint64_t VectorEngine::LatestVerifiedFieldSeq() const
	{
		VerifiedField field;
		return FieldOf(RecordLive().to, field) ? RecordLive().to : 0;   // the LIVE `to` (a snapshot slot never changes what "latest" means)
	}

	uint64_t VectorEngine::FieldEra() const
	{
		return motionValidity.Epoch();
	}

	bool VectorEngine::FieldOf(uint64_t seq, VerifiedField& out) const
	{
		if (!matcher_ || seq == 0)
			return false;
		// Y1a / Y1b: scan all slots (0 = live, 1..D = snapshot/ahead) keyed by `to`, taking the first that is
		// epoch-current, adjacent, and matcher-backed (matching AheadFieldSeqs) so a stale live slot never shadows
		// a valid snapshot/ahead slot, then evaluate PairServes ONCE on the matched candidate (GF-P4 MUST-11:
		// never double-count ConfirmedCutRefusals across duplicate live/snapshot slots).
		const FieldRecord* matched = nullptr;
		int matchedSlot = -1;
		pl_tex fwd = nullptr;
		pl_tex trust = nullptr;
		pl_tex bwd = nullptr;
		pl_tex cameraAux = nullptr;
		for (size_t i = 0; i < kFieldSlots; ++i)
		{
			const FieldRecord& rec = fields_[i];
			if (rec.from == 0 || rec.to != seq ||
				!MotionValidity::Adjacent(rec.from, rec.to) ||
				!motionValidity.Current(rec.epoch))
				continue;
			pl_tex candidate = nullptr;
			if (i == 0)
			{
				if (matcher_->LiveFieldFrom() != rec.from)
					continue;
				candidate = matcher_->LiveField();
				if (candidate != nullptr)
				{
					trust = matcher_->LiveTrust();
					bwd = matcher_->LiveBwd();
					cameraAux = matcher_->LiveCameraAux();
				}
			}
			else
			{
				if (rec.matcherSlot < 0 || matcher_->SnapFieldFromAt(rec.matcherSlot) != rec.from)
					continue;
				const uint64_t snapTo = matcher_->SnapFieldToAt(rec.matcherSlot);
				if (snapTo != 0 && snapTo != rec.to)
					continue;
				candidate = matcher_->SnapFieldAt(rec.matcherSlot);
				if (candidate != nullptr)
				{
					trust = matcher_->SnapTrustAt(rec.matcherSlot);
					bwd = matcher_->SnapBwdAt(rec.matcherSlot);
					cameraAux = matcher_->SnapCameraAuxAt(rec.matcherSlot);
				}
			}
			if (candidate != nullptr)
			{
				matched = &rec;
				matchedSlot = (i == 0) ? -1 : rec.matcherSlot;
				fwd = candidate;
				break;
			}
		}
		if (!matched || !fwd || !motionValidity.PairServes(matched->from, matched->to, matched->epoch, motionValidity.Epoch()))
			return false;
		out = VerifiedField();
		out.seq = matched->to;
		out.pairFrom = matched->from;
		out.pairTo = matched->to;
		out.fwd = fwd;
		out.bwd = bwd;
		out.trust = trust;
		out.gridW = fwd->params.w;
		out.gridH = fwd->params.h;
		out.blockSize = 16;          // one texel per 16x16 source block (MotionWarp::Field)
		out.scaleToSourcePx = 1.0f;  // the field's vectors are in source px
		// The stamp of the pair's later frame from the bound Indicator (resync on); unbound: the default Stamp.
		motionValidity.StampAt(matched->to, out.stamp);
		out.matcherSlot = matchedSlot;
		out.cameraAux = cameraAux;
		out.auxCellSizePx = matcher_->CameraAuxCellSizePx();
		out.thingId = nullptr;
		out.repairedMask = nullptr;
		return true;
	}

	bool VectorEngine::SceneCameraOf(uint64_t pairTo, VpSceneCamera::SceneCameraRecord& out) const
	{
		out = VpSceneCamera::SceneCameraRecord{};
		if (!matcher_ || pairTo == 0)
			return false;
		const uint64_t epoch = motionValidity.Epoch();
		matcher_->SweepSceneCameraLateCuts(epoch, [this](uint64_t seq) { return motionValidity.IsConfirmedCut(seq); });
		if (!matcher_->SceneCameraOf(pairTo, epoch, out) || !out.valid)
		{
			out = VpSceneCamera::SceneCameraRecord{};
			return false;
		}
		if (out.fromFrame <= 0 || out.toFrame != static_cast<int64_t>(pairTo) ||
			!motionValidity.PairServes(
				static_cast<uint64_t>(out.fromFrame),
				static_cast<uint64_t>(out.toFrame),
				out.streamEra,
				epoch))
		{
			out = VpSceneCamera::SceneCameraRecord{};
			return false;
		}
		return true;
	}

	size_t VectorEngine::AheadFieldSeqs(uint64_t* out, size_t cap) const
	{
		if (!matcher_)
			return 0;
		uint64_t seqs[kFieldSlots];
		size_t count = 0;
		for (size_t i = 0; i < kFieldSlots; ++i)
		{
			const FieldRecord& rec = fields_[i];
			if (rec.from == 0 || rec.to == 0 ||
				!MotionValidity::Adjacent(rec.from, rec.to) ||
				!motionValidity.Current(rec.epoch))
				continue;
			if (i == 0)
			{
				if (matcher_->LiveFieldFrom() != rec.from || matcher_->LiveField() == nullptr)
					continue;
			}
			else
			{
				if (rec.matcherSlot < 0 || matcher_->SnapFieldFromAt(rec.matcherSlot) != rec.from)
					continue;
				const uint64_t snapTo = matcher_->SnapFieldToAt(rec.matcherSlot);
				if (snapTo != 0 && snapTo != rec.to)
					continue;
				if (matcher_->SnapFieldAt(rec.matcherSlot) == nullptr)
					continue;
			}
			// B4 + Z3 parity with FieldOf: non-counting validity filter (never advertises a pair FieldOf will refuse).
			if (motionValidity.SpanStatus(rec.from, rec.to) == MotionValidity::State::SpanState::Invalid ||
				motionValidity.IsConfirmedCut(rec.to))
				continue;
			bool dup = false;
			for (size_t j = 0; j < count; ++j)
				if (seqs[j] == rec.to) { dup = true; break; }
			if (!dup)
				seqs[count++] = rec.to;
		}
		std::sort(seqs, seqs + count);
		const size_t n = (out != nullptr && cap > 0) ? (count < cap ? count : cap) : 0u;
		for (size_t i = 0; i < n; ++i)
			out[i] = seqs[i];
		return n;
	}

	// F2: the engine's seed of the live pair (the camera fit's input; never the guided live field). The same validity,
	// epoch and lifetime rules as FieldOf (the last successful estimate, its epoch current, the matcher's live outputs still
	// that pair's), the same stamp, plus the matcher's own record that the seed fed this estimate. The seed's layout is
	// checked against the live field's grid (never assumed): a texel per 16 x 2^halvings source px, the seed covering the
	// live 16-px grid exactly (ceil(live / 2^halvings) texels per axis).
	bool VectorEngine::SeedFieldOf(uint64_t pairTo, SeedField& out) const
	{
		return SeedFieldFrom(pairTo, false, out);
	}

	bool VectorEngine::SeedFieldFrom(uint64_t pairTo, bool camera, SeedField& out) const
	{
		out = SeedField();   // absence NotSeeded unless the matcher says the live pair was skipped
		const FieldRecord& live = RecordLive();   // Y1b: the seed is LIVE-only (the matcher keeps no snapshot of it)
		if (!matcher_ || pairTo == 0 || live.from == 0 || pairTo != live.to || matcher_->LiveFieldFrom() != live.from ||
			!motionValidity.PairServes(live.from, live.to, live.epoch, motionValidity.Epoch()))
			return false;
		IMatcherView::Seed s;
		if (!(camera ? matcher_->LiveCameraSeed(s) : matcher_->LiveSeed(s)))
		{
			if (s.skipped)
				out.absence = SeedAbsence::Skipped;
			return false;
		}
		if (!s.fwd || !s.bwd)
			return false;
		constexpr int kMaxHalvings = 4;   // 16K; MotionWarp halves while the input is about 1530 lines or taller
		if (s.halvings < 0 || s.halvings > kMaxHalvings || s.gridW <= 0 || s.gridH <= 0 || s.liveGridW <= 0 || s.liveGridH <= 0)
			return false;
		if (s.fwd->params.w != s.gridW || s.fwd->params.h != s.gridH || s.bwd->params.w != s.gridW || s.bwd->params.h != s.gridH)
			return false;
		const int per = 1 << s.halvings;   // live 16-px blocks per seed texel and axis
		if ((s.liveGridW + per - 1) / per != s.gridW || (s.liveGridH + per - 1) / per != s.gridH)
			return false;
		if (!(s.tolerance > 0.0f) || !(s.consistencyPx > 0.0f) || !(s.weightPenalty >= 0.0f))
			return false;
		out = SeedField();
		out.seq = live.to;
		out.pairFrom = live.from;
		out.pairTo = live.to;
		out.fwd = s.fwd;
		out.bwd = s.bwd;
		out.gridW = s.gridW;
		out.gridH = s.gridH;
		out.blockSize = SeedField::kSourceBlockSize * per;
		out.scaleToSourcePx = 2.0f * static_cast<float>(per);   // half-size px of the searching instance -> source px (X axis)
		out.scaleToSourcePxY = out.scaleToSourcePx;              // Y axis (populated per-axis below when source raster is known)
		{
			int srcW = 0, srcH = 0;
			{
				std::lock_guard<std::mutex> lock(flowMutex_);
				srcW = flowSize_.sourceW;
				srcH = flowSize_.sourceH;
			}
			if (srcW > 0 && srcH > 0)
			{
				int ew = (srcW + 1) / 2;
				int eh = (srcH + 1) / 2;
				for (int h = 0; h < s.halvings; ++h)
				{
					ew = (ew + 1) / 2;
					eh = (eh + 1) / 2;
				}
				if (ew > 0 && eh > 0 && (ew + 7) / 8 == s.gridW && (eh + 7) / 8 == s.gridH)
				{
					out.scaleToSourcePx = static_cast<float>(static_cast<double>(srcW) / static_cast<double>(ew));
					out.scaleToSourcePxY = static_cast<float>(static_cast<double>(srcH) / static_cast<double>(eh));
				}
			}
		}
		out.quantumSourcePx = 0.25f * out.scaleToSourcePx;      // camfix R2: the seed is the NVOF engine's own field in those px (its quantum is 0.25 of one)
		out.sourceGridW = s.liveGridW;
		out.sourceGridH = s.liveGridH;
		out.sadTrustMax = s.tolerance;
		out.weightPenalty = s.weightPenalty;
		out.consistencyPx = s.consistencyPx;
		motionValidity.StampAt(live.to, out.stamp);
		return true;
	}

	// P-NVOF-SPLIT (owner decision 2026-12-05): the camera fit reads ONLY unhinted camera-stream pairs. While the producer's camera
	// stream is wanted this never answers from the matcher's shared seed (made from the hinted pair): the matcher converts the pair's
	// camera flow into its own seed textures by the same law (MotionWarp::OpticalFlowBlocks, the pair's camera Flow handed with
	// SetExternalCameraFlow) and SeedFieldFrom builds the SeedField from that, with the same validity, epoch and trust rules as
	// SeedFieldOf. A pair with no camera seed (no camera pair, no session, a skipped pair) = false, never the shared seed.
	// With no camera stream in play (no producer, the fit gated or off) it is always false.
	bool VectorEngine::CameraSeedFieldOf(uint64_t pairTo, SeedField& out) const
	{
		const std::shared_ptr<MotionAhead::Producer> producer = LoopProducer();
		if (!producer || !producer->CameraConsumes())
		{
			out = SeedField();   // no camera stream (no producer, or the fit is gated / off): no camera seed, never the shared hinted one
			return false;
		}
		return SeedFieldFrom(pairTo, true, out);
	}

	bool VectorEngine::GlobalFromEngine() const
	{
		return matcher_ && matcher_->MatcherGlobalFromEngine();
	}

	bool VectorEngine::EngineGlobal(uint64_t seq, GlobalVec& out) const
	{
		out = GlobalVec();
		const GlobalRecord& r = global_[seq % kGlobalRing];
		if (seq == 0 || seq != r.to || !r.valid ||
			!motionValidity.PairServes(r.from, r.to, r.epoch, motionValidity.Epoch()))
			return false;
		out.valid = true;
		out.x = r.x;
		out.y = r.y;
		return true;
	}

	bool VectorEngine::FlowOf(uint64_t seq, FlowView& out) const
	{
		return FlowOfImpl(seq, out, false);
	}

	bool VectorEngine::CameraFlowOf(uint64_t seq, FlowView& out) const
	{
		return FlowOfImpl(seq, out, true);
	}

	std::string VectorEngine::LastFlowMissReason() const
	{
		std::lock_guard<std::mutex> lock(flowMutex_);
		return lastFlowMissReason_;
	}

	bool VectorEngine::FlowOfImpl(uint64_t seq, FlowView& out, bool camera) const
	{
		out = FlowView();
		std::lock_guard<std::mutex> lock(flowMutex_);
		++flowReads_.requests;
		auto absent = [this, camera](unsigned long long& counter) {
			++counter;
			// Not fed (no board): single lease per stream (RA1-M1). Global invalidations (noProducer / invalidated) clear all leases;
			// stream-local misses (noPair / unscaled) evict only leases of the same stream so a missing camera pair never evicts shared.
			const VpSkeleton::QueueWindowBoard* const absentBoard = queueBoard_.load(std::memory_order_acquire);
			if (absentBoard == nullptr)
			{
				const bool dropAll = (&counter == &flowReads_.noProducer || &counter == &flowReads_.invalidated);
				if (dropAll)
				{
					leaseCounters_.droppedSingle += flowLeases_.size();
					flowLeases_.clear();
				}
				else
				{
					for (auto it = flowLeases_.begin(); it != flowLeases_.end();)
					{
						if (std::get<4>(it->first) == camera)
						{
							++leaseCounters_.droppedSingle;
							it = flowLeases_.erase(it);
						}
						else
							++it;
					}
				}
				return false;
			}
			// GF-P4 S8: fed, an absent read still drops EVERY lease when the producer has stopped or a validity / board epoch moved
			// (the old-epoch payloads are never held until a later valid read); a plain miss keeps the window's leases.
			if (flowLeases_.empty())
				return false;
			bool drop = !LoopProducer();
			if (!drop)
			{
				VpSkeleton::QueueWindow absentWin;
				const uint64_t absentBoardEpoch = absentBoard->Read(&absentWin) ? absentWin.epoch : 0;
				const uint64_t absentValidityEpoch = motionValidity.Epoch();
				for (const auto& kv : flowLeases_)
					if (kv.second->validityEpoch != absentValidityEpoch || kv.second->boardEpoch != absentBoardEpoch)
					{
						drop = true;
						break;
					}
			}
			if (drop)
			{
				leaseCounters_.droppedEpoch += flowLeases_.size();
				flowLeases_.clear();
			}
			return false;
		};
		if (!LoopProducer() || motionLowLatencyNoVectors)
		{
			lastFlowMissReason_ = motionLowLatencyNoVectors ? "ll-no-vec" : "no-prod";
			return absent(flowReads_.noProducer);
		}
		if (seq < 2)
		{
			lastFlowMissReason_ = "seq<2";
			return absent(flowReads_.noPair);
		}
		const uint64_t from = seq - 1, to = seq;
		// The one vectors-valid state decides first: a pair across a resync / gap / format change is never served.
		const uint64_t eKept = motionValidity.EpochOfLastKept();
		const uint64_t eNow = motionValidity.Epoch();
		if (!motionValidity.PairServes(from, to, eKept, eNow))   // W1-C2a S2
		{
			if (!motionValidity.PairValid(from, to, eKept, eNow))
				lastFlowMissReason_ = "invalid-epoch";
			else if (motionValidity.SpanStatus(from, to) == MotionValidity::State::SpanState::Invalid)
				lastFlowMissReason_ = "invalid-stamp";
			else
				lastFlowMissReason_ = "invalid-cut";
			return absent(flowReads_.invalidated);
		}
		// The shared pointer is copied out of the slot before anything can Prune it: from here the pair cannot be freed under us.
		// C2a-F 2: a pair of another stream generation is refused (FindCurrent, VectorEngineState.h).
		bool stalePair = false;
		MotionAhead::FlowPtr flow = FindCurrent(from, to, &stalePair);
		if (stalePair)
		{
			lastFlowMissReason_ = "stale";
			return absent(flowReads_.invalidated);
		}
		// P-NVOF-SPLIT: the camera fit reads ONLY its own stream's pair; a pair made without it is "no pair" for the camera.
		if (camera && flow)
			flow = flow->camera;
		if (!flow || flow->gridW <= 0 || flow->gridH <= 0 || flow->halfW <= 0 ||
			flow->forward.size() < static_cast<size_t>(flow->gridW) * static_cast<size_t>(flow->gridH) * 2)
		{
			const auto prod = LoopProducer();
			if (prod)
			{
				const auto ps = prod->GetStats();
				const auto rs = prod->GetRequestStats();
				const std::string p1Why = ReadLastP1AcquireMiss(host_);
				char buf[256] = {};
				std::snprintf(buf, sizeof(buf), "no-pair(e=%d,sub=%llu,p=%llu,d=%llu,m=%llu,p1=%s)",
					motionAheadEngaged ? 1 : 0,
					static_cast<unsigned long long>(prod->LastSubmitted()),
					static_cast<unsigned long long>(ps.pairs),
					static_cast<unsigned long long>(motionAheadP1Deferred.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(rs.p1MissSkipped),
					p1Why.empty() ? "-" : p1Why.c_str());
				lastFlowMissReason_ = buf;
			}
			else
			{
				lastFlowMissReason_ = "no-pair";
			}
			return absent(flowReads_.noPair);
		}
		const int sourceWidth = flowSize_.sourceW;
		const int sourceHeight = flowSize_.sourceH;
		const int targetEngineW = flowSize_.targetEngineW;
		const int targetEngineH = flowSize_.targetEngineH;
		if (sourceWidth <= 0)
		{
			lastFlowMissReason_ = "unscaled";
			return absent(flowReads_.unscaled);
		}
		// GEM-110 (VE-SCALE): when an explicit target engine size was recorded (ServeStatistics / RunDejudderEstimate),
		// never serve a stored pair whose engine dimensions do not match it (e.g. a stale 1080p pair across a 1080p -> 4K switch).
		if (targetEngineW > 0 && targetEngineH > 0 &&
			(flow->halfW != targetEngineW || flow->halfH != targetEngineH))
		{
			lastFlowMissReason_ = "dim-mismatch";
			return absent(flowReads_.unscaled);
		}
		lastFlowMissReason_ = "ok";
		const double scaleX = static_cast<double>(sourceWidth) / flow->halfW;   // horizontal source px per engine px (a ratio, never a constant)
		const double scaleY = (sourceHeight > 0 && flow->halfH > 0)
			? static_cast<double>(sourceHeight) / flow->halfH
			: scaleX;   // vertical source px per engine px; falls back to scaleX for legacy width-only callers
		const LeaseKey key(from, to, scaleX, scaleY, camera);
		// ---- QKP slice E: the lease window (design s9.3) ----
		const uint64_t validityEpoch = motionValidity.Epoch();
		const VpSkeleton::QueueWindowBoard* const board = queueBoard_.load(std::memory_order_acquire);
		VpSkeleton::QueueWindow win;
		const bool fed = board != nullptr && board->Read(&win);
		const uint64_t boardEpoch = fed ? win.epoch : 0;
		for (const auto& kv : flowLeases_)
			if (kv.second->validityEpoch != validityEpoch || kv.second->boardEpoch != boardEpoch)
			{
				leaseCounters_.droppedEpoch += flowLeases_.size();   // an invalidation drops every lease (VE-T3)
				flowLeases_.clear();
				break;
			}
		if (fed)
		{
			// The SAME bound as the frame memo: frames older than current - back leave (back = H + max(R, P), derived, no constant).
			const uint64_t floorSeq = win.current > win.back ? win.current - win.back : 0;
			for (auto it = flowLeases_.begin(); it != flowLeases_.end();)
			{
				if (it->second->to < floorSeq)
				{
					++leaseCounters_.evictedWindow;
					it = flowLeases_.erase(it);
				}
				else
					++it;
			}
		}
		else
			for (auto it = flowLeases_.begin(); it != flowLeases_.end();)
			{
				// RA1-M1: single lease per stream (shared vs camera), so CameraFlowOf never evicts the shared FlowOf lease.
				if (std::get<4>(it->first) == camera && it->first != key)
				{
					++leaseCounters_.droppedSingle;
					it = flowLeases_.erase(it);
				}
				else
					++it;
			}
		// The P2 slot must still hold the pair: a pruned pair drops its lease (a lease never extends P2 retention, VE-T6).
		for (auto it = flowLeases_.begin(); it != flowLeases_.end();)
		{
			if (!FindCurrent(it->second->from, it->second->to))
			{
				++leaseCounters_.droppedPruned;
				it = flowLeases_.erase(it);
			}
			else
				++it;
		}
		std::shared_ptr<FlowLease>& slot = flowLeases_[key];
		if (!slot || slot->flow != flow)
		{
			auto lease = std::make_shared<FlowLease>();
			++flowReads_.conversions;   // W1-C3: once per pair id (a repeated FlowOf of the same pair reuses the lease)
			lease->computes = &flowTrustComputes_;
			lease->fbErrorRecomputes = &flowFbErrorRecomputes_;
			lease->costWeightRecomputes = &flowCostWeightRecomputes_;
			lease->flow = flow;
			lease->from = from;
			lease->to = to;
			lease->scaleX = scaleX;
			lease->scaleY = scaleY;
			lease->validityEpoch = validityEpoch;
			lease->boardEpoch = boardEpoch;
			const size_t cells = static_cast<size_t>(flow->gridW) * static_cast<size_t>(flow->gridH);
			lease->x.resize(cells);
			lease->y.resize(cells);
			for (size_t i = 0; i < cells; ++i)
			{
				lease->x[i] = static_cast<float>(flow->forward[i * 2] / 32.0 * scaleX);
				lease->y[i] = static_cast<float>(flow->forward[i * 2 + 1] / 32.0 * scaleY);
			}
			slot = std::move(lease);
			if (!camera && flow->globalSet && OpticalFlowTrust::GlobalUsable(flow->global[0]) && to > from)
			{
				char pairLogBuf[8] = {};
				if (GetEnvironmentVariableA("VP_TEST_LOG_PAIR_MOTION", pairLogBuf, sizeof(pairLogBuf)) > 0 && pairLogBuf[0] == '1')
				{
					const double periods = static_cast<double>(to - from);
					const double gx = 4.0 * scaleX * static_cast<double>(flow->global[0][0]) / periods;
					const double gy = 4.0 * scaleY * static_cast<double>(flow->global[0][1]) / periods;
					DebugLog::Log("VP_TEST_PAIR seq=%llu->%llu gx=%.2f gy=%.2f",
						static_cast<unsigned long long>(from),
						static_cast<unsigned long long>(to),
						gx,
						gy);
				}
			}
		}
		const std::shared_ptr<FlowLease>& flowLease_ = slot;
		out.x = flowLease_->x.data();
		out.y = flowLease_->y.data();
		out.gridW = flow->gridW;
		out.gridH = flow->gridH;
		out.blockSize = 4.0 * scaleX;   // a cell is 4 x 4 engine px
		out.blockSizeY = 4.0 * scaleY;
		// The original payload, not a copy: the lease keeps `flow` (and so these arrays) alive while the pair is inside the lease window
		// (until it leaves it or an invalidation; no board: until the next FlowOf of another pair).
		const size_t flowCells = static_cast<size_t>(flow->gridW) * static_cast<size_t>(flow->gridH);
		out.rawForward = flow->forward.data();
		out.rawBackward = flow->backward.size() >= flowCells * 2 ? flow->backward.data() : nullptr;
		out.forwardCost = flow->forwardCost.size() >= flowCells ? flow->forwardCost.data() : nullptr;
		out.backwardCost = flow->backwardCost.size() >= flowCells ? flow->backwardCost.data() : nullptr;
		out.rawUnitsPerEnginePx = 32.0;
		out.enginePxToSource = scaleX;
		out.enginePxToSourceY = scaleY;
		out.cellEnginePx = 4;
		out.engineW = flow->halfW;
		out.engineH = flow->halfH;
		out.from = from;
		out.to = to;
		// W1-C3: the producer's extras as they are (worked out once on its worker), never recomputed here.
		out.haveGlobal = flow->globalSet;
		out.globalGeneral = flow->globalGeneral;
		for (int d = 0; d < 2; ++d)
			for (int k = 0; k < 4; ++k)
			{
				out.global[d][k] = flow->global[d][k];
				out.second[d][k] = flow->second[d][k];
			}
		const int expectedBlocksX = (flow->halfW + MotionAhead::Flow::kBlockPx - 1) / MotionAhead::Flow::kBlockPx;
		const int expectedBlocksY = (flow->halfH + MotionAhead::Flow::kBlockPx - 1) / MotionAhead::Flow::kBlockPx;
		const size_t expectedBlocks = (expectedBlocksX > 0 && expectedBlocksY > 0)
			? static_cast<size_t>(expectedBlocksX) * static_cast<size_t>(expectedBlocksY)
			: size_t(0);
		if (expectedBlocks > 0 && flow->blocksX == expectedBlocksX && flow->blocksY == expectedBlocksY)
		{
			if (flow->costWeight.size() == expectedBlocks)
			{
				out.costWeight = flow->costWeight.data();
				out.blocksX = flow->blocksX;
				out.blocksY = flow->blocksY;
			}
			if (flow->costWeightBackward.size() == expectedBlocks)
			{
				out.costWeightBackward = flow->costWeightBackward.data();
				out.blocksX = flow->blocksX;
				out.blocksY = flow->blocksY;
			}
		}
		out.fbError = (flowCells > 0 && flow->fbError.size() == flowCells) ? flow->fbError.data() : nullptr;
		out.fbErrorBackward = (flowCells > 0 && flow->fbErrorBackward.size() == flowCells) ? flow->fbErrorBackward.data() : nullptr;
		out.extrasBlockPx = MotionAhead::Flow::kBlockPx;
		out.extrasCellPx = NvOpticalFlow::Engine::Grid;
		out.extrasUnitsPerEnginePx = 32.0;   // FbError reads S10.5
		out.lumaFrom = flow->lumaFrom;   // R3: shared planes, null when the camera fit was not consuming
		out.lumaTo = flow->lumaTo;
		out.trustMemo = flowLease_.get();   // valid for the view's life: the pair stays leased until it leaves the window or an invalidation
		++flowReads_.served;
		return true;
	}

	// W1-C3: the pair's cell trust, computed once per (direction, tolerance) for as long as this lease is the engine's current one (a
	// FlowOf of another pair replaces the lease and drops the memo: the memo is per single lease, not per pair) (the same OpticalFlowTrust
	// functions as every consumer used to call itself: the producer's CostWeights / FbError when it worked them out, else the same maths on the raw fields).
	const float* VectorEngine::FlowLease::Trust(float toleranceEnginePx, bool backward) const
	{
		std::lock_guard<std::mutex> lock(trustMutex);
		for (const TrustEntry& e : trusts)
			// bit-exact: one entry per value, a NaN included (the list stays bounded)
			if (e.backward == backward && std::memcmp(&e.tolerance, &toleranceEnginePx, sizeof(float)) == 0)
				return e.ok ? e.trust.data() : nullptr;
		trusts.emplace_back();
		TrustEntry& entry = trusts.back();
		entry.tolerance = toleranceEnginePx;
		entry.backward = backward;
		std::vector<float>& trust = entry.trust;
		bool& trustOk = entry.ok;
		if (computes)
			computes->fetch_add(1, std::memory_order_relaxed);
		if (!flow)
			return nullptr;
		const MotionAhead::Flow& f = *flow;
		const size_t cells = static_cast<size_t>(f.gridW > 0 ? f.gridW : 0) * static_cast<size_t>(f.gridH > 0 ? f.gridH : 0);
		const int grid = NvOpticalFlow::Engine::Grid;
		const int blockPx = MotionAhead::Flow::kBlockPx;
		const int blocksX = (f.halfW + blockPx - 1) / blockPx, blocksY = (f.halfH + blockPx - 1) / blockPx;
		std::vector<float> blockCostLocal, cellErrorLocal;
		// Both directions reuse the producer's precomputed CostWeights / FbError when present (costWeight/fbError for forward;
		// costWeightBackward/fbErrorBackward for backward), falling back to a one-time local compute only when absent.
		const std::vector<int16_t>& vec = backward ? f.backward : f.forward;
		const std::vector<int16_t>& other = backward ? f.forward : f.backward;
		const std::vector<uint8_t>& cost = backward ? f.backwardCost : f.forwardCost;
		if (cells == 0 || vec.size() < cells * 2 || other.size() < cells * 2 || cost.size() < cells)
			return nullptr;
		const size_t expectedBlocks = (blocksX > 0 && blocksY > 0)
			? static_cast<size_t>(blocksX) * static_cast<size_t>(blocksY)
			: size_t(0);
		const std::vector<float>& preCost = backward ? f.costWeightBackward : f.costWeight;
		const std::vector<float>* blockCost = &preCost;
		if (expectedBlocks == 0 || f.blocksX != blocksX || f.blocksY != blocksY || preCost.size() != expectedBlocks)
		{
			if (costWeightRecomputes)
				costWeightRecomputes->fetch_add(1, std::memory_order_relaxed);
			if (!OpticalFlowTrust::CostWeights(cost, f.gridW, f.gridH, grid, blockPx, blocksX, blocksY, blockCostLocal))
				return nullptr;
			blockCost = &blockCostLocal;
		}
		const std::vector<float>& preErr = backward ? f.fbErrorBackward : f.fbError;
		const std::vector<float>* cellError = &preErr;
		if (cells == 0 || preErr.size() != cells)
		{
			if (fbErrorRecomputes)
				fbErrorRecomputes->fetch_add(1, std::memory_order_relaxed);
			if (!OpticalFlowTrust::FbError(vec, other, f.gridW, f.gridH, grid, cellErrorLocal))
				return nullptr;
			cellError = &cellErrorLocal;
		}
		trustOk = OpticalFlowTrust::CellTrust(*blockCost, blocksX, blocksY, *cellError, f.gridW, f.gridH, grid, blockPx, toleranceEnginePx, trust);
		return trustOk ? trust.data() : nullptr;
	}

	VectorEngine::LeaseCounters VectorEngine::Leases() const
	{
		std::lock_guard<std::mutex> lock(flowMutex_);
		LeaseCounters c = leaseCounters_;
		c.live = flowLeases_.size();
		const VpSkeleton::QueueWindowBoard* const board = queueBoard_.load(std::memory_order_acquire);
		VpSkeleton::QueueWindow win;
		c.window = (board != nullptr && board->Read(&win)) ? win.back : 0;
		return c;
	}

	std::string VectorEngine::LeaseWindowLine() const
	{
		const VpSkeleton::QueueWindowBoard* const board = queueBoard_.load(std::memory_order_acquire);
		VpSkeleton::QueueWindow win;
		if (board == nullptr || !board->Read(&win))
			return "vector lease window not fed";   // VE-T5: the single lease, engaged
		const int keptBehind = PairsKeptBehind();
		const int ringMaxLead = MotionAhead::kP2RingPairs - keptBehind;
		if (win.back > keptBehind || win.ahead > ringMaxLead)
			return "vector lease window capped by the P2 ring: behind " + std::to_string(keptBehind) +
				" / ahead " + std::to_string(ringMaxLead);   // VE-P2-RETENTION (102b, L-B4)
		return std::string();
	}

	VectorEngine::FlowReadCounters VectorEngine::FlowReads() const
	{
		std::lock_guard<std::mutex> lock(flowMutex_);
		FlowReadCounters r = flowReads_;
		r.trustComputes = flowTrustComputes_.load(std::memory_order_relaxed);
		r.fbErrorRecomputes = flowFbErrorRecomputes_.load(std::memory_order_relaxed);
		r.costWeightRecomputes = flowCostWeightRecomputes_.load(std::memory_order_relaxed);
		return r;
	}

	bool VectorEngine::PairSpansSlip(uint64_t from, uint64_t to) const
	{
		constexpr uint64_t kLongestKnownSpan = 64;
		if (from == 0 || to <= from || to - from > kLongestKnownSpan)
			return true;
		// No estimate in the current epoch (live or ahead): where its run starts is unknown.
		bool hasCurrentField = false;
		for (size_t i = 0; i < kFieldSlots; ++i)
		{
			if (fields_[i].from != 0 && motionValidity.Current(fields_[i].epoch))
			{
				hasCurrentField = true;
				break;
			}
		}
		if (!hasCurrentField || eraFirstFrom_ == 0 || from < eraFirstFrom_)
			return true;
		for (uint64_t k = from; k < to; ++k)
			if (!motionValidity.PairValidAt(k, k + 1))
				return true;
		return false;
	}
	// ---- W2-C5b: the on-demand estimate entry -------------------------------------------------------------------------

	OnDemand::PairFuture VectorEngine::RequestPair(OnDemand::PairRequest request)
	{
		using OnDemand::Status;
		{
			std::lock_guard<std::mutex> lock(onDemandMutex_);
			++onDemand_.requests;
			// Every outcome is counted once, by AwaitPair (served + fromSlot + late + unavailable + noBudget == the awaited
			// requests); `gated` is a breakdown of `unavailable` (the C1 state gate said no).
			if (!OnDemandStateOn())
			{
				++onDemand_.gated;
				return OnDemand::PairFuture::Answered(Status::Unavailable);
			}
			if (request.budgetMs <= 0.0)
				return OnDemand::PairFuture::Answered(Status::NoBudget);
		}
		const std::shared_ptr<MotionAhead::Producer> producer = LoopProducer();
		if (!producer || !producer->Running())
			return OnDemand::PairFuture::Answered(Status::Unavailable);   // counted by AwaitPair
		return producer->Request(std::move(request));
	}

	MotionAhead::FlowPtr VectorEngine::AwaitPair(const OnDemand::PairFuture& future, double waitMs, FallbackCatalog::NoPairCause& cause)
	{
		using OnDemand::Status;
		using FallbackCatalog::NoPairCause;
		const auto start = OnDemand::Clock::now();
		const bool answered = future.WaitFor(waitMs);
		const double waited = OnDemand::MsBetween(start, OnDemand::Clock::now());
		std::lock_guard<std::mutex> lock(onDemandMutex_);
		onDemand_.lastWaitMs = waited;
		if (!answered)
		{
			future.Abandon();   // the worker skips it before any GPU work
			if (future.Valid())
			{
				++onDemand_.late;
				cause = NoPairCause::OnDemandLate;
			}
			else
			{
				++onDemand_.unavailable;
				cause = NoPairCause::OnDemandUnavailable;
			}
			return nullptr;
		}
		OnDemand::PairResult result = future.Get();
		switch (result.status)
		{
		case Status::Ready:
		case Status::FromSlot:
			if (result.flow)
			{
				++(result.status == Status::Ready ? onDemand_.served : onDemand_.fromSlot);
				onDemand_.waitMsSum += waited;
				cause = NoPairCause::None;
				return result.flow;
			}
			break;
		case Status::Late:
			++onDemand_.late;
			cause = NoPairCause::OnDemandLate;
			return nullptr;
		case Status::NoBudget:
			++onDemand_.noBudget;
			cause = NoPairCause::OnDemandNoBudget;
			return nullptr;
		default:
			break;
		}
		++onDemand_.unavailable;
		cause = NoPairCause::OnDemandUnavailable;
		return nullptr;
	}

	VectorEngine::OnDemandCounters VectorEngine::OnDemandReads() const
	{
		std::lock_guard<std::mutex> lock(onDemandMutex_);
		OnDemandCounters out = onDemand_;
		out.renderMs = onDemandBudget_.RenderMs();
		return out;
	}

	// ---- W2-C5b commit 4: the dequeue issues, the estimate fills ------------------------------------------------------

	void VectorEngine::NoteOnDemandCycle(double sourceHz, double dequeueWaitMs)
	{
		const auto now = OnDemand::Clock::now();
		std::lock_guard<std::mutex> lock(onDemandMutex_);
		++onDemandCycles_;
		double renderMs = 0.0;
		if (onDemandCycleKnown_ && OnDemand::RenderSample(OnDemand::MsBetween(onDemandLastCycle_, now), dequeueWaitMs,
			onDemandCycleWaitMs_, sourceHz, renderMs))
			onDemandBudget_.Note(renderMs);
		onDemandLastCycle_ = now;
		onDemandCycleKnown_ = true;
		onDemandCycleWaitMs_ = 0.0;
	}

	double VectorEngine::OnDemandBudgetMs(double sourceHz) const
	{
		std::lock_guard<std::mutex> lock(onDemandMutex_);
		return onDemandBudget_.BudgetMs(sourceHz);
	}

	bool VectorEngine::OnDemandConsumerActive()
	{
		std::lock_guard<std::mutex> lock(onDemandMutex_);
		const bool active = onDemandCycles_ - onDemandConsumerCycle_ <= kConsumerIdleCycles;
		if (!active)
			++onDemand_.idleSkips;
		return active;
	}

	void VectorEngine::IssueOnDemand(OnDemand::PairRequest request)
	{
		OnDemand::PairFuture replaced;
		const uint64_t from = request.from, to = request.to;
		const double budgetMs = request.budgetMs;
		{
			std::lock_guard<std::mutex> lock(onDemandMutex_);
			if (onDemandPending_.active)
			{
				replaced = onDemandPending_.future;
				++onDemand_.unclaimed;
			}
			onDemandPending_ = OnDemandPendingRequest();
			++onDemand_.issued;
			onDemand_.budgetMs = budgetMs;
		}
		if (replaced.Valid())
			replaced.Abandon();   // the worker skips it before any GPU work when it has not taken it yet
		const auto issued = OnDemand::Clock::now();
		OnDemand::PairFuture future = RequestPair(std::move(request));   // outside onDemandMutex_ (RequestPair takes it)
		std::lock_guard<std::mutex> lock(onDemandMutex_);
		onDemandPending_.active = true;
		onDemandPending_.from = from;
		onDemandPending_.to = to;
		onDemandPending_.future = std::move(future);
		onDemandPending_.issued = issued;
		onDemandPending_.budgetMs = budgetMs;
	}

	MotionAhead::FlowPtr VectorEngine::OnDemandFill(MotionAhead::FlowPtr ahead, uint64_t from, uint64_t to, bool allowed,
		FallbackCatalog::NoPairCause& cause)
	{
		using FallbackCatalog::NoPairCause;
		cause = NoPairCause::None;
		OnDemand::PairFuture future;
		bool match = false;
		double leftMs = 0.0;
		{
			std::lock_guard<std::mutex> lock(onDemandMutex_);
			onDemandConsumerCycle_ = onDemandCycles_;
			onDemandLast_.from = from;
			onDemandLast_.to = to;
			onDemandLast_.served = false;
			onDemandLast_.cause = NoPairCause::None;
			if (onDemandPending_.active)
			{
				match = onDemandPending_.from == from && onDemandPending_.to == to;
				if (match || onDemandPending_.to <= to)   // this pair's request, or one for an older pair: claimed / dropped now
				{
					future = onDemandPending_.future;
					leftMs = onDemandPending_.budgetMs - OnDemand::MsBetween(onDemandPending_.issued, OnDemand::Clock::now());
					if (!match || ahead || !allowed)
						++(match && ahead ? onDemand_.aheadCovered : onDemand_.unclaimed);
					onDemandPending_ = OnDemandPendingRequest();
				}
				// else: a request for a LATER pair (the dequeue ran ahead of this estimate) stays pending
			}
			if (!ahead && !match && allowed && onDemandUncachedPair_.active && onDemandUncachedPair_.from == from &&
				onDemandUncachedPair_.to == to)
			{
				cause = NoPairCause::OnDemandUncached;   // not asked: the frames were not analysed at the dequeue (visible, not Missing)
				onDemandLast_.cause = cause;
			}
			if (onDemandUncachedPair_.active && onDemandUncachedPair_.to <= to)
				onDemandUncachedPair_.active = false;
		}
		if (ahead || !match || !allowed)
		{
			if (future.Valid())
				future.Abandon();
			return ahead;
		}
		const auto start = OnDemand::Clock::now();
		MotionAhead::FlowPtr flow = AwaitPair(future, leftMs, cause);
		const double waited = OnDemand::MsBetween(start, OnDemand::Clock::now());
		unsigned long long late = 0;
		{
			std::lock_guard<std::mutex> lock(onDemandMutex_);
			onDemandCycleWaitMs_ += waited;
			onDemandLast_.served = flow != nullptr;
			onDemandLast_.cause = cause;
			late = onDemand_.late;
		}
		// Visible, never silent: the matcher stands in (the no-pair cause reaches Ctrl+I / Config status); the log names it.
		if (cause == NoPairCause::OnDemandLate && (late == 1 || late % 10 == 0))
			DebugLog::Log("Motion on demand: pair %llu -> %llu not ready within the frame budget (%.2f ms left of the deadline); "
				"the block searches ran; %llu late", static_cast<unsigned long long>(from), static_cast<unsigned long long>(to),
				leftMs, late);
		return flow;
	}

	bool VectorEngine::OnDemandServed(uint64_t from, uint64_t to) const
	{
		std::lock_guard<std::mutex> lock(onDemandMutex_);
		return onDemandLast_.served && onDemandLast_.from == from && onDemandLast_.to == to;
	}

	FallbackCatalog::NoPairCause VectorEngine::OnDemandLastCause() const
	{
		std::lock_guard<std::mutex> lock(onDemandMutex_);
		return onDemandLast_.cause;
	}

	void VectorEngine::NoteOnDemandGapServed()
	{
		std::lock_guard<std::mutex> lock(onDemandMutex_);
		++onDemand_.gapServed;
	}

	void VectorEngine::StageOnDemand(OnDemandStaged staged)
	{
		staged.active = true;
		OnDemandStaged old;
		{
			std::lock_guard<std::mutex> lock(onDemandStagedMutex_);
			std::swap(old, onDemandStaged_);
			onDemandStaged_ = std::move(staged);
		}
		// `old` (a stage never posted) is released here, outside the small mutex.
	}

	bool VectorEngine::TakeStagedOnDemand(OnDemandStaged& out)
	{
		std::lock_guard<std::mutex> lock(onDemandStagedMutex_);
		if (!onDemandStaged_.active)
			return false;
		out = std::move(onDemandStaged_);
		onDemandStaged_ = OnDemandStaged();
		return true;
	}

	void VectorEngine::NoteOnDemandUncached(uint64_t from, uint64_t to)
	{
		std::lock_guard<std::mutex> lock(onDemandMutex_);
		++onDemand_.uncached;
		onDemandUncachedPair_.from = from;
		onDemandUncachedPair_.to = to;
		onDemandUncachedPair_.active = true;
	}

	std::string VectorEngine::OnDemandStatusSegment() const
	{
		const OnDemandCounters c = OnDemandReads();
		if (c.issued == 0 && c.uncached == 0 && c.idleSkips == 0)
			return std::string();
		char line[200];
		std::snprintf(line, sizeof(line), "on demand: issued %llu, served %llu, late %llu, no budget %llu, uncached %llu",
			c.issued, c.served, c.late, c.noBudget, c.uncached);
		return line;
	}

	std::string VectorEngine::P2CpuFormStatusSegment() const
	{
		const unsigned long long declined = P2CpuFormDeclined();
		if (declined == 0)
			return std::string();
		return "P2 CPU form served " + std::to_string(P2CpuFormServed()) + ", declined " + std::to_string(declined) +
			" (last: " + P2CpuFormLastDecline() + ")";
	}

	bool VectorEngine::OfferMatcherPlanes(uint64_t seq, const void* luma, const void* chroma, bool fullRange, bool keepForSlot) const
	{
		if (seq == 0 || luma == nullptr || host_ == nullptr || Vpv::Hub::ExtensionHub::Instance().OriginalPathway(host_))
			return false;
		Vpv::Capture::SourcePlaneSet s;
		s.seq = seq;
		s.generation = kMatcherOfferGeneration;
		s.planes = chroma != nullptr ? 2 : 1;
		s.tex[0] = static_cast<pl_tex>(luma);
		s.tex[1] = static_cast<pl_tex>(chroma);
		s.components[0] = 1;
		s.components[1] = chroma != nullptr ? 2 : 0;
		s.repr.levels = fullRange ? PL_COLOR_LEVELS_FULL : PL_COLOR_LEVELS_LIMITED;
		s.rgb = false;
		s.fullRange = fullRange;
		s.origin = "matcher upload";
		Vpv::Capture::SourcePlanes::PopulateMatcherDefaults(host_, s);
		if (!Vpv::Capture::SourcePlanes::Offer(host_, s))
			return false;
		if (keepForSlot)
			Vpv::Capture::SourcePlanes::KeepOfferedForSlot(host_, seq, kMatcherOfferGeneration);
		{
			// Remembered for the next render frame, where this frame is A and its product (keepFrames 1) is read without a new offer.
			std::lock_guard<std::mutex> lock(matcherOffers_->m);
			MatcherOfferLog::Entry* e = nullptr;
			for (MatcherOfferLog::Entry& known : matcherOffers_->entries)
				if (known.seq == seq)
					e = &known;   // a second offer of one frame (B again as the ahead pair's B) refreshes its entry
			if (e == nullptr)
			{
				e = &matcherOffers_->entries[matcherOffers_->next];
				matcherOffers_->next = (matcherOffers_->next + 1) % MatcherOfferLog::kEntries;
			}
			e->seq = seq;
			e->fullRange = fullRange;
		}
		// The P1 owner fill is registered from the largest source luma size: told here too, so the first estimate (before the first
		// Entrance) finds the owner instead of a transient NoOwnerFill.
		Vpv::FrameAnalysis::NoteP1GpuSourceLuma(host_, uint32_t(s.tex[0]->params.w), uint32_t(s.tex[0]->params.h));
		return true;
	}

	void VectorEngine::NoteMatcherEpoch(uint64_t epoch) const
	{
		std::lock_guard<std::mutex> lock(matcherOffers_->m);
		if (matcherOffers_->epochKnown && matcherOffers_->epoch == epoch)
			return;
		for (MatcherOfferLog::Entry& e : matcherOffers_->entries)
			e = MatcherOfferLog::Entry();
		matcherOffers_->next = 0;
		matcherOffers_->epoch = epoch;
		matcherOffers_->epochKnown = true;
	}

	MatcherPyramid::Source VectorEngine::MatcherPyramidSource(const char* namedException) const
	{
		const void* memoHost = host_;
		const std::string exception = namedException != nullptr ? std::string(namedException) : std::string();
		const std::shared_ptr<MatcherOfferLog> offers = matcherOffers_;
		return [memoHost, exception, offers](const MatcherPyramid::Request& q) -> MatcherPyramid::Level
		{
			MatcherPyramid::Level out;   // NotConfigured
			const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::MemoForHost(memoHost, q.seq);
			if (!fm.Valid() || q.lumaTex == nullptr || q.level < 1 || q.level > 6)
				return out;
			out.state = MatcherPyramid::Level::State::Unavailable;
			// The named exceptions (plan (b), U3): the product is made from the shared P13 luma plane; a matcher luma that is not
			// one (native RGB structure luma, DV unpack output) keeps the matcher's own pyramid, shown with this cause.
			if (!exception.empty())
			{
				out.cause = "named exception: " + exception;
				return out;
			}
			// MED-2: the offer table first (no memo entry): an Acquire of a seq not yet offered would cache its decline for the
			// whole render frame and refuse every later P13 reader of that frame.
			const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> offered = Vpv::Capture::SourcePlanes::Find(memoHost, q.seq);
			if (offered && offered->generation == kMatcherOfferGeneration)
			{
				// B (or the ahead pair's B / C): the matcher offered its own upload of this frame in this render frame.
				const VpSkeleton::AcquireResult plane = fm.memo->Acquire(VpSkeleton::kP13SourceRing, q.seq, VpSkeleton::AcquireForm::Gpu);
				if (!plane.Ok() || !plane.gpu.Valid())
				{
					const std::string why = fm.memo->LastFallbackCause(VpSkeleton::kP13SourceRing);
					out.cause = why.empty() ? std::string("no shared source luma for this frame") : why;
					return out;
				}
				if (plane.gpu.resource != q.lumaTex)
				{
					out.cause = "named exception: the matcher's luma is not the shared source plane";
					return out;
				}
				const Vpv::Capture::SourcePlaneSet* facts = Vpv::Capture::SourcePlanes::FactsOf(plane);
				if (facts == nullptr || facts->fullRange != q.fullRange)
				{
					out.cause = "range differs from the shared plane";   // MED-3: the product's level-1 codes would differ from the matcher's
					return out;
				}
			}
			else
			{
				// A: the render frame's own seq is never offered by the matcher (the frame's P13 stays the Entrance image for every
				// later reader, as at base); its levels are the product made when it was the last pair's B (keepFrames 1), identified
				// by the matcher's earlier offer of the same seq and range.
				bool known = false, range = false;
				{
					std::lock_guard<std::mutex> lock(offers->m);
					for (const MatcherOfferLog::Entry& e : offers->entries)
						if (e.seq == q.seq)
						{
							known = true;
							range = e.fullRange;
						}
				}
				if (!known)
				{
					// The first pair after a start, a seek, a gap or a resync (its A was never a B), or an offer the table refused.
					out.cause = "first pair after a start or a gap: A has no kept product yet";
					return out;
				}
				if (range != q.fullRange)
				{
					out.cause = "range differs from the shared plane";
					return out;
				}
			}
			const VpSkeleton::AcquireResult r = fm.memo->Acquire(VpSkeleton::kP1HalfLuma, q.seq, VpSkeleton::AcquireForm::Gpu,
				VpFrameAnalysis::P1Gpu::MatcherPyramidKey(static_cast<uint8_t>(q.level)));
			if (!r.Ok() || !r.gpu.Valid() || r.gpu.resource == nullptr)
			{
				const std::string why = fm.memo->LastFallbackCause(VpSkeleton::kP1HalfLuma);
				out.cause = why.empty() ? std::string(VpSkeleton::Token(r.cause)) : why;
				return out;
			}
			out.state = MatcherPyramid::Level::State::Product;
			out.tex = r.gpu.resource;
			// The texture must outlive this call: the handle's keepAlive (the memo spot) is held with the pin.
			out.pin = std::make_shared<std::pair<std::shared_ptr<const void>, std::shared_ptr<void>>>(r.pin, r.gpu.keepAlive);
			return out;
		};
	}

	std::string VectorEngine::ProducerStatusSegment() const
	{
		std::string out;
		auto append = [&out](const std::string& seg) {
			if (seg.empty())
				return;
			if (!out.empty())
				out += "; ";
			out += seg;
		};
		if (motionProducer)
		{
			const MotionAhead::Producer::RequestStats s = motionProducer->GetRequestStats();
			if (s.ringMisses != 0)
				append("engine-luma ring misses " + std::to_string(s.ringMisses) + " (last: " + s.lastRingMiss + ")");
			if (s.p1OwnReads != 0)   // L-B4-P1-COUNTERS-NO-CONSUMER: the P1 read missed and the producer read the frame itself (never silent)
			{
				append("engine luma read directly (P1 not available) " + std::to_string(s.p1OwnReads) + " of " +
					std::to_string(s.p1OwnReads + s.p1Reads) + " frames");
			}
			if (s.p1Released != 0)   // R22: frame invalidated/flushed before or mid-P1 fill; skipped without private decode (never silent)
				append("P1 flushed/released skips " + std::to_string(s.p1Released));
			if (s.p1MissSkipped != 0)   // MOA-1: a bound P1 missed (not available at read); the pair is skipped, no private decode
				append("P1 miss: " + std::to_string(s.p1MissSkipped) + " pair(s) skipped");
			const MotionAhead::Producer::Stats ps = motionProducer->GetStats();
			if (ps.behind)
			{
				char buf[160];
				std::snprintf(buf, sizeof(buf), "vector producer: behind (service %.1f ms > period %.1f ms; late %llu)",
					ps.serviceEmaMs, ps.periodMs, ps.late);
				append(buf);
			}
		}
		if (const std::shared_ptr<MotionAhead::MotionFeed> feed = std::atomic_load(&motionFeed_))
			append(feed->StatusSegment());
		// BBP-A-COUNTS-CTRLALTD: the P2 CPU form's declines (Config status / Ctrl+Alt+D), shown with or without a producer.
		append(P2CpuFormStatusSegment());
		const unsigned long long deferred = motionAheadP1Deferred.load(std::memory_order_relaxed);
		if (deferred > 0)
		{
			const uint64_t lastSeq = motionAheadP1LastDeferredSeq.load(std::memory_order_relaxed);
			const unsigned long long maxStreak = motionAheadP1DeferMaxStreak.load(std::memory_order_relaxed);
			const unsigned long long epochDef = motionAheadP1DeferredEpoch.load(std::memory_order_relaxed);
			const unsigned long long laneDef = motionAheadP1DeferredLaneWait.load(std::memory_order_relaxed);
			append("NVOF ahead deferred (waiting for P1) " + std::to_string(deferred) +
				" (last seq " + std::to_string(lastSeq) + ", max streak " + std::to_string(maxStreak) +
				", epoch " + std::to_string(epochDef) + ", lane " + std::to_string(laneDef) + ")");
		}
		const unsigned long long shallowBack = vectorShallowBackwardPairs.load(std::memory_order_relaxed);
		if (shallowBack > 0)
			append("ForwardShallow backward pairs served " + std::to_string(shallowBack));
		return out;
	}

	void VectorEngine::NoteP2CpuFormRead(bool served) const
	{
		(served ? p2CpuFormServed_ : p2CpuFormDeclined_).fetch_add(1, std::memory_order_relaxed);
	}

	void VectorEngine::NoteP2CpuFormRead(bool served, const std::string& why) const
	{
		if (!served)
		{
			std::lock_guard<std::mutex> lock(p2CpuFormWhyMutex_);
			p2CpuFormLastWhy_ = why;
		}
		NoteP2CpuFormRead(served);
	}

	std::string VectorEngine::P2CpuFormLastDecline() const
	{
		std::lock_guard<std::mutex> lock(p2CpuFormWhyMutex_);
		return p2CpuFormLastWhy_;
	}

	unsigned long long VectorEngine::P2CpuFormServed() const
	{
		return p2CpuFormServed_.load(std::memory_order_relaxed);
	}

	void VectorEngine::NoteFlowSourceSize(int width, int height, int targetEngineW, int targetEngineH)
	{
		std::lock_guard<std::mutex> lock(flowMutex_);
		flowSize_.sourceW = width > 0 ? width : 0;
		flowSize_.sourceH = height > 0 ? height : 0;
		const bool haveTarget = targetEngineW > 0 && targetEngineH > 0;
		flowSize_.targetEngineW = haveTarget ? targetEngineW : 0;
		flowSize_.targetEngineH = haveTarget ? targetEngineH : 0;
	}

	void VectorEngine::NoteFlowSourceWidth(int width)
	{
		NoteFlowSourceSize(width, 0, 0, 0);
	}

	bool VectorEngine::NoteOnDemandWalkFrame(uint64_t from)
	{
		if (onDemandWalkFromKnown_ && onDemandWalkFrom_ == from)
			return false;
		onDemandWalkFrom_ = from;
		onDemandWalkFromKnown_ = true;
		return true;
	}

	VectorDemand::MotionEngineStatus VectorEngine::State() const
	{
		return motionEngineStatus;
	}

	VpMotion::P2View VectorEngine::P2Pairs() const
	{
		return P2();
	}

	unsigned long long VectorEngine::P2CpuFormDeclined() const
	{
		return p2CpuFormDeclined_.load(std::memory_order_relaxed);
	}

	unsigned long long VectorEngine::ShallowBackwardPairs() const
	{
		return vectorShallowBackwardPairs.load(std::memory_order_relaxed);
	}

	void VectorEngine::NoteVramRelease(bool released)
	{
		motionVramRelease = released;
	}

	VectorDemand::MotionEngineWork& VectorEngine::WorkCounters()
	{
		return motionEngineWork;
	}

	void VectorEngine::BindMatcher(const IMatcherView* matcher)
	{
		matcher_ = matcher;
		if (matcher == nullptr)
		{
			activeEstimatePixels_ = 0;
			lastMatcherGpuPassMs_ = 0.0;
		}
	}

	void VectorEngine::SetQueueWindowBoard(const VpSkeleton::QueueWindowBoard* board)
	{
		queueBoard_.store(board, std::memory_order_release);
		if (board == nullptr)
		{
			// F44 / MO-03: guarantee zero leaked leases when clearing on stop, device loss, or Original pathway.
			std::lock_guard<std::mutex> lock(flowMutex_);
			if (!flowLeases_.empty())
			{
				leaseCounters_.droppedEpoch += flowLeases_.size();
				flowLeases_.clear();
			}
		}
	}

	void VectorEngine::SetLaneAheadRuntimeStepDown(bool steppedDown, const std::string& reason)
	{
		laneAheadRuntimeSteppedDown_ = steppedDown;
		laneAheadStepDownReason_ = steppedDown ? reason : std::string();
	}

	bool VectorEngine::LaneAheadRuntimeSteppedDown() const noexcept
	{
		return laneAheadRuntimeSteppedDown_;
	}

	const std::string& VectorEngine::LaneAheadStepDownReason() const noexcept
	{
		return laneAheadStepDownReason_;
	}

	void VectorEngine::SetPreEstimateHook(IPreEstimateHook* hook)
	{
		preEstimateHook_.store(hook, std::memory_order_release);
	}

	void VectorEngine::SetCameraFitWanted(bool wanted)
	{
		cameraFitWanted_.store(wanted, std::memory_order_release);
	}

	void VectorEngine::FailProducerStartsForTesting(const std::string& reason)
	{
		producerStartFailureForTesting_ = reason;
	}

	bool VectorEngine::OnDemandStateOn() const
	{
		return motionEngineStatus.state != VectorDemand::MotionEngineState::Off;
	}

	void VectorEngine::NoteHostOnDemandSetting(OnDemand::Setting s)
	{
		hostOnDemand_ = s;
		hostOnDemandKnown_ = true;
	}

	void VectorEngine::SetOnDemandSetting(OnDemand::Setting s)
	{
		onDemandSetting_.store(static_cast<unsigned char>(s), std::memory_order_release);
	}

	void VectorEngine::SetLatencyMode(VpSkeleton::Admission::LatencyMode mode)
	{
		latencyMode_.store(static_cast<unsigned char>(mode), std::memory_order_release);
	}

	void VectorEngine::NoteMatcherGpuPassMs(double gpuMs, uint64_t activePixels, bool fromAheadSlot)
	{
		if (activePixels > 0)
			activeEstimatePixels_ = activePixels;
		const bool freshGpuSample = (gpuMs > 0.0 && std::isfinite(gpuMs));
		lastMatcherGpuPassMs_ = freshGpuSample ? gpuMs : 0.0;
		if (freshGpuSample && !fromAheadSlot && laneAhead_ && laneAhead_->work)
			laneAhead_->work->NoteGpuPairMs(gpuMs);
		if (laneAhead_)
		{
			LaneAhead::Input cur = laneAhead_->engine.Facts();
			cur.activePixels = activeEstimatePixels_;
			cur.estimateIsGpuTimed = freshGpuSample;
			laneAhead_->engine.SetFacts(cur, laneAhead_->engine.SourceFrame());
		}
	}

	// ---- CFA-3B: P3 made once per queued pair in the post-present slot ------------------------------------------------------------
	namespace
	{
		constexpr uint16_t kLaneAheadConsumerId = 0x5033;   // "P3"; others: 0x0100 0x0200 0x0300 0x0600 0x0610
		constexpr size_t kLaneAheadReasons = static_cast<size_t>(LaneAhead::Reason::Count);

		// The test seam's graph: the catalog's, built once (the product graph a lane builds from every consumer declared).
		std::shared_ptr<const VpSkeleton::Graph> CatalogGraphForTesting()
		{
			static const std::shared_ptr<const VpSkeleton::Graph> g = []() {
				VpSkeleton::GraphSettings gs;
				gs.dims = VpSkeleton::Dims{ 1920, 1080 };
				gs.laneLead = 3;
				gs.queueDepth = 6;
				gs.lookAheadWalk = 2;
				return std::make_shared<const VpSkeleton::Graph>(VpSkeleton::Catalog::FullGraph(gs));
			}();
			return g;
		}
	}

	LaneAhead::LaneAheadState& VectorEngine::LaneAheadStateOf()
	{
		if (!laneAhead_)
		{
			laneAhead_.reset(new LaneAhead::LaneAheadState());
			laneAhead_->engine.SetPairSource([this](uint64_t from, LaneAhead::EntryKey* out) { return LaneAheadPairFrom(from, out); });
		}
		return *laneAhead_;
	}

	bool VectorEngine::LaneAheadEstimateBound() const
	{
		return laneAhead_ && laneAhead_->engine.EstimateBound();
	}

	void VectorEngine::BindLaneAheadEstimate(LaneAhead::EstimateFn estimate)
	{
		LaneAheadStateOf().engine.SetEstimate(std::move(estimate));
	}

	void VectorEngine::BindLaneAheadRing(LaneAhead::AheadRing* ring)
	{
		LaneAhead::LaneAheadState& s = LaneAheadStateOf();
		LaneAhead::AheadRing* const next = ring != nullptr ? ring : &s.ownRing;
		if (s.ring == next)
			return;
		WithdrawLaneAhead(s);   // the adapter holds its ring by reference: a new ring needs a new adapter
		s.work.reset();
		s.ring = next;
	}

	void VectorEngine::BindLaneAheadForTesting(VpSkeleton::SpareHost* spare, LaneAhead::AcquireFn acquire, LaneAhead::EstimateFn estimate)
	{
		LaneAhead::LaneAheadState& s = LaneAheadStateOf();
		WithdrawLaneAhead(s);
		s.work.reset();
		s.testBound = true;
		s.testSpare = spare;
		s.testAcquire = std::move(acquire);
		s.engine.SetEstimate(std::move(estimate));
	}

	VpSkeleton::SpareHost* VectorEngine::LaneAheadSpare(LaneAhead::LaneAheadState& s) const
	{
		if (s.testBound)
			return s.testSpare;
		Vpv::Skeleton::IExternalDemand* demand = host_ != nullptr ? Vpv::Skeleton::Demand() : nullptr;
		return demand != nullptr ? demand->SpareHostOf(host_) : nullptr;
	}

	// The queued pair that starts at `from` (0: the render frame's next, pair (next, next + 1)): adjacent source frames inside the queue window,
	// valid under the vectors-valid state, stamped with its epoch. A source sequence with a hole is not known here: the P13 Acquire of the missing
	// frame answers Unavailable and the slot counts it (sourceNotServed), never a guessed pair.
	bool VectorEngine::LaneAheadPairFrom(uint64_t from, LaneAhead::EntryKey* out) const
	{
		const VpSkeleton::QueueWindowBoard* board = queueBoard_.load(std::memory_order_acquire);
		VpSkeleton::QueueWindow w;
		if (board == nullptr || !board->Read(&w) || w.current == 0)
			return false;
		const uint64_t start = from != 0 ? from : w.current + 1u;
		const uint64_t to = start + 1u;
		if (to > w.current + w.ahead || !motionValidity.PairValidAt(start, to))
			return false;
		out->from = start;
		out->to = to;
		out->epoch = motionValidity.Epoch();
		return out->Valid();
	}

	LaneAhead::Input VectorEngine::LaneAheadFactsNow(const std::string& key, bool originalPathway)
	{
		LaneAhead::Input in;
		in.key = LaneAhead::SpareKey::Auto;
		LaneAhead::ParseKey(key.c_str(), in.key);
		in.autoAccepted = LaneAhead::kAutoAccepted;
		in.lowLatency = motionLowLatency;
		in.competitive = (motionLatencyMode == VpSkeleton::Admission::LatencyMode::Competitive);
		in.matcherActive = LaneAhead::MatcherRunsForSlot(laneDejudderPresent_, laneDejudderAcquiring_, motionLowLatency,
			queueAheadCapacity.load(std::memory_order_acquire), originalPathway, motionLatencyMode);
		in.activePixels = activeEstimatePixels_;
		in.estimateIsGpuTimed = (lastMatcherGpuPassMs_ > 0.0);
		const std::shared_ptr<MotionAhead::Producer> producer = LoopProducer();
		in.producerRunning = producer && producer->Running();
		const VpSkeleton::QueueWindowBoard* board = queueBoard_.load(std::memory_order_acquire);
		VpSkeleton::QueueWindow w;
		if (board != nullptr && board->Read(&w))
			in.queuedAfterNext = w.ahead > 1 ? int(w.ahead) - 1 : 0;   // frames queued after the render frame's next
		// E3: a pair whose P2 is not in its slot yet waits (P2NotReady). The pair is the next one to estimate (no validity check here: that
		// check counts its refusals, and this runs once per frame whatever the slot does).
		const uint64_t back = laneAhead_ && laneAhead_->ring != nullptr ? laneAhead_->ring->BackTo() : 0u;
		const uint64_t start = back != 0 ? back : w.current + 1u;
		in.nextPairP2Ready = !in.producerRunning || w.current == 0 || FindCurrent(start, start + 1u) != nullptr;
		return in;
	}

	void VectorEngine::NoteHostLaneAhead(const std::string& key, bool originalPathway, bool liveOutputsHeldForRepeats)
	{
		if (originalPathway)
			ReleaseSustainRateFallback();   // D3 #2: clear process-wide sustain fallback on transition to Original pathway
		LaneAhead::LaneAheadState& s = LaneAheadStateOf();
		s.key = key;
		VpSkeleton::QueueWindow w;
		const VpSkeleton::QueueWindowBoard* board = queueBoard_.load(std::memory_order_acquire);
		const uint64_t frame = board != nullptr && board->Read(&w) ? w.current : 0u;
		LaneAhead::Input facts = LaneAheadFactsNow(key, originalPathway);
		if (laneAheadRuntimeSteppedDown_)
		{
			// F44: runtime step-down pauses optional ahead-spare immediately without touching constexpr kAutoAccepted.
			facts.matcherActive = false;
			s.engine.SetFacts(facts, frame);
			WithdrawLaneAhead(s);
			SyncLaneAheadRaise(s, false);
			return;
		}
		if (liveOutputsHeldForRepeats)
		{
			// #1131 #1: keep the analysis-lane raise steady across refreshes of the same source frame
			// while withdrawing the post-present slot job so (A, B) live outputs are never clobbered
			// before Stage B refreshes 2..K or queued cadence repeats finish.
			const bool keyOn = LaneAhead::KeyOn(facts.key, facts.autoAccepted);
			SyncLaneAheadRaise(s, !originalPathway && keyOn && facts.matcherActive);
			facts.matcherActive = false;
			s.engine.SetFacts(facts, frame);
			WithdrawLaneAhead(s);
			return;
		}
		UpdateLaneAhead(facts, frame, originalPathway);
	}

	void VectorEngine::SyncLaneAheadRaise(LaneAhead::LaneAheadState& s, bool want)
	{
		if (host_ == nullptr)
			return;
		Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand();
		if (demand == nullptr)
			return;
		if (!want)
		{
			if (s.raiseHeld && s.raiseHost != nullptr)
				demand->ClearExternalDemand(s.raiseHost, &s);
			s.raiseHeld = false;
			s.raiseHost = nullptr;
			return;
		}
		const uint64_t erasures = demand->ExternalErasures(host_);
		if (s.raiseHeld && s.raiseHost == host_ && s.raiseErasures == erasures)
			return;
		VpSkeleton::ConsumerDecl d;
		d.id = kLaneAheadConsumerId;
		d.name = "motion.p3_ahead (P3 made in the post-present slot)";
		VpSkeleton::AddConsume(d, VpSkeleton::kP13SourceRing, 0);
		VpSkeleton::AddConsume(d, VpSkeleton::kP3AnalysisField, 0);
		const uint64_t before = demand->ExternalErasures(host_);
		demand->SetRaisingExternalDemand(host_, &s, std::vector<VpSkeleton::ConsumerDecl>(1, d), std::vector<VpSkeleton::ProductId>(),
			std::string("P3 ahead"));
		s.raiseHeld = true;
		s.raiseHost = host_;
		s.raiseErasures = before;
	}

	void VectorEngine::WithdrawLaneAhead(LaneAhead::LaneAheadState& s)
	{
		if (!s.registered)
			return;
		// The host that held the job may be gone with its lane: touch it only while it is still the live one and still holds our work.
		VpSkeleton::SpareHost* live = LaneAheadSpare(s);
		if (live != nullptr && live == s.registeredOn && s.work && live->Slot().Has(s.work.get()))
			s.jobs.Clear(*live);
		else
			s.jobs = VpSkeleton::Jobs::JobRegistry();
		s.registered = false;
		s.registeredOn = nullptr;
	}

	void VectorEngine::UpdateLaneAhead(const LaneAhead::Input& facts, uint64_t sourceFrame, bool originalPathway)
	{
		LaneAhead::LaneAheadState& s = LaneAheadStateOf();
		LaneAhead::Input in = facts;
		const int ringCap = s.ring->Capacity();
		if (ringCap > 0)
		{
			in.requestedDepth = (std::min)(in.requestedDepth, ringCap);
			in.queuedAfterNext = (std::min)(in.queuedAfterNext, ringCap);
		}
		in.held = s.ring->Held();
		s.engine.SetFacts(in, sourceFrame);
		const bool keyOn = LaneAhead::KeyOn(facts.key, facts.autoAccepted);
		const bool wantIfUnreduced = !originalPathway && keyOn && facts.matcherActive;
		if (!wantIfUnreduced)
			ReleaseAheadRingVram();
		// D6 #8: honour live VRAM governor reduction/shed grants for kUserMotionMatcher by suspending the
		// ahead field ring and dropping its held VRAM to 0 while keeping its demand level visible to the governor
		// ONLY while ahead ring is actually wanted on the VP-V pathway (otherwise ReleaseAheadRingVram above withdrew it).
		if (wantIfUnreduced && VpSkeleton::VramUsers::Instance().IsReduced(VpSkeleton::kUserMotionMatcher))
		{
			s.lastRefusal = "ahead field ring reduced by VRAM governor";
			if (s.ring)
			{
				for (int i = 0; i < s.ring->Held(); ++i)
				{
					if (s.engine.MadeHere(s.ring->At(i)))
					{
						s.ring->Discard(LaneAhead::DiscardCause::Resync);
						break;
					}
				}
			}
			s.engine.ClearMade();
			WithdrawLaneAhead(s);
			SyncLaneAheadRaise(s, false);
			if (aheadRingVramBytes_ > 0)
			{
				VpSkeleton::VramUsers::Instance().DeclareSteppedHeld(
					&aheadRingVramBytes_,
					VpSkeleton::kUserMotionMatcher,
					aheadRingVramBytes_,
					VpSkeleton::Tier::T1,
					"ahead field ring off (render-time estimate runs)",
					0);
			}
			return;
		}
		// The analysis-lane raise (owner's demand-driven rule): only while the key resolves on, the matcher runs and the pathway is VP-V.
		SyncLaneAheadRaise(s, !originalPathway && keyOn && facts.matcherActive);
		VpSkeleton::SpareHost* const spare = originalPathway ? nullptr : LaneAheadSpare(s);
		const bool want = spare != nullptr && s.engine.EstimateBound() && LaneAhead::Decide(in).reason == LaneAhead::Reason::Ahead;
		if (want)
		{
			// Declare only extra ring slots beyond slot 0 (slot 0 is already declared by MatcherLifecycle::DeclareAndActivate).
			const int extraDepth = ringCap > 1 ? (ringCap - 1) : 0;
			int srcW = 0, srcH = 0;
			{
				std::lock_guard<std::mutex> lock(flowMutex_);
				srcW = flowSize_.sourceW;
				srcH = flowSize_.sourceH;
			}
			if (extraDepth > 0 && srcW > 0 && srcH > 0)
				DeclareAheadRingVram(static_cast<uint32_t>(srcW), static_cast<uint32_t>(srcH), extraDepth);
			else if (extraDepth <= 0)
				ReleaseAheadRingVram();
			else if (aheadRingVramBytes_ > 0)
			{
				VpSkeleton::VramUsers::Instance().DeclareStepped(
					&aheadRingVramBytes_,
					VpSkeleton::kUserMotionMatcher,
					aheadRingVramBytes_,
					VpSkeleton::Tier::T1,
					"ahead field ring off (render-time estimate runs)");
			}
		}
		else
		{
			ReleaseAheadRingVram();
		}
		if (s.registered && (spare != s.registeredOn || !want || !s.work || !spare->Slot().Has(s.work.get())))
			WithdrawLaneAhead(s);
		if (!want || s.registered)
			return;
		const std::shared_ptr<const VpSkeleton::Graph> graph = s.testBound ? CatalogGraphForTesting() : [&]() {
			Vpv::Skeleton::IExternalDemand* demand = host_ != nullptr ? Vpv::Skeleton::Demand() : nullptr;
			return demand != nullptr ? demand->LaneGraphOf(host_) : std::shared_ptr<const VpSkeleton::Graph>();
		}();
		if (!graph)
		{
			s.lastRefusal = "no product graph (the lane has not built one yet)";
			return;
		}
		const uint32_t order = VpSkeleton::Jobs::GraphOrderOf(*graph, VpSkeleton::kP3AnalysisField);
		if (order == VpSkeleton::Jobs::kNoGraphOrder)
		{
			s.lastRefusal = "P3 is not in the lane's product graph";
			return;
		}
		if (s.work && s.work->Order() != order)   // a graph rebuild moved P3: a new adapter, the old counters carried
		{
			s.carried.slotMade += s.work->Estimated();
			s.carried.renderMade += s.work->RenderFallback();
			s.carried.sourceNotServed += s.work->SourceNotServed();
			s.work.reset();
		}
		if (!s.work)
		{
			LaneAhead::AcquireFn acquire = s.testAcquire;
			if (!s.testBound)
			{
				const void* const host = host_;
				acquire = [host](VpSkeleton::ProductId id, uint64_t seq, VpSkeleton::AcquireForm form) {
					Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand();
					const Vpv::Skeleton::FrameMemo fm = demand != nullptr ? demand->MemoFor(host, seq) : Vpv::Skeleton::FrameMemo();
					return fm.Valid() ? fm.memo->Acquire(id, seq, form) : VpSkeleton::AcquireResult();
				};
			}
			s.work.reset(new LaneAhead::LaneAheadSpareWork(&s.engine, std::move(acquire), order, *s.ring));
		}
		s.jobs.SetOriginal(false);
		const VpSkeleton::JobDecl decl{ VpSkeleton::kP3AnalysisField, VpSkeleton::JobClass::Core, order, true, false };
		std::string why;
		if (s.jobs.Register(*spare, *graph, decl, s.work.get(), &why))
		{
			s.registered = true;
			s.registeredOn = spare;
			s.lastRefusal.clear();
		}
		else
			s.lastRefusal = why;
	}

	bool VectorEngine::HasLaneAheadAtRender(uint64_t from, uint64_t to) const
	{
		if (!laneAhead_ || !laneAhead_->work || !laneAhead_->ring)
			return false;
		const LaneAhead::AheadRing& ring = *laneAhead_->ring;
		for (int i = 0; i < ring.Held(); ++i)
		{
			const LaneAhead::EntryKey& e = ring.At(i);
			if (e.from == from && e.to == to)
				return laneAhead_->engine.MadeHere(e);
		}
		return false;
	}

	bool VectorEngine::ConsumeLaneAheadAtRender(uint64_t from, uint64_t to, uint64_t epoch, int* slot)
	{
		if (slot != nullptr)
			*slot = -1;
		if (!laneAhead_ || !laneAhead_->work)
			return false;
		LaneAhead::LaneAheadState& s = *laneAhead_;
		if (s.ring)
		{
			for (int i = 0; i < s.ring->Held(); ++i)
			{
				const LaneAhead::EntryKey& e = s.ring->At(i);
				if (e.from == from && e.to == to)
				{
					if (!s.engine.MadeHere(e))
						return false;   // a pair the render-side ahead made: its own consume takes it
					break;
				}
			}
		}
		return s.work->ConsumeAtRender(from, to, epoch, slot);
	}

	void VectorEngine::DiscardLaneAheadAtRender(LaneAhead::DiscardCause cause)
	{
		if (!laneAhead_ || !laneAhead_->work)
			return;
		laneAhead_->work->DiscardUnusableAtRender(cause);
	}

	bool VectorEngine::LaneAheadRegistered() const
	{
		return laneAhead_ && laneAhead_->registered;
	}

	LaneAhead::P3AheadTally VectorEngine::P3AheadCounts() const
	{
		LaneAhead::P3AheadTally t;
		if (!laneAhead_)
			return t;
		t = laneAhead_->carried;
		if (laneAhead_->work)
		{
			t.slotMade += laneAhead_->work->Estimated();
			t.renderMade += laneAhead_->work->RenderFallback();
			t.sourceNotServed += laneAhead_->work->SourceNotServed();
		}
		return t;
	}

	std::string VectorEngine::P3AheadStatusLine() const
	{
		if (!laneAhead_ || (!laneAhead_->work && laneAhead_->lastRefusal.empty()))
			return std::string();
		const LaneAhead::LaneAheadState& s = *laneAhead_;
		const LaneAhead::P3AheadTally t = P3AheadCounts();
		// The top cause: the reason most render-time estimates were made for (the slot's last reason while none was).
		LaneAhead::Reason top = s.work ? s.work->Reasons().Last() : LaneAhead::Reason::Off;
		unsigned long long best = 0;
		for (size_t r = 0; s.work && r < kLaneAheadReasons; ++r)
		{
			const unsigned long long n = s.work->RenderFallbackBy(static_cast<LaneAhead::Reason>(r));
			if (n > best)
			{
				best = n;
				top = static_cast<LaneAhead::Reason>(r);
			}
		}
		std::string line = "P3 ahead: " + std::to_string(t.slotMade) + " made in the slot, " + std::to_string(t.renderMade) + " at render (" +
			LaneAhead::ReasonName(top) + ")";
		if (t.sourceNotServed > 0)
			line += "; source planes not served " + std::to_string(t.sourceNotServed);
		if (s.privateHeldBack > 0)
			line += "; render-side ahead held back " + std::to_string(s.privateHeldBack);
		if (laneAheadRuntimeSteppedDown_)
			line += "; runtime step-down: " + (laneAheadStepDownReason_.empty() ? std::string("paused") : laneAheadStepDownReason_);
		const std::string leaseLine = LeaseWindowLine();
		if (!leaseLine.empty())
			line += "; " + leaseLine;
		if (!s.lastRefusal.empty())
			line += "; not registered: " + s.lastRefusal;
		return line;
	}

	bool VectorEngine::LaneAheadSupersedesPrivate()
	{
		if (!laneAhead_ || !laneAhead_->registered || !laneAhead_->work)
			return false;
		const LaneAhead::Reason last = laneAhead_->work->Reasons().Last();
		const bool owns = last == LaneAhead::Reason::Ahead || last == LaneAhead::Reason::RingFull;
		if (owns)
			++laneAhead_->privateHeldBack;
		return owns;
	}
}

namespace MotionAhead
{
	namespace
	{
		enum class InPlaceP1Result : unsigned char { NoMemo, Decoded, Failed };

		InPlaceP1Result DecodeP1InPlaceStatus(const void* host, uint64_t seq, const VpvAnalysisLumaSource* source = nullptr)
		{
			if (host == nullptr || seq == 0)
				return InPlaceP1Result::NoMemo;
			const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::MemoForHost(host, seq);
			if (!fm.Valid())
				return InPlaceP1Result::NoMemo;
			Vpv::Skeleton::IExternalDemand* const demand = Vpv::Skeleton::Demand();
			VpSkeleton::LaneLease lease = demand ? demand->LeaseFor(host, VpSkeleton::kP1HalfLuma) : VpSkeleton::LaneLease{};
			if (lease.indicator != nullptr && lease.indicator->HandedOver())
				return InPlaceP1Result::Failed;
			if (source != nullptr && source->IsValid())
				Vpv::FrameAnalysis::OfferP1CpuSource(host, seq, *source);
			const VpSkeleton::AcquireResult r = fm.memo->Acquire(VpSkeleton::kP1HalfLuma, seq, VpSkeleton::AcquireForm::Cpu);
			if (lease.indicator == nullptr && demand != nullptr)
				lease = demand->LeaseFor(host, VpSkeleton::kP1HalfLuma);
			if (lease.indicator != nullptr && lease.indicator->HandedOver())
				return InPlaceP1Result::Failed;
			return r.Ok() ? InPlaceP1Result::Decoded : InPlaceP1Result::Failed;
		}
	}

	bool DecodeP1InPlace(const void* host, uint64_t seq, const VpvAnalysisLumaSource* source)
	{
		return DecodeP1InPlaceStatus(host, seq, source) == InPlaceP1Result::Decoded;
	}

	bool OfferNativePlanarAheadP1IfUnfed(const void* host, uint64_t seq,
		const VpvAnalysisLumaSource* source, bool sourceCodingFixes, bool dolbyVisionTunnel)
	{
		if (host == nullptr || seq == 0 || dolbyVisionTunnel || source == nullptr || !source->IsValid())
			return false;
		Vpv::Skeleton::IExternalDemand* const demand = Vpv::Skeleton::Demand();
		if (!demand)
			return false;
		const VpSkeleton::LaneLease lease = demand->LeaseFor(host, VpSkeleton::kP1HalfLuma);
		if (!lease.Valid() || lease.table == nullptr)
			return false;
		if (lease.indicator != nullptr && lease.indicator->HandedOver())
			return false;
		const VpSkeleton::SlotSet* const set = lease.table->Find(VpSkeleton::kP1HalfLuma);
		if (!set || !set->LaneGranted())
			return false;
		const VpSkeleton::Node* const p1Node = lease.table->NodeOf(VpSkeleton::kP1HalfLuma);
		const VpIndicator::CounterMask p1Reads = p1Node ? p1Node->reads : ~VpIndicator::CounterMask(0);
		if (VpSkeleton::PublishedSlotValid(*set, seq, lease.indicator, p1Reads))
			return true;
		if (lease.indicator != nullptr && lease.indicator->HandedOver())
			return false;
		const VpSkeleton::SlotWord w = set->WordFor(seq);
		const uint64_t mine = seq + set->Ring();
		if (w.seq == mine && VpSkeleton::HasContent(w.state))
			return VpSkeleton::PublishedSlotValid(*set, seq, lease.indicator, p1Reads);
		if (w.seq > mine || (w.seq == mine && w.state != VpSkeleton::SlotState::Empty) ||
			demand->HasSourceFrame(host, seq))
			return false;
		const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::MemoForHost(host, seq);
		VpSkeleton::AcquireCause admitCause = VpSkeleton::AcquireCause::None;
		if (!fm.Valid() || !fm.memo->LaneBound() || !fm.memo->AheadOfSeal(seq) ||
			!fm.memo->CheckAheadAdmitted(VpSkeleton::kP1HalfLuma, seq, admitCause))
			return false;
		VpvAnalysisLumaSource tapSrc = *source;
		tapSrc.limitedDomain = sourceCodingFixes;
		tapSrc.fullRangeYuv = tapSrc.limitedDomain &&
			tapSrc.range == AnalysisLumaRange::Full &&
			tapSrc.format != AnalysisLumaFormat::NativeRgb &&
			tapSrc.format != AnalysisLumaFormat::SdrTunnelRgb;
		Vpv::FrameAnalysis::OfferP1CpuSource(host, seq, tapSrc);
		return true;
	}

	bool EnsureShallowAheadP1Ready(const void* host, uint64_t seq, double rateHz,
		const VpvAnalysisLumaSource* source, bool sourceCodingFixes, bool dolbyVisionTunnel)
	{
		if (host == nullptr || seq == 0)
			return false;
		Vpv::Skeleton::IExternalDemand* const demand = Vpv::Skeleton::Demand();
		if (!demand)
			return false;
		const VpSkeleton::LaneLease lease = demand->LeaseFor(host, VpSkeleton::kP1HalfLuma);
		if (!lease.Valid() || lease.table == nullptr)
			return false;
		if (lease.indicator != nullptr && lease.indicator->HandedOver())
			return false;
		const VpSkeleton::SlotSet* const set = lease.table->Find(VpSkeleton::kP1HalfLuma);
		if (!set || !set->LaneGranted())
			return false;
		const VpSkeleton::Node* const p1Node = lease.table->NodeOf(VpSkeleton::kP1HalfLuma);
		const VpIndicator::CounterMask p1Reads = p1Node ? p1Node->reads : ~VpIndicator::CounterMask(0);
		if (VpSkeleton::PublishedSlotValid(*set, seq, lease.indicator, p1Reads))
			return true;
		if (lease.indicator != nullptr && lease.indicator->HandedOver())
			return false;
		const VpSkeleton::SlotWord w = set->WordFor(seq);
		const uint64_t mine = seq + set->Ring();
		if (w.seq > mine)
			return false;
		VpSkeleton::SlotState st = (w.seq == mine) ? w.state : VpSkeleton::SlotState::Empty;
		if (VpSkeleton::HasContent(st))
			return VpSkeleton::PublishedSlotValid(*set, seq, lease.indicator, p1Reads);
		if (st == VpSkeleton::SlotState::Empty)
		{
			const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::MemoForHost(host, seq);
			VpSkeleton::AcquireCause admitCause = VpSkeleton::AcquireCause::None;
			if (fm.Valid() && fm.memo->LaneBound() && fm.memo->AheadOfSeal(seq) &&
				fm.memo->CheckAheadAdmitted(VpSkeleton::kP1HalfLuma, seq, admitCause))
			{
				// On capture_path: gpu (or before async analysis completes), the ahead source frame may not
				// yet be in SkeletonModule's SourceFrameTap ring when RunAheadNow runs synchronously here.
				// Deliver the prepared view once (matching OnFrameDequeued) so P1 can compute in the lane SlotSet.
				if (!dolbyVisionTunnel && source != nullptr && source->IsValid() &&
					VpFrameAnalysis::SourceFrameTap::Wants(host) && !demand->HasSourceFrame(host, seq))
				{
					VpvAnalysisLumaSource tapSrc = *source;
					tapSrc.limitedDomain = sourceCodingFixes;
					tapSrc.fullRangeYuv = tapSrc.limitedDomain &&
						tapSrc.range == AnalysisLumaRange::Full &&
						tapSrc.format != AnalysisLumaFormat::NativeRgb &&
						tapSrc.format != AnalysisLumaFormat::SdrTunnelRgb;
					VpFrameAnalysis::DecodeSharedLuma(tapSrc);
					VpSkeleton::SourceFrameView tapView;
					if (VpFrameAnalysis::SourceViewOf(tapSrc, tapView))
					{
						tapView.seq = seq;
						VpFrameAnalysis::SourceFrameTap::Deliver(host, tapView);
					}
				}
				const VpSkeleton::AcquireResult r = fm.memo->Acquire(VpSkeleton::kP1HalfLuma, seq, VpSkeleton::AcquireForm::Cpu);
				if (lease.indicator != nullptr && lease.indicator->HandedOver())
					return false;
				if (r.Ok() && VpSkeleton::PublishedSlotValid(*set, seq, lease.indicator, p1Reads))
					return true;
			}
			const VpSkeleton::SlotWord w2 = set->WordFor(seq);
			if (w2.seq > mine)
				return false;
			st = (w2.seq == mine) ? w2.state : VpSkeleton::SlotState::Empty;
			if (lease.indicator != nullptr && lease.indicator->HandedOver())
				return false;
			if (VpSkeleton::HasContent(st) && VpSkeleton::PublishedSlotValid(*set, seq, lease.indicator, p1Reads))
				return true;
		}
		if (st == VpSkeleton::SlotState::Claimed || st == VpSkeleton::SlotState::Writing)
		{
			// Derived budget: quarter of one valid capture frame period, capped by DelayBudget::kProcessingAllowanceMs.
			const auto deadline = std::chrono::steady_clock::now() +
				std::chrono::microseconds(MotionAhead::ShallowAheadP1WaitBudgetUs(rateHz));
			while (std::chrono::steady_clock::now() < deadline)
			{
				if (lease.indicator != nullptr && lease.indicator->HandedOver())
					return false;
				if (VpSkeleton::PublishedSlotValid(*set, seq, lease.indicator, p1Reads))
					return true;
				const VpSkeleton::SlotWord curW = set->WordFor(seq);
				if (curW.seq > mine)
					return false;
				const VpSkeleton::SlotState cur = (curW.seq == mine) ? curW.state : VpSkeleton::SlotState::Empty;
				if (cur != VpSkeleton::SlotState::Claimed && cur != VpSkeleton::SlotState::Writing)
					break;
				std::this_thread::yield();
			}
			if (lease.indicator != nullptr && lease.indicator->HandedOver())
				return false;
			if (VpSkeleton::PublishedSlotValid(*set, seq, lease.indicator, p1Reads))
				return true;
		}
		return false;
	}

	P1GateAction EvaluateP1Gate(const void* host, uint64_t seq, bool engineViewDiffers, size_t maxPasses,
		uint64_t* waitSeq, unsigned long long* waitPasses, unsigned long long* outWaitedPasses,
		bool* outInPlaceAttempted, const VpvAnalysisLumaSource* source, bool epochClear)
	{
		if (outWaitedPasses)
			*outWaitedPasses = 0;
		if (outInPlaceAttempted)
			*outInPlaceAttempted = false;
		if (engineViewDiffers)
			return P1GateAction::SubmitClean;
		Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand();
		if (!demand)
			return P1GateAction::SubmitClean;
		const VpSkeleton::LaneLease lease = demand->LeaseFor(host, VpSkeleton::kP1HalfLuma);
		if (lease.indicator != nullptr && lease.indicator->HandedOver())
		{
			if (waitSeq && *waitSeq == seq)
			{
				*waitSeq = 0;
				if (waitPasses) *waitPasses = 0;
			}
			if (outInPlaceAttempted)
				*outInPlaceAttempted = true;
			return P1GateAction::SkipBypass;
		}
		bool laneWillNotPublish = false;
		bool skipInPlaceOnBypass = !epochClear;
		if (!lease.Valid() || lease.table == nullptr)
		{
			if (!demand->LaneExpected(host))
				return P1GateAction::SubmitClean;
			// Analysis lane is active for this host and awaiting its first Begin/Configure:
			// defer up to maxPasses instead of submitting before P1's SlotTable exists.
		}
		else
		{
			const VpSkeleton::SlotSet* set = lease.table->Find(VpSkeleton::kP1HalfLuma);
			if (!set)
				return P1GateAction::SubmitClean;
			if (!set->LaneGranted())
			{
				if (epochClear)
				{
					// Bug 4A: when lane-bound with !LaneGranted(), decode P1 through the shared U3 owner fill on the render
					// thread before submitting so the worker hits the memo instead of falling back to private U3.
					// Return SubmitDecodedInPlace when the render-thread owner fill succeeds so the walk visibly records the
					// in-place decode fallback; if a real SkeletonMemo is wired and the owner fill fails, fail closed (SkipBypass)
					// and flag *outInPlaceAttempted so RunQueueWalk does not invoke DecodeP1InPlace a second time on the same frame.
					const InPlaceP1Result res = DecodeP1InPlaceStatus(host, seq, source);
					if (outInPlaceAttempted)
						*outInPlaceAttempted = true;
					if (waitSeq && *waitSeq == seq)
					{
						*waitSeq = 0;
						if (waitPasses) *waitPasses = 0;
					}
					if ((lease.indicator != nullptr && lease.indicator->HandedOver()) || res == InPlaceP1Result::Failed)
						return P1GateAction::SkipBypass;
					if (res == InPlaceP1Result::Decoded)
						return P1GateAction::SubmitDecodedInPlace;
					return P1GateAction::SubmitClean;
				}
			}
			else
			{
				const VpSkeleton::Node* const p1Node = lease.table->NodeOf(VpSkeleton::kP1HalfLuma);
				const VpIndicator::CounterMask p1Reads = p1Node ? p1Node->reads : ~VpIndicator::CounterMask(0);
				const bool slotValid = VpSkeleton::PublishedSlotValid(*set, seq, lease.indicator, p1Reads);
				if (lease.indicator != nullptr && lease.indicator->HandedOver())
				{
					if (waitSeq && *waitSeq == seq)
					{
						*waitSeq = 0;
						if (waitPasses) *waitPasses = 0;
					}
					if (outInPlaceAttempted)
						*outInPlaceAttempted = true;
					return P1GateAction::SkipBypass;
				}
				if (slotValid)
				{
					if (waitSeq && *waitSeq == seq)
					{
						*waitSeq = 0;
						if (waitPasses) *waitPasses = 0;
					}
					return P1GateAction::SubmitClean;
				}
				const VpSkeleton::SlotWord w = set->WordFor(seq);
				const uint64_t mine = seq + set->Ring();
				const VpSkeleton::SlotState st = (w.seq == mine) ? w.state : VpSkeleton::SlotState::Empty;
				if (VpSkeleton::HasContent(st))
				{
					const bool nowValid = VpSkeleton::PublishedSlotValid(*set, seq, lease.indicator, p1Reads);
					if (lease.indicator != nullptr && lease.indicator->HandedOver())
					{
						if (waitSeq && *waitSeq == seq)
						{
							*waitSeq = 0;
							if (waitPasses) *waitPasses = 0;
						}
						if (outInPlaceAttempted)
							*outInPlaceAttempted = true;
						return P1GateAction::SkipBypass;
					}
					if (nowValid)
					{
						if (waitSeq && *waitSeq == seq)
						{
							*waitSeq = 0;
							if (waitPasses) *waitPasses = 0;
						}
						return P1GateAction::SubmitClean;
					}
					laneWillNotPublish = true;
				}
				else
				{
					laneWillNotPublish =
						w.seq > mine ||
						st == VpSkeleton::SlotState::Abandoned ||
						st == VpSkeleton::SlotState::Rejected ||
						st == VpSkeleton::SlotState::RejectedLaneOwned ||
						st == VpSkeleton::SlotState::Released ||
						st == VpSkeleton::SlotState::ReleasedLaneOwned;
				}
			}
		}
		if (laneWillNotPublish || !waitSeq || !waitPasses)
		{
			if (waitSeq && *waitSeq == seq) { *waitSeq = 0; if (waitPasses) *waitPasses = 0; }
			if (skipInPlaceOnBypass && outInPlaceAttempted)
				*outInPlaceAttempted = true;
			return P1GateAction::SkipBypass;
		}
		if (*waitSeq != seq)
		{
			*waitSeq = seq;
			*waitPasses = 0;
		}
		if (*waitPasses < static_cast<unsigned long long>(maxPasses))
		{
			++(*waitPasses);
			if (outWaitedPasses)
				*outWaitedPasses = *waitPasses;
			return P1GateAction::Defer;
		}
		if (outWaitedPasses)
			*outWaitedPasses = *waitPasses;
		if (skipInPlaceOnBypass && outInPlaceAttempted)
			*outInPlaceAttempted = true;
		return P1GateAction::SkipBypass;
	}
}
