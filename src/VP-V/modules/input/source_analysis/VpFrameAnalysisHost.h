// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// The renderer's ONE handle on the frame analysis store (WP-23). VP-ONLY. The host
// (LibplaceboVideoRenderer.cpp, Bill's file) holds one of these in Impl and makes one call per hook
// point (docs/design/wp23-callsites.patch):
//
//   PrepareFrameAnalysis (static)  VpFrameAnalysis::Host::AttachIfEnabled(prepared.source)
//   conversion done (arrival)      frameAnalysis.OnArrival(...)
//   RequestMotionInvalidate        frameAnalysis.OnDiscontinuity(cause)   (the shared epoch)
//   UpdateQueueDelayHold           frameAnalysis.SetRingDepth(queue frames, look-ahead frames)
//   settings apply                 frameAnalysis.Configure(store key && !Original, FullLumaReaders(slots, ...))
//
// Everything else (records, epochs, the shared luma decode, the worker) lives here and in
// VpFrameAnalysis / FrameAnalysisStore, tested on the CPU.

#include "SourceFrameTap.h"
#include "VpFrameAnalysis.h"
#include <VP-V/core/SlotRegistry.h>

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>

namespace VpFrameAnalysis
{
	class Host
	{
	public:
		Host() : m_store(FrameAnalysis::RingDepth(4, 4)), m_producer(m_store) { m_store.SetEnabled(false); }
		~Host()
		{
			if (const void* owner = m_owner.load(std::memory_order_acquire))
				SourceFrameTap::SetStoreDemandApplier(owner, SourceFrameTap::StoreDemandApplier(), nullptr);   // 15c-c8: waits for a call in flight
			{
				// FIX-SF (R4 gate): a destroyed Host withdraws its share of SharedCount. After the applier is gone, so no ApplyDemand
				// can add it back.
				std::lock_guard<std::mutex> lock(m_mutex);
				if (m_sharedWanted)
				{
					m_sharedWanted = false;
					SharedCount().fetch_sub(1, std::memory_order_acq_rel);
				}
			}
			m_producer.Stop();
			if (const void* owner = m_owner.load(std::memory_order_acquire))
			{
				SourceFrameTap::SetStore(owner, nullptr);
				SourceFrameTap::UnregisterAll(owner); // S2 PROD-H1: release sinks & 12-bit DV SharedViewsByHost entry
				ReleasePlanePool(owner);
			}
		}
		Host(const Host&) = delete;
		Host& operator=(const Host&) = delete;

		// The renderer identity this Host serves (the `host` of every hub callback). With it the VP-V source
		// frame tap (SourceFrameTap.h) can find this Host's store and decode the plane for a registered
		// sink. Chainable: `frameAnalysis.Owner(this).Configure(...)`. Always writes the tap's store map (even
		// with every switch off; harmless: a pointer in a map, no thread, no decode). Not calling it changes nothing.
		Host& Owner(const void* key)
		{
			const void* previous = m_owner.exchange(key, std::memory_order_acq_rel);
			if (previous && previous != key)
			{
				SourceFrameTap::SetStore(previous, nullptr);
				SourceFrameTap::SetStoreDemandApplier(previous, SourceFrameTap::StoreDemandApplier(), nullptr); // S2 PROD-H1
				ReleasePlanePool(previous);
			}
			SourceFrameTap::SetStore(key, &m_store);
			// 15c-c8: the consumer demand on this store (SourceFrameTap::SetStoreDemand by the skeleton) reaches ApplyDemand; a demand
			// recorded before this Host registered is applied now. Re-registering at every settings apply is harmless (replaced).
			auto demandApplier = [this](bool demanded) {
				ApplyDemand(demanded);
			};
			SourceFrameTap::SetStoreDemandApplier(key, demandApplier, &m_raisedByDemand);
			return *this;
		}

		// The full-luma readers that actually RUN (modularity sweep): the NVOF half luma only when the
		// optical-flow engine feeds running motion slots, the source-resolution look-ahead only when
		// it is in auto and scaling.rebase runs. A switched-off slot costs no decode.
		static bool FullLumaReaders(const PipelineSlots::Registry& slots, bool opticalFlow, int motionAheadFrames,
			bool sourceResolutionAuto)
		{
			using PipelineSlots::Id;
			const bool nvof = opticalFlow && motionAheadFrames > 0 && slots.Runs(Id::MotionEstimation) &&
				slots.Runs(Id::MotionConsumers);
			const bool sourceLookahead = sourceResolutionAuto && slots.Runs(Id::ScalingRebase);
			return nvof || sourceLookahead;
		}

		// frame_analysis_store (default off until the big test; the Original pathway never runs it).
		// fullLumaReaders (FullLumaReaders above; WP-15 adds LED full coverage): only then is the shared
		// plane decoded (audit M1). recordReaders: a running slot reads the measured record groups;
		// only then is the measurement pass run (none on this branch: consumers register in WP-13..16,
		// each behind its own slot's Runs()). With neither, an arriving frame costs nothing.
		//
		// 15c-c8 (coordinator ruling 2026-11-15, the owner's demand-driven principle): the store RUNS while configured (`enabled`)
		// OR demanded by a registered consumer (ApplyDemand, from SourceFrameTap::SetStoreDemand: the skeleton raises it for a
		// consumer that needs the lane's results, e.g. an enabled LED drive). The configured value is never changed; the demand
		// is withdrawn with the consumer and never made in the Original pathway (whose arrivals the host does not hand over).
		void Configure(bool enabled, bool fullLumaReaders = false, bool recordReaders = false)
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_fullLumaReaders = fullLumaReaders;
			m_recordReaders = recordReaders;
			m_configured = enabled;
			ApplyLocked();   // GF-P2b S3 (2): sets this Host's SharedCount share from the effective state
		}

		// The consumer demand (SourceFrameTap's applier, called with its demand mutex held; the skeleton's render thread).
		void ApplyDemand(bool demanded)
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_demanded = demanded;
			ApplyLocked();
		}

		// True while the store runs only because of a consumer demand (configured off).
		bool RaisedByDemand() const { return m_raisedByDemand.load(std::memory_order_acquire); }

		bool Enabled() const
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			return m_enabled;
		}

		// For the static PrepareFrameAnalysis: give a freshly prepared source its (empty) shared plane
		// before it is cached and copied out, so every reader of this frame shares one decode.
		static void AttachIfEnabled(VpvAnalysisLumaSource& source)
		{
			if (SharedCount().load(std::memory_order_acquire) > 0 || SourceFrameTap::AnyWants())
				AttachSharedLuma(source);
		}

		// VP-V DIV-AN-01 either/or (merge 2026-10-31): the analysis code domain of the static
		// PrepareFrameAnalysis (AnalysisFrameInput::vpLimitedDomain). Settings apply sets it from
		// source_coding_fixes (Original pathway: off = Bill's delivered codes). Per module (the
		// renderer DLL and the GUI each link the library); default on = the VP-V default, which
		// the GUI's VP-only HDR veto grid keeps.
		static void SetLimitedDomain(bool limited)
		{
			LimitedDomainFlag().store(limited, std::memory_order_release);
		}
		static bool LimitedDomain()
		{
			return LimitedDomainFlag().load(std::memory_order_acquire);
		}

		// From the delay budget (queue frames; the look-ahead window walks the queue). Resizing
		// forgets the records (a new epoch), so it happens only when the depth changes.
		void SetRingDepth(int queueFrames, int lookaheadFrames)
		{
			const size_t depth = FrameAnalysis::RingDepth(queueFrames, lookaheadFrames);
			std::lock_guard<std::mutex> lock(m_mutex);
			m_pendingDepth = depth;   // off: remembered, applied when switched on
			if (m_enabled && depth != m_store.Depth()) m_store.Resize(depth);
		}

		// A converted frame entered the queue (the conversion thread). picture: Bill's active-picture
		// decision when known (read only), else empty = the full raster. A captured repeat points at
		// the last unique frame (no re-measure). Never waits for the worker.
		// cadence (C7b): the ingress policy's pulldown facts for this frame (queue_timing/CadenceFeed.h), or
		// null (detection off / not a captured frame). It is published HERE because the record exists only
		// once this call has begun it (the ingress decision runs before the frame has a record); it is written
		// before MarkRepeat so a captured repeat keeps its phase and film rate beside repeatOf. Nothing runs
		// for it while the store is off (the early return below).
		void OnArrival(uint64_t seq, const VpvAnalysisLumaSource& source, const FrameAnalysis::Rect& picture,
			int64_t captureQpc, bool captureRepeat, const FrameAnalysis::Cadence* cadence = nullptr)
		{
			uint64_t original = 0;
			bool repeat = false;
			bool decodePlane = false, measure = false;
			const void* owner = m_owner.load(std::memory_order_acquire);
			const bool tapWants = SourceFrameTap::Wants(owner);   // one atomic load with no sink registered
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				if (!m_enabled || !source.IsValid()) return;
				decodePlane = m_fullLumaReaders || tapWants;
				measure = m_recordReaders;
				if (!decodePlane && !measure) return;   // nothing runs that would read it
				repeat = captureRepeat && m_haveUnique;
				original = m_lastUnique;
				if (!captureRepeat)
				{
					m_lastUnique = seq;
					m_haveUnique = true;
				}
			}
			FrameAnalysis::Identity identity;
			identity.seq = seq;
			identity.captureQpc = captureQpc;
			identity.width = source.width;
			identity.height = source.height;
			identity.encoding = static_cast<uint32_t>(source.encoding);
			identity.colorspace = static_cast<uint32_t>(source.colorspace);
			identity.range = source.CodesFullRange() || source.fullRangeYuv ?
				FrameAnalysis::SourceRange::Full : FrameAnalysis::SourceRange::Limited;
			identity.pictureFromFallback = picture.Empty();
			identity.picture = picture.Empty() ? FrameAnalysis::Rect{ 0, 0, source.width, source.height } : picture;
			identity.sourceGeneration = source.generation;
			bool recordAlreadyBegun = false;
			if (repeat)
			{
				m_store.Begin(identity, measure ? FrameAnalysis::kMeasuredGroups : 0u);
				if (cadence)
					m_store.PublishCadence(seq, *cadence);
				if (measure && m_store.MarkRepeat(seq, original))
				{ // S2 PROD-L1: keep SourceFrameTap delivery consistent on repeats
					if (!tapWants) return;
					measure = false;
					recordAlreadyBegun = true;
				}
			}
			Job job;
			job.identity = identity;
			job.source = source;
			job.decodePlane = decodePlane;
			job.measure = measure;
			job.recordAlreadyBegun = recordAlreadyBegun;
			job.owner = tapWants ? owner : nullptr;
			job.host = owner;
			m_producer.Submit(std::move(job));
			if (cadence && !recordAlreadyBegun)
				m_store.PublishCadence(seq, *cadence);   // Submit began the record (false only when the store went off meanwhile)
		}

		// MotionValidity::Cause (as its integer value): the ONE discontinuity epoch, shared with the
		// vectors-valid state (vp-vector-validity).
		void OnDiscontinuity(int motionValidityCause)
		{
			{
				// LN-5: a captured repeat after a resync must not point at a pre-resync unique frame.
				std::lock_guard<std::mutex> lock(m_mutex);
				m_lastUnique = 0;
				m_haveUnique = false;
			}
			m_store.Invalidate(FromMotionCause(motionValidityCause));
		}

		// LN-5: queued jobs dropped unprocessed (no publish) because they predate the last Invalidate.
		uint64_t StaleJobsDropped() const { return m_producer.StaleDropped(); }

		static FrameAnalysis::Discontinuity FromMotionCause(int cause)
		{
			using D = FrameAnalysis::Discontinuity;
			switch (cause)   // MotionValidity::Cause order
			{
			case 0: return D::SourceChange;     // Resync
			case 1: return D::QueueFlush;       // QueueReset
			case 2: return D::DroppedFrame;     // Gap
			case 3: return D::DuplicatedFrame;  // CadenceRepeat (a hard break)
			case 4: return D::DroppedFrame;     // DriftDrop
			case 7: return D::FormatChange;     // SourceFormatChange
			case 8: return D::SeekOrReset;      // Seek
			default: return D::SettingsChange;  // SmoothMotionMix, RebaseChange, MotionSourceChange, SettingsChange
			}
		}

		// "Fallbacks engaged: frame analysis (<reason>)" while the worker drops frames; else false.
		bool FallbackReason(std::string& reason) const { return m_producer.Behind(reason); }

		std::string Summary() const
		{
			std::string text = m_store.Summary();
			if (m_producer.Running())
			{
				char tail[96] = {};
				std::snprintf(tail, sizeof(tail), ", producer %llu frames (last %.1f ms, %llu dropped)",
					static_cast<unsigned long long>(m_producer.Processed()), m_producer.LastMs(),
					static_cast<unsigned long long>(m_producer.Dropped()));
				text += tail;
			}
			return text;
		}

		FrameAnalysis::Store& Store() { return m_store; }
		const FrameAnalysis::Store& Store() const { return m_store; }
		Producer& Worker() { return m_producer; }

	private:
		// m_mutex held. The one place the store and its worker start or stop: effective = configured OR demanded.
		void ApplyLocked()
		{
			const bool enabled = m_configured || m_demanded;
			// GF-P2b S3 (2): the shared-plane want follows the EFFECTIVE state (a demand-raised store with full-luma readers shares
			// one decode too), before the early return, so a readers-only Configure on a running store updates it as well.
			// FIX-SF (R4 gate): per Host, as its own transition of the process-wide SharedCount, so one Host never turns off another's.
			const bool sharedWanted = enabled && m_fullLumaReaders;
			if (sharedWanted != m_sharedWanted)
			{
				m_sharedWanted = sharedWanted;
				SharedCount().fetch_add(sharedWanted ? 1 : -1, std::memory_order_acq_rel);
			}
			m_raisedByDemand.store(enabled && !m_configured, std::memory_order_release);
			if (enabled == m_enabled) return;
			m_enabled = enabled;
			m_store.SetEnabled(enabled);
			if (enabled)
			{
				if (m_pendingDepth && m_pendingDepth != m_store.Depth()) m_store.Resize(m_pendingDepth);
				m_producer.Start();
			}
			else
			{
				m_producer.Stop();
				ReleasePlanePool(m_owner.load(std::memory_order_acquire));
			}
			m_lastUnique = 0;
			m_haveUnique = false;
		}

		// FIX-SF (R4 gate): the number of Hosts that want a shared plane (each counts once, under its own m_mutex).
		static std::atomic<int>& SharedCount()
		{
			static std::atomic<int> count{ 0 };
			return count;
		}
		static std::atomic<bool>& LimitedDomainFlag()
		{
			static std::atomic<bool> flag{ true };
			return flag;
		}

		mutable std::mutex m_mutex;
		FrameAnalysis::Store m_store;
		Producer m_producer;
		std::atomic<const void*> m_owner{ nullptr };
		bool m_enabled = false;      // the store runs: m_configured || m_demanded (ApplyLocked)
		bool m_configured = false;   // frame_analysis_store && !Original (Configure)
		bool m_demanded = false;     // 15c-c8: a registered consumer's demand (ApplyDemand)
		std::atomic<bool> m_raisedByDemand{ false };
		bool m_fullLumaReaders = false;
		bool m_sharedWanted = false;   // FIX-SF: this Host's contribution to SharedCount (under m_mutex)
		bool m_recordReaders = false;
		size_t m_pendingDepth = 0;
		uint64_t m_lastUnique = 0;
		bool m_haveUnique = false;
	};
}
