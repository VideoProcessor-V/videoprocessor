// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "MotionAheadProducer.h"

#include <DebugLog.h>
#include "ProducerJobs.h"
#include <VP-V/core/PassTimerInbox.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/P1EngineHalf.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/GpuAttribution.h>

#include <dxgi.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

#pragma comment(lib, "d3d11.lib")

namespace MotionAhead
{
	void FlowGlobal(const std::vector<int16_t>& vectors, const std::vector<uint8_t>& costs, int gridW, int gridH,
		float global[4], float second[4], bool general, const int activeRect[4])
	{
		// Units: one engine cell (4 half-size px) = one 1/8-size texel; votes in half texels.
		const int kRange = FlowVoteRange(gridH, general);   // +-40 texels up to 2160 lines (D1 searches +-32)
		const int kBins = 4 * kRange + 1;                   // half-texel bins
		global[0] = global[1] = 0.0f;
		global[2] = 1.0f;
		global[3] = 1.0f;
		second[0] = second[1] = second[2] = second[3] = 0.0f;
		const size_t totalCells = static_cast<size_t>(gridW) * gridH;
		if (gridW <= 0 || gridH <= 0 || vectors.size() < totalCells * 2 || costs.size() < totalCells)
			return;
		// F89: skip black-bar cells outside the shared P4 active-picture rectangle when provided.
		int rx0 = 0, ry0 = 0, rx1 = gridW, ry1 = gridH;
		if (activeRect != nullptr && activeRect[0] >= 0 && activeRect[1] >= 0 && activeRect[2] <= gridW && activeRect[3] <= gridH &&
			activeRect[2] > activeRect[0] && activeRect[3] > activeRect[1])
		{
			rx0 = activeRect[0];
			ry0 = activeRect[1];
			rx1 = activeRect[2];
			ry1 = activeRect[3];
		}
		const size_t cells = static_cast<size_t>(rx1 - rx0) * static_cast<size_t>(ry1 - ry0);
		// Confident cells: cost at or below the active region's median (exact 0-based rank cells / 2 via 256-bin stack histogram, zero heap copy).
		uint32_t hist[256] = {};
		for (int y = ry0; y < ry1; ++y)
			for (int x = rx0; x < rx1; ++x)
				++hist[costs[static_cast<size_t>(y) * gridW + x]];
		uint8_t costLimit = 255;
		for (size_t c = 0, acc = 0, target = cells / 2; c < 256; ++c)
		{
			if ((acc += hist[c]) > target)
			{
				costLimit = static_cast<uint8_t>(c);
				break;
			}
		}
		struct VoteScratch
		{
			std::vector<int> votes;
			std::vector<uint32_t> touched;
		};
		thread_local VoteScratch scratch;
		const size_t gridSize = static_cast<size_t>(kBins) * static_cast<size_t>(kBins);
		if (scratch.votes.size() < gridSize)
			scratch.votes.resize(gridSize, 0);
		scratch.touched.clear();
		struct ScratchZeroGuard
		{
			VoteScratch& s;
			explicit ScratchZeroGuard(VoteScratch& v) : s(v) {}
			~ScratchZeroGuard()
			{
				for (uint32_t idx : s.touched)
					s.votes[idx] = 0;
				s.touched.clear();
			}
		} zeroGuard(scratch);
		long confident = 0;
		const int binOffset = 2 * kRange;
		for (int y = ry0; y < ry1; ++y)
			for (int x = rx0; x < rx1; ++x)
			{
				const size_t i = static_cast<size_t>(y) * gridW + x;
				if (costs[i] > costLimit)
					continue;
				const int bx = FlowGlobalBinOf(vectors[i * 2]) + binOffset;
				const int by = FlowGlobalBinOf(vectors[i * 2 + 1]) + binOffset;
				if (bx < 0 || by < 0 || bx >= kBins || by >= kBins)
					continue;
				const uint32_t idx = static_cast<uint32_t>(static_cast<size_t>(by) * kBins + bx);
				if (scratch.votes[idx]++ == 0)
					scratch.touched.push_back(idx);
				++confident;
			}
		if (confident == 0 || confident < static_cast<long>(cells / 10))
			return;   // too few to judge: ambiguous (none: no 0/0, audit 2026-10-16)
		std::sort(scratch.touched.begin(), scratch.touched.end());
		// The 3 x 3 summed vote (a texel-and-a-half window): its peak, then away from it.
		auto window = [&](int bx, int by) {
			int s = 0;
			for (int dy = -1; dy <= 1; ++dy)
				for (int dx = -1; dx <= 1; ++dx)
				{
					const int x = bx + dx;
					const int y = by + dy;
					if (x >= 0 && y >= 0 && x < kBins && y < kBins)
						s += scratch.votes[static_cast<size_t>(y) * kBins + x];
				}
			return s;
		};
		int best = -1, bestX = 0, bestY = 0;
		for (uint32_t idx : scratch.touched)
		{
			const int y = static_cast<int>(idx / static_cast<uint32_t>(kBins));
			const int x = static_cast<int>(idx - static_cast<uint32_t>(y) * static_cast<uint32_t>(kBins));
			const int s = window(x, y);
			if (s > best)
			{
				best = s;
				bestX = x;
				bestY = y;
			}
		}
		// Refine: the mean of the confident cells within one texel of the peak.
		const double px = (bestX - binOffset) / 2.0;
		const double py = (bestY - binOffset) / 2.0;
		double sx = 0.0, sy = 0.0;
		long close = 0;
		for (int y = ry0; y < ry1; ++y)
		{
			for (int x = rx0; x < rx1; ++x)
			{
				const size_t i = static_cast<size_t>(y) * static_cast<size_t>(gridW) + static_cast<size_t>(x);
				if (costs[i] > costLimit)
					continue;
				const double vx = vectors[i * 2] / 32.0 / 4.0;
				const double vy = vectors[i * 2 + 1] / 32.0 / 4.0;
				if (std::fabs(vx - px) <= 1.0 && std::fabs(vy - py) <= 1.0)
				{
					sx += vx;
					sy += vy;
					++close;
				}
			}
		}
		const double share = static_cast<double>(close) / confident;
		// Half-texel steps, as D1's.
		global[0] = static_cast<float>(std::round((close ? sx / close : px) * 2.0) / 2.0);
		global[1] = static_cast<float>(std::round((close ? sy / close : py) * 2.0) / 2.0);
		// Ambiguity on D1's scale (consumers use < 0.9): 1.05 - 1.5 x share, so a tenth of the
		// confident cells agreeing = 0.9 (usable above that) and 70 % or more = 0.05.
		global[2] = static_cast<float>((std::min)(1.0, (std::max)(0.05, 1.05 - share * 0.45 / 0.3)));
		// The second layer: the best window more than a texel from the first.
		int secondBest = 0, sxBin = 0, syBin = 0;
		for (uint32_t idx : scratch.touched)
		{
			const int y = static_cast<int>(idx / static_cast<uint32_t>(kBins));
			const int x = static_cast<int>(idx - static_cast<uint32_t>(y) * static_cast<uint32_t>(kBins));
			if (std::abs(x - bestX) <= 2 && std::abs(y - bestY) <= 2)
				continue;
			const int s = window(x, y);
			if (s > secondBest)
			{
				secondBest = s;
				sxBin = x;
				syBin = y;
			}
		}
		if (secondBest > 0 && secondBest >= confident / 10)
		{
			second[0] = static_cast<float>((sxBin - binOffset) / 2.0);
			second[1] = static_cast<float>((syBin - binOffset) / 2.0);
			second[3] = 1.0f;
		}
	}

	void FlowGlobals(Flow& flow, bool general)
	{
		const int* rect = flow.hasActiveRect ? flow.activeRect : nullptr;
		FlowGlobal(flow.forward, flow.forwardCost, flow.gridW, flow.gridH, flow.global[0], flow.second[0], general, rect);
		FlowGlobal(flow.backward, flow.backwardCost, flow.gridW, flow.gridH, flow.global[1], flow.second[1], general, rect);
		flow.globalSet = true;
		flow.globalGeneral = general;
	}

	void FlowExtras(Flow& flow, bool computeBackward)
	{
		flow.blocksX = (flow.halfW + Flow::kBlockPx - 1) / Flow::kBlockPx;
		flow.blocksY = (flow.halfH + Flow::kBlockPx - 1) / Flow::kBlockPx;
		if (!OpticalFlowTrust::CostWeights(flow.forwardCost, flow.gridW, flow.gridH, NvOpticalFlow::Engine::Grid,
				Flow::kBlockPx, flow.blocksX, flow.blocksY, flow.costWeight))
			flow.costWeight.clear();
		if (!OpticalFlowTrust::FbError(flow.forward, flow.backward, flow.gridW, flow.gridH, NvOpticalFlow::Engine::Grid, flow.fbError))
			flow.fbError.clear();
		if (computeBackward)
		{
			if (!OpticalFlowTrust::CostWeights(flow.backwardCost, flow.gridW, flow.gridH, NvOpticalFlow::Engine::Grid,
					Flow::kBlockPx, flow.blocksX, flow.blocksY, flow.costWeightBackward))
				flow.costWeightBackward.clear();
			if (!OpticalFlowTrust::FbError(flow.backward, flow.forward, flow.gridW, flow.gridH, NvOpticalFlow::Engine::Grid, flow.fbErrorBackward))
				flow.fbErrorBackward.clear();
		}
		else
		{
			flow.costWeightBackward.clear();
			flow.fbErrorBackward.clear();
		}
	}

	namespace Pipeline
	{
		bool OrderedPublishGate::Accept(uint64_t generation, uint64_t fromSeq, uint64_t toSeq)
		{
			if (toSeq <= fromSeq)
				return false;
			std::lock_guard<std::mutex> lock(mutex_);
			if (!haveGeneration_ || generation != generation_)
			{
				if (haveGeneration_ && generation < generation_)
					return false;
				haveGeneration_ = true;
				generation_ = generation;
				havePublished_ = true;
				lastTo_ = toSeq;
				return true;
			}
			if (havePublished_ && toSeq <= lastTo_)
				return false;
			havePublished_ = true;
			lastTo_ = toSeq;
			return true;
		}
		void OrderedPublishGate::Reset()
		{
			std::lock_guard<std::mutex> lock(mutex_);
			haveGeneration_ = false;
			generation_ = 0;
			havePublished_ = false;
			lastTo_ = 0;
		}
		void OrderedPublishGate::SetGeneration(uint64_t generation)
		{
			std::lock_guard<std::mutex> lock(mutex_);
			haveGeneration_ = true;
			generation_ = generation;
			havePublished_ = false;
			lastTo_ = 0;
		}
		uint64_t OrderedPublishGate::Generation() const
		{
			std::lock_guard<std::mutex> lock(mutex_);
			return generation_;
		}
		uint64_t OrderedPublishGate::LastPublishedTo() const { std::lock_guard<std::mutex> lock(mutex_); return lastTo_; }
		bool OrderedPublishGate::HasPublished() const { std::lock_guard<std::mutex> lock(mutex_); return havePublished_; }
	}

	namespace
	{
		// MAP-RGB-LUMA-PROXY (OD 11-15 11:11 (3)): no private RGB decode here any more. The (R + 2G + B) / 4 proxy luma and its
		// R12B / R12L / r210 / BGRA readers are gone; RGB and full-range YCbCr read the frame's shared luma plane
		// (AnalysisLumaSource::SharedLumaRow / Sample, the one decoder the lane's P1 is built from).
	}

	bool HalfLuma8(const VpvAnalysisLumaSource& source, std::vector<uint8_t>& out, int& halfW, int& halfH, HalfLumaPool* pool) // PRECISION-OK NVOF-8BIT: thin forwarder to P1 lane owner ComputeEngine8Half
	{
		return VpLaneProducts::ComputeEngine8Half(source, out, halfW, halfH, pool);
	}

	Producer::Producer()
		: p1ReleasedCount(0), p1MissSkippedCount(0), stoppingAtomic(false)
	{
		// Camfix R1: the temporal hints are OFF by default (owner 2026-11-12 04:52, doc 91 A/H, register 115 #40); the diagnostic
		// opt-in VP_NVOF_TEMPORAL_HINTS=1 (exactly "1") turns them on, and Ctrl+I shows it while it is in force.
		char value[8] = {};
		const DWORD n = GetEnvironmentVariableA("VP_NVOF_TEMPORAL_HINTS", value, static_cast<DWORD>(sizeof(value)));
		if (n == 1 && value[0] == '1')
		{
			hintsCamera.store(true, std::memory_order_release);
			DebugLog::Log("Motion ahead: NVOF temporal hints ON for the camera fit (VP_NVOF_TEMPORAL_HINTS=1, diagnostic opt-in)");
		}
		// R6 (0a): async extras overlap is OFF by default; VP_R6_ASYNC_EXTRAS=1 enables it for 4K throughput evaluation.
		char r6Val[8] = {};
		const DWORD r6N = GetEnvironmentVariableA("VP_R6_ASYNC_EXTRAS", r6Val, static_cast<DWORD>(sizeof(r6Val)));
		if (r6N == 1 && r6Val[0] == '1')
		{
			r6AsyncExtras.store(true, std::memory_order_release);
			DebugLog::Log("Motion ahead: R6 async extras overlap ON (VP_R6_ASYNC_EXTRAS=1, diagnostic opt-in)");
		}
	}

	Producer::~Producer()
	{
		Stop();
	}

	// ---- P-NVOF-SPLIT (owner decision 2026-12-05): the camera stream's own NVOF session ------------------------------------------
	// The ONE construction site of an NVOF session in this file. The producer is the sole owner of NVOF sessions (rule 21, one motion
	// source); the camera stream's session is its sub-session by owner decision P-NVOF-SPLIT 2026-12-05. The kind is passed at Open
	// (SessionKind::Engine for the shared stream, ::Camera for the camera stream), so the runtime guard NvOpticalFlow::Sessions still
	// counts them apart and bounds them to one Engine and one Camera per GPU.
	std::unique_ptr<NvOpticalFlow::Engine> Producer::MakeEngine()
	{
		return std::make_unique<NvOpticalFlow::Engine>();
	}

	void Producer::SetCameraSessionState(CameraSessionState state, const std::string& why, bool bySeam)
	{
		std::lock_guard<std::mutex> lock(cameraMutex);
		cameraState = state;
		cameraError = why;
		cameraFailedBySeam = bySeam && state == CameraSessionState::Failed;
	}

	Producer::CameraSessionState Producer::CameraSession() const
	{
		std::lock_guard<std::mutex> lock(cameraMutex);
		return cameraState;
	}

	std::string Producer::CameraSessionError() const
	{
		std::lock_guard<std::mutex> lock(cameraMutex);
		return cameraError;
	}

	void Producer::SetCameraConsumes(bool on)
	{
		const bool was = cameraConsumes.exchange(on, std::memory_order_acq_rel);
		if (was == on)
			return;
		std::lock_guard<std::mutex> lock(cameraMutex);
		cameraError.clear();
		if (!on)
		{
			cameraState = CameraSessionState::NotWanted;   // the worker closes the session (engine, textures, VRAM) at its next pair
			cameraFailedBySeam = false;
			return;
		}
		// A false -> true change is a retry point (Producer.h): a failed open is tried again here, never every frame.
		ApplyForcedCameraStateLocked();
	}

	// The test seams that force the open to fail: "forced by test" (FailCameraSessionOpenForTest) and the VRAM pre-open check
	// refusing (ForceCameraVramShortForTest; the words name video memory exactly as the production refusal does).
	bool Producer::ForcedCameraFailure(std::string& why) const
	{
		if (failCameraOpenForTest.load(std::memory_order_acquire))
		{
			why = "forced by test";
			return true;
		}
		if (forceCameraVramShort.load(std::memory_order_acquire))
		{
			why = "video memory (VRAM) refused it: forced short by test";
			return true;
		}
		return false;
	}

	// Under cameraMutex, camera wanted: the state a (re)start of the session has now (Failed when a seam forces it).
	void Producer::ApplyForcedCameraStateLocked()
	{
		std::string why;
		if (ForcedCameraFailure(why))
		{
			cameraState = CameraSessionState::Failed;
			cameraError = why;
			cameraFailedBySeam = true;
		}
		else
		{
			cameraFailedBySeam = false;
			cameraError.clear();
			cameraState = cpuOnlyForTest.load(std::memory_order_acquire) ? CameraSessionState::Open : CameraSessionState::Opening;
		}
	}

	void Producer::FailCameraSessionOpenForTest(bool fail)
	{
		failCameraOpenForTest.store(fail, std::memory_order_release);
		ReevaluateForcedCameraState();
	}

	void Producer::ForceCameraVramShortForTest(bool on)
	{
		forceCameraVramShort.store(on, std::memory_order_release);
		ReevaluateForcedCameraState();
	}

	Producer::StagingDrainProbeResult Producer::ProbeStagingDrainOnFailureForTest(
		ID3D11Device* dev, ID3D11DeviceContext* ctx, bool discard, int targetSlot)
	{
		StagingDrainProbeResult res{};
		device = dev;
		context = ctx;
		stagingRing.BindEngineThread();
		stagingRing.Clear();
		const auto now = std::chrono::steady_clock::now();
		for (int k = 0; k < 2; ++k)
		{
			StagingSet& s = stagingSets[k];
			s = StagingSet{};
			s.halfW = 16;
			s.halfH = 16;
			s.fromSeq = static_cast<uint64_t>(10 + k);
			s.toSeq = static_cast<uint64_t>(11 + k);
			s.generation = 1;
			Pipeline::JobKey jk{};
			jk.generation = 1;
			jk.fromSeq = s.fromSeq;
			jk.toSeq = s.toSeq;
			jk.isRequest = (k == 1);
			stagingRing.MarkSubmitted(k, jk, 1, now);
		}
		auto reqState = std::make_shared<OnDemand::RequestState>();
		reqState->issued = OnDemand::Clock::now();
		reqState->deadline = reqState->issued + std::chrono::milliseconds(50);
		OnDemand::PairFuture fut(reqState);
		stagingSets[1].isRequest = true;
		stagingSets[1].pendingRequest.state = reqState;
		res.drainReturn = DrainStagingSets(discard, targetSlot);
		res.submittedRemaining = stagingRing.SubmittedCount();
		res.slot0Free = (stagingRing.At(0).state == Pipeline::SlotState::Free);
		res.slot1Free = (stagingRing.At(1).state == Pipeline::SlotState::Free);
		res.slot1FutureReady = fut.Ready();
		if (res.slot1FutureReady)
			res.slot1Status = fut.Get().status;
		for (int k = 0; k < kStagingSets; ++k)
		{
			FailStagingSetRequest(k, OnDemand::Status::Unavailable);
			ReleaseStagingSetMeta(k);
		}
		stagingRing.Clear();
		stagingRing.UnbindEngineThread();
		context.Release();
		device.Release();
		return res;
	}

	// A seam changed: a wanted session fails now (a session already open is closed by the worker at its next pair), or a failure the
	// seam caused is forgotten (the retry point (d)).
	void Producer::ReevaluateForcedCameraState()
	{
		std::lock_guard<std::mutex> lock(cameraMutex);
		if (!cameraConsumes.load(std::memory_order_acquire))
			return;
		std::string why;
		if (ForcedCameraFailure(why))
		{
			cameraState = CameraSessionState::Failed;
			cameraError = why;
			cameraFailedBySeam = true;
		}
		else if (cameraState == CameraSessionState::Failed && cameraFailedBySeam)
			ApplyForcedCameraStateLocked();   // the seam that caused the failure is off: forgotten (retry point d)
	}

	// Start / StartForTest: the camera state follows what is wanted now, a failed open is forgotten (the retry point for a re-plan).
	void Producer::RestartCameraSessionState()
	{
		cameraTriedW = cameraTriedH = 0;
		camHintSequence = UINT64_MAX;
		std::lock_guard<std::mutex> lock(cameraMutex);
		cameraError.clear();
		if (!cameraConsumes.load(std::memory_order_acquire))
		{
			cameraState = CameraSessionState::NotWanted;
			cameraFailedBySeam = false;
		}
		else
			ApplyForcedCameraStateLocked();
	}

	void Producer::FailCameraSession(const std::string& why, bool bySeam)
	{
		SetCameraSessionState(CameraSessionState::Failed, why, bySeam);
		// VPV-FALLBACK nvof camera session: shown by VectorEngine (FallbackCatalog::NvofCameraSession); this line only logs the cause
		DebugLog::Log("Motion ahead: the camera fit's own optical-flow session is unavailable: %s", why.c_str());
	}

	// Video memory: the camera session's textures against the render adapter's free budget (the governor's headroom view). A
	// refusal names VRAM. When the adapter cannot be read the create calls decide (an out-of-memory there names VRAM too).
	bool Producer::CameraVramRefused(uint64_t bytes, std::string& why)
	{
		CComPtr<IDXGIAdapter> adapter;
		{
			std::lock_guard<std::mutex> lock(mutex);
			adapter = renderAdapter;
		}
		CComPtr<IDXGIAdapter3> adapter3;
		DXGI_QUERY_VIDEO_MEMORY_INFO info{};
		if (!adapter || FAILED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3))) ||
			FAILED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
			return false;
		const uint64_t freeBytes = info.Budget > info.CurrentUsage ? info.Budget - info.CurrentUsage : 0;
		if (bytes <= freeBytes)
			return false;
		char text[200];
		std::snprintf(text, sizeof(text), "video memory (VRAM) refused it: it needs %.1f MB, %.1f MB of the budget are free",
			static_cast<double>(bytes) / 1048576.0, static_cast<double>(freeBytes) / 1048576.0);
		why = text;
		return true;
	}

	void Producer::CloseCameraSession(bool drain)
	{
		if (!cameraEngine && !camFlowTex[0] && !camFlowTex[1] && !camCostTex[0] && !camCostTex[1])
		{
			VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserNvofCamera);
			camHintSequence = UINT64_MAX;
			if (CameraSession() == CameraSessionState::Open)
			{
				SetCameraSessionState(
					CameraConsumes() ? CameraSessionState::Opening : CameraSessionState::NotWanted,
					std::string());
			}
			return;
		}
		if (drain && context)
			DrainStagingSets(false);   // in-flight sets already hold their camera copies; only the engine and its textures go
		// Unregister shared input textures from the surviving shared engine before tearing down cameraEngine
		// so NVIDIA's D3D11 NVOF interop does not leave stale shared-resource registrations on `engine`.
		if (drain && engine && engine->IsOpen())
		{
			for (int i = 0; i < kLumaRingSlots; ++i)
				engine->Unregister(lumaTex[i]);
			for (int i = 0; i < 2; ++i)
				engine->Unregister(requestTex[i]);
		}
		cameraEngine.reset();   // drains GPU, unregisters its resources, and leaves Sessions (Camera) here
		for (int i = 0; i < 2; ++i)
		{
			camFlowTex[i].Release();
			camCostTex[i].Release();
		}
		VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserNvofCamera);
		camHintSequence = UINT64_MAX;
		if (CameraSession() == CameraSessionState::Open)
		{
			SetCameraSessionState(
				CameraConsumes() ? CameraSessionState::Opening : CameraSessionState::NotWanted,
				std::string());
		}
	}

	// Worker thread, once per job / request before its pair is submitted. True = the camera session is open for this size.
	bool Producer::EnsureCameraSession(int halfW, int halfH)
	{
		if (!CameraConsumes())
		{
			CloseCameraSession(true);
			return false;
		}
		// Camera session VRAM bytes at the producer's actual NVOF session dimensions (RingBytes minus shared inputs).
		const int camHwW = (halfW == sizeW && hwSizeW > halfW) ? hwSizeW : halfW;
		const int camHwH = (halfH == sizeH && hwSizeH > halfH) ? hwSizeH : halfH;
		const uint64_t ringBytes = NvOpticalFlow::RingBytes(camHwW, camHwH, false, false);
		const uint64_t inputBytes = 2ull * static_cast<uint64_t>(camHwW) * static_cast<uint64_t>(camHwH);
		const uint64_t bytes = ringBytes > inputBytes ? ringBytes - inputBytes : 0;
		auto& vram = VpSkeleton::VramUsers::Instance();
		// D6 #8: honour live VRAM governor shed grants for kUserNvofCamera by releasing the camera NVOF
		// session and textures while keeping a 0-held demand entry so the governor can restore it later.
		if (vram.IsShed(VpSkeleton::kUserNvofCamera))
		{
			if (cameraEngine || camFlowTex[0])
				CloseCameraSession(true);
			cameraTriedW = cameraTriedH = 0;   // allow reopen once the VRAM governor clears the shed grant
			vram.MarkActive(this, VpSkeleton::kUserNvofCamera, true);
			vram.DeclareSheddableHeld(this, VpSkeleton::kUserNvofCamera, bytes, VpSkeleton::Tier::T1, 0);
			SetCameraSessionState(CameraSessionState::Shed, "shed by VRAM governor");
			return false;
		}
		const bool open = cameraEngine && cameraEngine->IsOpen();
		// Cold-start open-then-shed guard: when a VRAM governor is attached (or has already published a plan)
		// but has NOT yet issued a grant for kUserNvofCamera, declare demand with 0 held bytes and stay in
		// Opening (non-blocking) until the governor evaluates it. Standalone producers with no governor open immediately.
		VpSkeleton::UserGrant camGrant{};
		if (!open && (vram.IsGovernorAttached() || vram.HasGovernorPlan()) && !vram.FindGrant(VpSkeleton::kUserNvofCamera, camGrant))
		{
			vram.MarkActive(this, VpSkeleton::kUserNvofCamera, true);
			vram.DeclareSheddableHeld(this, VpSkeleton::kUserNvofCamera, bytes, VpSkeleton::Tier::T1, 0);
			SetCameraSessionState(CameraSessionState::Opening, std::string());
			return false;
		}
		if (open && CameraSession() != CameraSessionState::Failed && CameraSession() != CameraSessionState::Shed &&
			cameraTriedW == halfW && cameraTriedH == halfH)
			return true;
		if (open || camFlowTex[0])
			CloseCameraSession(true);   // failed while open, or a new engine size (the size change is a retry point)
		const bool failed = CameraSession() == CameraSessionState::Failed;
		std::string forcedWhy;
		const bool forced = ForcedCameraFailure(forcedWhy);
		if (failed && (forced || (cameraTriedW == halfW && cameraTriedH == halfH)))
			return false;   // not retried per frame (Producer.h retry policy)
		cameraTriedW = halfW;
		cameraTriedH = halfH;
		if (forced)
		{
			FailCameraSession(forcedWhy, true);
			return false;
		}
		std::string why;
		if (CameraVramRefused(bytes, why))
		{
			FailCameraSession(why);
			return false;
		}
		const int gw = (camHwW + 3) / 4, gh = (camHwH + 3) / 4;
		bool outOfMemory = false;
		auto make = [&](DXGI_FORMAT format, bool staging, CComPtr<ID3D11Texture2D>& tex) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = static_cast<UINT>(gw);
			desc.Height = static_cast<UINT>(gh);
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = format;
			desc.SampleDesc.Count = 1;
			desc.Usage = staging ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT;
			desc.BindFlags = staging ? 0 : (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
			desc.CPUAccessFlags = staging ? D3D11_CPU_ACCESS_READ : 0;
			const HRESULT hr = device->CreateTexture2D(&desc, nullptr, &tex);
			if (hr == E_OUTOFMEMORY)
				outOfMemory = true;
			return SUCCEEDED(hr);
		};
		bool made = true;
		for (int i = 0; i < 2 && made; ++i)
			made = make(NvOpticalFlow::Engine::FlowFormat(), false, camFlowTex[i]) && make(NvOpticalFlow::Engine::CostFormat(), false, camCostTex[i]);
		for (int k = 0; k < kStagingSets && made; ++k)
			for (int i = 0; i < 2 && made; ++i)
			{
				if (!stagingSets[k].camFlowRead[i])
					made = make(NvOpticalFlow::Engine::FlowFormat(), true, stagingSets[k].camFlowRead[i]);
				if (made && !stagingSets[k].camCostRead[i])
					made = make(NvOpticalFlow::Engine::CostFormat(), true, stagingSets[k].camCostRead[i]);
			}
		if (!made)
		{
			CloseCameraSession(false);
			FailCameraSession(outOfMemory ? "video memory (VRAM) refused it: cannot create its textures" : "cannot create its textures");
			return false;
		}
		cameraEngine = MakeEngine();
		if (!cameraEngine->Open(device, context, camHwW, camHwH, preset, true, NvOpticalFlow::SessionKind::Camera))
		{
			const std::string why2 = cameraEngine->LastError();
			cameraEngine.reset();
			CloseCameraSession(false);
			FailCameraSession("a second optical-flow session could not open: " + why2);
			return false;
		}
		// MV7: its textures are VRAM the governor counts: its own user, T1, sheddable (below the producer's fixed T0 user).
		VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserNvofCamera, true);
		VpSkeleton::VramUsers::Instance().DeclareSheddable(this, VpSkeleton::kUserNvofCamera, bytes, VpSkeleton::Tier::T1);
		camHintSequence = UINT64_MAX;
		SetCameraSessionState(CameraSessionState::Open, std::string());
		DebugLog::Log("Motion ahead: the camera fit's own optical-flow session is open (%dx%d, unhinted unless the camera hints setting is on)", halfW, halfH);
		return true;
	}

	bool Producer::Start(ID3D11Device* renderDevice, NvOpticalFlow::Preset presetIn)
	{
		Stop();
		std::lock_guard<std::mutex> lock(mutex);
		error.clear();
		preset = presetIn;
		if (!renderDevice) { error = "no render device"; return false; }
		// A device of its own on the same adapter (the engine runs beside the render).
		CComPtr<IDXGIDevice> dxgiDevice;
		CComPtr<IDXGIAdapter> adapter;
		if (FAILED(renderDevice->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) ||
			FAILED(dxgiDevice->GetAdapter(&adapter)))
		{
			error = "cannot find the render GPU";
			return false;
		}
		// Owner 2026-10-16 (the startup queue fill): the device is created on the worker, so a
		// start never stalls the render thread (driver calls can take tens of ms).
		device.Release();
		context.Release();
		stopping = false;
		stoppingAtomic.store(false, std::memory_order_release);
		jobs.clear();
		requests.FailAll(OnDemand::Status::Unavailable);   // W2-C5b (Stop answered them already; never a broken promise)
		FailLongPairsLocked("the producer was restarted");
		longPairHintsWanted = false;
		longPairHintsWhy.clear();
		testEngine.reset();
		havePrevious = false;
		testPrevLuma.clear();
		testPrevHalfW = testPrevHalfH = 0;
		engineReady = false;
		sizeW = sizeH = 0; hwSizeW = hwSizeH = 0;
		consecutiveFailures = 0;
		onTimeRecoveryRun = 0;
		requestRunning = requestOwnsGeneration = false;
		lastJobMs = 0;
		adoptOverWalk = requestResetHints = false;
		cpuOnlyForTest.store(false, std::memory_order_release);
		RestartCameraSessionState();   // P-NVOF-SPLIT retry point (c): a (re)started producer tries the camera session again
		recovery = ProducerRecovery();
		stopError.clear();
		slot->Clear();   // a fresh producer starts from an empty P2 slot (the pairs of an older one are not its own)
		backQueue.Reopen();
		publishGate.Reset();
		renderAdapter = adapter;
		running = true;
		StartPipelineThreads();
		worker = std::thread([this] {
			std::string why;
			if (!CreateDevice(why))
			{
				std::lock_guard<std::mutex> lock(mutex);
				error = why;
				running = false;
				requestStats.unavailable += requests.FailAll(OnDemand::Status::Unavailable);   // W2-C5b: never a broken promise
				FailLongPairsLocked("the producer's device could not be created");
				return;
			}
			Worker();
		});
		return true;
	}

	void Producer::StartPipelineThreads()
	{
		frontPool.Start(2);
		{
			std::lock_guard<std::mutex> lock(voteMutex);
			voteFlow = nullptr;
			votePending = false;
			voteStop = false;
		}
		voteThread = std::thread([this] { VoteWorker(); });
		backThread = std::thread([this] { BackWorker(); });
	}

	void Producer::StopPipelineThreads()
	{
		backQueue.Close();
		if (backThread.joinable())
			backThread.join();
		{
			std::lock_guard<std::mutex> lock(voteMutex);
			voteStop = true;
		}
		voteWorkCv.notify_all();
		if (voteThread.joinable())
			voteThread.join();
		frontPool.Stop();
	}

	void Producer::VoteWorker()
	{
		for (;;)
		{
			Flow* flow = nullptr;
			bool general = true;
			{
				std::unique_lock<std::mutex> lock(voteMutex);
				voteWorkCv.wait(lock, [this] { return voteStop || votePending; });
				if (voteStop && !votePending)
					return;
				flow = voteFlow;
				general = voteGeneral;
			}
			if (flow)
			{
				const int* rect = flow->hasActiveRect ? flow->activeRect : nullptr;
				FlowGlobal(flow->backward, flow->backwardCost, flow->gridW, flow->gridH, flow->global[1], flow->second[1], general, rect);
			}
			{
				std::lock_guard<std::mutex> lock(voteMutex);
				voteFlow = nullptr;
				votePending = false;
			}
			voteDoneCv.notify_one();
		}
	}

	void Producer::RunFlowGlobalsParallel(Flow& flow, bool general)
	{
		if (voteThread.joinable())
		{
			{
				std::lock_guard<std::mutex> lock(voteMutex);
				voteFlow = &flow;
				voteGeneral = general;
				votePending = true;
			}
			voteWorkCv.notify_one();
			const int* rect = flow.hasActiveRect ? flow.activeRect : nullptr;
			FlowGlobal(flow.forward, flow.forwardCost, flow.gridW, flow.gridH, flow.global[0], flow.second[0], general, rect);
			std::unique_lock<std::mutex> lock(voteMutex);
			voteDoneCv.wait(lock, [this] { return !votePending; });
			flow.globalSet = true;
			flow.globalGeneral = general;
		}
		else
		{
			FlowGlobals(flow, general);
		}
	}

	void Producer::RunFlowGlobalsParallelForTest(Flow& flow, bool general)
	{
		if (!voteThread.joinable())
		{
			{
				std::lock_guard<std::mutex> lock(voteMutex);
				voteFlow = nullptr;
				votePending = false;
				voteStop = false;
			}
			voteThread = std::thread([this] { VoteWorker(); });
		}
		RunFlowGlobalsParallel(flow, general);
	}

	void Producer::UpdateBehindLocked(bool wasLate, double serviceMs)
	{
		const double period = sourcePeriodMs.load(std::memory_order_acquire);
		stats.periodMs = period;
		if (serviceMs > 0.0)
			stats.serviceEmaMs = stats.serviceEmaMs == 0.0 ? serviceMs : (0.8 * stats.serviceEmaMs + 0.2 * serviceMs);
		if (wasLate)
		{
			++stats.late;
			onTimeRecoveryRun = 0;
			if (period > 0.0 && stats.serviceEmaMs > period)
				stats.behind = true;
		}
		else
		{
			if (period <= 0.0)
			{
				stats.behind = false;
				onTimeRecoveryRun = 0;
			}
			else if (stats.serviceEmaMs <= period)
			{
				if (++onTimeRecoveryRun >= 8)
					stats.behind = false;
			}
			else
			{
				onTimeRecoveryRun = 0;
			}
		}
	}

	void Producer::SetR6AsyncExtras(bool on)
	{
		r6AsyncExtras.store(on, std::memory_order_release);
	}

	bool Producer::R6AsyncExtras() const
	{
		return r6AsyncExtras.load(std::memory_order_acquire);
	}

	R6::ExtrasStats Producer::GetR6ExtrasStats() const
	{
		R6::ExtrasStats s = r6ExtrasWorker.Stats();
		const uint64_t published = r6AsyncPublished.load(std::memory_order_acquire);
		if (s.asyncCompleted < published)
			s.asyncCompleted = published;
		return s;
	}

	std::string Producer::R6StatusLine() const
	{
		return R6::ExtrasWorker::StatusLine(GetR6ExtrasStats());
	}

	void Producer::Stats::RecordStage(const StageSample& sample)
	{
		lastStage = sample;
		stageRing[stageNext] = sample;
		stageNext = (stageNext + 1) % kStageRingSize;
		if (stageCount < kStageRingSize)
			++stageCount;
	}

	double Producer::Stats::StagePercentile(double StageSample::*field, double pct) const
	{
		if (stageCount == 0)
			return 0.0;
		std::array<double, kStageRingSize> sorted{};
		for (size_t i = 0; i < stageCount; ++i)
			sorted[i] = stageRing[i].*field;
		std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(stageCount));
		const double clamped = pct < 0.0 ? 0.0 : (pct > 1.0 ? 1.0 : pct);
		const size_t idx = static_cast<size_t>(clamped * static_cast<double>(stageCount - 1) + 0.5);
		return sorted[(std::min)(idx, stageCount - 1)];
	}

	void Producer::SetComputeStampSource(ComputeStampFn fn)
	{
		std::lock_guard<std::mutex> lock(computeStampMutex);
		computeStampFn = std::move(fn);
	}

	void Producer::SetComputeEpochSource(ComputeEpochFn fn)
	{
		std::lock_guard<std::mutex> lock(computeStampMutex);
		computeEpochFn = std::move(fn);
	}

	uint64_t Producer::CaptureComputeEpoch() const
	{
		std::lock_guard<std::mutex> lock(computeStampMutex);
		return computeEpochFn ? computeEpochFn() : 0;
	}

	bool Producer::CaptureComputeStamp(uint64_t toSeq, VpIndicator::Stamp& out) const
	{
		// B6 M-2: hold computeStampMutex across the lock-free callback (mirroring P2Slot::observerMutex_)
		// so SetComputeStampSource(nullptr) during VectorEngine teardown blocks until any in-flight call returns.
		std::lock_guard<std::mutex> lock(computeStampMutex);
		return computeStampFn ? computeStampFn(toSeq, out) : false;
	}

	void Producer::EnsureR6ExtrasWorkerStarted()
	{
		const size_t cap = PendingCapacity();
		if (!r6ExtrasWorker.Running())
		{
			r6ExtrasWorker.Start(cap);
			r6WorkerStarted.store(true, std::memory_order_release);
		}
		else
		{
			r6ExtrasWorker.SetCapacity(cap);
		}
	}

	void Producer::FlushR6ExtrasIfStarted()
	{
		if (r6WorkerStarted.load(std::memory_order_acquire))
			r6ExtrasWorker.Flush();
	}

	void Producer::BackWorker()
	{
		for (;;)
		{
			// Pop() atomically marks backQueue busy under mutex_; BusyGuard releases busy_ on
			// every exit path (normal return, early continue, or exception) after entry is destroyed.
			struct BusyGuard
			{
				Pipeline::BackQueue<BackItem>* q = nullptr;
				~BusyGuard()
				{
					if (q)
						q->MarkBusy(false);
				}
			} busyGuard;
			Pipeline::BackQueue<BackItem>::Entry entry;
			if (!backQueue.Pop(entry))
				break;
			busyGuard.q = &backQueue;

			BackItem& item = entry.item;
			const bool liveStart = backQueue.IsLive(entry.generation, entry.epoch, entry.ignoreGeneration);
			if (!liveStart || !item.flow)
			{
				if (item.isRequest && item.pendingRequest.state)
				{
					OnDemand::PairResult res;
					res.status = OnDemand::Status::Unavailable;
					res.queuedMs = item.requestQueuedMs;
					res.runMs = OnDemand::MsBetween(item.requestTaken, OnDemand::Clock::now());
					Answer(item.pendingRequest, std::move(res));
				}
				continue;
			}

			// R6 (0a, default OFF): when enabled for core pairs, offload FlowGlobals + FlowExtras +
			// ordered P2 publish onto the bounded FIFO r6ExtrasWorker. Off (default) = zero extra
			// thread started, exact synchronous BACK path below.
			const bool asyncExtras = !item.isRequest && r6AsyncExtras.load(std::memory_order_acquire);
			if (asyncExtras)
			{
				EnsureR6ExtrasWorkerStarted();
				const std::shared_ptr<Flow> flow = item.flow;
				const uint64_t fromSeq = item.fromSeq;
				const uint64_t toSeq = item.toSeq;
				const uint64_t gen = item.generation;
				const uint64_t entryGen = entry.generation;
				const uint64_t entryEpoch = entry.epoch;
				const bool entryIgnoreGen = entry.ignoreGeneration;
				const bool general = item.generalRates;
				const bool hinted = item.hinted;
				const bool cameraRan = item.cameraRan, cameraHinted = item.cameraHinted;
				const double cameraMs = item.cameraMs;
				const bool hasComputeStamp = item.hasComputeStamp;
				const VpIndicator::Stamp computeStamp = item.computeStamp;
				const uint64_t computeEpoch = item.computeEpoch;
				const auto submitTime = item.submitTime;
				const StageSample baseStage = item.stage;
				const std::thread::id submitter = std::this_thread::get_id();
				backQueue.AcquireExternalBusy();
				std::shared_ptr<void> externalBusyToken(nullptr, [this](void*) {
					backQueue.ReleaseExternalBusy();
				});
				r6ExtrasWorker.Submit([this, flow, fromSeq, toSeq, gen, entryGen, entryEpoch, entryIgnoreGen,
						general, hinted, cameraRan, cameraHinted, cameraMs, hasComputeStamp, computeStamp, computeEpoch, submitTime, baseStage,
						submitter, externalBusyToken = std::move(externalBusyToken)]() mutable {
					(void)externalBusyToken;
					if (!backQueue.IsLive(entryGen, entryEpoch, entryIgnoreGen))
						return;
					const auto voteStart = std::chrono::steady_clock::now();
					VPV_COMPUTE_ONCE_AT("U10", toSeq, 0);
					FlowGlobals(*flow, general);
					const auto extrasStart = std::chrono::steady_clock::now();
					FlowExtras(*flow);
					const auto extrasEnd = std::chrono::steady_clock::now();
					const double voteMs = std::chrono::duration<double, std::milli>(extrasStart - voteStart).count();
					const double flowExtrasMs = std::chrono::duration<double, std::milli>(extrasEnd - extrasStart).count();
					const double combinedExtrasMs = voteMs + flowExtrasMs;
					if (flow->camera)   // P-NVOF-SPLIT: the camera stream's own extras, after the shared timing is taken (its accounting is unchanged)
					{
						FlowGlobals(*flow->camera, general);
						FlowExtras(*flow->camera);
					}
					if (!backQueue.IsLive(entryGen, entryEpoch, entryIgnoreGen))
						return;
					if (std::this_thread::get_id() != submitter)
						r6AsyncPublished.fetch_add(1, std::memory_order_release);
					if (publishGate.Accept(gen, fromSeq, toSeq))
					{
						slot->Publish(fromSeq, toSeq, gen, flow, hasComputeStamp, computeStamp, computeEpoch);   // P2: ordered publish
						const auto published = std::chrono::steady_clock::now();
						StageSample stage = baseStage;
						stage.voteMs = voteMs;
						stage.extrasMs = flowExtrasMs;
						stage.serviceMs = stage.lumaMs + stage.engineMs + stage.mapMs + combinedExtrasMs;
						stage.submitToPublishMs = submitTime.time_since_epoch().count() != 0 ?
							(std::max)(0.0, std::chrono::duration<double, std::milli>(published - submitTime).count()) : stage.serviceMs;
						engineReady = true;
						std::lock_guard<std::mutex> lock(mutex);
						++stats.pairs;
						if (hinted)
							++stats.hintedPairs;
						if (cameraRan)
						{
							++stats.cameraPairs;
							stats.cameraPairMsSum += cameraMs;
						}
						if (cameraHinted)
							++stats.cameraHintedPairs;
						stats.extrasMs = combinedExtrasMs;
						stats.lastPairMs = stage.serviceMs;
						stats.pairMsSum += stats.lastPairMs;
						stats.RecordStage(stage);
						UpdateBehindLocked(false, stage.serviceMs);
					}
				});
				continue;
			}

			// Preserve strict FIFO publish ordering if R6 async extras ran earlier in this session.
			FlushR6ExtrasIfStarted();
			const auto voteStart = std::chrono::steady_clock::now();
			VPV_COMPUTE_ONCE_AT("U10", item.toSeq, 0);
			RunFlowGlobalsParallel(*item.flow, item.generalRates);
			const auto extrasStart = std::chrono::steady_clock::now();
			FlowExtras(*item.flow);
			const auto extrasEnd = std::chrono::steady_clock::now();
			const double voteMs = std::chrono::duration<double, std::milli>(extrasStart - voteStart).count();
			const double flowExtrasMs = std::chrono::duration<double, std::milli>(extrasEnd - extrasStart).count();
			const double combinedExtrasMs = voteMs + flowExtrasMs;
			if (item.flow->camera)   // P-NVOF-SPLIT: the camera stream's own extras, after the shared timing is taken (its accounting is unchanged)
			{
				RunFlowGlobalsParallel(*item.flow->camera, item.generalRates);
				FlowExtras(*item.flow->camera);
			}

			if (!backQueue.IsLive(entry.generation, entry.epoch, entry.ignoreGeneration))
			{
				if (item.isRequest && item.pendingRequest.state)
				{
					OnDemand::PairResult res;
					res.status = OnDemand::Status::Unavailable;
					res.queuedMs = item.requestQueuedMs;
					res.runMs = OnDemand::MsBetween(item.requestTaken, OnDemand::Clock::now());
					Answer(item.pendingRequest, std::move(res));
				}
				continue;
			}

			if (!item.isRequest)
			{
				if (publishGate.Accept(item.generation, item.fromSeq, item.toSeq))
				{
					// P2: ordered publish
					slot->Publish(item.fromSeq, item.toSeq, item.generation, item.flow, item.hasComputeStamp, item.computeStamp,
						item.computeEpoch);
					const auto published = std::chrono::steady_clock::now();
					item.stage.voteMs = voteMs;
					item.stage.extrasMs = flowExtrasMs;
					item.stage.serviceMs = item.stage.lumaMs + item.stage.engineMs + item.stage.mapMs + combinedExtrasMs;
					item.stage.submitToPublishMs = item.submitTime.time_since_epoch().count() != 0 ?
						(std::max)(0.0, std::chrono::duration<double, std::milli>(published - item.submitTime).count()) : item.stage.serviceMs;
					engineReady = true;
					std::lock_guard<std::mutex> lock(mutex);
					++stats.pairs;
					if (item.hinted)
						++stats.hintedPairs;
					if (item.cameraRan)
					{
						++stats.cameraPairs;
						stats.cameraPairMsSum += item.cameraMs;
					}
					if (item.cameraHinted)
						++stats.cameraHintedPairs;
					stats.extrasMs = combinedExtrasMs;
					stats.lastPairMs = item.stage.serviceMs;
					stats.pairMsSum += stats.lastPairMs;
					stats.RecordStage(item.stage);
					UpdateBehindLocked(false, item.stage.serviceMs);
				}
			}
			else
			{
				// On-demand requests (Adopt / OffChain / Chain) may sit ahead of or behind the walk:
				// publish directly into P2 (slot->Publish enforces generation == current && to > from)
				// without advancing the walk's OrderedPublishGate::lastTo_ watermark.
				if (item.publishToSlot && !item.forceOffChain)
					slot->Publish(item.fromSeq, item.toSeq, item.generation, item.flow, item.hasComputeStamp, item.computeStamp, item.computeEpoch);
				engineReady = true;
				if (item.hinted || item.cameraRan)
				{
					std::lock_guard<std::mutex> lock(mutex);
					if (item.hinted)
						++stats.hintedPairs;
					if (item.cameraRan)
					{
						++stats.cameraPairs;
						stats.cameraPairMsSum += item.cameraMs;
					}
					if (item.cameraHinted)
						++stats.cameraHintedPairs;
				}
				OnDemand::PairResult res;
				res.status = OnDemand::Status::Ready;
				res.flow = item.flow;
				res.queuedMs = item.requestQueuedMs;
				res.runMs = OnDemand::MsBetween(item.requestTaken, OnDemand::Clock::now());
				Answer(item.pendingRequest, std::move(res));
			}
		}
	}

	bool Producer::CreateDevice(std::string& why)
	{
		const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
		CComPtr<IDXGIAdapter> workerAdapter;
		{
			std::lock_guard<std::mutex> lock(mutex);
			workerAdapter = renderAdapter;
		}
		CComPtr<ID3D11Device> created;
		CComPtr<ID3D11DeviceContext> createdContext;
		if (!workerAdapter || FAILED(D3D11CreateDevice(workerAdapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
				&created, nullptr, &createdContext)))
		{
			why = "cannot create its D3D11 device";
			return false;
		}
		std::lock_guard<std::mutex> lock(mutex);
		device = created;
		context = createdContext;
		return true;
	}

	// The engine first (it unregisters its textures), then the textures.
	void Producer::ReleaseEngine()
	{
		for (int k = 0; k < kStagingSets; ++k)
		{
			FailStagingSetRequest(k, OnDemand::Status::Unavailable);
			ReleaseStagingSetMeta(k);
		}
		stagingRing.UnbindEngineThread();
		stagingRing.Clear();
		CloseCameraSession(false);   // P-NVOF-SPLIT: close camera session BEFORE shared engine so shared-texture unregistration stays clean
		engine.reset();
		VpSkeleton::VramUsers::Instance().Withdraw(this, VpSkeleton::kUserNvofProducer);   // MV7: the ring textures go with the engine
		VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserNvofProducer, false);
		for (int i = 0; i < 2; ++i)
		{
			flowTex[i].Release(); costTex[i].Release();
		}
		for (int k = 0; k < kStagingSets; ++k)
		{
			for (int i = 0; i < 2; ++i)
			{
				stagingSets[k].flowRead[i].Release();
				stagingSets[k].costRead[i].Release();
				stagingSets[k].camFlowRead[i].Release();
				stagingSets[k].camCostRead[i].Release();
			}
			stagingSets[k].eventQuery.Release();
			stagingSets[k].camEventQuery.Release();
		}
		for (int i = 0; i < kLumaRingSlots; ++i)
			lumaTex[i].Release();
		lumaRing.Clear();
		ReleaseRequestTextures();   // W2-C5b
		ReleaseLongPairTextures();   // CFA-4
		sizeW = sizeH = 0; hwSizeW = hwSizeH = 0;
		havePrevious = false;
		hasDeferredUnread = false;
		deferredUnreadJob = Job{};
		hintSequence = UINT64_MAX;
	}

	uint64_t Producer::NowMs()
	{
		return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	Producer::Health Producer::GetHealth() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		Health h;
		h.recovering = recovery.Recovering();
		h.stops = recovery.Stops();
		h.restarts = recovery.Restarts();
		h.retryInMs = recovery.RemainingMs(NowMs());
		h.error = stopError;
		return h;
	}

	void Producer::Stop()
	{
		{
			std::lock_guard<std::mutex> lock(mutex);
			stopping = true;
			stoppingAtomic.store(true, std::memory_order_release);
			jobs.clear();
			recentSubmitsLocked_.fill({ 0u, 0u });
			recentSubmitHead_ = 0;
			requestStats.unavailable += requests.FailAll(OnDemand::Status::Unavailable);   // W2-C5b: every waiting request answered
			FailLongPairsLocked("the producer is stopping");
		}
		backQueue.Close();   // wake BACK and unblock any Push on ENGINE before joining
		wake.notify_all();
		if (worker.joinable()) worker.join();
		hasDeferredUnread = false;
		deferredUnreadJob = Job{};
		StopPipelineThreads();
		r6ExtrasWorker.Stop();   // R6: drain and join any in-flight overlapped extras before releasing slot/engine
		r6WorkerStarted.store(false, std::memory_order_release);
		running = false;
		// The engine first (it unregisters its textures), then the textures, then the device.
		ReleaseEngine();
		context.Release();
		device.Release();
		std::lock_guard<std::mutex> lock(mutex);
		renderAdapter.Release();
	}

	std::string Producer::Error() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		return error;
	}

	Producer::Stats Producer::GetStats() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		return stats;
	}

	void Producer::Submit(uint64_t sequence, uint64_t generation, const VpvAnalysisLumaSource& luma, bool breakBefore, int framesAhead)
	{
		if (!running.load(std::memory_order_acquire)) return;
		{
			std::lock_guard<std::mutex> lock(mutex);
			if (stopping) return;
			++stats.submits;
			if (sequence != 0)
			{
				bool dup = false;
				for (const auto& r : recentSubmitsLocked_)
				{
					if (r.first == sequence && r.second == generation)
					{
						dup = true;
						break;
					}
				}
				if (!dup)
				{
					for (const Job& existing : jobs)
					{
						if (existing.sequence == sequence && existing.generation == generation)
						{
							dup = true;
							break;
						}
					}
				}
				if (dup)
					++stats.duplicateSubmits;
				recentSubmitsLocked_[recentSubmitHead_] = { sequence, generation };
				recentSubmitHead_ = (recentSubmitHead_ + 1u) % kRecentSubmitRing;
			}
			// Never let the work pile up: at most a few frames waiting (the oldest dropped).
			while (jobs.size() >= maxPendingJobs.load(std::memory_order_acquire))
			{
				jobs.pop_front();
				++stats.dropped;
				if (!requests.Empty() || requestRunning)   // W2-C5b: dropped while requests were served - never silent
				{
					const unsigned long long n = ++requestStats.droppedBehindRequests;
					if (n == 1 || n % 10 == 0)
						DebugLog::Log("Motion ahead: %llu look-ahead job(s) dropped while on-demand requests were served", n);
				}
			}
			const auto submitNow = std::chrono::steady_clock::now();
			const int lead = pendingLead.load(std::memory_order_acquire);
			const int depth = pendingDepth.load(std::memory_order_acquire);
			const int activeLead = lead > 0 ? lead : depth;
			const auto deadline = DeadlineForFrame(submitNow, activeLead, framesAhead, sourcePeriodMs.load(std::memory_order_acquire));
			jobs.push_back(Job{ sequence, generation, luma, breakBefore, submitNow, deadline });
		}
		lastSubmitted.store(sequence, std::memory_order_release);
		wake.notify_all();
	}

	bool Producer::HandleEngineFailureLocked(std::unique_lock<std::mutex>& lock)
	{
		++stats.failures;
		if (++consecutiveFailures < 3)
			return true;
		// Persistent failure: stop (the matcher covers everything meanwhile). Bug hunt 35 #1: no
		// longer for the session - restart with a back-off on a fresh device while still wanted.
		lock.unlock();
		DrainStagingSets(true);
		backQueue.DiscardAllAndBumpEpoch();
		backQueue.WaitIdle();
		FlushR6ExtrasIfStarted();
		publishGate.Reset();
		lock.lock();
		if (stopping)
			return false;
		running = false;
		engineReady = false;
		hasDeferredUnread = false;
		deferredUnreadJob = Job{};
		jobs.clear();
		recentSubmitsLocked_.fill({ 0u, 0u });
		recentSubmitHead_ = 0;
		requestStats.unavailable += requests.FailAll(OnDemand::Status::Unavailable);   // W2-C5b
		FailLongPairsLocked("the producer stopped (three failed jobs in a row)");
		stopError = error.empty() ? std::string("three failed jobs in a row") : error;
		for (;;)
		{
			const uint64_t delay = recovery.OnStopped(NowMs());
			const unsigned divisor = recoveryDivisor.load(std::memory_order_acquire);
			error = stopError + "; restarting in " + std::to_string((delay + 999) / 1000) + " s (stop " +
				std::to_string(recovery.Stops()) + ")";
			DebugLog::Log("Motion ahead: the producer stopped (%s)", error.c_str());
			if (wake.wait_for(lock, std::chrono::milliseconds(delay / divisor), [this] { return stopping; }))
				return false;
			lock.unlock();
			// The old engine, textures and device go (a removed device cannot recover in place).
			ReleaseEngine();
			RestartCameraSessionState();
			stagingRing.BindEngineThread();
			{
				std::lock_guard<std::mutex> deviceLock(mutex);
				context.Release();
				device.Release();
			}
			std::string why;
			const bool created = CreateDevice(why);
			lock.lock();
			if (stopping)
				return false;
			if (created)
				break;
			stopError = why;   // no device yet: another stop, a longer wait
		}
		jobs.clear();
		requestStats.unavailable += requests.FailAll(OnDemand::Status::Unavailable);   // W2-C5b
		FailLongPairsLocked("the producer restarted");
		consecutiveFailures = 0;
		recovery.OnRestarted(NowMs());
		error.clear();   // the next stop names its own failure
		DebugLog::Log("Motion ahead: the producer restarted on a new device (restart %u after: %s)",
			recovery.Restarts(), stopError.c_str());
		running = true;
		return true;
	}

	void Producer::Worker()
	{
		stagingRing.BindEngineThread();
		struct ThreadGuard
		{
			Producer* p;
			~ThreadGuard()
			{
				p->DrainStagingSets(true);
				p->stagingRing.UnbindEngineThread();
			}
		} guard{ this };

		for (;;)
		{
			// 1. Poll any completed staging sets (non-blocking GetData(DONOTFLUSH)) and forward to BACK.
			if (!testEngine && context && stagingRing.SubmittedCount() > 0)
			{
				bool anyCompleted = false;
				if (!PollReadyStagingSets(anyCompleted))
				{
					std::unique_lock<std::mutex> lock(mutex);
					if (!HandleEngineFailureLocked(lock))
						return;
					continue;
				}
			}

			Job job;
			OnDemand::Pending request;   // W2-C5b: an on-demand request, taken after the waiting look-ahead (core) jobs
			std::shared_ptr<LongPairWork> longPair;   // CFA-4: a long pair, taken only when neither a core job nor a request waits
			bool isRequest = false;
			bool hasWork = false;
			{
				std::unique_lock<std::mutex> lock(mutex);
				const bool canSubmit = testEngine || stagingRing.AcquireFree() != Pipeline::StagingRing<kStagingSets>::kNoSlot;
				if (!stopping && !(canSubmit && AnyWorkLocked()))
				{
					if (!testEngine && context && stagingRing.SubmittedCount() > 0)
					{
						// Wait on whichever comes first: new job (if a staging slot is free) or oldest GPU event.
						// Spin-then-sleep: brief polls before a short timed wait so we neither stall nor burn CPU.
						lock.unlock();
						bool completed = false;
						bool pollOk = true;
						for (int spin = 0; spin < 8 && !completed; ++spin)
						{
							if (!PollReadyStagingSets(completed))
							{
								pollOk = false;
								break;
							}
							if (!completed)
								std::this_thread::yield();
						}
						if (!pollOk)
						{
							lock.lock();
							if (!HandleEngineFailureLocked(lock))
								return;
							continue;
						}
						if (completed)
							continue;
						lock.lock();
						if (!stopping && !(canSubmit && AnyWorkLocked()))
							wake.wait_for(lock, std::chrono::microseconds(500), [this, canSubmit] {
								return stopping || (canSubmit && AnyWorkLocked());
							});
						continue;
					}
					wake.wait(lock, [this] { return stopping || AnyWorkLocked(); });
				}
				if (stopping) return;
				if (!canSubmit)
					continue;
				// One pure chooser (ProducerJobs.h, 105 s3.3): core pair > on-demand request > long pair (register 115 #57).
				ProducerJobs::Queues queues;
				queues.corePairs = jobs.size();
				queues.onDemand = requests.Size();
				queues.longPairs = longPairQueue.size();
				const ProducerJobs::Choice choice = ProducerJobs::NextJob(queues);
				if (!choice.any)
					continue;   // woken with nothing to do: never touch an empty queue
				if (choice.longPairDeferred)
					for (const std::shared_ptr<LongPairWork>& waiting : longPairQueue)
						if (!waiting->deferredCounted)
						{
							waiting->deferredCounted = true;   // once per long pair, however many core pairs pass it
							++stats.longPairsDeferred;
						}
				if (choice.cls == ProducerJobs::JobClass::LongPair)
				{
					longPair = std::move(longPairQueue.front());
					longPairQueue.pop_front();
					hasWork = true;
				}
				else if (choice.cls == ProducerJobs::JobClass::OnDemand)
				{
					isRequest = requests.Pop(request);
					requestRunning = isRequest;
					if (!isRequest)
						continue;
					hasWork = true;
				}
				else
				{
					if (choice.requestWaited)
						++requestStats.coreAheadOfRequests;
					job = std::move(jobs.front());
					jobs.pop_front();
					hasWork = true;
				}
			}
			if (!hasWork)
				continue;
			// An exception escaping the worker would end the process: counted as a failure instead.
			// Three failures IN A ROW stop the producer (audit 2026-10-16: three over a whole session did).
			bool ok = false;
			bool engineRan = true;   // W2-C5b: a request or job skipped without engine work leaves the failure count alone
			try
			{
				ok = longPair ? ProcessLongPair(longPair) : isRequest ? ProcessRequest(request, engineRan) :
					testEngine ? ProcessJobForTest(job) : Process(job, engineRan);
			}
			catch (...) { ok = false; }
			if (longPair)
				FinishLongPair(*longPair, false, "the producer's long-pair run failed unexpectedly", false);   // no-op once answered
			if (isRequest && request.state && !request.state->fulfilled.load(std::memory_order_acquire))
			{
				OnDemand::PairResult failed;   // an exception before the answer: never a broken promise
				failed.status = OnDemand::Status::Failed;
				Answer(request, failed);
			}
			std::unique_lock<std::mutex> lock(mutex);
			requestRunning = false;
			if (ok)
			{
				if (engineRan)
					consecutiveFailures = 0;
				continue;
			}
			if (!HandleEngineFailureLocked(lock))
				return;
		}
	}

	bool Producer::EnsureSize(int halfW, int halfH)
	{
		if (halfW == sizeW && halfH == sizeH && engine && engine->IsOpen() && engine->ExternalHints() == longPairHintsWanted) return true;
		// Drain all in-flight staging sets and wait for BACK before reopening the engine or rebuilding textures.
		if (!DrainStagingSets(false))
			return false;
		backQueue.WaitIdle();
		FlushR6ExtrasIfStarted();
		stagingRing.Clear();
		const bool sameSizeReopen = (halfW == sizeW && halfH == sizeH &&
			lumaTex[0] != nullptr && flowTex[0] != nullptr && costTex[0] != nullptr);
		CloseCameraSession(false);   // P-NVOF-SPLIT: the staging sets are drained above; close camera session BEFORE shared engine
		engine.reset();
		hintSequence = UINT64_MAX;   // fresh NVOF handle has no prior execute; next pair must run unhinted
		// Tear down any partial allocations and withdraw/deactivate VRAM accounting on any failure
		// while preserving the exact error string and ENGINE-thread staging-ring affinity.
		auto fail = [&](std::string msg) {
			{
				std::lock_guard<std::mutex> lock(mutex);
				error = std::move(msg);
			}
			ReleaseEngine();
			stagingRing.BindEngineThread();
			return false;
		};
		if (!sameSizeReopen)
		{
			VpSkeleton::VramUsers::Instance().Withdraw(this, VpSkeleton::kUserNvofProducer);   // MV7: re-declared below for the new size
			VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserNvofProducer, true);
			for (int i = 0; i < 2; ++i)
			{
				flowTex[i].Release(); costTex[i].Release();
			}
			for (int k = 0; k < kStagingSets; ++k)
			{
				for (int i = 0; i < 2; ++i)
				{
					stagingSets[k].flowRead[i].Release();
					stagingSets[k].costRead[i].Release();
					stagingSets[k].camFlowRead[i].Release();
					stagingSets[k].camCostRead[i].Release();
				}
				stagingSets[k].eventQuery.Release();
				stagingSets[k].camEventQuery.Release();
				ReleaseStagingSetMeta(k);
			}
			for (int i = 0; i < kLumaRingSlots; ++i)
				lumaTex[i].Release();
			lumaRing.Clear();
			havePrevious = false;
		}
		// CFA-4: open with external hints only once a long pair asked for them; fall back to plain session on driver refusal.
		bool opened = false;
		for (int attempt = 0; attempt < 2 && !opened; ++attempt)
		{
			engine = MakeEngine();   // the producer's one engine factory (rule 21; P-NVOF-SPLIT)
			opened = engine->Open(device, context, halfW, halfH, preset, true, NvOpticalFlow::SessionKind::Engine, longPairHintsWanted);
			if (opened || !longPairHintsWanted)
				break;
			{
				std::lock_guard<std::mutex> lock(mutex);
				longPairHintsWhy = engine->LastError();
			}
			DebugLog::Log("Motion ahead: the session could not open with external hints for the long pair (%s); it opens without",
				longPairHintsWhy.c_str());
			longPairHintsWanted = false;
		}
		if (!opened)
			return fail(engine->LastError());
		if (!sameSizeReopen)
		{
			const int hwW = (std::max)(halfW, engine->SessionWidth()), hwH = (std::max)(halfH, engine->SessionHeight());
			const int gw = (hwW + 3) / 4, gh = (hwH + 3) / 4;
			auto make = [&](int tw, int th, DXGI_FORMAT format, bool staging, CComPtr<ID3D11Texture2D>& tex) {
				D3D11_TEXTURE2D_DESC desc{};
				desc.Width = static_cast<UINT>(tw); desc.Height = static_cast<UINT>(th);
				desc.MipLevels = 1;
				desc.ArraySize = 1;
				desc.Format = format;
				desc.SampleDesc.Count = 1;
				desc.Usage = staging ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT;
				desc.BindFlags = staging ? 0 : (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
				desc.CPUAccessFlags = staging ? D3D11_CPU_ACCESS_READ : 0;
				return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &tex));
			};
			for (int i = 0; i < kLumaRingSlots; ++i)
				if (!make(hwW, hwH, NvOpticalFlow::Engine::InputFormat(), false, lumaTex[i]))
					return fail("cannot create its textures");
			for (int i = 0; i < 2; ++i)
				if (!make(gw, gh, NvOpticalFlow::Engine::FlowFormat(), false, flowTex[i]) ||
					!make(gw, gh, NvOpticalFlow::Engine::CostFormat(), false, costTex[i]))
					return fail("cannot create its textures");
			D3D11_QUERY_DESC qd{};
			qd.Query = D3D11_QUERY_EVENT;
			for (int k = 0; k < kStagingSets; ++k)
			{
				for (int i = 0; i < 2; ++i)
					if (!make(gw, gh, NvOpticalFlow::Engine::FlowFormat(), true, stagingSets[k].flowRead[i]) ||
						!make(gw, gh, NvOpticalFlow::Engine::CostFormat(), true, stagingSets[k].costRead[i]))
						return fail("cannot create its textures");
				if (FAILED(device->CreateQuery(&qd, &stagingSets[k].eventQuery)) ||
					FAILED(device->CreateQuery(&qd, &stagingSets[k].camEventQuery)))
					return fail("cannot create its event query");
			}
			sizeW = halfW;
			sizeH = halfH;
			hwSizeW = hwW;
			hwSizeH = hwH;
			VpSkeleton::VramUsers::Instance().DeclareFixed(this, VpSkeleton::kUserNvofProducer,
				NvOpticalFlow::RingBytes(hwW, hwH, false, false) + static_cast<uint64_t>(kLumaRingSlots - 2) * static_cast<uint64_t>(hwW) * static_cast<uint64_t>(hwH));
		}
		return true;
	}

	bool Producer::Process(const Job& job, bool& engineRan)
	{
		engineRan = false;
		// A8 (4K motion feed): if the immediately preceding frame N missed with transient P1ReadKind::Unread,
		// retry N once before processing N+1 so one late half picture never costs both (N-1, N) and (N, N+1).
		if (hasDeferredUnread)
		{
			Job retry = std::move(deferredUnreadJob);
			hasDeferredUnread = false;
			deferredUnreadJob = Job{};
			if (!job.breakBefore && retry.generation == job.generation && retry.sequence + 1 == job.sequence)
			{
				bool retryRan = false;
				const bool retryOk = ProcessInternal(retry, retryRan, /*allowDeferredRetry=*/false);
				engineRan = engineRan || retryRan;
				if (!retryOk)
					return false;
			}
		}
		bool curRan = false;
		const bool ok = ProcessInternal(job, curRan, /*allowDeferredRetry=*/true);
		engineRan = engineRan || curRan;
		return ok;
	}

	bool Producer::ProcessInternal(const Job& job, bool& engineRan, bool allowDeferredRetry)
	{
		engineRan = false;
		const auto started = std::chrono::steady_clock::now();
		const double queueWaitMs = job.submitTime.time_since_epoch().count() != 0 ?
			(std::max)(0.0, std::chrono::duration<double, std::milli>(started - job.submitTime).count()) : 0.0;
		if (stoppingAtomic.load(std::memory_order_acquire))
			return true;
		// Re-check S1: never back below a generation a no-walk request already started (it would wipe the request's pair).
		if (requestOwnsGeneration && job.generation < slot->Generation())
		{
			std::lock_guard<std::mutex> lock(mutex);
			++requestStats.staleJobs;
			return true;
		}
		int halfW = 0, halfH = 0;
		VpSkeleton::P1ReadKind readHow = VpSkeleton::P1ReadKind::None;
		if (!LumaAtTargetEx(job.sequence, job.luma, lumaBuffer, halfW, halfH, "motion_ahead", &readHow, allowDeferredRetry))
		{
			if (allowDeferredRetry && readHow == VpSkeleton::P1ReadKind::Unread)
			{
				deferredUnreadJob = job;
				hasDeferredUnread = true;
			}
			return true;   // not a readable frame, flushed/released, or a size this producer does not make: nothing published (the consumer takes the matcher path, shown as a fallback)
		}
		const double lumaMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
		if (!EnsureSize(halfW, halfH)) return false;
		ReleaseStaleRequestTextures(halfW, halfH);   // W2-C5b
		// P-NVOF-SPLIT: the camera fit's own session, only while it consumes pairs (no work at all otherwise).
		const bool cameraOpen = EnsureCameraSession(halfW, halfH);
		// A new continuity generation clears the P2 slot and the chain.
		requestOwnsGeneration = false;
		if (slot->Generation() != job.generation)
		{
			stagingRing.MarkDiscardedOtherThan(job.generation);
			backQueue.SetActiveGeneration(job.generation);
			backQueue.WaitIdle();
			FlushR6ExtrasIfStarted();   // R6: preserve strict generation boundary ordering before SetGeneration clears the slot
			slot->SetGeneration(job.generation);
			publishGate.SetGeneration(job.generation);
			havePrevious = false;
			previousLuma.reset();
			lumaRing.ClearGenerationsOtherThan(job.generation);   // a new generation: no frame of the old one stays (pins too)
		}
		// A break the sequence does not show: no pair across it (MotionValidity step 1 F).
		if (job.breakBefore)
		{
			havePrevious = false;
			previousLuma.reset();
		}
		NoteWalkJob(job);   // W2-C5b
		// The engine-luma ring (105 s3.5): this frame's slot by key; the pair's first frame is looked up by key, never "the other one".
		// The chain says (N-1, N) is a pair but the ring lost N-1: counted and named (register 115 #13 / #35), never a silent skip;
		// no pair, and the chain continues from this frame.
		const PairStart start = FindPairStart(lumaRing, havePrevious, previousGeneration, previousSequence, job.generation, job.sequence);
		if (start.Lost())
			NoteRingMiss(PairStartLostText());
		int prevSlot = start.slot;
		int evicted = EngineLumaRing::kNoSlot;
		const int texIndex = lumaRing.Acquire(job.generation, job.sequence, &evicted);
		if (texIndex == EngineLumaRing::kNoSlot)
		{
			NoteRingMiss("the engine-luma ring could not hold the frame");
			havePrevious = false;
			previousLuma.reset();
			return false;
		}
		// D3 #4: guard against self-pair aliasing (e.g. after an aborted Mode::Adopt shifted ring eviction order).
		if (prevSlot != EngineLumaRing::kNoSlot && (evicted == prevSlot || texIndex == prevSlot))
		{
			NoteRingMiss("the engine-luma ring evicted the pair's first frame");
			prevSlot = EngineLumaRing::kNoSlot;
		}
		if (!WaitForLumaSlotFree(texIndex))
		{
			havePrevious = false;
			previousLuma.reset();
			return false;
		}
		UploadEngineLuma(lumaTex[texIndex], lumaBuffer.data(), halfW, halfH);
		// R3 / S10J B-4 & CAMERA-BUILD-SPEC-2 Step 2: this frame's P1-derived 8-bit engine luma is kept (one shared plane per frame)
		// while the scene camera (shared Flow) or legacy camera stream wants it; the next pair reuses it as `lumaFrom`. No copy otherwise.
		const bool wantSharedLuma = SceneCameraLumaWanted();
		std::shared_ptr<const std::vector<uint8_t>> currentLuma; // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
		if (cameraOpen || wantSharedLuma)
			currentLuma = std::make_shared<const std::vector<uint8_t>>(lumaBuffer); // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
		// Slice 16 D1 (refs/105 s3.4): if this core job is already past its deadline (frame already shown),
		// skip the NVOF pair run (counted `late`), keep its luma in the ring so (N, N+1) survives, and reset
		// temporal hints so the next pair runs non-continuous. Guarded by historyBehindRender (owner item 1).
		const bool pastDeadline = !historyBehindRender.load(std::memory_order_acquire) &&
			PastDeadline(started, job.deadline);
		bool ok = true;
		if (pastDeadline)
		{
			hintSequence = UINT64_MAX;
			camHintSequence = UINT64_MAX;
			std::lock_guard<std::mutex> lock(mutex);
			UpdateBehindLocked(true, 0.0);
		}
		else if (prevSlot != EngineLumaRing::kNoSlot)
		{
			const int prev = prevSlot;
			// The temporal hints only when the engine's last pair ended at this pair's first frame
			// (audit 2026-10-16: they carried across seeks, dropped jobs and size skips).
			// Camfix R1: and only while the temporal hints are on (SetTemporalHints / SetTemporalHintsForTest; camera default off).
			// P-NVOF-SPLIT: the SHARED stream's decision, never touched by the camera fit; the camera stream decides on its own chain.
			const bool continuous = HintsApply(PairStream::Shared, hintSequence == previousSequence && hintGeneration == job.generation);
			const bool cameraContinuous = cameraOpen &&
				HintsApply(PairStream::Camera, camHintSequence == previousSequence && camHintGeneration == job.generation);
			hintSequence = UINT64_MAX;
			camHintSequence = UINT64_MAX;
			VpIndicator::Stamp computeStamp{};
			const bool hasComputeStamp = CaptureComputeStamp(job.sequence, computeStamp);
			const uint64_t computeEpoch = CaptureComputeEpoch();
			bool ran = false, cameraRan = false;
			int setIdx = Pipeline::StagingRing<kStagingSets>::kNoSlot;
			ok = SubmitPairAsync(lumaTex[prev], lumaTex[texIndex], halfW, halfH, continuous, cameraContinuous, job.sequence, ran, cameraRan, setIdx);
			engineRan = ran;
			if (ran)
			{
				hintSequence = job.sequence;
				hintGeneration = job.generation;
			}
			if (cameraRan)
				NoteCameraRan(job.sequence, job.generation);
			if (ok && setIdx != Pipeline::StagingRing<kStagingSets>::kNoSlot)
			{
				StagingSet& s = stagingSets[setIdx];
				s.halfW = halfW;
				s.halfH = halfH;
				s.lumaSlotA = prev;
				s.lumaSlotB = texIndex;
				s.usesRequestTex = false;
				s.fromSeq = previousSequence;
				s.toSeq = job.sequence;
				s.generation = job.generation;
				s.epoch = backQueue.Epoch();
				s.isRequest = false;
				s.publishToSlot = true;
				s.forceOffChain = false;
				s.generalRates = generalRates.load(std::memory_order_acquire);
				s.hinted = continuous;
				s.hasComputeStamp = hasComputeStamp;
				s.computeStamp = computeStamp;
				s.computeEpoch = computeEpoch;
				s.sharedLumaWanted = wantSharedLuma;
				if ((s.cameraRan || wantSharedLuma) && previousLuma && currentLuma && previousLuma->size() == currentLuma->size() &&
					currentLuma->size() == static_cast<size_t>(halfW) * static_cast<size_t>(halfH))
				{
					s.lumaFrom = previousLuma;
					s.lumaTo = currentLuma;
				}
				else
				{
					s.lumaFrom.reset();
					s.lumaTo.reset();
				}
				s.submitTime = job.submitTime;
				s.workStartTime = started;
				s.queueWaitMs = queueWaitMs;
				s.lumaMs = lumaMs;
				const Pipeline::JobKey key{ job.generation, previousSequence, job.sequence, false, job.breakBefore };
				stagingRing.MarkSubmitted(setIdx, key, s.epoch, std::chrono::steady_clock::now());
			}
		}
		{
			std::lock_guard<std::mutex> lock(mutex);
			++stats.frames;
			stats.lumaMs = lumaMs;
		}
		havePrevious = true;
		previousSequence = job.sequence;
		previousGeneration = job.generation;
		previousLuma = currentLuma;
		return ok;
	}
	bool Producer::LumaAtTarget(uint64_t sequence, const VpvAnalysisLumaSource& luma, std::vector<uint8_t>& buffer, int& halfW, int& halfH,
		const char* privateSite)
	{
		return LumaAtTargetEx(sequence, luma, buffer, halfW, halfH, privateSite, nullptr, true);
	}

	bool Producer::LumaAtTargetEx(uint64_t sequence, const VpvAnalysisLumaSource& luma, std::vector<uint8_t>& buffer, int& halfW, int& halfH, // PRECISION-OK NVOF-8BIT: NVOF 8-bit luma input contract
		const char* privateSite, VpSkeleton::P1ReadKind* outHow, bool countUnreadMiss)
	{
		// The engine half (or prebuilt quarter at 4K lowRes, A5): the skeleton's P1 (one decode per frame, Acquire from this thread)
		// when it has the frame and the codes are the engine's (every format since MAP-RGB-LUMA-PROXY); on no source or a miss
		// HalfLuma8 reads the same shared luma plane / sampler (no private luma law) and the miss is counted (requestStats.p1OwnReads)
		// and shown (VectorEngine::ProducerStatusSegment).
		if (outHow)
			*outHow = VpSkeleton::P1ReadKind::None;
		if (stoppingAtomic.load(std::memory_order_acquire))
			return false;
		std::shared_ptr<VpSkeleton::IP1Source> p1;
		{
			std::lock_guard<std::mutex> lock(p1Mutex);
			p1 = p1Source;
		}
		const int tw = targetW.load(std::memory_order_acquire), th = targetH.load(std::memory_order_acquire);
		VpSkeleton::P1ReadKind how = VpSkeleton::P1ReadKind::None;
		if (!(p1 && luma.IsValid() && p1->ReadEngine8AtTarget(sequence, luma, tw, th, buffer, halfW, halfH, how) && how != VpSkeleton::P1ReadKind::None))
		{
			if (outHow)
				*outHow = how;
			// R22: a frame invalidated/flushed (BumpEpoch/FrameReleased) or a stopping producer must skip cleanly
			// rather than falling back to a private HalfLuma8 U3 CPU decode on a dead frame; counted visibly.
			if (how == VpSkeleton::P1ReadKind::Released)
			{
				p1ReleasedCount.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			// MOA-1 (one computation per shared unit): a bound P1 reader whose product is not available (Unread) still has the
			// lane making this frame's P1, so the pair is skipped, counted and shown, never decoded privately a second time.
			// A tap-depth refusal (None) and no bound source keep the own decode: the lane product is not this unit's.
			if (how == VpSkeleton::P1ReadKind::Unread)
			{
				if (countUnreadMiss)
					p1MissSkippedCount.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			if (stoppingAtomic.load(std::memory_order_acquire))
				return false;
			if (!VpLaneProducts::ComputeEngine8Half(luma, buffer, halfW, halfH, &frontPool))
				return false;   // not a readable frame: nothing to do, not a failure
			// GF-P4 MUST-12: U3 is a private copy only when the producer decoded the half luma itself (a shared P1 read is not).
			VPV_COMPUTE_ONCE_PRIVATE_AT("U3", sequence, privateSite);
			if (p1)   // a P1 reader is wired and missed: this frame's engine luma came from the producer's own read (shown, never silent)
				p1OwnReadCount.fetch_add(1, std::memory_order_relaxed);   // atomic: callers may hold `mutex`
		}
		else
		{
			if (outHow)
				*outHow = how;
			p1ReadCount.fetch_add(1, std::memory_order_relaxed);
		}
		// The de-judder's engine size: the half size, or up to kMaxExtraHalvings (4) further halvings (4K/6K/8K/16K lowRes inner).
		if (tw > 0 && th > 0 && !(tw == halfW && th == halfH))
		{
			static constexpr int kMaxExtraHalvings = 4;   // matches DejudderPolicy::SearchHalvingsFor / VectorEngine::SeedFieldFrom
			int checkW = halfW, checkH = halfH, steps = 0;
			while (steps < kMaxExtraHalvings && (checkW > tw || checkH > th))
			{
				checkW = (checkW + 1) / 2;
				checkH = (checkH + 1) / 2;
				++steps;
				if (checkW == tw && checkH == th)
					break;
			}
			if (checkW != tw || checkH != th)
				return false;   // a size this producer does not make: nothing published (the consumer takes the matcher path, shown as a fallback)
			for (int s = 0; s < steps; ++s)
			{
				const int nextW = (halfW + 1) / 2;
				const int nextH = (halfH + 1) / 2;
				quarterBuffer.resize(static_cast<size_t>(nextW) * static_cast<size_t>(nextH));
				VpLaneProducts::Engine8Quarter(buffer.data(), static_cast<uint32_t>(halfW), static_cast<uint32_t>(halfH), quarterBuffer.data());   // the shared quarter law
				buffer.swap(quarterBuffer);
				halfW = nextW;
				halfH = nextH;
			}
		}
		return true;
	}

	void Producer::ReleaseStagingSetMeta(int setIndex)
	{
		if (setIndex < 0 || setIndex >= kStagingSets)
			return;
		StagingSet& s = stagingSets[setIndex];
		s.halfW = s.halfH = 0;
		s.lumaSlotA = s.lumaSlotB = EngineLumaRing::kNoSlot;
		s.usesRequestTex = false;
		s.fromSeq = s.toSeq = s.generation = s.epoch = 0;
		s.isRequest = s.publishToSlot = s.forceOffChain = false;
		s.hinted = false;
		s.cameraRan = s.cameraHinted = false;
		s.sharedLumaWanted = false;
		s.sharedReady = false;
		s.sharedEngineMs = 0.0;
		s.sharedSubmitTime = std::chrono::steady_clock::time_point{};
		s.cameraSubmitTime = std::chrono::steady_clock::time_point{};
		s.hasComputeStamp = false;
		s.computeStamp = VpIndicator::Stamp{};
		s.computeEpoch = 0;
		s.lumaFrom.reset();
		s.lumaTo.reset();
		s.queueWaitMs = s.lumaMs = s.requestQueuedMs = 0.0;
		s.pendingRequest = OnDemand::Pending{};
	}

	void Producer::FailStagingSetRequest(int setIndex, OnDemand::Status status)
	{
		if (setIndex < 0 || setIndex >= kStagingSets)
			return;
		StagingSet& s = stagingSets[setIndex];
		if (s.isRequest && s.pendingRequest.state && !s.pendingRequest.state->fulfilled.load(std::memory_order_acquire))
		{
			OnDemand::PairResult res;
			res.status = status;
			res.queuedMs = s.requestQueuedMs;
			res.runMs = OnDemand::MsBetween(s.requestTaken, OnDemand::Clock::now());
			Answer(s.pendingRequest, std::move(res));
		}
	}

	bool Producer::SubmitPairAsync(ID3D11Texture2D* a, ID3D11Texture2D* b, int halfW, int halfH, bool continuous, bool cameraContinuous,
		uint64_t timedSequence, bool& ran, bool& cameraRan, int& outSetIndex)
	{
		ran = false;
		cameraRan = false;
		outSetIndex = Pipeline::StagingRing<kStagingSets>::kNoSlot;
		stagingRing.AssertEngineThread();
		VPV_COMPUTE_ONCE_AT("nvof.pair", timedSequence, 0);
		// D3 #3: if switching the shared session out of external-hints mode, drain in-flight staging sets
		// and unregister shared input textures from cameraEngine before nvOFDestroy runs inside ReinitHintsMode.
		if (engine && engine->NeedsHintsModeSwitch(false))
		{
			if (!PrepareForHintsModeSwitch(false))
				return false;
		}
		int setIdx = stagingRing.AcquireFree();
		if (setIdx == Pipeline::StagingRing<kStagingSets>::kNoSlot)
		{
			const int oldest = stagingRing.OldestSubmitted();
			if (oldest == Pipeline::StagingRing<kStagingSets>::kNoSlot || !DrainStagingSets(false, oldest))
				return false;
			setIdx = stagingRing.AcquireFree();
			if (setIdx == Pipeline::StagingRing<kStagingSets>::kNoSlot)
				return false;
		}
		// Slice 16 P2 (105 s3.6): steady path never drains inside NvOpticalFlow::Engine::Run (nullptr timing);
		// wall time is measured non-blockingly from submit -> stagingSets[setIdx].eventQuery signalling S_OK.
		const auto sharedStart = std::chrono::steady_clock::now();
		if (!engine->Run(a, b, flowTex[0], flowTex[1], costTex[0], costTex[1], nullptr, continuous))
		{
			std::lock_guard<std::mutex> lock(mutex);
			error = engine->LastError();
			return false;
		}
		ran = true;
		StagingSet& s = stagingSets[setIdx];
		for (int i = 0; i < 2; ++i)
		{
			context->CopyResource(s.flowRead[i], flowTex[i]);
			context->CopyResource(s.costRead[i], costTex[i]);
		}
		// RA1-M2: close the shared event query right after the shared readback copies so shared engineMs / serviceMs
		// never include the camera NVOF run.
		context->End(s.eventQuery);
		s.sharedSubmitTime = sharedStart;
		s.sharedReady = false;
		s.sharedEngineMs = 0.0;
		// P-NVOF-SPLIT: the camera fit's own session runs the SAME two textures after the shared run (serial on this thread; the shared
		// run, its deadlines and its late accounting are already settled). A camera failure is the camera's: shown (Failed), the
		// shared pair above is unaffected and still published.
		if (cameraEngine && cameraEngine->IsOpen() &&
			CameraSession() != CameraSessionState::Failed && CameraSession() != CameraSessionState::Shed)
		{
			context->Flush();   // submit the shared query ahead of the camera NVOF run so it can signal independently
			const auto cameraStart = std::chrono::steady_clock::now();
			if (cameraEngine->Run(a, b, camFlowTex[0], camFlowTex[1], camCostTex[0], camCostTex[1], nullptr, cameraContinuous))
			{
				for (int i = 0; i < 2; ++i)
				{
					context->CopyResource(s.camFlowRead[i], camFlowTex[i]);
					context->CopyResource(s.camCostRead[i], camCostTex[i]);
				}
				if (s.camEventQuery)
					context->End(s.camEventQuery);
				cameraRan = true;
				s.cameraSubmitTime = cameraStart;
				s.cameraRan = true;
				s.cameraHinted = cameraContinuous;
			}
			else
				FailCameraSession("the camera session's pair failed: " + cameraEngine->LastError());
		}
		context->Flush();
		outSetIndex = setIdx;
		(void)halfW;
		(void)halfH;
		return true;
	}

	bool Producer::MapAndForwardStagingSet(int setIndex, double engineMs)
	{
		stagingRing.AssertEngineThread();
		StagingSet& s = stagingSets[setIndex];
		const auto mapStart = std::chrono::steady_clock::now();
		auto flow = std::make_shared<Flow>();
		flow->halfW = s.halfW;
		flow->halfH = s.halfH;
		flow->gridW = (s.halfW + 3) / 4;
		flow->gridH = (s.halfH + 3) / 4;
		ApplyActivePictureToFlow(*flow, s.toSeq);
		// Reads one stream's staging copies (flow, cost; forward then backward) into `f`; false (error set) on a map failure.
		auto readStream = [&](Flow& f, CComPtr<ID3D11Texture2D>* flowRead, CComPtr<ID3D11Texture2D>* costRead, bool reportSharedError) {
			const size_t cells = static_cast<size_t>(f.gridW) * f.gridH;
			for (int i = 0; i < 2; ++i)
			{
				std::vector<int16_t>& vectors = i == 0 ? f.forward : f.backward;
				std::vector<uint8_t>& costs = i == 0 ? f.forwardCost : f.backwardCost;
				vectors.resize(cells * 2);
				costs.resize(cells);
				D3D11_MAPPED_SUBRESOURCE map{};
				const HRESULT flowMapHr = flowRead[i] ? context->Map(flowRead[i], 0, D3D11_MAP_READ, 0, &map) : E_POINTER;
				if (FAILED(flowMapHr) || !map.pData)
				{
					if (SUCCEEDED(flowMapHr) && flowRead[i])
						context->Unmap(flowRead[i], 0);
					if (reportSharedError)
					{
						std::lock_guard<std::mutex> lock(mutex);
						error = "staging flow map failed";
					}
					return false;
				}
				for (int y = 0; y < f.gridH; ++y)
					std::memcpy(&vectors[static_cast<size_t>(y) * f.gridW * 2],
						static_cast<const uint8_t*>(map.pData) + static_cast<size_t>(y) * map.RowPitch,
						static_cast<size_t>(f.gridW) * 4);
				context->Unmap(flowRead[i], 0);
				const HRESULT costMapHr = costRead[i] ? context->Map(costRead[i], 0, D3D11_MAP_READ, 0, &map) : E_POINTER;
				if (FAILED(costMapHr) || !map.pData)
				{
					if (SUCCEEDED(costMapHr) && costRead[i])
						context->Unmap(costRead[i], 0);
					if (reportSharedError)
					{
						std::lock_guard<std::mutex> lock(mutex);
						error = "staging cost map failed";
					}
					return false;
				}
				for (int y = 0; y < f.gridH; ++y)
					std::memcpy(&costs[static_cast<size_t>(y) * f.gridW],
						static_cast<const uint8_t*>(map.pData) + static_cast<size_t>(y) * map.RowPitch,
						static_cast<size_t>(f.gridW));
				context->Unmap(costRead[i], 0);
			}
			return true;
		};
		if (!readStream(*flow, s.flowRead, s.costRead, true))
			return false;
		// RA1-M2: capture shared mapMs before mapping the camera stream so shared serviceMs excludes camera readback.
		const double mapMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mapStart).count();
		// P-NVOF-SPLIT: the camera stream's readback rides the same pair. Its failure is the camera's (shown), never the shared pair's.
		std::shared_ptr<Flow> cameraFlow;
		if (s.cameraRan)
		{
			cameraFlow = std::make_shared<Flow>();
			cameraFlow->halfW = flow->halfW;
			cameraFlow->halfH = flow->halfH;
			cameraFlow->gridW = flow->gridW;
			cameraFlow->gridH = flow->gridH;
			ApplyActivePictureToFlow(*cameraFlow, s.toSeq);
			if (!readStream(*cameraFlow, s.camFlowRead, s.camCostRead, false))
			{
				cameraFlow.reset();
				FailCameraSession("the camera session's readback failed");
			}
		}

		if (PassTimers::Sampler().Take(s.toSeq) && engineMs > 0.0)
			PassTimers::Inbox::Motion().Post(PassTimers::Kind::GpuGroup, "motion: NVOF producer engine (wall)", engineMs);
		if (engineMs > 0.0)
			GpuAttribution::NoteExternalTimed("nvof execute (wall)", "motion_engine_nvof",
				static_cast<uint64_t>(engineMs * 1e6 + 0.5));

		BackItem item;
		// CAMERA-BUILD-SPEC-2 Step 2: attach lumaFrom / lumaTo directly on the shared hinted Flow when the scene camera
		// wants them (zero second NVOF session, Flow::camera stays null). Keep legacy cameraFlow path intact for isolated tests.
		if (s.sharedLumaWanted)
		{
			flow->lumaFrom = s.lumaFrom;
			flow->lumaTo = s.lumaTo;
		}
		if (cameraFlow)
		{
			cameraFlow->lumaFrom = std::move(s.lumaFrom);
			cameraFlow->lumaTo = std::move(s.lumaTo);
		}
		else
		{
			s.lumaFrom.reset();
			s.lumaTo.reset();
		}
		item.cameraRan = cameraFlow != nullptr;
		// The camera stream's own cost, timed like the shared engineMs (wall, submit -> readback mapped): from the camera run's submit.
		item.cameraMs = cameraFlow ? (std::max)(0.0,
			std::chrono::duration<double, std::milli>(mapStart - s.cameraSubmitTime).count()) : 0.0;
		item.cameraHinted = cameraFlow != nullptr && s.cameraHinted;
		flow->camera = std::move(cameraFlow);
		item.flow = std::move(flow);
		item.fromSeq = s.fromSeq;
		item.toSeq = s.toSeq;
		item.generation = s.generation;
		item.epoch = s.epoch;
		item.isRequest = s.isRequest;
		item.publishToSlot = s.publishToSlot;
		item.forceOffChain = s.forceOffChain;
		item.generalRates = s.generalRates;
		item.hinted = s.hinted;
		item.hasComputeStamp = s.hasComputeStamp;
		item.computeStamp = s.computeStamp;
		item.computeEpoch = s.computeEpoch;
		item.submitTime = s.submitTime;
		item.workStartTime = s.workStartTime;
		item.stage.queueWaitMs = s.queueWaitMs;
		item.stage.lumaMs = s.lumaMs;
		item.stage.engineMs = engineMs;
		item.stage.mapMs = mapMs;
		item.pendingRequest = std::move(s.pendingRequest);
		item.requestTaken = s.requestTaken;
		item.requestQueuedMs = s.requestQueuedMs;

		const uint64_t gen = item.generation;
		const uint64_t ep = item.epoch;
		const bool ignoreGen = item.forceOffChain;
		backQueue.Push(std::move(item), gen, ep, ignoreGen);
		return true;
	}

	bool Producer::PollReadyStagingSets(bool& anyCompleted)
	{
		anyCompleted = false;
		if (!context)
			return true;
		stagingRing.AssertEngineThread();
		for (;;)
		{
			const int oldest = stagingRing.OldestSubmitted();
			if (oldest == Pipeline::StagingRing<kStagingSets>::kNoSlot)
				return true;
			StagingSet& s = stagingSets[oldest];
			if (!s.sharedReady)
			{
				const HRESULT hr = s.eventQuery ? context->GetData(s.eventQuery, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) : S_OK;
				if (hr == S_FALSE)
					return true;
				if (FAILED(hr))
				{
					FailStagingSetRequest(oldest, OnDemand::Status::Failed);
					ReleaseStagingSetMeta(oldest);
					stagingRing.Release(oldest);
					std::lock_guard<std::mutex> lock(mutex);
					error = "staging event query failed";
					return false;
				}
				const auto now = std::chrono::steady_clock::now();
				const auto& slotMeta = stagingRing.At(oldest);
				const auto start = s.sharedSubmitTime.time_since_epoch().count() != 0 ? s.sharedSubmitTime : slotMeta.submittedAt;
				s.sharedEngineMs = (std::max)(0.0, std::chrono::duration<double, std::milli>(now - start).count());
				s.sharedReady = true;
			}
			// RA1-M2: wait for the camera completion query before mapping or releasing camFlowRead/camCostRead, while
			// preserving the already-frozen sharedEngineMs. A camera query failure affects only the camera stream.
			if (s.cameraRan && s.camEventQuery)
			{
				const HRESULT camHr = context->GetData(s.camEventQuery, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
				if (camHr == S_FALSE)
					return true;
				if (FAILED(camHr))
				{
					s.cameraRan = false;
					FailCameraSession("the camera session's completion query failed");
				}
			}
			const auto& slotMeta = stagingRing.At(oldest);
			const double engineMs = s.sharedEngineMs;
			const bool discarded = slotMeta.discarded;
			stagingRing.MarkReady(oldest);
			bool ok = true;
			if (discarded)
			{
				FailStagingSetRequest(oldest, OnDemand::Status::Late);
			}
			else
			{
				ok = MapAndForwardStagingSet(oldest, engineMs);
				if (!ok)
				{
					FailStagingSetRequest(oldest, OnDemand::Status::Failed);
				}
				else
				{
					std::lock_guard<std::mutex> lock(mutex);
					consecutiveFailures = 0;
				}
			}
			ReleaseStagingSetMeta(oldest);
			stagingRing.Release(oldest);
			anyCompleted = true;
			if (!ok)
				return false;
		}
	}

	bool Producer::DrainStagingSets(bool discard, int targetSlot)
	{
		if (!context)
		{
			for (int k = 0; k < kStagingSets; ++k)
			{
				if (targetSlot == -1 || targetSlot == k)
				{
					FailStagingSetRequest(k, OnDemand::Status::Unavailable);
					ReleaseStagingSetMeta(k);
				}
			}
			if (targetSlot == -1)
				stagingRing.Clear();
			return true;
		}
		stagingRing.AssertEngineThread();
		if (discard)
			stagingRing.MarkAllDiscarded();
		if (context) context->Flush();
		const auto t0 = std::chrono::steady_clock::now();
		bool hadPollFailure = false;
		for (;;)
		{
			if ((targetSlot != -1 && stagingRing.At(targetSlot).state == Pipeline::SlotState::Free) ||
				(targetSlot == -1 && stagingRing.SubmittedCount() == 0))
				return !hadPollFailure;
			bool deviceLost = (device != nullptr) && FAILED(device->GetDeviceRemovedReason());
			const bool timedOut = !deviceLost && (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(10));
			bool any = false;
			if (!deviceLost && !timedOut)
			{
				if (!PollReadyStagingSets(any))
				{
					deviceLost = (device != nullptr) && FAILED(device->GetDeviceRemovedReason());
					if (!deviceLost)
					{
						// PollReadyStagingSets already waited on and released the failed oldest slot;
						// keep draining younger Submitted slots until their GPU fences genuinely signal.
						hadPollFailure = true;
						continue;
					}
				}
			}
			if (deviceLost || timedOut)
			{
				{
					std::lock_guard<std::mutex> lock(mutex);
					error = deviceLost ? "staging drain: device removed" : "staging drain timed out (10 s)";
				}
				for (int k = 0; k < kStagingSets; ++k)
					if ((targetSlot == -1 || targetSlot == k) && (discard || stagingRing.At(k).state == Pipeline::SlotState::Submitted))
					{
						FailStagingSetRequest(k, OnDemand::Status::Unavailable);
						ReleaseStagingSetMeta(k);
					}
				if (targetSlot == -1) stagingRing.Clear();
				else if (targetSlot >= 0 && targetSlot < kStagingSets && stagingRing.At(targetSlot).state == Pipeline::SlotState::Submitted)
					stagingRing.Release(targetSlot);
				if (timedOut && !deviceLost)
				{
					// Retire uncompleted D3D11 staging/luma resources via COM refcounting rather than reusing them in flight.
					ReleaseEngine();
					stagingRing.BindEngineThread();
				}
				return false;
			}
			if ((targetSlot != -1 && stagingRing.At(targetSlot).state == Pipeline::SlotState::Free) ||
				(targetSlot == -1 && stagingRing.SubmittedCount() == 0))
				return !hadPollFailure;
			if (!any)
				std::this_thread::sleep_for(std::chrono::microseconds(250));
		}
	}

	bool Producer::WaitForLumaSlotFree(int lumaSlot)
	{
		if (lumaSlot == EngineLumaRing::kNoSlot || stagingRing.SubmittedCount() == 0)
			return true;
		for (int k = 0; k < kStagingSets; ++k)
		{
			if (stagingRing.At(k).state == Pipeline::SlotState::Submitted &&
				(stagingSets[k].lumaSlotA == lumaSlot || stagingSets[k].lumaSlotB == lumaSlot))
			{
				if (!DrainStagingSets(false, k))
					return false;
			}
		}
		return true;
	}

	bool Producer::WaitForRequestTexFree()
	{
		if (stagingRing.SubmittedCount() == 0)
			return true;
		for (int k = 0; k < kStagingSets; ++k)
		{
			if (stagingRing.At(k).state == Pipeline::SlotState::Submitted && stagingSets[k].usesRequestTex)
			{
				if (!DrainStagingSets(false, k))
					return false;
			}
		}
		return true;
	}

	// ---- W2-C5b: on-demand requests (OnDemandEstimate.h) ---------------------------------------------------------------

	bool Producer::EnsureRequestTextures(int w, int h)
	{
		if (requestTex[0] && requestTex[1] && requestTexW == w && requestTexH == h) return true;
		ReleaseRequestTextures();
		const int texW = (w == sizeW && hwSizeW > w) ? hwSizeW : w;
		const int texH = (h == sizeH && hwSizeH > h) ? hwSizeH : h;
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = static_cast<UINT>(texW); desc.Height = static_cast<UINT>(texH);
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = NvOpticalFlow::Engine::InputFormat();
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;   // as the chain's luma textures
		for (int i = 0; i < 2; ++i)
			if (FAILED(device->CreateTexture2D(&desc, nullptr, &requestTex[i])))
			{
				ReleaseRequestTextures();
				std::lock_guard<std::mutex> lock(mutex);
				error = "cannot create its request textures";
				return false;
			}
		requestTexW = w;
		requestTexH = h;
		// Their own declaration (owner key: the pair's address), beside the ring's; made on the first off-chain request only,
		// so a producer that never serves one declares nothing more.
		VpSkeleton::VramUsers::Instance().DeclareFixed(&requestTex[0], VpSkeleton::kUserNvofProducer,
			2ull * static_cast<uint64_t>(texW) * static_cast<uint64_t>(texH));
		return true;
	}

	void Producer::ReleaseRequestTextures()
	{
		if (engine)
		{
			engine->Unregister(requestTex[0]);
			engine->Unregister(requestTex[1]);
		}
		if (cameraEngine)
		{
			cameraEngine->Unregister(requestTex[0]);
			cameraEngine->Unregister(requestTex[1]);
		}
		if (requestTex[0] || requestTex[1])
			VpSkeleton::VramUsers::Instance().Withdraw(&requestTex[0], VpSkeleton::kUserNvofProducer);
		requestTex[0].Release();
		requestTex[1].Release();
		requestTexW = requestTexH = 0;
	}

	OnDemand::PairFuture Producer::Request(OnDemand::PairRequest request)
	{
		using OnDemand::Status;
		OnDemand::PairFuture future;
		{
			std::lock_guard<std::mutex> lock(mutex);
			++requestStats.requests;
			if (!running.load(std::memory_order_acquire) || stopping || recovery.Recovering())
			{
				++requestStats.unavailable;
				return OnDemand::PairFuture::Answered(Status::Unavailable);
			}
			if (request.budgetMs <= 0.0)
			{
				++requestStats.noBudget;
				return OnDemand::PairFuture::Answered(Status::NoBudget);
			}
			if (request.to <= request.from)
			{
				++requestStats.refused;
				return OnDemand::PairFuture::Answered(Status::Refused);
			}
			// Compute once: the pair is already in the slot (the walk made it, or an earlier request).
			if (slot->Generation() == request.generation && slot->Has(request.from, request.to))
				if (MotionAhead::FlowPtr flow = slot->Find(request.from, request.to))
				{
					++requestStats.fromSlot;
					return OnDemand::PairFuture::Answered(Status::FromSlot, std::move(flow));
				}
			future = requests.Push(std::move(request), OnDemand::Clock::now(), &requestStats.refused);
		}
		wake.notify_all();
		return future;
	}

	Producer::RequestStats Producer::GetRequestStats() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		RequestStats s = requestStats;
		s.p1Reads = p1ReadCount.load(std::memory_order_relaxed);
		s.p1OwnReads = p1OwnReadCount.load(std::memory_order_relaxed);
		s.p1Released = p1ReleasedCount.load(std::memory_order_relaxed);
		s.p1MissSkipped = p1MissSkippedCount.load(std::memory_order_relaxed);
		return s;
	}

	void Producer::Answer(OnDemand::Pending& pending, OnDemand::PairResult result)
	{
		using OnDemand::Status;
		const Status status = result.status;
		const double queuedMs = result.queuedMs, runMs = result.runMs;
		if (!OnDemand::Fulfil(*pending.state, std::move(result)))
			return;
		std::lock_guard<std::mutex> lock(mutex);
		switch (status)
		{
		case Status::Ready: ++requestStats.ready; break;
		case Status::FromSlot: ++requestStats.fromSlot; break;
		case Status::Late: ++requestStats.late; break;
		case Status::Refused: ++requestStats.refused; break;
		case Status::Failed: ++requestStats.failed; break;
		case Status::Unavailable: ++requestStats.unavailable; break;
		case Status::NoBudget: ++requestStats.noBudget; break;
		default: break;
		}
		requestStats.lastQueuedMs = queuedMs;
		if (status == Status::Ready)
		{
			requestStats.lastRunMs = runMs;
			requestStats.runMsSum += runMs;
		}
	}

	bool Producer::ProcessRequest(OnDemand::Pending& pending, bool& engineRan)
	{
		engineRan = false;
		using OnDemand::Status;
		using OnDemand::Mode;
		const auto taken = OnDemand::Clock::now();
		const OnDemand::PairRequest& rq = pending.request;
		OnDemand::PairResult result;
		result.queuedMs = OnDemand::MsBetween(pending.state->issued, taken);
		auto answer = [&](Status status) {
			result.status = status;
			result.runMs = OnDemand::MsBetween(taken, OnDemand::Clock::now());
			Answer(pending, std::move(result));
		};
		// The asker gave up, or the deadline passed while it waited: no GPU work.
		if (pending.state->abandoned.load(std::memory_order_acquire) || taken > pending.state->deadline)
		{
			answer(Status::Late);
			return true;
		}
		// The walk may have made it meanwhile (compute once).
		if (slot->Generation() == rq.generation && slot->Has(rq.from, rq.to))
			if ((result.flow = slot->Find(rq.from, rq.to)) != nullptr)
			{
				answer(Status::FromSlot);
				return true;
			}
		// The generation (audit MUST 1): the stream's generation only moves forward and the walk owns its changes.
		// Older than the slot's: the stream moved on after the request was issued -> Late, no GPU work. Newer while the
		// walk is present: run off the chain (no slot, chain or generation change, nothing published). Newer with no walk
		// (low latency without look-ahead jobs): the request starts the new generation, as a job would.
		const uint64_t slotGeneration = slot->Generation();
		bool walkActive = false;
		{
			std::lock_guard<std::mutex> lock(mutex);
			walkActive = WalkActiveLocked();
			if (rq.generation < slotGeneration)
				++requestStats.staleGeneration;
		}
		if (rq.generation < slotGeneration)
		{
			answer(Status::Late);
			return true;
		}
		const bool forceOffChain = rq.generation > slotGeneration && walkActive;
		int w = 0, h = 0;
		if (!testEngine)
		{
			if (!LumaAtTarget(rq.to, rq.lumaTo, lumaBuffer, w, h, "motion_ahead_request"))
			{
				answer(Status::Failed);   // not a readable frame / a size not made: nothing to run, not an engine failure
				return true;
			}
			engineRan = true;   // EnsureSize may open the engine: from here on a failure is the engine's
			if (!EnsureSize(w, h))
			{
				answer(Status::Failed);
				return false;
			}
			ReleaseStaleRequestTextures(w, h);
		}
		const bool cameraOpen = !testEngine && EnsureCameraSession(w, h);   // P-NVOF-SPLIT: the camera stream runs on-demand pairs too
		engineRan = true;
		// A newer generation with no walk clears the P2 slot and the chain, exactly as for a job.
		if (rq.generation > slotGeneration && !forceOffChain)
		{
			if (!testEngine)
			{
				stagingRing.MarkDiscardedOtherThan(rq.generation);
				backQueue.SetActiveGeneration(rq.generation);
				backQueue.WaitIdle();
			}
			FlushR6ExtrasIfStarted();
			publishGate.SetGeneration(rq.generation);
			slot->SetGeneration(rq.generation);
			havePrevious = false;
			previousLuma.reset();
			testPrevLuma.clear();
			testPrevHalfW = testPrevHalfH = 0;
			lumaRing.ClearGenerationsOtherThan(rq.generation);   // a new generation: no frame of the old one stays
			requestOwnsGeneration = true;
		}
		OnDemand::ChainState chain;
		chain.havePrevious = havePrevious;
		chain.previousSequence = previousSequence;
		chain.previousGeneration = previousGeneration;
		chain.slotGeneration = slot->Generation();
		const Mode mode = forceOffChain ? Mode::OffChain : OnDemand::ChooseMode(chain, rq);
		if (forceOffChain)
		{
			std::lock_guard<std::mutex> lock(mutex);
			++requestStats.forcedOffChain;
		}
		if (mode == Mode::Adopt && walkActive)
			adoptOverWalk = true;   // the walk's next job may now sit behind the chain (counted in NoteWalkJob)
		bool ok = true;
		std::shared_ptr<Flow> flow;
		bool ran = false;
		if (testEngine)
		{
			VpIndicator::Stamp reqStamp{};
			const bool hasReqStamp = CaptureComputeStamp(rq.to, reqStamp);
			const uint64_t reqEpoch = CaptureComputeEpoch();
			flow = std::make_shared<Flow>();
			ok = testEngine->request ? testEngine->request(rq, mode, *flow) : true;
			ran = ok;
			if (!ok) flow.reset();
			// W23-REG-L2: match GPU path — advance chain only when testEngine succeeded, clear on failure.
			if (mode != Mode::OffChain)
			{
				if (ok && flow)
				{
					havePrevious = true;
					previousSequence = rq.to;
					previousGeneration = rq.generation;
				}
				else
				{
					havePrevious = false;
					previousLuma.reset();
				}
			}
			{
				std::lock_guard<std::mutex> lock(mutex);
				if (mode == Mode::Chain) ++requestStats.chainRuns;
				else if (mode == Mode::Adopt) ++requestStats.adoptRuns;
				else ++requestStats.offChainRuns;
			}
			if (!ok || !flow)
			{
				answer(Status::Failed);
				return false;
			}
			if (rq.Adjacent() && !forceOffChain)
			{
				FlushR6ExtrasIfStarted();
				// On-demand requests publish without advancing the sequential walk's OrderedPublishGate::lastTo_
				// watermark; slot->Publish enforces generation match and to > from atomically.
				slot->Publish(rq.from, rq.to, rq.generation, flow, hasReqStamp, reqStamp, reqEpoch);
			}
			engineReady = true;
			result.flow = flow;
			answer(Status::Ready);
			return true;
		}
		const bool wantSharedLuma = SceneCameraLumaWanted();
		const bool wantLuma = cameraOpen || wantSharedLuma;
		const size_t expectedLumaBytes = static_cast<size_t>(w) * static_cast<size_t>(h);
		bool haveRequestFromLuma = false;
		if (mode != Mode::Chain)
		{
			int fw = 0, fh = 0;
			if (!LumaAtTarget(rq.from, rq.lumaFrom, requestLumaBuffer, fw, fh, "motion_ahead_request") || fw != w || fh != h)
			{
				engineRan = false;        // nothing ran: leaves the failure count alone
				answer(Status::Failed);   // the two frames are not one size: no pair
				return true;
			}
			haveRequestFromLuma = (requestLumaBuffer.size() == expectedLumaBytes);
		}
		else if (wantLuma && (!previousLuma || previousLuma->size() != expectedLumaBytes))
		{
			// BH3-5: when sceneCameraLumaWanted (or cameraOpen) flips false -> true mid-chain,
			// previousLuma is still absent; re-read rq.from into requestLumaBuffer so this Mode::Chain
			// on-demand pair carries lumaFrom/lumaTo instead of dropping both planes.
			int fw = 0, fh = 0;
			if (LumaAtTarget(rq.from, rq.lumaFrom, requestLumaBuffer, fw, fh, "motion_ahead_request") &&
				fw == w && fh == h && requestLumaBuffer.size() == expectedLumaBytes)
			{
				haveRequestFromLuma = true;
			}
		}
		ID3D11Texture2D* texFrom = nullptr;
		ID3D11Texture2D* texTo = nullptr;
		int lumaSlotA = EngineLumaRing::kNoSlot;
		int lumaSlotB = EngineLumaRing::kNoSlot;
		bool usesReqTex = false;
		// The engine-luma ring (105 s3.5): frames by key. Chain pairs the chain's last frame with `to`; Adopt puts `from` and `to` in.
		if (mode == Mode::Chain)
		{
			const int fromIndex = lumaRing.Find(previousGeneration, previousSequence);
			int evicted = EngineLumaRing::kNoSlot;
			const int toIndex = lumaRing.Acquire(rq.generation, rq.to, &evicted);
			if (fromIndex == EngineLumaRing::kNoSlot || toIndex == EngineLumaRing::kNoSlot || fromIndex == toIndex || evicted == fromIndex)
			{
				NoteRingMiss("the engine-luma ring lost the chain's last frame");
				havePrevious = false;
				previousLuma.reset();
				engineRan = false;        // nothing ran: leaves the failure count alone
				answer(Status::Failed);   // the chain's last frame is not held: no pair (cannot happen while the chain is valid)
				return true;
			}
			if (!WaitForLumaSlotFree(toIndex))
			{
				havePrevious = false;
				previousLuma.reset();
				answer(Status::Failed);
				return false;
			}
			UploadEngineLuma(lumaTex[toIndex], lumaBuffer.data(), w, h);
			texFrom = lumaTex[fromIndex];
			texTo = lumaTex[toIndex];
			lumaSlotA = fromIndex;
			lumaSlotB = toIndex;
		}
		else if (mode == Mode::Adopt)
		{
			const int fromIndex = lumaRing.Acquire(rq.generation, rq.from);
			int evictedTo = EngineLumaRing::kNoSlot;
			const int toIndex = lumaRing.Acquire(rq.generation, rq.to, &evictedTo);
			if (fromIndex == EngineLumaRing::kNoSlot || toIndex == EngineLumaRing::kNoSlot || fromIndex == toIndex || evictedTo == fromIndex)
			{
				NoteRingMiss("the engine-luma ring could not hold the adopted pair");
				havePrevious = false;
				previousLuma.reset();
				engineRan = false;
				answer(Status::Failed);
				return true;
			}
			if (!WaitForLumaSlotFree(fromIndex) || !WaitForLumaSlotFree(toIndex))
			{
				havePrevious = false;
				previousLuma.reset();
				answer(Status::Failed);
				return false;
			}
			UploadEngineLuma(lumaTex[fromIndex], requestLumaBuffer.data(), w, h);
			UploadEngineLuma(lumaTex[toIndex], lumaBuffer.data(), w, h);
			texFrom = lumaTex[fromIndex];
			texTo = lumaTex[toIndex];
			lumaSlotA = fromIndex;
			lumaSlotB = toIndex;
		}
		else
		{
			if (!WaitForRequestTexFree() || !EnsureRequestTextures(w, h))
			{
				answer(Status::Failed);
				return false;
			}
			UploadEngineLuma(requestTex[0], requestLumaBuffer.data(), w, h);
			UploadEngineLuma(requestTex[1], lumaBuffer.data(), w, h);
			texFrom = requestTex[0];
			texTo = requestTex[1];
			usesReqTex = true;
		}
		// The temporal hints only for an adjacent Chain pair right after the engine's last pair ended at `from`.
		// Camfix R1: through HintsApply like the scheduled path, so the displayed hints state is the real one.
		const bool continuous = HintsApply(PairStream::Shared,
			mode == Mode::Chain && rq.Adjacent() && hintSequence == rq.from && hintGeneration == rq.generation);
		const bool cameraContinuous = cameraOpen &&
			HintsApply(PairStream::Camera, mode == Mode::Chain && rq.Adjacent() && camHintSequence == rq.from && camHintGeneration == rq.generation);
		camHintSequence = UINT64_MAX;
		hintSequence = UINT64_MAX;   // any run here moves the engine's internal hint state
		requestResetHints = true;    // a walk pair that would have used them runs without (counted in NoteWalkJob)
		VpIndicator::Stamp reqStamp{};
		const bool hasReqStamp = CaptureComputeStamp(rq.to, reqStamp);
		const uint64_t reqEpoch = CaptureComputeEpoch();
		int setIdx = Pipeline::StagingRing<kStagingSets>::kNoSlot;
		bool cameraRan = false;
		ok = SubmitPairAsync(texFrom, texTo, w, h, continuous, cameraContinuous, rq.to, ran, cameraRan, setIdx);
		if (ran && mode != Mode::OffChain && rq.Adjacent())
		{
			hintSequence = rq.to;
			hintGeneration = rq.generation;
		}
		if (cameraRan && mode != Mode::OffChain && rq.Adjacent())
			NoteCameraRan(rq.to, rq.generation);
		// D3 #8 + BH3-5: capture the pair's luma planes before advancing previousLuma so R3 photometric refinement
		// and the scene camera receive lumaFrom / lumaTo on on-demand pairs (including Mode::Chain toggle transitions).
		using Luma8 = std::vector<uint8_t>; // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
		std::shared_ptr<const Luma8> reqLumaFrom;
		std::shared_ptr<const Luma8> reqLumaTo;
		if (wantLuma && ok && setIdx != Pipeline::StagingRing<kStagingSets>::kNoSlot)
		{
			if (lumaBuffer.size() == expectedLumaBytes)
				reqLumaTo = std::make_shared<const Luma8>(lumaBuffer);
			if (mode == Mode::Chain && previousLuma && previousLuma->size() == expectedLumaBytes)
				reqLumaFrom = previousLuma;
			else if (haveRequestFromLuma && requestLumaBuffer.size() == expectedLumaBytes)
				reqLumaFrom = std::make_shared<const Luma8>(requestLumaBuffer);
		}
		// W23-NEON-H2: only advance the chain (and update previousLuma) when SubmitPairAsync succeeded;
		// on failure clear previousLuma so the next walk pair never mixes frame N with N+2.
		if (mode != Mode::OffChain)
		{
			if (ok && setIdx != Pipeline::StagingRing<kStagingSets>::kNoSlot)
			{
				havePrevious = true;
				previousSequence = rq.to;
				previousGeneration = rq.generation;
				if (wantLuma)
					previousLuma = reqLumaTo;
				else
					previousLuma.reset();
			}
			else
			{
				havePrevious = false;
				previousLuma.reset();
			}
		}
		{
			std::lock_guard<std::mutex> lock(mutex);
			if (mode == Mode::Chain) ++requestStats.chainRuns;
			else if (mode == Mode::Adopt) ++requestStats.adoptRuns;
			else ++requestStats.offChainRuns;
		}
		if (!ok || setIdx == Pipeline::StagingRing<kStagingSets>::kNoSlot)
		{
			answer(Status::Failed);
			return false;   // counted like a failed job (three in a row stop and restart the producer)
		}
		// Requests ride the same staging + BackQueue stages so their publish and answer stay strictly ordered.
		StagingSet& s = stagingSets[setIdx];
		s.halfW = w;
		s.halfH = h;
		s.lumaSlotA = lumaSlotA;
		s.lumaSlotB = lumaSlotB;
		s.usesRequestTex = usesReqTex;
		s.fromSeq = rq.from;
		s.toSeq = rq.to;
		s.generation = rq.generation;
		s.epoch = backQueue.Epoch();
		s.isRequest = true;
		s.publishToSlot = rq.Adjacent() && !forceOffChain;
		s.forceOffChain = forceOffChain;
		s.generalRates = generalRates.load(std::memory_order_acquire);
		s.hinted = continuous;
		s.hasComputeStamp = hasReqStamp;
		s.computeStamp = reqStamp;
		s.computeEpoch = reqEpoch;
		s.sharedLumaWanted = wantSharedLuma;
		if ((s.cameraRan || wantSharedLuma) && reqLumaFrom && reqLumaTo && reqLumaFrom->size() == reqLumaTo->size() &&
			reqLumaTo->size() == expectedLumaBytes)
		{
			s.lumaFrom = std::move(reqLumaFrom);
			s.lumaTo = std::move(reqLumaTo);
		}
		else
		{
			s.lumaFrom.reset();
			s.lumaTo.reset();
		}
		s.requestTaken = taken;
		s.requestQueuedMs = result.queuedMs;
		s.pendingRequest = std::move(pending);
		const Pipeline::JobKey key{ rq.generation, rq.from, rq.to, true, false };
		stagingRing.MarkSubmitted(setIdx, key, s.epoch, std::chrono::steady_clock::now());
		return true;
	}

	void Producer::NoteRingMiss(const char* what)
	{
		{
			std::lock_guard<std::mutex> lock(mutex);
			++requestStats.ringMisses;
			requestStats.lastRingMiss = what;   // the Ctrl+I segment (VectorEngine::ProducerStatusSegment) shows the count and these words
			error = what;
		}
		DebugLog::Log("Motion ahead: %s", what);
	}

	bool Producer::WalkActiveLocked() const
	{
		return !jobs.empty() || (lastJobMs != 0 && NowMs() - lastJobMs < kWalkIdleMs);
	}

	void Producer::NoteWalkJob(const Job& job)
	{
		// Called after the generation / break handling, before the job pairs against the chain.
		const bool adjacent = havePrevious && previousGeneration == job.generation && previousSequence + 1 == job.sequence;
		const bool lostToAdopt = adoptOverWalk && havePrevious && previousGeneration == job.generation && job.sequence <= previousSequence;
		const bool lostHints = requestResetHints && adjacent && hintSequence == UINT64_MAX;
		adoptOverWalk = false;
		requestResetHints = false;   // counted once: the walk's next job either pairs (and may lose the hints) or re-seeds
		std::lock_guard<std::mutex> lock(mutex);
		lastJobMs = NowMs();
		if (lostToAdopt) ++requestStats.adoptLostPairs;
		if (lostHints) ++requestStats.hintsLost;
	}

	void Producer::ReleaseStaleRequestTextures(int w, int h)
	{
		if ((requestTex[0] || requestTex[1]) && (requestTexW != w || requestTexH != h))
			ReleaseRequestTextures();
	}

	// ---- CFA-4: the long pair, the worker's third job class (core pair > on-demand request > long pair; ProducerJobs.h) ----------------

	bool Producer::RunNvofLongPair(const VpLongPair::NvofJob& job, VpLongPair::Field& out, std::string& why, bool& hintBound)
	{
		hintBound = false;
		auto work = std::make_shared<LongPairWork>();
		work->job = job;
		work->out = &out;
		{
			std::lock_guard<std::mutex> lock(mutex);
			if (!running.load(std::memory_order_acquire) || stopping)
			{
				++stats.longPairsDeclined;
				why = "the producer's NVOF session is not running (the producer is stopped or restarting)";
				return false;
			}
			if (longPairQueue.size() >= static_cast<size_t>(kMaxLongPairs))
			{
				++stats.longPairsDeclined;
				why = "the producer already holds the most long pairs it queues";
				return false;
			}
			longPairQueue.push_back(work);
		}
		wake.notify_all();
		std::unique_lock<std::mutex> waitLock(work->m);
		work->cv.wait(waitLock, [&work] { return work->done; });
		why = work->why;
		hintBound = work->hintBound;
		return work->ok;
	}

	std::string Producer::LongPairHintsUnavailable() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		return longPairHintsWhy;
	}

	void Producer::FinishLongPair(LongPairWork& work, bool ok, const std::string& why, bool hintBound)
	{
		{
			std::lock_guard<std::mutex> lock(work.m);
			if (work.done)
				return;
			work.ok = ok;
			work.hintBound = ok && hintBound;
			work.why = ok ? std::string() : why;
			work.done = true;
		}
		work.cv.notify_all();
	}

	size_t Producer::FailLongPairsLocked(const char* why)
	{
		const size_t n = longPairQueue.size();
		for (const std::shared_ptr<LongPairWork>& work : longPairQueue)
			FinishLongPair(*work, false, why, false);
		longPairQueue.clear();
		stats.longPairsDeclined += n;
		return n;
	}

	bool Producer::ProcessLongPair(const std::shared_ptr<LongPairWork>& work)
	{
		std::string why;
		bool hintBound = false;
		const bool ok = stoppingAtomic.load(std::memory_order_acquire) ? false :
			RunLongPairOnSession(work->job, *work->out, why, hintBound);
		if (stoppingAtomic.load(std::memory_order_acquire) && why.empty())
			why = "the producer is stopping";
		{
			std::lock_guard<std::mutex> lock(mutex);
			if (ok)
				++stats.longPairs;
			else
				++stats.longPairsDeclined;
		}
		FinishLongPair(*work, ok, why, hintBound);
		return true;   // a decline is the long pair's visible answer, never an engine failure (the core pairs' failure count is untouched)
	}

	bool Producer::PrepareForHintsModeSwitch(bool wantHints, std::string* why)
	{
		if (!engine || !engine->NeedsHintsModeSwitch(wantHints))
			return engine && engine->IsOpen();
		// Drain all in-flight staging sets before nvOFDestroy runs inside ReinitHintsMode so no in-flight
		// execute/copy references flowTex, costTex, lumaTex, or requestTex.
		if (!DrainStagingSets(false))
		{
			if (why)
			{
				std::lock_guard<std::mutex> lock(mutex);
				*why = error.empty() ? std::string("failed to drain in-flight pairs before switching hints mode") : error;
			}
			return false;
		}
		// Unregister shared input textures from cameraEngine before the shared engine destroys its NVOF handle,
		// matching CloseCameraSession's NVIDIA D3D11 NVOF interop safety rule (cameraEngine re-registers on next Run).
		if (cameraEngine && cameraEngine->IsOpen())
		{
			for (int i = 0; i < kLumaRingSlots; ++i)
				cameraEngine->Unregister(lumaTex[i]);
			for (int i = 0; i < 2; ++i)
				cameraEngine->Unregister(requestTex[i]);
		}
		hintSequence = UINT64_MAX;
		if (!engine->SwitchHintsMode(wantHints))
		{
			const std::string err = engine->LastError();
			longPairHintsWanted = false;
			{
				std::lock_guard<std::mutex> lock(mutex);
				error = err;
				if (wantHints && longPairHintsWhy.empty())
					longPairHintsWhy = err;
			}
			if (why)
				*why = err;
			if (wantHints && !engine->IsOpen() && device && context && sizeW > 0 && sizeH > 0)
			{
				engine->Open(device, context, hwSizeW > sizeW ? hwSizeW : sizeW, hwSizeH > sizeH ? hwSizeH : sizeH, preset, true, NvOpticalFlow::SessionKind::Engine, false);
			}
			if (!engine || !engine->IsOpen())
			{
				ReleaseEngine();
				stagingRing.BindEngineThread();
			}
			return false;
		}
		return true;
	}

	// The pair on the ONE session: its inputs go through the request textures (the off-chain pair's), its outputs through the pair
	// ring's flow / cost textures (the readback copy of an earlier pair is already queued on the same context, so reuse is ordered).
	bool Producer::RunLongPairOnSession(const VpLongPair::NvofJob& job, VpLongPair::Field& out, std::string& why, bool& hintBound)
	{
		hintBound = false;
		auto resetChain = [this] {
			if (hintSequence != UINT64_MAX)
			{
				std::lock_guard<std::mutex> lock(mutex);
				++stats.longPairChainResets;   // the engine's previous execute is now the long pair's: the next core pair runs unhinted
			}
			hintSequence = UINT64_MAX;
			requestResetHints = true;   // counted once by the walk's next job (RequestStats::hintsLost)
		};
		if (testEngine)
		{
			if (!testEngine->longPair)
			{
				why = "the test engine has no long-pair seam";
				return false;
			}
			resetChain();
			return testEngine->longPair(job, out, hintBound, why);
		}
		if (!context || !device || !engine || !engine->IsOpen() || sizeW <= 0 || sizeH <= 0)
		{
			why = "the producer's NVOF session is not open yet (it opens with the first frame)";
			return false;
		}
		if (job.w != sizeW || job.h != sizeH)
		{
			why = "the pair is " + std::to_string(job.w) + "x" + std::to_string(job.h) + ", the producer's NVOF session is " +
				std::to_string(sizeW) + "x" + std::to_string(sizeH);
			return false;
		}
		const int gridW = (job.w + 3) / 4, gridH = (job.h + 3) / 4;
		if (job.hint && job.hint->size() != static_cast<size_t>(gridW) * static_cast<size_t>(gridH) * 2)
		{
			why = "the hint is not on the session's 4x4 grid";
			return false;
		}
		// D3 #3: drain all in-flight staging sets before running a long pair on shared flowTex/costTex
		// or switching NVOF external-hints mode.
		if (!DrainStagingSets(false))
		{
			std::lock_guard<std::mutex> lock(mutex);
			why = error.empty() ? std::string("failed to drain in-flight pairs before long pair") : error;
			return false;
		}
		if (job.hint && !engine->ExternalHints())
		{
			// The first long pair with a hint reopens the session with external hints (once; the chain breaks, counted).
			if (!longPairHintsWanted && LongPairHintsUnavailable().empty())
			{
				longPairHintsWanted = true;
				{
					std::lock_guard<std::mutex> lock(mutex);
					++stats.longPairReopens;
				}
				const int w = sizeW, h = sizeH;
				if (!EnsureSize(w, h))
				{
					longPairHintsWanted = false;
					std::lock_guard<std::mutex> lock(mutex);
					why = "the session could not reopen with external hints: " + error;
					return false;
				}
			}
			if (!engine || !engine->IsOpen() || !engine->ExternalHints())
			{
				const std::string reason = LongPairHintsUnavailable();
				why = "external hints are not available on the producer's session" + (reason.empty() ? std::string() : ": " + reason);
				return false;
			}
		}
		const int lpHwGw = ((hwSizeW > job.w ? hwSizeW : job.w) + 3) / 4;
		const int lpHwGh = ((hwSizeH > job.h ? hwSizeH : job.h) + 3) / 4;
		if (!WaitForRequestTexFree() || !EnsureRequestTextures(job.w, job.h) || !EnsureLongPairTextures(lpHwGw, lpHwGh))
		{
			std::lock_guard<std::mutex> lock(mutex);
			why = error.empty() ? std::string("cannot create the long pair's textures") : error;
			return false;
		}
		UploadEngineLuma(requestTex[0], job.lumaA, job.w, job.h);
		UploadEngineLuma(requestTex[1], job.lumaB, job.w, job.h);
		ID3D11Texture2D* hintTexture = nullptr;
		if (job.hint)
		{
			if (lpHwGw == gridW && lpHwGh == gridH)
			{
				context->UpdateSubresource(longPairHintTex, 0, nullptr, job.hint->data(), static_cast<UINT>(gridW * 4), 0);
			}
			else
			{
				std::vector<int16_t> padHint(static_cast<size_t>(lpHwGw) * static_cast<size_t>(lpHwGh) * 2u, 0);
				for (int hy = 0; hy < gridH; ++hy)
					std::memcpy(&padHint[static_cast<size_t>(hy) * static_cast<size_t>(lpHwGw) * 2u],
						&(*job.hint)[static_cast<size_t>(hy) * static_cast<size_t>(gridW) * 2u],
						static_cast<size_t>(gridW) * 2u * sizeof(int16_t));
				context->UpdateSubresource(longPairHintTex, 0, nullptr, padHint.data(), static_cast<UINT>(lpHwGw * 4), 0);
			}
			hintTexture = longPairHintTex;
		}
		if (engine->NeedsHintsModeSwitch(hintTexture != nullptr) && !PrepareForHintsModeSwitch(hintTexture != nullptr, &why))
			return false;
		// Flush the D3D11 uploads before invoking the asynchronous OFA hardware engine so nvOFExecute never reads stale texels.
		context->Flush();
		resetChain();
		// Independent pair (disableTemporalHints): its distance is the GOP length, the previous execute is no predictor for it.
		if (!engine->Run(requestTex[0], requestTex[1], flowTex[0], flowTex[1], costTex[0], costTex[1], nullptr, false, hintTexture))
		{
			why = engine->LastError();
			return false;
		}
		for (int i = 0; i < 2; ++i)
		{
			context->CopyResource(longPairFlowRead[i], flowTex[i]);
			context->CopyResource(longPairCostRead[i], costTex[i]);
		}
		context->End(longPairEvent);
		context->Flush();
		const auto waitStart = std::chrono::steady_clock::now();
		for (;;)
		{
			const HRESULT hr = context->GetData(longPairEvent, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (hr == S_OK)
				break;
			if (FAILED(hr) || (device && FAILED(device->GetDeviceRemovedReason())))
			{
				why = "the long pair's completion query failed or device lost";
				return false;
			}
			const bool stopping = stoppingAtomic.load(std::memory_order_acquire);
			if (stopping || std::chrono::steady_clock::now() - waitStart > std::chrono::seconds(10))
			{
				why = stopping ? "the producer is stopping" : "the long pair did not finish within 10 s";
				if (!stopping)
				{
					ReleaseEngine();
					stagingRing.BindEngineThread();
				}
				return false;
			}
			std::this_thread::yield();
		}
		// Read into a local field; `out` is only set when every Map succeeded (never half-filled data).
		VpLongPair::Field tmp;
		tmp.gridW = gridW;
		tmp.gridH = gridH;
		for (int i = 0; i < 2; ++i)
		{
			std::vector<int16_t>& vectors = i == 0 ? tmp.forward : tmp.backward;
			std::vector<uint8_t>& costs = i == 0 ? tmp.forwardCost : tmp.backwardCost;
			vectors.resize(static_cast<size_t>(gridW) * static_cast<size_t>(gridH) * 2);
			costs.resize(static_cast<size_t>(gridW) * static_cast<size_t>(gridH));
			HRESULT hr = S_OK;
			if (!NvOpticalFlow::ReadStagingRows(context, longPairFlowRead[i], gridH, static_cast<size_t>(gridW) * 4,
					reinterpret_cast<uint8_t*>(vectors.data()), hr) ||
				!NvOpticalFlow::ReadStagingRows(context, longPairCostRead[i], gridH, static_cast<size_t>(gridW), costs.data(), hr))
			{
				char hex[16];
				std::snprintf(hex, sizeof(hex), "0x%08lX", static_cast<unsigned long>(hr));
				why = std::string("cannot read the long pair's flow back (Map failed ") + hex + ")";
				return false;
			}
		}
		out = std::move(tmp);
		hintBound = hintTexture != nullptr;
		return true;
	}

	bool Producer::EnsureLongPairTextures(int gridW, int gridH)
	{
		if (longPairHintTex && longPairFlowRead[0] && longPairEvent && longPairGridW == gridW && longPairGridH == gridH)
			return true;
		ReleaseLongPairTextures();
		auto make = [&](DXGI_FORMAT format, bool staging, CComPtr<ID3D11Texture2D>& tex) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = static_cast<UINT>(gridW);
			desc.Height = static_cast<UINT>(gridH);
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = format;
			desc.SampleDesc.Count = 1;
			desc.Usage = staging ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT;
			desc.BindFlags = staging ? 0 : (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
			desc.CPUAccessFlags = staging ? D3D11_CPU_ACCESS_READ : 0;
			return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &tex));
		};
		D3D11_QUERY_DESC qd{};
		qd.Query = D3D11_QUERY_EVENT;
		bool ok = make(NvOpticalFlow::Engine::FlowFormat(), false, longPairHintTex) && SUCCEEDED(device->CreateQuery(&qd, &longPairEvent));
		for (int i = 0; i < 2 && ok; ++i)
			ok = make(NvOpticalFlow::Engine::FlowFormat(), true, longPairFlowRead[i]) && make(NvOpticalFlow::Engine::CostFormat(), true, longPairCostRead[i]);
		if (!ok)
		{
			ReleaseLongPairTextures();
			std::lock_guard<std::mutex> lock(mutex);
			error = "cannot create its long-pair textures";
			return false;
		}
		longPairGridW = gridW;
		longPairGridH = gridH;
		// The hint texture is video memory (one flow-sized texture: NvOpticalFlow::RingBytes' hint term); the readback copies are system RAM.
		VpSkeleton::VramUsers::Instance().DeclareFixed(&longPairHintTex, VpSkeleton::kUserNvofProducer, static_cast<uint64_t>(gridW) * gridH * 4);
		return true;
	}

	void Producer::ReleaseLongPairTextures()
	{
		if (engine)
			engine->Unregister(longPairHintTex);
		if (longPairHintTex)
			VpSkeleton::VramUsers::Instance().Withdraw(&longPairHintTex, VpSkeleton::kUserNvofProducer);
		longPairHintTex.Release();
		longPairEvent.Release();
		for (int i = 0; i < 2; ++i)
		{
			longPairFlowRead[i].Release();
			longPairCostRead[i].Release();
		}
		longPairGridW = longPairGridH = 0;
	}

	bool Producer::StartForTest(std::shared_ptr<TestEngine> seam)
	{
		Stop();
		std::lock_guard<std::mutex> lock(mutex);
		error.clear();
		stopping = false;
		stoppingAtomic.store(false, std::memory_order_release);
		jobs.clear();
		requests.FailAll(OnDemand::Status::Unavailable);
		FailLongPairsLocked("the producer was restarted");
		longPairHintsWanted = false;
		longPairHintsWhy.clear();
		testEngine = seam ? std::move(seam) : std::make_shared<TestEngine>();
		havePrevious = false;
		testPrevLuma.clear();
		testPrevHalfW = testPrevHalfH = 0;
		engineReady = false;
		sizeW = sizeH = 0; hwSizeW = hwSizeH = 0;
		consecutiveFailures = 0;
		onTimeRecoveryRun = 0;
		requestRunning = requestOwnsGeneration = false;
		lastJobMs = 0;
		adoptOverWalk = requestResetHints = false;
		cpuOnlyForTest.store(true, std::memory_order_release);   // no device: a camera "session" is simulated (CameraSession / FailCameraSessionOpenForTest)
		RestartCameraSessionState();
		recovery = ProducerRecovery();
		stopError.clear();
		slot->Clear();
		publishGate.Reset();
		requestStats = RequestStats();
		running = true;
		worker = std::thread([this] { Worker(); });
		return true;
	}

	bool Producer::ProcessJobForTest(const Job& job)
	{
		const auto started = std::chrono::steady_clock::now();
		const double queueWaitMs = job.submitTime.time_since_epoch().count() != 0 ?
			(std::max)(0.0, std::chrono::duration<double, std::milli>(started - job.submitTime).count()) : 0.0;
		// Process's chain bookkeeping without a device (the seam's engine stands in for the GPU work).
		// Re-check S1: never back below a generation a no-walk request already started (it would wipe the request's pair).
		if (requestOwnsGeneration && job.generation < slot->Generation())
		{
			std::lock_guard<std::mutex> lock(mutex);
			++requestStats.staleJobs;
			return true;
		}
		requestOwnsGeneration = false;
		if (slot->Generation() != job.generation)
		{
			FlushR6ExtrasIfStarted();   // R6: preserve strict generation boundary ordering before SetGeneration clears the slot
			slot->SetGeneration(job.generation);
			publishGate.SetGeneration(job.generation);
			havePrevious = false;
			previousLuma.reset();
			testPrevLuma.clear();
			testPrevHalfW = testPrevHalfH = 0;
		}
		if (job.breakBefore)
		{
			havePrevious = false;
			previousLuma.reset();
			testPrevLuma.clear();
			testPrevHalfW = testPrevHalfH = 0;
		}
		NoteWalkJob(job);
		bool pairs = havePrevious && previousGeneration == job.generation && previousSequence + 1 == job.sequence;
		if (pairs && testEngine->lostPairStart && testEngine->lostPairStart(job.sequence, job.generation))
		{
			NoteRingMiss(PairStartLostText());   // Process's FindPairStart(...).Lost() path: counted, named, no pair
			pairs = false;
		}
		std::vector<uint8_t> curTestLuma; // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma test buffer
		int curHalfW = 0, curHalfH = 0;
		const bool haveLuma = LumaAtTarget(job.sequence, job.luma, curTestLuma, curHalfW, curHalfH, "motion_ahead");
		const bool pastDeadline = !historyBehindRender.load(std::memory_order_acquire) &&
			PastDeadline(started, job.deadline);
		if (pastDeadline)
		{
			hintSequence = UINT64_MAX;
			{
				std::lock_guard<std::mutex> lock(mutex);
				++stats.frames;
				UpdateBehindLocked(true, 0.0);
			}
			// Keep luma/chain state so (N, N+1) survives on the next frame.
			havePrevious = true;
			previousSequence = job.sequence;
			previousGeneration = job.generation;
			if (haveLuma)
			{
				testPrevLuma = std::move(curTestLuma);
				testPrevHalfW = curHalfW;
				testPrevHalfH = curHalfH;
			}
			else
			{
				testPrevLuma.clear();
				testPrevHalfW = testPrevHalfH = 0;
			}
			return true;
		}
		const bool continuous = HintsApply(PairStream::Shared, hintSequence == previousSequence && hintGeneration == job.generation);
		if (pairs && testEngine->onPairContinuous)
			testEngine->onPairContinuous(job.sequence, continuous);
		VpIndicator::Stamp pairStamp{};
		const bool hasPairStamp = pairs && CaptureComputeStamp(job.sequence, pairStamp);
		const uint64_t pairEpoch = pairs ? CaptureComputeEpoch() : 0;
		const auto engineStart = std::chrono::steady_clock::now();
		const bool ok = testEngine->job ? testEngine->job(job.sequence, job.generation) : true;
		const auto engineEnd = std::chrono::steady_clock::now();
		const double engineMs = std::chrono::duration<double, std::milli>(engineEnd - engineStart).count();
		if (ok && pairs)
		{
			// Build a deterministic non-empty synthetic Flow (dimensions from HalfLuma8 or single Flow::kBlockPx
			// fallback when job.luma is empty; S10.5 vector units 1<<5 == 1 half-px; Grid == NvOpticalFlow::Engine::Grid)
			// so CPU seam runs exercise FlowGlobals, FlowExtras, OrderedPublishGate, and R6 async extras faithfully.
			auto flow = std::make_shared<Flow>();
			const int halfW = (haveLuma && curHalfW > 0 && curHalfH > 0) ? curHalfW : Flow::kBlockPx;
			const int halfH = (haveLuma && curHalfW > 0 && curHalfH > 0) ? curHalfH : Flow::kBlockPx;
			flow->halfW = halfW;
			flow->halfH = halfH;
			flow->gridW = (halfW + NvOpticalFlow::Engine::Grid - 1) / NvOpticalFlow::Engine::Grid;
			flow->gridH = (halfH + NvOpticalFlow::Engine::Grid - 1) / NvOpticalFlow::Engine::Grid;
			ApplyActivePictureToFlow(*flow, job.sequence);
			const size_t cells = static_cast<size_t>(flow->gridW) * static_cast<size_t>(flow->gridH);
			flow->forward.resize(cells * 2);
			flow->backward.resize(cells * 2);
			flow->forwardCost.resize(cells);
			flow->backwardCost.resize(cells);
			const bool sameLumaGrid = haveLuma && curHalfW == testPrevHalfW && curHalfH == testPrevHalfH &&
				curTestLuma.size() == testPrevLuma.size() && !curTestLuma.empty();
			if (SceneCameraLumaWanted() && sameLumaGrid &&
				testPrevLuma.size() == static_cast<size_t>(halfW) * static_cast<size_t>(halfH))
			{
				flow->lumaFrom = std::make_shared<const std::vector<uint8_t>>(testPrevLuma); // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma test buffer
				flow->lumaTo = std::make_shared<const std::vector<uint8_t>>(curTestLuma); // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma test buffer
			}
			const int16_t baseVx = static_cast<int16_t>(((job.sequence & 3u) + 1u) << 5);
			const int16_t baseVy = static_cast<int16_t>(-static_cast<int>((previousSequence & 3u) << 4));
			for (int cy = 0; cy < flow->gridH; ++cy)
			{
				const int py = (std::min)(halfH - 1, cy * NvOpticalFlow::Engine::Grid);
				for (int cx = 0; cx < flow->gridW; ++cx)
				{
					const int px = (std::min)(halfW - 1, cx * NvOpticalFlow::Engine::Grid);
					const size_t cellIdx = static_cast<size_t>(cy) * static_cast<size_t>(flow->gridW) + static_cast<size_t>(cx);
					int diff = 0;
					if (sameLumaGrid)
					{
						const size_t pxIdx = static_cast<size_t>(py) * static_cast<size_t>(halfW) + static_cast<size_t>(px);
						diff = static_cast<int>(curTestLuma[pxIdx]) - static_cast<int>(testPrevLuma[pxIdx]);
					}
					else
					{
						diff = static_cast<int>((cx + cy + static_cast<int>(job.sequence)) & 7) - 4;
					}
					const int16_t vx = static_cast<int16_t>(baseVx + (diff >> 3));
					const int16_t vy = static_cast<int16_t>(baseVy - (diff >> 3));
					flow->forward[cellIdx * 2] = vx;
					flow->forward[cellIdx * 2 + 1] = vy;
					flow->backward[cellIdx * 2] = static_cast<int16_t>(-vx + (diff >> 4));
					flow->backward[cellIdx * 2 + 1] = static_cast<int16_t>(-vy);
					const uint8_t cost = static_cast<uint8_t>((std::min)(255, std::abs(diff)));
					flow->forwardCost[cellIdx] = cost;
					flow->backwardCost[cellIdx] = cost;
				}
			}

			const uint64_t fromSeq = previousSequence;
			const uint64_t toSeq = job.sequence;
			const uint64_t gen = job.generation;
			const bool general = generalRates.load(std::memory_order_acquire);
			const auto submitTime = job.submitTime;
			const bool asyncExtras = r6AsyncExtras.load(std::memory_order_acquire);
			auto finishPair = [this, flow, fromSeq, toSeq, gen, general, started, submitTime, queueWaitMs, engineMs, continuous,
					hasPairStamp, pairStamp, pairEpoch](bool fromAsyncWorker) {
				const auto extrasStart = std::chrono::steady_clock::now();
				VPV_COMPUTE_ONCE_AT("U10", toSeq, 0);
				FlowGlobals(*flow, general);
				FlowExtras(*flow);
				const auto extrasEnd = std::chrono::steady_clock::now();
				const double extrasMs = std::chrono::duration<double, std::milli>(extrasEnd - extrasStart).count();
				if (fromAsyncWorker)
					r6AsyncPublished.fetch_add(1, std::memory_order_release);
				if (publishGate.Accept(gen, fromSeq, toSeq))
				{
					slot->Publish(fromSeq, toSeq, gen, flow, hasPairStamp, pairStamp, pairEpoch);
					const auto published = std::chrono::steady_clock::now();
					StageSample stage;
					stage.queueWaitMs = queueWaitMs;
					stage.engineMs = engineMs;
					stage.extrasMs = extrasMs;
					stage.serviceMs = std::chrono::duration<double, std::milli>(published - started).count();
					stage.submitToPublishMs = submitTime.time_since_epoch().count() != 0 ?
						(std::max)(0.0, std::chrono::duration<double, std::milli>(published - submitTime).count()) : stage.serviceMs;
					engineReady = true;
					std::lock_guard<std::mutex> lock(mutex);
					++stats.pairs;
					if (continuous)
						++stats.hintedPairs;
					stats.extrasMs = extrasMs;
					stats.lastPairMs = stage.serviceMs;
					stats.pairMsSum += stage.serviceMs;
					stats.RecordStage(stage);
					UpdateBehindLocked(false, stage.serviceMs);
				}
			};
			if (asyncExtras)
			{
				EnsureR6ExtrasWorkerStarted();
				const std::thread::id submitter = std::this_thread::get_id();
				r6ExtrasWorker.Submit([finishPair, submitter]() mutable {
					finishPair(std::this_thread::get_id() != submitter);
				});
			}
			else
			{
				FlushR6ExtrasIfStarted();
				finishPair(false);
			}
			{
				std::lock_guard<std::mutex> lock(mutex);
				++stats.frames;
			}
		}
		else
		{
			std::lock_guard<std::mutex> lock(mutex);
			++stats.frames;
		}
		havePrevious = true;
		previousSequence = job.sequence;
		previousGeneration = job.generation;
		if (haveLuma)
		{
			testPrevLuma = std::move(curTestLuma);
			testPrevHalfW = curHalfW;
			testPrevHalfH = curHalfH;
		}
		else
		{
			testPrevLuma.clear();
			testPrevHalfW = testPrevHalfH = 0;
		}
		if (ok && pairs)
		{
			hintSequence = job.sequence;
			hintGeneration = job.generation;
		}
		else
		{
			hintSequence = UINT64_MAX;
		}
		return ok;
	}
	void Producer::UploadEngineLuma(ID3D11Texture2D* dst, const uint8_t* src, int w, int h) // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
	{
		if (!context || !dst || !src || w <= 0 || h <= 0)
			return;
		const int texW = (w == sizeW && hwSizeW > w) ? hwSizeW : w;
		const int texH = (h == sizeH && hwSizeH > h) ? hwSizeH : h;
		if (texW == w && texH == h)
		{
			context->UpdateSubresource(dst, 0, nullptr, src, static_cast<UINT>(w), 0);
			return;
		}
		padLumaBuffer.resize(static_cast<size_t>(texW) * static_cast<size_t>(texH));
		for (int y = 0; y < texH; ++y)
		{
			const uint8_t* srcRow = src + static_cast<size_t>((std::min)(y, h - 1)) * static_cast<size_t>(w);
			uint8_t* dstRow = padLumaBuffer.data() + static_cast<size_t>(y) * static_cast<size_t>(texW); // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
			std::memcpy(dstRow, srcRow, static_cast<size_t>(w));
			if (texW > w)
				std::memset(dstRow + w, srcRow[w - 1], static_cast<size_t>(texW - w));
		}
		context->UpdateSubresource(dst, 0, nullptr, padLumaBuffer.data(), static_cast<UINT>(texW), 0);
	}

}
