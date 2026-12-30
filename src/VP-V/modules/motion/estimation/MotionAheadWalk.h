// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Plan 58 T1 / B4 (call-site group B): the motion look-ahead hand-off, moved out of the renderer's
// render loop (LibplaceboVideoRenderer::Render*, "motionAheadFrames" pass). The try-body is the old
// code verbatim (one tab less, `m_impl->` -> `impl.`, queue vector -> `view.frames`); only the catch
// is new: besides the log line and the generic ReportWorker hook it now engages the visible
// FallbackCatalog::MotionAheadWorker() entry (released after 8 good batches).
//
// Threading: the render-loop thread, outside renderMutex (as before). The LookAheadFailures counter
// (Impl::motionAheadFailures) is touched by that thread only; no atomics.
// Hardening (P5a-rest): impl.vectorEngine.motionProducer is a shared_ptr published with std::atomic_store; the walk takes
// ONE std::atomic_load copy per frame and null-checks and submits through it. PlanProducer runs on this same
// OS thread (RenderLocked is called only from RenderLoop), so no race existed; the copy keeps the walk safe
// should a writer ever run elsewhere (the retirement writer runs only after the render thread is joined).
// Same checks, same order as before. HOOKS.md section 2, row `motionProducer`.
//
// Templated on the host Impl / queued-frame / timing-clock types so the walk is testable with a fake
// host. Impl provides the fields the body names, SyncFallback() and motionAheadFailures; Queued
// provides the QueuedFrame fields the body names.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include <AnalysisFrame.h>
#include <DebugLog.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/MotionFeed.h>
#include <VP-V/modules/motion/estimation/OnDemandEstimate.h>   // OnDemandIssue.h: the on-demand stage (rule 32)
#include <VP-V/modules/motion/estimation/VectorDemand.h>
#include <VP-V/modules/motion/consumers/DejudderPolicy.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>
#include <VP-V/host/RendererExtension.h>
#include <VP-V/core/SourceRingFeed.h>

namespace MotionAhead
{
	P1GateAction EvaluateP1Gate(const void* host, uint64_t seq, bool engineViewDiffers, size_t maxPasses,
		uint64_t* waitSeq, unsigned long long* waitPasses, unsigned long long* outWaitedPasses,
		bool* outInPlaceAttempted = nullptr, const VpvAnalysisLumaSource* source = nullptr,
		bool epochClear = true);
	bool DecodeP1InPlace(const void* host, uint64_t seq, const VpvAnalysisLumaSource* source = nullptr);
	bool EnsureShallowAheadP1Ready(const void* host, uint64_t seq, double rateHz,
		const VpvAnalysisLumaSource* source = nullptr, bool sourceCodingFixes = false, bool dolbyVisionTunnel = false);
	bool OfferNativePlanarAheadP1IfUnfed(const void* host, uint64_t seq,
		const VpvAnalysisLumaSource* source = nullptr, bool sourceCodingFixes = false, bool dolbyVisionTunnel = false);
	namespace detail
	{
		template <class...> struct P1DeferVoid { using type = void; };
		template <class Engine, class = void> struct HasP1DeferCounters : std::false_type {};
		template <class Engine> struct HasP1DeferCounters<Engine, typename P1DeferVoid<
			decltype(std::declval<Engine&>().motionAheadP1Deferred),
			decltype(std::declval<Engine&>().motionAheadP1LastDeferredSeq),
			decltype(std::declval<Engine&>().motionAheadP1DeferStreak),
			decltype(std::declval<Engine&>().motionAheadP1DeferMaxStreak)>::type> : std::true_type {};

		enum class P1DeferCause { EpochBoundary, LaneWait };
		template <class Engine, class = void> struct HasP1DeferCauseCounters : std::false_type {};
		template <class Engine> struct HasP1DeferCauseCounters<Engine, typename P1DeferVoid<
			decltype(std::declval<Engine&>().motionAheadP1DeferredEpoch),
			decltype(std::declval<Engine&>().motionAheadP1DeferredLaneWait)>::type> : std::true_type {};

		template <class Engine>
		void NoteP1DeferCauseImpl(Engine& engine, P1DeferCause cause, std::true_type)
		{
			if (cause == P1DeferCause::EpochBoundary)
				engine.motionAheadP1DeferredEpoch.fetch_add(1, std::memory_order_relaxed);
			else
				engine.motionAheadP1DeferredLaneWait.fetch_add(1, std::memory_order_relaxed);
		}
		template <class Engine>
		void NoteP1DeferCauseImpl(Engine&, P1DeferCause, std::false_type) {}

		template <class Engine>
		void NoteP1DeferredImpl(Engine& engine, uint64_t seq, P1DeferCause cause, std::true_type)
		{
			engine.motionAheadP1Deferred.fetch_add(1, std::memory_order_relaxed);
			NoteP1DeferCauseImpl(engine, cause, HasP1DeferCauseCounters<Engine>());
			engine.motionAheadP1LastDeferredSeq.store(seq, std::memory_order_relaxed);
			const unsigned long long streak = engine.motionAheadP1DeferStreak.fetch_add(1, std::memory_order_relaxed) + 1;
			unsigned long long curMax = engine.motionAheadP1DeferMaxStreak.load(std::memory_order_relaxed);
			while (streak > curMax && !engine.motionAheadP1DeferMaxStreak.compare_exchange_weak(
				curMax, streak, std::memory_order_relaxed, std::memory_order_relaxed))
			{
			}
		}
		template <class Engine>
		void NoteP1DeferredImpl(Engine&, uint64_t, P1DeferCause, std::false_type) {}

		template <class Engine> void ResetP1DeferStreakImpl(Engine& engine, std::true_type) { engine.motionAheadP1DeferStreak.store(0, std::memory_order_relaxed); }
		template <class Engine> void ResetP1DeferStreakImpl(Engine&, std::false_type) {}
		template <class Engine, class = void> struct HasP1DeferCap : std::false_type {};
		template <class Engine> struct HasP1DeferCap<Engine, typename P1DeferVoid<decltype(std::declval<Engine&>().motionAheadP1WaitSeq),
			decltype(std::declval<Engine&>().motionAheadP1WaitPasses), decltype(std::declval<Engine&>().motionAheadP1BypassShown)>::type> : std::true_type {
		};
		template <class Engine> P1GateAction RunP1GateImpl(const void* h, Engine& e, uint64_t seq, bool d, size_t m, unsigned long long& w, bool& inPlaceAttempted, const VpvAnalysisLumaSource* source, bool epochClear, std::true_type) {
			return EvaluateP1Gate(h, seq, d, m, &e.motionAheadP1WaitSeq, &e.motionAheadP1WaitPasses, &w, &inPlaceAttempted, source, epochClear);
		}
		template <class Engine> P1GateAction RunP1GateImpl(const void* h, Engine&, uint64_t seq, bool d, size_t m, unsigned long long& w, bool& inPlaceAttempted, const VpvAnalysisLumaSource* source, bool epochClear, std::false_type) {
			return EvaluateP1Gate(h, seq, d, m, nullptr, nullptr, &w, &inPlaceAttempted, source, epochClear);
		}
		template <class Engine> void ClearP1WaitImpl(Engine& e, std::true_type) {
			e.motionAheadP1WaitSeq = 0;
			e.motionAheadP1WaitPasses = 0;
		}
		template <class Impl, class = void> struct HasVpvSettings : std::false_type {};
		template <class Impl> struct HasVpvSettings<Impl, typename P1DeferVoid<decltype(std::declval<const Impl&>().vpvSettings)>::type> : std::true_type {};
		template <class Impl> const auto& VpvSettingsOfImpl(const Impl& impl, std::true_type) { return impl.vpvSettings; }
		template <class Impl> const auto& VpvSettingsOfImpl(const Impl& impl, std::false_type) { return impl.activeSettings; }
		template <class Impl> const auto& VpvSettingsOf(const Impl& impl) { return VpvSettingsOfImpl(impl, HasVpvSettings<Impl>()); }
		template <class Impl> bool SourceCodingFixesOfImpl(const Impl& impl, std::true_type) { return impl.vpvSettings.sourceCodingFixes; }
		template <class Impl> bool SourceCodingFixesOfImpl(const Impl&, std::false_type) { return false; }
		template <class Impl> bool SourceCodingFixesOf(const Impl& impl) { return SourceCodingFixesOfImpl(impl, HasVpvSettings<Impl>()); }
		template <class Impl, class = void> struct HasQueueAheadCapacity : std::false_type {};
		template <class Impl> struct HasQueueAheadCapacity<Impl, typename P1DeferVoid<decltype(std::declval<const Impl&>().queueAheadCapacity.load(std::memory_order_acquire))>::type> : std::true_type {};
		template <class Impl> int QueueAheadCapacityImpl(const Impl& impl, std::true_type)
		{
			return impl.queueAheadCapacity.load(std::memory_order_acquire);
		}
		template <class Impl> int QueueAheadCapacityImpl(const Impl&, std::false_type) { return -1; }
		template <class Impl> int QueueAheadCapacityOf(const Impl& impl)
		{
			return QueueAheadCapacityImpl(impl, HasQueueAheadCapacity<Impl>());
		}
		template <class Impl, class = void> struct HasEffectiveLatencyMode : std::false_type {};
		template <class Impl> struct HasEffectiveLatencyMode<Impl, typename P1DeferVoid<decltype(std::declval<Impl&>().EffectiveLatencyMode())>::type> : std::true_type {};
		template <class Impl> VpSkeleton::Admission::LatencyMode EffectiveLatencyModeImpl(Impl& impl, std::true_type) { return impl.EffectiveLatencyMode(); }
		template <class Impl> VpSkeleton::Admission::LatencyMode EffectiveLatencyModeImpl(Impl&, std::false_type) { return VpSkeleton::Admission::LatencyMode::Standard; }
		template <class Impl> VpSkeleton::Admission::LatencyMode EffectiveLatencyModeOf(Impl& impl) { return EffectiveLatencyModeImpl(impl, HasEffectiveLatencyMode<Impl>()); }
		template <class Payload, class = void> struct HasCaptureEncoding : std::false_type {};
		template <class Payload> struct HasCaptureEncoding<Payload, typename P1DeferVoid<decltype(std::declval<const Payload&>().captureEncoding)>::type> : std::true_type {};
		template <class Queued, class Payload>
		VideoFrameEncoding PayloadCaptureEncodingImpl(const Queued&, const Payload& p, std::true_type)
		{
			return p.captureEncoding;
		}
		template <class Queued, class Payload>
		VideoFrameEncoding PayloadCaptureEncodingImpl(const Queued& q, const Payload&, std::false_type)
		{
			return q.payloadCaptureEncoding;
		}
		template <class Queued, class Payload>
		VideoFrameEncoding PayloadCaptureEncodingOf(const Queued& q, const Payload& p)
		{
			return PayloadCaptureEncodingImpl(q, p, HasCaptureEncoding<Payload>());
		}
		template <class Queued, class State, class = void> struct HasNativePlanarFields : std::false_type {};
		template <class Queued, class State> struct HasNativePlanarFields<Queued, State, typename P1DeferVoid<
			decltype(std::declval<const Queued&>().converted),
			decltype(std::declval<const Queued&>().frame.IsSourceDiscontinuity()),
			decltype(std::declval<const State&>().videoFrameEncoding),
			decltype(std::declval<const State&>().dolbyVisionTunnel)>::type> : std::true_type {};
		template <class Payload, class = void> struct HasEmptyPixelsMethod : std::false_type {};
		template <class Payload> struct HasEmptyPixelsMethod<Payload, typename P1DeferVoid<
			decltype(std::declval<const Payload&>().pixels.empty())>::type> : std::true_type {};
		template <class PayloadPtr>
		bool ConvertedPixelsEmptyImpl(const PayloadPtr& p, std::true_type)
		{
			return !p || p->pixels.empty();
		}
		template <class PayloadPtr>
		bool ConvertedPixelsEmptyImpl(const PayloadPtr& p, std::false_type)
		{
			return !p;
		}
		template <class Queued, class State>
		bool IsNativePlanarUnconvertedImpl(const Queued& q, const State& st, std::true_type)
		{
			using PayloadT = typename std::remove_cv<typename std::remove_reference<decltype(*q.converted)>::type>::type;
			const bool noFormattedPixels = ConvertedPixelsEmptyImpl(q.converted, HasEmptyPixelsMethod<PayloadT>());
			return noFormattedPixels && !st.dolbyVisionTunnel && !q.frame.IsSourceDiscontinuity() &&
				(st.videoFrameEncoding == VideoFrameEncoding::P010 || st.videoFrameEncoding == VideoFrameEncoding::P210);
		}
		template <class Queued, class State>
		bool IsNativePlanarUnconvertedImpl(const Queued&, const State&, std::false_type) { return false; }
		template <class Queued, class State>
		bool IsNativePlanarUnconvertedOf(const Queued& q, const State& st)
		{
			return IsNativePlanarUnconvertedImpl(q, st, HasNativePlanarFields<Queued, State>());
		}
		template <class Impl, class Queued, class = void> struct HasQueueGenerationMatch : std::false_type {};
		template <class Impl, class Queued> struct HasQueueGenerationMatch<Impl, Queued, typename P1DeferVoid<
			decltype(std::declval<const Impl&>().currentFrameGeneration),
			decltype(std::declval<const Queued&>().generation)>::type> : std::true_type {};
		template <class Impl, class Queued>
		bool SameQueueGenerationImpl(const Impl& impl, const Queued& q, std::true_type)
		{
			return impl.currentFrameGeneration == 0 || q.generation == impl.currentFrameGeneration;
		}
		template <class Impl, class Queued>
		bool SameQueueGenerationImpl(const Impl&, const Queued&, std::false_type) { return true; }
		template <class Impl, class Queued>
		bool SameQueueGenerationOf(const Impl& impl, const Queued& q)
		{
			return SameQueueGenerationImpl(impl, q, HasQueueGenerationMatch<Impl, Queued>());
		}
		template <class Queued, class = void> struct HasSteadySubRateGap : std::false_type {};
		template <class Queued> struct HasSteadySubRateGap<Queued, typename P1DeferVoid<
			decltype(std::declval<const Queued&>().steadySubRateGap)>::type> : std::true_type {};
		template <class Queued> bool SteadySubRateGapImpl(const Queued& q, std::true_type) { return q.steadySubRateGap; }
		template <class Queued> bool SteadySubRateGapImpl(const Queued&, std::false_type) { return false; }
		template <class Queued> bool SteadySubRateGapOf(const Queued& q)
		{
			return SteadySubRateGapImpl(q, HasSteadySubRateGap<Queued>());
		}
		template <class Queued, class = void> struct HasPendingEpochBoundary : std::false_type {};
		template <class Queued> struct HasPendingEpochBoundary<Queued, typename P1DeferVoid<
			decltype(std::declval<const Queued&>().pendingEpochBoundary)>::type> : std::true_type {};
		template <class Queued> bool PendingEpochBoundaryImpl(const Queued& q, std::true_type) { return q.pendingEpochBoundary; }
		template <class Queued> bool PendingEpochBoundaryImpl(const Queued&, std::false_type) { return false; }
		template <class Queued> bool PendingEpochBoundaryOf(const Queued& q)
		{
			return PendingEpochBoundaryImpl(q, HasPendingEpochBoundary<Queued>());
		}
		template <class Queued, class = void> struct HasSourceDiscontinuity : std::false_type {};
		template <class Queued> struct HasSourceDiscontinuity<Queued, typename P1DeferVoid<
			decltype(std::declval<const Queued&>().frame.IsSourceDiscontinuity())>::type> : std::true_type {};
		template <class Queued> bool IsSourceDiscontinuityImpl(const Queued& q, std::true_type) { return q.frame.IsSourceDiscontinuity(); }
		template <class Queued> bool IsSourceDiscontinuityImpl(const Queued&, std::false_type) { return false; }
		template <class Queued> bool IsSourceDiscontinuityOf(const Queued& q)
		{
			return IsSourceDiscontinuityImpl(q, HasSourceDiscontinuity<Queued>());
		}
		template <class Engine> void ClearP1WaitImpl(Engine&, std::false_type) {}
		template <class Engine, class = void> struct HasP1LastBypassed : std::false_type {};
		template <class Engine> struct HasP1LastBypassed<Engine, typename P1DeferVoid<decltype(std::declval<Engine&>().motionAheadLastBypassedSeq)>::type> : std::true_type {};
		template <class Engine> uint64_t LastBypassedSeqImpl(const Engine& e, std::true_type) { return e.motionAheadLastBypassedSeq; }
		template <class Engine> uint64_t LastBypassedSeqImpl(const Engine&, std::false_type) { return 0; }
		template <class Engine> void NoteP1BypassedSeqImpl(Engine& e, uint64_t seq, std::true_type) { if (seq > e.motionAheadLastBypassedSeq) e.motionAheadLastBypassedSeq = seq; }
		template <class Engine> void NoteP1BypassedSeqImpl(Engine&, uint64_t, std::false_type) {}
		template <class Engine> void ClearP1BypassedSeqImpl(Engine& e, std::true_type) { e.motionAheadLastBypassedSeq = 0; }
		template <class Engine> void ClearP1BypassedSeqImpl(Engine&, std::false_type) {}
		template <class Engine, class = void> struct HasP1DecodedInPlaceShown : std::false_type {};
		template <class Engine> struct HasP1DecodedInPlaceShown<Engine, typename P1DeferVoid<decltype(std::declval<Engine&>().motionAheadP1DecodedInPlaceShown)>::type> : std::true_type {};
		template <class Engine> bool P1DecodedInPlaceShownImpl(const Engine& e, std::true_type) { return e.motionAheadP1DecodedInPlaceShown; }
		template <class Engine> bool P1DecodedInPlaceShownImpl(const Engine&, std::false_type) { return false; }
		template <class Engine> void SetP1DecodedInPlaceShownImpl(Engine& e, bool v, std::true_type) { e.motionAheadP1DecodedInPlaceShown = v; }
		template <class Engine> void SetP1DecodedInPlaceShownImpl(Engine&, bool, std::false_type) {}
		template <class Engine> bool P1DecodedInPlaceShown(const Engine& e) { return P1DecodedInPlaceShownImpl(e, HasP1DecodedInPlaceShown<Engine>()); }
		template <class Engine> void SetP1DecodedInPlaceShown(Engine& e, bool v) { SetP1DecodedInPlaceShownImpl(e, v, HasP1DecodedInPlaceShown<Engine>()); }
		template <class Engine, class = void> struct HasP1NoLaneShown : std::false_type {};
		template <class Engine> struct HasP1NoLaneShown<Engine, typename P1DeferVoid<decltype(std::declval<Engine&>().motionAheadP1NoLaneShown)>::type> : std::true_type {};
		template <class Engine> bool P1NoLaneShownImpl(const Engine& e, std::true_type) { return e.motionAheadP1NoLaneShown; }
		template <class Engine> bool P1NoLaneShownImpl(const Engine&, std::false_type) { return false; }
		template <class Engine> void SetP1NoLaneShownImpl(Engine& e, bool v, std::true_type) { e.motionAheadP1NoLaneShown = v; }
		template <class Engine> void SetP1NoLaneShownImpl(Engine&, bool, std::false_type) {}
		template <class Engine> bool P1NoLaneShown(const Engine& e) { return P1NoLaneShownImpl(e, HasP1NoLaneShown<Engine>()); }
		template <class Engine> void SetP1NoLaneShown(Engine& e, bool v) { SetP1NoLaneShownImpl(e, v, HasP1NoLaneShown<Engine>()); }
		template <class Impl> void SyncP1BypassImpl(Impl& impl, bool bypassed, uint64_t seq, unsigned long long passes, std::true_type) {
			const bool wasShown = impl.vectorEngine.motionAheadP1BypassShown;
			const bool wasDecoded = P1DecodedInPlaceShown(impl.vectorEngine);
			const bool wasNoLane = P1NoLaneShown(impl.vectorEngine);
			if (bypassed) {
				// Sync only on Off -> Bypassed or DecodedInPlace/NoLane -> Bypassed; Bypassed -> Bypassed is already
				// visibly engaged and must not churn the rolling frame seq in Fallbacks heading / RepeatRenderReuse signature.
				if (!wasShown || wasDecoded || wasNoLane) {
					impl.vectorEngine.motionAheadP1BypassShown = true;
					SetP1DecodedInPlaceShown(impl.vectorEngine, false);
					SetP1NoLaneShown(impl.vectorEngine, false);
					impl.SyncFallback(FallbackCatalog::MotionAheadP1Deferral(true, seq, passes));
				}
			} else if (wasShown || wasDecoded || wasNoLane) {
				impl.vectorEngine.motionAheadP1BypassShown = false;
				SetP1DecodedInPlaceShown(impl.vectorEngine, false);
				SetP1NoLaneShown(impl.vectorEngine, false);
				impl.SyncFallback(FallbackCatalog::MotionAheadP1Deferral(false, 0, 0));
			}
		}
		template <class Impl> void SyncP1BypassImpl(Impl& impl, bool bypassed, uint64_t seq, unsigned long long passes, std::false_type) {
			if (bypassed) impl.SyncFallback(FallbackCatalog::MotionAheadP1Deferral(true, seq, passes));
		}
		template <class Engine> void NoteP1Deferred(Engine& e, uint64_t seq, P1DeferCause cause = P1DeferCause::LaneWait) {
			NoteP1DeferredImpl(e, seq, cause, HasP1DeferCounters<Engine>());
		}
		template <class Engine> void ResetP1DeferStreak(Engine& e) {
			ResetP1DeferStreakImpl(e, HasP1DeferCounters<Engine>());
			ClearP1WaitImpl(e, HasP1DeferCap<Engine>());
		}
		template <class Engine> uint64_t LastBypassedSeq(const Engine& e) { return LastBypassedSeqImpl(e, HasP1LastBypassed<Engine>()); }
		template <class Engine> void NoteP1BypassedSeq(Engine& e, uint64_t seq) { NoteP1BypassedSeqImpl(e, seq, HasP1LastBypassed<Engine>()); }
		template <class Engine> void ClearP1BypassedSeq(Engine& e) { ClearP1BypassedSeqImpl(e, HasP1LastBypassed<Engine>()); }
		template <class Engine> P1GateAction RunP1Gate(const void* h, Engine& e, uint64_t seq, bool d, size_t m, unsigned long long& w, bool& inPlaceAttempted, const VpvAnalysisLumaSource* source = nullptr, bool epochClear = true) {
			return RunP1GateImpl(h, e, seq, d, m, w, inPlaceAttempted, source, epochClear, HasP1DeferCap<Engine>());
		}
		template <class Impl> void SyncP1DeferFallback(Impl& impl, bool b, uint64_t seq, unsigned long long p) {
			SyncP1BypassImpl(impl, b, seq, p, HasP1DeferCap<decltype(impl.vectorEngine)>());
		}
		template <class Impl>
		void SyncP1DecodedInPlaceImpl(Impl& impl, std::true_type)
		{
			if (!P1DecodedInPlaceShown(impl.vectorEngine))
			{
				impl.vectorEngine.motionAheadP1BypassShown = true;
				SetP1DecodedInPlaceShown(impl.vectorEngine, true);
				SetP1NoLaneShown(impl.vectorEngine, false);
				impl.SyncFallback(FallbackCatalog::Engaged("motion ahead P1", "motion ahead: P1 decoded in place"));
			}
		}
		template <class Impl>
		void SyncP1DecodedInPlaceImpl(Impl& impl, std::false_type)
		{
			impl.SyncFallback(FallbackCatalog::Engaged("motion ahead P1", "motion ahead: P1 decoded in place"));
		}
		template <class Impl>
		void SyncP1DecodedInPlaceFallback(Impl& impl)
		{
			SyncP1DecodedInPlaceImpl(impl, HasP1DeferCap<decltype(impl.vectorEngine)>());
		}
		template <class Impl>
		void SyncP1NoLaneImpl(Impl& impl, std::true_type)
		{
			if (!P1NoLaneShown(impl.vectorEngine))
			{
				impl.vectorEngine.motionAheadP1BypassShown = true;
				SetP1DecodedInPlaceShown(impl.vectorEngine, false);
				SetP1NoLaneShown(impl.vectorEngine, true);
				impl.SyncFallback(FallbackCatalog::Engaged(
					"motion ahead P1",
					"motion feed: shared P1 lane unavailable; offering source directly to P1CpuFill"));
			}
		}
		template <class Impl>
		void SyncP1NoLaneImpl(Impl& impl, std::false_type)
		{
			impl.SyncFallback(FallbackCatalog::Engaged(
				"motion ahead P1",
				"motion feed: shared P1 lane unavailable; offering source directly to P1CpuFill"));
		}
		template <class Impl>
		void SyncP1NoLaneFallback(Impl& impl)
		{
			SyncP1NoLaneImpl(impl, HasP1DeferCap<decltype(impl.vectorEngine)>());
		}
		template <class Queued>
		inline auto MakeFrameKeepAliveImpl(const Queued& q, int)
			-> decltype((void)q.frame.SourceBufferAddRef(), (void)q.frame.SourceBufferRelease(), std::shared_ptr<const void>())
		{
			auto refFrame = q.frame;
			refFrame.SourceBufferAddRef();
			return std::shared_ptr<const void>(
				reinterpret_cast<const void*>(1),
				[refFrame](const void*) mutable { refFrame.SourceBufferRelease(); });
		}
		template <class Queued>
		inline std::shared_ptr<const void> MakeFrameKeepAliveImpl(const Queued&, long)
		{
			return nullptr;
		}

		// Part D1 (DESIGN-4K-FEED.md section A, order step 2): when the host owns MotionFeed (real
		// VpMotion::VectorEngine), MotionFeed::Pump is the ONE AND ONLY caller of Producer::Submit.
		// Overloaded via SFINAE so unit-test FakeImpl mocks in LookAheadWalkTests.cpp stay untouched.
		template <class View>
		inline auto TryRunThroughMotionFeed(View& view, uint64_t generation, size_t* processedCount, int)
			-> decltype((void)view.impl.vectorEngine.MotionFeedPtr(), bool())
		{
			auto& impl = view.impl;
			const std::shared_ptr<MotionFeed> feed = impl.vectorEngine.MotionFeedPtr();
			if (!feed)
				return true;   // real VectorEngine with no active producer: nothing to submit
			MotionFeed::Config cfg;
			cfg.generation = generation;
			cfg.queuedAhead = impl.queuedFutureFrames.load(std::memory_order_acquire);
			cfg.queueCapacity = (std::max<size_t>)(16u, cfg.queuedAhead + 4u);
			cfg.configuredDepth = impl.vectorEngine.motionAheadConfigured.load(std::memory_order_acquire);
			cfg.activeDepth = impl.vectorEngine.motionAheadDepth.load(std::memory_order_acquire);
			cfg.queueAheadCapacity = QueueAheadCapacityOf(impl);
			cfg.latencyMode = EffectiveLatencyModeOf(impl);
			cfg.vectorDemandEnabled = VpvSettingsOf(impl).vectorDemand;
			cfg.lowLatencyAllowed = impl.vectorDemand.lowLatencyAllowed;
			cfg.timingContinuityFixes = VpvSettingsOf(impl).timingContinuityFixes;
			cfg.motionHistoryFixes = VpvSettingsOf(impl).motionHistoryFixes;
			cfg.sourceCodingFixes = SourceCodingFixesOf(impl);
			feed->SyncConfig(cfg);

			LARGE_INTEGER aheadQpcFrequency{};
			const bool aheadQpcKnown = QueryPerformanceFrequency(&aheadQpcFrequency) && aheadQpcFrequency.QuadPart > 0;
			auto aheadTime = [&](const auto& q) -> double {
				if (q.filmHz > 0.0 && q.arrivalQpc > 0 && aheadQpcKnown)
					return static_cast<double>(q.arrivalQpc) / static_cast<double>(aheadQpcFrequency.QuadPart);
				if (view.timingClock && view.timingClock->TimingClockTicksPerSecond() > 0)
					return static_cast<double>(q.frame.GetTimingTimestamp()) / static_cast<double>(view.timingClock->TimingClockTicksPerSecond());
				return 0.0;
			};

			using ImplT = typename std::remove_reference<decltype(impl)>::type;
			bool shallowP1NotReady = false;
			uint64_t shallowDeferredSeq = 0;
			for (auto& ahead : view.frames)
			{
				if (!ahead.state || !ahead.state->displayMode)
					continue;
				// Already submitted or taken: never re-prepare or re-submit.
				if (feed->HasSubmittedOrTaken(ahead.sourceSequence, generation))
					continue;
				// SF-5: skip redundant PrepareFrameAnalysis + frameKeepAlive allocation when already queued
				// (unless steadySubRateGap needs to clear an arrival's blockingGap or shallow 1-ahead needs EnsureShallowAheadP1Ready).
				if (feed->HasOrPassed(ahead.sourceSequence, generation) && !SteadySubRateGapOf(ahead) && cfg.queueAheadCapacity != 1)
					continue;
				const auto& aheadState = *ahead.state;
				const auto prepared = ImplT::PrepareFrameAnalysis(ahead.frame, aheadState, ahead.converted, ahead.analysis,
					AnalysisSourceProfile::QueuedCapture, ahead.activePictureIdentity.sourceFormatGeneration, false,
					aheadState.dolbyVisionTunnel);
				if (!prepared.source.IsValid())
					break;
				if (processedCount)
					++(*processedCount);

				double aheadRateHz = (std::isfinite(ahead.filmHz) && ahead.filmHz > 0.0) ? ahead.filmHz : 0.0;
				if (!(aheadRateHz > 0.0))
				{
					const double measuredRate = view.measuredFrameRate.load(std::memory_order_relaxed);
					const double displayRate = aheadState.displayMode ? aheadState.displayMode->RefreshRateHz() : 0.0;
					aheadRateHz = (std::isfinite(measuredRate) && measuredRate > 0.0)
						? measuredRate
						: ((std::isfinite(displayRate) && displayRate > 0.0) ? displayRate : 0.0);
				}
				const bool blockingGap = ahead.gapBefore && !SteadySubRateGapOf(ahead);
				const bool epochClear = !blockingGap &&
					!PendingEpochBoundaryOf(ahead) &&
					SameQueueGenerationOf(impl, ahead) &&
					!IsSourceDiscontinuityOf(ahead);
				if (epochClear && cfg.queueAheadCapacity == 1)
				{
					const VpvAnalysisLumaSource p1Source(prepared.source);
					if (!EnsureShallowAheadP1Ready(&impl, ahead.sourceSequence, aheadRateHz,
						&p1Source, cfg.sourceCodingFixes, aheadState.dolbyVisionTunnel))
					{
						shallowP1NotReady = true;
						if (shallowDeferredSeq == 0)
							shallowDeferredSeq = ahead.sourceSequence;
					}
				}

				MotionFeed::Entry entry;
				entry.seq = ahead.sourceSequence;
				entry.generation = generation;
				entry.source = prepared.source;
				entry.frameKeepAlive = MakeFrameKeepAliveImpl(ahead, 0);
				entry.aheadFrame.time = aheadTime(ahead);
				entry.aheadFrame.filmClock = std::isfinite(ahead.filmHz) && ahead.filmHz > 0.0;
				if (ahead.converted)
				{
					entry.aheadFrame.kind = DejudderPolicy::ClassifyDolbyVisionPayload(
						*ahead.converted,
						PayloadCaptureEncodingOf(ahead, *ahead.converted));
					entry.aheadFrame.matrices = DejudderPolicy::DolbyVisionMatricesOf(ahead.converted->dolby);
				}
				entry.rateHz = aheadRateHz;
				entry.gapBefore = ahead.gapBefore;
				entry.steadySubRateGap = SteadySubRateGapOf(ahead);
				entry.filmUpdate = ahead.filmUpdate;
				entry.pendingEpochBoundary = PendingEpochBoundaryOf(ahead) || !SameQueueGenerationOf(impl, ahead);
				entry.sourceDiscontinuity = IsSourceDiscontinuityOf(ahead);
				entry.dolbyVisionTunnel = aheadState.dolbyVisionTunnel;
				entry.nativePlanarUnconverted = IsNativePlanarUnconvertedOf(ahead, aheadState);
				entry.arrivedQpc = ahead.arrivalQpc;
				feed->OnArrival(std::move(entry));
			}
			feed->Pump();
			impl.vectorEngine.motionAheadEngaged = feed->Engaged();
			impl.vectorEngine.motionAheadEngagedGeneration = feed->EngagedGeneration();
			// S3: Reflect actual MotionFeed P1 fallback state (no-lane direct offer or P1-late drops)
			// instead of unconditionally clearing the "motion ahead P1" fallback line.
			const MotionFeed::P1FallbackState p1Fb = feed->GetP1FallbackState();
			if (p1Fb.noLaneActive)
			{
				SyncP1NoLaneFallback(impl);
			}
			else if (p1Fb.p1LateActive)
			{
				SyncP1DeferFallback(impl, true, p1Fb.lastP1LateSeq, p1Fb.p1LateDrops);
			}
			else if (p1Fb.cleanLaneActive)
			{
				SyncP1DeferFallback(impl, false, 0, 0);
			}
			// S4: On 1-ahead shallow queues, preserve a non-zero defer streak when EnsureShallowAheadP1Ready
			// could not publish P1 before Begin so LvrHostQueueDispatch's post-Begin retry executes once
			// Begin advances the seal window.
			if (cfg.queueAheadCapacity == 1 && shallowP1NotReady && shallowDeferredSeq != 0 &&
				!feed->HasSubmittedOrTaken(shallowDeferredSeq, generation))
			{
				NoteP1Deferred(impl.vectorEngine, shallowDeferredSeq, P1DeferCause::LaneWait);
			}
			else if (p1Fb.cleanLaneActive || (cfg.queueAheadCapacity == 1 && !shallowP1NotReady))
			{
				ResetP1DeferStreak(impl.vectorEngine);
			}
			return true;
		}
		template <class View>
		inline bool TryRunThroughMotionFeed(View&, uint64_t, size_t*, long)
		{
			return false;
		}
	}

	// P10 D5 phase A (refs/118 s3), carrier (a): fills one core-level AheadFrame (core/SourceRingFeed.h) from a queued frame (seq, size, the extension slot as an opaque pointer). The
	// walk is templated over fake hosts whose queued frame may lack `converted->extension`; the C++14 detector accepts both
	// shapes (absent: empty). Neither the ring's key epoch nor its capacity is read here: the ring takes the epoch as
	// max(its published window's epoch, the queue-fact epoch) and derives its capacity (RingWindowFrames) from that window.
	namespace AheadSlotDetail
	{
		template <class Q>
		auto ExtensionSlot(const Q& q, int) -> decltype(static_cast<const std::shared_ptr<void>&>(q.converted->extension))
		{
			static const std::shared_ptr<void> none;
			return q.converted ? static_cast<const std::shared_ptr<void>&>(q.converted->extension) : none;
		}
		template <class Q>
		const std::shared_ptr<void>& ExtensionSlot(const Q&, long) {
			static const std::shared_ptr<void> none;
			return none;
		}

		// The queued frame's width when it carries one (a fake host's frame may not): 0 = not delivered.
		template <class Q>
		auto WidthOf(const Q& q, int) -> decltype(static_cast<int32_t>(q.state->displayMode->FrameWidth()))
		{
			return (q.state && q.state->displayMode) ? static_cast<int32_t>(q.state->displayMode->FrameWidth()) : 0;
		}
		template <class Q>
		int32_t WidthOf(const Q&, long) { return 0; }

		// The queued frame's height when it carries one: 0 = not delivered.
		template <class Q>
		auto HeightOf(const Q& q, int) -> decltype(static_cast<int32_t>(q.state->displayMode->FrameHeight()))
		{
			return (q.state && q.state->displayMode) ? static_cast<int32_t>(q.state->displayMode->FrameHeight()) : 0;
		}
		template <class Q>
		int32_t HeightOf(const Q&, long) { return 0; }

		// Opaque: the extension slot is handed on as it is; input.capture's ring decodes it (motion never includes capture).
		template <class Q>
		void Fill(const Q& q, VpSkeleton::AheadFrame& slot)
		{
			slot = VpSkeleton::AheadFrame();
			slot.seq = static_cast<uint64_t>(q.sourceSequence);
			slot.width = WidthOf(q, 0);
			slot.height = HeightOf(q, 0);
			slot.extension = ExtensionSlot(q, 0);
		}
	}

	// The references the walk needs besides the Impl: the frames the render loop selected (the walk
	// does not release them), the timing clock (null when none) and the measured source rate.
	template <class Impl, class Queued, class Clock>
	struct AheadView
	{
		Impl& impl;
		std::vector<Queued>& frames;
		const Clock* timingClock;
		const std::atomic<double>& measuredFrameRate;
	};

	// M2 P5a-rest (item h): the look-ahead copy, moved verbatim out of the render loop's queue pass (the
	// "Optical flow ahead" block; `m_impl->` -> `impl->`, `m_frameQueue` -> `queue`). Render-loop thread, the
	// caller holds m_queueMutex (as before): the frames to submit are copied (and AddRef'd) into the loop's own
	// list, which RunQueueWalk then submits and the loop releases. Templated like RunQueueWalk (a direct call,
	// not the R5 CollectAhead hook: its QueueView is opaque; the lane-lead feed below raises that phase with the count only). The producer is read through one std::atomic_load
	// copy (the same object the renderer's vectorEngine.LoopProducer() returns).
	template <class Impl, class Queue, class Frames>
	void CollectQueueAhead(Impl* impl, const Queue& queue, Frames& motionAheadFrames, bool publishLaneLead = true)
	{
		// Optical flow ahead (docs/VP-nvof-ahead.md): the current frame and up to the
		// depth after it, each once (only frames already queued: an empty or short
		// queue gives fewer).
		if (!impl)
			return;
		// The lane-lead feed (doc 91 C tail, refs/93-td-readiness-audit.md section 3 + (a)1): queuedFutureFrames, capped to the host's
		// steady-state queueAheadCapacity when exposed (so transient burst depth above the steady target never oscillates laneLead or
		// overflows SourceRing::capacity_), goes to the R5 CollectAhead phase as QueueView::size and bounds SourceRing::Feed identically.
		// Minimal test hosts without queueAheadCapacity stay uncapped (SkeletonModule caps only to its ring-slot budget). Fed every pass,
		// before the producer check: the lane lead does not depend on the motion producer. The phase is first-wins and the skeleton never
		// takes it over; inert without extensions. Host = the Impl, as at Begin.
		// Arrival walks inside WaitForDequeueLocked pass publishLaneLead=false so transient !CanDequeueLocked() depths
		// (e.g. target-1 waiting for the next source frame to arrive) never overwrite laneLead or trip false skeleton_queue_starve.
		size_t queuedAhead = 0;
		if (publishLaneLead)
		{
			queuedAhead = impl->queuedFutureFrames.load(std::memory_order_acquire);
		}
		else
		{
			size_t realFrames = 0;
			for (const auto& qf : queue)
			{
				if (!qf.cadenceRepeat)
					++realFrames;
			}
			queuedAhead = realFrames > 1 ? realFrames - 1 : 0;
		}
		const int aheadCap = detail::QueueAheadCapacityOf(*impl);
		const bool allowZeroCap = detail::HasEffectiveLatencyMode<Impl>::value;
		const size_t cappedLaneAhead = ((aheadCap > 0 || (aheadCap == 0 && allowZeroCap))
			&& queuedAhead > static_cast<size_t>(aheadCap))
			? static_cast<size_t>(aheadCap)
			: queuedAhead;
		if (publishLaneLead)
		{
			RendererExtension::QueueView laneView;
			laneView.size = cappedLaneAhead;
			// A11 (DESIGN-4K-FEED C1): pass the planned ahead capacity from QueueAheadCapacityForTarget so SystemRam
			// lane rings (P1, P4) size from the delay setting rather than dipping on transient queue wobbles.
			if (aheadCap >= 0)
			{
				laneView.plannedAhead = static_cast<uint8_t>((std::min<int>)(aheadCap, 255));
				laneView.plannedAheadKnown = true;
			}
			RendererExtension::FrameContext laneContext;
			laneContext.host = impl;
			laneContext.phase = RendererExtension::FramePhase::CollectAhead;
			laneContext.phaseData = &laneView;
			RendererExtension::Frame(laneContext);
		}
		// P10 D5, carrier (a): the queue's frames up to the lane lead go to this host's source ring through the core interface
		// (core/SourceRingFeed.h; found by host, one lock-free lookup, one acquire load while nobody wants a list). Not a phase,
		// not a hook: the walk is the existing S2 call site and the ring registered itself with its host binding.
		if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(impl))
			if (feed->Wanted())
			{
				VpSkeleton::AheadFrame frames[VpSkeleton::kMaxFeedFrames];
				// On a cadenceRepeat head, queue[0] is skipped below; omit +1 so we never leak queue[1] past aheadCap (0 -> empty Feed sweeps queue).
				const size_t maxFeed = (!queue.empty() && queue.front().cadenceRepeat) ? cappedLaneAhead : cappedLaneAhead + 1;
				size_t n = 0;
				for (size_t index = 0; index < queue.size() && n < VpSkeleton::kMaxFeedFrames && n < maxFeed; ++index)
				{
					const auto& q = queue[index];
					if (q.cadenceRepeat || !q.state) continue;
					AheadSlotDetail::Fill(q, frames[n]);
					++n;
				}
				feed->Feed(frames, n);   // an empty list is an update too: the frames that left the queue go to the graveyard
			}
		const auto aheadProducer = std::atomic_load(&impl->vectorEngine.motionProducer);
		if (!aheadProducer)
			return;
		// B1 (owner 2026-11-10, doc 91 C): the frames taken are the LEAD, every frame queued ahead (the render loop's one count,
		// queuedFutureFrames, stored by the same pass just before this call), never below the depth, at most MotionAhead::kMaxLead;
		// 0 while the depth is 0, and then nothing is taken (batch B fold: the backward pairs that took the current frame at depth 0
		// are retired). The producer's pending capacity follows the lead (SetLead, every pass, so a stopped look-ahead hands its
		// capacity back to the depth's).
		const int aheadDepth = impl->vectorEngine.motionAheadDepth.load(std::memory_order_acquire);
		const int lead = MotionAhead::LeadFor(aheadDepth, queuedAhead);
		aheadProducer->SetLead(lead);
		if (aheadDepth > 0)
		{
			const size_t depth = static_cast<size_t>(lead);
			const size_t maxCollect = (!queue.empty() && queue.front().cadenceRepeat) ? depth : depth + 1;
			const uint64_t last = (std::max)(aheadProducer->LastSubmitted(), detail::LastBypassedSeq(impl->vectorEngine));
			size_t taken = 0;
			for (size_t index = 0; index < queue.size() && taken < maxCollect; ++index)
			{
				const auto& q = queue[index];
				if (q.cadenceRepeat || !q.state) continue;
				++taken;
				if (q.sourceSequence <= last) continue;
				motionAheadFrames.push_back(q);
				motionAheadFrames.back().frame.SourceBufferAddRef();
			}
		}
		// W2-C5b, rule 32: the on-demand pair is staged here, at this existing call (no hook line of its own): the predicted
		// dequeue pair, copies only (OnDemandIssue.h). Posted from Impl::ResolveMotionEngine after the queue block.
		StageOnDemandIfHosted(impl, queue);
	}

	// M11 runtime seam (S4): On a 1-frame-ahead shallow queue (queueAheadCapacity == 1, e.g. Games
	// target_frames = 2), retry strictly-ahead unsubmitted queued frames immediately after FramePhase::Begin
	// advances lastSeal_. Never run on deep queues where the background lane worker produces P1 ahead.
	inline bool ShouldRetryOneAheadAfterBegin(
		int queueAheadCapacity,
		unsigned long long p1DeferStreak,
		bool feedHasWaitingAfterSource) noexcept
	{
		return queueAheadCapacity == 1 && (p1DeferStreak > 0ull || feedHasWaitingAfterSource);
	}

	template <class Impl, class Queued, class Clock>
	void RunQueueWalk(AheadView<Impl, Queued, Clock>& view, size_t* processedCount = nullptr)
	{
		Impl& impl = view.impl;
		try
		{
			// The stream generation (resync / queue reset / seek / format change), as before
			// step 1: a gap moves only the epoch, so the ahead pairs after it are kept.
			const uint64_t generation = impl.motionValidity.StreamGeneration();
			// Part D1: real VpMotion::VectorEngine routes 100% through MotionFeed::Pump (the ONE Submit caller).
			if (detail::TryRunThroughMotionFeed(view, generation, processedCount, 0))
				return;
			// Owner 2026-10-16: the look-ahead engages once 4 frames are queued ahead (the startup
			// fill, a refilled queue), disengages with none queued or a broken sequence (a new
			// generation: skip, seek, reset) and waits for 4 again; disengaged, the producer gets
			// no work (no pair could be used before its frames are shown).
			const size_t queuedAhead = impl.queuedFutureFrames.load(std::memory_order_acquire);
			const size_t engageAhead = detail::VpvSettingsOf(impl).vectorDemand ?
				static_cast<size_t>(VectorDemand::EngageAhead(impl.vectorEngine.motionAheadConfigured.load(std::memory_order_acquire),
					detail::QueueAheadCapacityOf(impl),
					detail::EffectiveLatencyModeOf(impl))) :
				static_cast<size_t>((std::max)(1, impl.vectorEngine.motionAheadConfigured.load(std::memory_order_acquire)));
			// Batch B fold: the backward pairs (engaged while they ran, without the engage wait) are retired; only the engagement below
			// hands the producer frames.
			// A break always disengages and the next pass must see 4 queued ahead again (a re-engage
			// in the same pass would skip the refill wait: the reset test, 2026-10-16).
			// Competitive low latency returns engageAhead == 0 (motion-free): disengage and never engage.
			if (impl.vectorEngine.motionAheadEngaged &&
				(engageAhead == 0 || queuedAhead == 0 || generation != impl.vectorEngine.motionAheadEngagedGeneration))
			{
				impl.vectorEngine.motionAheadEngaged = false;
				detail::ResetP1DeferStreak(impl.vectorEngine);
				detail::ClearP1BypassedSeq(impl.vectorEngine);
				DebugLog::Log("Motion ahead: waiting for %zu frames queued ahead (%s)", engageAhead,
					engageAhead == 0 ? "competitive low latency (motion-free)"
						: queuedAhead == 0 ? "the queue holds none" : "the sequence broke: skip, seek or reset");
			}
			else if (!impl.vectorEngine.motionAheadEngaged && engageAhead > 0 && queuedAhead >= engageAhead)
			{
				if (generation != impl.vectorEngine.motionAheadEngagedGeneration)
				{
					detail::ResetP1DeferStreak(impl.vectorEngine);
					detail::ClearP1BypassedSeq(impl.vectorEngine);
				}
				impl.vectorEngine.motionAheadEngaged = true;
				impl.vectorEngine.motionAheadEngagedGeneration = generation;
				DebugLog::Log("Motion ahead: engaged (%zu frames queued ahead, lead %d%s)", queuedAhead,
					MotionAhead::LeadFor(impl.vectorEngine.motionAheadDepth.load(std::memory_order_acquire), queuedAhead),
					impl.vectorDemand.lowLatencyAllowed ? "; vector engine: shallow queue" : "");
			}
			const bool framesAhead = impl.vectorEngine.motionAheadEngaged;
			// A frame's time as the dequeue reads it (the film clock when pulldown is locked,
			// else the capture timestamp; 0 = not known).
			LARGE_INTEGER aheadQpcFrequency{};
			const bool aheadQpcKnown = QueryPerformanceFrequency(&aheadQpcFrequency) && aheadQpcFrequency.QuadPart > 0;
			auto aheadTime = [&](const Queued& q) -> double {
				if (q.filmHz > 0.0 && q.arrivalQpc > 0 && aheadQpcKnown)
					return static_cast<double>(q.arrivalQpc) / static_cast<double>(aheadQpcFrequency.QuadPart);
				if (view.timingClock && view.timingClock->TimingClockTicksPerSecond() > 0)
					return static_cast<double>(q.frame.GetTimingTimestamp()) / static_cast<double>(view.timingClock->TimingClockTicksPerSecond());
				return 0.0;
			};
			bool p1Bypassed = false;
			bool p1DecodedInPlace = false;
			bool p1Submitted = false;
			uint64_t p1BypassSeq = 0;
			unsigned long long p1BypassPasses = 0;
			size_t aheadPosition = 0;   // MOA-6: this frame's place among the frames taken (oldest first), for its own deadline
			for (Queued& ahead : view.frames)
			{
				const size_t takenAfter = view.frames.size() - ++aheadPosition;   // frames taken behind this one
				const auto& aheadState = *ahead.state;
				const auto producer = std::atomic_load(&impl.vectorEngine.motionProducer);   // hardening: one copy per frame
				if (!framesAhead || !aheadState.displayMode || !producer) continue;
				// The luma source keeps the frame's own buffer alive for the producer's worker.
				const auto prepared = Impl::PrepareFrameAnalysis(ahead.frame, aheadState, ahead.converted, ahead.analysis,
					AnalysisSourceProfile::QueuedCapture, ahead.activePictureIdentity.sourceFormatGeneration, false,
					aheadState.dolbyVisionTunnel);
				// The first frame not ready yet (a conversion pending) stops this pass: the producer's
				// high-water mark would otherwise pass it and its pairs would never exist (audit 2026-10-16).
				if (!prepared.source.IsValid())
					break;
				if (processedCount)
					++(*processedCount);
				// Integration 2026-10-17: also a break when the pair's times are not adjacent
				// (the dequeue's AdjacentPairTimes rule, with timing_continuity_fixes) or, on the
				// DV tunnel, when the pair is not trusted (DolbyVisionPairTrusted).
				DejudderPolicy::MotionAheadFrame aheadFrame;
				aheadFrame.time = aheadTime(ahead);
				aheadFrame.filmClock = std::isfinite(ahead.filmHz) && ahead.filmHz > 0.0;
				// Hunt 2 02-dv L1: the kind by the payload's capture encoding, as the dequeue
				// classifies it (ClassifyDolbyVisionPayload), not the walk's state encoding.
				if (ahead.converted)
				{
					aheadFrame.kind = DejudderPolicy::ClassifyDolbyVisionPayload(
						*ahead.converted,
						detail::PayloadCaptureEncodingOf(ahead, *ahead.converted));
					aheadFrame.matrices = DejudderPolicy::DolbyVisionMatricesOf(ahead.converted->dolby);
				}
				double aheadRateHz = (std::isfinite(ahead.filmHz) && ahead.filmHz > 0.0) ? ahead.filmHz : 0.0;
				if (!(aheadRateHz > 0.0))
				{
					const double measuredRate = view.measuredFrameRate.load(std::memory_order_relaxed);
					const double displayRate = aheadState.displayMode ? aheadState.displayMode->RefreshRateHz() : 0.0;
					aheadRateHz = (std::isfinite(measuredRate) && measuredRate > 0.0)
						? measuredRate
						: ((std::isfinite(displayRate) && displayRate > 0.0) ? displayRate : 0.0);
				}
				const bool havePrev = impl.vectorEngine.motionAheadPrevKnown && impl.vectorEngine.motionAheadPrevGeneration == generation;
				const bool breakBefore = DejudderPolicy::MotionAheadBreakBefore(ahead.gapBefore, ahead.filmUpdate,
					detail::VpvSettingsOf(impl).timingContinuityFixes, aheadRateHz, aheadState.dolbyVisionTunnel,
					havePrev, impl.vectorEngine.motionAheadPrev, aheadFrame, detail::VpvSettingsOf(impl).motionHistoryFixes);
				// Wait up to kLeadCapRun passes for laned P1 (Ring or Live); never stall on !LaneGranted(), Ring/Live, or terminal absence (H-02).
				const size_t maxP1DeferPasses = static_cast<size_t>(MotionAhead::LeadCapTracker::kLeadCapRun);
				unsigned long long p1WaitedPasses = 0;
				bool p1InPlaceAttempted = false;
				const VpvAnalysisLumaSource p1Source(prepared.source);
				const bool blockingGap = ahead.gapBefore && !detail::SteadySubRateGapOf(ahead);
				const bool epochClear = !blockingGap &&
					!detail::PendingEpochBoundaryOf(ahead) &&
					detail::SameQueueGenerationOf(impl, ahead) &&
					!detail::IsSourceDiscontinuityOf(ahead);
				if (!epochClear)
				{
					// Wait until the queued Gap / Discontinuity / Generation boundary dequeues and bumps the memo epoch
					// so we never submit pre-gap P1 slots (which BumpEpoch invalidates in flight) or permanently bypass
					// post-gap frames via NoteP1BypassedSeq while !epochClear.
					detail::NoteP1Deferred(impl.vectorEngine, ahead.sourceSequence, detail::P1DeferCause::EpochBoundary);
					break;
				}
				P1GateAction p1Action = detail::RunP1Gate(&impl, impl.vectorEngine, ahead.sourceSequence,
					VpFrameAnalysis::P1EngineViewDiffersFromProducer(p1Source), maxP1DeferPasses, p1WaitedPasses, p1InPlaceAttempted, &p1Source, epochClear);
				if (p1Action == P1GateAction::Defer)
				{
					constexpr int kUncappedQueueAheadSentinel = -1;   // QueueAheadCapacityImpl(..., std::false_type) at :110
					const int aheadCap = detail::QueueAheadCapacityOf(impl);
					// On deep queues (queueAheadCapacity > 1 or sentinel -1), native planar P010/P210 streams bypass Bill's
					// ConversionLoop (formatter == nullptr): offer only the lightweight P1 CPU source to P1CpuFill
					// (zero render-thread decode) so MotionAhead::Producer computes P1 once off-thread while the
					// ahead frame stays ahead of lastSeal_. On a 1-frame-ahead shallow queue (queueAheadCapacity == 1),
					// fall through to EnsureShallowAheadP1Ready below so P1(N+1) is published in the lane SlotSet
					// before Begin(N+1) advances lastSeal_ and blocks off-thread P1CpuFill with WrongThread.
					if (epochClear &&
						(aheadCap > 1 || aheadCap == kUncappedQueueAheadSentinel) &&
						detail::IsNativePlanarUnconvertedOf(ahead, aheadState) &&
						OfferNativePlanarAheadP1IfUnfed(&impl, ahead.sourceSequence,
							&p1Source, detail::SourceCodingFixesOf(impl), aheadState.dolbyVisionTunnel))
					{
						p1Action = P1GateAction::SubmitClean;
					}
					// Strictly on a 1-frame-ahead shallow queue (queueAheadCapacity == 1, e.g. queueSteadyPolicy = 2),
					// frame N+1 gets only a single admitted ahead walk before dequeue: deferring it across an entire
					// frame period starves ServeStatistics(N+1, N+2)'s (N, N+1) fallback and latches vector_engine_global.
					// Never run this synchronous fallback on deep queues (queueAheadCapacity > 1, e.g. 4K60-Lean), where
					// the background lane worker produces P1 ahead of dequeue.
					else if (epochClear &&
						aheadCap == 1 &&
						EnsureShallowAheadP1Ready(&impl, ahead.sourceSequence, aheadRateHz,
							&p1Source, detail::SourceCodingFixesOf(impl), aheadState.dolbyVisionTunnel))
					{
						p1Action = P1GateAction::SubmitClean;
					}
					else
					{
						detail::NoteP1Deferred(impl.vectorEngine, ahead.sourceSequence, detail::P1DeferCause::LaneWait);
						break;
					}
				}
				if (p1Action == P1GateAction::SubmitDecodedInPlace)
				{
					p1DecodedInPlace = true;
				}
				else if (p1Action == P1GateAction::SkipBypass)
				{
					if (epochClear && !p1InPlaceAttempted && DecodeP1InPlace(&impl, ahead.sourceSequence, &p1Source))
					{
						p1DecodedInPlace = true;
					}
					else
					{
						p1Bypassed = true;
						p1BypassSeq = ahead.sourceSequence;
						p1BypassPasses = p1WaitedPasses;
						detail::NoteP1BypassedSeq(impl.vectorEngine, ahead.sourceSequence);
						continue;
					}
				}
				detail::ResetP1DeferStreak(impl.vectorEngine);
				// The taken frames are the queue's back: this one is shown (queued - taken behind it) periods from now.
				const size_t framesAheadOfThis = queuedAhead > takenAfter ? queuedAhead - takenAfter : 1;
				producer->Submit(ahead.sourceSequence, generation, prepared.source, breakBefore, static_cast<int>(framesAheadOfThis));
				p1Submitted = true;
				impl.vectorEngine.motionAheadPrevKnown = true;
				impl.vectorEngine.motionAheadPrevGeneration = generation;
				impl.vectorEngine.motionAheadPrev = aheadFrame;
			}
			if (p1Bypassed)
				detail::SyncP1DeferFallback(impl, true, p1BypassSeq, p1BypassPasses);
			else if (p1DecodedInPlace)
				detail::SyncP1DecodedInPlaceFallback(impl);
			else if (p1Submitted)
				detail::SyncP1DeferFallback(impl, false, 0, 0);
		}
		catch (const std::exception& e)
		{
			DebugLog::Log("Motion ahead: frames skipped: %s", e.what());
			RendererExtension::ReportWorker(&impl, "motion-ahead", e.what());
			impl.SyncFallback(impl.motionAheadFailures.Note(true, e.what()));
			return;
		}
		impl.SyncFallback(impl.motionAheadFailures.Note(false));
	}
}
