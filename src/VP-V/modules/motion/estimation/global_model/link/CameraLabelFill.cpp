// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "CameraLabelFill.h"
#include "CameraFitFieldPod.h"
#include "CameraRecordPool.h"
#include <VP-V/modules/motion/estimation/global_model/CameraTestSeams.h>

#include <cstring>

namespace CameraLink
{
	CameraLabelFill::CameraLabelFill(VpSkeleton::SlotTable& table, ICameraLink& link, ILabelDevice& device,
		VpIndicator::Indicator* indicator)
		: m_lease(VpSkeleton::LaneLease::Borrow(&table, nullptr, indicator)), m_link(link), m_device(device), m_gap(*this)
	{
	}

	CameraLabelFill::CameraLabelFill(VpSkeleton::LaneLeaseSource source, ICameraLink& link, ILabelDevice& device)
		: m_source(std::move(source)), m_link(link), m_device(device), m_gap(*this)
	{
		if (m_source)
			m_lease = m_source();
	}

	bool CameraLabelFill::Rebind()
	{
		if (!m_source)
			return false;
		VpSkeleton::LaneLease cur = m_source();
		if (!VpSkeleton::LaneLeaseNewer(cur, m_lease))
			return false;
		m_lease = std::move(cur);   // the old state dies with its last holder
		m_cursor = 0;               // the old graph's sequences
		m_floor = 0;                // GEM-127: the old graph's render floor must not hide the new generation's frames
		m_fieldMissNext = 0;       // the per-frame missing-field dedup follows the graph's sequences too
		m_counters.rebound.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	CameraLabelFill::FieldGate CameraLabelFill::FitFieldGate(const VpSkeleton::LaneLease& lease, uint64_t seq)
	{
		if (!lease.table)
			return FieldGate::Missing;
		VpSkeleton::SlotSet* p7 = lease.table->Find(VpSkeleton::kP7CameraFit);
		VpSkeleton::SlotSet* pf = lease.table->Find(VpSkeleton::kCameraFitField);
		if (!p7 || !pf)
			return FieldGate::Missing;   // the product is not in this graph: nothing to read
		const VpSkeleton::ReadInfo a = p7->Read(seq, true);
		const VpSkeleton::ReadInfo b = pf->Read(seq, true);
		if (a.kind != VpSkeleton::ReadInfo::Ring || b.kind != VpSkeleton::ReadInfo::Ring || !a.header || !b.header)
			return FieldGate::Missing;
		const VpIndicator::Stamp sa = a.header->honoured;
		const VpIndicator::Stamp sb = b.header->honoured;
		return VpIndicator::SameFor(sa, sb, ~VpIndicator::CounterMask(0)) ? FieldGate::Ok : FieldGate::StampMismatch;
	}

	bool CameraLabelFill::ReadFitField(const VpSkeleton::LaneLease& lease, uint64_t seq, FieldCopy& out)
	{
		auto unreadable = [&]() { m_counters.fieldUnreadable.fetch_add(1, std::memory_order_relaxed); return false; };
		const FieldGate gate = FitFieldGate(lease, seq);
		if (gate != FieldGate::Ok)
		{
			(gate == FieldGate::Missing ? m_counters.fieldMissing : m_counters.fieldStampMismatch).fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		VpSkeleton::LaneLease fl;
		if (m_fieldOnTime)
		{
			VpSkeleton::LaneLease cand = m_fieldOnTime();
			if (cand.table == lease.table && cand.bytes && cand.generation == lease.generation)
				fl = std::move(cand);
		}
		if (!fl.bytes && m_fieldSource)
		{
			VpSkeleton::LaneLease cand = m_fieldSource();
			if (cand.table == lease.table && cand.bytes && cand.generation == lease.generation)
				fl = std::move(cand);
		}
		if (!fl.table || !fl.bytes)
			return unreadable();
		VpSkeleton::SlotSet* pf = fl.table->Find(VpSkeleton::kCameraFitField);
		if (!pf)
			return unreadable();
		const VpSkeleton::ReadInfo a = pf->Read(seq, true);
		if (a.kind != VpSkeleton::ReadInfo::Ring || a.index < 0)
			return unreadable();
		const uint8_t* bytes = fl.bytes->Ring(static_cast<size_t>(a.index));
		if (!bytes || !DecodeFitFieldPod(bytes, fl.bytes->Bytes(), out))
			return unreadable();
		// Test-only seam (CameraTestSeams.h): unarmed = one relaxed load reading null, zero behaviour change.
		CameraModel::CameraTestSeams::OnReadFitFieldBeforeReread(seq);
		// The ring may have been recycled while it was copied: the slot must still be the same published ring.
		const VpSkeleton::ReadInfo b = pf->Read(seq, true);
		if (b.kind == VpSkeleton::ReadInfo::Ring && b.index == a.index && FitFieldMatchesP7(lease, seq))
			return true;
		return unreadable();
	}

	bool CameraLabelFill::ReadP7Record(uint64_t seq, CameraModel::CameraMotion& out, bool withBlocks) const
	{
		if (m_p7Source)
		{
			const VpSkeleton::LaneLease pl = m_p7Source();
			if (pl.table && pl.bytes && pl.generation == m_lease.generation)
			{
				P7SlotRead r;
				if (ReadP7Slot(pl, seq, r, withBlocks, /*withHash=*/false))   // the slot's ring bytes, the slot re-read after the copy (a recycled ring is never used)
				{
					out = std::move(r.rec);
					return true;
				}
			}
		}
		if (m_p7OnTime)
		{
			const VpSkeleton::LaneLease pl = m_p7OnTime();
			if (pl.table && pl.bytes)
			{
				P7SlotRead r;
				if (ReadP7Slot(pl, seq, r, withBlocks, /*withHash=*/false))
				{
					out = std::move(r.rec);
					return true;
				}
			}
		}
		return false;
	}

	// The next frame the lane can produce: P7 and its fit field product published (the record is in the P7 slot), P8 slot not yet used, not below the floor.
	bool CameraLabelFill::NextSeq(uint64_t* out)
	{
		Rebind();
		if (!m_lease.table)
			return false;
		VpSkeleton::SlotSet* p8 = m_lease.table->Find(VpSkeleton::kP8CameraLabels);
		VpSkeleton::SlotSet* p7 = m_lease.table->Find(VpSkeleton::kP7CameraFit);
		VpSkeleton::SlotSet* pf = m_lease.table->Find(VpSkeleton::kCameraFitField);
		if (!p8 || !p7)
			return false;
		if (!pf)
			return false;   // no field node in this graph (the camera-off / TD graph): P8 is not produced here
		const VpSkeleton::LaneLease onTimeP7 = m_p7OnTime ? m_p7OnTime() : VpSkeleton::LaneLease();
		const VpSkeleton::LaneLease onTimePf = m_fieldOnTime ? m_fieldOnTime() : VpSkeleton::LaneLease();
		const bool haveOnTime = onTimeP7.table && onTimeP7.bytes && onTimeP7.table != m_lease.table &&
			onTimePf.table == onTimeP7.table && onTimePf.bytes && onTimePf.generation == onTimeP7.generation;
		VpSkeleton::SlotSet* p7On = haveOnTime ? onTimeP7.table->Find(VpSkeleton::kP7CameraFit) : nullptr;
		VpSkeleton::SlotSet* pfOn = haveOnTime ? onTimePf.table->Find(VpSkeleton::kCameraFitField) : nullptr;
		const uint64_t start = m_cursor > m_floor ? m_cursor : m_floor;
		for (uint64_t s = start; s < start + p8->Ring(); ++s)
		{
			if (p8->StateOf(s) != VpSkeleton::SlotState::Empty && p8->StateOf(s) != VpSkeleton::SlotState::Released)
				continue;
			const bool bridgeP7Ready = (p7->StateOf(s) == VpSkeleton::SlotState::Published || p7->StateOf(s) == VpSkeleton::SlotState::Sealed);
			const bool onTimeP7Ready = p7On && (p7On->StateOf(s) == VpSkeleton::SlotState::Published || p7On->StateOf(s) == VpSkeleton::SlotState::Sealed);
			if (!bridgeP7Ready && !onTimeP7Ready)
				continue;
			CameraModel::CameraMotion p7Rec;
			if (!ReadP7Record(s, p7Rec, /*withBlocks=*/false) || p7Rec.blockGridW <= 0 || p7Rec.blockGridH <= 0)
				continue;   // no record in the slot, or one that carries no block grid (the live fill / LabelsFor count that frame)
			const bool bridgePfReady = bridgeP7Ready && (pf->StateOf(s) == VpSkeleton::SlotState::Published || pf->StateOf(s) == VpSkeleton::SlotState::Sealed);
			const bool onTimePfReady = onTimeP7Ready && pfOn && (pfOn->StateOf(s) == VpSkeleton::SlotState::Published || pfOn->StateOf(s) == VpSkeleton::SlotState::Sealed);
			if (!bridgePfReady && !onTimePfReady)
			{
				// P7 is ready for this frame but its fit field product is not: P8 gets no labels for it. Counted once per frame, by cause.
				if (s >= m_fieldMissNext)
				{
					m_fieldMissNext = s + 1;
					m_counters.fieldMissing.fetch_add(1, std::memory_order_relaxed);
				}
				continue;
			}
			if (out)
				*out = s;
			return true;
		}
		return false;
	}

	bool CameraLabelFill::MirrorOnTimeInputsToLane(uint64_t seq)
	{
		Rebind();
		const VpSkeleton::LaneLease lease = m_lease;
		const VpSkeleton::LaneLease plBridge = m_p7Source ? m_p7Source() : VpSkeleton::LaneLease();
		const VpSkeleton::LaneLease flBridge = m_fieldSource ? m_fieldSource() : VpSkeleton::LaneLease();
		const VpSkeleton::LaneLease plOn = m_p7OnTime ? m_p7OnTime() : VpSkeleton::LaneLease();
		const VpSkeleton::LaneLease flOn = m_fieldOnTime ? m_fieldOnTime() : VpSkeleton::LaneLease();
		// Require P8 and bridge P7/FitField to live in lease.table while on-time sources live in a distinct table (preserves M205).
		if (!lease.table ||
			plBridge.table != lease.table || flBridge.table != lease.table ||
			!plBridge.bytes || !flBridge.bytes ||
			!plOn.table || !flOn.table || plOn.table == lease.table ||
			!plOn.bytes || !flOn.bytes || plOn.generation != flOn.generation ||
			(lease.indicator != nullptr && lease.indicator->HandedOver()) ||
			(plOn.indicator != nullptr && plOn.indicator->HandedOver()) ||
			(flOn.indicator != nullptr && flOn.indicator->HandedOver()))
			return false;
		VpSkeleton::SlotSet* p7On = plOn.table->Find(VpSkeleton::kP7CameraFit);
		VpSkeleton::SlotSet* pfOn = flOn.table->Find(VpSkeleton::kCameraFitField);
		VpSkeleton::SlotSet* p7Dst = lease.table->Find(VpSkeleton::kP7CameraFit);
		VpSkeleton::SlotSet* pfDst = lease.table->Find(VpSkeleton::kCameraFitField);
		if (!p7On || !pfOn || !p7Dst || !pfDst)
			return false;
		if (FitFieldGate(plOn, seq) != FieldGate::Ok)
			return false;
		const VpSkeleton::ReadInfo r7 = p7On->Read(seq, true);
		const VpSkeleton::ReadInfo rF = pfOn->Read(seq, true);
		if (r7.kind != VpSkeleton::ReadInfo::Ring || r7.index < 0 || !r7.header ||
			rF.kind != VpSkeleton::ReadInfo::Ring || rF.index < 0 || !rF.header)
			return false;
		if (plBridge.bytes->Bytes() < plOn.bytes->Bytes() || flBridge.bytes->Bytes() < flOn.bytes->Bytes())
			return false;
		if (lease.indicator && lease.indicator->HandedOver())
			return false;
		const VpIndicator::Stamp stamp = lease.indicator ? lease.indicator->StampOf(seq) : r7.header->honoured;
		if ((lease.indicator != nullptr && lease.indicator->HandedOver()) ||
			(plOn.indicator != nullptr && plOn.indicator->HandedOver()) ||
			(flOn.indicator != nullptr && flOn.indicator->HandedOver()))
			return false;
		auto mirrorOne = [&](VpSkeleton::SlotSet* dstSet, VpSkeleton::ProductId pid,
			VpSkeleton::CpuBuffers* srcBuf, VpSkeleton::CpuBuffers* dstBuf,
			const VpSkeleton::ReadInfo& rSrc, VpSkeleton::SlotSet* srcSet) -> bool
		{
			const VpSkeleton::SlotState st = dstSet->StateOf(seq);
			if (st == VpSkeleton::SlotState::Published || st == VpSkeleton::SlotState::Sealed)
				return true;
			VpSkeleton::LaneTicket ticket;
			if (dstSet->Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &ticket) != VpSkeleton::ClaimResult::Claimed)
				return false;
			if (!dstSet->Writable(ticket))
			{
				dstSet->Abandon(ticket);
				return false;
			}
			VpAncestry::Header& hdrLocal = dstSet->LaneHeader(ticket);
			VpSkeleton::LaneInputs pinsLocal;
			if (!lease.table->LaneAncestors(pid, seq, hdrLocal, pinsLocal))
			{
				pinsLocal.Unpin();
				dstSet->Abandon(ticket);
				return false;
			}
			const uint8_t* srcPtr = srcBuf->Ring(static_cast<size_t>(rSrc.index));
			uint8_t* dstPtr = dstBuf->Ring(static_cast<size_t>(ticket.slot));
			const size_t copyBytes = srcBuf->Bytes();
			if (!srcPtr || !dstPtr || dstBuf->Bytes() < copyBytes)
			{
				pinsLocal.Unpin();
				dstSet->Abandon(ticket);
				return false;
			}
			std::memcpy(dstPtr, srcPtr, copyBytes);
			const VpSkeleton::ReadInfo rCheck = srcSet->Read(seq, true);
			if (rCheck.kind != VpSkeleton::ReadInfo::Ring || rCheck.index != rSrc.index || !FitFieldMatchesP7(plOn, seq))
			{
				pinsLocal.Unpin();
				dstSet->Abandon(ticket);
				return false;
			}
			if ((lease.indicator != nullptr && lease.indicator->HandedOver()) ||
				(plOn.indicator != nullptr && plOn.indicator->HandedOver()) ||
				(flOn.indicator != nullptr && flOn.indicator->HandedOver()))
			{
				pinsLocal.Unpin();
				dstSet->Abandon(ticket);
				return false;
			}
			hdrLocal.honoured = stamp;
			dstSet->Publish(ticket);
			pinsLocal.Unpin();
			return true;
		};
		const bool ok7 = mirrorOne(p7Dst, VpSkeleton::kP7CameraFit, plOn.bytes, plBridge.bytes, r7, p7On);
		const bool okF = ok7 && mirrorOne(pfDst, VpSkeleton::kCameraFitField, flOn.bytes, flBridge.bytes, rF, pfOn);
		return ok7 && okF;
	}

	void CameraLabelFill::RunLane()
	{
		uint64_t seq = 0;
		if (!NextSeq(&seq))
			return;
		const VpSkeleton::LaneLease lease = m_lease;   // held for the whole production: a rebuild during it cannot free the table
		if (lease.indicator && lease.indicator->HandedOver())
		{
			m_counters.laneBlocked.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		VpSkeleton::SlotSet* p8 = lease.table->Find(VpSkeleton::kP8CameraLabels);
		m_cursor = seq + 1;
		VpSkeleton::LaneTicket ticket;
		if (p8->Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &ticket) != VpSkeleton::ClaimResult::Claimed)
		{
			m_counters.laneBlocked.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		if (!p8->Writable(ticket))
		{
			p8->Abandon(ticket);
			m_counters.laneBlocked.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		VpAncestry::Header& hdr = p8->LaneHeader(ticket);
		VpSkeleton::LaneInputs pins;
		VpSkeleton::LaneLease plOnPin;
		VpSkeleton::LaneLease flOnPin;
		bool laneAncOk = lease.table->LaneAncestors(VpSkeleton::kP8CameraLabels, seq, hdr, pins);
		if (!laneAncOk && m_p7OnTime && m_fieldOnTime)
		{
			// AUD03-P0-02: Mirror verified on-time P7 + FitField into lease.table so P8 carries valid 2-input ancestry.
			if (MirrorOnTimeInputsToLane(seq))
				laneAncOk = lease.table->LaneAncestors(VpSkeleton::kP8CameraLabels, seq, hdr, pins);
		}
		if (!laneAncOk)
		{
			p8->Abandon(ticket);
			m_counters.laneBlocked.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		hdr.honoured = lease.indicator ? lease.indicator->StampOf(seq) : VpIndicator::Stamp();
		if (lease.indicator && lease.indicator->HandedOver())
		{
			pins.Unpin();
			p8->Abandon(ticket);
			m_counters.laneBlocked.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		CameraModel::CameraMotion rec;                         // P7(seq) decoded from its slot: pose, thresholds and the block arrays
		FieldCopy& field = m_field;                            // reused decode target (render thread)
		bool haveRec = false;
		bool haveField = false;
		if (m_p7OnTime && m_fieldOnTime)
		{
			const VpSkeleton::LaneLease plOn = plOnPin.table ? plOnPin : m_p7OnTime();
			const VpSkeleton::LaneLease flOn = flOnPin.table ? flOnPin : m_fieldOnTime();
			VpSkeleton::SlotSet* p7On = plOn.table ? plOn.table->Find(VpSkeleton::kP7CameraFit) : nullptr;
			if (p7On && p7On->Read(seq, true).kind == VpSkeleton::ReadInfo::Ring && plOn.bytes &&
				flOn.table && flOn.bytes && flOn.generation == plOn.generation)
			{
				P7SlotRead rOn;
				if (ReadP7Slot(plOn, seq, rOn, /*withBlocks=*/true, /*withHash=*/false) && rOn.rec.blocks)
				{
					rec = std::move(rOn.rec);
					haveRec = true;
					const FieldGate gate = FitFieldGate(plOn, seq);
					if (gate != FieldGate::Ok)
					{
						(gate == FieldGate::Missing ? m_counters.fieldMissing : m_counters.fieldStampMismatch).fetch_add(1, std::memory_order_relaxed);
					}
					else
					{
						VpSkeleton::SlotSet* pfOn = flOn.table->Find(VpSkeleton::kCameraFitField);
						const VpSkeleton::ReadInfo a = pfOn ? pfOn->Read(seq, true) : VpSkeleton::ReadInfo();
						const uint8_t* bytes = (a.kind == VpSkeleton::ReadInfo::Ring && a.index >= 0)
							? flOn.bytes->Ring(static_cast<size_t>(a.index)) : nullptr;
						if (bytes && DecodeFitFieldPod(bytes, flOn.bytes->Bytes(), field))
						{
							CameraModel::CameraTestSeams::OnReadFitFieldBeforeReread(seq);
							const VpSkeleton::ReadInfo b = pfOn->Read(seq, true);
							if (b.kind == VpSkeleton::ReadInfo::Ring && b.index == a.index && FitFieldMatchesP7(plOn, seq))
								haveField = true;
							else
								m_counters.fieldUnreadable.fetch_add(1, std::memory_order_relaxed);
						}
						else
						{
							m_counters.fieldUnreadable.fetch_add(1, std::memory_order_relaxed);
						}
					}
				}
			}
		}
		if (!haveRec)
		{
			haveRec = ReadP7Record(seq, rec, /*withBlocks=*/true) && rec.blocks;
			haveField = haveRec && ReadFitField(lease, seq, field);   // stamp-gated; a miss is counted by cause (status line)
		}
		LabelTarget target;
		target.live = false;
		target.index = ticket.slot;
		if (!haveRec || !haveField || !m_device.Produce(rec, &field, target))
		{
			pins.Unpin();
			p8->Abandon(ticket);
			m_counters.laneBlocked.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		// A rebuild during the production (the device call can take a while): this slot belongs to a graph that no longer is the lane's.
		Rebind();
		if (m_lease.generation != lease.generation || (lease.indicator && lease.indicator->HandedOver()))
		{
			pins.Unpin();
			p8->Abandon(ticket);
			m_counters.staleLane.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		const VpSkeleton::PublishResult pr = p8->Publish(ticket);
		pins.Unpin();
		(pr == VpSkeleton::PublishResult::Published ? m_counters.lane : m_counters.laneLate).fetch_add(1, std::memory_order_relaxed);
	}

	bool CameraLabelFill::FillLive(uint64_t seq, int liveIndex, VpAncestry::Header& hdr)
	{
		// The live form needs the SEALED P7: a late or rejected fit leaves P8 absent (enabled = 0), never a live fit.
		// P7 is resolved before P8 within the same seal (topological order), so its slot already says Sealed (a lane result the
		// seal accepted): Read().kind == Ring. The record itself comes from that slot (CRD4: pose, thresholds and the block arrays).
		Rebind();
		CameraModel::CameraMotion rec;
		FieldCopy& field = m_field;   // reused decode target (render thread)
		bool haveRec = false, haveField = false;
		// When ahead fit is active, TryParked publishes on-time P7 and kCameraFitField into SkeletonModule's SlotTable
		// (m_p7OnTime / m_fieldOnTime) rather than the lag bridge (m_lease). Check the on-time table first, then fall back to bridge.
		if (m_p7OnTime && m_fieldOnTime)
		{
			const VpSkeleton::LaneLease pl = m_p7OnTime();
			const VpSkeleton::LaneLease fl = m_fieldOnTime();
			VpSkeleton::SlotSet* p7On = pl.table ? pl.table->Find(VpSkeleton::kP7CameraFit) : nullptr;
			if (p7On && p7On->Read(seq, true).kind == VpSkeleton::ReadInfo::Ring && pl.bytes && fl.table && fl.bytes && fl.generation == pl.generation)
			{
				P7SlotRead r;
				if (ReadP7Slot(pl, seq, r, /*withBlocks=*/true, /*withHash=*/false) && r.rec.blocks)
				{
					rec = std::move(r.rec);
					haveRec = true;
					const FieldGate gate = FitFieldGate(pl, seq);
					if (gate != FieldGate::Ok)
					{
						(gate == FieldGate::Missing ? m_counters.fieldMissing : m_counters.fieldStampMismatch).fetch_add(1, std::memory_order_relaxed);
					}
					else
					{
						VpSkeleton::SlotSet* pfOn = fl.table->Find(VpSkeleton::kCameraFitField);
						const VpSkeleton::ReadInfo a = pfOn ? pfOn->Read(seq, true) : VpSkeleton::ReadInfo();
						const uint8_t* bytes = (a.kind == VpSkeleton::ReadInfo::Ring && a.index >= 0)
							? fl.bytes->Ring(static_cast<size_t>(a.index)) : nullptr;
						if (bytes && DecodeFitFieldPod(bytes, fl.bytes->Bytes(), field))
						{
							CameraModel::CameraTestSeams::OnReadFitFieldBeforeReread(seq);
							const VpSkeleton::ReadInfo b = pfOn->Read(seq, true);
							if (b.kind == VpSkeleton::ReadInfo::Ring && b.index == a.index && FitFieldMatchesP7(pl, seq))
								haveField = true;
							else
								m_counters.fieldUnreadable.fetch_add(1, std::memory_order_relaxed);
						}
						else
						{
							m_counters.fieldUnreadable.fetch_add(1, std::memory_order_relaxed);
						}
					}
				}
			}
		}
		if (!haveRec || !haveField)
		{
			VpSkeleton::SlotSet* p7 = m_lease.table ? m_lease.table->Find(VpSkeleton::kP7CameraFit) : nullptr;
			const bool p7Sealed = p7 && p7->Read(seq).kind == VpSkeleton::ReadInfo::Ring;
			// The fit field product must be sealed too and carry P7's stamp (it is resolved before P8, like P7): else P8 stays absent (declined, counted).
			if (p7Sealed)
			{
				const VpSkeleton::LaneLease bridgeP7 = m_p7Source ? m_p7Source() : VpSkeleton::LaneLease();
				P7SlotRead br;
				if (bridgeP7.table && bridgeP7.bytes && bridgeP7.generation == m_lease.generation &&
					ReadP7Slot(bridgeP7, seq, br, /*withBlocks=*/true, /*withHash=*/false) && br.rec.blocks)
				{
					rec = std::move(br.rec);
					haveRec = true;
				}
				else
				{
					haveRec = ReadP7Record(seq, rec, /*withBlocks=*/true) && rec.blocks;
				}
				haveField = haveRec && ReadFitField(m_lease, seq, field);               // content from the product slot, stamp-gated; a miss is counted by cause
			}
		}
		if (!haveRec || !haveField)
		{
			m_counters.declined.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		LabelTarget target;
		target.live = true;
		target.index = liveIndex;
		if (!m_device.Produce(rec, &field, target))
		{
			m_counters.declined.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		(void)hdr;
		m_counters.live.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	bool CameraLabelFill::LabelsFor(uint64_t seq, CameraConsumer c, CameraLabelsView& out)
	{
		(void)c;
		out = CameraLabelsView();
		Rebind();
		VpSkeleton::SlotSet* p8 = m_lease.table ? m_lease.table->Find(VpSkeleton::kP8CameraLabels) : nullptr;
		if (!p8)
		{
			m_counters.absent.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		VpSkeleton::ReadInfo r = p8->Read(seq);
		if (r.kind == VpSkeleton::ReadInfo::None && m_allowPublishedBridge)
		{
			const VpSkeleton::ReadInfo pub = p8->Read(seq, /*allowPublished=*/true);
			if (pub.kind == VpSkeleton::ReadInfo::Ring && pub.header != nullptr)
			{
				bool stampOk = true;
				if (m_lease.indicator != nullptr)
				{
					const VpIndicator::Stamp cur = m_lease.indicator->StampOf(seq);
					stampOk = !m_lease.indicator->HandedOver() && VpIndicator::SameFor(pub.header->honoured, cur, kP7StampMask);
				}
				if (stampOk)
					r = pub;
			}
		}
		LabelTarget t;
		if (r.kind == VpSkeleton::ReadInfo::Ring)
			t.live = false;
		else if (r.kind == VpSkeleton::ReadInfo::Live)
			t.live = true;
		else
		{
			m_counters.absent.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		t.index = r.index;
		const pl_tex tex = m_device.TextureOf(t);
		// The record is the P7 slot's (CRD4 POD): its block grid sizes the label view; a record without a grid is absent, counted.
		CameraModel::CameraMotion rec;
		if (!tex || !ReadP7Record(seq, rec, /*withBlocks=*/false) || rec.blockGridW <= 0 || rec.blockGridH <= 0)
		{
			m_counters.absent.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		out.available = true;
		out.tex = tex;
		out.gridW = rec.blockGridW;
		out.gridH = rec.blockGridH;
		m_counters.served.fetch_add(1, std::memory_order_relaxed);
		return true;
	}
}
