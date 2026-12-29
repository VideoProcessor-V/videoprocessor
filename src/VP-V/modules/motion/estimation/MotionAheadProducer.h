// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Optical flow ahead of display (docs/VP-nvof-ahead.md; owner 2026-10-16: "start
// working on the frame 4 or so ahead and save the vector sets ... always have to
// default back to the original gpu path").
//
// The render loop hands this producer each queued source frame once, as soon as
// it is in the look-ahead window (its luma through the analysis source - the
// queued frame's own pixels, kept alive by the source's owner). A worker thread
// makes the half-size 8-bit luma (the matcher's half size), uploads it on its own
// D3D11 device on the render GPU, runs the NVIDIA optical-flow engine for each
// consecutive pair (both directions, costs), reads the small flow fields back and
// PUBLISHES them per pair into the P2 slot (VectorProducts.h: P2Slot, owned by the vector engine and
// injected with SetSlot; this class owns no store of its own) under the continuity generation. The
// de-judder reads its pair through the engine's P2View (no engine work at render time); a miss means
// it takes the matcher path (P2m, shown as a fallback): this producer is the ONE NvOpticalFlow session
// per device (SK-MV, doc 83: the de-judder opens none). Never waits: a
// full queue drops the oldest submissions; three failures in a row stop the producer
// and everything falls back - and (bug hunt 35 #1) it restarts itself with a back-off
// (ProducerRecovery.h) on a fresh device while it is still wanted (not Stop()ped).
// GetHealth() and FallbackCatalog::VectorProducer show the state.

#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/core/P1SourceInterface.h>
#include <VP-V/core/RobustStats.h>
#include <VP-V/modules/input/source_analysis/lane/P1EngineHalf.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/ProducerJobs.h>
#include <VP-V/modules/motion/estimation/ProducerStages.h>
#include <VP-V/modules/motion/estimation/EngineLumaRing.h>
#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>
#include <VP-V/modules/motion/estimation/VectorProducts.h>
#include <VP-V/modules/motion/estimation/NvOpticalFlow.h>
#include <VP-V/modules/motion/estimation/ProducerRecovery.h>
#include <VP-V/modules/motion/estimation/OnDemandEstimate.h>
#include <VP-V/modules/motion/estimation/R6LumaPass.h>
#include <VP-V/modules/motion/estimation/R6PipelineOverlap.h>
#include <VP-V/modules/motion/estimation/longpair/LongPairNvof.h>

#include <d3d11.h>
#include <atlbase.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace MotionAhead
{
	namespace OnDemand = ::VpMotion::OnDemand;   // W2-C5b: the on-demand request types (OnDemandEstimate.h)

	// P-NVOF-SPLIT (owner decision 2026-12-05, supersedes the OD-15 interim "one shared stream, camera setting governs all
	// consumers"): the producer makes TWO pair streams from the same two luma textures. Shared = the one the de-judder, interpolation,
	// statistics and every other consumer read (temporal hints per the everyday setting, always); Camera = the camera fit's own
	// stream in its own NVOF session, only while the camera fit consumes pairs (hints per the Camera setting, default OFF).
	enum class PairStream { Shared, Camera };
	// The camera stream's own NVOF session: NotWanted (the camera fit does not consume pairs: no session, no extra work), Opening
	// (wanted, the worker has not tried yet: one more state than the contract's three, never shown as a failure), Open, Failed
	// (wanted but the second session could not open or died: visible, VectorEngine gates the camera fit and shows
	// FallbackCatalog::NvofCameraSession; the shared stream is unaffected), Shed (released while the VRAM governor sheds
	// kUserNvofCamera: visible, gated, and automatically reopened once the governor clears the shed grant).
	enum class CameraSessionState { NotWanted, Open, Failed, Opening, Shed };

	// One pair's engine output: S10.5 vectors per 4x4 half-size pixels (the
	// engine's R16G16_SINT layout, x then y), forward (from -> to) and backward,
	// and the costs (higher = less sure).
	struct Flow
	{
		int halfW = 0, halfH = 0;   // the half-size luma the flow is for
		int gridW = 0, gridH = 0;   // (halfW + 3) / 4 x (halfH + 3) / 4
		std::vector<int16_t> forward, backward;
		std::vector<uint8_t> forwardCost, backwardCost;
		// Planner Q1 (2026-10-16): the whole frame's motion from the engine's field, in the
		// de-judder's D1 format - (x, y) in 1/8-size texels (one engine cell), z the
		// ambiguity (< 0.9 = usable, as D1's best / second ratio), w = 1 - and the second
		// motion layer (x, y, -, w = 1 when there is one), forward then backward. The
		// de-judder takes them instead of its own global search when the pair came ahead.
		float global[2][4] = {}, second[2][4] = {};
		// W1-C3: global / second were worked out (FlowGlobals) and with which general_rate_fixes flag; a Flow built without them (a
		// test, a replica) leaves globalSet false and every reader computes the vote itself, as before.
		bool globalSet = false;
		bool globalGeneral = true;
		// F89: optional active picture bounds in NVOF grid cells [x0, y0, x1, y1) excluding letterbox/pillarbox bars.
		bool hasActiveRect = false;
		int activeRect[4] = {};
		// The engine's extras as trust inputs (OpticalFlowTrust.h), worked out on the
		// worker: the forward cost per de-judder block (blocks of kBlockPx half-size px,
		// blocksX x blocksY) as a weight in [0, 1], and the engine's own forward/backward
		// consistency error per cell (half-size px). Empty when the costs are missing:
		// then the de-judder runs exactly as without them.
		static constexpr int kBlockPx = 8;
		int blocksX = 0, blocksY = 0;
		std::vector<float> costWeight;
		std::vector<float> fbError;
		// Wave D (Pack #1B): backward direction trust extras precomputed off the render thread alongside
		// forward extras (CostWeights(backwardCost) + FbError(backward, forward)) so CellTrustBackward
		// performs 0 render-thread recomputations on both shared and camera streams.
		std::vector<float> costWeightBackward;
		std::vector<float> fbErrorBackward;
		// R3 (direct photometric refinement of the camera fit): the pair's engine-size 8-bit luma (halfW x halfH, tightly packed), frame
		// N-1 and N, shared with the neighbouring pairs (one copy per frame). Filled only while the camera fit consumes the stream
		// (Producer::CameraConsumes), and then on the CAMERA stream's Flow (Flow::camera, the camera fit reads only that); null otherwise,
		// and then every reader behaves exactly as before.
		std::shared_ptr<const std::vector<uint8_t>> lumaFrom, lumaTo; // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
		// P-NVOF-SPLIT: the camera stream's pair (the same two frames through the camera's own NVOF session, never hinted unless the
		// Camera diagnostic setting is on), with its own globals / trust extras and the luma planes above moved onto it. Null for
		// every pair made while the camera fit does not consume the stream, or while its session is not open: the camera fit then has
		// NO pair (never the shared one); everything else reads this Flow's own (shared, hinted) fields as before.
		std::shared_ptr<Flow> camera;
	};
	// FlowPtr (std::shared_ptr<const Flow>) is declared in VectorProducts.h.

	// The whole frame's motion from one engine field (S10.5 half-size pixels per 4 x 4
	// cell; costs higher = less sure): the most common vector (a 3 x 3 vote on a
	// half-cell grid, refined by the mean of the cells within one cell of it), its share
	// of the confident cells as the ambiguity, and the most common vector away from it as
	// the second layer (when at least 10 % of the cells hold it).
	// Fixed-constant batch B4 (2026-10-18, sweep #11, general_rate_fixes): the vote range (+-40
	// texels: D1 searches +-32) as set up for a working picture of up to 2160 lines, by height
	// above it (GeneralScale::AboveReference of the field's lines: 8 full-size lines per cell row).
	constexpr int kFlowVoteRange = 40;
	inline int FlowVoteRange(int gridH, bool general = true)
	{
		return GeneralScale::AboveReferencePixels(kFlowVoteRange, 8.0 * (std::max)(0, gridH), general);
	}

	// Exact half-away-from-zero S10.5 half-size px -> half-cell (1/8-size texel * 2) bin conversion:
	// 1 half-cell = 32 (S10.5) * 4 (engine cell) / 2 = 64 = 1<<6 raw units; half-bin = 32. Bit-identical to std::lround(v / 64.0) for all int16_t.
	inline int FlowGlobalBinOf(int16_t v) {
		const int iv = static_cast<int>(v);
		return iv >= 0 ? ((iv + 32) >> 6) : -((-iv + 32) >> 6);
	}

	// Out-of-line in MotionAheadProducer.cpp (keeps LVR.cpp TU free of the voting scratch body).
	void FlowGlobal(const std::vector<int16_t>& vectors, const std::vector<uint8_t>& costs, int gridW, int gridH,
		float global[4], float second[4], bool general = true, const int activeRect[4] = nullptr);

	// F89: maps a source-pixel active picture rectangle [srcLeft, srcTop, srcRight, srcBottom) in a
	// (rasterW x rasterH) raster onto NVOF grid cells [x0, y0, x1, y1), excluding any cell partially
	// inside a black bar and requiring >= 50% of grid cells to remain active. Returns false for full-frame
	// or invalid/sub-50% rectangles.
	inline bool ComputeFlowActiveRect(
		int srcLeft, int srcTop, int srcRight, int srcBottom,
		int rasterW, int rasterH, int gridW, int gridH, int outRect[4])
	{
		if (!outRect || rasterW <= 0 || rasterH <= 0 || gridW <= 0 || gridH <= 0)
			return false;
		if (srcLeft < 0 || srcTop < 0 || srcRight > rasterW || srcBottom > rasterH ||
			srcRight <= srcLeft || srcBottom <= srcTop)
			return false;
		if (srcLeft == 0 && srcTop == 0 && srcRight == rasterW && srcBottom == rasterH)
			return false;
		const int gx0 = static_cast<int>(std::ceil(static_cast<double>(srcLeft) * static_cast<double>(gridW) / static_cast<double>(rasterW)));
		const int gy0 = static_cast<int>(std::ceil(static_cast<double>(srcTop) * static_cast<double>(gridH) / static_cast<double>(rasterH)));
		const int gx1 = static_cast<int>(std::floor(static_cast<double>(srcRight) * static_cast<double>(gridW) / static_cast<double>(rasterW)));
		const int gy1 = static_cast<int>(std::floor(static_cast<double>(srcBottom) * static_cast<double>(gridH) / static_cast<double>(rasterH)));
		if (gx0 < 0 || gy0 < 0 || gx1 > gridW || gy1 > gridH || gx1 <= gx0 || gy1 <= gy0)
			return false;
		if (gx0 == 0 && gy0 == 0 && gx1 == gridW && gy1 == gridH)
			return false;
		const int64_t activeCells = static_cast<int64_t>(gx1 - gx0) * static_cast<int64_t>(gy1 - gy0);
		const int64_t totalCells = static_cast<int64_t>(gridW) * static_cast<int64_t>(gridH);
		if (activeCells * 2 < totalCells)
			return false;
		outRect[0] = gx0;
		outRect[1] = gy0;
		outRect[2] = gx1;
		outRect[3] = gy1;
		return true;
	}

	// W1-C3: the pair's whole-frame motion both ways (Flow::global / second), worked out once on the producer's worker and flagged so
	// readers (the FlowOf view: the camera ahead fit) take it instead of voting again.
	void FlowGlobals(Flow& flow, bool general);

	// The trust extras of one pair (Flow::costWeight, Flow::fbError, and when computeBackward is true,
	// Flow::costWeightBackward, Flow::fbErrorBackward) from its fields: the de-judder's blocks over
	// the flow's half size, the cost normalised per block, and the engine's own forward/backward error
	// per cell. Any vector stays empty when its inputs are missing.
	void FlowExtras(Flow& flow, bool computeBackward = true);

	// 15b A6: persistent row pool and 8-bit engine half-luma live in the P1 lane owner (lane/P1EngineHalf.h).
	using HalfLumaPool = VpLaneProducts::HalfLumaPool;
	bool HalfLuma8(const VpvAnalysisLumaSource& source, std::vector<uint8_t>& out, int& halfW, int& halfH, HalfLumaPool* pool = nullptr); // PRECISION-OK NVOF-8BIT: thin forwarder to P1 lane owner ComputeEngine8Half

	// CFA-4: the producer is also the owner of the ONE NVOF session the long-pair service runs on (VpLongPair::INvofExecutor). It runs a
	// long pair as the THIRD job class of its worker (core pair > on-demand request > long pair, ProducerJobs.h).
	class Producer : public VpLongPair::INvofExecutor
	{
	public:
		Producer();
		~Producer();
		Producer(const Producer&) = delete;
		Producer& operator=(const Producer&) = delete;

		// A device of its own on the render device's adapter, and the worker.
		// False (Error()) when D3D11 or the adapter is not available; the engine
		// itself is opened on the first frame (size known).
		bool Start(ID3D11Device* renderDevice, NvOpticalFlow::Preset preset);
		// SK-MV: the P2 slot this producer publishes its pairs into (the vector engine's; call before Start). The slot is
		// cleared by Start, so the pairs of an older producer are never read as this one's. A producer without a slot makes a
		// slot of its own at construction (a standalone producer in a test); the engine always injects its own.
		void SetSlot(std::shared_ptr<VpMotion::P2Slot> target) { if (target) slot = std::move(target); }
		std::shared_ptr<VpMotion::P2Slot> Slot() const { return slot; }
		using ComputeStampFn = std::function<bool(uint64_t toSeq, VpIndicator::Stamp& out)>;
		void SetComputeStampSource(ComputeStampFn fn);
		// MOA-4: the motion-validity epoch read at each pair's compute start (the P2 entry records it; 0 without a source).
		using ComputeEpochFn = std::function<uint64_t()>;
		void SetComputeEpochSource(ComputeEpochFn fn);
		void Stop();
		bool Running() const { return running.load(std::memory_order_acquire); }
		// The engine opened and ran at least one pair (the depth decision's "engine").
		bool EngineReady() const { return engineReady.load(std::memory_order_acquire); }
		std::string Error() const;

		// From the render loop, each frame once, oldest first. `generation` is the
		// continuity generation (a new one clears the store and the chain). breakBefore:
		// this frame follows a break the sequence does not show (a missed-capture gap,
		// a film update, a pulldown lock change): no pair with the previous submission
		// (MotionValidity step 1 F), so the store holds only valid pairs.
		// framesAhead (MOA-6): the frame's own place in the queue (0 = on screen now, 1 = next to be shown; -1 = unknown), see MotionAhead::DeadlineForFrame.
		void Submit(uint64_t sequence, uint64_t generation, const VpvAnalysisLumaSource& luma, bool breakBefore = false,
			int framesAhead = MotionAhead::kFramesAheadUnknown);
		// The engine input size the de-judder searches at (its half size, or a
		// quarter with the half-size inner matcher); 0 = the frame's half size.
		void SetTargetSize(int w, int h) {
			targetW.store(w, std::memory_order_release);
			targetH.store(h, std::memory_order_release);
		}
		// F89: publishes the active picture rectangle in source pixels keyed by source frame `seq`
		// (0,0,0,0 clears that frame to full raster) so Flow::hasActiveRect / Flow::activeRect exclude
		// static black bars from global flow voting without applying a newer frame's aspect rect across threads.
		void SetActivePicture(uint64_t seq, int left, int top, int right, int bottom, int rasterW, int rasterH)
		{
			ActivePicEntry entry{};
			entry.seq = seq;
			if (rasterW > 0 && rasterH > 0 && right > left && bottom > top &&
				left >= 0 && top >= 0 && right <= rasterW && bottom <= rasterH &&
				(left > 0 || top > 0 || right < rasterW || bottom < rasterH))
			{
				entry.valid = true;
				entry.left = left;
				entry.top = top;
				entry.right = right;
				entry.bottom = bottom;
				entry.rasterW = rasterW;
				entry.rasterH = rasterH;
			}
			std::lock_guard<std::mutex> lock(activePicMutex);
			activePicLatest = entry;
			if (seq != 0)
			{
				for (size_t i = 0; i < activePicCount; ++i)
				{
					if (activePicRing[i].seq == seq)
					{
						activePicRing[i] = entry;
						return;
					}
				}
				activePicRing[activePicHead] = entry;
				activePicHead = (activePicHead + 1u) % kActivePicRing;
				if (activePicCount < kActivePicRing)
					++activePicCount;
			}
		}
		void SetActivePicture(int left, int top, int right, int bottom, int rasterW, int rasterH)
		{
			SetActivePicture(0, left, top, right, bottom, rasterW, rasterH);
		}
		// Audit C S2: optional explicit host owner / test seam for reading queued frame `toSeq`'s own P4 active picture rectangle.
		using P4ActivePictureReaderFn = std::function<bool(uint64_t seq, int rasterW, int rasterH, VpSkeleton::SceneRecordReader::ActivePictureRect& out)>;
		void SetP4ActivePictureReader(P4ActivePictureReaderFn fn)
		{
			std::lock_guard<std::mutex> lock(activePicMutex);
			p4ActivePicReader = std::move(fn);
		}
		void SetActivePictureOwner(const void* owner)
		{
			std::lock_guard<std::mutex> lock(activePicMutex);
			activePicOwner = owner;
		}
		void ApplyActivePictureToFlow(Flow& flow, uint64_t toSeq = 0) const
		{
			ActivePicEntry chosen{};
			bool exactMatched = false;
			ActivePicEntry unkeyedFallback{};
			P4ActivePictureReaderFn readerCopy;
			const void* ownerCopy = nullptr;
			{
				std::lock_guard<std::mutex> lock(activePicMutex);
				readerCopy = p4ActivePicReader;
				ownerCopy = activePicOwner;
				if (toSeq != 0)
				{
					for (size_t i = 0; i < activePicCount; ++i)
					{
						const ActivePicEntry& e = activePicRing[i];
						if (e.seq == toSeq)
						{
							chosen = e;
							exactMatched = true;
							break;
						}
					}
					if (!exactMatched && activePicLatest.seq == 0 && activePicLatest.valid)
						unkeyedFallback = activePicLatest;
				}
				else
				{
					chosen = activePicLatest;
					exactMatched = true;
				}
			}
			// Audit C S2: when `toSeq` is a queued look-ahead frame with no exact drawn-frame entry yet,
			// read `toSeq`'s OWN P4 / identity active picture rectangle (as CameraExtension does) instead of
			// falling back to an older drawn frame's stale rectangle across format/cut changes.
			if (toSeq != 0 && !exactMatched)
			{
				const int rasterW = flow.halfW > 0 ? flow.halfW * 2 : (flow.gridW > 0 ? flow.gridW * 8 : 0);
				const int rasterH = flow.halfH > 0 ? flow.halfH * 2 : (flow.gridH > 0 ? flow.gridH * 8 : 0);
				bool p4Resolved = false;
				if (rasterW > 0 && rasterH > 0)
				{
					VpSkeleton::SceneRecordReader::ActivePictureRect p4Pic{};
					if (readerCopy)
					{
						p4Resolved = true;
						if (readerCopy(toSeq, rasterW, rasterH, p4Pic) && p4Pic.valid)
						{
							chosen.seq = toSeq;
							chosen.valid = true;
							chosen.left = p4Pic.left;
							chosen.top = p4Pic.top;
							chosen.right = p4Pic.right;
							chosen.bottom = p4Pic.bottom;
							chosen.rasterW = rasterW;
							chosen.rasterH = rasterH;
						}
					}
					else
					{
						const void* owner = ownerCopy;
						if (!owner)
						{
							const std::vector<const void*> owners = VpFrameAnalysis::SourceFrameTap::StoreOwners();
							if (owners.size() == 1)
								owner = owners[0];
						}
						if (owner)
						{
							p4Resolved = true;
							bool gotIdentity = false;
							if (FrameAnalysis::Store* store = VpFrameAnalysis::SourceFrameTap::StoreFor(owner))
							{
								FrameAnalysis::Record rec;
								if (store->Read(toSeq, FrameAnalysis::Use::SingleFrame, FrameAnalysis::kIdentity, rec) == FrameAnalysis::ReadStatus::Ok
									&& !rec.id.picture.Empty())
								{
									const int idW = rec.id.width > 0 ? rec.id.width : rasterW;
									const int idH = rec.id.height > 0 ? rec.id.height : rasterH;
									if (rec.id.picture.left > 0 || rec.id.picture.top > 0 ||
										rec.id.picture.right < idW || rec.id.picture.bottom < idH)
									{
										chosen.seq = toSeq;
										chosen.valid = true;
										chosen.left = rec.id.picture.left;
										chosen.top = rec.id.picture.top;
										chosen.right = rec.id.picture.right;
										chosen.bottom = rec.id.picture.bottom;
										chosen.rasterW = idW;
										chosen.rasterH = idH;
										gotIdentity = true;
									}
								}
							}
							if (!gotIdentity &&
								VpSkeleton::SceneRecordReader::AcquireValidatedActivePictureForOwner(owner, toSeq, rasterW, rasterH, p4Pic) &&
								p4Pic.valid)
							{
								chosen.seq = toSeq;
								chosen.valid = true;
								chosen.left = p4Pic.left;
								chosen.top = p4Pic.top;
								chosen.right = p4Pic.right;
								chosen.bottom = p4Pic.bottom;
								chosen.rasterW = rasterW;
								chosen.rasterH = rasterH;
							}
						}
					}
				}
				if (!chosen.valid && !p4Resolved && unkeyedFallback.valid)
					chosen = unkeyedFallback;
			}
			if (chosen.valid &&
				ComputeFlowActiveRect(chosen.left, chosen.top, chosen.right, chosen.bottom,
					chosen.rasterW, chosen.rasterH, flow.gridW, flow.gridH, flow.activeRect))
			{
				flow.hasActiveRect = true;
			}
			else
			{
				flow.hasActiveRect = false;
				flow.activeRect[0] = flow.activeRect[1] = flow.activeRect[2] = flow.activeRect[3] = 0;
			}
		}
		// L-B4 (a): the frame's P1 (the skeleton's half luma) is the source of the 8-bit engine luma, read through this reader
		// (Acquire(kP1HalfLuma, seq, Cpu) from this thread); null / a miss = HalfLuma8, which reads the same shared luma plane
		// (RGB and full range included: MAP-RGB-LUMA-PROXY, no private luma law). Any thread.
		void SetP1Source(std::shared_ptr<VpSkeleton::IP1Source> source)
		{
			std::lock_guard<std::mutex> lock(p1Mutex);
			p1Source = std::move(source);
		}
		uint64_t LastSubmitted() const { return lastSubmitted.load(std::memory_order_acquire); }
		// Fixed-constant batch B3 (2026-10-18): the pending submissions follow the depth in use
		// (MotionAhead::PendingJobsFor: 6 at the default depth, as before).
		// B1 (2026-11-10): the walk hands over the LEAD (MotionAhead::LeadFor: every frame queued ahead, at least the depth) each pass;
		// the capacity is sized for the larger of the two. Call chain, one thread (the render loop): SetDepth from
		// VectorEngine::PlanProducer (VectorEngine.cpp, `motionProducer->SetDepth(ahead.configured)`; LibplaceboVideoRenderer.cpp
		// :23172), SetLead from MotionAhead::CollectQueueAhead (MotionAheadWalk.h; renderer :31169, under m_queueMutex) every pass,
		// before RunQueueWalk (renderer :31352) submits that pass's frames: the capacity always covers the frames handed over.
		void SetDepth(int depth) {
			pendingDepth.store(depth, std::memory_order_release);
			UpdatePendingCapacity();
		}
		void SetLead(int lead) {
			pendingLead.store(lead, std::memory_order_release);
			UpdatePendingCapacity();
		}
		// Slice 16 D1 (refs/105 s3.4): measured source frame period in ms (0 = unknown -> no deadline, never skip).
		void SetSourcePeriodMs(double periodMs) { sourcePeriodMs.store(periodMs > 0.0 && std::isfinite(periodMs) ? periodMs : 0.0, std::memory_order_release); }
		double SourcePeriodMs() const { return sourcePeriodMs.load(std::memory_order_acquire); }
		// Owner item 1 guard (105 O5): while any reader declares P2 history behind the render, do not skip late core pairs.
		void SetHistoryBehindRender(bool needed) { historyBehindRender.store(needed, std::memory_order_release); }
		bool HistoryBehindRender() const { return historyBehindRender.load(std::memory_order_acquire); }
		size_t PendingCapacity() const { return maxPendingJobs.load(std::memory_order_acquire); }
		// general_rate_fixes for the engine's global vote range (FlowVoteRange).
		void SetGeneralRates(bool on) { generalRates.store(on, std::memory_order_release); }
		// Camfix R1 (doc 103 s2: NVOF temporal-hint drift): the engine's temporal hints between consecutive pairs. A diagnostic
		// switch for tests and A/B runs; the environment variable VP_NVOF_TEMPORAL_HINTS=1 turns the Camera setting on at
		// construction (no configuration key); Ctrl+I shows the opt-in. Both the scheduled and the on-demand path decide through
		// HintsApply, so the shown state is the real one.
		// Owner decision P-NVOF-SPLIT 2026-12-05 (supersedes the OD-15 interim one-shared-stream ruling, register 115 #40): there are
		// two settings and two streams. Other = everyday (default ON: hints off everywhere worsened slow pans, R1 120 px/s 59.94p
		// bias +0.036 -> +0.464 px) governs the SHARED stream (de-judder, interpolation, statistics, every reuse consumer), ALWAYS,
		// also while the camera fit is on. Camera (default OFF, owner 2026-11-12 04:52, doc 91 A/H) governs the camera fit's OWN
		// stream, made in its own second NVOF session only while the camera fit consumes pairs (SetCameraConsumes; CameraSession).
		// HintsInForce / HintsApply(Shared) never depend on CameraConsumes.
		enum class HintConsumer { Camera, Other };
		using PairStream = ::MotionAhead::PairStream;
		using CameraSessionState = ::MotionAhead::CameraSessionState;
		void SetTemporalHints(HintConsumer who, bool on) { (who == HintConsumer::Camera ? hintsCamera : hintsOther).store(on, std::memory_order_release); }
		bool TemporalHints(HintConsumer who) const { return (who == HintConsumer::Camera ? hintsCamera : hintsOther).load(std::memory_order_acquire); }
		// The camera fit consumes the pair stream (VectorEngine, each update). On = the camera session is wanted (opened by the
		// worker at the next pair); off = closed. A false -> true change is a retry point of a failed open (policy below).
		void SetCameraConsumes(bool on);
		bool CameraConsumes() const { return cameraConsumes.load(std::memory_order_acquire); }
		// CAMERA-BUILD-SPEC-2 Step 2: attach the pair's 8-bit half pictures (lumaFrom / lumaTo) directly onto the shared
		// hinted Flow without opening or running a second NVOF camera session (Flow::camera remains null).
		void SetSceneCameraLumaWanted(bool on) { sceneCameraLumaWanted.store(on, std::memory_order_release); }
		bool SceneCameraLumaWanted() const { return sceneCameraLumaWanted.load(std::memory_order_acquire); }
		// The hints state in force for the SHARED stream (what Ctrl+I shows first; the camera stream's own state is HintsShown).
		bool HintsInForce() const
		{
			return temporalHintsForTest.load(std::memory_order_acquire) && TemporalHints(HintConsumer::Other);
		}
		// The one snapshot Ctrl+I's "nvof temporal hints" entry is built from (VectorEngine; FallbackCatalog::NvofTemporalHints).
		// cameraActive = the camera fit consumes pairs (its own session is wanted); cameraOn = the Camera diagnostic setting (the
		// camera stream is hinted); camera = the camera session's state (Failed = unavailable).
		struct HintsState
		{
			bool cameraActive = false, inForce = true, cameraOn = false, otherOn = true;
			CameraSessionState camera = CameraSessionState::NotWanted;
		};
		HintsState HintsShown() const
		{
			HintsState s;
			s.cameraActive = CameraConsumes();
			s.inForce = HintsInForce();
			s.cameraOn = TemporalHints(HintConsumer::Camera);
			s.otherOn = TemporalHints(HintConsumer::Other);
			s.camera = CameraSession();
			return s;
		}
		// The one decision every RunPair call site uses, naming its stream: hints only while in force for THAT stream AND the
		// stream's own engine last pair ended at this pair's first frame (`chainContinuous`: the shared engine's chain for Shared,
		// the camera engine's own chain for Camera).
		bool HintsApply(PairStream stream, bool chainContinuous) const
		{
			if (!chainContinuous || !temporalHintsForTest.load(std::memory_order_acquire))
				return false;
			return TemporalHints(stream == PairStream::Camera ? HintConsumer::Camera : HintConsumer::Other);
		}

		// P-NVOF-SPLIT: the camera stream's session (see CameraSessionState). Any thread.
		// Retry policy: a failed open (or a camera run that failed) leaves the state Failed with its error and is NOT retried per
		// frame. It is retried exactly when (a) the camera consumer turns off and on again (SetCameraConsumes false -> true),
		// (b) the engine size changes (EnsureSize: a source or settings change), (c) the producer restarts (Start: its re-plan), or
		// (d) FailCameraSessionOpenForTest is called. While Failed the camera fit is gated (VectorEngine) and the shared stream is
		// untouched. Closing is lazy: when the camera stops consuming, the worker closes the session (engine, textures, VRAM user) at its
				// next pair or request, not at once; a paused stream keeps it open until then (owner decision P-NVOF-SPLIT: acceptable).
		CameraSessionState CameraSession() const;
		std::string CameraSessionError() const;
		// CFA-4 (owner 2026-12-05, OD:1176; longpair/README.md): the long pair runs HERE, on the producer's one engine session, as the third
		// job class: a long pair starts only when no core pair and no on-demand request waits (a waiting one is counted once in
		// Stats::longPairsDeferred). Called from the long-pair service's thread, never the render thread; blocks until the worker has run
		// it or declined it (no session yet, a size other than the session's, no hint support, execute / readback failure, stopping),
		// the decline being the visible reason the service's seeded search then reports. At most kMaxLongPairs wait (the service queues two).
		// The session is opened WITH external hints only once a long pair carrying a hint asks for it (one reopen, counted in
		// Stats::longPairReopens; a driver that refuses hints keeps the plain session and says so): until then the session is exactly the
		// one a producer without long pairs opens. Each long pair moves the engine's temporal-hint chain, so the NEXT core pair of the
		// shared stream runs unhinted (Stats::longPairChainResets, RequestStats::hintsLost); the camera session is a separate session
		// and keeps its own chain. The chain cannot be restored: the driver feeds the previous execute's output to the next one.
		enum : size_t { kMaxLongPairs = 2 };
		bool RunNvofLongPair(const VpLongPair::NvofJob& job, VpLongPair::Field& out, std::string& why, bool& hintBound) override;
		// Why the shared session was opened without external hints although a long pair asked for them ("" = it has them, or none asked).
		std::string LongPairHintsUnavailable() const;

		// Test seam: the next camera session open fails with the error "forced by test" (a producer without a device decides at once).
		void FailCameraSessionOpenForTest(bool fail);
		// Test seam: the camera session's VRAM pre-open check refuses (error "video memory (VRAM) refused it: forced short by test"), the
		// same Failed state and words as a real refusal; a producer without a device decides at once, like FailCameraSessionOpenForTest.
		void ForceCameraVramShortForTest(bool on);
		struct StagingDrainProbeResult
		{
			bool drainReturn = false;
			size_t submittedRemaining = 0;
			bool slot0Free = false;
			bool slot1Free = false;
			bool slot1FutureReady = false;
			OnDemand::Status slot1Status = OnDemand::Status::Ready;
		};
		StagingDrainProbeResult ProbeStagingDrainOnFailureForTest(ID3D11Device* dev, ID3D11DeviceContext* ctx, bool discard, int targetSlot = -1);

		// R6 (0a, default OFF): overlap CPU FlowGlobals + FlowExtras + P2Slot publish of pair N with LumaAtTarget(N+1) + NVOF Run(N+1)
		// on a dedicated bounded FIFO extras thread. Off (default) = zero extra thread, exact synchronous path.
		// Diagnostic env opt-in: VP_R6_ASYNC_EXTRAS=1. Visible via GetR6ExtrasStats() / R6StatusLine().
		void SetR6AsyncExtras(bool on);
		bool R6AsyncExtras() const;
		R6::ExtrasStats GetR6ExtrasStats() const;
		std::string R6StatusLine() const;

		// W2-C5b: an ON-DEMAND pair for a render-time consumer (OnDemandEstimate.h). Any thread; never blocks on the worker:
		// a pair already in the slot answers FromSlot at once (zero work); not running / stopping / restarting answers
		// Unavailable; budgetMs <= 0 answers NoBudget; else the request is queued (at most OnDemand::Queue::kMaxPending; the
		// oldest is answered Refused) and the worker answers it AFTER the waiting look-ahead (core) pairs and before any long
		// pair (ProducerJobs.h: core > on-demand > long pair, register 115 #57). Adjacent pairs are also
		// published into the P2 slot (compute once); gap pairs are returned only (P2 stays adjacency-only).
		OnDemand::PairFuture Request(OnDemand::PairRequest request);
		struct RequestStats
		{
			unsigned long long requests = 0, fromSlot = 0, ready = 0, late = 0, refused = 0, failed = 0, unavailable = 0, noBudget = 0;
			unsigned long long chainRuns = 0, adoptRuns = 0, offChainRuns = 0;   // engine runs by OnDemand::Mode
			// Audit fixes (W2-C5b stage 1): staleGeneration - answered Late, the stream moved to a newer generation after the
			// request was issued (in `late` too); forcedOffChain - a request of a NEWER generation than the walk has reached ran
			// off the chain (the walk owns the generation change); coreAheadOfRequests - look-ahead (core) pairs run while a
			// request waited (the core-first order, ProducerJobs.h); droppedBehindRequests - look-ahead jobs dropped (Stats::dropped) while
			// requests were being served; adoptLostPairs - walk pairs lost because an Adopt moved the chain past the walk's next
			// frame (it re-seeds); hintsLost - walk pairs run without the temporal hints because a request run reset them.
			unsigned long long staleGeneration = 0, forcedOffChain = 0, coreAheadOfRequests = 0, droppedBehindRequests = 0;
			// staleJobs: look-ahead jobs of a generation older than one a no-walk request already started - skipped (re-check S1).
			unsigned long long adoptLostPairs = 0, hintsLost = 0, staleJobs = 0;
			// ringMisses: an engine-luma ring lookup/acquire failed, the walk pair's first frame included (cannot happen while the
			// chain is valid; counted, logged, named in Error() and lastRingMiss; the Ctrl+I segment VectorEngine::ProducerStatusSegment).
			unsigned long long ringMisses = 0;
			std::string lastRingMiss;   // the last miss's words ("" = none)
			// L-B4-P1-COUNTERS-NO-CONSUMER: frames whose engine luma came from the skeleton's P1 (p1Reads) and frames where a wired
			// P1 reader missed (the frame's P1 not available at read, or a refused tap depth) so HalfLuma8 read it (p1OwnReads);
			// shown by VectorEngine::ProducerStatusSegment and recorded in DiagnosticHistory when p1OwnReads changes.
			unsigned long long p1Reads = 0, p1OwnReads = 0, p1Released = 0;
			// MOA-1: a bound P1 reader whose product was not available (Unread): the pair is skipped, no private U3 decode.
			unsigned long long p1MissSkipped = 0;
			double lastQueuedMs = 0.0, lastRunMs = 0.0, runMsSum = 0.0;
		};
		// The walk counts as present while a job waits or one ran within this long (ms); a request then never moves the
		// slot's generation (the walk owns it) - a newer-generation request runs off the chain instead.
		enum : uint64_t { kWalkIdleMs = 1000 };
		RequestStats GetRequestStats() const;

		// W2-C5b test seam (OnDemandEstimateTests, CPU): a producer with no D3D11 device and no engine. The worker runs as
		// usual (the same queue, priority and chain rules); a look-ahead job calls `job` and a request's engine run calls
		// `request` (fill the Flow; false = the run failed). `lostPairStart` (optional) stands in for the engine-luma ring
		// missing the walk pair's first frame (FindPairStart(...).Lost() in Process): true = lost for this job, which then takes
		// Process's miss path (NoteRingMiss, no pair, the chain continues from this frame). Start() clears the seam.
		struct TestEngine
		{
			std::function<bool(uint64_t sequence, uint64_t generation)> job;
			std::function<bool(const OnDemand::PairRequest& request, OnDemand::Mode mode, Flow& flow)> request;
			std::function<bool(uint64_t sequence, uint64_t generation)> lostPairStart;
			std::function<void(uint64_t sequence, bool continuous)> onPairContinuous;
			// CFA-4: a long pair on the seam's engine (no device): fill `out` (false = declined with `why`); hintBound = ran with its hint.
			std::function<bool(const VpLongPair::NvofJob& job, VpLongPair::Field& out, bool& hintBound, std::string& why)> longPair;
		};
		bool StartForTest(std::shared_ptr<TestEngine> engine);

		// Reads of the slot this producer publishes into (for a standalone producer; the vector engine's consumers read
		// through its P2View instead): the pair's flow if it is ready (a hit), else null (a miss).
		FlowPtr Take(uint64_t from, uint64_t to) { return slot->Find(from, to); }
		void Prune(uint64_t oldestNeeded) { slot->Prune(oldestNeeded); }
		VpMotion::P2Slot::Stats StoreStats() const { return slot->GetStats(); }

		// Slice 16 T0 (refs/105 s3.6 / s4 row 0): per-pair stage timings (ms) recorded into a 32-sample ring in Stats.
		// engineMs is wall time (submit -> completion event: the OFA runs beside the graphics queue, NvOpticalFlow.cpp).
		struct StageSample
		{
			double queueWaitMs = 0.0;
			double lumaMs = 0.0;
			double engineMs = 0.0;
			double mapMs = 0.0;
			double voteMs = 0.0;
			double extrasMs = 0.0;
			double submitToPublishMs = 0.0;
			double serviceMs = 0.0;
		};
		static constexpr size_t kStageRingSize = 32;

		// extrasMs: the trust extras of the last pair (global, cost, consistency) on the worker.
		struct Stats
		{
			unsigned long long frames = 0, pairs = 0, dropped = 0, failures = 0, late = 0;
			unsigned long long submits = 0, duplicateSubmits = 0;   // Part D1 T3: real Producer::Submit call & duplicate counter
			double lastPairMs = 0.0, lumaMs = 0.0, extrasMs = 0.0;
			double pairMsSum = 0.0; /* SK-MV: the sum of all pair times, for the standing-cost line */
			// CFA-4 (long pair, third job class): runs on the shared session; deferred = waited while a core pair or request was chosen
			// (once per long pair); declined = not run on the session (the service's seeded search takes it, visibly); chainResets = ran
			// while the temporal-hint chain was live (the next core pair then runs unhinted); reopens = the session was reopened with hints.
			unsigned long long longPairs = 0, longPairsDeferred = 0, longPairsDeclined = 0, longPairChainResets = 0, longPairReopens = 0;
			unsigned long long hintedPairs = 0; /* camfix R1: SHARED-stream pairs run with temporal hints (P-NVOF-SPLIT: never the camera stream's) */
			unsigned long long cameraPairs = 0;        /* P-NVOF-SPLIT: pairs the camera session ran (published with the pair) */
			unsigned long long cameraHintedPairs = 0;  /* P-NVOF-SPLIT: of those, run with temporal hints (continuous == true; default 0) */
			double cameraPairMsSum = 0.0;              /* P-NVOF-SPLIT: sum of the camera runs' wall ms (submit -> mapped, as the shared engineMs) */
			double serviceEmaMs = 0.0;   // Slice 16 D1: EMA of pair service time (ms)
			double periodMs = 0.0;       // Slice 16 D1: last measured source period (ms; 0 = unknown)
			bool behind = false;         // Slice 16 D1: sustained late > 0 with serviceEmaMs > periodMs
			StageSample lastStage;
			std::array<StageSample, kStageRingSize> stageRing{};
			size_t stageCount = 0;
			size_t stageNext = 0;

			void RecordStage(const StageSample& sample);
			double StagePercentile(double StageSample::*field, double pct) const;
		};
		Stats GetStats() const;

		// Bug hunt 35 #1: the stop/restart state (FallbackCatalog::VectorProducer builds the entry).
		struct Health
		{
			bool recovering = false;          // stopped, a restart is pending
			unsigned stops = 0, restarts = 0; // this session
			uint64_t retryInMs = 0;           // while recovering
			std::string error;                // the failure that stopped it last
		};
		Health GetHealth() const;
		// Test seam: the back-off waits (ms) are scaled by this divisor (1 = real time).
		void SetRecoveryTimeDivisorForTest(unsigned divisor) { recoveryDivisor.store(divisor < 1 ? 1 : divisor, std::memory_order_release); }
		// Test seam (slice 16 P3, 105 s3.7): allow disabling temporal hints to prove serial == pipelined identity with hints off.
		void SetTemporalHintsForTest(bool enabled) { temporalHintsForTest.store(enabled, std::memory_order_release); }
		// Test seam (CT-B3-SEAM): exercise the real 2-wide parallel VoteWorker + RunFlowGlobalsParallel path directly.
		void RunFlowGlobalsParallelForTest(Flow& flow, bool general);

	private:
		struct Job
		{
			uint64_t sequence = 0, generation = 0;
			VpvAnalysisLumaSource luma;
			bool breakBefore = false;
			std::chrono::steady_clock::time_point submitTime{};
			std::chrono::steady_clock::time_point deadline{};
		};
		void Worker();
		// CFA-4: one long pair waiting for (or running on) the worker. `out` is the caller's field; the caller blocks on `cv` until `done`.
		struct LongPairWork
		{
			VpLongPair::NvofJob job;
			VpLongPair::Field* out = nullptr;
			bool deferredCounted = false;   // under the producer's mutex: Stats::longPairsDeferred counted for this pair
			std::mutex m;
			std::condition_variable cv;
			bool done = false, ok = false, hintBound = false;
			std::string why;
		};
		bool AnyWorkLocked() const { return !requests.Empty() || !jobs.empty() || !longPairQueue.empty(); }
		// The worker's third job class (engine thread); false only for an exception-grade failure, a decline is a normal answer.
		bool ProcessLongPair(const std::shared_ptr<LongPairWork>& work);
		bool RunLongPairOnSession(const VpLongPair::NvofJob& job, VpLongPair::Field& out, std::string& why, bool& hintBound);
		bool PrepareForHintsModeSwitch(bool wantHints, std::string* why = nullptr);
		bool EnsureLongPairTextures(int gridW, int gridH);
		void ReleaseLongPairTextures();
		static void FinishLongPair(LongPairWork& work, bool ok, const std::string& why, bool hintBound);
		size_t FailLongPairsLocked(const char* why);   // under mutex: every waiting long pair declined (stop, restart)
		bool Process(const Job& job, bool& engineRan);
		bool ProcessInternal(const Job& job, bool& engineRan, bool allowDeferredRetry);
		bool ProcessJobForTest(const Job& job);
		// W2-C5b; false = an engine failure (counted like a job's). engineRan = the engine did work (only that resets the
		// consecutive-failure count; a Late / FromSlot / nothing-to-run answer does not).
		bool ProcessRequest(OnDemand::Pending& pending, bool& engineRan);
		void NoteWalkJob(const Job& job);                 // W2-C5b: the walk's bookkeeping (adoptLostPairs, hintsLost, lastJobMs)
		void NoteRingMiss(const char* what);              // ph1: counted, logged, named in Error(); called with the mutex NOT held
		bool WalkActiveLocked() const;                    // W2-C5b, under mutex
		void ReleaseStaleRequestTextures(int w, int h);   // W2-C5b: the off-chain textures go on an engine size change
		void Answer(OnDemand::Pending& pending, OnDemand::PairResult result);
		// The frame's 8-bit luma at the engine size (HalfLuma8, then the quarter step when the target asks for it).
		// False = nothing to do: not a readable frame, or a size this producer does not make.
		// GF-P4 MUST-12: privateSite names the U3 private-copy count, recorded only when the private HalfLuma8 ran.
		bool LumaAtTarget(uint64_t sequence, const VpvAnalysisLumaSource& luma, std::vector<uint8_t>& buffer, int& w, int& h,
			const char* privateSite);
		bool LumaAtTargetEx(uint64_t sequence, const VpvAnalysisLumaSource& luma, std::vector<uint8_t>& buffer, int& w, int& h, // PRECISION-OK NVOF-8BIT: NVOF 8-bit luma input contract
			const char* privateSite, VpSkeleton::P1ReadKind* outHow, bool countUnreadMiss);
		// Slice 16 P2 (refs/105 s3.2): ENGINE submits NVOF + CopyResource + End(event) into one of kStagingSets
		// sets; Map/Unmap run on ENGINE only once GetData(DONOTFLUSH) == S_OK, then the copied flow buffers ride
		// BackQueue to BACK (parallel 2-wide FlowGlobal vote + FlowExtras + ordered P2 Publish / Request Answer).
		enum : int { kStagingSets = 3 };
		struct StagingSet
		{
			CComPtr<ID3D11Texture2D> flowRead[2];
			CComPtr<ID3D11Texture2D> costRead[2];
			// P-NVOF-SPLIT: the camera session's readback copies (system RAM, made with the camera session)
			CComPtr<ID3D11Texture2D> camFlowRead[2], camCostRead[2];
			bool cameraRan = false, cameraHinted = false;               // the camera session ran this pair (and hinted)
			bool sharedLumaWanted = false;                              // CAMERA-BUILD-SPEC-2 Step 2: keep lumaFrom/lumaTo on shared Flow
			bool sharedReady = false;                                   // RA1-M2: shared eventQuery signalled while camEventQuery still runs
			double sharedEngineMs = 0.0;                                // RA1-M2: shared-only GPU wall ms captured on eventQuery completion
			std::chrono::steady_clock::time_point sharedSubmitTime{};   // RA1-M2: right before the shared NVOF run was submitted
			std::chrono::steady_clock::time_point cameraSubmitTime{};   // just before the camera run was submitted (Stats::cameraPairMsSum)
			CComPtr<ID3D11Query> eventQuery;
			CComPtr<ID3D11Query> camEventQuery;                         // RA1-M2: separate completion query for the camera NVOF run
			int halfW = 0, halfH = 0;
			int lumaSlotA = EngineLumaRing::kNoSlot;
			int lumaSlotB = EngineLumaRing::kNoSlot;
			bool usesRequestTex = false;
			uint64_t fromSeq = 0, toSeq = 0, generation = 0, epoch = 0;
			bool isRequest = false;
			bool publishToSlot = false;
			bool forceOffChain = false;
			bool generalRates = true;
			bool hinted = false;
			bool hasComputeStamp = false;
			VpIndicator::Stamp computeStamp{};
			uint64_t computeEpoch = 0;   // MOA-4
			std::shared_ptr<const std::vector<uint8_t>> lumaFrom, lumaTo; // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
			std::chrono::steady_clock::time_point submitTime{};
			std::chrono::steady_clock::time_point workStartTime{};
			double queueWaitMs = 0.0;
			double lumaMs = 0.0;
			OnDemand::Pending pendingRequest;
			OnDemand::Clock::time_point requestTaken{};
			double requestQueuedMs = 0.0;
		};
		struct BackItem
		{
			std::shared_ptr<Flow> flow;
			uint64_t fromSeq = 0, toSeq = 0, generation = 0, epoch = 0;
			bool isRequest = false;
			bool publishToSlot = false;
			bool forceOffChain = false;
			bool generalRates = true;
			bool hinted = false;
			bool cameraRan = false, cameraHinted = false;   // P-NVOF-SPLIT: the camera session's run of this pair (Stats::cameraPairs / cameraHintedPairs)
			double cameraMs = 0.0;                          // its wall ms (Stats::cameraPairMsSum)
			bool hasComputeStamp = false;
			VpIndicator::Stamp computeStamp{};
			uint64_t computeEpoch = 0;   // MOA-4
			std::chrono::steady_clock::time_point submitTime{};
			std::chrono::steady_clock::time_point workStartTime{};
			StageSample stage;
			OnDemand::Pending pendingRequest;
			OnDemand::Clock::time_point requestTaken{};
			double requestQueuedMs = 0.0;

			BackItem() = default;
			BackItem(BackItem&& other) noexcept = default;
			BackItem& operator=(BackItem&& other) noexcept = default;
			BackItem(const BackItem&) = delete;
			BackItem& operator=(const BackItem&) = delete;
			~BackItem()
			{
				if (isRequest && pendingRequest.state && !pendingRequest.state->fulfilled.load(std::memory_order_acquire))
				{
					OnDemand::PairResult dropped;
					dropped.status = OnDemand::Status::Unavailable;
					dropped.queuedMs = requestQueuedMs;
					OnDemand::Fulfil(*pendingRequest.state, std::move(dropped));
				}
			}
		};

		void StartPipelineThreads();
		void StopPipelineThreads();
		void EnsureR6ExtrasWorkerStarted();
		void FlushR6ExtrasIfStarted();
		void BackWorker();
		void VoteWorker();
		void RunFlowGlobalsParallel(Flow& flow, bool general);
		// Non-blocking poll of oldest Submitted staging sets; maps any whose event signalled S_OK and pushes to BACK.
		// Returns false on a D3D11 map/query failure.
		bool PollReadyStagingSets(bool& anyCompleted);
		// Wait until a specific staging slot (or all in-flight slots when targetSlot == -1) completes.
		// If discard is true, completed sets are discarded rather than mapped/forwarded (Stop/recovery).
		bool DrainStagingSets(bool discard, int targetSlot = -1);
		bool WaitForLumaSlotFree(int lumaSlot);
		bool WaitForRequestTexFree();
		// P-NVOF-SPLIT: `cameraContinuous` = the camera stream's hint decision for this pair (HintsApply(PairStream::Camera, the camera
		// engine's own chain)); the camera session, when open, runs the same two textures into its own textures after the shared run.
		// cameraRan: it did (the set then carries the camera readback). A camera failure never fails the shared pair.
		bool SubmitPairAsync(ID3D11Texture2D* a, ID3D11Texture2D* b, int halfW, int halfH, bool continuous, bool cameraContinuous,
			uint64_t timedSequence, bool& ran, bool& cameraRan, int& outSetIndex);
		// P-NVOF-SPLIT camera session (worker thread). EnsureCameraSession opens it when wanted (true = open and usable for this size);
		// CloseCameraSession releases the engine, its textures and its VRAM declaration (the readback copies stay until EnsureSize).
		bool EnsureCameraSession(int halfW, int halfH);
		void CloseCameraSession(bool drain);
		static std::unique_ptr<NvOpticalFlow::Engine> MakeEngine();   // the one factory of NVOF sessions (shared and camera)
		bool CameraVramRefused(uint64_t bytes, std::string& why);
		bool ForcedCameraFailure(std::string& why) const;   // a test seam forces the open to fail (why = its words)
		void ApplyForcedCameraStateLocked();                 // under cameraMutex, camera wanted
		void ReevaluateForcedCameraState();
		void FailCameraSession(const std::string& why, bool bySeam = false);
		void RestartCameraSessionState();
		void SetCameraSessionState(CameraSessionState state, const std::string& why, bool bySeam = false);
		// The camera hint chain: the camera engine's last pair ended at `(hintSequence, hintGeneration)` of its own.
		void NoteCameraRan(uint64_t toSeq, uint64_t generation)
		{
			camHintSequence = toSeq;
			camHintGeneration = generation;
		}
		bool MapAndForwardStagingSet(int setIndex, double engineMs);
		void ReleaseStagingSetMeta(int setIndex);
		void FailStagingSetRequest(int setIndex, OnDemand::Status status);
		bool EnsureRequestTextures(int w, int h);   // W2-C5b: the off-chain pair (made on first use; its own VRAM declaration)
		void ReleaseRequestTextures();
		bool EnsureSize(int halfW, int halfH);
		void UploadEngineLuma(ID3D11Texture2D* dst, const uint8_t* src, int w, int h); // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
		void ReleaseEngine();
		bool CreateDevice(std::string& why);
		// Failure accounting + 3-strike device-lost recovery (called on ENGINE with mutex held).
		// Returns false if stopping became true during recovery so Worker() exits cleanly.
		bool HandleEngineFailureLocked(std::unique_lock<std::mutex>& lock);
		static uint64_t NowMs();

		mutable std::mutex mutex;
		std::condition_variable wake;
		unsigned consecutiveFailures = 0;   // under mutex
		std::deque<Job> jobs;
		OnDemand::Queue requests;           // W2-C5b, under mutex: taken after waiting `jobs` (core first, ProducerJobs.h)
		RequestStats requestStats;          // under mutex
		// LumaAtTarget (any caller, mutex may be held); folded into RequestStats by GetRequestStats
		std::atomic<unsigned long long> p1ReadCount{ 0 }, p1OwnReadCount{ 0 }, p1ReleasedCount;
		std::atomic<unsigned long long> p1MissSkippedCount;   // MOA-1 skip count, folded into RequestStats::p1MissSkipped
		bool requestRunning = false;        // W2-C5b, under mutex: the worker is serving a request now
		bool requestOwnsGeneration = false; // W2-C5b, worker only: a no-walk request set the slot's generation (no job since)
		uint64_t lastJobMs = 0;             // W2-C5b, under mutex: NowMs() of the last look-ahead job (0 = none yet)
		bool adoptOverWalk = false;         // W2-C5b, worker only: an Adopt moved the chain while the walk was present
		bool requestResetHints = false;     // W2-C5b, worker only: a request run (CFA-4: or a long pair) reset the temporal hints
		std::deque<std::shared_ptr<LongPairWork>> longPairQueue;   // CFA-4, under mutex: the third job class (after core pairs and requests)
		bool longPairHintsWanted = false;   // CFA-4, worker only: open the session with external hints (a long pair with a hint asked for it)
		std::string longPairHintsWhy;       // CFA-4, under mutex: why the session has no hints although they were asked for
		std::shared_ptr<TestEngine> testEngine;   // W2-C5b test seam (set before the worker starts)
		bool stopping = false;
		std::thread worker;
		std::atomic<bool> running{ false }, engineReady{ false }, stoppingAtomic;
		std::atomic<uint64_t> lastSubmitted{ 0 };
		// Derived from kRingMaxLead (13): 2x maximum look-ahead ring depth catches non-adjacent duplicates
		// across the entire live look-ahead window even after the worker dequeues earlier jobs.
		static constexpr size_t kRecentSubmitRing = static_cast<size_t>(kRingMaxLead) * 2u;
		std::array<std::pair<uint64_t, uint64_t>, kRecentSubmitRing> recentSubmitsLocked_{};
		size_t recentSubmitHead_ = 0;
		std::atomic<size_t> maxPendingJobs{ 6 };
		std::atomic<int> pendingDepth{ 0 }, pendingLead{ 0 };   // B1: the inputs of maxPendingJobs
		std::atomic<double> sourcePeriodMs{ 0.0 };              // D1: measured source frame period in ms (0 = unknown)
		std::atomic<bool> historyBehindRender{ false };         // D1 owner guard: keep computing late pairs for backward P2 readers
		unsigned onTimeRecoveryRun = 0;                         // under mutex: consecutive on-time pairs to clear `stats.behind`
		void UpdateBehindLocked(bool wasLate, double serviceMs);
		void UpdatePendingCapacity()
		{
			const int d = pendingDepth.load(std::memory_order_acquire), l = pendingLead.load(std::memory_order_acquire);
			maxPendingJobs.store(PendingJobsFor(d > l ? d : l), std::memory_order_release);
		}
		std::atomic<bool> generalRates{ true };
		std::atomic<bool> hintsCamera{ false };   // camfix R1 (SetTemporalHints, Camera): owner 04:52, default OFF
		// camfix R1 (SetTemporalHints, Other): the everyday setting (default ON); governs the shared stream while the camera fit is inactive
		std::atomic<bool> hintsOther{ true };
		std::atomic<bool> cameraConsumes{ false };   // the camera fit consumes the pair stream (VectorEngine, each update)
		std::atomic<bool> sceneCameraLumaWanted{ false };   // CAMERA-BUILD-SPEC-2 Step 2: keep lumaFrom/lumaTo on shared Flow (no second NVOF session)
		// P-NVOF-SPLIT camera session state: written by SetCameraConsumes / FailCameraSessionOpenForTest (any thread) and the worker.
		mutable std::mutex cameraMutex;                                 // guards cameraState / cameraError
		CameraSessionState cameraState = CameraSessionState::NotWanted;
		std::string cameraError;
		bool cameraFailedBySeam = false;   // the Failed state was forced by a test seam (FailCameraSessionOpenForTest / ForceCameraVramShortForTest)
		std::atomic<bool> failCameraOpenForTest{ false };
		std::atomic<bool> forceCameraVramShort{ false };
		std::atomic<bool> cpuOnlyForTest{ false };   // StartForTest: no device, so a "session" is simulated (Open at once unless forced to fail)
		std::atomic<bool> r6AsyncExtras{ false };    // R6 (0a) opt-in: overlap CPU extras with next NVOF pair (default OFF)
		R6::ExtrasWorker r6ExtrasWorker;             // started lazily only when r6AsyncExtras is true
		std::atomic<bool> r6WorkerStarted{ false };  // fast atomic gate: avoids locking r6ExtrasWorker when default OFF
		std::atomic<uint64_t> r6AsyncPublished{ 0 }; // monotonic count incremented on async worker thread before P2 publish
		std::atomic<int> targetW{ 0 }, targetH{ 0 };
		struct ActivePicEntry {
			uint64_t seq = 0;
			bool valid = false;
			int left = 0, top = 0, right = 0, bottom = 0;
			int rasterW = 0, rasterH = 0;
		};
		static constexpr size_t kActivePicRing = 16;
		mutable std::mutex activePicMutex;
		ActivePicEntry activePicRing[kActivePicRing]{};
		size_t activePicCount = 0;
		size_t activePicHead = 0;
		ActivePicEntry activePicLatest{};
		P4ActivePictureReaderFn p4ActivePicReader;
		const void* activePicOwner = nullptr;
		std::mutex p1Mutex;                                 // guards p1Source (set from the render thread, read by the worker)
		std::shared_ptr<VpSkeleton::IP1Source> p1Source;
		// B6 M-2: held across computeStampFn call so SetComputeStampSource(nullptr) barriers in-flight worker calls on teardown
		mutable std::mutex computeStampMutex;
		ComputeStampFn computeStampFn;
		ComputeEpochFn computeEpochFn;   // guarded by computeStampMutex
		uint64_t CaptureComputeEpoch() const;
		bool CaptureComputeStamp(uint64_t toSeq, VpIndicator::Stamp& out) const;
		std::vector<uint8_t> quarterBuffer;
		std::string error;
		Stats stats;
		ProducerRecovery recovery;          // under mutex
		std::string stopError;              // under mutex: the error that caused the last stop
		std::atomic<unsigned> recoveryDivisor{ 1 };
		std::atomic<bool> temporalHintsForTest{ true };
		CComPtr<IDXGIAdapter> renderAdapter;   // the render GPU (set in Start, read by the worker)

		// Worker side.
		CComPtr<ID3D11Device> device;
		CComPtr<ID3D11DeviceContext> context;
		NvOpticalFlow::Preset preset = NvOpticalFlow::Preset::Medium;
		CComPtr<ID3D11Texture2D> camFlowTex[2], camCostTex[2];  // its flow / cost textures (forward, backward)
		uint64_t camHintSequence = UINT64_MAX, camHintGeneration = 0;   // the "to" frame of the camera engine's last pair (its own hint chain)
		int cameraTriedW = 0, cameraTriedH = 0;   // the size of the last open attempt (a failure is retried on a size change, not per frame)
		int sizeW = 0, sizeH = 0;
		int hwSizeW = 0, hwSizeH = 0;
		// 105 s3.5: the engine-luma ring replaces the previous / current ping-pong: kLumaRingSlots textures, frames held by key
		// (generation, sequence). The ring never sizes from the lead; 3 = N-1, N, N+1 (fits inside the 4-6 ahead cap).
		enum : int { kLumaRingSlots = 3 };
		CComPtr<ID3D11Texture2D> lumaTex[kLumaRingSlots];
		EngineLumaRing lumaRing{ kLumaRingSlots, 0 };
		CComPtr<ID3D11Texture2D> flowTex[2], costTex[2];
		StagingSet stagingSets[kStagingSets];
		Pipeline::StagingRing<kStagingSets> stagingRing;
		Pipeline::BackQueue<BackItem> backQueue{ 8 };
		Pipeline::OrderedPublishGate publishGate;
		std::thread backThread;
		// Persistent 2nd vote thread: BACK runs forward FlowGlobal while voteThread runs backward FlowGlobal in parallel.
		std::mutex voteMutex;
		std::condition_variable voteWorkCv;
		std::condition_variable voteDoneCv;
		std::thread voteThread;
		Flow* voteFlow = nullptr;
		bool voteGeneral = true;
		bool votePending = false;
		bool voteStop = false;
		HalfLumaPool frontPool;
		bool havePrevious = false;
		uint64_t previousSequence = 0, previousGeneration = 0;
		bool hasDeferredUnread = false;   // A8: retry one transient P1 Unread frame when N+1 arrives so one late P1 never costs two pairs
		Job deferredUnreadJob;
		uint64_t hintSequence = UINT64_MAX, hintGeneration = 0;   // the "to" frame of the engine's last pair
		std::vector<uint8_t> lumaBuffer;
		std::shared_ptr<const std::vector<uint8_t>> previousLuma;   // R3: frame previousSequence's engine luma (a copy, only while the camera consumes the stream) // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
		std::vector<uint8_t> testPrevLuma;          // CPU test-seam previous half-luma for deterministic synthetic Flow // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma test buffer
		int testPrevHalfW = 0, testPrevHalfH = 0;
		std::vector<uint8_t> requestLumaBuffer;   // W2-C5b: a request's `from` frame (Adopt / OffChain)
		std::vector<uint8_t> padLumaBuffer;       // edge-clamped min-size NVOF upload scratch // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
		CComPtr<ID3D11Texture2D> longPairHintTex;                          // CFA-4: the long pair's hint (R16G16_SINT, grid 4), worker only
		CComPtr<ID3D11Texture2D> longPairFlowRead[2], longPairCostRead[2];   // CFA-4: its CPU readback copies (system RAM), worker only
		CComPtr<ID3D11Query> longPairEvent;
		int longPairGridW = 0, longPairGridH = 0;
		CComPtr<ID3D11Texture2D> requestTex[2];   // W2-C5b: the off-chain pair (from, to); empty until an OffChain request
		int requestTexW = 0, requestTexH = 0;
		// Declared AFTER all registered ID3D11Texture2D / device / context members so C++ reverse-order
		// destruction closes and unregisters `engine` before `cameraEngine` and both before any D3D11 texture is released.
		std::unique_ptr<NvOpticalFlow::Engine> cameraEngine;   // P-NVOF-SPLIT: the camera stream's own session (SessionKind::Camera), worker only
		std::unique_ptr<NvOpticalFlow::Engine> engine;
		std::shared_ptr<VpMotion::P2Slot> slot{ std::make_shared<VpMotion::P2Slot>(MotionAhead::kP2RingPairs) };   // published into (SetSlot injects the engine's)
	};
}
