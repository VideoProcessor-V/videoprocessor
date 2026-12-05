// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Camera link (K1/K2/K4): the interface the camera extension exposes ("vpv.camera.v1"). Consumers (grain map, measurement,
// de-judder, ...) reach the camera only through it. Pure interface header; the implementation is CameraLinkCore.
#pragma once

#include "CameraRecordPool.h"
#include "FieldCopy.h"

#include <VP-V/modules/motion/estimation/global_model/CameraGuidanceGpu.h>
#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>

#include <VP-V/core/Indicator.h>
#include <VP-V/core/LaneLease.h>

#include <libplacebo/gpu.h>

#include <memory>

namespace CameraLink
{
	constexpr const char* kCameraQueryId = "vpv.camera.v1";
	constexpr const char* kCameraDirectoryQueryId = "vpv.camera.dir.v1";

	// What a consumer gets for P8 of one frame: the label texture (GPU) when available. available == false means the
	// consumer runs with enabled = 0 (today's values), shown under the camera status.
	struct CameraLabelsView
	{
		bool available = false;
		pl_tex tex = nullptr;
		int gridW = 0, gridH = 0;
	};

	// Why camera(N) was not ready in time for the matcher's pair N (the d = 0 rule). Counted per cause, shown in one status line.
	//   NoAheadPair    no ahead copy was asked for N (the producer's pair was not there in time, or a seed-path record)
	//   NotPublished   the ahead fit of N was asked for but not published on time before the matcher ran
	//   Bridged        published through the lag bridge (N's seal had run), or there is no on-time target
	//   Stale          stale at use: the P2 epoch or N's stamp moved since the publish, or the seal rejected it
	//   NotThePair     the matcher's pair is not the camera's pair (a gap / hiccup fill pair)
	enum class OnTimeMiss : uint8_t { None, NoAheadPair, NotPublished, Bridged, Stale, NotThePair, Count };
	enum class OnTimeCheck : uint8_t { Full, PublishOnly };
	enum class SealVerdict : uint8_t { Pending, Accepted, Rejected };

	// The stamp counters P7's content depends on (core/Products.h: content = full + continuity, settings = motion). A P7 record's honoured stamp
	// is compared with the Indicator's stamp of the frame under this mask (the owner's seal and every consumer read).
	const VpIndicator::CounterMask kP7StampMask =
		VpIndicator::Bit(VpIndicator::kFull) | VpIndicator::Bit(VpIndicator::kContinuity) | VpIndicator::Bit(VpIndicator::kSettingsMotion);

	// Which record a P7 slot holds, to the byte: the frame, the stamp it was published under and the FNV-1a 64 of its encoded POD bytes
	// (CameraRecordPool.h Fnv1a64). Two reads of the same published slot give equal ids; a republish with another record (or another stamp)
	// for the same seq gives an unequal one. The guide lane stores the id of the record it built from and uses its result only for an equal id.
	struct P7RecordId
	{
		uint64_t seq = 0;
		VpIndicator::Stamp honoured;
		uint64_t contentHash = 0;
	};
	inline bool operator==(const P7RecordId& a, const P7RecordId& b)
	{
		return a.seq == b.seq && a.contentHash == b.contentHash && a.honoured.era == b.honoured.era && a.honoured.ancient == b.honoured.ancient &&
			a.honoured.v == b.honoured.v;
	}
	inline bool operator!=(const P7RecordId& a, const P7RecordId& b) { return !(a == b); }

	// What a consumer reads of P7(seq) from the P7 SLOT alone (the declared product: its ring bytes, its slot state, its honoured stamp).
	//   present         the slot holds a Published or Sealed record that decoded (CRD4: with its blocks) and was not recycled during the read
	//   sealedAccepted  the skeleton's seal accepted it (the slot is Sealed)
	//   rejected        the seal verdict is Rejected (set by the caller from OnTimeSealVerdict: a rejected slot has no content to decode)
	//   stampHonoured   the slot's honoured stamp equals the Indicator's stamp of the frame under kP7StampMask now (true without an Indicator)
	//   rec             the decoded record (rec.onTimeFlags / rec.p2Epoch carry the owner's on-time block)
	//   id              P7RecordId of the record (RecordIdOf)
	struct P7SlotRead
	{
		bool present = false, sealedAccepted = false, rejected = false, stampHonoured = false;
		CameraModel::CameraMotion rec;
		P7RecordId id;
	};
	inline P7RecordId RecordIdOf(const P7SlotRead& r) { return r.id; }

	// Reads P7(seq) from `lease` (any thread: a seqlock on the slot word, nothing is pinned or written). False (out cleared; out.rejected set when the
	// slot is in a Rejected state) when the lease has no P7 / bytes, the slot is not Published / Sealed for seq, the record does not decode, or the
	// slot was recycled during the copy. Defined in CameraLinkCore.cpp.
	// withBlocks = false skips the allocation of the block arrays (rec.blocks stays null, rec.blockGridW/H still say whether the record has a grid);
	// withHash = false leaves id.contentHash 0 (the FNV pass over the record is the dearest part of a read: ask only for the callers that compare ids).
	bool ReadP7Slot(const VpSkeleton::LaneLease& lease, uint64_t seq, P7SlotRead& out, bool withBlocks = true, bool withHash = true);

	// THE on-time rule, a pure function of what P7's slot says (no pool, no link-core state); CameraLinkCore::OnTimeRecord and every consumer use it.
	//   not present                        NotPublished
	//   field origin not Ahead             NoAheadPair   (a seed / live record is never on time by construction)
	//   published through the lag bridge   Bridged       (the on-time flag of the on-time block is clear)
	//   check == PublishOnly               None          (the camera worker's lane job: the publish-side checks only)
	//   check == Full, then                Stale when the seal rejected it, the stamp honoured at the publish is not the frame's stamp now, or the
	//                                      P2 epoch the fit used is not the engine's current one (only when the current epoch is known)
	//   otherwise                          None
	// The owner writes the on-time mark AFTER the slot's Publish (CameraFitWorker::PublishInto -> OnResult), so a slot that is Published is the
	// publish itself; "the mark is set" implies "the slot is Published".
	inline OnTimeMiss OnTimeVerdictOfSlot(const P7SlotRead& r, uint64_t seq, OnTimeCheck check, uint64_t p2EpochNow, bool haveP2EpochNow)
	{
		(void)seq;
		if (!r.present)
			return OnTimeMiss::NotPublished;
		if ((r.rec.onTimeFlags & kOnTimeFlagOriginAhead) == 0)
			return OnTimeMiss::NoAheadPair;
		if ((r.rec.onTimeFlags & kOnTimeFlagOnTime) == 0)
			return OnTimeMiss::Bridged;
		if (check == OnTimeCheck::PublishOnly)
			return OnTimeMiss::None;
		if (r.rejected || !r.stampHonoured)
			return OnTimeMiss::Stale;
		if (haveP2EpochNow && r.rec.p2Epoch != p2EpochNow)
			return OnTimeMiss::Stale;
		return OnTimeMiss::None;
	}

	inline const char* Text(OnTimeMiss m)
	{
		switch (m)
		{
		case OnTimeMiss::None: return "on time";
		case OnTimeMiss::NoAheadPair: return "no ahead pair";
		case OnTimeMiss::NotPublished: return "fit not published before the matcher";
		case OnTimeMiss::Bridged: return "bridged / no on-time target";
		case OnTimeMiss::Stale: return "stale at use (epoch / stamp)";
		case OnTimeMiss::NotThePair: return "not the camera's pair (gap)";
		default: return "?";
		}
	}

	class ICameraLink
	{
	public:
		virtual ~ICameraLink() {}
		// The record P7 published AND the seal accepted for frame `seq` (null when late or absent).
		virtual std::shared_ptr<const CameraModel::CameraMotion> SealedRecord(uint64_t seq) const = 0;
		// The newest published record for `seq` regardless of the seal (diagnostics, the context provider's flow resample).
		// P-CAMERA-ACQUIRE: P8 (CameraLabelFill) and the guide (GuidanceScheduler, GuideLaneJob, the context provider) read P7 from the P7
		// slot (ReadP7Slot / OnTimeVerdictOfSlot), never from here; the P7 owner (CameraLinkCore, CameraSmoother) is the production caller.
		virtual std::shared_ptr<const CameraModel::CameraMotion> CausalRecord(uint64_t seq) const = 0;
		// K9-1 (P9): the smoothed camera record for `seq` over N +- k (k = min(kMaxCameraLead, laneLead)); when the queue / lead
		// is 0 or look-ahead neighbours have not arrived yet, returns the causal P7 record with `*smoothedOut = false` (or null when
		// absent). Default (fakes): causal record, not smoothed.
		virtual std::shared_ptr<const CameraModel::CameraMotion> SmoothedRecord(uint64_t seq, bool* smoothedOut = nullptr) const
		{
			if (smoothedOut)
				*smoothedOut = false;
			return CausalRecord(seq);
		}
		// OWNER-SIDE ONLY (P-CAMERA-ACQUIRE): the consumers decide the same thing from the P7 slot (OnTimeVerdictOfSlot); this call is that rule over
		// the owner's own slot read and returns the pool's record. Its callers are the owner's code and test fakes.
		// K4 at d = 0: camera(N) for the matcher's pair of N, READY IN TIME or null with the miss cause (refs 93-prep-cam-d0 section 1):
		// published on time into the on-time target (the mark), a committed on-time pool entry, an AHEAD field (a seed record is never
		// on time), and with check == Full also the P2 epoch, the stamp honoured at the publish and the seal verdict (render thread).
		// PublishOnly reads only the pool and the marks (the camera worker's lane job; the render thread re-checks in full before use).
		// Default (fakes): every published record counts as on time.
		virtual std::shared_ptr<const CameraModel::CameraMotion> OnTimeRecord(uint64_t seq, OnTimeCheck check, OnTimeMiss& why) const
		{
			(void)check;
			std::shared_ptr<const CameraModel::CameraMotion> r = CausalRecord(seq);
			why = r ? OnTimeMiss::None : OnTimeMiss::NotPublished;
			return r;
		}
		// The engine's current vectors-valid epoch (IVectorEngine::FieldEra), the P2 epoch a record's p2Epoch is judged against; false = not known
		// (no check). Not a P7 read. Default (fakes): not known.
		virtual bool P2EpochNow(uint64_t& epoch) const
		{
			epoch = 0;
			return false;
		}
		// The on-time seal's verdict on frame `seq` (Pending until OnTimeSeal(seq) ran; render thread). Default (fakes): Pending.
		virtual SealVerdict OnTimeSealVerdict(uint64_t seq) const {
			(void)seq;
			return SealVerdict::Pending;
		}
		// The P7 pool entry's record of `seq`. Caller precondition (P7): `seq` is Published or Sealed (the read includes an entry the worker has
		// published but not yet committed). False (output cleared) when the entry is absent. The fit field is NOT read here: it is the
		// declared product p7f_camera_fit_field (CP-A1-D4-CAMLABEL-FIELDCOPY), read from its slot by P8 (CameraLabelFill).
		virtual bool FitEntryOf(uint64_t seq, std::shared_ptr<const CameraModel::CameraMotion>& rec) const = 0;
		// P8 for consumer `c` at frame `seq` (K2: first consumer fills, later ones reuse).
		virtual bool LabelsFor(uint64_t seq, CameraConsumer c, CameraLabelsView& out) = 0;
		// The guidance frame for the pair about to be searched (K4); null = refused or all switches off.
		virtual std::shared_ptr<const CameraModel::GuidanceFrame> GuideFor(uint64_t seq) = 0;
	};

	// Per-host directory returned by ExtensionHub::Query(kCameraDirectoryQueryId), matching the
	// IVectorEngineDirectory / IDejudderDirectory pattern (render thread only).
	class ICameraLinkDirectory
	{
	public:
		virtual ~ICameraLinkDirectory() {}
		virtual ICameraLink* LinkFor(const void* host) const = 0;
	};
}
