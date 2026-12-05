// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Camera link (K4-2): the guide LANE job. The guide of pair N (p7g_camera_guide) is a pure function of camera(N) = P7(N) (d = 0:
// the on-time fit of the SAME pair) and P4(N), so the camera worker can make it ahead of the matcher: right after that fit, once
// P4(N) is published. The live fill is the render thread's own GuidanceScheduler::Guide(N); both run the SAME unit (BuildGuide), so
// their results are identical (GuideProductTests, GuidanceWiringTests pin it byte for byte).
//   OnFitDone(seq)   the camera worker, after the record of `seq` was published: pair `seq` becomes WANTED when that record was
//                    published ON TIME (OnTimeVerdictOfSlot over the P7 slot, the publish-side checks). A record that is not on time wants
//                    nothing: the render runs that pair unguided and counts the cause. A lane result can never be WRONG: the render
//                    uses it only for the very record, thresholds and switches it reads itself.
//   Pump()           tries every wanted pair through GuidanceScheduler::TryPublishLane:
//                      Published  stored for the render (the lane fill)
//                      NotReady   P4(N) is not there yet: stays wanted, asked again at the next Pump
//                      Discarded  the render asked first (its live fill stands; the late lane result is counted and dropped)
//                      Off        no switch is on: forgotten
// The worker calls Pump() after every OnFitDone; the render thread may call it once per frame (FrameStart) as the "P4(N) arrived"
// trigger. Only ONE thread pumps at a time (a second concurrent call returns 0), so a pair is never published twice.
// The wanted set is bounded; the oldest entry is dropped and counted (visible), never waited for. Nothing here allocates a thread or
// a product: with all switches off OnFitDone() adds nothing (LaneWanted() is false) and the job costs one locked branch.
// C++14, deterministic apart from WHEN a pump runs (never WHAT it computes).
#pragma once

#include "GuidanceScheduler.h"

#include <cstdint>
#include <mutex>
#include <vector>

namespace CameraLink
{
	class GuideLaneJob
	{
	public:
		struct Stats
		{
			uint64_t wanted = 0, published = 0, retried = 0, discarded = 0, dropped = 0;
		};

		GuideLaneJob(GuidanceScheduler& scheduler, ICameraLink& link, size_t capacity = 16)
			: m_sched(scheduler), m_link(link), m_cap(capacity < 2 ? 2 : capacity) {}

		// The P7 product's bytes of the lane the on-time record is published into (Lease(kP7CameraFit) of the on-time target): the job reads the
		// on-time verdict from that slot, never from the link's pool. Null = no slot: no pair is wanted. Set before the observer is registered.
		void SetP7Source(VpSkeleton::LaneLeaseSource source) { m_p7Source = std::move(source); }
		void OnFitDone(uint64_t fitSeq);
		// Returns the number of pairs stored this call.
		size_t Pump();
		// A discontinuity: wanted pairs belong to the old numbering.
		void Reset();
		size_t Pending() const;
		Stats GetStats() const;

	private:
		GuidanceScheduler& m_sched;
		ICameraLink& m_link;
		VpSkeleton::LaneLeaseSource m_p7Source;
		size_t m_cap;
		mutable std::mutex m_mutex;   // m_wanted, m_stats
		std::mutex m_pumpMutex;       // one pumper at a time
		std::vector<uint64_t> m_wanted;
		uint64_t m_lastWanted = ~uint64_t(0);
		Stats m_stats;
	};
}
