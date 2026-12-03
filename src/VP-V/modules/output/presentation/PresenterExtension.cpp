// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// This TU is built without the pch (NotUsing), so it does not get the pch's NOMINMAX. Define it before any include:
// PresenterAfterPresent.h brings in <windows.h>, and Bill's DebugLogRetention.h (via DebugLog.h) uses the plain
// std::numeric_limits<size_t>::max() form that the windows.h max macro breaks.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "PresenterExtension.h"

// RenderAheadPolicy.h before PresenterAfterPresent.h: the latter includes <windows.h> (min / max macros) and
// the Presenter's inline bodies use the plain std::min / std::max forms.
#include <VP-V/modules/output/presentation/RenderAheadPolicy.h>
#include "PresenterAfterPresent.h"

#include <DebugLog.h>

#include <utility>

namespace Vpv
{
	namespace Presentation
	{
		namespace RE = RendererExtension;

		std::shared_ptr<PresenterExtension::PresentEnd> PresenterExtension::EndFor(const void* host, bool create)
		{
			std::shared_ptr<PresentEnd> end = ends_.Find(host);
			if (!end && create && host)
			{
				end = std::make_shared<PresentEnd>();
				end->host = host;
				if (!ends_.Put(host, end))
					end = ends_.Find(host);   // claimed meanwhile (same renderer) or the table is full (no fact: R14 = the host's value)
			}
			return end;
		}

		// R11: the SyncInterval of the main present about to be made = the holds the last plan left after its last
		// extra (Presenter::mainInterval, set by the extras' commit), consumed here so that every exit of the render
		// consumes it (bug hunt 05 L2); clamped by TakeMainInterval. The Presenter's frame starts (no plan queued yet).
		bool PresenterExtension::OnPlanPresent(RE::FrameContext& c, RE::PresentPlan& plan)
		{
			if (const std::shared_ptr<PresentEnd> end = ends_.Find(c.host))
				end->valid.store(false, std::memory_order_release);   // a new frame: its present end is not known yet (before the Presenter's own Original check, so no stale end outlives a switch back)
			RenderAhead::Presenter* p = plan.presenter;
			if (!p || p->originalPathway)
				return false;   // nothing in the Original pathway: the host presents at interval 1 (Bill)
			p->BeginFrame();
			const int pending = std::exchange(p->mainInterval, 1);
			plan.interval = static_cast<uint32_t>(p->TakeMainInterval(pending));
			return true;
		}

		// R12: the render-ahead step of the host's present block (PresenterAfterPresent: the frozen copy of the host's
		// block is its test) and the present-end fact for R14. The outcome carries the raise-only lead; the host applies it.
		void PresenterExtension::OnAfterPresent(RE::FrameContext& c, RE::PresentContext& pc)
		{
			RenderAhead::Presenter* p = pc.presenter;
			if (!p || p->originalPathway)
				return;
			static const int64_t qpcHz = []() { LARGE_INTEGER hz; hz.QuadPart = 0; QueryPerformanceFrequency(&hz); return static_cast<int64_t>(hz.QuadPart); }();
			const std::shared_ptr<PresentEnd> end = EndFor(c.host, true);
			bool havePresentId = false;
			uint32_t presentId = 0;
			if (pc.native && pc.submitted && !pc.extrasSpentTime)
			{
				UINT id = 0;
				if (SUCCEEDED(pc.native->GetLastPresentCount(&id)))
				{
					havePresentId = true;
					presentId = static_cast<uint32_t>(id);
				}
			}
			RenderAhead::AfterPresentFacts f;
			// The host's extras branch ran only for AfterLastExtra (rendered && submitted && de-judder active && extras
			// allowed, the condition the host and the B3-Z call share); NoExtras is the B3-Z spare's name for the host's
			// plain branch after a present, so for the Presenter it is Plain.
			f.kind = pc.kind == RE::AfterPresentKind::AfterLastExtra ?
				(pc.extrasSpentTime ? RenderAhead::AfterPresentKind::AfterLastExtra : RenderAhead::AfterPresentKind::NoExtras) :
				RenderAhead::AfterPresentKind::Plain;
			f.originalPathway = false;   // the host did not call in Original; the Presenter's own fact is checked above
			f.rendered = pc.rendered;
			f.submitted = pc.submitted;
			f.targetTimingKnown = pc.targetTimingKnown;
			f.hostTargetLeadMs = pc.hostTargetLeadMs;
			f.openLoop = pc.openLoop;
			f.now = pc.now;
			// P6-S4-MATCHED (Slice 5 HIGH-02 / Slice 6 HIGH-01): on the Plain path at matched rates
			// (maxExtras == 0), plan and commit frame N+1 so Schedule continuity, targetLeadMs, open-loop
			// estimatedLeadMs, and the B3-Z post-present slot stay alive across consecutive frames.
			if (f.kind == RenderAhead::AfterPresentKind::Plain && pc.rendered && pc.submitted && !p->committed &&
				p->Active(p->matchedRate.enabled) && p->matchedRate.sourceHz > 0.0 && p->matchedRate.displayHz > 0.0)
			{
				RenderAhead::MatchedRateInput in;
				in.renderAheadOn = p->matchedRate.enabled;
				in.sourcePeriod = 1.0 / p->matchedRate.sourceHz;
				in.displayPeriod = 1.0 / p->matchedRate.displayHz;
				in.mainPresentId = havePresentId ? presentId : 0;
				if (pc.swapEndQpc > 0 && qpcHz > 0)
				{
					const double swapEndSec = static_cast<double>(pc.swapEndQpc) / static_cast<double>(qpcHz);
					in.swapEndSeconds = swapEndSec;
					in.now = (pc.now > 0.0 && std::abs(pc.now - swapEndSec) < 1.0) ? pc.now : swapEndSec;
					if (end && end->lastSyncQpc > 0)
					{
						const double gridSec = static_cast<double>(end->lastSyncQpc) / static_cast<double>(qpcHz);
						if (std::abs(gridSec - in.now) < 60.0)
							in.gridVsync = gridSec;
					}
				}
				else
				{
					in.now = pc.now;
				}
				const RenderAhead::MatchedRatePlan plan = RenderAhead::PlanMatchedRate(*p, in);
				if (plan.valid && RenderAhead::CommitMatchedRate(*p, plan, in))
				{
					f.matchedRatePlan = true;
					p->matchedRate.active = true;
					p->matchedRate.releaseAt = plan.releaseAt;
					p->matchedRate.postPresentSlotSeconds = plan.postPresentSlotSeconds;
				}
				else
				{
					p->matchedRate.active = false;
					p->matchedRate.releaseAt = 0.0;
					p->matchedRate.postPresentSlotSeconds = 0.0;
				}
			}
			else if (f.kind == RenderAhead::AfterPresentKind::Plain)
			{
				p->matchedRate.active = false;
				p->matchedRate.releaseAt = 0.0;
				p->matchedRate.postPresentSlotSeconds = 0.0;
			}
			const RenderAhead::AfterPresentResult r = RenderAhead::PresenterAfterPresent(*p, f, pc.native);
			pc.outcome.committed = r.committed;
			pc.outcome.targetLeadMs = r.targetLeadMs;
			pc.outcome.raiseTargetLead = r.raised;
			pc.outcome.estimatedLeadMs = r.estimatedLeadMs;
			if (end)
			{
				if (r.statistics.available && r.statistics.syncQpc > 0)
					end->lastSyncQpc = r.statistics.syncQpc;
				end->qpc.store(pc.swapEndQpc, std::memory_order_relaxed);
				end->extrasSpentTime.store(pc.extrasSpentTime, std::memory_order_relaxed);
				end->valid.store(true, std::memory_order_release);
				ObservePresentVsync(*end, pc, r, havePresentId, presentId);
			}
		}

		// CG-PVH: present-vs-vsync histogram. Log-only (nothing here reaches a present). The statistics are the read
		// PresenterAfterPresent already made (no second GetFrameStatistics); the one extra DXGI call is
		// GetLastPresentCount, the id of the present just made, to pair its swap end with the statistics' PresentCount.
		// An extras frame's last present is an extra, not the main one, so its lead is not recorded (the hold still is).
		void PresenterExtension::ObservePresentVsync(PresentEnd& end, const RE::PresentContext& pc,
			const RenderAhead::AfterPresentResult& r, bool havePresentId, uint32_t presentId)
		{
			static const int64_t qpcHz = []() { LARGE_INTEGER hz; hz.QuadPart = 0; QueryPerformanceFrequency(&hz); return static_cast<int64_t>(hz.QuadPart); }();
			if (qpcHz <= 0)
				return;
			if (havePresentId)   // a present that was not made keeps the previous id: not noted again
				end.vsync.NoteSubmitted(presentId, pc.swapEndQpc);
			PresentVsyncSample s;
			s.read = r.statistics.read;
			s.available = r.statistics.available;
			s.disjoint = r.statistics.disjoint;
			s.hr = static_cast<int32_t>(r.statistics.result);
			s.presentCount = r.statistics.presentCount;
			s.presentRefreshCount = r.statistics.presentRefreshCount;
			s.syncRefreshCount = r.statistics.syncRefreshCount;
			s.syncQpc = r.statistics.syncQpc;
			end.vsync.Observe(s);
			if (end.vsync.ReportDue(pc.swapEndQpc, qpcHz))
				DebugLog::Log("%s", end.vsync.TakeLine(pc.swapEndQpc, qpcHz).c_str());
		}

		// R14: the frame's present end. After an extras frame the queue timing measures from the moment the main present
		// was done (the extras spent time after it). Coordinator ruling D1 (2026-11-12): the host keeps Bill's read
		// `dejudderExtrasSpentTime ? dejudderMainDoneQpc : now` (the stamp of its main-presented callback) and hands it
		// in as billQpc, so the timing is byte-identical to the base; the module confirms that value after an extras frame
		// (never the R12 swap end, which is earlier: right after the submit). Otherwise the host's value stands too.
		void PresenterExtension::OnResolveTime(RE::FrameContext& c, RE::TimeQuery& q)
		{
			if (q.kind != RE::TimeKind::FramePresentEnd)
				return;
			const std::shared_ptr<PresentEnd> end = ends_.Find(c.host);
			if (!end || !end->valid.load(std::memory_order_acquire) || !end->extrasSpentTime.load(std::memory_order_relaxed))
				return;
			q.qpc = q.billQpc;   // the host's main-presented stamp (D1), not end->qpc
		}

		void PresenterExtension::OnLifecycle(RE::LifecycleFacts& f)
		{
			if (f.kind == RE::Lifecycle::GpuReleased || f.kind == RE::Lifecycle::Shutdown)
				ends_.Remove(f.host, true);
		}

		void RegisterPresenterExtension()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new PresenterExtension()));
		}
	}
}
