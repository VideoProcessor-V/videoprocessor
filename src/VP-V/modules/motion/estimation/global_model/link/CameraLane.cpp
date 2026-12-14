// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// LAG BRIDGE UNTIL SK-W2: the lagged seal of P7 / P8 only (the skeleton lane seals at N; P7(N) exists at N + lag). See CameraLane.h.
#include "CameraLane.h"
#include "CameraFitFieldPod.h"

#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/motion/estimation/global_model/CameraTestSeams.h>

#include <string>

namespace CameraLink
{
	namespace
	{
		constexpr uint64_t kMaxJump = 64;       // frames the sequence may advance between two calls before the lane is rebuilt
		constexpr size_t kFieldMarks = 256;
	}

	CameraLane::~CameraLane()
	{
		DetachSkeletonHooks();
	}

	bool CameraLane::Build(uint32_t width, uint32_t height, bool labels, std::shared_ptr<VpIndicator::Indicator> indicator,
		bool smoothed, uint8_t laneLead)
	{
		Clear();
		VpSkeleton::GraphSettings gs;
		gs.dims.width = width;
		gs.dims.height = height;
		gs.renderAhead = kSealLag;   // the rings hold history + 1 + kSealLag frames: nothing is reclaimed before its seal
		gs.laneLead = laneLead;
		gs.queueDepth = 16;
		gs.lookAheadWalk = 0;
		gs.ofaPresent = false;       // P2 resolves to the matcher pair P2m (the camera never starts an optical-flow engine)
		// The same declarations the skeleton lane receives as the camera's external demand (CameraExtension).
		CameraDemandInput demand = LiveCameraDemand(labels);
		if (smoothed)
			demand.active[static_cast<int>(CameraConsumer::DejudderWarp)] = true;   // K9-1: pulls kP9CameraSmoothed (reduced to P7 when lead < 2)
		std::vector<VpSkeleton::ConsumerDecl> consumers;
		DeclareCameraConsumers(demand, consumers);
		std::shared_ptr<State> st = std::make_shared<State>();
		st->graph = VpSkeleton::BuildGraph(VpSkeleton::SkeletonProducts(), consumers, gs);
		if (!st->graph.valid)
		{
			m_error = st->graph.ErrorText();
			return false;
		}
		st->table.reset(new VpSkeleton::SlotTable(st->graph));
		const VpSkeleton::Node* p7 = st->table->NodeOf(VpSkeleton::kP7CameraFit);
		if (!p7)
		{
			m_error = "the camera graph has no P7 node";
			return false;
		}
		st->p7Bytes.reset(new VpSkeleton::CpuBuffers(*p7));
		if (const VpSkeleton::Node* pf = st->table->NodeOf(VpSkeleton::kCameraFitField))
		{
			// Test-only seam (CameraTestSeams.h): unarmed = one relaxed load reading 0, zero behaviour change.
			if (const size_t overrideBytes = CameraModel::CameraTestSeams::TakeFitFieldSlotBytesOverride())
			{
				VpSkeleton::Node pfNode = *pf;
				pfNode.bufferBytes = static_cast<uint64_t>(overrideBytes);
				st->fieldBytes.reset(new VpSkeleton::CpuBuffers(pfNode));
			}
			else
				st->fieldBytes.reset(new VpSkeleton::CpuBuffers(*pf));
			// Startup check (visible failure): the product slot must hold the largest pod a fit can produce at this source size.
			const size_t worst = WorstCaseFitFieldPodBytes(width, height);
			if (st->fieldBytes->Bytes() < worst)
			{
				m_error = "camera fit field product too small: slot " + std::to_string(st->fieldBytes->Bytes()) + " B < worst-case field "
					+ std::to_string(worst) + " B at " + std::to_string(width) + "x" + std::to_string(height) + " (labels would be missing)";
				return false;
			}
		}
		const VpSkeleton::Node* p9 = st->table->NodeOf(VpSkeleton::kP9CameraSmoothed);
		if (p9)
			st->p9Bytes.reset(new VpSkeleton::CpuBuffers(*p9));
		st->indicator = std::move(indicator);
		st->generation = m_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
		m_labels = labels && st->table->NodeOf(VpSkeleton::kP8CameraLabels) != nullptr;
		m_smoothed = smoothed && p9 != nullptr;
		m_effectiveLead = m_smoothed ? static_cast<int>(p9->declaredLead < laneLead ? p9->declaredLead : laneLead) : 0;
		std::atomic_store(&m_state, st);
		m_width = width;
		m_height = height;
		m_fieldMark.assign(kFieldMarks, 0);
		return true;
	}

	void CameraLane::Clear()
	{
		DetachSkeletonHooks();
		m_fill = nullptr;
		if (m_state)
		{
			// The counter moves first: a lease read after this is invalid and newer than every lease of the dropped state.
			m_generation.fetch_add(1, std::memory_order_acq_rel);
			std::atomic_store(&m_state, std::shared_ptr<State>());   // the state dies with its last lease holder
		}
		m_error.clear();
		m_width = m_height = 0;
		m_labels = false;
		m_smoothed = false;
		m_effectiveLead = 0;
		m_started = false;
		m_lastSeq = 0;
		m_nextToSeal = 0;
		m_markers = 0;
		m_markerFailures = 0;
		m_sealedFrames = 0;
		m_fieldMark.clear();
	}

	VpSkeleton::LaneLease CameraLane::Lease(VpSkeleton::ProductId bytesProduct) const
	{
		VpSkeleton::LaneLease l;
		const std::shared_ptr<State> st = std::atomic_load(&m_state);
		if (!st)
		{
			// Read after the state: a Build racing this call publishes a valid lease of this same (or a newer) generation, which then
			// replaces the invalid one (LaneLeaseNewer).
			l.generation = m_generation.load(std::memory_order_acquire);
			return l;
		}
		l.hold = st;
		l.table = st->table.get();
		l.bytes = bytesProduct == VpSkeleton::kP7CameraFit ? st->p7Bytes.get()
			: (bytesProduct == VpSkeleton::kCameraFitField ? st->fieldBytes.get()
			: (bytesProduct == VpSkeleton::kP9CameraSmoothed ? st->p9Bytes.get() : nullptr));
		l.indicator = st->indicator.get();
		l.generation = st->generation;
		return l;
	}

	VpSkeleton::LaneLeaseSource CameraLane::Source(VpSkeleton::ProductId bytesProduct) const
	{
		const CameraLane* self = this;
		return [self, bytesProduct]() { return self->Lease(bytesProduct); };
	}

	int CameraLane::LabelRing() const
	{
		const VpSkeleton::SlotTable* t = Table();
		const VpSkeleton::Node* n = t ? t->NodeOf(VpSkeleton::kP8CameraLabels) : nullptr;
		return n ? static_cast<int>(n->ring) : 0;
	}

	int CameraLane::LabelLive() const
	{
		const VpSkeleton::SlotTable* t = Table();
		const VpSkeleton::Node* n = t ? t->NodeOf(VpSkeleton::kP8CameraLabels) : nullptr;
		return n ? static_cast<int>(n->livePool) : 0;
	}

	void CameraLane::NoteField(uint64_t seq)
	{
		if (!m_fieldMark.empty())
			m_fieldMark[static_cast<size_t>(seq % m_fieldMark.size())] = seq + 1;
	}

	bool CameraLane::OnFrame(uint64_t seq, VpIndicator::Indicator& indicator, Sealed& out)
	{
		out = Sealed();
		if (!m_state || seq == 0)
			return true;
		if (m_started && (seq <= m_lastSeq || seq > m_lastSeq + kMaxJump))
			return false;
		if (!m_started)
		{
			m_started = true;
			// Warm-up: the frame before the first one gets its markers too (tolerating the failures its lag-1 inputs cause), so the first
			// real frame finds its lag-1 ancestors (P2m reads P1 at lag 1). It is sealed and released like any frame, or its ring slot
			// would never come back.
			const uint64_t warm = seq - 1;
			PublishMarkers(warm, indicator, true);
			m_nextToSeal = warm;
		}
		m_lastSeq = seq;
		PublishMarkers(seq, indicator, false);
		const uint64_t lag = kSealLag;
		while (m_nextToSeal + lag <= seq)
		{
			SealOne(m_nextToSeal, indicator, out);
			++m_nextToSeal;
		}
		return true;
	}

	// Every node but P7..P9 and the P7 fit field, in topological order, as a lane producer would publish it: the ancestors recorded, the honoured stamp
	// read AFTER the pins. The slot content is empty (see the header): what it carries is the ancestry the lagged seal checks.
	void CameraLane::PublishMarkers(uint64_t seq, VpIndicator::Indicator& indicator, bool warmUp)
	{
		VpSkeleton::SlotTable& table = *m_state->table;
		for (size_t i = 0; i < table.Count(); ++i)
		{
			const VpSkeleton::Node& n = table.NodeAt(i);
			if (n.id == VpSkeleton::kP7CameraFit || n.id == VpSkeleton::kCameraFitField || n.id == VpSkeleton::kP8CameraLabels || n.id == VpSkeleton::kP9CameraSmoothed)
				continue;
			VpSkeleton::SlotSet& set = table.At(i);
			VpSkeleton::LaneTicket ticket;
			if (set.Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &ticket) != VpSkeleton::ClaimResult::Claimed)
				continue;
			if (!set.StartWriting(ticket))
			{
				set.Abandon(ticket);
				if (!warmUp)
					++m_markerFailures;
				continue;
			}
			VpAncestry::Header& hdr = set.LaneHeader(ticket);
			VpSkeleton::LaneInputs pins;
			if (!table.LaneAncestors(n.id, seq, hdr, pins))
			{
				// An input slot is missing: never publish a header with an empty ancestor list (the seal would read it as complete).
				pins.Unpin();
				set.Abandon(ticket);
				if (!warmUp)
					++m_markerFailures;
				continue;
			}
			hdr.honoured = indicator.StampOf(seq);
			set.Publish(ticket);
			pins.Unpin();
			++m_markers;
		}
	}

	void CameraLane::SealOne(uint64_t seq, VpIndicator::Indicator& indicator, Sealed& out)
	{
		VpSkeleton::SlotTable& table = *m_state->table;
		const VpIndicator::Stamp stamp = indicator.StampOf(seq);
		CameraLabelFill* fill = m_fill;
		if (fill != nullptr)
			fill->MirrorOnTimeInputsToLane(seq);
		// A product the seal rejects is filled live only for P8 (the labels, from a SEALED P7); P7 has no live fill (D-K1: the fit
		// never runs on the render thread) and the markers are published every frame, so every other fill is declined.
		const std::vector<VpSkeleton::ProductFrameResult>& res = table.Resolve(seq, stamp,
			[fill](const VpSkeleton::Node& n, uint64_t s, int live, VpAncestry::Header& hdr, uint32_t) -> bool {
				return fill != nullptr && n.id == VpSkeleton::kP8CameraLabels && fill->FillLive(s, live, hdr);
			});
		out.any = true;
		out.seq = seq;
		out.p7Published = false;
		for (const VpSkeleton::ProductFrameResult& r : res)
			if (r.id == VpSkeleton::kP7CameraFit)
				out.p7Published = r.seal.outcome == VpSkeleton::SealOutcome::Sealed && r.seal.reason == VpSkeleton::SealReason::Accepted &&
					!r.liveFilled;
		out.hadField = !m_fieldMark.empty() && m_fieldMark[static_cast<size_t>(seq % m_fieldMark.size())] == seq + 1;
		table.ReleaseAfter(seq);
		++m_sealedFrames;
	}

	void CameraLane::AttachSkeletonHooks(Vpv::Skeleton::IExternalDemand* demand, const void* host)
	{
		DetachSkeletonHooks();
		if (demand == nullptr || host == nullptr)
			return;
		std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
		m_hookAlive = alive;
		m_hookDemand = demand;
		m_hookHost = host;
		CameraLane* self = this;
		// Lock order: skeleton seal -> observer (observer touches only local atomics; NEVER re-enters SkeletonModule).
		demand->SetSealObserver(host, [self, alive](uint64_t seq, const std::vector<VpSkeleton::ProductFrameResult>& results) {
			if (!alive->load(std::memory_order_acquire))
				return;
			uint8_t flags = 0;
			for (const VpSkeleton::ProductFrameResult& r : results)
			{
				if (r.pending || r.late)
					continue;
				if (r.id == VpSkeleton::kP7CameraFit && r.final == VpSkeleton::SealOutcome::Sealed && !r.liveFilled)
					flags = static_cast<uint8_t>(flags | 1u);
				else if (r.id == VpSkeleton::kP8CameraLabels && r.final == VpSkeleton::SealOutcome::Sealed)
				{
					flags = static_cast<uint8_t>(flags | 2u);
					if (r.liveFilled)
						flags = static_cast<uint8_t>(flags | 4u);
				}
			}
			self->m_lastSkeletonSealFlags.store(flags, std::memory_order_release);
			self->m_lastSkeletonSealSeq.store(seq, std::memory_order_release);
			self->m_skeletonSealsObserved.fetch_add(1, std::memory_order_relaxed);
		});
		// External live fill serves ONLY kP8CameraLabels (from a sealed P7); P7/p7f/P2/P3 stay declined (D-K1).
		demand->SetExternalLiveFill(host, [self, alive](const VpSkeleton::Node& n, uint64_t seq, int liveIndex, VpAncestry::Header& hdr, uint32_t) -> bool {
			if (!alive->load(std::memory_order_acquire) || n.id != VpSkeleton::kP8CameraLabels)
				return false;
			CameraLabelFill* fill = self->m_fill;
			if (fill != nullptr && fill->FillLive(seq, liveIndex, hdr))
			{
				self->m_externalP8LiveFills.fetch_add(1, std::memory_order_relaxed);
				return true;
			}
			self->m_externalP8LiveDeclines.fetch_add(1, std::memory_order_relaxed);
			return false;
		});
	}

	void CameraLane::DetachSkeletonHooks()
	{
		if (m_hookAlive)
		{
			m_hookAlive->store(false, std::memory_order_release);
			m_hookAlive.reset();
		}
		if (m_hookDemand != nullptr)
		{
			m_hookDemand->SetSealObserver(m_hookHost, Vpv::Skeleton::IExternalDemand::SealObserver());
			m_hookDemand->SetExternalLiveFill(m_hookHost, Vpv::Skeleton::IExternalDemand::ExternalLiveFill());
			m_hookDemand = nullptr;
			m_hookHost = nullptr;
		}
	}

	CameraLane::SkeletonSealObservation CameraLane::LastSkeletonSeal() const
	{
		SkeletonSealObservation out;
		out.seq = m_lastSkeletonSealSeq.load(std::memory_order_acquire);
		const uint8_t flags = m_lastSkeletonSealFlags.load(std::memory_order_acquire);
		out.p7Sealed = (flags & 1u) != 0;
		out.p8Sealed = (flags & 2u) != 0;
		out.p8LiveFilled = (flags & 4u) != 0;
		return out;
	}
}
