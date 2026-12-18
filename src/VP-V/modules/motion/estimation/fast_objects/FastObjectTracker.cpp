// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Top-level stateful orchestrator combining Stage A, Stage B, Stage B.5, Dormant/Active
// ROI-only scheduler, OverloadArbiter budget shedding, cut/flash/resync reset, and
// zero-cost OFF / OriginalPathway invariance.
// Audit fixes (2026-11-28): shared camera only (H2; evaluation stand-in default OFF), GPU-fed entry (H3), per-pair
// vectors-valid and repeat flags (M1), measured-duration rules (M4), no borrowed Stage A records (L2), every-frame idle
// Dormant scan (L3), look-ahead ProcessFrame (L5), GPU readback lag check (L1).
#include "FastObjectTracker.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace FastObjects
{
	FastObjectTracker::FastObjectTracker()
	{
		dormantScoutCumCam_ = IdentityHomography();
	}

	void FastObjectTracker::Reserve(int residualW, int residualH, int guardGridW, int guardGridH, int maxRefinePatch)
	{
		residualWs_.Reserve(residualW, residualH, guardGridW, guardGridH);
		refineWs_.Reserve(maxRefinePatch);
		if (residualW >= 4 && residualH >= 4)
		{
			const int q4W = residualW / 2;
			const int q4H = residualH / 2;
			const size_t q4N = static_cast<size_t>(q4W) * static_cast<size_t>(q4H);
			q4Prev_.reserve(q4N);
			q4Cur_.reserve(q4N);
			q4Next_.reserve(q4N);
			q4Ws_.Reserve(q4W, q4H, guardGridW, guardGridH);
		}
		if (guardGridW > 0 && guardGridH > 0)
		{
			const size_t gn = static_cast<size_t>(guardGridW) * static_cast<size_t>(guardGridH);
			p7ScoutOutlier_.reserve(gn);
			p7ScoutSpeeds_.reserve(gn);
			p7ScoutVisited_.reserve(gn);
		}
		p7ScoutQueue_.reserve(64u);
		p7ScoutComp_.reserve(64u);
		p7ScoutFound_.reserve(16u);
		tilePlanScratch_.reserve(kMaxActiveTilesHardCap);
	}

	void FastObjectTracker::SetBudgetTier(SchedulerMode tier)
	{
		budgetTier_ = tier;
		if (tier == SchedulerMode::Off || tier == SchedulerMode::ShedBudget)
			currentMode_ = tier;
	}

	void FastObjectTracker::ClearDormantScoutPrev()
	{
		dormantScoutPrevCount_ = 0u;
		dormantScoutPrevFrame_ = 0u;
		dormantScoutPrevTimeSec_ = 0.0;
		hasDormantScoutPrev_ = false;
		dormantScoutCumCam_ = IdentityHomography();
		dormantScoutCumCamFrame_ = 0u;
		dormantScoutCumCamSigma2_ = 0.0;
		dormantScoutCumCamValid_ = false;
	}

	void FastObjectTracker::StoreDormantScoutPrev(
		uint64_t frameIndex,
		double timestampSec,
		const DormantScoutCandidate* cands,
		uint32_t count)
	{
		const uint32_t keep = std::min<uint32_t>(count, kMaxDormantScoutClusters);
		dormantScoutPrevCount_ = keep;
		for (uint32_t i = 0u; i < keep; ++i)
			dormantScoutPrev_[i] = cands[i];
		dormantScoutPrevFrame_ = frameIndex;
		dormantScoutPrevTimeSec_ = timestampSec;
		hasDormantScoutPrev_ = (keep > 0u);
		dormantScoutCumCam_ = IdentityHomography();
		dormantScoutCumCamFrame_ = frameIndex;
		dormantScoutCumCamSigma2_ = 0.0;
		dormantScoutCumCamValid_ = hasDormantScoutPrev_;
	}

	void FastObjectTracker::AdvanceDormantScoutCam(uint64_t frameIndex, const ResidualInput& in)
	{
		if (!hasDormantScoutPrev_ || frameIndex <= dormantScoutCumCamFrame_)
			return;
		if (!in.camPrevUsable)
		{
			dormantScoutCumCamValid_ = false;
			dormantScoutCumCamFrame_ = frameIndex;
			return;
		}
		if (!dormantScoutCumCamValid_)
		{
			dormantScoutCumCamFrame_ = frameIndex;
			return;
		}
		const uint64_t steps = std::min<uint64_t>(frameIndex - dormantScoutCumCamFrame_, kDormantHeartbeatMaxFrames);
		const double sig = std::fmax(0.0, in.camSigmaPx);
		for (uint64_t s = 0u; s < steps; ++s)
		{
			bool ok = false;
			dormantScoutCumCam_ = ComposeHomography(in.camPrevToCur, dormantScoutCumCam_, &ok);
			if (!ok)
			{
				dormantScoutCumCamValid_ = false;
				break;
			}
			dormantScoutCumCamSigma2_ += sig * sig;
		}
		dormantScoutCumCamFrame_ = frameIndex;
	}

	bool FastObjectTracker::ComputeEffectiveDormantScoutCam(
		uint64_t frameIndex,
		const ResidualInput& in,
		CameraModel::Params& outCam,
		double& outSigmaPx) const
	{
		outCam = IdentityHomography();
		outSigmaPx = std::fmax(0.0, in.camSigmaPx);
		if (!hasDormantScoutPrev_)
			return false;
		if (frameIndex == dormantScoutCumCamFrame_)
		{
			outCam = dormantScoutCumCam_;
			outSigmaPx = std::fmax(std::sqrt(std::fmax(0.0, dormantScoutCumCamSigma2_)), std::fmax(0.0, in.camSigmaPx));
			return dormantScoutCumCamValid_;
		}
		if (!dormantScoutCumCamValid_ || !in.camPrevUsable || frameIndex < dormantScoutCumCamFrame_)
			return false;
		CameraModel::Params cur = dormantScoutCumCam_;
		double sig2 = dormantScoutCumCamSigma2_;
		const uint64_t steps = std::min<uint64_t>(frameIndex - dormantScoutCumCamFrame_, kDormantHeartbeatMaxFrames);
		const double sig = std::fmax(0.0, in.camSigmaPx);
		for (uint64_t s = 0u; s < steps; ++s)
		{
			bool ok = false;
			cur = ComposeHomography(in.camPrevToCur, cur, &ok);
			if (!ok)
				return false;
			sig2 += sig * sig;
		}
		outCam = cur;
		outSigmaPx = std::fmax(std::sqrt(std::fmax(0.0, sig2)), sig);
		return true;
	}

	void FastObjectTracker::ResetScene()
	{
		trajectory_.ResetScene();
		quietFrames_ = 0;
		tentativeHoldFrames_ = 0;
		dormantTick_ = 0;
		prevFrameWasOverflow_ = false;
		ClearDormantScoutPrev();
		stageARingCount_ = 0;
		for (int i = 0; i < kWindowRingCapacity; ++i)
			stageARing_[i] = StageADiagRecord{};
		hasLastPushedFrame_ = false;
		hasPrevPushedFrame_ = false;
		lastPushedFrame_ = 0;
		prevPushedFrame_ = 0;
	}

	void FastObjectTracker::ResetSession()
	{
		ResetScene();
		trajectory_.ResetSession();
		hasResyncGeneration_ = false;
		lastResyncGeneration_ = 0;
		totalClutterOverflows_ = 0;
		stormWakeSuppressed_ = 0;
	}

	uint32_t FastObjectTracker::DormantIdleFramesFor(const Config& cfg, double dtSec)
	{
		if (cfg.dormantIdleFrames > 0u)
			return cfg.dormantIdleFrames;
		return FramesForSeconds(cfg.dormantIdleSec, dtSec, 1u, 1u << 20);
	}

	uint32_t FastObjectTracker::TentativeHoldFramesFor(const Config& cfg, double dtSec)
	{
		uint32_t idle = kDormantIdleFrames;
		if (cfg.dormantIdleFrames > 0u)
			idle = cfg.dormantIdleFrames;
		else if (std::isfinite(dtSec) && dtSec > 0.0 && std::isfinite(cfg.dormantIdleSec) && cfg.dormantIdleSec > 0.0 &&
			std::isfinite(cfg.dormantIdleSec / dtSec))
			idle = static_cast<uint32_t>(std::fmin(static_cast<double>(1u << 20), std::fmax(1.0, std::ceil(cfg.dormantIdleSec / dtSec - 1e-9))));
		return (std::max)(idle, kTentativeConfirmationFrames);
	}

	uint32_t FastObjectTracker::DormantHeartbeatFramesFor(const Config& cfg, double dtSec)
	{
		if (cfg.dormantHeartbeatFrames > 0u)
			return cfg.dormantHeartbeatFrames;
		return FramesForSeconds(cfg.dormantHeartbeatSec, dtSec,
			kDormantHeartbeatMinFrames, kDormantHeartbeatMaxFrames);
	}

	void FastObjectTracker::NotePushed(uint64_t frameIndex)
	{
		if (hasLastPushedFrame_ && lastPushedFrame_ != frameIndex)
		{
			prevPushedFrame_ = lastPushedFrame_;
			hasPrevPushedFrame_ = true;
		}
		lastPushedFrame_ = frameIndex;
		hasLastPushedFrame_ = true;
	}

	void FastObjectTracker::RecordStageADiag(const StageADiagRecord& rec)
	{
		for (int i = 0; i < stageARingCount_; ++i)
		{
			if (stageARing_[i].valid && stageARing_[i].frameIndex == rec.frameIndex)
			{
				stageARing_[i] = rec;
				return;
			}
		}
		if (stageARingCount_ < kWindowRingCapacity)
		{
			stageARing_[stageARingCount_++] = rec;
		}
		else
		{
			for (int i = 0; i < kWindowRingCapacity - 1; ++i)
				stageARing_[i] = stageARing_[i + 1];
			stageARing_[kWindowRingCapacity - 1] = rec;
		}
	}

	// Audit L2: exact frame only. A frame without its own Stage A record is never resolved with another frame's
	// abstain / overflow state (the caller abstains with AbstainReason::NoStageADiag).
	const FastObjectTracker::StageADiagRecord* FastObjectTracker::FindStageADiag(uint64_t frameIndex) const
	{
		for (int i = stageARingCount_ - 1; i >= 0; --i)
		{
			if (stageARing_[i].valid && stageARing_[i].frameIndex == frameIndex)
				return &stageARing_[i];
		}
		return nullptr;
	}

	void FastObjectTracker::RecordAbstain(const TrackerFrameInput& in, uint32_t reason, SchedulerMode mode)
	{
		StageADiagRecord rec;
		rec.frameIndex = in.frameIndex;
		rec.abstainReason = reason;
		rec.mode = mode;
		rec.valid = true;
		RecordStageADiag(rec);
	}

	void FastObjectTracker::CopyDiag(const StageADiagRecord& d, FastObjectTrackSet& out) const
	{
		out.diag.activeCells = d.activeCells;
		out.diag.blobCount = d.blobCount;
		out.diag.droppedBlobs = d.droppedBlobs;
		out.diag.clutterOverflow = d.clutterOverflow;
		out.diag.scanSkippedDormant = d.scanSkippedDormant;
		out.diag.usedCameraFallback = d.usedCameraFallback;
		out.diag.sharedCameraUnusable = d.sharedCameraUnusable;
		out.diag.usedNoiseStandIn = d.usedNoiseStandIn;
		out.diag.detectionLagFrames = d.detectionLagFrames;
		out.diag.noiseSigmaEst = d.noiseSigmaEst;
		out.diag.activeTileCount = d.activeTileCount;
		out.diag.activeTileCap = d.activeTileCap;
		out.diag.tilesDroppedCap = d.tilesDroppedCap;
		out.diag.activeTilesCapped = d.activeTilesCapped;
		out.diag.tileOnlyActiveUsed = d.tileOnlyActiveUsed;
		out.diag.dormantP7ScoutUsed = d.dormantP7ScoutUsed;
		out.diag.dormantQ4Heartbeat = d.dormantQ4Heartbeat;
		out.diag.p8SplitRecoveries = d.p8SplitRecoveries;
		out.diag.largeBallNvofAccepted = d.largeBallNvofAccepted;
		out.diag.subQuadTriggeredCells = d.subQuadTriggeredCells;
		out.diag.dirStreakTriggeredCells = d.dirStreakTriggeredCells;
		out.diag.clutterOverflowCount = totalClutterOverflows_;
		out.diag.stormSuppressed = StormSuppressed();
		out.diag.quietFrames = quietFrames_;
	}

	uint32_t FastObjectTracker::ScoutP7OutlierClusters(
		const Config& cfg,
		const ResidualInput& in,
		DormantScoutCandidate* outClusters,
		uint32_t cap,
		uint32_t* outTotalFound) const
	{
		if (outTotalFound)
			*outTotalFound = 0u;
		if (!cfg.enableDormantP7Scout || !outClusters || cap == 0u ||
			!in.p7BlockResX || !in.p7BlockResY ||
			in.p7GridW <= 0 || in.p7GridH <= 0 || !(in.p7BlockSrcPx > 0.0))
		{
			return 0u;
		}

		const int gw = in.p7GridW;
		const int gh = in.p7GridH;
		const size_t gn = static_cast<size_t>(gw) * static_cast<size_t>(gh);
		CameraModel::Rect pic = in.picture;
		if (pic.Empty() && in.width > 0 && in.height > 0 && in.sourceScale > 0.0f)
		{
			pic.left = 0;
			pic.top = 0;
			pic.right = static_cast<int>(std::lround(static_cast<double>(in.width) * static_cast<double>(in.sourceScale)));
			pic.bottom = static_cast<int>(std::lround(static_cast<double>(in.height) * static_cast<double>(in.sourceScale)));
		}
		const double picH = pic.Empty() ? static_cast<double>(gh) * in.p7BlockSrcPx : static_cast<double>(pic.Height());
		const double maxMinorDiam = cfg.maxMinorAxisFrac * picH;
		const double baseLargeArea = (kPi / 4.0) * maxMinorDiam * maxMinorDiam;
		const double maxScoutArea = cfg.enableLargeBallNvofGate ? (4.0 * baseLargeArea) : baseLargeArea;
		const double blockArea = in.p7BlockSrcPx * in.p7BlockSrcPx;
		const double absFloor = LargeBallNvofSpeedFloorPx(in);

		p7ScoutOutlier_.assign(gn, 0u);
		p7ScoutSpeeds_.assign(gn, 0.0f);
		for (size_t i = 0; i < gn; ++i)
		{
			if (in.p7BlockExcluded && in.p7BlockExcluded[i] != 0u)
				continue;
			if (in.p7BlockLabels && in.p7BlockLabels[i] == static_cast<uint8_t>(CameraModel::Label::Overlay))
				continue;
			const double rx = static_cast<double>(in.p7BlockResX[i]);
			const double ry = static_cast<double>(in.p7BlockResY[i]);
			if (!CameraModel::IsFiniteBits(rx) || !CameraModel::IsFiniteBits(ry))
				continue;
			const double spd = std::hypot(rx, ry);
			double modelSpd = 0.0;
			if (in.p7BlockModelX && in.p7BlockModelY)
			{
				const double mx = static_cast<double>(in.p7BlockModelX[i]);
				const double my = static_cast<double>(in.p7BlockModelY[i]);
				if (CameraModel::IsFiniteBits(mx) && CameraModel::IsFiniteBits(my))
					modelSpd = std::hypot(mx, my);
			}
			const double thresh = std::fmax(absFloor, static_cast<double>(in.p7RelThreshold) * modelSpd);
			const bool labelObj = (in.p7BlockLabels && in.p7BlockLabels[i] == static_cast<uint8_t>(CameraModel::Label::Object));
			if (spd >= thresh || (labelObj && spd >= 0.5 * absFloor))
			{
				p7ScoutOutlier_[i] = 1u;
				p7ScoutSpeeds_[i] = static_cast<float>(spd);
			}
		}

		// Build a view aligned to p7 grid for P8NvofEdgeDiscontinuous.
		ResidualInput p7View = in;
		p7View.guardGridW = gw;
		p7View.guardGridH = gh;
		p7View.guardBlockSrcPx = in.p7BlockSrcPx;

		p7ScoutVisited_.assign(gn, 0u);
		p7ScoutQueue_.clear();
		p7ScoutComp_.clear();
		p7ScoutFound_.clear();

		const int dx4[4] = { -1, 1, 0, 0 };
		const int dy4[4] = { 0, 0, -1, 1 };

		for (int by = 0; by < gh; ++by)
		{
			for (int bx = 0; bx < gw; ++bx)
			{
				const size_t start = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
				if (p7ScoutOutlier_[start] == 0u || p7ScoutVisited_[start] != 0u)
					continue;
				p7ScoutQueue_.clear();
				p7ScoutComp_.clear();
				p7ScoutVisited_[start] = 1u;
				p7ScoutQueue_.push_back(static_cast<int>(start));
				size_t head = 0;
				while (head < p7ScoutQueue_.size())
				{
					const int cur = p7ScoutQueue_[head++];
					p7ScoutComp_.push_back(cur);
					const int cx = cur % gw;
					const int cy = cur / gw;
					for (int k = 0; k < 4; ++k)
					{
						const int nx = cx + dx4[k];
						const int ny = cy + dy4[k];
						if (nx < 0 || nx >= gw || ny < 0 || ny >= gh)
							continue;
						const size_t nidx = static_cast<size_t>(ny) * static_cast<size_t>(gw) + static_cast<size_t>(nx);
						if (p7ScoutOutlier_[nidx] == 0u || p7ScoutVisited_[nidx] != 0u)
							continue;
						if (cfg.enableP8NvofSplit && P8NvofEdgeDiscontinuous(p7View, cx, cy, nx, ny))
							continue;
						p7ScoutVisited_[nidx] = 1u;
						p7ScoutQueue_.push_back(static_cast<int>(nidx));
					}
				}

				const double compArea = static_cast<double>(p7ScoutComp_.size()) * blockArea;
				if (compArea > maxScoutArea)
					continue;

				double sumW = 0.0, sumX = 0.0, sumY = 0.0, sumRx = 0.0, sumRy = 0.0;
				float peakSpd = 0.0f;
				for (int idx : p7ScoutComp_)
				{
					const size_t uidx = static_cast<size_t>(idx);
					const double w = std::fmax(static_cast<double>(p7ScoutSpeeds_[uidx]), 1e-3);
					const double sx = (static_cast<double>(idx % gw) + 0.5) * in.p7BlockSrcPx;
					const double sy = (static_cast<double>(idx / gw) + 0.5) * in.p7BlockSrcPx;
					sumW += w;
					sumX += w * sx;
					sumY += w * sy;
					sumRx += w * static_cast<double>(in.p7BlockResX[uidx]);
					sumRy += w * static_cast<double>(in.p7BlockResY[uidx]);
					if (p7ScoutSpeeds_[uidx] > peakSpd)
						peakSpd = p7ScoutSpeeds_[uidx];
				}
				if (!(sumW > 0.0))
					continue;
				const float centX = static_cast<float>(sumX / sumW);
				const float centY = static_cast<float>(sumY / sumW);
				if (!pic.Empty() && (centX < static_cast<float>(pic.left) || centX >= static_cast<float>(pic.right) ||
					centY < static_cast<float>(pic.top) || centY >= static_cast<float>(pic.bottom)))
					continue;
				if (cfg.enableHotspotAutoMask && trajectory_.IsPointHotspotSuppressed(centX, centY, pic))
					continue;

				DormantScoutCandidate cand;
				cand.cx = centX;
				cand.cy = centY;
				cand.radiusPx = static_cast<float>(std::sqrt(compArea / kPi));
				cand.speedPx = peakSpd;
				cand.resVx = static_cast<float>(sumRx / sumW);
				cand.resVy = static_cast<float>(sumRy / sumW);
				cand.peakSnr = 0.0f;
				cand.polarity = 0;
				cand.fromP7 = true;
				p7ScoutFound_.push_back(cand);
			}
		}

		std::sort(p7ScoutFound_.begin(), p7ScoutFound_.end(), [](const DormantScoutCandidate& a, const DormantScoutCandidate& b) {
			if (a.speedPx != b.speedPx)
				return a.speedPx > b.speedPx;
			if (a.cy != b.cy)
				return a.cy < b.cy;
			return a.cx < b.cx;
		});

		if (outTotalFound)
			*outTotalFound = static_cast<uint32_t>(p7ScoutFound_.size());
		const uint32_t keep = std::min<uint32_t>(static_cast<uint32_t>(p7ScoutFound_.size()), cap);
		for (uint32_t i = 0u; i < keep; ++i)
			outClusters[i] = p7ScoutFound_[i];
		return keep;
	}

	bool FastObjectTracker::HasConsistentDormantDisplacement(
		const Config& cfg,
		uint64_t frameIndex,
		double timestampSec,
		const ResidualInput& in,
		double dtSec,
		const DormantScoutCandidate* curClusters,
		uint32_t curCount,
		bool requireStrongOrVelocityAligned) const
	{
		if (!hasDormantScoutPrev_ || dormantScoutPrevCount_ == 0u || curCount == 0u || !(dtSec > 0.0))
			return false;
		if (frameIndex <= dormantScoutPrevFrame_ || frameIndex > dormantScoutPrevFrame_ + kDormantHeartbeatMaxFrames)
			return false;
		CameraModel::Rect pic = in.picture;
		if (pic.Empty() && in.width > 0 && in.height > 0 && in.sourceScale > 0.0f)
		{
			pic.left = 0;
			pic.top = 0;
			pic.right = static_cast<int>(std::lround(static_cast<double>(in.width) * static_cast<double>(in.sourceScale)));
			pic.bottom = static_cast<int>(std::lround(static_cast<double>(in.height) * static_cast<double>(in.sourceScale)));
		}
		const double picW = pic.Empty() ? static_cast<double>(std::max(1, in.width)) * std::fmax(1.0, static_cast<double>(in.sourceScale)) : static_cast<double>(pic.Width());
		const double picCx = pic.CentreX();
		const double picCy = pic.CentreY();

		const double effDt = (timestampSec > dormantScoutPrevTimeSec_)
			? (timestampSec - dormantScoutPrevTimeSec_)
			: std::fmax(dtSec, static_cast<double>(frameIndex - dormantScoutPrevFrame_) * dtSec);
		const double vMax = cfg.maxSpeedWidthFracPerSec * picW * effDt;

		CameraModel::Params cumCam;
		double cumSigmaPx = std::fmax(0.0, in.camSigmaPx);
		const bool camValid = ComputeEffectiveDormantScoutCam(frameIndex, in, cumCam, cumSigmaPx);
		const double camFloor = 3.0 * std::fmax(cumSigmaPx, 1.0);

		for (uint32_t pi = 0u; pi < dormantScoutPrevCount_; ++pi)
		{
			const DormantScoutCandidate& prev = dormantScoutPrev_[pi];
			double mappedX = static_cast<double>(prev.cx);
			double mappedY = static_cast<double>(prev.cy);
			if (camValid)
			{
				double ox = 0.0, oy = 0.0;
				if (!ApplyHomographyGuarded(cumCam, mappedX - picCx, mappedY - picCy, ox, oy))
					continue;
				mappedX = ox + picCx;
				mappedY = oy + picCy;
			}
			for (uint32_t ci = 0u; ci < curCount; ++ci)
			{
				const DormantScoutCandidate& cur = curClusters[ci];
				if (prev.radiusPx > 0.0f && cur.radiusPx > 0.0f)
				{
					const float maxR = std::fmax(prev.radiusPx, cur.radiusPx);
					if (std::fabs(prev.radiusPx - cur.radiusPx) > 0.5f * maxR + 1.0f)
						continue;
				}
				const double dx = static_cast<double>(cur.cx) - mappedX;
				const double dy = static_cast<double>(cur.cy) - mappedY;
				const double dist = std::hypot(dx, dy);
				const double rMin = std::fmax(1.0, static_cast<double>(std::fmin(prev.radiusPx, cur.radiusPx)));
				const double vMin = (prev.fromP7 && cur.fromP7 && in.p7BlockSrcPx > 0.0)
					? std::fmax(0.5 * in.p7BlockSrcPx, camFloor)
					: std::fmax(2.0 * rMin, camFloor);
				if (!(dist >= vMin && dist <= vMax))
					continue;
				if (requireStrongOrVelocityAligned)
				{
					if (cur.fromP7)
					{
						// Busy-scene P7 wake: require observed displacement to agree with the cluster's own P7 optical-flow
						// residual velocity in BOTH direction (within 60 deg, cos >= kP8AngleSplitCos = 0.5) AND speed magnitude
						// (within [0.5, 2.0]x of stepRatio * |resV|, rejecting cross-cluster hops between unrelated slow outliers).
						const double stepRatio = (dtSec > 1e-6) ? std::fmax(1.0, effDt / dtSec) : 1.0;
						const double curVx = static_cast<double>(cur.resVx);
						const double curVy = static_cast<double>(cur.resVy);
						const double curSpd = std::hypot(curVx, curVy);
						if (!(curSpd > 0.0) || (dx * curVx + dy * curVy) < kP8AngleSplitCos * dist * curSpd ||
							dist < 0.5 * stepRatio * curSpd || dist > 2.0 * stepRatio * curSpd)
							continue;
						if (prev.fromP7)
						{
							const double prevVx = static_cast<double>(prev.resVx);
							const double prevVy = static_cast<double>(prev.resVy);
							const double prevSpd = std::hypot(prevVx, prevVy);
							if (!(prevSpd > 0.0) || (dx * prevVx + dy * prevVy) < kP8AngleSplitCos * dist * prevSpd ||
								dist < 0.5 * stepRatio * prevSpd || dist > 2.0 * stepRatio * prevSpd)
								continue;
						}
					}
					else
					{
						// Busy-scene pixel/Q4 wake: require >= kIsolatedWakeSigma (6 sigma) on both frames and conserved polarity
						// (prevents random weak 4.6-sigma clutter pairs from waking Dormant while letting strong balls wake cleanly).
						if (prev.peakSnr < static_cast<float>(kIsolatedWakeSigma) ||
							cur.peakSnr < static_cast<float>(kIsolatedWakeSigma))
							continue;
						if (prev.polarity != 0 && cur.polarity != 0 && prev.polarity != cur.polarity)
							continue;
					}
				}
				return true;
			}
		}
		return false;
	}

	void FastObjectTracker::SelectDormantBlobCandidates(
		const Config& cfg,
		const ResidualOutput& stageA,
		const CameraModel::Rect& pic,
		DormantScoutCandidate* outCands,
		uint32_t cap,
		uint32_t& outCandCount,
		uint32_t& outBallCandCount,
		uint32_t& outStrongBallCount,
		uint32_t& outSuppressedHotspot,
		float& outMaxPeakSnr) const
	{
		outCandCount = 0u;
		outBallCandCount = 0u;
		outStrongBallCount = 0u;
		outSuppressedHotspot = 0u;
		outMaxPeakSnr = 0.0f;
		if (!outCands || cap == 0u || stageA.blobCount == 0u)
			return;

		struct RankedCand
		{
			DormantScoutCandidate cand;
			float intSnr = 0.0f;
		};
		RankedCand ranked[kMaxBlobs];
		uint32_t rankedCount = 0u;

		for (uint32_t i = 0u; i < stageA.blobCount; ++i)
		{
			const BlobCandidate& b = stageA.blobs[i];
			if (cfg.enableHotspotAutoMask && trajectory_.IsPointHotspotSuppressed(b.cx, b.cy, pic))
			{
				++outSuppressedHotspot;
				continue;
			}
			if (b.overlapsOverlay || b.overlapsWater)
				continue;
			// Separate open-air / P8-split balls from moving-player residual fragments attached to large P8 Object regions.
			if (b.nearLargeObject && !b.recoveredFromP8Split)
				continue;
			// Count moderately blurred open-air bright blobs (>= 0.5 * kLargeBallMinCircularity = 0.25, excluding thin
			// limb sticks < 0.25) toward the bright clutter-storm count so motion-blurred confetti storms cannot disguise
			// themselves as 1-2 isolated balls while only compact (>= kLargeBallMinCircularity) balls can trigger wake.
			// A strong streak (a motion-blurred fast ball) is a ball candidate and counts in BOTH tallies, so a confetti / spark storm of
			// streaks still meets the strong-ball storm ceiling and stays asleep.
			if (!IsBallLike(b))
			{
				if ((b.circularity >= static_cast<float>(0.5 * kLargeBallMinCircularity) || StreakIsMotionBlur(b)) &&
					EffectiveMotionBlurSnr(b) >= static_cast<float>(kIsolatedWakeSigma))
					++outStrongBallCount;
				continue;
			}

			++outBallCandCount;
			if (EffectiveMotionBlurSnr(b) >= static_cast<float>(kIsolatedWakeSigma))
				++outStrongBallCount;
			if (b.peakSnr > outMaxPeakSnr)
				outMaxPeakSnr = b.peakSnr;

			if (rankedCount < kMaxBlobs)
			{
				RankedCand& rc = ranked[rankedCount++];
				rc.cand.cx = b.cx;
				rc.cand.cy = b.cy;
				rc.cand.radiusPx = b.radiusPx;
				rc.cand.peakSnr = b.peakSnr;
				rc.cand.speedPx = 0.0f;
				rc.cand.resVx = 0.0f;
				rc.cand.resVy = 0.0f;
				rc.cand.polarity = b.polarity;
				rc.cand.fromP7 = false;
				rc.intSnr = b.intSnr;
			}
		}

		// Rank ball-like candidates by descending peakSnr (small high-contrast balls first, never starved by larger blobs).
		std::sort(ranked, ranked + rankedCount, [](const RankedCand& a, const RankedCand& b) {
			if (a.cand.peakSnr != b.cand.peakSnr)
				return a.cand.peakSnr > b.cand.peakSnr;
			if (a.intSnr != b.intSnr)
				return a.intSnr > b.intSnr;
			if (a.cand.cy != b.cand.cy)
				return a.cand.cy < b.cand.cy;
			return a.cand.cx < b.cand.cx;
		});

		const uint32_t keep = std::min<uint32_t>(rankedCount, cap);
		for (uint32_t i = 0u; i < keep; ++i)
			outCands[i] = ranked[i].cand;
		outCandCount = keep;
	}

	bool FastObjectTracker::ShouldWakeFromP7Scout(
		const Config& cfg,
		uint64_t frameIndex,
		double timestampSec,
		const ResidualInput& in,
		double dtSec,
		const DormantScoutCandidate* p7Clusters,
		uint32_t p7Count,
		uint32_t p7TotalFound) const
	{
		if (p7Count == 0u || p7TotalFound == 0u)
			return false;
		// Clutter-storm ceiling (kMaxBlobs = 32): dense chaotic pan/rain outlier storms stay asleep.
		if (p7TotalFound > kMaxBlobs)
			return false;
		const bool busyScene = (p7TotalFound > 4u);
		return HasConsistentDormantDisplacement(cfg, frameIndex, timestampSec, in, dtSec, p7Clusters, p7Count, busyScene);
	}

	bool FastObjectTracker::ShouldWakeFromBlobCandidates(
		const Config& cfg,
		uint64_t frameIndex,
		double timestampSec,
		const ResidualInput& in,
		double dtSec,
		const DormantScoutCandidate* cands,
		uint32_t candCount,
		uint32_t ballCandCount,
		uint32_t strongBallCount,
		float maxPeakSnr) const
	{
		if (candCount == 0u || ballCandCount == 0u)
			return false;
		// Dense bright clutter-storm guard (Config::stormCeiling, default 4 = half of kMaxDormantScoutClusters,
		// strong compact open-air blobs simultaneously):
		// chaotic crowd-pan / confetti / sparks stay asleep rather than waking on random coincidences, while busy sports
		// scenes (20+ filtered player/limb fragments + 1..4 real compact balls) wake cleanly.
		if (strongBallCount > StormCeilingFor(cfg))
		{
			++stormWakeSuppressed_;
			return false;
		}
		// (a) Isolated strong ball candidate (1-2 strong >= 6-sigma compact ball candidates within scout capacity).
		const bool isolatedStrong = (strongBallCount >= 1u && strongBallCount <= 2u &&
			ballCandCount <= kMaxDormantScoutClusters &&
			maxPeakSnr >= static_cast<float>(kIsolatedWakeSigma));
		if (isolatedStrong)
			return true;
		// (b) 2-frame consistent moving ball: sparse scenes (<= 4 ball-like candidates) allow weak >= 4-sigma movers;
		//     busy scenes (5..kMaxBlobs ball-like candidates) require strong >= 6-sigma + conserved polarity.
		if (ballCandCount > kMaxBlobs)
			return false;
		const bool busyScene = (ballCandCount > 4u);
		return HasConsistentDormantDisplacement(cfg, frameIndex, timestampSec, in, dtSec, cands, candCount, busyScene);
	}

	bool FastObjectTracker::RunDormantQ4LumaHeartbeat(
		const Config& cfg,
		const ResidualInput& in,
		ResidualOutput& outStageA,
		DormantScoutCandidate* outClusters,
		uint32_t& outClusterCount,
		uint32_t clusterCap,
		uint32_t* outBallCandCount,
		uint32_t* outStrongBallCount,
		float* outMaxPeakSnr)
	{
		outStageA.Clear();
		outClusterCount = 0u;
		if (outBallCandCount) *outBallCandCount = 0u;
		if (outStrongBallCount) *outStrongBallCount = 0u;
		if (outMaxPeakSnr) *outMaxPeakSnr = 0.0f;
		if (!in.lumaPrev || !in.lumaCur || !in.lumaNext || in.width <= 0 || in.height <= 0 || !(in.sourceScale > 0.0f))
			return false;

		Config q4Cfg = cfg;
		q4Cfg.enableChromaResidual = false; // Strictly luma-only in Dormant

		ResidualInput q4In = in;
		q4In.cbPrev = q4In.cbCur = q4In.cbNext = nullptr;
		q4In.crPrev = q4In.crCur = q4In.crNext = nullptr;
		q4In.chromaWidth = q4In.chromaHeight = 0;
		q4In.edgeMagMap = nullptr;

		// Build compact quarter-res Q4 luma plane (scale = 4.0) whenever input is finer than Q4 and yields >= 1 cell (4x4).
		constexpr float kQuarterResScale = 4.0f;
		const int minInputForQ4Cell = 2 * kCellSizeHalfPx;
		if (in.sourceScale < kQuarterResScale && in.width >= minInputForQ4Cell && in.height >= minInputForQ4Cell)
		{
			const int q4W = in.width / 2;
			const int q4H = in.height / 2;
			const size_t q4N = static_cast<size_t>(q4W) * static_cast<size_t>(q4H);
			q4Prev_.resize(q4N);
			q4Cur_.resize(q4N);
			q4Next_.resize(q4N);

			auto reducePlane2x = [](const float* src, int sw, int dw, int dh, std::vector<float>& dst)
			{
				for (int y = 0; y < dh; ++y)
				{
					const size_t r0 = static_cast<size_t>(y * 2) * static_cast<size_t>(sw);
					const size_t r1 = static_cast<size_t>(y * 2 + 1) * static_cast<size_t>(sw);
					const size_t dr = static_cast<size_t>(y) * static_cast<size_t>(dw);
					for (int x = 0; x < dw; ++x)
					{
						const size_t sx = static_cast<size_t>(x * 2);
						dst[dr + static_cast<size_t>(x)] = (src[r0 + sx] + src[r0 + sx + 1u] + src[r1 + sx] + src[r1 + sx + 1u]) / 4.0f;
					}
				}
			};
			reducePlane2x(in.lumaPrev, in.width, q4W, q4H, q4Prev_);
			reducePlane2x(in.lumaCur, in.width, q4W, q4H, q4Cur_);
			reducePlane2x(in.lumaNext, in.width, q4W, q4H, q4Next_);

			q4In.lumaPrev = q4Prev_.data();
			q4In.lumaCur = q4Cur_.data();
			q4In.lumaNext = q4Next_.data();
			q4In.width = q4W;
			q4In.height = q4H;
			q4In.sourceScale = in.sourceScale * 2.0f;
			// Exact variance reduction of averaging 4 independent samples: Var_Q4 = Var_in / 4 => sigma_Q4 = sigma_in / 2.
			if (in.uniformGrainSigma >= 0.0)
				q4In.uniformGrainSigma = in.uniformGrainSigma * 0.5;
			if (in.grainVarMap && in.grainGridW > 0 && in.grainGridH > 0)
			{
				const size_t gn = static_cast<size_t>(in.grainGridW) * static_cast<size_t>(in.grainGridH);
				q4GrainVar_.resize(gn);
				for (size_t i = 0; i < gn; ++i)
					q4GrainVar_[i] = in.grainVarMap[i] / 4.0f;
				q4In.grainVarMap = q4GrainVar_.data();
			}
		}

		const bool ok = DetectFastObjectBlobs(q4Cfg, q4In, q4Ws_, outStageA);
		if (!ok || outStageA.clutterOverflow)
			return ok;

		CameraModel::Rect pic = q4In.picture;
		if (pic.Empty())
		{
			pic.left = 0;
			pic.top = 0;
			pic.right = static_cast<int>(std::lround(static_cast<double>(q4In.width) * static_cast<double>(q4In.sourceScale)));
			pic.bottom = static_cast<int>(std::lround(static_cast<double>(q4In.height) * static_cast<double>(q4In.sourceScale)));
		}

		uint32_t ballCandCount = 0u;
		uint32_t strongBallCount = 0u;
		uint32_t suppressedHotspot = 0u;
		float maxPeakSnr = 0.0f;
		SelectDormantBlobCandidates(cfg, outStageA, pic, outClusters, clusterCap,
			outClusterCount, ballCandCount, strongBallCount, suppressedHotspot, maxPeakSnr);

		// Tiny P2-invisible 2-4 px puck / distant golf ball wake check: a 3 px puck fits inside 1 single Q4 sample
		// (4x4 src px) and may have area == 1 < EffectiveMinBlobAreaSamples(2). Inspect active Q4 cells for an
		// isolated >= kIsolatedWakeSigma (6 sigma) non-hotspot single-sample peak!
		if (outClusterCount == 0u && outStageA.activeCells > 0u && outStageA.activeCells <= 4u &&
			!q4Ws_.activeCellIndices.empty())
		{
			const int cellW = (q4In.width + kCellSizeHalfPx - 1) / kCellSizeHalfPx;
			const float q4Scale = q4In.sourceScale;
			uint32_t peakCount = 0u;
			float bestSnr = 0.0f;
			float bestCx = 0.0f, bestCy = 0.0f;
			int8_t bestPolarity = 0;
			for (uint32_t cidx : q4Ws_.activeCellIndices)
			{
				const int cy = static_cast<int>(cidx) / cellW;
				const int cx = static_cast<int>(cidx) % cellW;
				const int y0 = cy * kCellSizeHalfPx;
				const int y1 = std::min(y0 + kCellSizeHalfPx, q4In.height);
				const int x0 = cx * kCellSizeHalfPx;
				const int x1 = std::min(x0 + kCellSizeHalfPx, q4In.width);
				for (int hy = y0; hy < y1; ++hy)
				{
					for (int hx = x0; hx < x1; ++hx)
					{
						const size_t idx = static_cast<size_t>(hy) * static_cast<size_t>(q4In.width) + static_cast<size_t>(hx);
						if (idx < q4Ws_.sampleMask.size())
						{
							const uint8_t sm = q4Ws_.sampleMask[idx];
							if ((sm & 1u) == 0u || (sm & 0x38u) != 0u)
								continue;
						}
						const float zVal = q4Ws_.zMapY[idx];
						const float absZ = std::fabs(zVal);
						if (absZ < static_cast<float>(kIsolatedWakeSigma))
							continue;
						const float sx = (static_cast<float>(hx) + 0.5f) * q4Scale;
						const float sy = (static_cast<float>(hy) + 0.5f) * q4Scale;
						bool insideEmittedBlob = false;
						for (uint32_t b = 0u; b < outStageA.blobCount; ++b)
						{
							const CameraModel::Rect& mb = outStageA.blobs[b].maskBox;
							if (!mb.Empty() &&
								sx >= static_cast<float>(mb.left) && sx < static_cast<float>(mb.right) &&
								sy >= static_cast<float>(mb.top) && sy < static_cast<float>(mb.bottom))
							{
								insideEmittedBlob = true;
								break;
							}
						}
						if (insideEmittedBlob)
							continue;
						if (cfg.enableHotspotAutoMask && trajectory_.IsPointHotspotSuppressed(sx, sy, pic))
							continue;
						++peakCount;
						if (absZ > bestSnr)
						{
							bestSnr = absZ;
							bestCx = sx;
							bestCy = sy;
							bestPolarity = (zVal >= 0.0f) ? static_cast<int8_t>(1) : static_cast<int8_t>(-1);
						}
					}
				}
			}
			if (peakCount >= 1u && peakCount <= 4u && bestSnr >= static_cast<float>(kIsolatedWakeSigma) && outClusterCount < clusterCap)
			{
				DormantScoutCandidate& c = outClusters[outClusterCount++];
				c.cx = bestCx;
				c.cy = bestCy;
				c.radiusPx = 0.5f * q4Scale;
				c.peakSnr = bestSnr;
				c.speedPx = 0.0f;
				c.resVx = 0.0f;
				c.resVy = 0.0f;
				c.polarity = bestPolarity;
				c.fromP7 = false;
				ballCandCount = 1u;
				strongBallCount = 1u;
				maxPeakSnr = bestSnr;
			}
		}
		if (outBallCandCount) *outBallCandCount = ballCandCount;
		if (outStrongBallCount) *outStrongBallCount = strongBallCount;
		if (outMaxPeakSnr) *outMaxPeakSnr = maxPeakSnr;
		return true;
	}

	GpuDispatchAction FastObjectTracker::ConfigureGpuInput(
		const Config& cfg,
		const TrackerFrameInput& in,
		GpuResidualInput& gpuIn,
		GpuDispatchPlan& outPlan) const
	{
		outPlan = GpuDispatchPlan{};
		gpuIn.activeTiles = nullptr;
		gpuIn.activeTileCount = 0u;
		gpuIn.totalRequestedTiles = 0u;

		if (CheckFastOffGate(cfg, nullptr))
		{
			outPlan.action = GpuDispatchAction::SkipOff;
			return outPlan.action;
		}

		if (in.residual.sceneDiscontinuity || !in.pairVectorsValid ||
			(hasResyncGeneration_ && in.resyncGeneration != lastResyncGeneration_) ||
			(hasLastPushedFrame_ && in.frameIndex <= lastPushedFrame_))
		{
			gpuIn.dormantCoarseMode = false;
			gpuIn.forceLumaOnly = false;
			outPlan.action = GpuDispatchAction::ActiveFullFrame;
			return outPlan.action;
		}

		const uint32_t idleFrames = DormantIdleFramesFor(cfg, in.dtFromPrevSec);
		const bool budgetDormant = (budgetTier_ == SchedulerMode::Dormant);
		const bool hasLockedTracks = trajectory_.HasConfirmedOrCoastingTracks();
		const bool wantDormant = budgetDormant ||
			(cfg.enableDormantScheduler && currentMode_ == SchedulerMode::Dormant && !hasLockedTracks) ||
			(cfg.enableDormantScheduler && idleFrames > 0u && quietFrames_ >= idleFrames && !hasLockedTracks);

		if (wantDormant)
		{
			const bool skipAllowed = budgetDormant || cfg.dormantSkipAlternateFrames;
			// H4-A: PrePush skips every odd dormantTick_ under budget/alternate-frame shedding -> avoid wasted GPU dispatch!
			if (skipAllowed && ((dormantTick_ & 1u) != 0u))
			{
				gpuIn.dormantCoarseMode = true;
				gpuIn.forceLumaOnly = true;
				outPlan.dormantQ4Heartbeat = false;
				outPlan.action = GpuDispatchAction::ScoutP7OnlyNoGpu;
				return outPlan.action;
			}

			const bool hasP7 = cfg.enableDormantP7Scout &&
				in.residual.p7BlockResX != nullptr && in.residual.p7BlockResY != nullptr &&
				in.residual.p7GridW > 0 && in.residual.p7GridH > 0;
			bool p7WakeNow = false;
			if (hasP7)
			{
				DormantScoutCandidate p7Scouts[kMaxDormantScoutClusters];
				uint32_t p7TotalFound = 0u;
				const uint32_t p7Count = ScoutP7OutlierClusters(cfg, in.residual, p7Scouts, kMaxDormantScoutClusters, &p7TotalFound);
				p7WakeNow = ShouldWakeFromP7Scout(cfg, in.frameIndex, in.timestampSec, in.residual, in.dtFromPrevSec,
					p7Scouts, p7Count, p7TotalFound);
				outPlan.dormantP7ScoutUsed = true;
			}
			if (!p7WakeNow)
			{
				gpuIn.dormantCoarseMode = true;
				gpuIn.forceLumaOnly = true; // Strictly luma-only in Dormant!
				if (hasP7)
				{
					const uint32_t hbFrames = DormantHeartbeatFramesFor(cfg, in.dtFromPrevSec);
					// Match PushFrame's post-PrePush tick parity (PrePush increments dormantTick_ before PushFrame when skipAllowed)
					// so even hbFrames (24p/25p/30p/50p/120p) never deadlock against alternate-frame skipping!
					const uint32_t effTick = skipAllowed ? (dormantTick_ + 1u) : dormantTick_;
					const bool isHeartbeat = (hbFrames > 0u) && (((effTick + 1u) % hbFrames) == 0u);
					outPlan.dormantQ4Heartbeat = isHeartbeat;
					outPlan.action = isHeartbeat ? GpuDispatchAction::DormantQ4Luma : GpuDispatchAction::ScoutP7OnlyNoGpu;
					return outPlan.action;
				}
				outPlan.dormantQ4Heartbeat = false;
				outPlan.action = GpuDispatchAction::DormantQ4Luma;
				return outPlan.action;
			}
		}

		// Active tier: enable 4:2:0 / 1:1 chroma inside compact 64x64 active tiles!
		gpuIn.dormantCoarseMode = false;
		gpuIn.forceLumaOnly = false;

		if (!cfg.enableTileOnlyActiveGpu || gpuIn.width <= 0 || gpuIn.height <= 0 || !(gpuIn.sourceScale > 0.0f))
		{
			outPlan.action = GpuDispatchAction::ActiveFullFrame;
			return outPlan.action;
		}

		const uint32_t effCap = std::max<uint32_t>(1u, std::min<uint32_t>(cfg.activeTileCap, kMaxActiveTilesHardCap));   // VPV-FALLBACK none: config clamp; dropped tiles are counted (tilesDroppedCap, FallbackTileCap)
		outPlan.tileCap = effCap;
		gpuIn.activeTileCap = effCap;

		CameraModel::Rect pic = in.residual.picture;
		if (pic.Empty())
		{
			pic.left = 0;
			pic.top = 0;
			pic.right = static_cast<int>(std::lround(static_cast<double>(gpuIn.width) * static_cast<double>(gpuIn.sourceScale)));
			pic.bottom = static_cast<int>(std::lround(static_cast<double>(gpuIn.height) * static_cast<double>(gpuIn.sourceScale)));
		}

		const float invScale = 1.0f / gpuIn.sourceScale;
		tilePlanScratch_.clear();

		auto addRegionTiles = [&](float cxSrc, float cySrc, float padSrc, uint32_t priority, bool wantChroma)
		{
			if (!CameraModel::IsFiniteBits(cxSrc) || !CameraModel::IsFiniteBits(cySrc) ||
				!CameraModel::IsFiniteBits(padSrc) || !(padSrc >= 0.0f))
			{
				return;
			}
			const float xMinW = (cxSrc - padSrc) * invScale;
			const float xMaxW = (cxSrc + padSrc) * invScale;
			const float yMinW = (cySrc - padSrc) * invScale;
			const float yMaxW = (cySrc + padSrc) * invScale;
			const float maxW = static_cast<float>(gpuIn.width - 1);
			const float maxH = static_cast<float>(gpuIn.height - 1);
			if (!CameraModel::IsFiniteBits(xMinW) || !CameraModel::IsFiniteBits(xMaxW) ||
				!CameraModel::IsFiniteBits(yMinW) || !CameraModel::IsFiniteBits(yMaxW) ||
				!(xMaxW >= 0.0f && yMaxW >= 0.0f &&
				  xMinW < static_cast<float>(gpuIn.width) && yMinW < static_cast<float>(gpuIn.height)))
			{
				return;
			}
			const int cx0 = static_cast<int>(std::floor(std::fmin(std::fmax(xMinW, 0.0f), maxW)));
			const int cx1 = static_cast<int>(std::floor(std::fmin(std::fmax(xMaxW, 0.0f), maxW)));
			const int cy0 = static_cast<int>(std::floor(std::fmin(std::fmax(yMinW, 0.0f), maxH)));
			const int cy1 = static_cast<int>(std::floor(std::fmin(std::fmax(yMaxW, 0.0f), maxH)));
			const int tx0 = cx0 / kActiveTileSamples;
			const int tx1 = cx1 / kActiveTileSamples;
			const int ty0 = cy0 / kActiveTileSamples;
			const int ty1 = cy1 / kActiveTileSamples;
			for (int ty = ty0; ty <= ty1; ++ty)
			{
				for (int tx = tx0; tx <= tx1; ++tx)
				{
					const uint32_t ox = static_cast<uint32_t>(tx * kActiveTileSamples);
					const uint32_t oy = static_cast<uint32_t>(ty * kActiveTileSamples);
					bool merged = false;
					for (GpuActiveTile& ex : tilePlanScratch_)
					{
						if (ex.originX == ox && ex.originY == oy)
						{
							if (priority < ex.priority)
								ex.priority = priority;
							if (cfg.enableChromaResidual && wantChroma)
								ex.flags |= 1u;
							merged = true;
							break;
						}
					}
					if (!merged)
					{
						GpuActiveTile t;
						t.originX = ox;
						t.originY = oy;
						t.flags = (cfg.enableChromaResidual && wantChroma) ? 1u : 0u;
						t.priority = priority;
						tilePlanScratch_.push_back(t);
					}
				}
			}
		};

		// Priority 0 (confirmed/coasting locked balls FIRST) & Priority 1 (tentative 2-pt tracks):
		// When the async GPU frontier submits lagSteps > 1 ahead of workerTracker_'s last pushed frame,
		// extrapolate the kinematic hint across lagSteps frames so ActiveTileOnly keeps fast balls centered.
		const uint64_t lagSteps = (hasLastPushedFrame_ && in.frameIndex > lastPushedFrame_)
			? std::min<uint64_t>(in.frameIndex - lastPushedFrame_, static_cast<uint64_t>(FastObjectGpu::kStagingRingSlots + 1))
			: 1u;
		CameraModel::Params hintCam = in.residual.camPrevToCur;
		if (in.residual.camPrevUsable && lagSteps > 1u)
		{
			for (uint64_t step = 1u; step < lagSteps; ++step)
			{
				bool compOk = false;
				const CameraModel::Params nextCam = ComposeHomography(hintCam, in.residual.camPrevToCur, &compOk);
				if (!compOk)
					break;
				hintCam = nextCam;
			}
		}
		TrajectoryTracker::PredictedTileHint hints[kMaxTracksHardCap];
		const uint32_t hintCount = trajectory_.CollectPredictedHints(
			hintCam, in.residual.camPrevUsable, in.dtFromPrevSec, pic, hints, kMaxTracksHardCap,
			static_cast<uint32_t>(lagSteps));
		for (uint32_t i = 0u; i < hintCount; ++i)
			addRegionTiles(hints[i].cx, hints[i].cy, hints[i].padPx, hints[i].priority, hints[i].wantChroma);

		// Priority 2: top compact non-hotspot P7 outlier scout clusters + fresh (<= 1 frame old) Dormant wake candidates.
		const float cellHaloSrc = static_cast<float>(kCellSizeHalfPx) * gpuIn.sourceScale;
		const float p7HalfBlkSrc = (in.residual.p7BlockSrcPx > 0.0)
			? static_cast<float>(0.5 * in.residual.p7BlockSrcPx)
			: cellHaloSrc;
		DormantScoutCandidate p7Scouts[kMaxDormantScoutClusters];
		const uint32_t p7Count = ScoutP7OutlierClusters(cfg, in.residual, p7Scouts, kMaxDormantScoutClusters);
		for (uint32_t i = 0u; i < p7Count; ++i)
		{
			const float padSrc = std::fmax(2.0f * p7Scouts[i].radiusPx + 2.0f * cellHaloSrc, p7HalfBlkSrc + cellHaloSrc);
			addRegionTiles(p7Scouts[i].cx, p7Scouts[i].cy, padSrc, 2u, true);
		}
		if (hasDormantScoutPrev_ && in.frameIndex <= dormantScoutPrevFrame_ + 1u)
		{
			for (uint32_t i = 0u; i < dormantScoutPrevCount_; ++i)
			{
				const float padSrc = std::fmax(2.0f * dormantScoutPrev_[i].radiusPx + 2.0f * cellHaloSrc, p7HalfBlkSrc + cellHaloSrc);
				addRegionTiles(dormantScoutPrev_[i].cx, dormantScoutPrev_[i].cy, padSrc, 2u, true);
			}
		}

		if (tilePlanScratch_.empty())
		{
			outPlan.action = GpuDispatchAction::ActiveFullFrame;
			return outPlan.action;
		}

		// Guarantee locked tracks (priority 0) ALWAYS occupy the front of the tile buffer before capping!
		std::stable_sort(tilePlanScratch_.begin(), tilePlanScratch_.end(), [](const GpuActiveTile& a, const GpuActiveTile& b) {
			return a.priority < b.priority;
		});

		const uint32_t totalReq = static_cast<uint32_t>(tilePlanScratch_.size());
		const uint32_t keep = std::min<uint32_t>(totalReq, effCap);
		for (uint32_t i = 0u; i < keep; ++i)
			outPlan.tiles[i] = tilePlanScratch_[i];
		outPlan.tileCount = keep;
		outPlan.totalRequestedTiles = totalReq;
		outPlan.tilesDroppedCap = (totalReq > keep) ? (totalReq - keep) : 0u;
		outPlan.activeTilesCapped = (outPlan.tilesDroppedCap > 0u);
		outPlan.action = GpuDispatchAction::ActiveTileOnly;

		gpuIn.activeTiles = outPlan.tiles;
		gpuIn.activeTileCount = outPlan.tileCount;
		gpuIn.activeTileCap = effCap;
		gpuIn.totalRequestedTiles = totalReq;
		return outPlan.action;
	}

	bool FastObjectTracker::StepDormantP7ScoutNoGpu(const Config& cfg, const TrackerFrameInput& in)
	{
		SchedulerMode activeTier = SchedulerMode::ActiveT1;
		bool wasDormant = false;
		const int pre = PrePush(cfg, in, activeTier, wasDormant, nullptr);
		if (pre != 1)
			return pre == 2;

		const ResidualInput& effResidual = in.residual;
		const bool sharedUnusable = !(effResidual.camPrevUsable && effResidual.camNextUsable);
		const bool sharedNoise = effResidual.grainVarMap != nullptr || effResidual.uniformGrainSigma >= 0.0;
		if (sharedUnusable || (!sharedNoise && !cfg.evaluationNoiseStandIn))
		{
			uint32_t reason = AbstainReason::None;
			if (sharedUnusable) reason |= AbstainReason::NoUsableCamera;
			if (!sharedNoise && !cfg.evaluationNoiseStandIn) reason |= AbstainReason::NoSharedNoise;
			RecordAbstain(in, reason, currentMode_);
			NotePushed(in.frameIndex);
			prevFrameWasOverflow_ = false;
			return false;
		}

		AdvanceDormantScoutCam(in.frameIndex, effResidual);
		DormantScoutCandidate p7Clusters[kMaxDormantScoutClusters];
		const uint32_t p7Count = ScoutP7OutlierClusters(cfg, effResidual, p7Clusters, kMaxDormantScoutClusters);
		if (p7Count > 0u)
			StoreDormantScoutPrev(in.frameIndex, in.timestampSec, p7Clusters, p7Count);
		else if (hasDormantScoutPrev_ && in.frameIndex > dormantScoutPrevFrame_ + kDormantHeartbeatMaxFrames)
			ClearDormantScoutPrev();

		const bool skipAllowed = (budgetTier_ == SchedulerMode::Dormant) || cfg.dormantSkipAlternateFrames;
		if (!skipAllowed)
			++dormantTick_;
		++quietFrames_;
		currentMode_ = SchedulerMode::Dormant;

		StageADiagRecord rec;
		rec.frameIndex = in.frameIndex;
		rec.abstainReason = effResidual.causalTwoBack ? AbstainReason::CausalNoLookAhead : AbstainReason::None;
		rec.dormantP7ScoutUsed = true;
		rec.dormantQ4Heartbeat = false;
		rec.sharedCameraUnusable = false;
		rec.usedNoiseStandIn = !sharedNoise && cfg.evaluationNoiseStandIn;
		rec.mode = SchedulerMode::Dormant;
		rec.valid = true;
		RecordStageADiag(rec);

		FrameObservation quietObs;
		quietObs.frameIndex = in.frameIndex;
		quietObs.timestampSec = in.timestampSec;
		quietObs.dtFromPrevSec = in.dtFromPrevSec;
		quietObs.camPrevToCur = effResidual.camPrevToCur;
		quietObs.camPrevUsable = effResidual.camPrevUsable;
		quietObs.camSigmaPx = effResidual.camSigmaPx;
		quietObs.picture = effResidual.picture;
		if (quietObs.picture.Empty() && effResidual.width > 0 && effResidual.height > 0 && effResidual.sourceScale > 0.0f)
		{
			quietObs.picture.left = 0;
			quietObs.picture.top = 0;
			quietObs.picture.right = static_cast<int>(std::lround(static_cast<double>(effResidual.width) * static_cast<double>(effResidual.sourceScale)));
			quietObs.picture.bottom = static_cast<int>(std::lround(static_cast<double>(effResidual.height) * static_cast<double>(effResidual.sourceScale)));
		}
		quietObs.blobCount = 0;
		quietObs.causalMode = effResidual.causalTwoBack;
		quietObs.cameraBridgeOnly = false;
		quietObs.valid = true;
		prevFrameWasOverflow_ = false;
		trajectory_.PushFrame(cfg, quietObs);
		NotePushed(in.frameIndex);
		return true;
	}

	bool FastObjectTracker::CheckFastOffGate(const Config& cfg, FastObjectTrackSet* outTrackSet) const
	{
		if (cfg.originalPathway)
		{
			if (outTrackSet)
				outTrackSet->Clear(SchedulerMode::Off, AbstainReason::OriginalPathway);
			return true;
		}
		if (!cfg.enabled)
		{
			if (outTrackSet)
				outTrackSet->Clear(SchedulerMode::Off, AbstainReason::Disabled);
			return true;
		}
		if (budgetTier_ == SchedulerMode::Off || budgetTier_ == SchedulerMode::ShedBudget)
		{
			if (outTrackSet)
				outTrackSet->Clear(SchedulerMode::ShedBudget, AbstainReason::BudgetShed);
			return true;
		}
		return false;
	}

	int FastObjectTracker::PrePush(const Config& cfg, const TrackerFrameInput& in, SchedulerMode& activeTier, bool& outWasDormant, ResidualOutput* outStageA, bool forceWake)
	{
		outWasDormant = false;
		if (outStageA)
			outStageA->Clear();

		if (CheckFastOffGate(cfg, nullptr))
		{
			currentMode_ = (budgetTier_ == SchedulerMode::ShedBudget) ? SchedulerMode::ShedBudget : SchedulerMode::Off;
			return 0;
		}

		// Transition immediately out of Off once enabled & within budget (so Frame-0 ClutterOverflow reports accurately).
		activeTier = (budgetTier_ == SchedulerMode::Dormant)
			? SchedulerMode::Dormant
			: ((budgetTier_ == SchedulerMode::ActiveT2) ? SchedulerMode::ActiveT2 : SchedulerMode::ActiveT1);
		if (currentMode_ == SchedulerMode::Off || currentMode_ == SchedulerMode::ShedBudget)
			currentMode_ = activeTier;

		// Instant reset on U10 resync generation change or P4 cut/flash discontinuity.
		if (hasResyncGeneration_ && in.resyncGeneration != lastResyncGeneration_)
			ResetScene();
		lastResyncGeneration_ = in.resyncGeneration;
		hasResyncGeneration_ = true;

		if (in.residual.sceneDiscontinuity)
		{
			ResetScene();
			currentMode_ = activeTier;
			RecordAbstain(in, AbstainReason::SceneDiscontinuity, currentMode_);
			NotePushed(in.frameIndex);
			if (outStageA)
				outStageA->abstainReason = AbstainReason::SceneDiscontinuity;
			return 0;
		}

		// Audit M1 (vp-vector-validity): the per-pair vectors-valid state. An invalid pair (drop, drift correction, renderer
		// reset) breaks every chain through it: reset and abstain, whatever dt says.
		if (!in.pairVectorsValid)
		{
			ResetScene();
			currentMode_ = activeTier;
			RecordAbstain(in, AbstainReason::VectorsInvalid, currentMode_);
			NotePushed(in.frameIndex);
			if (outStageA)
				outStageA->abstainReason = AbstainReason::VectorsInvalid;
			return 0;
		}

		// Audit M1: an explicit cadence repeat carries nothing new. It enters the ring as a zero-duration step with an identity
		// camera (so the homography chain and the timeline continue), runs no Stage A and resolves to RepeatFrame.
		if (in.repeatOfPrevious && hasLastPushedFrame_)
		{
			StageADiagRecord rec;
			rec.frameIndex = in.frameIndex;
			rec.abstainReason = AbstainReason::RepeatFrame;
			rec.repeatFrame = true;
			rec.mode = currentMode_;
			rec.valid = true;
			RecordStageADiag(rec);

			FrameObservation repObs;
			repObs.frameIndex = in.frameIndex;
			repObs.timestampSec = in.timestampSec;
			repObs.dtFromPrevSec = 0.0;   // the trajectory's repeat path: no association, no kinematic step
			repObs.camPrevToCur = IdentityHomography();
			repObs.camPrevUsable = true;
			repObs.picture = in.residual.picture;
			if (repObs.picture.Empty() && in.residual.width > 0 && in.residual.height > 0 && in.residual.sourceScale > 0.0f)
			{
				repObs.picture.left = 0;
				repObs.picture.top = 0;
				repObs.picture.right = static_cast<int>(std::lround(static_cast<double>(in.residual.width) * static_cast<double>(in.residual.sourceScale)));
				repObs.picture.bottom = static_cast<int>(std::lround(static_cast<double>(in.residual.height) * static_cast<double>(in.residual.sourceScale)));
			}
			repObs.valid = true;
			trajectory_.PushFrame(cfg, repObs);
			NotePushed(in.frameIndex);
			if (outStageA)
				outStageA->abstainReason = AbstainReason::RepeatFrame;
			return 2;
		}

		// Audit M4 (vp-general-not-fixed): after the first frame every pair needs its measured duration; none -> abstain
		// (and restart the chain), never an assumed rate.
		if (hasLastPushedFrame_ && (!std::isfinite(in.dtFromPrevSec) || !(in.dtFromPrevSec > 0.0) || !std::isfinite(in.timestampSec)))
		{
			ResetScene();
			currentMode_ = activeTier;
			RecordAbstain(in, AbstainReason::UnknownPairDuration, currentMode_);
			NotePushed(in.frameIndex);
			if (outStageA)
				outStageA->abstainReason = AbstainReason::UnknownPairDuration;
			return 0;
		}

		// M9 clutter-proof Dormant / Active scheduler (spec C.4.1):
		// Drop to Dormant whenever 0 tracks are Valid/Confirmed/Coasting for dormantIdleSec (M4, from measured dt) —
		// stray clutter cells never reset the idle timer. Audit L3: alternate-frame full skips happen only under
		// budget-forced Dormant or explicit dormantSkipAlternateFrames.
		const uint32_t idleFrames = DormantIdleFramesFor(cfg, in.dtFromPrevSec);
		const bool budgetDormant = (budgetTier_ == SchedulerMode::Dormant);
		const bool hasLockedTracks = trajectory_.HasConfirmedOrCoastingTracks();
		const bool wantDormant = budgetDormant ||
			(cfg.enableDormantScheduler && currentMode_ == SchedulerMode::Dormant && !hasLockedTracks) ||
			(cfg.enableDormantScheduler && idleFrames > 0u && quietFrames_ >= idleFrames && !hasLockedTracks);
		outWasDormant = wantDormant;
		if (!wantDormant && currentMode_ == SchedulerMode::Dormant)
			currentMode_ = activeTier;
		if (wantDormant)
		{
			currentMode_ = SchedulerMode::Dormant;
			const bool skipAllowed = budgetDormant || cfg.dormantSkipAlternateFrames;
			const bool skipThisFrame = !forceWake && skipAllowed && ((dormantTick_++ & 1u) != 0u);
			if (skipThisFrame)
			{
				AdvanceDormantScoutCam(in.frameIndex, in.residual);
				++quietFrames_;
				StageADiagRecord rec;
				rec.frameIndex = in.frameIndex;
				rec.abstainReason = in.residual.causalTwoBack ? AbstainReason::CausalNoLookAhead : AbstainReason::None;
				rec.scanSkippedDormant = true;
				rec.mode = SchedulerMode::Dormant;
				rec.valid = true;
				RecordStageADiag(rec);

				// L3: a skipped frame is UNOBSERVED, not observed-empty: with a usable camera it enters the ring as a camera-only
				// bridge (homography chain kept, tracks coast in time, no miss is scored and no blobs are invented).
				FrameObservation skipObs;
				skipObs.frameIndex = in.frameIndex;
				skipObs.timestampSec = in.timestampSec;
				skipObs.dtFromPrevSec = in.dtFromPrevSec;
				skipObs.camPrevToCur = in.residual.camPrevToCur;
				skipObs.camPrevUsable = in.residual.camPrevUsable;
				skipObs.camSigmaPx = in.residual.camSigmaPx;
				skipObs.picture = in.residual.picture;
				if (skipObs.picture.Empty() && in.residual.width > 0 && in.residual.height > 0 && in.residual.sourceScale > 0.0f)
				{
					skipObs.picture.left = 0;
					skipObs.picture.top = 0;
					skipObs.picture.right = static_cast<int>(std::lround(static_cast<double>(in.residual.width) * static_cast<double>(in.residual.sourceScale)));
					skipObs.picture.bottom = static_cast<int>(std::lround(static_cast<double>(in.residual.height) * static_cast<double>(in.residual.sourceScale)));
				}
				skipObs.blobCount = 0;
				skipObs.causalMode = in.residual.causalTwoBack;
				skipObs.cameraBridgeOnly = in.residual.camPrevUsable;
				skipObs.valid = true;
				prevFrameWasOverflow_ = false;
				trajectory_.PushFrame(cfg, skipObs);
				NotePushed(in.frameIndex);
				return 2;
			}
		}
		return 1;
	}

	bool FastObjectTracker::PushFrame(const Config& cfg, const TrackerFrameInput& in, ResidualOutput* outStageA)
	{
		SchedulerMode activeTier = SchedulerMode::ActiveT1;
		bool wasDormant = false;
		const int pre = PrePush(cfg, in, activeTier, wasDormant, outStageA);
		if (pre != 1)
			return pre == 2;

		// Audit H2: the camera is the shared product's. Unusable -> abstain visibly, unless the EVALUATION-ONLY stand-in is on
		// (default OFF), which fills the pair and flags it (usedCameraFallback / kCameraFallback2Dof / FormatStatus).
		ResidualInput effResidual = in.residual;
		if (!(effResidual.dtFromPrevSec > 0.0))
			effResidual.dtFromPrevSec = in.dtFromPrevSec;   // one measured duration for every stage
		const bool sharedUnusable = !(effResidual.camPrevUsable && effResidual.camNextUsable);
		bool usedCamFallback = false;
		bool camReady = !sharedUnusable;
		if (!camReady && cfg.evaluationCameraStandIn)
			camReady = ApplyFastPanCameraFallback(cfg, effResidual, residualWs_, &usedCamFallback);

		ResidualOutput stageA;
		bool stageAOk = false;
		bool dormantP7ScoutUsed = false;
		bool dormantQ4Heartbeat = false;
		bool wokeFromDormantByScout = false;
		const bool sharedNoise = effResidual.grainVarMap != nullptr || effResidual.uniformGrainSigma >= 0.0;
		if (!camReady)
		{
			stageA.abstainReason |= AbstainReason::NoUsableCamera;
		}
		else if (!sharedNoise && !cfg.evaluationNoiseStandIn)
		{
			stageA.abstainReason |= AbstainReason::NoSharedNoise;   // U1: the shared grain product only (no private MAD in production)
		}
		else if (wasDormant)
		{
			AdvanceDormantScoutCam(in.frameIndex, effResidual);
			const bool hasP7Scout = cfg.enableDormantP7Scout &&
				effResidual.p7BlockResX != nullptr && effResidual.p7BlockResY != nullptr &&
				effResidual.p7GridW > 0 && effResidual.p7GridH > 0;
			const bool skipAllowed = (budgetTier_ == SchedulerMode::Dormant) || cfg.dormantSkipAlternateFrames;

			if (hasP7Scout)
			{
				dormantP7ScoutUsed = true;
				DormantScoutCandidate p7Clusters[kMaxDormantScoutClusters];
				uint32_t p7TotalFound = 0u;
				const uint32_t p7Count = ScoutP7OutlierClusters(cfg, effResidual, p7Clusters, kMaxDormantScoutClusters, &p7TotalFound);
				// Evaluate BOTH P7 and Q4 against the PREVIOUS frame's dormantScoutPrev_ before updating history (H1).
				const bool p7Wake = ShouldWakeFromP7Scout(cfg, in.frameIndex, in.timestampSec, effResidual, in.dtFromPrevSec,
					p7Clusters, p7Count, p7TotalFound);

				if (p7Wake)
				{
					wokeFromDormantByScout = true;
					StoreDormantScoutPrev(in.frameIndex, in.timestampSec, p7Clusters, p7Count);
					// Wake immediately to Active and run full Stage A (including chroma if enabled) so frame t enters Stage B.
					stageAOk = DetectFastObjectBlobs(cfg, effResidual, residualWs_, stageA);
				}
				else
				{
					const uint32_t hbFrames = DormantHeartbeatFramesFor(cfg, in.dtFromPrevSec);
					const bool doQ4Heartbeat = (hbFrames > 0u) && (((dormantTick_ + 1u) % hbFrames) == 0u);
					if (!skipAllowed)
						++dormantTick_;

					if (doQ4Heartbeat)
					{
						dormantQ4Heartbeat = true;
						DormantScoutCandidate q4Clusters[kMaxDormantScoutClusters];
						uint32_t q4Count = 0u;
						uint32_t q4BallCount = 0u;
						uint32_t q4StrongCount = 0u;
						float q4MaxSnr = 0.0f;
						ResidualOutput q4StageA;
						const bool q4Ok = RunDormantQ4LumaHeartbeat(cfg, effResidual, q4StageA, q4Clusters, q4Count, kMaxDormantScoutClusters,
							&q4BallCount, &q4StrongCount, &q4MaxSnr);
						if (q4StageA.clutterOverflow)
						{
							if (p7Count > 0u)
								StoreDormantScoutPrev(in.frameIndex, in.timestampSec, p7Clusters, p7Count);
							else if (hasDormantScoutPrev_ && in.frameIndex > dormantScoutPrevFrame_ + kDormantHeartbeatMaxFrames)
								ClearDormantScoutPrev();
							stageA = q4StageA;
							stageAOk = false;
						}
						else if (q4Ok)
						{
							const bool q4Wake = ShouldWakeFromBlobCandidates(
								cfg, in.frameIndex, in.timestampSec, effResidual, in.dtFromPrevSec,
								q4Clusters, q4Count, q4BallCount, q4StrongCount, q4MaxSnr);

							// Update Dormant scout history ONCE after both P7 and Q4 consistency checks have completed.
							if (q4Count > 0u)
								StoreDormantScoutPrev(in.frameIndex, in.timestampSec, q4Clusters, q4Count);
							else if (p7Count > 0u)
								StoreDormantScoutPrev(in.frameIndex, in.timestampSec, p7Clusters, p7Count);
							else if (hasDormantScoutPrev_ && in.frameIndex > dormantScoutPrevFrame_ + kDormantHeartbeatMaxFrames)
								ClearDormantScoutPrev();

							if (q4Wake)
							{
								wokeFromDormantByScout = true;
								// Wake immediately and run full Active Stage A so tiny P2-invisible pucks enter Stage B cleanly.
								stageAOk = DetectFastObjectBlobs(cfg, effResidual, residualWs_, stageA);
							}
							else
							{
								stageA = q4StageA;
								stageAOk = true;
							}
						}
					}
					else
					{
						if (p7Count > 0u)
							StoreDormantScoutPrev(in.frameIndex, in.timestampSec, p7Clusters, p7Count);
						else if (hasDormantScoutPrev_ && in.frameIndex > dormantScoutPrevFrame_ + kDormantHeartbeatMaxFrames)
							ClearDormantScoutPrev();

						// 0 ms GPU / pixel-free P7 scout frame (quiet): stay asleep in Dormant without touching full-frame pixels.
						stageA.abstainReason = effResidual.causalTwoBack ? AbstainReason::CausalNoLookAhead : AbstainReason::None;
						stageA.causalMode = effResidual.causalTwoBack;
						stageA.usedCameraFallback = usedCamFallback;
						if (outStageA)
							*outStageA = stageA;

						++quietFrames_;
						currentMode_ = SchedulerMode::Dormant;
						StageADiagRecord rec;
						rec.frameIndex = in.frameIndex;
						rec.abstainReason = stageA.abstainReason;
						rec.dormantP7ScoutUsed = true;
						rec.dormantQ4Heartbeat = false;
						rec.usedCameraFallback = usedCamFallback;
						rec.sharedCameraUnusable = sharedUnusable;
						rec.mode = SchedulerMode::Dormant;
						rec.valid = true;
						RecordStageADiag(rec);

						FrameObservation quietObs;
						quietObs.frameIndex = in.frameIndex;
						quietObs.timestampSec = in.timestampSec;
						quietObs.dtFromPrevSec = in.dtFromPrevSec;
						quietObs.camPrevToCur = effResidual.camPrevToCur;
						quietObs.camPrevUsable = effResidual.camPrevUsable;
						quietObs.camSigmaPx = effResidual.camSigmaPx;
						quietObs.picture = effResidual.picture;
						if (quietObs.picture.Empty() && effResidual.width > 0 && effResidual.height > 0 && effResidual.sourceScale > 0.0f)
						{
							quietObs.picture.left = 0;
							quietObs.picture.top = 0;
							quietObs.picture.right = static_cast<int>(std::lround(static_cast<double>(effResidual.width) * static_cast<double>(effResidual.sourceScale)));
							quietObs.picture.bottom = static_cast<int>(std::lround(static_cast<double>(effResidual.height) * static_cast<double>(effResidual.sourceScale)));
						}
						quietObs.blobCount = 0;
						quietObs.causalMode = effResidual.causalTwoBack;
						quietObs.usedCameraFallback = usedCamFallback;
						quietObs.cameraBridgeOnly = false;
						quietObs.valid = true;
						prevFrameWasOverflow_ = false;
						trajectory_.PushFrame(cfg, quietObs);
						NotePushed(in.frameIndex);
						return true;
					}
				}
			}
			else
			{
				// Dormant without P7 outlier map: strictly luma-only scan (never runs Cb/Cr chroma in Dormant!).
				Config dormantCfg = cfg;
				dormantCfg.enableChromaResidual = false;
				ResidualInput dormantRes = effResidual;
				dormantRes.cbPrev = dormantRes.cbCur = dormantRes.cbNext = nullptr;
				dormantRes.crPrev = dormantRes.crCur = dormantRes.crNext = nullptr;
				dormantRes.chromaWidth = dormantRes.chromaHeight = 0;
				if (!skipAllowed)
					++dormantTick_;
				stageAOk = DetectFastObjectBlobs(dormantCfg, dormantRes, residualWs_, stageA);
			}
		}
		else
		{
			stageAOk = DetectFastObjectBlobs(cfg, effResidual, residualWs_, stageA);
		}

		stageA.usedCameraFallback = stageA.usedCameraFallback || usedCamFallback;
		if (outStageA)
			*outStageA = stageA;
		const bool dormantWakeAlreadyEvaluated =
			wasDormant && !wokeFromDormantByScout && dormantP7ScoutUsed && dormantQ4Heartbeat;
		return PostStageA(cfg, in, effResidual, stageA, stageAOk, activeTier,
			wasDormant && !wokeFromDormantByScout,
			sharedUnusable, 0u, dormantP7ScoutUsed, dormantQ4Heartbeat, wokeFromDormantByScout, nullptr,
			dormantWakeAlreadyEvaluated, nullptr, 0u);
	}

	bool FastObjectTracker::PushFrameFromGpu(const Config& cfg, const TrackerFrameInput& in, const GpuReadbackResult& gpuCells,
		uint64_t newestSubmittedFrame, ResidualOutput* outStageA)
	{
		SchedulerMode activeTier = SchedulerMode::ActiveT1;
		bool wasDormant = false;
		const int pre = PrePush(cfg, in, activeTier, wasDormant, outStageA);
		if (pre != 1)
			return pre == 2;

		const uint32_t lag = (newestSubmittedFrame > in.frameIndex)
			? static_cast<uint32_t>(std::min<uint64_t>(newestSubmittedFrame - in.frameIndex, 0xFFFFFFFFull)) : 0u;
		// Audit L1: the GPU ring returns cells some submits later; cells of another frame are never ingested as this one.
		if (gpuCells.frameIndex != in.frameIndex)
		{
			StageADiagRecord rec;
			rec.frameIndex = in.frameIndex;
			rec.abstainReason = AbstainReason::StaleDetection;
			rec.detectionLagFrames = lag;
			rec.mode = currentMode_;
			rec.valid = true;
			RecordStageADiag(rec);
			NotePushed(in.frameIndex);
			prevFrameWasOverflow_ = false;
			if (outStageA)
				outStageA->abstainReason = AbstainReason::StaleDetection;
			return false;
		}

		const ResidualInput& effResidual = in.residual;
		const bool sharedUnusable = !(effResidual.camPrevUsable && effResidual.camNextUsable);
		ResidualOutput stageA;
		bool stageAOk = ExtractBlobsFromGpuCells(cfg, effResidual, gpuCells, residualWs_, stageA);
		if (sharedUnusable && !stageA.clutterOverflow)
		{
			stageA.abstainReason |= AbstainReason::NoUsableCamera;
			stageAOk = false;
		}
		// U1: the GPU pass ran its MAD floor only if no shared grain product was given; production refuses that result.
		if (effResidual.grainVarMap == nullptr && effResidual.uniformGrainSigma < 0.0 && !cfg.evaluationNoiseStandIn && !stageA.clutterOverflow)
		{
			stageA.abstainReason |= AbstainReason::NoSharedNoise;
			stageAOk = false;
		}
		stageA.usedNoiseStandIn = effResidual.grainVarMap == nullptr && effResidual.uniformGrainSigma < 0.0 && cfg.evaluationNoiseStandIn;
		if (outStageA)
			*outStageA = stageA;

		bool dormantP7ScoutUsed = false;
		bool p7Wake = false;
		DormantScoutCandidate p7Clusters[kMaxDormantScoutClusters];
		uint32_t p7Count = 0u;
		if (wasDormant)
		{
			AdvanceDormantScoutCam(in.frameIndex, effResidual);
			const bool hasP7 = cfg.enableDormantP7Scout &&
				effResidual.p7BlockResX != nullptr && effResidual.p7BlockResY != nullptr &&
				effResidual.p7GridW > 0 && effResidual.p7GridH > 0;
			// H4-B: Mirror PushFrame's 2-frame P7 wake decision on both Active and coarse Q4 heartbeat frames.
			if (hasP7)
			{
				dormantP7ScoutUsed = true;
				uint32_t p7TotalFound = 0u;
				p7Count = ScoutP7OutlierClusters(cfg, effResidual, p7Clusters, kMaxDormantScoutClusters, &p7TotalFound);
				p7Wake = ShouldWakeFromP7Scout(cfg, in.frameIndex, in.timestampSec, effResidual, in.dtFromPrevSec,
					p7Clusters, p7Count, p7TotalFound);
				if (p7Wake)
					StoreDormantScoutPrev(in.frameIndex, in.timestampSec, p7Clusters, p7Count);
			}
			if (!p7Wake && budgetTier_ != SchedulerMode::Dormant && !cfg.dormantSkipAlternateFrames)
				++dormantTick_;
		}

		TileDispatchSummary tileMeta;
		tileMeta.dispatchedTileCount = gpuCells.dispatchedTileCount;
		tileMeta.activeTileCap = gpuCells.activeTileCap;
		tileMeta.tilesDroppedCap = gpuCells.tilesDroppedCap;
		tileMeta.tileOnlyActive = gpuCells.tileOnlyActive;
		tileMeta.activeTilesCapped = gpuCells.activeTilesCapped;
		const bool dormantQ4 = wasDormant && !p7Wake && gpuCells.dormantCoarse;
		return PostStageA(cfg, in, effResidual, stageA, stageAOk, activeTier,
			wasDormant && !p7Wake,
			sharedUnusable, lag, dormantP7ScoutUsed, dormantQ4, p7Wake, &tileMeta,
			false, (!p7Wake && p7Count > 0u) ? p7Clusters : nullptr, (!p7Wake) ? p7Count : 0u);
	}

	bool FastObjectTracker::PushPreExtractedBlobs(const Config& cfg, const TrackerFrameInput& in, const ResidualOutput& stageA,
		bool stageAOk, uint32_t lagFrames, const TileDispatchSummary* gpuTileMeta, bool justWokeFromP7Scout, bool dormantQ4Heartbeat)
	{
		SchedulerMode activeTier = SchedulerMode::ActiveT1;
		bool wasDormant = false;
		const int pre = PrePush(cfg, in, activeTier, wasDormant, nullptr, justWokeFromP7Scout);
		if (pre != 1)
			return pre == 2;

		const ResidualInput& effResidual = in.residual;
		const bool sharedUnusable = !(effResidual.camPrevUsable && effResidual.camNextUsable);
		bool ok = stageAOk;
		ResidualOutput effStageA = stageA;
		if (sharedUnusable && !effStageA.clutterOverflow)
		{
			effStageA.abstainReason |= AbstainReason::NoUsableCamera;
			ok = false;
		}
		// U1: enforce shared-noise abstention on pre-extracted / async Stage B ingestion identically to PushFrame & PushFrameFromGpu.
		if (effResidual.grainVarMap == nullptr && effResidual.uniformGrainSigma < 0.0 && !cfg.evaluationNoiseStandIn && !effStageA.clutterOverflow)
		{
			effStageA.abstainReason |= AbstainReason::NoSharedNoise;
			ok = false;
		}
		effStageA.usedNoiseStandIn = effResidual.grainVarMap == nullptr && effResidual.uniformGrainSigma < 0.0 && cfg.evaluationNoiseStandIn;
		bool p7Wake = justWokeFromP7Scout;
		bool dormantP7ScoutUsed = justWokeFromP7Scout;
		DormantScoutCandidate p7Clusters[kMaxDormantScoutClusters];
		uint32_t p7Count = 0u;
		if (wasDormant)
		{
			AdvanceDormantScoutCam(in.frameIndex, effResidual);
			if (!p7Wake && cfg.enableDormantP7Scout &&
				effResidual.p7BlockResX != nullptr && effResidual.p7BlockResY != nullptr &&
				effResidual.p7GridW > 0 && effResidual.p7GridH > 0)
			{
				dormantP7ScoutUsed = true;
				uint32_t p7TotalFound = 0u;
				p7Count = ScoutP7OutlierClusters(cfg, effResidual, p7Clusters, kMaxDormantScoutClusters, &p7TotalFound);
				p7Wake = ShouldWakeFromP7Scout(cfg, in.frameIndex, in.timestampSec, effResidual, in.dtFromPrevSec,
					p7Clusters, p7Count, p7TotalFound);
				if (p7Wake)
					StoreDormantScoutPrev(in.frameIndex, in.timestampSec, p7Clusters, p7Count);
			}
			if (!p7Wake && budgetTier_ != SchedulerMode::Dormant && !cfg.dormantSkipAlternateFrames)
				++dormantTick_;
		}
		return PostStageA(cfg, in, effResidual, effStageA, ok, activeTier,
			wasDormant && !p7Wake,
			sharedUnusable, lagFrames, dormantP7ScoutUsed, wasDormant && !p7Wake && dormantQ4Heartbeat, p7Wake, gpuTileMeta,
			false, (!p7Wake && p7Count > 0u) ? p7Clusters : nullptr, (!p7Wake) ? p7Count : 0u);
	}

	bool FastObjectTracker::PostStageA(const Config& cfg, const TrackerFrameInput& in, const ResidualInput& effResidual,
		const ResidualOutput& stageA, bool stageAOk, SchedulerMode activeTier, bool wasDormant,
		bool sharedCameraUnusable, uint32_t lagFrames,
		bool dormantP7ScoutUsed, bool dormantQ4Heartbeat,
		bool justWokeFromScout,
		const TileDispatchSummary* gpuTileMeta,
		bool dormantWakeAlreadyEvaluated,
		const DormantScoutCandidate* fallbackP7Clusters,
		uint32_t fallbackP7Count)
	{
		NotePushed(in.frameIndex);

		StageADiagRecord rec;
		rec.frameIndex = in.frameIndex;
		rec.activeCells = stageA.activeCells;
		rec.blobCount = stageA.blobCount;
		rec.droppedBlobs = stageA.droppedBlobs;
		rec.abstainReason = stageA.abstainReason;
		rec.usedCameraFallback = stageA.usedCameraFallback;
		rec.sharedCameraUnusable = sharedCameraUnusable;
		rec.usedNoiseStandIn = stageAOk && stageA.usedNoiseStandIn;
		rec.detectionLagFrames = lagFrames;
		rec.noiseSigmaEst = stageA.noiseSigmaEst;
		rec.p8SplitRecoveries = stageA.p8SplitRecoveries;
		rec.largeBallNvofAccepted = stageA.largeBallNvofAccepted;
		rec.subQuadTriggeredCells = stageA.subQuadTriggeredCells;
		rec.dirStreakTriggeredCells = stageA.dirStreakTriggeredCells;
		rec.dormantP7ScoutUsed = dormantP7ScoutUsed;
		rec.dormantQ4Heartbeat = dormantQ4Heartbeat;
		if (gpuTileMeta)
		{
			rec.activeTileCount = gpuTileMeta->dispatchedTileCount;
			rec.activeTileCap = gpuTileMeta->activeTileCap;
			rec.tilesDroppedCap = gpuTileMeta->tilesDroppedCap;
			rec.activeTilesCapped = gpuTileMeta->activeTilesCapped;
			rec.tileOnlyActiveUsed = gpuTileMeta->tileOnlyActive;
		}
		rec.valid = true;

		if (stageA.clutterOverflow)
		{
			++totalClutterOverflows_;
			currentMode_ = activeTier;
			rec.clutterOverflow = true;
			rec.mode = currentMode_;
			RecordStageADiag(rec);

			// M7-2 / M7-AUD-M3: Push camera-only bridge entry into Stage B ring strictly for a SINGLE
			// consecutive clutterOverflow frame (!prevFrameWasOverflow_) so confirmed tracks bridge 1-frame
			// clutter spikes without chaining unboundedly across sustained storms.
			const bool allowSingleFrameBridge = effResidual.camPrevUsable && !prevFrameWasOverflow_;
			prevFrameWasOverflow_ = true;
			if (allowSingleFrameBridge)
			{
				FrameObservation bridgeObs;
				bridgeObs.frameIndex = in.frameIndex;
				bridgeObs.timestampSec = in.timestampSec;
				bridgeObs.dtFromPrevSec = in.dtFromPrevSec;
				bridgeObs.camPrevToCur = effResidual.camPrevToCur;
				bridgeObs.camPrevUsable = true;
				bridgeObs.camSigmaPx = effResidual.camSigmaPx;
				bridgeObs.picture = effResidual.picture;
				if (bridgeObs.picture.Empty() && effResidual.width > 0 && effResidual.height > 0 && effResidual.sourceScale > 0.0f)
				{
					bridgeObs.picture.left = 0;
					bridgeObs.picture.top = 0;
					bridgeObs.picture.right = static_cast<int>(std::lround(static_cast<double>(effResidual.width) * static_cast<double>(effResidual.sourceScale)));
					bridgeObs.picture.bottom = static_cast<int>(std::lround(static_cast<double>(effResidual.height) * static_cast<double>(effResidual.sourceScale)));
				}
				bridgeObs.blobCount = 0;
				bridgeObs.causalMode = stageA.causalMode;
				bridgeObs.usedCameraFallback = stageA.usedCameraFallback;
				bridgeObs.cameraBridgeOnly = true;
				bridgeObs.valid = true;
				trajectory_.PushFrame(cfg, bridgeObs);
			}
			return false;
		}
		if (!stageAOk)
		{
			prevFrameWasOverflow_ = false;
			rec.mode = currentMode_;
			RecordStageADiag(rec);
			return false;
		}
		prevFrameWasOverflow_ = false;

		// Build observation payload for Stage B (non-owning association luma pointers cleared before PushFrame returns).
		FrameObservation obs;
		obs.frameIndex = in.frameIndex;
		obs.timestampSec = in.timestampSec;
		obs.dtFromPrevSec = in.dtFromPrevSec;
		obs.camPrevToCur = effResidual.camPrevToCur;
		obs.camPrevUsable = effResidual.camPrevUsable;
		obs.camSigmaPx = effResidual.camSigmaPx;
		obs.picture = effResidual.picture;
		if (obs.picture.Empty() && effResidual.width > 0 && effResidual.height > 0 && effResidual.sourceScale > 0.0f)
		{
			obs.picture.left = 0;
			obs.picture.top = 0;
			obs.picture.right = static_cast<int>(std::lround(static_cast<double>(effResidual.width) * static_cast<double>(effResidual.sourceScale)));
			obs.picture.bottom = static_cast<int>(std::lround(static_cast<double>(effResidual.height) * static_cast<double>(effResidual.sourceScale)));
		}
		obs.blobCount = stageA.blobCount;
		for (uint32_t i = 0; i < stageA.blobCount; ++i)
			obs.blobs[i] = stageA.blobs[i];
		obs.causalMode = stageA.causalMode;
		obs.chromaUsed = stageA.chromaUsed;
		obs.usedCameraFallback = stageA.usedCameraFallback;
		obs.blockLabels = effResidual.blockLabels;
		obs.blockExcluded = effResidual.blockExcluded;
		obs.guardGridW = effResidual.guardGridW;
		obs.guardGridH = effResidual.guardGridH;
		obs.guardBlockSrcPx = effResidual.guardBlockSrcPx;
		if (effResidual.width > 0 && effResidual.height > 0 && effResidual.sourceScale > 0.0f)
		{
			if (effResidual.lumaPrev && effResidual.lumaCur)
			{
				obs.assocLumaPrev = effResidual.lumaPrev;
				obs.assocLumaCur = effResidual.lumaCur;
				obs.assocLumaW = effResidual.width;
				obs.assocLumaH = effResidual.height;
				obs.assocLumaScale = effResidual.sourceScale;
			}
			else if (effResidual.lumaPrevU16 && effResidual.lumaCurU16)
			{
				obs.assocLumaPrevU16 = effResidual.lumaPrevU16;
				obs.assocLumaCurU16 = effResidual.lumaCurU16;
				obs.assocLumaW = effResidual.width;
				obs.assocLumaH = effResidual.height;
				obs.assocLumaScale = effResidual.sourceScale;
			}
		}
		obs.valid = true;

		if (wasDormant)
		{
			// When PushFrame already ran Hybrid P7 + Q4 heartbeat and kept Dormant asleep (including updating
			// dormantScoutPrev_), avoid re-running the wake check or overwriting dormantScoutPrev_ a second time.
			if (dormantWakeAlreadyEvaluated)
			{
				++quietFrames_;
				currentMode_ = SchedulerMode::Dormant;
				rec.mode = SchedulerMode::Dormant;
				RecordStageADiag(rec);
				obs.blobCount = 0;
				obs.assocLumaPrev = nullptr;
				obs.assocLumaCur = nullptr;
				trajectory_.PushFrame(cfg, obs);
				return true;
			}

			// Clutter-resistant ball-like Dormant wake rule:
			// Filter out moving-player fragments (nearLargeObject && !recoveredFromP8Split), low-circularity arcs,
			// overlays, water, and hotspots first, then wake on either:
			//   (a) 1-2 strong (>= kIsolatedWakeSigma = 6 sigma) compact ball-like candidates within scout capacity, OR
			//   (b) 2-frame consistent displacement in [v_min, v_max] with conserved radius (and >= 6 sigma + polarity when busy).
			DormantScoutCandidate curCands[kMaxDormantScoutClusters];
			uint32_t curCount = 0u;
			uint32_t ballCandCount = 0u;
			uint32_t strongBallCount = 0u;
			uint32_t suppressedInDormant = 0u;
			float maxPeakSnr = 0.0f;
			SelectDormantBlobCandidates(cfg, stageA, obs.picture, curCands, kMaxDormantScoutClusters,
				curCount, ballCandCount, strongBallCount, suppressedInDormant, maxPeakSnr);
			rec.dormantHotspotSuppressed = suppressedInDormant;

			const bool wakeNow = ShouldWakeFromBlobCandidates(
				cfg, in.frameIndex, in.timestampSec, effResidual, in.dtFromPrevSec,
				curCands, curCount, ballCandCount, strongBallCount, maxPeakSnr);

			if (curCount > 0u)
				StoreDormantScoutPrev(in.frameIndex, in.timestampSec, curCands, curCount);
			else if (fallbackP7Clusters != nullptr && fallbackP7Count > 0u)
				StoreDormantScoutPrev(in.frameIndex, in.timestampSec, fallbackP7Clusters, fallbackP7Count);
			else if (hasDormantScoutPrev_ && in.frameIndex > dormantScoutPrevFrame_ + kDormantHeartbeatMaxFrames)
				ClearDormantScoutPrev();

			if (wakeNow)
			{
				quietFrames_ = 0;
				tentativeHoldFrames_ = 0;
				dormantTick_ = 0;
				currentMode_ = activeTier;
				rec.mode = currentMode_;
				RecordStageADiag(rec);
				trajectory_.PushFrame(cfg, obs);
			}
			else
			{
				// Stay cleanly asleep in Dormant: push observed empty frame (keeps camera chain & ages out dead seeds).
				++quietFrames_;
				currentMode_ = SchedulerMode::Dormant;
				rec.mode = SchedulerMode::Dormant;
				RecordStageADiag(rec);
				obs.blobCount = 0;
				obs.assocLumaPrev = nullptr;
				obs.assocLumaCur = nullptr;
				trajectory_.PushFrame(cfg, obs);
			}
			return true;
		}

		// Active tier (or freshly woken by P7 / Q4 scout): ingest blobs into Stage B FIRST, then update hysteresis.
		trajectory_.PushFrame(cfg, obs);

		if (trajectory_.HasConfirmedOrCoastingTracks() ||
			(hasDormantScoutPrev_ && in.frameIndex > dormantScoutPrevFrame_ + 1u))
		{
			// Expire stale Dormant wake candidates once locked or past the immediate post-wake frame (M2).
			ClearDormantScoutPrev();
		}

		uint32_t activeStrongBallBlobs = 0u;
		for (uint32_t i = 0u; i < stageA.blobCount; ++i)
		{
			const BlobCandidate& b = stageA.blobs[i];
			if (b.overlapsOverlay || b.overlapsWater)
				continue;
			if (b.nearLargeObject && !b.recoveredFromP8Split)
				continue;
			if (b.circularity < static_cast<float>(0.5 * kLargeBallMinCircularity) && !StreakIsMotionBlur(b))
				continue;
			if (EffectiveMotionBlurSnr(b) >= static_cast<float>(kIsolatedWakeSigma))
				++activeStrongBallBlobs;
		}
		if (justWokeFromScout || trajectory_.HasConfirmedOrCoastingTracks())
		{
			quietFrames_ = 0;
			tentativeHoldFrames_ = 0;
			dormantTick_ = 0;
			currentMode_ = activeTier;
		}
		else if (!stageA.clutterOverflow && activeStrongBallBlobs >= 1u &&
			activeStrongBallBlobs <= StormCeilingFor(cfg) &&
			tentativeHoldFrames_ < TentativeHoldFramesFor(cfg, in.dtFromPrevSec) && trajectory_.HasPromisingTentativeTrack())
		{
			// Keep Active awake cleanly while a strong multi-frame tentative track is completing Stage B confirmation
			// (bounded by TentativeHoldFramesFor, the idle time in seconds with the confirmation window as floor,
			// and gated by the same bright clutter-storm ceiling as Dormant wake).
			++tentativeHoldFrames_;
			dormantTick_ = 0;
			currentMode_ = activeTier;
		}
		else
		{
			// M9 clutter-proof sleep timer: stray clutter cells MUST NOT reset quietFrames_ while 0 confirmed/coasting tracks exist!
			++quietFrames_;
			const uint32_t idleFrames = DormantIdleFramesFor(cfg, in.dtFromPrevSec);
			if (cfg.enableDormantScheduler && idleFrames > 0u && quietFrames_ >= idleFrames)
			{
				currentMode_ = SchedulerMode::Dormant;
				tentativeHoldFrames_ = 0;
				dormantTick_ = 0;
			}
			else
			{
				currentMode_ = activeTier;
			}
		}

		rec.mode = currentMode_;
		RecordStageADiag(rec);
		return true;
	}

	bool FastObjectTracker::ResolveAt(
		const Config& cfg,
		uint64_t targetFrameIndex,
		const TrackerRefinePlanes* refinePlanes,
		FastObjectTrackSet& outTrackSet)
	{
		if (CheckFastOffGate(cfg, &outTrackSet))
			return false;

		const StageADiagRecord* frameDiag = FindStageADiag(targetFrameIndex);
		if (!frameDiag)
		{
			// Audit L2: no record of this frame -> abstain (never another frame's abstain / overflow state).
			outTrackSet.Clear(currentMode_, AbstainReason::NoStageADiag);
			outTrackSet.frameIndex = targetFrameIndex;
			outTrackSet.hasFrame = true;
			outTrackSet.diag.clutterOverflowCount = totalClutterOverflows_;
			outTrackSet.diag.stormSuppressed = StormSuppressed();
			outTrackSet.diag.quietFrames = quietFrames_;
			return false;
		}

		outTrackSet.Clear(frameDiag->mode, frameDiag->abstainReason);
		outTrackSet.frameIndex = targetFrameIndex;
		outTrackSet.hasFrame = true;
		CopyDiag(*frameDiag, outTrackSet);

		const uint32_t hardAbstain = AbstainReason::SceneDiscontinuity | AbstainReason::NoUsableCamera | AbstainReason::NoSharedNoise |
			AbstainReason::VectorsInvalid | AbstainReason::UnknownPairDuration | AbstainReason::StaleDetection |
			AbstainReason::RepeatFrame;
		if (frameDiag->clutterOverflow || (frameDiag->abstainReason & hardAbstain) != 0u)
			return false;

		if (!trajectory_.ResolveAt(cfg, targetFrameIndex, outTrackSet))
			return false;
		outTrackSet.diag.hotspotSuppressedBlobs += frameDiag->dormantHotspotSuppressed;

		// Stage B.5: ROI-only masked pyramid ZNCC refinement on confirmed Valid tracks (Predicted tracks have no t+1 to refine on).
		const bool hasRefineFloat = refinePlanes != nullptr &&
			refinePlanes->lumaA != nullptr && refinePlanes->lumaB != nullptr;
		const bool hasRefineU16 = refinePlanes != nullptr &&
			refinePlanes->lumaAU16 != nullptr && refinePlanes->lumaBU16 != nullptr;
		const bool canRefine = cfg.enableMaskedRefine &&
			(hasRefineFloat || hasRefineU16) &&
			refinePlanes->width > 0 &&
			refinePlanes->height > 0;

		// Recompute validity counters cleanly after Stage B.5 confidence calibration.
		outTrackSet.diag.validTracks = 0;
		outTrackSet.diag.uncertainTracks = 0;
		outTrackSet.diag.coastingTracks = 0;
		outTrackSet.diag.predictedTracks = 0;
		outTrackSet.diag.ballisticTracks = 0;
		outTrackSet.diag.linearGlideTracks = 0;
		outTrackSet.diag.impulseTracks = 0;
		outTrackSet.diag.centroidFallbackTracks = 0;

		for (uint32_t i = 0; i < outTrackSet.count; ++i)
		{
			FastObjectTrack& trk = outTrackSet.tracks[i];

			if (trk.state == ValidityState::Valid && canRefine)
			{
				// Isoluminant chroma-driven tracks have no luma signal for luma-only ZNCC, and Impulse bounce-bracketing
				// pairs undergo discontinuous streak-angle changes across the bounce vertex: transparently keep the
				// trajectory-filtered centroid / two-leg chord displacement (kCentroidVector).
				if ((trk.flags & (TrackFlags::kIsoLumaChroma | TrackFlags::kImpulsePair)) != 0u)
				{
					trk.flags |= TrackFlags::kCentroidVector;
					trk.confidence = std::min(std::max(trk.confidence * 0.75f, 0.0f), 1.0f);
					++outTrackSet.diag.centroidFallbackTracks;
				}
				else
				{
					RefineInput rin;
					rin.lumaA = refinePlanes->lumaA;
					rin.lumaB = refinePlanes->lumaB;
					rin.lumaAU16 = refinePlanes->lumaAU16;
					rin.lumaBU16 = refinePlanes->lumaBU16;
					rin.width = refinePlanes->width;
					rin.height = refinePlanes->height;
					rin.planeScale = refinePlanes->planeScale;
					rin.camAToB = refinePlanes->camAToB;
					rin.camUsable = refinePlanes->camUsable;
					rin.picture = refinePlanes->picture;
					rin.cx = trk.cx;
					rin.cy = trk.cy;
					rin.predVx = trk.vx;
					rin.predVy = trk.vy;
					rin.radiusPx = trk.radiusPx;
					rin.streakLenPx = trk.streakLenPx;
					rin.streakAngleRad = trk.streakAngleRad;
					// Search uncertainty radius: ceil(3 * sigma_pred) + ceil(r_est), with sigma_pred derived from NIS/radius.
					const float sigmaPred = std::max(1.0f, std::sqrt(std::max(trk.nis, 1.0f)) * std::max(0.5f, 0.25f * trk.radiusPx));
					rin.searchRadiusPx = std::ceil(3.0f * sigmaPred) + std::ceil(trk.radiusPx);
					// Differential motion blur DeltaL = (||v_t|| - ||v_{t-1}||) * tau_s ~= a_parallel * dt^2 * tau_s.
					const float vMag = std::sqrt(trk.velXPerSec * trk.velXPerSec + trk.velYPerSec * trk.velYPerSec);
					if (vMag > 1e-3f && trk.shutterEst > 0.0f)
					{
						rin.blurAxisX = trk.velXPerSec / vMag;
						rin.blurAxisY = trk.velYPerSec / vMag;
						const float aPar = trk.ax * rin.blurAxisX + trk.ay * rin.blurAxisY;
						rin.deltaBlurLenPx = aPar * trk.pairSeconds * trk.pairSeconds * trk.shutterEst;
					}
					rin.maskBox = trk.maskBox;
					for (int bi = 0; bi < 4; ++bi)
						rin.maskBits[bi] = trk.maskBits[bi];
					rin.hasMaskBits = trk.hasMaskBits;

					RefineOutput rout;
					RefineFastObjectVector(rin, refineWs_, rout);

					const float gNis = std::exp(-std::max(0.0f, trk.nis - 2.0f) * 0.25f);
					const float gAge = std::min(1.0f, static_cast<float>(trk.ageFrames) / 3.0f);

					if (rout.usedCentroidFallback)
					{
						// Transparent kCentroidVector fallback with calibrated lower confidence (spec B.5 & C.3).
						trk.flags |= TrackFlags::kCentroidVector;
						trk.confidence = std::min(std::max(trk.confidence * 0.75f, 0.0f), 1.0f);
						++outTrackSet.diag.centroidFallbackTracks;
					}
					else
					{
						// Spec C.3 confidence: clamp((1 - cost_best / cost_mean) * g_NIS * g_blur * g_age * h_agree, 0, 1).
						const float predDiffX = rout.vx - rin.predVx;
						const float predDiffY = rout.vy - rin.predVy;
						const float predDiff = std::sqrt(predDiffX * predDiffX + predDiffY * predDiffY);
						const float hAgree = (predDiff > 2.0f * std::max(sigmaPred, 1.0f)) ? 0.5f : 1.0f;
						const float refinedConf = std::min(std::max(rout.matchMargin * gNis * trk.blurAlignFactor * gAge * hAgree, 0.0f), 1.0f);

						// If ZNCC slid along a motion-blurred streak OR matched globally (bestZncc >= 0.25) with weak
						// 5x5 peak sharpness (refinedConf < minConfidence while trajectory fit is solid), keep the
						// trajectory-filtered centroid displacement transparently (kCentroidVector).
						if (((trk.flags & TrackFlags::kBlurStretched) != 0u && hAgree < 1.0f) ||
							(refinedConf < cfg.minConfidence && rout.bestZncc >= 0.25f && trk.confidence * 0.75f >= cfg.minConfidence))
						{
							trk.flags |= TrackFlags::kCentroidVector;
							trk.confidence = std::min(std::max(trk.confidence * 0.75f, 0.0f), 1.0f);
							++outTrackSet.diag.centroidFallbackTracks;
						}
						else
						{
							trk.vx = rout.vx;
							trk.vy = rout.vy;
							trk.disocclusionCapsule.x1 = trk.cx + trk.vx;
							trk.disocclusionCapsule.y1 = trk.cy + trk.vy;
							trk.confidence = refinedConf;
						}
					}
				}

				if (trk.confidence < cfg.minConfidence)
				{
					trk.state = ValidityState::Uncertain;
					trk.vx = 0.0f;
					trk.vy = 0.0f;
					trk.disocclusionCapsule = Capsule{};
				}
			}
			else if (trk.state == ValidityState::Valid && !canRefine)
			{
				// No full-res refinement planes supplied: vector comes directly from trajectory centroid.
				trk.flags |= TrackFlags::kCentroidVector;
				++outTrackSet.diag.centroidFallbackTracks;
			}

			// Tally final track states & trajectory types.
			if (trk.state == ValidityState::Valid)
			{
				++outTrackSet.diag.validTracks;
				if (trk.type == TrajectoryType::Ballistic) ++outTrackSet.diag.ballisticTracks;
				else if (trk.type == TrajectoryType::LinearGlide) ++outTrackSet.diag.linearGlideTracks;
				else if (trk.type == TrajectoryType::Impulse) ++outTrackSet.diag.impulseTracks;
			}
			else if (trk.state == ValidityState::Predicted)
			{
				++outTrackSet.diag.predictedTracks;
			}
			else if (trk.state == ValidityState::Coasting)
			{
				++outTrackSet.diag.coastingTracks;
			}
			else if (trk.state == ValidityState::Uncertain)
			{
				++outTrackSet.diag.uncertainTracks;
			}
		}

		return true;
	}

	bool FastObjectTracker::ProcessFrame(
		const Config& cfg,
		const TrackerFrameInput& in,
		const TrackerRefinePlanes* refinePlanes,
		FastObjectTrackSet& outTrackSet,
		ResidualOutput* outStageA)
	{
		if (CheckFastOffGate(cfg, &outTrackSet))
		{
			currentMode_ = (budgetTier_ == SchedulerMode::ShedBudget) ? SchedulerMode::ShedBudget : SchedulerMode::Off;
			return false;
		}
		const bool havePrevious = hasLastPushedFrame_;
		const uint64_t previous = lastPushedFrame_;
		const bool pushed = PushFrame(cfg, in, outStageA);

		const bool causalStageA = in.residual.causalTwoBack;
		if (causalStageA || !pushed)
		{
			// Causal Stage A: frame t is the newest frame there will be; resolve it (tracks at most Predicted).
			// A failed push of t: report t's own abstain (the previous frame would only resolve without its t+1 anyway).
			if (!pushed)
			{
				const StageADiagRecord* frameDiag = FindStageADiag(in.frameIndex);
				outTrackSet.Clear(frameDiag ? frameDiag->mode : currentMode_, frameDiag ? frameDiag->abstainReason : AbstainReason::NoStageADiag);
				outTrackSet.frameIndex = in.frameIndex;
				outTrackSet.hasFrame = true;
				if (frameDiag)
					CopyDiag(*frameDiag, outTrackSet);
				outTrackSet.diag.clutterOverflowCount = totalClutterOverflows_;
				outTrackSet.diag.stormSuppressed = StormSuppressed();
				outTrackSet.diag.quietFrames = quietFrames_;
				return false;
			}
			return ResolveAt(cfg, in.frameIndex, refinePlanes, outTrackSet);
		}

		// Audit L5: resolve the previous frame, which now has frame t's observation as its look-ahead.
		if (!havePrevious || previous >= in.frameIndex || !hasPrevPushedFrame_ || prevPushedFrame_ != previous)
		{
			outTrackSet.Clear(currentMode_, AbstainReason::CausalNoLookAhead);
			outTrackSet.diag.clutterOverflowCount = totalClutterOverflows_;
			outTrackSet.diag.stormSuppressed = StormSuppressed();
			outTrackSet.diag.quietFrames = quietFrames_;
			return false;
		}
		return ResolveAt(cfg, previous, refinePlanes, outTrackSet);
	}

	// =========================================================================
	// M9: Off-Render-Thread Async Stage B Worker
	// =========================================================================

	FastObjectAsyncWorker::FastObjectAsyncWorker() = default;

	FastObjectAsyncWorker::~FastObjectAsyncWorker()
	{
		Stop();
	}

	void FastObjectAsyncWorker::Start()
	{
		std::lock_guard<std::mutex> lk(mtx_);
		if (running_)
			return;
		stopRequested_ = false;
		running_ = true;
		workerThread_ = std::thread(&FastObjectAsyncWorker::WorkerLoop, this);
		workerId_ = workerThread_.get_id();
	}

	void FastObjectAsyncWorker::Stop()
	{
		std::thread toJoin;
		{
			std::lock_guard<std::mutex> lk(mtx_);
			if (!running_)
				return;
			stopRequested_ = true;
			toJoin = std::move(workerThread_);
		}
		cvWork_.notify_one();
		if (toJoin.joinable())
			toJoin.join();
		{
			std::lock_guard<std::mutex> lk(mtx_);
			running_ = false;
			stopRequested_ = false;
			resetSceneRequested_ = false;
			resetSessionRequested_ = false;
			processing_ = false;
			processingResolveTarget_ = 0u;
			qHead_ = 0u;
			qTail_ = 0u;
			qCount_ = 0u;
			for (size_t i = 0; i < kQueueCapacity; ++i)
				queue_[i] = AsyncStageBJob{};
			workerId_ = std::thread::id{};
		}
		cvIdle_.notify_all();
	}

	bool FastObjectAsyncWorker::IsRunning() const
	{
		std::lock_guard<std::mutex> lk(mtx_);
		return running_;
	}

	std::thread::id FastObjectAsyncWorker::WorkerThreadId() const
	{
		std::lock_guard<std::mutex> lk(mtx_);
		return workerId_;
	}

	bool FastObjectAsyncWorker::SubmitStageBJob(const AsyncStageBJob& job)
	{
		{
			std::lock_guard<std::mutex> lk(mtx_);
			if (!running_ || stopRequested_)
				return false;
			if (qCount_ >= kQueueCapacity)
			{
				queueDrops_.fetch_add(1u, std::memory_order_relaxed);
				return false;
			}
			queue_[qTail_] = job;
			qTail_ = (qTail_ + 1u) % kQueueCapacity;
			++qCount_;
		}
		cvWork_.notify_one();
		return true;
	}

	bool FastObjectAsyncWorker::TryGetLatestTrackSet(FastObjectTrackSet& outTrackSet) const
	{
		std::lock_guard<std::mutex> lk(mtx_);
		if (!hasLatestResult_)
			return false;
		outTrackSet = latestResult_;
		outTrackSet.diag.asyncQueueDrops = queueDrops_.load(std::memory_order_relaxed);
		return true;
	}

	bool FastObjectAsyncWorker::TryGetResolvedTrackSet(uint64_t frameIndex, FastObjectTrackSet& outTrackSet) const
	{
		std::lock_guard<std::mutex> lk(mtx_);
		for (int i = resolvedRingCount_ - 1; i >= 0; --i)
		{
			if (resolvedRing_[i].hasFrame && resolvedRing_[i].frameIndex == frameIndex)
			{
				outTrackSet = resolvedRing_[i];
				outTrackSet.diag.asyncQueueDrops = queueDrops_.load(std::memory_order_relaxed);
				return true;
			}
		}
		return false;
	}

	bool FastObjectAsyncWorker::TryWaitForResolvedTrackSet(uint64_t frameIndex, uint32_t maxWaitUs, FastObjectTrackSet& outTrackSet) const
	{
		std::unique_lock<std::mutex> lk(mtx_);
		auto findResolved = [&]() -> bool
		{
			for (int i = resolvedRingCount_ - 1; i >= 0; --i)
			{
				if (resolvedRing_[i].hasFrame && resolvedRing_[i].frameIndex == frameIndex)
				{
					outTrackSet = resolvedRing_[i];
					outTrackSet.diag.asyncQueueDrops = queueDrops_.load(std::memory_order_relaxed);
					return true;
				}
			}
			return false;
		};
		if (findResolved())
			return true;
		if (maxWaitUs == 0u || !running_ || stopRequested_)
			return false;

		auto isPending = [&]() -> bool
		{
			if (processing_ && processingHasResolveTarget_ && processingResolveTarget_ == frameIndex)
				return true;
			for (size_t k = 0; k < qCount_; ++k)
			{
				const AsyncStageBJob& j = queue_[(qHead_ + k) % kQueueCapacity];
				if (j.doResolve && j.resolveTargetFrameIndex == frameIndex)
					return true;
			}
			return false;
		};
		if (!isPending())
			return false;

		const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(maxWaitUs);
		cvIdle_.wait_until(lk, deadline, [&]() {
			if (!running_ || stopRequested_ || resetSceneRequested_ || resetSessionRequested_)
				return true;
			for (int i = resolvedRingCount_ - 1; i >= 0; --i)
			{
				if (resolvedRing_[i].hasFrame && resolvedRing_[i].frameIndex == frameIndex)
					return true;
			}
			return !isPending();
		});
		return findResolved();
	}

	GpuDispatchAction FastObjectAsyncWorker::ConfigureGpuInput(
		const Config& cfg,
		const TrackerFrameInput& in,
		GpuResidualInput& gpuIn,
		GpuDispatchPlan& outPlan) const
	{
		// HIGH-3 / FO-15: Never plan ActiveTileOnly / ScoutP7OnlyNoGpu from pre-reset tracker state while a reset,
		// scene discontinuity, invalid pair, or resync-generation change is queued or executing.
		{
			std::lock_guard<std::mutex> lk(mtx_);
			bool forceFullFrame = resetSceneRequested_ || resetSessionRequested_ || resetInProgress_ ||
				(processing_ && (processingSceneReset_ || processingResyncGen_ != in.resyncGeneration));
			if (!forceFullFrame)
			{
				for (size_t k = 0; k < qCount_; ++k)
				{
					const AsyncStageBJob& j = queue_[(qHead_ + k) % kQueueCapacity];
					if (j.sceneDiscontinuity || !j.pairVectorsValid || !(j.dtFromPrevSec > 0.0) ||
						j.resyncGeneration != in.resyncGeneration)
					{
						forceFullFrame = true;
						break;
					}
				}
			}
			if (forceFullFrame)
			{
				outPlan = GpuDispatchPlan{};
				gpuIn.dormantCoarseMode = false;
				gpuIn.forceLumaOnly = false;
				gpuIn.activeTiles = nullptr;
				gpuIn.activeTileCount = 0u;
				gpuIn.activeTileCap = 0u;
				gpuIn.totalRequestedTiles = 0u;
				if (cfg.originalPathway || !cfg.enabled)
				{
					outPlan.action = GpuDispatchAction::SkipOff;
					return GpuDispatchAction::SkipOff;
				}
				outPlan.action = GpuDispatchAction::ActiveFullFrame;
				return GpuDispatchAction::ActiveFullFrame;
			}
		}
		std::lock_guard<std::mutex> tlk(trackerMtx_);
		return workerTracker_.ConfigureGpuInput(cfg, in, gpuIn, outPlan);
	}

	void FastObjectAsyncWorker::Flush()
	{
		std::unique_lock<std::mutex> lk(mtx_);
		cvIdle_.wait(lk, [this]() {
			return !running_ || (qCount_ == 0u && !processing_ && !resetSceneRequested_ && !resetSessionRequested_);
		});
	}

	void FastObjectAsyncWorker::ResetScene()
	{
		bool syncReset = false;
		{
			std::lock_guard<std::mutex> lk(mtx_);
			qHead_ = 0u;
			qTail_ = 0u;
			qCount_ = 0u;
			for (size_t i = 0; i < kQueueCapacity; ++i)
				queue_[i] = AsyncStageBJob{};
			hasLatestResult_ = false;
			resolvedRingCount_ = 0;
			if (!running_)
				syncReset = true;
			else
				resetSceneRequested_ = true;
		}
		if (syncReset)
		{
			std::lock_guard<std::mutex> tlk(trackerMtx_);
			workerTracker_.ResetScene();
			return;
		}
		cvWork_.notify_one();
		cvIdle_.notify_all();
	}

	void FastObjectAsyncWorker::ResetSession()
	{
		bool syncReset = false;
		{
			std::lock_guard<std::mutex> lk(mtx_);
			qHead_ = 0u;
			qTail_ = 0u;
			qCount_ = 0u;
			for (size_t i = 0; i < kQueueCapacity; ++i)
				queue_[i] = AsyncStageBJob{};
			hasLatestResult_ = false;
			resolvedRingCount_ = 0;
			queueDrops_.store(0u, std::memory_order_relaxed);
			if (!running_)
				syncReset = true;
			else
				resetSessionRequested_ = true;
		}
		if (syncReset)
		{
			std::lock_guard<std::mutex> tlk(trackerMtx_);
			workerTracker_.ResetSession();
			return;
		}
		cvWork_.notify_one();
		cvIdle_.notify_all();
	}

	void FastObjectAsyncWorker::WorkerLoop()
	{
		for (;;)
		{
			AsyncStageBJob job;
			bool hasJob = false;
			bool doResetScene = false;
			bool doResetSession = false;
			{
				std::unique_lock<std::mutex> lk(mtx_);
				cvWork_.wait(lk, [this]() {
					return stopRequested_ || resetSessionRequested_ || resetSceneRequested_ || qCount_ > 0u;
				});
				if (stopRequested_)
					break;
				if (resetSessionRequested_)
				{
					doResetSession = true;
					resetSessionRequested_ = false;
					resetSceneRequested_ = false;
					resetInProgress_ = true;
					processing_ = true;
				}
				else if (resetSceneRequested_)
				{
					doResetScene = true;
					resetSceneRequested_ = false;
					resetInProgress_ = true;
					processing_ = true;
				}
				else if (qCount_ > 0u)
				{
					job = std::move(queue_[qHead_]);
					queue_[qHead_] = AsyncStageBJob{};
					qHead_ = (qHead_ + 1u) % kQueueCapacity;
					--qCount_;
					hasJob = true;
					processing_ = true;
					processingHasResolveTarget_ = job.doResolve;
					processingResolveTarget_ = job.resolveTargetFrameIndex;
					processingSceneReset_ = job.sceneDiscontinuity || !job.pairVectorsValid || !(job.dtFromPrevSec > 0.0);
					processingResyncGen_ = job.resyncGeneration;
				}
			}

			if (doResetSession)
			{
				std::lock_guard<std::mutex> tlk(trackerMtx_);
				workerTracker_.ResetSession();
			}
			else if (doResetScene)
			{
				std::lock_guard<std::mutex> tlk(trackerMtx_);
				workerTracker_.ResetScene();
			}
			else if (hasJob)
			{
				TrackerFrameInput tfi;
				tfi.frameIndex = job.frameIndex;
				tfi.timestampSec = job.timestampSec;
				tfi.dtFromPrevSec = job.dtFromPrevSec;
				tfi.resyncGeneration = job.resyncGeneration;
				tfi.pairVectorsValid = job.pairVectorsValid;
				tfi.repeatOfPrevious = job.repeatOfPrevious;
				tfi.residual.camPrevToCur = job.camPrevToCur;
				tfi.residual.camCurToNext = job.camCurToNext;
				tfi.residual.camPrevUsable = job.camPrevUsable;
				tfi.residual.camNextUsable = job.camNextUsable;
				tfi.residual.camSigmaPx = job.camSigmaPx;
				tfi.residual.picture = job.picture;
				tfi.residual.width = job.width;
				tfi.residual.height = job.height;
				tfi.residual.sourceScale = job.sourceScale;
				tfi.residual.sceneDiscontinuity = job.sceneDiscontinuity;
				tfi.residual.causalTwoBack = job.causalTwoBack;
				tfi.residual.dtFromPrevSec = job.dtFromPrevSec;
				tfi.residual.uniformGrainSigma = job.hasSharedNoise ? 0.0 : -1.0;

				const size_t expectedPix = (job.width > 0 && job.height > 0)
					? static_cast<size_t>(job.width) * static_cast<size_t>(job.height)
					: 0u;
				const bool hasU16Pair = (expectedPix > 0u &&
					job.lumaPrevU16 && job.lumaCurU16 &&
					job.lumaPrevU16->size() >= expectedPix && job.lumaCurU16->size() >= expectedPix);
				if (hasU16Pair)
				{
					tfi.residual.lumaPrevU16 = job.lumaPrevU16->data();
					tfi.residual.lumaCurU16 = job.lumaCurU16->data();
				}
				if (job.p7Blocks && job.p7Blocks->gridW > 0 && job.p7Blocks->gridH > 0)
				{
					const CameraModel::BlockData& b = *job.p7Blocks;
					const size_t nBlk = static_cast<size_t>(b.gridW) * static_cast<size_t>(b.gridH);
					const double blkPx = (b.blockSize > 0.0) ? b.blockSize : 16.0;
					tfi.residual.p7GridW = b.gridW;
					tfi.residual.p7GridH = b.gridH;
					tfi.residual.p7BlockSrcPx = blkPx;
					tfi.residual.p7AbsThresholdPx = b.absThresholdPx;
					tfi.residual.p7RelThreshold = b.relThreshold;
					if (b.resX.size() >= nBlk && b.resY.size() >= nBlk)
					{
						tfi.residual.p7BlockResX = b.resX.data();
						tfi.residual.p7BlockResY = b.resY.data();
					}
					if (b.modelX.size() >= nBlk && b.modelY.size() >= nBlk)
					{
						tfi.residual.p7BlockModelX = b.modelX.data();
						tfi.residual.p7BlockModelY = b.modelY.data();
					}
					if (b.label.size() >= nBlk)
					{
						tfi.residual.p7BlockLabels = b.label.data();
						tfi.residual.blockLabels = b.label.data();
					}
					if (b.excluded.size() >= nBlk)
					{
						tfi.residual.p7BlockExcluded = b.excluded.data();
						tfi.residual.blockExcluded = b.excluded.data();
					}
					tfi.residual.guardGridW = b.gridW;
					tfi.residual.guardGridH = b.gridH;
					tfi.residual.guardBlockSrcPx = blkPx;
				}

				FastObjectTracker::TileDispatchSummary tileMeta;
				tileMeta.dispatchedTileCount = job.dispatchedTileCount;
				tileMeta.activeTileCap = job.activeTileCap;
				tileMeta.tilesDroppedCap = job.tilesDroppedCap;
				tileMeta.tileOnlyActive = job.tileOnlyActive;
				tileMeta.activeTilesCapped = job.activeTilesCapped;
				const FastObjectTracker::TileDispatchSummary* metaPtr =
					(job.tileOnlyActive || job.activeTilesCapped || job.dispatchedTileCount > 0u) ? &tileMeta : nullptr;

				FastObjectTrackSet resolved;
				bool published = false;
				{
					std::lock_guard<std::mutex> tlk(trackerMtx_);
					if (job.dormantP7ScoutNoGpu)
					{
						workerTracker_.StepDormantP7ScoutNoGpu(job.cfg, tfi);
					}
					else
					{
						workerTracker_.PushPreExtractedBlobs(
							job.cfg, tfi, job.stageA, job.stageAOk, job.lagFrames, metaPtr,
							job.justWokeFromP7Scout, job.dormantQ4Heartbeat);
					}

					if (job.doResolve)
					{
						TrackerRefinePlanes refinePlanes;
						const TrackerRefinePlanes* refinePtr = nullptr;
						if (!job.causalTwoBack && job.stageAOk && !job.dormantP7ScoutNoGpu &&
							hasU16Pair && job.frameIndex >= 1u &&
							job.lumaPrevSeq == job.resolveTargetFrameIndex &&
							job.resolveTargetFrameIndex + 1u == job.frameIndex)
						{
							refinePlanes.lumaAU16 = job.lumaPrevU16->data();
							refinePlanes.lumaBU16 = job.lumaCurU16->data();
							refinePlanes.width = job.width;
							refinePlanes.height = job.height;
							refinePlanes.planeScale = job.sourceScale;
							refinePlanes.camAToB = job.camPrevToCur;
							refinePlanes.camUsable = job.camPrevUsable;
							refinePlanes.picture = job.picture;
							refinePtr = &refinePlanes;
						}
						workerTracker_.ResolveAt(job.cfg, job.resolveTargetFrameIndex, refinePtr, resolved);
						resolved.diag.asyncQueueDrops = queueDrops_.load(std::memory_order_relaxed);
						published = resolved.hasFrame;
					}
				}

				completedJobs_.fetch_add(1u, std::memory_order_release);

				if (published)
				{
					std::lock_guard<std::mutex> lk(mtx_);
					if (!resetSceneRequested_ && !resetSessionRequested_)
					{
						latestResult_ = resolved;
						hasLatestResult_ = true;
						bool replaced = false;
						for (int i = 0; i < resolvedRingCount_; ++i)
						{
							if (resolvedRing_[i].hasFrame && resolvedRing_[i].frameIndex == resolved.frameIndex)
							{
								resolvedRing_[i] = resolved;
								replaced = true;
								break;
							}
						}
						if (!replaced)
						{
							if (resolvedRingCount_ < kWindowRingCapacity)
							{
								resolvedRing_[resolvedRingCount_++] = resolved;
							}
							else
							{
								for (int i = 0; i < kWindowRingCapacity - 1; ++i)
									resolvedRing_[i] = resolvedRing_[i + 1];
								resolvedRing_[kWindowRingCapacity - 1] = resolved;
							}
						}
					}
				}
			}

			{
				std::lock_guard<std::mutex> lk(mtx_);
				resetInProgress_ = false;
				processing_ = false;
				processingHasResolveTarget_ = false;
				processingResolveTarget_ = 0u;
				processingSceneReset_ = false;
				processingResyncGen_ = 0u;
				cvIdle_.notify_all();
			}
		}
	}
}
