// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Test helper (header-only): camera link rigs shared by the K1/K2/K4 CPU tests. A SlotTable over a real graph with the
// P7 inputs published, a FieldCopy of a synthetic field, and the frame retire helper.
#pragma once

#include "SyntheticCameraFields.h"

#include <VP-V/core/Indicator.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/ProductSlots.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraFitWorker.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>

#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace VideoProcessorTest
{
namespace CameraLinkTest
{
	inline std::shared_ptr<CameraLink::FieldCopy> CopyOf(const CameraSynth::Field& f, uint64_t seq, uint32_t era = 1)
	{
		auto c = std::make_shared<CameraLink::FieldCopy>();
		c->seq = seq;
		c->pairFrom = seq - 1;
		c->pairTo = seq;
		c->gridW = f.gridW;
		c->gridH = f.gridH;
		c->blockSize = f.blockSize;
		c->fwdX = f.fx;
		c->fwdY = f.fy;
		c->fwdTrust = f.trust;
		if (f.haveBackward)
		{
			c->bwdX = f.bx;
			c->bwdY = f.by;
			c->bwdTrust = f.btrust;
		}
		c->stamp.era = era;
		return c;
	}

	inline VpSkeleton::Dims Dims1080()
	{
		VpSkeleton::Dims d;
		d.width = 1920;
		d.height = 1080;
		return d;
	}

	// P-CAMERA-ACQUIRE Addendum 2: the P7 slot carries the record's per-block arrays, so its size follows the graph's picture (a SizeRule
	// term per block-grid cell). The synthetic fields the camera tests fit (PanJob, AddPan: CameraSynth::Grid4K, 240 x 135 blocks of 16 px)
	// cover this picture; a graph built for a smaller picture refuses their records (a counted miss, never a truncation).
	inline VpSkeleton::Dims SynthDims()
	{
		const CameraSynth::GridSpec g = CameraSynth::Grid4K();
		VpSkeleton::Dims d;
		d.width = static_cast<uint32_t>(g.w * g.blockSize);
		d.height = static_cast<uint32_t>(g.h * g.blockSize);
		return d;
	}

	inline VpSkeleton::GraphSettings Settings(uint8_t laneLead = 2, const VpSkeleton::Dims& dims = Dims1080(), uint8_t renderAhead = 0)
	{
		VpSkeleton::GraphSettings gs;
		gs.dims = dims;
		gs.renderAhead = renderAhead;
		gs.laneLead = laneLead;
		gs.queueDepth = 6;
		gs.lookAheadWalk = 2;
		gs.ofaPresent = true;
		return gs;
	}

	inline std::vector<VpSkeleton::ConsumerDecl> Consumers(std::initializer_list<CameraLink::CameraConsumer> active)
	{
		CameraLink::CameraDemandInput in;
		for (CameraLink::CameraConsumer c : active)
			in.active[static_cast<int>(c)] = true;
		std::vector<VpSkeleton::ConsumerDecl> out;
		CameraLink::DeclareCameraConsumers(in, out);
		return out;
	}

	// A graph with P7 (Diagnostics consumer) and its table, byte ring and indicator. CP-A1-D4-CAMLABEL-FIELDCOPY: the graph also holds
	// P8's declared input p7f_camera_fit_field; `fieldBytes` is that product's storage (the slot IS the field P8 reads), FieldSource() its
	// borrowed lease. Wire it into the core (SetFieldSources, before AttachGraph) and the label fill (SetFieldSource) for labels to exist.
	struct Rig
	{
		VpSkeleton::Graph graph;
		std::unique_ptr<VpSkeleton::SlotTable> table;
		std::unique_ptr<VpSkeleton::CpuBuffers> bytes;
		std::unique_ptr<VpSkeleton::CpuBuffers> fieldBytes;   // null when the graph has no fit field node
		std::unique_ptr<VpIndicator::Indicator> indicator;

		explicit Rig(uint8_t laneLead = 2) : Rig(laneLead, Dims1080()) {}

		// P-CAMERA-ACQUIRE Addendum 2: `dims` = the picture the graph (and so the P7 slot) is sized for (SynthDims() for the synthetic
		// fields); `renderAhead` deepens every ring (frames below the ring are claimable directly); `fieldStorage` false = no fit field bytes.
		Rig(uint8_t laneLead, const VpSkeleton::Dims& dims, uint8_t renderAhead = 0, bool fieldStorage = true)
		{
			graph = VpSkeleton::BuildGraph(VpSkeleton::SkeletonProducts(), Consumers({ CameraLink::CameraConsumer::Diagnostics }),
				Settings(laneLead, dims, renderAhead));
			table.reset(new VpSkeleton::SlotTable(graph));
			const VpSkeleton::Node* n = table->NodeOf(VpSkeleton::kP7CameraFit);
			bytes.reset(new VpSkeleton::CpuBuffers(*n));
			const VpSkeleton::Node* pf = table->NodeOf(VpSkeleton::kCameraFitField);
			if (pf && fieldStorage)
				fieldBytes.reset(new VpSkeleton::CpuBuffers(*pf));
			indicator.reset(new VpIndicator::Indicator(1, 256));
			// Frame 0 is the previous frame of the lag-1 inputs (P2 reads P1 at lag 1) and must be sealed before frame 1. No camera product
			// exists for frame 0 (no fit ran): its live fill declines them, so P8's live buffer is not held by frame 0 (with P7's fit field
			// unpublished at 0, an accepting fill would live-fill P7, the field and P8 and keep P8's only live buffer).
			PublishInputs(0);
			table->Resolve(0, indicator->Seal(0), [](const VpSkeleton::Node& n, uint64_t, int, VpAncestry::Header&, uint32_t) {
				return n.id != VpSkeleton::kP7CameraFit && n.id != VpSkeleton::kCameraFitField && n.id != VpSkeleton::kP8CameraLabels
					&& n.id != VpSkeleton::kP9CameraSmoothed; });
		}

		size_t Ring() { return table->Find(VpSkeleton::kP7CameraFit)->Ring(); }

		// The fit field product's storage as a borrowed lease (generation 0, like the P7 lease of Env()).
		VpSkeleton::LaneLeaseSource FieldSource()
		{
			VpSkeleton::SlotTable* t = table.get();
			VpSkeleton::CpuBuffers* b = fieldBytes.get();
			VpIndicator::Indicator* ind = indicator.get();
			return [t, b, ind]() { return VpSkeleton::LaneLease::Borrow(t, b, ind); };
		}

		// Publish every product P7 and P8 depend on (all nodes except P7..P9 and P7's fit field, which the camera worker publishes WITH
		// P7, in topological order) as the lane would, with recorded ancestors and the honoured stamp, so a later Resolve() accepts them.
		void PublishInputs(uint64_t seq)
		{
			for (size_t i = 0; i < table->Count(); ++i)
			{
				const VpSkeleton::Node& n = table->NodeAt(i);
				if (n.id == VpSkeleton::kP7CameraFit || n.id == VpSkeleton::kCameraFitField || n.id == VpSkeleton::kP8CameraLabels
					|| n.id == VpSkeleton::kP9CameraSmoothed)
					continue;
				VpSkeleton::SlotSet& s = table->At(i);
				VpSkeleton::LaneTicket t;
				if (s.Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &t) != VpSkeleton::ClaimResult::Claimed)
					continue;
				VpAncestry::Header& hdr = s.LaneHeader(t);
				VpSkeleton::LaneInputs pins;
				table->LaneAncestors(n.id, seq, hdr, pins);
				hdr.honoured = indicator->StampOf(seq);
				s.Publish(t);
				pins.Unpin();
			}
		}

		// Seal everything (accepting) and release frame seq, so a later frame can reuse the slots.
		void Retire(uint64_t seq)
		{
			for (size_t i = 0; i < table->Count(); ++i)
			{
				table->At(i).Seal(seq, [](const VpAncestry::Header&) { return VpSkeleton::SealReason::Accepted; });
				table->At(i).Release(seq);
			}
		}

		// The render sealed frame seq without a published P7 (the fit is late): the slot is Rejected.
		void SealP7Empty(uint64_t seq)
		{
			table->Find(VpSkeleton::kP7CameraFit)->Seal(seq, [](const VpAncestry::Header&) { return VpSkeleton::SealReason::Accepted; });
		}

		CameraLink::CameraFitEnv Env(CameraLink::CameraRecordPool* pool, CameraLink::FitCounters* counters, size_t queue = 4)
		{
			CameraLink::CameraFitEnv e;
			e.lease = VpSkeleton::LaneLease::Borrow(table.get(), bytes.get(), indicator.get());   // a borrowed lease: this rig outlives the worker
			e.pool = pool;
			e.counters = counters;
			e.queueCapacity = queue;
			VpSkeleton::CpuBuffers* b = bytes.get();
			e.slotBytes = [b](int slot) { return b->Ring(static_cast<size_t>(slot)); };
			VpIndicator::Indicator* ind = indicator.get();
			e.stampOf = [ind](uint64_t seq) { return ind->StampOf(seq); };
			if (fieldBytes)
				e.fieldLeaseSource = FieldSource();   // the bridge target's fit field storage (the product P8 reads)
			return e;
		}
	};

	// P-CAMERA-ACQUIRE (pinned contract): P8 (CameraLabelFill) and the guidance scheduler (GuidanceScheduler) read the P7 record from the
	// P7 SLOT, given the P7 product's storage through `void SetP7Source(VpSkeleton::LaneLeaseSource)`. The overloads detect the seam so the
	// tests compile on the base too (there they return false and change nothing); call TrySetP7Source(x, source, 0).
	template <class T>
	auto TrySetP7Source(T& target, VpSkeleton::LaneLeaseSource source, int) -> decltype(target.SetP7Source(source), bool())
	{
		target.SetP7Source(std::move(source));
		return true;
	}
	template <class T>
	bool TrySetP7Source(T&, VpSkeleton::LaneLeaseSource, long) { return false; }

	// P-CAMERA-ACQUIRE (pinned, integrator 2026-12-05): `GuidanceScheduler::SetP7Source(LaneLeaseSource source, LaneLeaseSource bridge = {})`:
	// the on-time lane's P7 first, the lag bridge's P7 read only when the on-time slot is empty. Detected like TrySetP7Source.
	template <class T>
	auto TrySetP7Sources(T& target, VpSkeleton::LaneLeaseSource source, VpSkeleton::LaneLeaseSource bridge, int)
		-> decltype(target.SetP7Source(source, bridge), bool())
	{
		target.SetP7Source(std::move(source), std::move(bridge));
		return true;
	}
	template <class T>
	bool TrySetP7Sources(T&, VpSkeleton::LaneLeaseSource, VpSkeleton::LaneLeaseSource, long) { return false; }

	// P-CAMERA-ACQUIRE (pinned contract): CameraMotion::blockGridW / blockGridH (the label grid carried by the CRD3 P7 slot record). Sets
	// them when they exist (true), else nothing (false, the base).
	template <class M>
	auto SetBlockGrid(M& m, int w, int h, int) -> decltype(m.blockGridW = w, m.blockGridH = h, bool())
	{
		m.blockGridW = w;
		m.blockGridH = h;
		return true;
	}
	template <class M>
	bool SetBlockGrid(M&, int, int, long) { return false; }

	// The P7 product's storage of a rig as a borrowed lease (generation 0, like Env()'s P7 lease).
	inline VpSkeleton::LaneLeaseSource P7SourceOf(Rig& r)
	{
		VpSkeleton::SlotTable* t = r.table.get();
		VpSkeleton::CpuBuffers* b = r.bytes.get();
		VpIndicator::Indicator* ind = r.indicator.get();
		return [t, b, ind]() { return VpSkeleton::LaneLease::Borrow(t, b, ind); };
	}

	// P-CAMERA-ACQUIRE Addendum 2 (pinned contract): the CRD4 on-time block on CameraMotion, written by the P7 owner at the publish and
	// carried by the slot record: `uint8_t onTimeFlags` (bit0 published on time into the on-time target, bit1 the fit's field origin is
	// Ahead) and `uint64_t p2Epoch` (the P2 epoch the fit used). Detected like the seams above: at the base SetOnTimeBlock changes nothing
	// and returns false, OnTimeBlockOf says `present == false`.
	constexpr uint8_t kOnTimeFlagOnTime = 1;
	constexpr uint8_t kOnTimeFlagOriginAhead = 2;
	constexpr uint8_t kOnTimeAhead = kOnTimeFlagOnTime | kOnTimeFlagOriginAhead;   // what an on-time ahead publish writes

	template <class M>
	auto SetOnTimeBlock(M& m, uint8_t flags, uint64_t p2Epoch, int) -> decltype(m.onTimeFlags = flags, m.p2Epoch = p2Epoch, bool())
	{
		m.onTimeFlags = flags;
		m.p2Epoch = p2Epoch;
		return true;
	}
	template <class M>
	bool SetOnTimeBlock(M&, uint8_t, uint64_t, long) { return false; }

	struct OnTimeBlock
	{
		bool present = false;   // false: CameraMotion has no on-time block (the base)
		uint64_t flags = 0;
		uint64_t p2Epoch = 0;
	};
	template <class M>
	auto OnTimeBlockOf(const M& m, int) -> decltype(static_cast<uint64_t>(m.onTimeFlags), static_cast<uint64_t>(m.p2Epoch), OnTimeBlock())
	{
		OnTimeBlock b;
		b.present = true;
		b.flags = static_cast<uint64_t>(m.onTimeFlags);
		b.p2Epoch = static_cast<uint64_t>(m.p2Epoch);
		return b;
	}
	template <class M>
	OnTimeBlock OnTimeBlockOf(const M&, long) { return OnTimeBlock(); }

	// The slot form of `rec` for rig `r` (EncodeRecordPod into a buffer of the slot's size); empty when the encoder refuses it.
	inline std::vector<uint8_t> SlotPodOf(const Rig& r, const CameraModel::CameraMotion& rec)
	{
		std::vector<uint8_t> pod(r.bytes->Bytes(), 0);
		const size_t n = CameraLink::EncodeRecordPod(rec, pod.data(), pod.size());
		pod.resize(n);
		return pod;
	}

	// P7(seq) published BY HAND into the rig's P7 slot with the given slot bytes (inputs published first). `honourStamp` false: the header
	// carries a stamp of another Indicator era than seq's (a resync after the publish moved N's stamp: the publish is no longer honoured).
	// The camera link's pool is not touched.
	inline bool PublishP7Bytes(Rig& r, uint64_t seq, const std::vector<uint8_t>& pod, bool honourStamp = true)
	{
		if (pod.empty() || pod.size() > r.bytes->Bytes())
			return false;
		r.PublishInputs(seq);
		VpSkeleton::SlotSet* p7 = r.table->Find(VpSkeleton::kP7CameraFit);
		VpSkeleton::LaneTicket t;
		if (!p7 || p7->Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &t) != VpSkeleton::ClaimResult::Claimed)
			return false;
		VpAncestry::Header& h = p7->LaneHeader(t);
		VpSkeleton::LaneInputs pins;
		if (!r.table->LaneAncestors(VpSkeleton::kP7CameraFit, seq, h, pins))
		{
			p7->Abandon(t);
			return false;
		}
		uint8_t* dst = r.bytes->Ring(static_cast<size_t>(t.slot));
		std::memset(dst, 0, r.bytes->Bytes());
		std::memcpy(dst, pod.data(), pod.size());
		VpIndicator::Stamp honoured = r.indicator->StampOf(seq);
		if (!honourStamp)
			++honoured.era;
		h.honoured = honoured;
		const bool ok = p7->Publish(t) == VpSkeleton::PublishResult::Published;
		pins.Unpin();
		return ok;
	}

	// P7(seq) published BY HAND: `rec` with the on-time block `onTimeFlags` / `p2Epoch` (Addendum 2: the slot record is CRD4 with the
	// record's blocks and the on-time block) encoded into the slot bytes, the honoured stamp of seq (see PublishP7Bytes for `honourStamp`).
	inline bool PublishP7Record(Rig& r, uint64_t seq, const CameraModel::CameraMotion& rec, uint8_t onTimeFlags = kOnTimeAhead,
		bool honourStamp = true, uint64_t p2Epoch = 0)
	{
		CameraModel::CameraMotion m = rec;
		SetOnTimeBlock(m, onTimeFlags, p2Epoch, 0);
		return PublishP7Bytes(r, seq, SlotPodOf(r, m), honourStamp);
	}

	// The PUBLISHED P7(seq) of the rig re-encoded in place with `rec` (the same slot, header and stamp): the slot now holds another record
	// for the same frame. False when P7(seq) is not published or the encoder refuses the record.
	inline bool RewriteP7Record(Rig& r, uint64_t seq, const CameraModel::CameraMotion& rec, uint8_t onTimeFlags = kOnTimeAhead, uint64_t p2Epoch = 0)
	{
		VpSkeleton::SlotSet* p7 = r.table->Find(VpSkeleton::kP7CameraFit);
		const VpSkeleton::ReadInfo info = p7 ? p7->Read(seq, true) : VpSkeleton::ReadInfo();
		if (info.kind != VpSkeleton::ReadInfo::Ring || info.index < 0)
			return false;
		CameraModel::CameraMotion m = rec;
		SetOnTimeBlock(m, onTimeFlags, p2Epoch, 0);
		const std::vector<uint8_t> pod = SlotPodOf(r, m);
		if (pod.empty())
			return false;
		uint8_t* dst = r.bytes->Ring(static_cast<size_t>(info.index));
		std::memset(dst, 0, r.bytes->Bytes());
		std::memcpy(dst, pod.data(), pod.size());
		return true;
	}

	// P-CAMERA-ACQUIRE Addendum 2: the guidance scheduler and its lane job read camera(N) AND its on-time verdict from the P7 SLOT. A fake
	// camera link that served its records through OnTimeRecord / CausalRecord / FitEntryOf mirrors each record into this feed as well, so
	// the base (which reads the fake) and the package tip (which reads the slot) see the same record. The graph is built for the synthetic
	// fields' picture, with every ring deeper than the highest frame a test publishes (kRing below), so frames are published in any order
	// and none retires. The slot copy is numbered `seq` (the frame whose slot holds it).
	struct P7SlotFeed
	{
		// The highest frame a migrated test publishes is 80 (AddPan 1..80); P7's ring = history + 1 + this + the lane lead + 1 (+ lead
		// reads) > 88. Put refuses a frame at or above the ring (it would reuse an earlier frame's slot).
		static constexpr uint8_t kRenderAhead = 88;
		Rig rig;

		P7SlotFeed() : rig(2, SynthDims(), kRenderAhead, false) {}

		bool Has(uint64_t seq)
		{
			VpSkeleton::SlotSet* p7 = rig.table->Find(VpSkeleton::kP7CameraFit);
			return p7 && p7->Read(seq, true).kind == VpSkeleton::ReadInfo::Ring;
		}

		// Publishes (or, when P7(seq) is already published, rewrites in place) camera(seq) with the on-time block `onTimeFlags`.
		// `honourStamp` applies to the first publish only (the header is the publish's).
		bool Put(uint64_t seq, const CameraModel::CameraMotion& rec, uint8_t onTimeFlags = kOnTimeAhead, bool honourStamp = true)
		{
			if (seq >= rig.Ring())
				return false;   // would reuse a slot of an earlier frame: the feed never retires one
			CameraModel::CameraMotion numbered = rec;
			numbered.seq = seq;
			if (Has(seq))
				return RewriteP7Record(rig, seq, numbered, onTimeFlags);
			return PublishP7Record(rig, seq, numbered, onTimeFlags, honourStamp);
		}

		VpSkeleton::LaneLeaseSource Source() { return P7SourceOf(rig); }
	};

	inline CameraLink::CameraFitJob PanJob(uint64_t seq, double tx, double pairSeconds = 1.0 / 24)
	{
		CameraSynth::Field f(CameraSynth::Grid4K());
		f.FromModel(CameraSynth::PanModel(tx, 0));
		f.AddNoise(0.05, 100 + seq);
		CameraLink::CameraFitJob j;
		j.seq = seq;
		j.field = CopyOf(f, seq);
		j.facts.pairSeconds = pairSeconds;
		j.stamp = j.field->stamp;
		return j;
	}
}
}
