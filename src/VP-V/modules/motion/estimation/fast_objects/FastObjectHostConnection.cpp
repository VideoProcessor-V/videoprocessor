// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectHostConnection.h>

#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectFallbacks.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectSettings.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectSharedCamera.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>
#include <VP-V/modules/repair/grain_split/P10gCpu.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace FastObjects
{
	namespace
	{
		// Acquires shared P9 smoothed camera (preferred) + P7 block data (required for P7 Dormant scout & P8 guard mask).
		// Returns true when a valid record matching `seqTo` was decoded from either P9 or P7.
		bool AcquireSharedCameraRecord(VpSkeleton::SkeletonMemo* memo, uint64_t seqTo, CameraModel::CameraMotion& outRec)
		{
			outRec = CameraModel::CameraMotion{};
			if (memo == nullptr || seqTo == 0u)
				return false;

			bool haveP7 = false;
			CameraModel::CameraMotion p7Rec;
			{
				const VpSkeleton::AcquireResult r7 = memo->Acquire(
					VpSkeleton::kP7CameraFit, seqTo, VpSkeleton::AcquireForm::Cpu);
				if (r7.Ok() && r7.cpu != nullptr && r7.cpuBytes > 0u)
					haveP7 = CameraLink::DecodeRecordPod(r7.cpu, r7.cpuBytes, p7Rec, /*withBlocks=*/true);
			}

			bool haveP9 = false;
			CameraModel::CameraMotion p9Rec;
			{
				const VpSkeleton::AcquireResult r9 = memo->Acquire(
					VpSkeleton::kP9CameraSmoothed, seqTo, VpSkeleton::AcquireForm::Cpu);
				if (r9.Ok() && r9.cpu != nullptr && r9.cpuBytes > 0u)
					haveP9 = CameraLink::DecodeSmoothedPod(r9.cpu, r9.cpuBytes, p9Rec);
			}

			if (haveP9 && p9Rec.valid && CameraLink::Usable(p9Rec))
			{
				outRec = p9Rec;
				if (p9Rec.smoothed && p9Rec.smoothedParams.type != CameraModel::ModelType::None)
					outRec.params = p9Rec.smoothedParams;
				// Attach P7 per-block residuals/labels when P7 decoded the exact same pair.
				if (haveP7 && p7Rec.pairFrom == outRec.pairFrom && p7Rec.pairTo == outRec.pairTo && p7Rec.blocks)
					outRec.blocks = p7Rec.blocks;
				return true;
			}
			if (haveP7)
			{
				outRec = p7Rec;
				return true;
			}
			if (haveP9)
			{
				outRec = p9Rec;
				return true;
			}
			return false;
		}

		// Acquires shared P10g per-block grain variance N_b (codes^2) and normalizes to [0, 1]^2 float variance.
		bool AcquireSharedGrainVariance(VpSkeleton::SkeletonMemo* memo, uint64_t seq, int srcW, int srcH, int sourceBits,
			std::vector<float>& outVar, int& outGridW, int& outGridH)
		{
			outVar.clear();
			outGridW = 0;
			outGridH = 0;
			if (memo == nullptr || seq == 0u || srcW <= 0 || srcH <= 0)
				return false;
			const int gw = (srcW + 15) / 16;
			const int gh = (srcH + 15) / 16;
			const size_t nb = static_cast<size_t>(gw) * static_cast<size_t>(gh);
			if (nb == 0u)
				return false;

			std::vector<double> nbVal, retained, gate, rho1;
			std::string why;
			if (!GrainSplit::LevelCpu::Acquire(memo, seq, nb, nbVal, retained, gate, rho1, why))
				return false;

			const int bits = (sourceBits >= 8 && sourceBits <= 16) ? sourceBits : 10;
			const double fullCode = static_cast<double>((1u << bits) - 1u);
			const double invFullSq = 1.0 / (fullCode * fullCode);

			outVar.resize(nb);
			for (size_t i = 0; i < nb; ++i)
			{
				const double v = nbVal[i] * invFullSq;
				outVar[i] = (std::isfinite(v) && v >= 0.0) ? static_cast<float>(v) : 0.0f;
			}
			outGridW = gw;
			outGridH = gh;
			return true;
		}

		// Derives fade gain/offset between previous and current frames from P4 16-bit half-plane stats.
		void DeriveP4Fade(const Vpv::Skeleton::SceneFacts& sf, bool& outFade, double& outGain, double& outOffset)
		{
			outFade = false;
			outGain = 1.0;
			outOffset = 0.0;
			if (!sf.valid || !sf.fade || sf.prevSpread == 0u || sf.curSpread == 0u)
				return;
			const double gain = static_cast<double>(sf.curSpread) / static_cast<double>(sf.prevSpread);
			if (!std::isfinite(gain) || gain <= 1e-3 || gain >= 1e3)
				return;
			const double prevM = static_cast<double>(sf.prevMean) / 65535.0;
			const double curM = static_cast<double>(sf.curMean) / 65535.0;
			const double offset = curM - gain * prevM;
			if (!std::isfinite(offset))
				return;
			outFade = true;
			outGain = gain;
			outOffset = offset;
		}
	}

	FastObjectHostConnection::FastObjectHostConnection() = default;

	FastObjectHostConnection::~FastObjectHostConnection()
	{
		Release(nullptr);
	}

	bool FastObjectHostConnection::LatestTrackSet(FastObjectTrackSet& out) const
	{
		std::lock_guard<std::mutex> lock(snapshotMutex_);
		if (!hasPublishedTrackSet_)
			return false;
		out = publishedTrackSet_;
		return true;
	}

	bool FastObjectHostConnection::TrackSetForFrame(uint64_t frameIndex, FastObjectTrackSet& out) const
	{
		if (active_.load(std::memory_order_acquire) && frameIndex != 0u &&
			asyncWorker_.TryGetResolvedTrackSet(frameIndex, out) && out.hasFrame)
		{
			return true;
		}
		return LatestTrackSet(out);
	}

	std::string FastObjectHostConnection::StatusShown() const
	{
		std::lock_guard<std::mutex> lock(statusMutex_);
		return statusShown_;
	}

	void FastObjectHostConnection::WithdrawDemand()
	{
		if (declaredHost_ == nullptr)
			return;
		if (Vpv::Skeleton::IExternalDemand* demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand())
			demand->ClearExternalDemand(declaredHost_, this);
		declaredHost_ = nullptr;
		declaredDemand_ = nullptr;
		demandInjected_ = false;
		declaredErasures_ = 0;
	}

	void FastObjectHostConnection::UpdateVramDeclaration()
	{
		const size_t totalBytes = gpu_.AllocatedVramBytes() + uploader_.AllocatedVramBytes();
		if (totalBytes == 0u)
		{
			if (vramDeclared_)
			{
				VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserFastObjects);
				vramDeclared_ = false;
				declaredVramBytes_ = 0;
			}
			return;
		}
		if (!vramDeclared_ || declaredVramBytes_ != totalBytes)
		{
			VpSkeleton::VramUsers::Instance().DeclareFixed(this, VpSkeleton::kUserFastObjects, static_cast<uint64_t>(totalBytes));
			VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserFastObjects, true);
			vramDeclared_ = true;
			declaredVramBytes_ = totalBytes;
		}
	}

	void FastObjectHostConnection::ClearRuntimeBuffers()
	{
		frameCache_.clear();
		frameCache_.shrink_to_fit();
		frameCacheNext_ = 0;
		inFlight_.clear();
		inFlight_.shrink_to_fit();
		inFlightNext_ = 0;
		extractWs_.reset();
		readbackBuf_.reset();
		newestSubmittedFrame_ = 0;
		lastSubmittedSeq_ = 0;
		hasLastSubmittedSeq_ = false;
		prevPushedToWorker_ = 0;
		hasPrevPushedToWorker_ = false;
		lastObservedSeq_ = 0;
		prevObservedSeq_ = 0;
		prev2ObservedSeq_ = 0;
		lastResyncGen_ = 0;
		hasResyncGen_ = false;
		lastSrcW_ = 0;
		lastSrcH_ = 0;
		gpuFailureReason_.clear();
		localTrackSet_ = FastObjectTrackSet{};
	}

	void FastObjectHostConnection::ReleaseAllFallbacks(const FallbackSync& syncFallback)
	{
		if (!fallbacksSynced_)
			return;
		fallbacksSynced_ = false;
		if (!syncFallback)
			return;
		const Config offCfg;
		const FastObjectTrackSet emptySet;
		for (const FallbackCatalog::Decision& d : FallbackDecisions(offCfg, emptySet))
			syncFallback(d);
		syncFallback(FallbackGpu(false, false));
		syncFallback(FallbackAsync(false, false));
	}

	void FastObjectHostConnection::Release(const FallbackSync& syncFallback)
	{
		if (!active_.load(std::memory_order_acquire) &&
			declaredHost_ == nullptr &&
			!vramDeclared_ &&
			device_ == nullptr &&
			!asyncWorker_.IsRunning() &&
			!fallbacksSynced_)
		{
			return;
		}

		active_.store(false, std::memory_order_release);
		asyncWorker_.Stop();
		gpu_.Release();
		uploader_.Release();
		device_ = nullptr;
		UpdateVramDeclaration();
		WithdrawDemand();
		ClearRuntimeBuffers();
		ReleaseAllFallbacks(syncFallback);

		{
			std::lock_guard<std::mutex> lock(snapshotMutex_);
			publishedTrackSet_ = FastObjectTrackSet{};
			hasPublishedTrackSet_ = false;
		}
		{
			std::lock_guard<std::mutex> lock(statusMutex_);
			status_.clear();
			statusShown_.clear();
		}
	}

	void FastObjectHostConnection::OnSettingsApplied(
		const VpvRenderer::Fields* settings,
		bool originalPathway,
		const FallbackSync& syncFallback)
	{
		if (!active_.load(std::memory_order_acquire) && declaredHost_ == nullptr && !vramDeclared_)
			return;
		if (settings == nullptr || originalPathway || !settings->fastObjects)
			Release(syncFallback);
	}

	void FastObjectHostConnection::EnsureDemand(const Frame& f, Vpv::Skeleton::IExternalDemand* demand)
	{
		if (demand == nullptr || f.host == nullptr)
			return;
		const uint64_t erasures = demand->ExternalErasures(f.host);
		if (declaredHost_ == f.host && declaredDemand_ == demand && declaredErasures_ == erasures)
			return;
		if (declaredHost_ != nullptr)
			WithdrawDemand();

		VpSkeleton::ConsumerDecl d;
		d.id = kConsumerId;
		d.name = "fast objects (sports ball tracker)";
		VpSkeleton::AddConsume(d, VpSkeleton::kP1HalfLuma, 2);
		VpSkeleton::AddConsume(d, VpSkeleton::kP4SourceStats, 1);
		VpSkeleton::AddConsume(d, VpSkeleton::kP7CameraFit, 1);
		VpSkeleton::AddConsume(d, VpSkeleton::kP8CameraLabels, 0);
		VpSkeleton::AddConsume(d, VpSkeleton::kP9CameraSmoothed, 1);
		VpSkeleton::AddConsume(d, VpSkeleton::kP10gGrainLevel, 0);

		std::vector<VpSkeleton::ConsumerDecl> consumers;
		consumers.push_back(d);

		const uint64_t before = demand->ExternalErasures(f.host);
		demand->SetRaisingExternalDemand(
			f.host, this, consumers, std::vector<VpSkeleton::ProductId>(), std::string("fast objects"));
		declaredHost_ = f.host;
		declaredDemand_ = demand;
		demandInjected_ = (f.demand != nullptr);
		declaredErasures_ = before;
	}

	bool FastObjectHostConnection::EnsureGpu(ID3D11Device* device)
	{
		if (device == nullptr)
		{
			gpuFailureReason_ = "no D3D11 device available";
			return false;
		}
		if (device_ == device && gpu_.Available())
		{
			gpuFailureReason_.clear();
			return true;
		}
		// SCO-S-3 device-recreate safe: release all COM resources before binding to a new device.
		if (device_ != nullptr && device_ != device)
		{
			gpu_.Release();
			uploader_.Release();
			asyncWorker_.ResetSession();
			inFlight_.clear();
			device_ = nullptr;
			UpdateVramDeclaration();
		}

		std::string why;
		if (!gpu_.Init(device, &why))
		{
			gpuFailureReason_ = why.empty() ? std::string(GpuFailureText(gpu_.LastFailure())) : why;
			gpu_.Release();
			uploader_.Release();
			UpdateVramDeclaration();
			return false;
		}
		if (!uploader_.Init(device, &why))
		{
			gpuFailureReason_ = why.empty() ? "FastObjectGpuUploader init failed" : why;
			gpu_.Release();
			uploader_.Release();
			UpdateVramDeclaration();
			return false;
		}
		device_ = device;
		gpuFailureReason_.clear();
		UpdateVramDeclaration();
		return true;
	}

	FastObjectHostConnection::CachedFrame* FastObjectHostConnection::FindCachedFrame(uint64_t seq)
	{
		if (seq == 0u)
			return nullptr;
		for (CachedFrame& c : frameCache_)
		{
			if (c.valid && c.seq == seq)
				return &c;
		}
		return nullptr;
	}

	FastObjectHostConnection::CachedFrame* FastObjectHostConnection::StoreP1Frame(
		VpSkeleton::SkeletonMemo* memo, uint64_t seq, int srcW, int srcH)
	{
		if (memo == nullptr || seq == 0u)
			return nullptr;
		if (CachedFrame* existing = FindCachedFrame(seq))
			return existing;

		const VpSkeleton::AcquireResult r = memo->Acquire(
			VpSkeleton::kP1HalfLuma, seq, VpSkeleton::AcquireForm::Cpu);
		if (!r.Ok() || r.cpu == nullptr || r.cpuBytes == 0u)
			return nullptr;

		int effSrcW = srcW;
		int effSrcH = srcH;
		int hw = 0;
		int hh = 0;
		if (r.gpu.width > 0u && r.gpu.height > 0u)
		{
			hw = static_cast<int>(r.gpu.width);
			hh = static_cast<int>(r.gpu.height);
			if (effSrcW <= 0) effSrcW = hw * 2;
			if (effSrcH <= 0) effSrcH = hh * 2;
		}
		else if (effSrcW > 0 && effSrcH > 0)
		{
			hw = static_cast<int>(VpUnit::HalfLuma::HalfDim(static_cast<uint32_t>(effSrcW)));
			hh = static_cast<int>(VpUnit::HalfLuma::HalfDim(static_cast<uint32_t>(effSrcH)));
		}
		if (hw <= 0 || hh <= 0)
			return nullptr;

		const size_t nPix = static_cast<size_t>(hw) * static_cast<size_t>(hh);
		if (r.cpuBytes < nPix * sizeof(uint16_t))
			return nullptr;

		if (frameCache_.size() < kFrameCacheSlots)
			frameCache_.resize(kFrameCacheSlots);
		CachedFrame& slot = frameCache_[frameCacheNext_ % kFrameCacheSlots];
		frameCacheNext_ = (frameCacheNext_ + 1u) % kFrameCacheSlots;

		slot.seq = seq;
		slot.halfW = hw;
		slot.halfH = hh;
		slot.srcW = effSrcW;
		slot.srcH = effSrcH;
		slot.halfLuma.resize(nPix);

		const uint16_t* srcU16 = reinterpret_cast<const uint16_t*>(r.cpu);
		constexpr float kInvU16 = 1.0f / 65535.0f;
		for (size_t i = 0; i < nPix; ++i)
			slot.halfLuma[i] = static_cast<float>(srcU16[i]) * kInvU16;
		slot.valid = true;
		return &slot;
	}

	FastObjectHostConnection::InFlightSubmission* FastObjectHostConnection::AllocInFlightSlot(uint64_t frameIndex)
	{
		if (inFlight_.size() < kInFlightSlots)
			inFlight_.resize(kInFlightSlots);
		for (InFlightSubmission& s : inFlight_)
		{
			if (s.valid && s.frameIndex == frameIndex)
				return &s;
		}
		InFlightSubmission& slot = inFlight_[inFlightNext_ % kInFlightSlots];
		inFlightNext_ = (inFlightNext_ + 1u) % kInFlightSlots;
		slot.valid = false;
		return &slot;
	}

	FastObjectHostConnection::InFlightSubmission* FastObjectHostConnection::FindInFlightSlot(uint64_t frameIndex)
	{
		for (InFlightSubmission& s : inFlight_)
		{
			if (s.valid && s.frameIndex == frameIndex)
				return &s;
		}
		return nullptr;
	}

	void FastObjectHostConnection::DrainGpuReadbacks(const Config& cfg, ID3D11DeviceContext* context)
	{
		if (!gpu_.Available() || context == nullptr || gpu_.PendingCount() <= 0)
			return;
		if (!readbackBuf_)
			readbackBuf_ = std::make_unique<GpuReadbackResult>();
		if (!extractWs_)
			extractWs_ = std::make_unique<ResidualWorkspace>();

		while (gpu_.Collect(context, /*wait=*/false, *readbackBuf_))
		{
			const GpuReadbackResult& rb = *readbackBuf_;
			InFlightSubmission* sub = FindInFlightSlot(rb.frameIndex);
			if (sub == nullptr)
				continue;

			ResidualInput cpuIn;
			cpuIn.lumaPrev = sub->lumaPrev.data();
			cpuIn.lumaCur = sub->lumaCur.data();
			cpuIn.lumaNext = sub->lumaNext.data();
			cpuIn.width = sub->halfW;
			cpuIn.height = sub->halfH;
			cpuIn.sourceScale = sub->sourceScale;
			cpuIn.camPrevToCur = sub->camPrevToCur;
			cpuIn.camCurToNext = sub->camCurToNext;
			cpuIn.camPrevUsable = sub->camPrevUsable;
			cpuIn.camNextUsable = sub->camNextUsable;
			cpuIn.camSigmaPx = sub->camSigmaPx;
			cpuIn.picture = sub->picture;
			cpuIn.sceneDiscontinuity = sub->sceneDiscontinuity;
			cpuIn.causalTwoBack = sub->causalTwoBack;
			cpuIn.dtFromPrevSec = sub->dtFromPrevSec;
			cpuIn.fadePrev = sub->fadePrev;
			cpuIn.fadeGainPrev = sub->fadeGainPrev;
			cpuIn.fadeOffsetPrev = sub->fadeOffsetPrev;
			cpuIn.fadeNext = sub->fadeNext;
			cpuIn.fadeGainNext = sub->fadeGainNext;
			cpuIn.fadeOffsetNext = sub->fadeOffsetNext;
			if (!sub->grainVar.empty() && sub->grainGridW > 0 && sub->grainGridH > 0)
			{
				cpuIn.grainVarMap = sub->grainVar.data();
				cpuIn.grainGridW = sub->grainGridW;
				cpuIn.grainGridH = sub->grainGridH;
				cpuIn.grainBlockSrcPx = sub->grainBlockSrcPx;
				cpuIn.uniformGrainSigma = -1.0;
			}
			if (!sub->guardGrid.empty() && sub->guardGridW > 0 && sub->guardGridH > 0)
			{
				cpuIn.prebuiltGuardGrid = sub->guardGrid.data();
				cpuIn.guardGridW = sub->guardGridW;
				cpuIn.guardGridH = sub->guardGridH;
				cpuIn.guardBlockSrcPx = sub->guardBlockSrcPx;
			}

			ResidualOutput stageA;
			const bool stageAOk = ExtractBlobsFromGpuCells(cfg, cpuIn, rb, *extractWs_, stageA);

			AsyncStageBJob job;
			job.cfg = cfg;
			job.frameIndex = sub->frameIndex;
			job.timestampSec = sub->timestampSec;
			job.dtFromPrevSec = sub->dtFromPrevSec;
			job.resyncGeneration = sub->resyncGeneration;
			job.pairVectorsValid = sub->pairVectorsValid;
			job.repeatOfPrevious = sub->repeatOfPrevious;
			job.camPrevToCur = sub->camPrevToCur;
			job.camCurToNext = sub->camCurToNext;
			job.camPrevUsable = sub->camPrevUsable;
			job.camNextUsable = sub->camNextUsable;
			job.camSigmaPx = sub->camSigmaPx;
			job.picture = sub->picture;
			job.width = sub->halfW;
			job.height = sub->halfH;
			job.sourceScale = sub->sourceScale;
			job.sceneDiscontinuity = sub->sceneDiscontinuity;
			job.causalTwoBack = sub->causalTwoBack;
			job.hasSharedNoise = sub->hasSharedNoise;
			job.stageA = stageA;
			job.stageAOk = stageAOk;
			job.lagFrames = (newestSubmittedFrame_ > sub->frameIndex)
				? static_cast<uint32_t>((std::min)<uint64_t>(newestSubmittedFrame_ - sub->frameIndex, 0xFFFFFFFFull))
				: 0u;
			job.dispatchedTileCount = rb.dispatchedTileCount;
			job.activeTileCap = rb.activeTileCap;
			job.tilesDroppedCap = rb.tilesDroppedCap;
			job.tileOnlyActive = rb.tileOnlyActive;
			job.activeTilesCapped = rb.activeTilesCapped;

			// Audit H1 / L5: resolve the previous frame when bidirectional look-ahead is active so
			// it has its (t+1) observation in the ring (Valid possible); in causal mode resolve current (at most Predicted).
			if (sub->causalTwoBack || !stageAOk)
			{
				job.doResolve = true;
				job.resolveTargetFrameIndex = sub->frameIndex;
			}
			else if (hasPrevPushedToWorker_ && prevPushedToWorker_ < sub->frameIndex)
			{
				job.doResolve = true;
				job.resolveTargetFrameIndex = prevPushedToWorker_;
			}
			else
			{
				job.doResolve = true;
				job.resolveTargetFrameIndex = sub->frameIndex;
			}

			(void)asyncWorker_.SubmitStageBJob(job);
			prevPushedToWorker_ = sub->frameIndex;
			hasPrevPushedToWorker_ = true;
			sub->valid = false;
		}
	}

	void FastObjectHostConnection::PublishSnapshotAndStatus(
		const Config& cfg,
		uint64_t targetSeq,
		const FallbackSync& syncFallback,
		bool skeletonMissing)
	{
		FastObjectTrackSet latest;
		bool haveLatest = false;
		if (targetSeq != 0u && asyncWorker_.TryGetResolvedTrackSet(targetSeq, latest) && latest.hasFrame)
			haveLatest = true;
		else if (asyncWorker_.TryGetLatestTrackSet(latest) && latest.hasFrame)
			haveLatest = true;

		if (haveLatest)
			localTrackSet_ = latest;

		{
			std::lock_guard<std::mutex> lock(snapshotMutex_);
			publishedTrackSet_ = localTrackSet_;
			hasPublishedTrackSet_ = localTrackSet_.hasFrame;
		}

		std::string line;
		if (localTrackSet_.hasFrame)
		{
			line = localTrackSet_.FormatStatus();
		}
		else if (skeletonMissing)
		{
			line = "fast_objects: paused (skeleton unavailable)";
		}
		else if (!gpuFailureReason_.empty())
		{
			line = "fast_objects: paused (gpu: " + gpuFailureReason_ + ")";
		}
		else
		{
			line = "fast_objects: warming up (waiting for shared frames)";
		}
		if (!gpuFailureReason_.empty() && line.find(gpuFailureReason_) == std::string::npos)
			line += " | gpu: " + gpuFailureReason_;

		status_ = line;
		{
			std::lock_guard<std::mutex> lock(statusMutex_);
			if (statusShown_ != status_)
				statusShown_ = status_;
		}

		if (syncFallback)
		{
			fallbacksSynced_ = true;
			for (const FallbackCatalog::Decision& d : FallbackDecisions(cfg, localTrackSet_))
				syncFallback(d);
			syncFallback(FallbackGpu(true, !gpuFailureReason_.empty(), gpuFailureReason_));
			const uint32_t drops = asyncWorker_.QueueDrops();
			const bool asyncDegraded = skeletonMissing || drops > 0u;
			std::string asyncWhy;
			if (skeletonMissing)
				asyncWhy = "skeleton external demand unavailable";
			else if (drops > 0u)
				asyncWhy = "async Stage B worker dropped " + std::to_string(drops) + " job(s)";
			syncFallback(FallbackAsync(true, asyncDegraded, asyncWhy));
		}
	}

	void FastObjectHostConnection::OnFrameLive(const Frame& f)
	{
		if (IsOffOrOriginal(f))
		{
			Release(f.syncFallback);
			return;
		}

		Config cfg = ConfigFromSettings(*f.settings);
		cfg.lumaBitDepth = (f.sourceBits >= 8 && f.sourceBits <= 16) ? f.sourceBits : 10;
		if (!cfg.enabled || cfg.originalPathway)
		{
			Release(f.syncFallback);
			return;
		}

		active_.store(true, std::memory_order_release);

		// Session reset on source resolution change or resync epoch jump.
		if (f.sourceWidth > 0 && f.sourceHeight > 0 &&
			(lastSrcW_ != 0 && (lastSrcW_ != f.sourceWidth || lastSrcH_ != f.sourceHeight)))
		{
			asyncWorker_.ResetSession();
			frameCache_.clear();
			inFlight_.clear();
			hasPrevPushedToWorker_ = false;
			lastObservedSeq_ = prevObservedSeq_ = prev2ObservedSeq_ = 0;
		}
		if (f.sourceWidth > 0 && f.sourceHeight > 0)
		{
			lastSrcW_ = f.sourceWidth;
			lastSrcH_ = f.sourceHeight;
		}
		if (hasResyncGen_ && f.resyncGeneration != lastResyncGen_)
		{
			asyncWorker_.ResetScene();
			inFlight_.clear();
			hasPrevPushedToWorker_ = false;
		}
		lastResyncGen_ = f.resyncGeneration;
		hasResyncGen_ = true;

		Vpv::Skeleton::IExternalDemand* demand = f.demand != nullptr ? f.demand : Vpv::Skeleton::Demand();
		if (demand == nullptr || f.host == nullptr)
		{
			PublishSnapshotAndStatus(cfg, f.seq, f.syncFallback, /*skeletonMissing=*/true);
			return;
		}

		EnsureDemand(f, demand);
		if (!asyncWorker_.IsRunning())
			asyncWorker_.Start();

		const bool gpuOk = EnsureGpu(f.device) && f.context != nullptr;
		if (gpuOk)
			DrainGpuReadbacks(cfg, f.context);

		// Deduplicate repeated present calls of the same source sequence.
		if (f.seq == 0u || (hasLastSubmittedSeq_ && f.seq == lastSubmittedSeq_))
		{
			PublishSnapshotAndStatus(cfg, f.seq, f.syncFallback, /*skeletonMissing=*/false);
			return;
		}

		const Vpv::Skeleton::FrameMemo fm = demand->MemoFor(f.host, f.seq);
		if (!fm.Valid())
		{
			PublishSnapshotAndStatus(cfg, f.seq, f.syncFallback, /*skeletonMissing=*/false);
			return;
		}

		// Acquire & cache current P1 half-luma frame (and optional look-ahead frame if present in memo).
		CachedFrame* curP1 = StoreP1Frame(fm.memo.get(), f.seq, f.sourceWidth, f.sourceHeight);
		const uint64_t nextCandidate = (f.nextSeq != 0u && f.nextSeq != f.seq)
			? f.nextSeq
			: (fm.haveNext && fm.nextSeq != 0u && fm.nextSeq != f.seq ? fm.nextSeq : 0u);
		CachedFrame* nextP1 = nextCandidate != 0u
			? StoreP1Frame(fm.memo.get(), nextCandidate, f.sourceWidth, f.sourceHeight)
			: nullptr;

		// Track recent observed sequences for prev / prev2 lookup.
		if (f.seq != lastObservedSeq_)
		{
			prev2ObservedSeq_ = prevObservedSeq_;
			prevObservedSeq_ = lastObservedSeq_;
			lastObservedSeq_ = f.seq;
		}

		CachedFrame* prevP1 = prevObservedSeq_ != 0u ? FindCachedFrame(prevObservedSeq_) : nullptr;
		if (prevP1 == nullptr && prevObservedSeq_ != 0u)
			prevP1 = StoreP1Frame(fm.memo.get(), prevObservedSeq_, f.sourceWidth, f.sourceHeight);

		CachedFrame* prev2P1 = prev2ObservedSeq_ != 0u ? FindCachedFrame(prev2ObservedSeq_) : nullptr;
		if (prev2P1 == nullptr && prev2ObservedSeq_ != 0u)
			prev2P1 = StoreP1Frame(fm.memo.get(), prev2ObservedSeq_, f.sourceWidth, f.sourceHeight);

		// Choose bidirectional (prev, cur, next) when look-ahead P1 is ready; else causal two-back (prev, cur, prev2).
		bool causalTwoBack = false;
		CachedFrame* thirdP1 = nullptr;
		uint64_t thirdSeq = 0;
		if (nextP1 != nullptr && prevP1 != nullptr && curP1 != nullptr &&
			nextP1->halfW == curP1->halfW && nextP1->halfH == curP1->halfH &&
			prevP1->halfW == curP1->halfW && prevP1->halfH == curP1->halfH)
		{
			causalTwoBack = false;
			thirdP1 = nextP1;
			thirdSeq = nextCandidate;
		}
		else if (prev2P1 != nullptr && prevP1 != nullptr && curP1 != nullptr &&
			prev2P1->halfW == curP1->halfW && prev2P1->halfH == curP1->halfH &&
			prevP1->halfW == curP1->halfW && prevP1->halfH == curP1->halfH)
		{
			causalTwoBack = true;
			thirdP1 = prev2P1;
			thirdSeq = prev2ObservedSeq_;
		}

		if (curP1 == nullptr || prevP1 == nullptr || thirdP1 == nullptr)
		{
			PublishSnapshotAndStatus(cfg, f.seq, f.syncFallback, /*skeletonMissing=*/false);
			return;
		}

		lastSubmittedSeq_ = f.seq;
		hasLastSubmittedSeq_ = true;

		// Acquire P4 scene facts (cut / flash / fade / active picture).
		Vpv::Skeleton::SceneFacts sf;
		(void)demand->SceneFactsOf(f.host, f.seq, sf);
		const bool sceneDiscontinuity = sf.valid && (sf.cut || sf.flash);

		CameraModel::Rect picture;
		const int srcW = curP1->srcW > 0 ? curP1->srcW : curP1->halfW * 2;
		const int srcH = curP1->srcH > 0 ? curP1->srcH : curP1->halfH * 2;
		if (sf.valid && sf.rectFound && sf.rectX1 > sf.rectX0 && sf.rectY1 > sf.rectY0)
		{
			picture.left = (std::max)(0, static_cast<int>(sf.rectX0 * 2u));
			picture.top = (std::max)(0, static_cast<int>(sf.rectY0 * 2u));
			picture.right = (std::min)(srcW, static_cast<int>(sf.rectX1 * 2u));
			picture.bottom = (std::min)(srcH, static_cast<int>(sf.rectY1 * 2u));
		}
		if (picture.Empty())
		{
			picture.left = 0;
			picture.top = 0;
			picture.right = srcW;
			picture.bottom = srcH;
		}

		bool fadePrev = false;
		double fadeGainPrev = 1.0, fadeOffsetPrev = 0.0;
		DeriveP4Fade(sf, fadePrev, fadeGainPrev, fadeOffsetPrev);

		// Acquire shared camera records (P9 smoothed + P7 blocks).
		CameraModel::CameraMotion prevCam, secondCam;
		const bool havePrevCam = AcquireSharedCameraRecord(fm.memo.get(), f.seq, prevCam);
		const uint64_t secondCamTo = causalTwoBack ? prevObservedSeq_ : thirdSeq;
		const uint64_t secondCamFrom = causalTwoBack ? prev2ObservedSeq_ : f.seq;
		const bool haveSecondCam = AcquireSharedCameraRecord(fm.memo.get(), secondCamTo, secondCam);

		ResidualInput cpuIn;
		cpuIn.lumaPrev = prevP1->halfLuma.data();
		cpuIn.lumaCur = curP1->halfLuma.data();
		cpuIn.lumaNext = thirdP1->halfLuma.data();
		cpuIn.width = curP1->halfW;
		cpuIn.height = curP1->halfH;
		cpuIn.sourceScale = (curP1->halfW > 0 && srcW > 0)
			? static_cast<float>(srcW) / static_cast<float>(curP1->halfW)
			: 2.0f;
		cpuIn.picture = picture;
		cpuIn.sceneDiscontinuity = sceneDiscontinuity;
		cpuIn.causalTwoBack = causalTwoBack;
		cpuIn.dtFromPrevSec = f.dtFromPrevSec;
		cpuIn.fadePrev = fadePrev;
		cpuIn.fadeGainPrev = fadeGainPrev;
		cpuIn.fadeOffsetPrev = fadeOffsetPrev;

		(void)ApplySharedCamera(
			havePrevCam ? &prevCam : nullptr, prevObservedSeq_, f.seq,
			haveSecondCam ? &secondCam : nullptr, secondCamFrom, secondCamTo,
			cpuIn);

		if (cpuIn.p7GridW > 0 && cpuIn.p7GridH > 0)
		{
			cpuIn.blockLabels = cpuIn.p7BlockLabels;
			cpuIn.blockExcluded = cpuIn.p7BlockExcluded;
			cpuIn.guardGridW = cpuIn.p7GridW;
			cpuIn.guardGridH = cpuIn.p7GridH;
			cpuIn.guardBlockSrcPx = cpuIn.p7BlockSrcPx;
		}

		// Acquire shared P10g grain variance (production strictly requires shared noise; no silent MAD fallback).
		std::vector<float> grainVar;
		int grainW = 0, grainH = 0;
		const bool hasSharedNoise = AcquireSharedGrainVariance(
			fm.memo.get(), f.seq, srcW, srcH, cfg.lumaBitDepth, grainVar, grainW, grainH);
		if (hasSharedNoise)
		{
			cpuIn.grainVarMap = grainVar.data();
			cpuIn.grainGridW = grainW;
			cpuIn.grainGridH = grainH;
			cpuIn.grainBlockSrcPx = 16.0;
			cpuIn.uniformGrainSigma = -1.0;
		}

		const bool cameraUsable = cpuIn.camPrevUsable && cpuIn.camNextUsable;
		const bool hardAbstain = !f.pairVectorsValid || f.repeatOfPrevious || sceneDiscontinuity ||
			!cameraUsable || !hasSharedNoise || !(f.dtFromPrevSec > 0.0) || !gpuOk;

		if (hardAbstain)
		{
			// Submit an abstain Stage B job directly (0 GPU dispatches wasted) so diagnostics & fallbacks are visible.
			AsyncStageBJob job;
			job.cfg = cfg;
			job.frameIndex = f.seq;
			job.timestampSec = f.timestampSec;
			job.dtFromPrevSec = f.dtFromPrevSec;
			job.resyncGeneration = f.resyncGeneration;
			job.pairVectorsValid = f.pairVectorsValid;
			job.repeatOfPrevious = f.repeatOfPrevious;
			job.camPrevToCur = cpuIn.camPrevToCur;
			job.camCurToNext = cpuIn.camCurToNext;
			job.camPrevUsable = cpuIn.camPrevUsable;
			job.camNextUsable = cpuIn.camNextUsable;
			job.camSigmaPx = cpuIn.camSigmaPx;
			job.picture = cpuIn.picture;
			job.width = cpuIn.width;
			job.height = cpuIn.height;
			job.sourceScale = cpuIn.sourceScale;
			job.sceneDiscontinuity = sceneDiscontinuity;
			job.causalTwoBack = causalTwoBack;
			job.hasSharedNoise = hasSharedNoise;
			job.stageAOk = false;
			if (!cameraUsable) job.stageA.abstainReason |= AbstainReason::NoUsableCamera;
			if (!hasSharedNoise) job.stageA.abstainReason |= AbstainReason::NoSharedNoise;
			if (sceneDiscontinuity) job.stageA.abstainReason |= AbstainReason::SceneDiscontinuity;
			if (causalTwoBack) job.stageA.abstainReason |= AbstainReason::CausalNoLookAhead;
			if (!f.pairVectorsValid) job.stageA.abstainReason |= AbstainReason::VectorsInvalid;
			if (f.repeatOfPrevious) job.stageA.abstainReason |= AbstainReason::RepeatFrame;
			if (!(f.dtFromPrevSec > 0.0)) job.stageA.abstainReason |= AbstainReason::UnknownPairDuration;
			job.doResolve = true;
			job.resolveTargetFrameIndex = f.seq;
			(void)asyncWorker_.SubmitStageBJob(job);
			prevPushedToWorker_ = f.seq;
			hasPrevPushedToWorker_ = true;
			PublishSnapshotAndStatus(cfg, f.seq, f.syncFallback, /*skeletonMissing=*/false);
			return;
		}

		// Upload triplet + shared P10g grain + guard map and submit async GPU Stage A pass.
		GpuResidualInput gpuIn;
		std::string uploadWhy;
		if (!uploader_.Upload(f.context, cfg, cpuIn, gpuIn, &uploadWhy))
		{
			gpuFailureReason_ = uploadWhy.empty() ? "FastObjectGpuUploader::Upload failed" : uploadWhy;
			UpdateVramDeclaration();
			PublishSnapshotAndStatus(cfg, f.seq, f.syncFallback, /*skeletonMissing=*/false);
			return;
		}
		gpuIn.writeZMap = false;
		gpuIn.writeCellGrid = false;
		gpuIn.forceLumaOnly = true;

		if (!gpu_.Submit(f.context, cfg, gpuIn, f.seq))
		{
			if (gpu_.LastFailure() != GpuFailure::None)
			{
				gpuFailureReason_ = gpu_.LastError().empty()
					? std::string(GpuFailureText(gpu_.LastFailure()))
					: gpu_.LastError();
			}
			UpdateVramDeclaration();
			PublishSnapshotAndStatus(cfg, f.seq, f.syncFallback, /*skeletonMissing=*/false);
			return;
		}

		gpuFailureReason_.clear();
		UpdateVramDeclaration();

		// Store value-copied submission state for asynchronous GPU readback extraction.
		InFlightSubmission* slot = AllocInFlightSlot(f.seq);
		slot->frameIndex = f.seq;
		slot->causalTwoBack = causalTwoBack;
		slot->hasSharedNoise = hasSharedNoise;
		slot->timestampSec = f.timestampSec;
		slot->dtFromPrevSec = f.dtFromPrevSec;
		slot->resyncGeneration = f.resyncGeneration;
		slot->pairVectorsValid = f.pairVectorsValid;
		slot->repeatOfPrevious = f.repeatOfPrevious;
		slot->sceneDiscontinuity = sceneDiscontinuity;
		slot->halfW = cpuIn.width;
		slot->halfH = cpuIn.height;
		slot->sourceScale = cpuIn.sourceScale;
		slot->camPrevToCur = cpuIn.camPrevToCur;
		slot->camCurToNext = cpuIn.camCurToNext;
		slot->camPrevUsable = cpuIn.camPrevUsable;
		slot->camNextUsable = cpuIn.camNextUsable;
		slot->camSigmaPx = cpuIn.camSigmaPx;
		slot->picture = cpuIn.picture;
		slot->fadePrev = fadePrev;
		slot->fadeGainPrev = fadeGainPrev;
		slot->fadeOffsetPrev = fadeOffsetPrev;
		slot->fadeNext = false;
		slot->fadeGainNext = 1.0;
		slot->fadeOffsetNext = 0.0;
		slot->grainGridW = grainW;
		slot->grainGridH = grainH;
		slot->grainBlockSrcPx = 16.0;
		slot->guardGridW = cpuIn.guardGridW;
		slot->guardGridH = cpuIn.guardGridH;
		slot->guardBlockSrcPx = cpuIn.guardBlockSrcPx;
		slot->lumaPrev = prevP1->halfLuma;
		slot->lumaCur = curP1->halfLuma;
		slot->lumaNext = thirdP1->halfLuma;
		slot->grainVar = std::move(grainVar);
		if (uploader_.LastGuardGrid() != nullptr && uploader_.LastGuardGridSize() > 0u)
		{
			slot->guardGrid.assign(
				uploader_.LastGuardGrid(),
				uploader_.LastGuardGrid() + uploader_.LastGuardGridSize());
		}
		else
		{
			slot->guardGrid.clear();
		}
		slot->valid = true;
		newestSubmittedFrame_ = f.seq;

		// Poll once non-blocking after submit in case an earlier slot retired.
		DrainGpuReadbacks(cfg, f.context);
		PublishSnapshotAndStatus(cfg, f.seq, f.syncFallback, /*skeletonMissing=*/false);
	}
}
