// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "CameraFitWorker.h"
#include <VP-V/modules/motion/estimation/global_model/CameraTestSeams.h>

#include "AheadFlow.h"
#include "CameraFitFieldPod.h"
#include "CameraUsable.h"
#include <VP-V/core/VramUsers.h>

#include <atomic>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <cctype>
#include <thread>
#include <chrono>
#include <cstdlib>
#include <cstring>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#endif

namespace CameraLink
{
	namespace
	{
		std::atomic<int> g_threadsStarted{ 0 };
		std::atomic<int> g_gpuRefinersCreated{ 0 };

#ifdef _WIN32
		// H2 (camera audit 2026-11-28): the R3 GPU device is made on the RENDER adapter (matched by LUID), never on the default
		// adapter (on an Optimus laptop adapter 0 is normally the integrated GPU). Its own device and immediate context: the render
		// thread owns the render device's immediate context, and the fit thread must never touch it. L2: no test environment variable
		// is read here (the tests inject gpuDeviceFactory).
		bool CreateWorkerD3d11Device(uint32_t luidLow, int32_t luidHigh, Microsoft::WRL::ComPtr<ID3D11Device>& outDevice,
			Microsoft::WRL::ComPtr<ID3D11DeviceContext>& outContext, std::string& adapterName, std::string& why)
		{
			const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
			Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
			if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf()))))
			{
				why = "cannot create a DXGI factory for the photometric GPU refine";
				return false;
			}
			Microsoft::WRL::ComPtr<IDXGIAdapter1> ad;
			// The adapter with that LUID: IDXGIFactory4::EnumAdapterByLuid when present (it also finds the software adapter), else the list.
			LUID luid = {};
			luid.LowPart = luidLow;
			luid.HighPart = luidHigh;
			Microsoft::WRL::ComPtr<IDXGIFactory4> factory4;
			Microsoft::WRL::ComPtr<IDXGIAdapter1> byLuid;
			const bool haveByLuid = SUCCEEDED(factory.As(&factory4))
				&& SUCCEEDED(factory4->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(byLuid.GetAddressOf())));
			for (UINT i = 0; haveByLuid ? i == 0 : factory->EnumAdapters1(i, ad.ReleaseAndGetAddressOf()) == S_OK; ++i)
			{
				if (haveByLuid)
					ad = byLuid;
				DXGI_ADAPTER_DESC1 desc = {};
				if (FAILED(ad->GetDesc1(&desc)) || desc.AdapterLuid.LowPart != luidLow || desc.AdapterLuid.HighPart != luidHigh)
					continue;
				adapterName.clear();
				for (const wchar_t* p = desc.Description; *p; ++p)
					adapterName += (*p < 128) ? static_cast<char>(*p) : '?';
				HRESULT hr = D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
					outDevice.ReleaseAndGetAddressOf(), nullptr, outContext.ReleaseAndGetAddressOf());
				if (FAILED(hr))
					hr = D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels + 1, 1, D3D11_SDK_VERSION,
						outDevice.ReleaseAndGetAddressOf(), nullptr, outContext.ReleaseAndGetAddressOf());
				if (FAILED(hr))
				{
					why = "cannot create a D3D11 compute device on the render adapter (" + adapterName + ") for the photometric GPU refine";
					return false;
				}
				return true;
			}
			why = "the render adapter is not among the DXGI adapters (photometric GPU refine)";
			return false;
		}
#endif
	}

	// CE-R3-GPU-FORM: worker-thread-only GPU photometric refinement state (PhotometricRefinerGpu is NOT thread-safe;
	// created lazily on the single fitting thread only when camera is active and an eligible luma pair arrives, and
	// destroyed on the same thread before Loop() exits).
	struct CameraFitWorker::GpuPhotometricState
	{
#ifdef _WIN32
		Microsoft::WRL::ComPtr<ID3D11Device> device;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
#endif
		std::unique_ptr<CameraModel::PhotometricRefinerGpu> refiner;
		std::unique_ptr<CameraModel::RefineUploadInput> upload;
		bool attemptedInit = false;
		bool ready = false;
		std::string initError;
		uint64_t lastResetSeen = 0;
		uint64_t lastJobResetGen = 0;
		uint64_t lastP2Epoch = 0;
		int lastLumaW = 0;
		int lastLumaH = 0;
		double lastLumaStep = 0.0;
		bool lastHadLuma = false;
		bool curInFade = false;
		double curInitGain = 1.0, curInitOffset = 0.0;
		CameraModel::RefineGpuFailureCounters failures;
		uint64_t gpuRuns = 0;
	};

	CameraFitWorker::CameraFitWorker(CameraFitProducer& producer, const CameraFitEnv& env)
		: m_producer(producer), m_env(env)
	{
		if (m_env.queueCapacity == 0)
			m_env.queueCapacity = 1;
		m_lease = std::move(m_env.lease);   // the worker's own copy is m_lease: env must not pin an old state for ever
		if (m_env.leaseSource && !m_lease.Valid())
			m_lease = m_env.leaseSource();
	}

	VpSkeleton::LaneLease CameraFitWorker::Lease() const
	{
		std::lock_guard<std::mutex> lock(m_leaseMutex);
		return m_lease;
	}

	uint64_t CameraFitWorker::LaneGeneration() const
	{
		std::lock_guard<std::mutex> lock(m_leaseMutex);
		return m_lease.generation;
	}

	bool CameraFitWorker::Rebind()
	{
		if (!m_env.leaseSource)
			return false;
		// Read OUTSIDE the mutex: the render thread (Submit) and the fit thread (publish) both rebind, and each may be descheduled between
		// the read and the install. Only a NEWER lease is installed (LaneLeaseNewer), so the older read of the two can never put the
		// worker back on a graph the other thread already left.
		VpSkeleton::LaneLease cur = m_env.leaseSource();
		VpSkeleton::LaneLease old;   // released after the unlock: the last hold of an old state dies outside the mutex
		{
			std::lock_guard<std::mutex> lock(m_leaseMutex);
			if (!VpSkeleton::LaneLeaseNewer(cur, m_lease))
				return false;
			old = std::move(m_lease);
			m_lease = std::move(cur);
		}
		if (m_env.counters)
			m_env.counters->rebound.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	CameraFitWorker::~CameraFitWorker()
	{
		Stop();
		ReleaseGpuPhotometric();   // safety net for single-threaded deterministic/ProcessJob runs where Start() was never called
	}

	int CameraFitWorker::ThreadsEverStarted()
	{
		return g_threadsStarted.load();
	}

	int CameraFitWorker::GpuRefinersCreated()
	{
		return g_gpuRefinersCreated.load(std::memory_order_relaxed);
	}

	CameraModel::RefineGpuFailureCounters CameraFitWorker::PhotoGpuFailures() const
	{
		std::lock_guard<std::mutex> lock(m_gpuStatsMutex);
		return m_gpuFailuresSnapshot;
	}

	std::string CameraFitWorker::PhotoGpuAdapter() const
	{
		std::lock_guard<std::mutex> lock(m_gpuStatsMutex);
		return m_gpuAdapterSnapshot;
	}

	void CameraFitWorker::EnsureGpuPhotometric()
	{
		if (!m_gpuPhoto)
			m_gpuPhoto.reset(new GpuPhotometricState());
		if (m_gpuPhoto->attemptedInit)
			return;
		std::string why;
#ifdef _WIN32
		// H2: without a test factory the device needs the render adapter; until the render GPU is known nothing is made and the
		// attempt is retried on the next pair (each such pair is a visible "unavailable" -> CPU reference).
		uint32_t luidLow = 0;
		int32_t luidHigh = 0;
		std::string adapterName;
		const bool haveRender = !m_env.gpuDeviceFactory && m_env.renderAdapter && m_env.renderAdapter(&luidLow, &luidHigh, &adapterName);
		if (!m_env.gpuDeviceFactory && !haveRender)
		{
			std::lock_guard<std::mutex> lock(m_gpuStatsMutex);
			m_gpuAdapterSnapshot = "none (the render adapter is not known yet)";
			return;
		}
		m_gpuPhoto->attemptedInit = true;
		bool haveDevice = false;
		if (m_env.gpuDeviceFactory)
		{
			ID3D11Device* rawDev = nullptr;
			ID3D11DeviceContext* rawCtx = nullptr;
			if (m_env.gpuDeviceFactory(&rawDev, &rawCtx, &why) && rawDev != nullptr && rawCtx != nullptr)
			{
				m_gpuPhoto->device.Attach(rawDev);
				m_gpuPhoto->context.Attach(rawCtx);
				haveDevice = true;
			}
			else
			{
				if (rawDev)
					rawDev->Release();
				if (rawCtx)
					rawCtx->Release();
				m_gpuPhoto->initError = why.empty() ? "gpu device factory failed" : why;
			}
		}
		else
		{
			haveDevice = CreateWorkerD3d11Device(luidLow, luidHigh, m_gpuPhoto->device, m_gpuPhoto->context, adapterName, why);
			if (!haveDevice)
				m_gpuPhoto->initError = why;
		}
		{
			std::lock_guard<std::mutex> lock(m_gpuStatsMutex);
			m_gpuAdapterSnapshot = m_env.gpuDeviceFactory ? std::string(haveDevice ? "injected device" : "injected device failed")
				: (haveDevice ? adapterName + " (the render adapter)" : "none (" + why + ")");
		}
		if (haveDevice)
		{
			std::unique_ptr<CameraModel::PhotometricRefinerGpu> refiner(new CameraModel::PhotometricRefinerGpu());
			std::unique_ptr<CameraModel::RefineUploadInput> upload(new CameraModel::RefineUploadInput());
			if (refiner->Init(m_gpuPhoto->device.Get(), &why) && upload->Init(m_gpuPhoto->device.Get(), &why))
			{
				m_gpuPhoto->refiner = std::move(refiner);
				m_gpuPhoto->upload = std::move(upload);
				m_gpuPhoto->ready = true;
				g_gpuRefinersCreated.fetch_add(1, std::memory_order_relaxed);
				UpdatePhotoGpuVram();
			}
			else
			{
				m_gpuPhoto->initError = why.empty() ? "photometric GPU refiner init failed" : why;
				m_gpuPhoto->context.Reset();
				m_gpuPhoto->device.Reset();
			}
		}
#else
		m_gpuPhoto->initError = "D3D11 unavailable on this platform";
#endif
	}

	void CameraFitWorker::UpdatePhotoGpuVram()
	{
		uint64_t held = 0;
		if (m_gpuPhoto)
		{
			if (m_gpuPhoto->refiner)
				held += m_gpuPhoto->refiner->AllocatedVramBytes();
			if (m_gpuPhoto->upload)
				held += m_gpuPhoto->upload->AllocatedVramBytes();
		}
		if (held > 0)
		{
			VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserCameraModel, true);
			VpSkeleton::VramUsers::Instance().DeclareFixed(this, VpSkeleton::kUserCameraModel, held);
		}
		else
		{
			VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserCameraModel);
		}
	}

	void CameraFitWorker::ReleaseGpuPhotometric()
	{
		VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserCameraModel);
		if (!m_gpuPhoto)
			return;
		m_gpuPhoto->refiner.reset();
		m_gpuPhoto->upload.reset();
#ifdef _WIN32
		m_gpuPhoto->context.Reset();
		m_gpuPhoto->device.Reset();
#endif
		m_gpuPhoto.reset();
	}

	void CameraFitWorker::InvalidateGpuPhotometricCacheIfNeeded(const CameraFitJob& job, bool hasLuma)
	{
		if (!m_gpuPhoto || !m_gpuPhoto->upload)
			return;
		const uint64_t curReset = m_resetGen.load(std::memory_order_acquire);
		const bool resetMoved = curReset != m_gpuPhoto->lastResetSeen;
		const bool jobResetMoved = job.gensStamped && job.resetGen != m_gpuPhoto->lastJobResetGen;
		const bool epochMoved = job.field && job.field->haveP2 && job.field->p2Epoch != m_gpuPhoto->lastP2Epoch;
		const bool formatMoved = hasLuma && (job.lumaW != m_gpuPhoto->lastLumaW || job.lumaH != m_gpuPhoto->lastLumaH
			|| job.lumaStep != m_gpuPhoto->lastLumaStep);
		if (!hasLuma || !m_gpuPhoto->lastHadLuma || resetMoved || jobResetMoved || epochMoved || formatMoved
			|| job.facts.cut || job.facts.flash)
		{
			m_gpuPhoto->upload->InvalidateCache();
		}
	}

	void CameraFitWorker::RecordGpuPhotometricFailure(CameraModel::RefineGpuFailure kind)
	{
		if (m_gpuPhoto)
		{
			++m_gpuPhoto->failures.byKind[static_cast<int>(kind)];
			std::lock_guard<std::mutex> lock(m_gpuStatsMutex);
			m_gpuFailuresSnapshot = m_gpuPhoto->failures;
		}
		if (m_env.counters)
		{
			switch (kind)
			{
			case CameraModel::RefineGpuFailure::Unavailable:
				m_env.counters->photoGpuUnavailable.fetch_add(1, std::memory_order_relaxed);
				break;
			case CameraModel::RefineGpuFailure::Limit:
				m_env.counters->photoGpuLimit.fetch_add(1, std::memory_order_relaxed);
				break;
			case CameraModel::RefineGpuFailure::Ensure:
				m_env.counters->photoGpuEnsure.fetch_add(1, std::memory_order_relaxed);
				break;
			case CameraModel::RefineGpuFailure::Readback:
				m_env.counters->photoGpuReadback.fetch_add(1, std::memory_order_relaxed);
				break;
			default:
				break;
			}
			m_env.counters->photoGpuCpuFallbacks.fetch_add(1, std::memory_order_relaxed);
		}
	}

	bool CameraFitWorker::RunGpuPhotometric(uint64_t fromSeq, uint64_t toSeq, double budgetSeconds, bool blocking, const CameraModel::Params& model,
		const CameraModel::LumaPairView& luma, const CameraModel::Rect& picture,
		const CameraModel::InlierMask& mask, CameraModel::RefineResult& out)
	{
		EnsureGpuPhotometric();
#ifdef _WIN32
		if (!m_gpuPhoto || !m_gpuPhoto->ready || !m_gpuPhoto->refiner || !m_gpuPhoto->upload || !m_gpuPhoto->context)
		{
			m_lastPhotoUploadedPlanes.store(0, std::memory_order_release);
			RecordGpuPhotometricFailure(CameraModel::RefineGpuFailure::Unavailable);
			return false;
		}
		ID3D11DeviceContext* ctx = m_gpuPhoto->context.Get();
		auto skippedLate = [&]() {
			out = CameraModel::RefineResult();
			out.status = CameraModel::RefineStatus::SkippedLate;
			out.model = model;
			return true;   // a final answer (counted as the SkippedLate outcome): no CPU fallback
		};
		// R-H2: never queue a second job on the render adapter while the last one is still running. A late job is retired (its stale
		// result discarded) once the GPU has finished it; until then each new pair is skipped without a submission (and without an
		// upload: the plane cache is dropped, the next submission uploads both planes).
		if (m_gpuPhoto->refiner->Pending())
		{
			CameraModel::RefineResult stale;
			const bool retired = !CameraModel::CameraTestSeams::TakeGpuCollectNotReady() && m_gpuPhoto->refiner->Collect(ctx, false, &stale);
			if (!retired)
			{
				m_gpuPhoto->upload->InvalidateCache();
				if (m_env.counters)
					m_env.counters->photoGpuBusy.fetch_add(1, std::memory_order_relaxed);
				return skippedLate();
			}
		}
		m_gpuPhoto->upload->Set(luma, fromSeq, toSeq);
		CameraModel::RefineGpuLuma gpuLuma;
		std::string why;
		if (!m_gpuPhoto->upload->Prepare(m_gpuPhoto->context.Get(), &gpuLuma, &why))
		{
			UpdatePhotoGpuVram();
			m_gpuPhoto->upload->InvalidateCache();
			m_lastPhotoUploadedPlanes.store(0, std::memory_order_release);
			RecordGpuPhotometricFailure(CameraModel::RefineGpuFailure::Ensure);
			return false;
		}
		m_lastPhotoUploadedPlanes.store(m_gpuPhoto->upload->LastUploadedPlanesForTest(), std::memory_order_release);
		// H2 / R-H2: Submit, then poll within `budgetSeconds` (what is left of this pair's period after the fit, see ProcessJob). A GPU that
		// has not answered by then would make the one fit thread fall behind the pairs, so R3 is SKIPPED for this pair, visibly
		// (SkippedLate); the vector model stands, no CPU refine is added, and the job stays pending until it is retired (above).
		// The poll yields (no sleep: Windows timer granularity would turn a short sleep into 1-15 ms, R-L5). blocking = wait (an injected
		// test device without a budget override: deterministic results).
		m_gpuPhoto->refiner->SetFadePrior(m_gpuPhoto->curInFade, m_gpuPhoto->curInitGain, m_gpuPhoto->curInitOffset);
		m_gpuPhoto->refiner->Submit(ctx, model, gpuLuma, picture, mask);
		UpdatePhotoGpuVram();
		auto poll = [&]() { return !CameraModel::CameraTestSeams::TakeGpuCollectNotReady() && m_gpuPhoto->refiner->Collect(ctx, false, &out); };
		bool collected = poll();
		if (!collected)
		{
			const auto start = std::chrono::steady_clock::now();
			const auto budget = std::chrono::duration<double>(budgetSeconds);
			const auto maxPollSleep = std::chrono::microseconds(200);
			while (!collected)
			{
				if (!blocking)
				{
					const auto elapsed = std::chrono::steady_clock::now() - start;
					if (elapsed >= budget)
						break;
					const auto rem = std::chrono::duration_cast<std::chrono::microseconds>(budget - elapsed);
					if (rem.count() > 0)
						std::this_thread::sleep_for((std::min)(maxPollSleep, rem));
					else
						std::this_thread::yield();
				}
				else
				{
					std::this_thread::sleep_for(maxPollSleep);
				}
				collected = poll();
			}
		}
		if (!collected)
			return skippedLate();
		const CameraModel::RefineGpuFailure fail = m_gpuPhoto->refiner->LastFailure();
		if (fail != CameraModel::RefineGpuFailure::None)
		{
			if (fail == CameraModel::RefineGpuFailure::Ensure || fail == CameraModel::RefineGpuFailure::Readback)
				m_gpuPhoto->upload->InvalidateCache();
			RecordGpuPhotometricFailure(fail);
			return false;
		}
		++m_gpuPhoto->gpuRuns;
		if (m_env.counters)
			m_env.counters->photoGpuRuns.fetch_add(1, std::memory_order_relaxed);
		return true;
#else
		(void)fromSeq;
		(void)toSeq;
		(void)budgetSeconds;
		(void)blocking;
		(void)model;
		(void)luma;
		(void)picture;
		(void)mask;
		(void)out;
		m_lastPhotoUploadedPlanes.store(0, std::memory_order_release);
		RecordGpuPhotometricFailure(CameraModel::RefineGpuFailure::Unavailable);
		return false;
#endif
	}

	bool CameraFitWorker::Start()
	{
		std::lock_guard<std::mutex> tlock(m_threadMutex);
		std::lock_guard<std::mutex> lock(m_mutex);
		if (m_running.load(std::memory_order_acquire))
			return false;
		m_stop = false;
		m_stopped = false;
		m_running.store(true, std::memory_order_release);
		g_threadsStarted.fetch_add(1);
		m_thread = std::thread([this]() { Loop(); });
		return true;
	}

	void CameraFitWorker::Stop()
	{
		std::lock_guard<std::mutex> tlock(m_threadMutex);
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (!m_running.load(std::memory_order_acquire))
				return;
			m_stop = true;
			m_stopped = true;   // CE-SUBMIT-AFTER-STOP: set under the queue mutex, so every Submit that locks after this refuses
		}
		m_cv.notify_all();
		if (m_thread.joinable())
			m_thread.join();
		std::lock_guard<std::mutex> lock(m_mutex);
		m_running.store(false, std::memory_order_release);
		m_queue.clear();
		m_tick = false;
		m_idleCv.notify_all();
	}

	bool CameraFitWorker::Submit(const CameraFitJob& submitted)
	{
		CameraFitJob job = submitted;
		Rebind();   // a rebuilt lane is noticed before the job is stamped with the generation it will be published into
		job.laneGen = LaneGeneration();
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (m_stopped)
			{
				// CE-SUBMIT-AFTER-STOP: no thread will drain the queue (Stop has cleared it or is about to), so the job is refused, never
				// queued: the caller still owns the job (its field copy dies with the caller's copy). Read under m_mutex, the same lock Stop
				// sets it under and the push below takes, so no job can be queued after Stop's first block. Counted and shown in the
				// camera fit status line; the pair chain has a hole if the worker is started again, so the next fit restarts its history.
				if (m_env.counters)
					m_env.counters->refusedAfterStop.fetch_add(1, std::memory_order_relaxed);
				m_producer.NoteReset();
				return false;
			}
			if (m_queue.size() >= m_env.queueCapacity)
			{
				if (m_env.counters)
					m_env.counters->queueFull.fetch_add(1, std::memory_order_relaxed);
				// The pair chain has a hole: the next fit must not seed from the previous pair.
				m_producer.NoteReset();
				return false;
			}
			job.gensStamped = true;   // the generations as of THIS submit (after a drop's NoteReset above)
			job.resetGen = m_producer.ResetGen();
			job.timingGen = m_producer.TimingGen();
			m_queue.push_back(job);
			if (m_env.counters)
				m_env.counters->submitted.fetch_add(1, std::memory_order_relaxed);
		}
		m_cv.notify_one();
		return true;
	}

	size_t CameraFitWorker::Pending() const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return m_queue.size();
	}

	size_t CameraFitWorker::ProcessQueued()
	{
		size_t n = 0;
		for (;;)
		{
			CameraFitJob job;
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				if (m_queue.empty())
					break;
				job = std::move(m_queue.front());
				m_queue.pop_front();
			}
			ProcessJob(job);
			++n;
		}
		return n;
	}

	void CameraFitWorker::WaitIdle()
	{
		std::unique_lock<std::mutex> lock(m_mutex);
		m_idleCv.wait(lock, [this]() { return (m_queue.empty() && !m_busy && !m_tick) || !m_running; });
	}

	void CameraFitWorker::Loop()
	{
		for (;;)
		{
			CameraFitJob job;
			{
				std::unique_lock<std::mutex> lock(m_mutex);
				m_busy = false;
				m_idleCv.notify_all();
				m_cv.wait(lock, [this]() { return m_stop || !m_queue.empty() || m_tick; });
				if (m_stop)
				{
					lock.unlock();
					ReleaseGpuPhotometric();   // CE-R3-GPU-FORM: destroy GPU refiner strictly on the worker thread before exit
					return;
				}
				if (m_queue.empty())
				{
					// AHEAD FIT: only a Tick (the render position moved): retry the parked results.
					m_tick = false;
					m_busy = true;
					lock.unlock();
					RetryParked();
					continue;
				}
				m_tick = false;
				job = std::move(m_queue.front());
				m_queue.pop_front();
				m_busy = true;
			}
			ProcessJob(job);
		}
	}

	void CameraFitWorker::Tick(uint64_t renderSeq)
	{
		if (!m_env.aheadMode)
			return;
		uint64_t cur = m_renderSeq.load(std::memory_order_acquire);
		while (renderSeq > cur && !m_renderSeq.compare_exchange_weak(cur, renderSeq, std::memory_order_acq_rel)) {}
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_tick = true;
		}
		m_cv.notify_one();
	}

	void CameraFitWorker::ResetRenderPosition(uint64_t renderSeq)
	{
		m_renderSeq.store(renderSeq, std::memory_order_release);
		m_resetGen.fetch_add(1, std::memory_order_acq_rel);
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_tick = true;   // wake the fitting thread: parked results of the old numbering end now
		}
		m_cv.notify_one();
	}

	size_t CameraFitWorker::Parked() const
	{
		return m_parkedCount.load(std::memory_order_acquire);
	}

	void CameraFitWorker::Finish(const CameraFitJob& job, const CameraFitResult& fit, PublishOutcome o)
	{
		if (m_env.counters && job.ahead)
		{
			if (o == PublishOutcome::PublishedOnTime)
				m_env.counters->aheadOnTime.fetch_add(1, std::memory_order_relaxed);
			else if (o == PublishOutcome::Published)
				m_env.counters->aheadBridged.fetch_add(1, std::memory_order_relaxed);
			else
				m_env.counters->aheadLate.fetch_add(1, std::memory_order_relaxed);
		}
		if (m_env.onResult)
			m_env.onResult(job, fit, o);
	}

	bool CameraFitWorker::TryParked(ParkedResult& p, uint64_t renderSeq, PublishOutcome& outcome)
	{
		const uint64_t seq = p.job.seq;
		if (!p.onTimeDone)
		{
			if (!m_env.onTimeSource || seq <= renderSeq)
				p.onTimeDone = true;   // no target, or the frame's seal already ran: the on-time chance is gone
			else
			{
				// The lease is taken for this attempt and held for the whole publish (the lane may rebuild at any frame).
				const VpSkeleton::LaneLease lease = m_env.onTimeSource();
				const PublishOutcome o = lease.table ? PublishInto(lease, p.job, p.fit, false) : PublishOutcome::NoProduct;
				if (o == PublishOutcome::Published)
				{
					outcome = PublishOutcome::PublishedOnTime;
					return true;
				}
				if (o == PublishOutcome::StaleP2)
				{
					outcome = o;           // refused for good: not bridged either
					return true;
				}
				if (o != PublishOutcome::LateInputs)
					p.onTimeDone = true;   // claimed / sealed / not writable / no P7 there: the bridge takes it
				else
					return false;          // the target's inputs of seq are not published yet: retried at the next Tick
			}
		}
		if (seq > renderSeq)
			return false;   // the lag bridge publishes its input markers of seq at seq's Begin: wait for it
		outcome = PublishFit(p.job, p.fit);
		return true;
	}

	size_t CameraFitWorker::RetryParked()
	{
		const uint64_t renderSeq = m_renderSeq.load(std::memory_order_acquire);
		size_t ended = 0;
		const uint64_t resetGen = m_resetGen.load(std::memory_order_acquire);
		if (resetGen != m_resetSeen)
		{
			// GEM-127: the numbering restarted; a parked fit of the old numbering is judged against nothing. Each ends as NoProduct
			// (counted by Finish as an ahead fit published nowhere: visible, never silent).
			m_resetSeen = resetGen;
			while (!m_parked.empty())
			{
				const ParkedResult done = std::move(m_parked.front());
				m_parked.pop_front();
				m_parkedCount.store(m_parked.size(), std::memory_order_release);
				Finish(done.job, done.fit, PublishOutcome::NoProduct);
				++ended;
			}
		}
		for (auto it = m_parked.begin(); it != m_parked.end();)
		{
			PublishOutcome o = PublishOutcome::NoProduct;
			if (TryParked(*it, renderSeq, o))
			{
				const ParkedResult done = std::move(*it);
				it = m_parked.erase(it);
				m_parkedCount.store(m_parked.size(), std::memory_order_release);
				Finish(done.job, done.fit, o);
				++ended;
			}
			else
				++it;
		}
		return ended;
	}

	PublishOutcome CameraFitWorker::ProcessJob(const CameraFitJob& submitted)
	{
		m_lastPhotoUploadedPlanes.store(0, std::memory_order_release);
		CameraFitJob job = submitted;
		if (job.aheadCopy && !job.field)
		{
			// AHEAD FIT (audit F3): the conversion and the trust run HERE, on the camera worker, not on the render thread.
			AheadCopy copy = *job.aheadCopy;
			if (m_env.aheadGlobal)
				m_env.aheadGlobal(copy);
			auto field = std::make_shared<FieldCopy>();
			if (!AheadToSourceGrid(copy, job.outGridW, job.outGridH, *field))
			{
				// Not fitted: a hole in the pair chain (the next fit must not seed from the previous pair), counted and shown (layout).
				if (m_env.counters)
					m_env.counters->aheadLayout.fetch_add(1, std::memory_order_relaxed);
				if (m_gpuPhoto)
				{
					if (m_gpuPhoto->upload)
						m_gpuPhoto->upload->InvalidateCache();
					m_gpuPhoto->lastHadLuma = false;
				}
				m_producer.NoteReset();
				Finish(job, CameraFitResult(), PublishOutcome::NoProduct);
				return PublishOutcome::NoProduct;
			}
			job.field = field;
			job.lumaFrom = copy.lumaFrom;
			job.lumaTo = copy.lumaTo;
			job.lumaW = copy.engineW;
			job.lumaH = copy.engineH;
			job.lumaStep = copy.enginePxToSource;
			if (copy.globalValid && !job.facts.haveEngineGlobal)
			{
				job.facts.haveEngineGlobal = true;   // the ahead pair's own whole-frame motion (the render-time EngineGlobal does not exist yet)
				job.facts.engineGx = copy.globalX;
				job.facts.engineGy = copy.globalY;
			}
		}
		// Always fit (deterministic history); only the publication can be late.
		const size_t lumaCells = size_t(job.lumaW > 0 ? job.lumaW : 0) * size_t(job.lumaH > 0 ? job.lumaH : 0);
		const bool hasLuma = job.lumaFrom && job.lumaTo && lumaCells > 0
			&& job.lumaFrom->size() == lumaCells && job.lumaTo->size() == lumaCells && job.lumaStep > 0;
		InvalidateGpuPhotometricCacheIfNeeded(job, hasLuma);
		CameraFitResult fit;
		if (m_env.gpuPhotometric && hasLuma)
		{
			const uint64_t fromSeq = job.field ? job.field->pairFrom : 0;
			const uint64_t toSeq = job.field ? job.field->pairTo : 0;
			if (std::isfinite(job.facts.pairSeconds) && job.facts.pairSeconds > 0.0)
				m_lastPairSeconds = job.facts.pairSeconds;   // the measured pair period (never a rate literal)
			// R-H2: the wait budget fits the whole job inside one pair period. At the refine, the fit has spent `elapsed` (field assembly,
			// RANSAC, the ladder: the bulk of it); the rest after R3 (signals, labels) is bounded by that, so the GPU may take what remains
			// after reserving it again: pairSeconds - 2 x elapsed (<= 0: one non-blocking poll, no wait). No known period: no wait.
			// An injected device (the tests' seam) waits (deterministic results) unless gpuCollectBudgetOverrideSeconds is set.
			const auto jobStart = std::chrono::steady_clock::now();
			const double jobPairSeconds = job.facts.pairSeconds;
			const int uniqueFramesBetween = job.uniqueFramesBetween;
			const bool haveTimestamps = job.haveTimestamps;
			const double tsFrom = job.tsFrom;
			const double tsTo = job.tsTo;
			const bool overridden = m_env.gpuCollectBudgetOverrideSeconds >= 0;
			const bool blocking = m_env.gpuDeviceFactory && !overridden;
			const double overrideBudget = m_env.gpuCollectBudgetOverrideSeconds;
			const bool jobInFade = job.facts.fade;
			const double jobInitGain = job.facts.InitGain(), jobInitOffset = job.facts.InitOffset();
			CameraModel::PhotometricInput::RefineHook gpuHook = [this, fromSeq, toSeq, jobStart,
				jobPairSeconds, uniqueFramesBetween, haveTimestamps, tsFrom, tsTo, overridden, blocking, overrideBudget,
				jobInFade, jobInitGain, jobInitOffset](
				const CameraModel::Params& model, const CameraModel::LumaPairView& luma,
				const CameraModel::Rect& picture, const CameraModel::InlierMask& mask,
				CameraModel::RefineResult& out) -> bool {
				// Compute pair period after CameraFitProducer::Consume(job) has latched m_producer.Timing().
				const double measured = jobPairSeconds > 0
					? jobPairSeconds
					: m_producer.Timing().Seconds(uniqueFramesBetween, haveTimestamps, tsFrom, tsTo);
				if (measured > 0)
					m_lastPairSeconds = measured;
				const double period = measured > 0 ? measured : m_lastPairSeconds;
				const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - jobStart).count();
				const double budget = overridden ? overrideBudget : period - 2.0 * elapsed;
				EnsureGpuPhotometric();
				if (m_gpuPhoto) { m_gpuPhoto->curInFade = jobInFade; m_gpuPhoto->curInitGain = jobInitGain; m_gpuPhoto->curInitOffset = jobInitOffset; }
				return RunGpuPhotometric(fromSeq, toSeq, budget, blocking, model, luma, picture, mask, out);
			};
			fit = m_producer.Fit(job, &gpuHook);
		}
		else
		{
			fit = m_producer.Fit(job);
		}
		if (m_gpuPhoto)
		{
			if (fit.status != AssembleStatus::Ready || !hasLuma || job.facts.cut || job.facts.flash)
			{
				if (m_gpuPhoto->upload)
					m_gpuPhoto->upload->InvalidateCache();
				m_gpuPhoto->lastHadLuma = false;
			}
			else
			{
				m_gpuPhoto->lastResetSeen = m_resetGen.load(std::memory_order_acquire);
				if (job.gensStamped)
					m_gpuPhoto->lastJobResetGen = job.resetGen;
				if (job.field && job.field->haveP2)
					m_gpuPhoto->lastP2Epoch = job.field->p2Epoch;
				m_gpuPhoto->lastLumaW = job.lumaW;
				m_gpuPhoto->lastLumaH = job.lumaH;
				m_gpuPhoto->lastLumaStep = job.lumaStep;
				m_gpuPhoto->lastHadLuma = true;
			}
		}
		if (job.ahead && job.outGridW > 0 && job.outGridH > 0)
			fit.record = RegridToConsumerGrid(fit.record, job.outGridW, job.outGridH, static_cast<double>(FieldCopy::kSourceBlockPx));
		if (m_env.aheadMode && job.ahead && fit.record)
		{
			// AHEAD FIT: parked until it can be published (on time, else bridged); exactly one onResult when it ends.
			ParkedResult p;
			p.job = job;
			p.fit = fit;
			PublishOutcome o = PublishOutcome::NoProduct;
			if (TryParked(p, m_renderSeq.load(std::memory_order_acquire), o))
			{
				Finish(job, fit, o);
				RetryParked();   // audit F5: a Tick consumed with this job must still reach the earlier parked results
				return o;
			}
			if (m_parked.size() >= (m_env.parkCapacity ? m_env.parkCapacity : 1))
			{
				// Bounded: the oldest park ends as late (counted, shown), never silently.
				const ParkedResult oldest = std::move(m_parked.front());
				m_parked.pop_front();
				if (m_env.counters)
					m_env.counters->late.fetch_add(1, std::memory_order_relaxed);
				Finish(oldest.job, oldest.fit, PublishOutcome::LateInputs);
			}
			m_parked.push_back(std::move(p));
			m_parkedCount.store(m_parked.size(), std::memory_order_release);
			RetryParked();   // earlier parks may be publishable now too
			return PublishOutcome::LateInputs;
		}
		const PublishOutcome o = PublishFit(job, fit);
		Finish(job, fit, o);
		if (m_env.aheadMode && !m_parked.empty())
			RetryParked();
		return o;
	}

	PublishOutcome CameraFitWorker::PublishFit(const CameraFitJob& job, const CameraFitResult& fit)
	{
		FitCounters* c = m_env.counters;
		// The lease is taken ONCE and held for the whole publish: a rebuild during it cannot free the table, the bytes or the Indicator.
		Rebind();
		const VpSkeleton::LaneLease lease = Lease();
		if (job.laneGen != lease.generation)
		{
			// The job was submitted against another graph (its seq lives in slots that no longer exist): refused, counted, visible
			// (status line "stale lane", and the seal sees no P7 for that frame: camera.no_model.late).
			if (c)
				c->staleLane.fetch_add(1, std::memory_order_relaxed);
			return PublishOutcome::StaleLane;
		}
		return PublishInto(lease, job, fit, true);
	}

	bool CameraFitWorker::PublishFitField(const VpSkeleton::LaneLease& p7Lease, bool bridgeTarget, const CameraFitJob& job,
		const VpIndicator::Stamp& honoured)
	{
		FitCounters* fc = m_env.counters;
		auto count = [&](std::atomic<uint64_t> FitCounters::* cause) {   // every miss is counted by cause and named in the status line
			if (fc)
				(fc->*cause).fetch_add(1, std::memory_order_relaxed);
			return false;
		};
		const VpSkeleton::LaneLeaseSource& source = bridgeTarget ? m_env.fieldLeaseSource : m_env.fieldOnTimeSource;
		if (!job.field)
			return count(&FitCounters::fieldNoField);
		if (!source)
			return count(&FitCounters::fieldNoStorage);
		const VpSkeleton::LaneLease fl = source();
		if (!fl.table || !fl.bytes || fl.generation != p7Lease.generation
			|| (p7Lease.indicator != nullptr && p7Lease.indicator->HandedOver())
			|| (fl.indicator != nullptr && fl.indicator->HandedOver()))
			return count(&FitCounters::fieldNoStorage);   // no storage, or a rebuild between the two reads: the field is missing for this frame
		VpSkeleton::SlotSet* fs = fl.table->Find(VpSkeleton::kCameraFitField);
		if (!fs)
			return count(&FitCounters::fieldNoStorage);
		VpSkeleton::LaneTicket ticket;
		if (fs->Claim(job.seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &ticket) != VpSkeleton::ClaimResult::Claimed)
			return count(&FitCounters::fieldClaimRefused);
		if (!fs->Writable(ticket))
		{
			fs->Abandon(ticket);
			return count(&FitCounters::fieldClaimRefused);
		}
		VpAncestry::Header& hdr = fs->LaneHeader(ticket);
		VpSkeleton::LaneInputs pins;
		if (!fl.table->LaneAncestors(VpSkeleton::kCameraFitField, job.seq, hdr, pins))
		{
			fs->Abandon(ticket);
			return count(&FitCounters::fieldClaimRefused);
		}
		// The content goes into the slot's own buffer, once; the product owns it from here on (nothing else keeps a copy).
		if (EncodeFitFieldPod(*job.field, fl.bytes->Ring(static_cast<size_t>(ticket.slot)), fl.bytes->Bytes()) == 0)
		{
			pins.Unpin();
			fs->Abandon(ticket);
			const size_t need = FitFieldPodBytes(job.field->Blocks(), job.field->fwdTrust.size() == job.field->Blocks());
			if (job.field->Valid() && need > fl.bytes->Bytes())
			{
				if (fc)
				{
					fc->fieldNeedBytes.store(need, std::memory_order_relaxed);
					fc->fieldSlotBytes.store(fl.bytes->Bytes(), std::memory_order_relaxed);
				}
				return count(&FitCounters::fieldUndersized);   // the product is smaller than the field: not published, named in the status line
			}
			return count(&FitCounters::fieldEncodeFailed);
		}
		if ((p7Lease.indicator != nullptr && p7Lease.indicator->HandedOver())
			|| (fl.indicator != nullptr && fl.indicator->HandedOver()))
		{
			pins.Unpin();
			fs->Abandon(ticket);
			return count(&FitCounters::fieldClaimRefused);
		}
		hdr.honoured = honoured;   // the SAME stamp P7(seq) is published under: the pair is one record
		fs->Publish(ticket);
		pins.Unpin();
		return true;
	}

	PublishOutcome CameraFitWorker::PublishInto(const VpSkeleton::LaneLease& lease, const CameraFitJob& job, const CameraFitResult& fit,
		bool countLate)
	{
		FitCounters* c = m_env.counters;
		auto late = [&](PublishOutcome o) {
			if (c && countLate)
				c->late.fetch_add(1, std::memory_order_relaxed);
			return o;
		};
		VpSkeleton::SlotSet* set = lease.table ? lease.table->Find(VpSkeleton::kP7CameraFit) : nullptr;
		if (!set || !m_env.pool || !fit.record)
			return PublishOutcome::NoProduct;
		if (job.field && job.field->haveP2 && m_env.p2Epoch && m_env.p2Epoch() != job.field->p2Epoch)
		{
			// G-A3 at the claim: the pair was served under another vectors-valid epoch (a resync / gap after FlowOf): never published.
			if (c)
				c->p2RefusedClaim.fetch_add(1, std::memory_order_relaxed);
			return PublishOutcome::StaleP2;
		}

		if (lease.indicator != nullptr && lease.indicator->HandedOver())
		{
			if (c)
				c->staleLane.fetch_add(1, std::memory_order_relaxed);
			return PublishOutcome::StaleLane;
		}
		if (!countLate)
		{
			// AHEAD FIT on-time attempt (retried): the inputs are checked BEFORE the claim, because a claimed-then-abandoned slot can never
			// be claimed again for that frame (SlotSet::Claim: Stale), which would end the on-time chance at the first early attempt.
			VpAncestry::Header probe;
			VpSkeleton::LaneInputs probePins;
			if (!lease.table->LaneAncestors(VpSkeleton::kP7CameraFit, job.seq, probe, probePins))
				return PublishOutcome::LateInputs;
			probePins.Unpin();
		}
		VpSkeleton::LaneTicket ticket;
		if (set->Claim(job.seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &ticket) != VpSkeleton::ClaimResult::Claimed)
			return late(PublishOutcome::LateClaim);
		if (!set->Writable(ticket))
		{
			set->Abandon(ticket);
			return late(PublishOutcome::LateNotWritable);
		}
		VpAncestry::Header& hdr = set->LaneHeader(ticket);
		VpSkeleton::LaneInputs pins;
		if (!lease.table->LaneAncestors(VpSkeleton::kP7CameraFit, job.seq, hdr, pins))
		{
			set->Abandon(ticket);
			return late(PublishOutcome::LateInputs);
		}
		// The stamp is read AFTER the pins (as the LaneRunner does): a late event is then either honoured here or seen by the seal.
		hdr.honoured = m_env.stampOf ? m_env.stampOf(job.seq) : (lease.indicator ? lease.indicator->StampOf(job.seq) : job.stamp);
		if (lease.indicator != nullptr && lease.indicator->HandedOver())
		{
			pins.Unpin();
			set->Abandon(ticket);
			if (c)
				c->staleLane.fetch_add(1, std::memory_order_relaxed);
			return PublishOutcome::StaleLane;
		}
		hdr.costUs = fit.record->costMicros > 0 ? static_cast<uint32_t>(fit.record->costMicros) : 0u;
		uint8_t* bytes = m_env.slotBytes ? m_env.slotBytes(ticket.slot)
			: (lease.bytes ? lease.bytes->Ring(static_cast<size_t>(ticket.slot)) : nullptr);
		if (bytes)
		{
			// The P7 owner's on-time block (CRD4): the facts a consumer needs to judge "on time" from the slot alone (CameraLink.h
			// OnTimeVerdictOfSlot). They are written HERE, before set->Publish below, so a reader that sees the slot Published sees them.
			CameraModel::CameraMotion stamped = *fit.record;
			stamped.onTimeFlags = uint8_t((!countLate ? kOnTimeFlagOnTime : 0) |
				(job.field && job.field->origin == FieldOrigin::Ahead ? kOnTimeFlagOriginAhead : 0));
			stamped.p2Epoch = job.field && job.field->haveP2 ? job.field->p2Epoch : 0;
			const size_t slotBytes = lease.bytes ? lease.bytes->Bytes() : kRecordPodMaxBytes;
			if (EncodeRecordPod(stamped, bytes, slotBytes) == 0)
			{
				// The block section (the per-block arrays + objects) does not fit the product's slot: counted and shown (status line "P7 block
				// section too big"), never truncated. The record itself still goes out WITHOUT blocks: its pose is valid for P9 and the other
				// readers; P8 and the guide find no blocks in it and count the frame as unavailable.
				if (c)
				{
					c->p7BlockTooLarge.fetch_add(1, std::memory_order_relaxed);
					c->p7BlockNeedBytes.store(RecordPodBytesOf(stamped), std::memory_order_relaxed);
					c->p7BlockSlotBytes.store(slotBytes, std::memory_order_relaxed);
				}
				stamped.blocks.reset();
				stamped.objects.clear();
				EncodeRecordPod(stamped, bytes, slotBytes);
			}
		}
		// The pool entry is written BEFORE the publish (the seal can accept the instant it is Published) and erased if the
		// publish turns out late, so a late record is never served.
		if (lease.indicator != nullptr && lease.indicator->HandedOver())
		{
			pins.Unpin();
			set->Abandon(ticket);
			if (c)
				c->staleLane.fetch_add(1, std::memory_order_relaxed);
			return PublishOutcome::StaleLane;
		}
		m_env.pool->Put(job.seq, fit.record, ProvenanceOf(job.field.get()), m_env.aheadMode ? &hdr.honoured : nullptr, !countLate);
		// CP-A1-D4-CAMLABEL-FIELDCOPY: the fit field goes into its declared product BEFORE P7 is published (P8 needs the pair and compares the
		// two stamps). A field that could not be published leaves that product missing for the frame: P8 produces no labels (its blocked /
		// declined counts); P7 itself stays valid for its own readers. A P7 publish that then turns out late leaves an unused field slot.
		PublishFitField(lease, countLate, job, hdr.honoured);
		if (lease.indicator != nullptr && lease.indicator->HandedOver())
		{
			pins.Unpin();
			set->Abandon(ticket);
			m_env.pool->Erase(job.seq);
			if (c)
				c->staleLane.fetch_add(1, std::memory_order_relaxed);
			return PublishOutcome::StaleLane;
		}
		const VpSkeleton::PublishResult pr = set->Publish(ticket);
		pins.Unpin();
		if (pr != VpSkeleton::PublishResult::Published)
		{
			m_env.pool->Erase(job.seq);
			return late(PublishOutcome::LateSeal);
		}
		m_env.pool->Commit(job.seq);
		if (c)
		{
			c->published.fetch_add(1, std::memory_order_relaxed);
			if (!Usable(*fit.record))
				c->unusable.fetch_add(1, std::memory_order_relaxed);
		}
		return PublishOutcome::Published;
	}
}
