// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/input/capture/EarlyUpload.h>
#include <VP-V/modules/input/capture/EarlyUploadBudget.h>
#include <VP-V/modules/input/capture/EarlyUploadHandoff.h>
#include <VP-V/modules/drive/led_measure/NativeReadback.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/vprenderer/EarlyUploadPolicy.h>
#include <DebugLog.h>

#include <libplacebo/d3d11.h>
#include <dxgi1_4.h>

#pragma comment(lib, "d3d11.lib")

EarlyUpload::~EarlyUpload()
{
	Close();
}

bool EarlyUpload::Open(ID3D11Device* renderDeviceIn, pl_gpu gpuIn, int slots, size_t capBytesIn)
{
	ready.store(false, std::memory_order_release);
	std::lock_guard<std::mutex> life(lifecycle);
	CloseLocked();
	poolId.fetch_add(1, std::memory_order_acq_rel);
	{
		std::lock_guard<std::mutex> guard(lock);
		if (emergencyLatched.load(std::memory_order_relaxed))
		{
			error = !emergencyReason.empty()
				? emergencyReason
				: std::string("emergency VRAM valve latched off for session");
			return false;
		}
		if (!renderDeviceIn || !gpuIn || slots <= 0)
		{
			error = "no render device";
			return false;
		}
		error.clear();
	}
	gpu = gpuIn;
	renderDevice = renderDeviceIn;
	CComPtr<ID3D11DeviceContext> immediate;
	renderDevice->GetImmediateContext(&immediate);
	if (!immediate || FAILED(immediate->QueryInterface(IID_PPV_ARGS(&renderContext))))
	{
		{
			std::lock_guard<std::mutex> guard(lock);
			error = "the render context has no fences (D3D11.4)";
		}
		CloseLocked();
		return false;
	}
	// The upload device on the render device's adapter.
	CComPtr<IDXGIDevice> dxgiDevice;
	CComPtr<IDXGIAdapter> adapter;
	if (FAILED(renderDevice->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)))
	{
		{
			std::lock_guard<std::mutex> guard(lock);
			error = "no adapter for the render device";
		}
		CloseLocked();
		return false;
	}
	// Reconciled with EarlyUploadPolicy::PoolCapBytes (budget - ReserveBytes(budget), up to capBytesIn)
	// so Open never shrinks a pool EarlyUploadPolicy::Decide already approved via the stale budget / 4 clamp.
	CComPtr<IDXGIAdapter3> adapter3;
	DXGI_QUERY_VIDEO_MEMORY_INFO budget{};
	DXGI_ADAPTER_DESC adapterDesc{};
	if (SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(&adapter3))) &&
		SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &budget)) && budget.Budget > 0)
	{
		capBytesIn = static_cast<size_t>(
			EarlyUploadPolicy::PoolCapBytes(budget.Budget, static_cast<uint64_t>(capBytesIn)));
	}
	else if (SUCCEEDED(adapter->GetDesc(&adapterDesc)))
	{
		const uint64_t fallbackBudget = static_cast<uint64_t>(
			(std::max<size_t>)(adapterDesc.DedicatedVideoMemory, adapterDesc.SharedSystemMemory));
		capBytesIn = static_cast<size_t>(
			EarlyUploadPolicy::PoolCapBytes(fallbackBudget, static_cast<uint64_t>(capBytesIn)));
	}
	budgetCap = capBytesIn;
	const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
	CComPtr<ID3D11Device> device;
	CComPtr<ID3D11DeviceContext> context;
	if (FAILED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
			&device, nullptr, &context)) ||
		FAILED(device->QueryInterface(IID_PPV_ARGS(&uploadDevice))) ||
		FAILED(context->QueryInterface(IID_PPV_ARGS(&uploadContext))))
	{
		{
			std::lock_guard<std::mutex> guard(lock);
			error = "cannot create the upload device (D3D11.4)";
		}
		CloseLocked();
		return false;
	}
	// The shared fences, made on the upload device and opened on the render one.
	CComPtr<ID3D11Device5> render5;
	auto openFence = [&](CComPtr<ID3D11Fence>& made, CComPtr<ID3D11Fence>& opened) -> bool
	{
		HANDLE handle = nullptr;
		const bool ok = SUCCEEDED(uploadDevice->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&made))) &&
			SUCCEEDED(made->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle)) &&
			SUCCEEDED(render5->OpenSharedFence(handle, IID_PPV_ARGS(&opened)));
		if (handle)
			CloseHandle(handle);
		return ok;
	};
	if (FAILED(renderDevice->QueryInterface(IID_PPV_ARGS(&render5))) ||
		!openFence(uploadedFence, uploadedFenceR) || !openFence(releasedFence, releasedFenceR))
	{
		{
			std::lock_guard<std::mutex> guard(lock);
			error = "cannot share fences between the devices";
		}
		CloseLocked();
		return false;
	}
	{
		std::lock_guard<std::mutex> guard(lock);
		entries.assign(static_cast<size_t>(slots), Entry{});
		capBytes = capBytesIn;
		nextUploadValue = 0;
		nextReleaseValue = 0;
		quietAlive = std::make_shared<int>(1);
		pendingQuietReleaseValue = 0;
		stats = Stats{};
		lastRowBytes = 0;
		lastHeight = 0;
		trimPending = false;
	}
	{
		std::lock_guard<std::mutex> guard(control->m);
		control->owner = this;
	}
	ready.store(true, std::memory_order_release);
	return true;
}

void EarlyUpload::Close()
{
	ready.store(false, std::memory_order_release);
	std::lock_guard<std::mutex> life(lifecycle);
	CloseLocked();
}

size_t EarlyUpload::AllocatedBytes() const
{
	std::lock_guard<std::mutex> guard(lock);
	size_t total = 0;
	for (const Entry& e : entries)
	{
		if (e.uploadTex != nullptr)
			total += e.rowBytes * static_cast<size_t>(e.height);
	}
	return total;
}

int EarlyUpload::SlotCount() const
{
	std::lock_guard<std::mutex> guard(lock);
	return static_cast<int>(entries.size());
}

int EarlyUpload::EnsureSlotCount(int desiredSlots, size_t frameBytes)
{
	if (!ready.load(std::memory_order_acquire))
		return 0;
	// Lock order matches Open/Close/Upload (lifecycle THEN lock) so no Upload holds an Entry& across resize.
	std::lock_guard<std::mutex> life(lifecycle);
	if (!ready.load(std::memory_order_acquire))
		return 0;
	std::lock_guard<std::mutex> guard(lock);
	const int cur = static_cast<int>(entries.size());
	const int target = ComputeTargetSlots(cur, desiredSlots, frameBytes, capBytes);
	if (target > cur)
		entries.resize(static_cast<size_t>(target));
	return static_cast<int>(entries.size());
}

namespace
{
	std::mutex& EarlyUploadVramSyncMu()
	{
		static std::mutex m;
		return m;
	}
}

void EarlyUpload::SyncVramDeclaration(const void* owner, bool active) const noexcept
{
	if (!owner)
		return;
	try
	{
		std::lock_guard<std::mutex> lk(EarlyUploadVramSyncMu());
		const uint64_t bytes = (active && IsOpen()) ? static_cast<uint64_t>(AllocatedBytes()) : 0u;
		if (bytes > 0u)
			VpSkeleton::VramUsers::Instance().DeclareFixed(owner, VpSkeleton::kUserEarlyUpload, bytes);
		else
			VpSkeleton::VramUsers::Instance().Release(owner, VpSkeleton::kUserEarlyUpload);
	}
	catch (...)
	{
		try { DebugLog::Log("EarlyUpload: SyncVramDeclaration threw"); } catch (...) {}
	}
}

void EarlyUpload::ReleaseVramDeclaration(const void* owner) noexcept
{
	if (!owner)
		return;
	try
	{
		std::lock_guard<std::mutex> lk(EarlyUploadVramSyncMu());
		VpSkeleton::VramUsers::Instance().Release(owner, VpSkeleton::kUserEarlyUpload);
	}
	catch (...)
	{
		try { DebugLog::Log("EarlyUpload: ReleaseVramDeclaration threw"); } catch (...) {}
	}
}

std::string EarlyUpload::EmergencyLatchReason() const
{
	std::lock_guard<std::mutex> guard(lock);
	return emergencyReason;
}

bool EarlyUpload::TripEmergencyShutdown(const std::string& reason)
{
	std::lock_guard<std::mutex> life(lifecycle);
	{
		std::lock_guard<std::mutex> guard(lock);
		if (emergencyLatched.load(std::memory_order_relaxed))
			return false;
		emergencyReason = !reason.empty()
			? reason
			: std::string("emergency VRAM valve latched off for session");
		error = emergencyReason;
		emergencyLatched.store(true, std::memory_order_release);
	}
	CloseLocked();
	return true;
}

void EarlyUpload::ResetEmergencyLatch()
{
	std::lock_guard<std::mutex> guard(lock);
	emergencyLatched.store(false, std::memory_order_release);
	emergencyReason.clear();
}

void EarlyUpload::CloseLocked()
{
	ready.store(false, std::memory_order_release);
	{
		// Handles still held (payloads in a queue) find no owner from here on.
		std::lock_guard<std::mutex> guard(control->m);
		control->owner = nullptr;
	}
	control = std::make_shared<Control>();
	DetachReaderUnderLifecycle();
	std::lock_guard<std::mutex> guard(lock);
	quietAlive.reset();
	pendingQuietReleaseValue = 0;
	for (Entry& e : entries)
	{
		if (e.wrapped && gpu)
			pl_tex_destroy(gpu, &e.wrapped);
		e.renderTex.Release();
		if (e.shared)
			CloseHandle(e.shared);
		e.uploadTex.Release();
	}
	entries.clear();
	timedOutFence.Release();
	timedOutValue = 0;
	uploadedFenceR.Release();
	releasedFenceR.Release();
	uploadedFence.Release();
	releasedFence.Release();
	uploadContext.Release();
	uploadDevice.Release();
	renderContext.Release();
	renderDevice.Release();
	gpu = nullptr;
}

bool EarlyUpload::MakeTexture(Entry& e, size_t rowBytes, int height)
{
	if (e.uploadTex && e.rowBytes == rowBytes && e.height == height)
		return true;
	e.uploadTex.Release();
	if (e.shared)
	{
		CloseHandle(e.shared);
		e.shared = nullptr;
	}
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = static_cast<UINT>(rowBytes / 4);
	desc.Height = static_cast<UINT>(height);
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
	CComPtr<IDXGIResource1> resource;
	if (FAILED(uploadDevice->CreateTexture2D(&desc, nullptr, &e.uploadTex)) ||
		FAILED(e.uploadTex->QueryInterface(IID_PPV_ARGS(&resource))) ||
		FAILED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &e.shared)))
	{
		e.uploadTex.Release();
		e.rowBytes = 0;
		e.height = 0;
		return false;
	}
	e.rowBytes = rowBytes;
	e.height = height;
	++e.generation;
	++stats.slotsMade;
	return true;
}

EarlyUpload::SlotHandle EarlyUpload::Upload(const void* data, size_t rowBytes, int height)
{
	if (!data || rowBytes == 0 || rowBytes % 4 != 0 || height <= 0)
		return nullptr;
	std::lock_guard<std::mutex> life(lifecycle);
	if (!ready.load(std::memory_order_acquire))
		return nullptr;
	int index = -1;
	{
		std::lock_guard<std::mutex> guard(lock);
		// The pool's bytes, capped (a bigger frame than the cap allows: none).
		const size_t frameBytes = rowBytes * static_cast<size_t>(height);
		const size_t allowed = capBytes / (std::max<size_t>)(frameBytes, 1);
		// A free slot whose every GPU use has been released.
		const uint64_t released = releasedFence->GetCompletedValue();
		if (released == UINT64_MAX)
			return nullptr;
		// refs/105 5a: the second reader's releases too (a slot it still reads is not free).
		RefreshTimedOutDetachLocked();
		// A detached reader whose wait ran out still holds its slots until timedOutFence reaches its value.
		ID3D11Fence* const readerFence = readerReleasedFence ? readerReleasedFence.p : timedOutFence.p;
		const bool reader = readerFence != nullptr;
		const uint64_t readerReleased = reader ? readerFence->GetCompletedValue() : 0;
		if (reader && readerReleased == UINT64_MAX)
			return nullptr;
		// audit 2026-10-16: after a frame size change, free the textures the
		// new size will not reuse (beyond the slots the cap allows, or of the
		// old size), so the pool stays within its byte cap. Slots still held
		// or in GPU use are freed on a later upload; the render side drops its
		// opened copies in Acquire.
		if (rowBytes != lastRowBytes || height != lastHeight)
		{
			lastRowBytes = rowBytes;
			lastHeight = height;
			trimPending = true;
		}
		if (trimPending)
		{
			trimPending = false;
			for (size_t i = 0; i < entries.size(); ++i)
			{
				Entry& e = entries[i];
				if (!e.uploadTex || (i < allowed && e.rowBytes == rowBytes && e.height == height))
					continue;
				if (!SlotReusable(e.busy, released, e.releaseValue, reader, readerReleased, e.readerReleaseValue))
				{
					trimPending = true;
					continue;
				}
				e.uploadTex.Release();
				if (e.shared)
				{
					CloseHandle(e.shared);
					e.shared = nullptr;
				}
				e.rowBytes = 0;
				e.height = 0;
				++e.generation;
			}
		}
		for (size_t i = 0; i < entries.size() && i < allowed; ++i)
		{
			Entry& e = entries[i];
			if (SlotReusable(e.busy, released, e.releaseValue, reader, readerReleased, e.readerReleaseValue))
			{
				index = static_cast<int>(i);
				e.busy = true;
				break;
			}
		}
		if (index < 0)
		{
			++stats.noFreeSlot;
			for (size_t i = 0; i < entries.size() && i < allowed; ++i)
			{
				const Entry& held = entries[i];
				if (held.busy)
					++stats.noFreeHeld;
				else if (released < held.releaseValue)
					++stats.noFreeGpu;
				else
					++stats.noFreeReader;
			}
			return nullptr;
		}
		{
			// Bug hunt 38 M3: a new texture coexists with old-size ones still held or in GPU use; make it
			// only while the live bytes plus this frame fit the cap (same-size reuse needs nothing new).
			Entry& chosen = entries[static_cast<size_t>(index)];
			if (!(chosen.uploadTex && chosen.rowBytes == rowBytes && chosen.height == height))
			{
				size_t liveBytes = 0;
				for (size_t i = 0; i < entries.size(); ++i)
					if (i != static_cast<size_t>(index) && entries[i].uploadTex)
						liveBytes += entries[i].rowBytes * static_cast<size_t>(entries[i].height);
				if (!EarlyUploadBudget::MayMakeSlot(liveBytes, frameBytes, capBytes))
				{
					chosen.busy = false;
					++stats.capDeferred;
					++stats.noFreeSlot;
					return nullptr;
				}
			}
		}
		if (!MakeTexture(entries[static_cast<size_t>(index)], rowBytes, height))
		{
			entries[static_cast<size_t>(index)].busy = false;
			++stats.failures;
			return nullptr;
		}
	}
	// The copy and the signal on this thread's own device (no lock needed:
	// the slot is ours until returned).
	Entry& e = entries[static_cast<size_t>(index)];
	// Efficiency timers T4 (audit 2026-10-24): the conversion thread's CPU copy, QPC (no GPU wait).
	LARGE_INTEGER copyStart{}, copyEnd{}, qpcFrequency{};
	QueryPerformanceCounter(&copyStart);
	uploadContext->UpdateSubresource(e.uploadTex, 0, nullptr, data, static_cast<UINT>(rowBytes), 0);
	const uint64_t value = ++nextUploadValue;
	const HRESULT signalHr = uploadContext->Signal(uploadedFence, value);
	if (FAILED(signalHr))
	{
		std::lock_guard<std::mutex> guard(lock);
		e.busy = false;
		++stats.failures;
		error = "upload fence signal failed";
		return nullptr;
	}
	uploadContext->Flush();
	QueryPerformanceCounter(&copyEnd);
	QueryPerformanceFrequency(&qpcFrequency);
	const double copyMs = qpcFrequency.QuadPart > 0 ?
		static_cast<double>(copyEnd.QuadPart - copyStart.QuadPart) * 1000.0 / static_cast<double>(qpcFrequency.QuadPart) : 0.0;
	{
		std::lock_guard<std::mutex> guard(lock);
		++stats.uploads;
		stats.copyCpuMsTotal += copyMs;
		if (copyMs > stats.copyCpuMsMax)
			stats.copyCpuMsMax = copyMs;
		stats.copyCpuMsEma = (stats.uploads == 1u || !(stats.copyCpuMsEma > 0.0))
			? copyMs
			: (0.875 * stats.copyCpuMsEma + 0.125 * copyMs);
	}
	std::shared_ptr<Control> c = control;
	Slot* raw = new Slot{ this, poolId.load(std::memory_order_acquire), index, value };
	return SlotHandle(raw, [c](Slot* s)
	{
		{
			std::lock_guard<std::mutex> guard(c->m);
			if (c->owner)
				c->owner->Return(s->index);
		}
		delete s;
	});
}

void EarlyUpload::Return(int index)
{
	std::lock_guard<std::mutex> guard(lock);
	if (index >= 0 && static_cast<size_t>(index) < entries.size())
		entries[static_cast<size_t>(index)].busy = false;
}

pl_tex EarlyUpload::Acquire(Slot& slot)
{
	if (!ready.load(std::memory_order_acquire) || slot.owner != this || slot.pool != poolId.load(std::memory_order_acquire) || slot.index < 0)
		return nullptr;
	std::lock_guard<std::mutex> guard(lock);
	if (!ready.load(std::memory_order_acquire) || slot.pool != poolId.load(std::memory_order_acquire) ||
		!renderDevice || !renderContext || !uploadedFenceR || !gpu || static_cast<size_t>(slot.index) >= entries.size())
		return nullptr;
	// audit 2026-10-16: render side of the size-change trim - the opened
	// copies of freed slots go too (they keep the shared memory alive).
	for (Entry& stale : entries)
	{
		if (stale.uploadTex || stale.busy || (!stale.wrapped && !stale.renderTex))
			continue;
		if (stale.wrapped)
			pl_tex_destroy(gpu, &stale.wrapped);
		stale.renderTex.Release();
	}
	Entry& e = entries[static_cast<size_t>(slot.index)];
	if (!e.uploadTex || !e.shared)
		return nullptr;
	if (e.wrappedGeneration != e.generation || !e.wrapped)
	{
		if (e.wrapped)
			pl_tex_destroy(gpu, &e.wrapped);
		e.renderTex.Release();
		CComPtr<ID3D11Device1> render1;
		if (FAILED(renderDevice->QueryInterface(IID_PPV_ARGS(&render1))) ||
			FAILED(render1->OpenSharedResource1(e.shared, IID_PPV_ARGS(&e.renderTex))))
		{
			error = "cannot open the shared texture on the render device";
			return nullptr;
		}
		pl_d3d11_wrap_params wrap{};
		wrap.tex = e.renderTex;
		e.wrapped = pl_d3d11_wrap(gpu, &wrap);
		if (!e.wrapped)
		{
			error = "cannot wrap the shared texture for libplacebo";
			return nullptr;
		}
		e.wrappedGeneration = e.generation;
	}
	// The render side's GPU work waits for this slot's upload.
	if (uploadedFenceR->GetCompletedValue() == UINT64_MAX || FAILED(renderContext->Wait(uploadedFenceR, slot.uploadValue)))
	{
		error = "upload fence wait failed";
		return nullptr;
	}
	return e.wrapped;
}

pl_tex EarlyUpload::AcquireQuietAware(Slot& slot, bool* uploadPendingOut)
{
	if (uploadPendingOut)
		*uploadPendingOut = false;
	const bool quietArmed = LedDrive::DeferredCopies::ForThisThread().Armed();
	if (!quietArmed)
		return Acquire(slot);
	if (!ready.load(std::memory_order_acquire) || slot.owner != this || slot.pool != poolId.load(std::memory_order_acquire) || slot.index < 0)
		return nullptr;
	std::lock_guard<std::mutex> guard(lock);
	if (!ready.load(std::memory_order_acquire) || slot.pool != poolId.load(std::memory_order_acquire) ||
		!renderDevice || !renderContext || !uploadedFence || !uploadedFenceR || !gpu || static_cast<size_t>(slot.index) >= entries.size())
		return nullptr;
	for (Entry& stale : entries)
	{
		if (stale.uploadTex || stale.busy || (!stale.wrapped && !stale.renderTex))
			continue;
		if (stale.wrapped)
			pl_tex_destroy(gpu, &stale.wrapped);
		stale.renderTex.Release();
	}
	Entry& e = entries[static_cast<size_t>(slot.index)];
	if (!e.uploadTex || !e.shared)
		return nullptr;
	const uint64_t completedUpload = uploadedFence->GetCompletedValue();
	if (completedUpload == UINT64_MAX)
	{
		error = "upload fence device removed";
		return nullptr;
	}
	if (completedUpload < slot.uploadValue)
	{
		if (uploadPendingOut)
			*uploadPendingOut = true;
		return nullptr;
	}
	if (e.wrappedGeneration != e.generation || !e.wrapped)
	{
		if (e.wrapped)
			pl_tex_destroy(gpu, &e.wrapped);
		e.renderTex.Release();
		CComPtr<ID3D11Device1> render1;
		if (FAILED(renderDevice->QueryInterface(IID_PPV_ARGS(&render1))) ||
			FAILED(render1->OpenSharedResource1(e.shared, IID_PPV_ARGS(&e.renderTex))))
		{
			error = "cannot open the shared texture on the render device";
			return nullptr;
		}
		pl_d3d11_wrap_params wrap{};
		wrap.tex = e.renderTex;
		e.wrapped = pl_d3d11_wrap(gpu, &wrap);
		if (!e.wrapped)
		{
			error = "cannot wrap the shared texture for libplacebo";
			return nullptr;
		}
		e.wrappedGeneration = e.generation;
	}
	// Upload fence already retired on GPU: return wrapped texture without touching renderContext.
	return e.wrapped;
}

void EarlyUpload::FlushDeferredReleaseThunk(void* owner, int /*slot*/)
{
	if (owner)
		static_cast<EarlyUpload*>(owner)->FlushDeferredRelease();
}

void EarlyUpload::FlushDeferredRelease()
{
	std::lock_guard<std::mutex> guard(lock);
	if (!ready.load(std::memory_order_acquire) || !renderContext || !releasedFenceR ||
		pendingQuietReleaseValue == 0)
		return;
	const uint64_t value = pendingQuietReleaseValue;
	pendingQuietReleaseValue = 0;
	if (gpu)
		pl_gpu_flush(gpu);
	renderContext->Signal(releasedFenceR, value);
	renderContext->Flush();
}

void EarlyUpload::Used(Slot& slot)
{
	if (!ready.load(std::memory_order_acquire) || slot.owner != this || slot.pool != poolId.load(std::memory_order_acquire) || slot.index < 0)
		return;
	std::shared_ptr<int> aliveForDefer;
	bool deferSignal = false;
	{
		std::lock_guard<std::mutex> guard(lock);
		if (!ready.load(std::memory_order_acquire) || slot.pool != poolId.load(std::memory_order_acquire) ||
			!renderContext || !releasedFenceR || static_cast<size_t>(slot.index) >= entries.size())
			return;
		const uint64_t value = ++nextReleaseValue;
		entries[static_cast<size_t>(slot.index)].releaseValue = value;
		if (LedDrive::DeferredCopies::ForThisThread().Armed() && quietAlive)
		{
			if (value > pendingQuietReleaseValue)
				pendingQuietReleaseValue = value;
			aliveForDefer = quietAlive;
			deferSignal = true;
		}
		else
		{
			renderContext->Signal(releasedFenceR, value);
			renderContext->Flush();
		}
	}
	if (deferSignal)
	{
		if (!LedDrive::DeferredCopies::ForThisThread().Defer(
				aliveForDefer, this, 0, &EarlyUpload::FlushDeferredReleaseThunk))
		{
			FlushDeferredRelease();
		}
	}
}

bool EarlyUpload::AttachReader(ID3D11Device* readerDeviceIn)
{
	std::lock_guard<std::mutex> life(lifecycle);
	// D-04: wait for any previous reader outside `lock` while keeping `lifecycle` held.
	DetachReaderUnderLifecycle();
	const char* failReason = nullptr;
	{
		std::lock_guard<std::mutex> guard(lock);
		if (!ready.load(std::memory_order_acquire) || !readerDeviceIn)
		{
			error = "no pool or no reader device";
			return false;
		}
		if (timedOutFence)
		{
			// A reader detached earlier is still reading slots: a new reader's fence would lose that hold.
			error = "the previous reader's detach has not completed on the GPU";
			return false;
		}
		CComPtr<ID3D11Multithread> mt;
		if (FAILED(readerDeviceIn->QueryInterface(IID_PPV_ARGS(&mt))) || !mt)
		{
			failReason = "the reader device has no multithread protection";
		}
		else
		{
			mt->SetMultithreadProtected(TRUE);
			CComPtr<ID3D11Device5> reader5;
			CComPtr<ID3D11DeviceContext> immediate;
			readerDeviceIn->GetImmediateContext(&immediate);
			if (FAILED(readerDeviceIn->QueryInterface(IID_PPV_ARGS(&reader5))) || !immediate ||
				FAILED(immediate->QueryInterface(IID_PPV_ARGS(&readerContext))) ||
				FAILED(readerDeviceIn->QueryInterface(IID_PPV_ARGS(&readerDevice))))
			{
				failReason = "the reader device has no fences (D3D11.4)";
			}
			else
			{
				// The "uploaded" fence opened again on the reader device, and the reader's own "released" fence (made on the
				// upload device, as the render side's is, and opened on the reader device).
				HANDLE uploadedHandle = nullptr, releasedHandle = nullptr;
				const bool ok = SUCCEEDED(uploadedFence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &uploadedHandle)) &&
					SUCCEEDED(reader5->OpenSharedFence(uploadedHandle, IID_PPV_ARGS(&readerUploadedFenceR))) &&
					SUCCEEDED(uploadDevice->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&readerReleasedFence))) &&
					SUCCEEDED(readerReleasedFence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &releasedHandle)) &&
					SUCCEEDED(reader5->OpenSharedFence(releasedHandle, IID_PPV_ARGS(&readerReleasedFenceR)));
				if (uploadedHandle)
					CloseHandle(uploadedHandle);
				if (releasedHandle)
					CloseHandle(releasedHandle);
				if (!ok)
					failReason = "cannot share fences with the reader device";
			}
		}
		if (!failReason)
		{
			nextReaderValue = 0;
			for (Entry& e : entries)
				e.readerReleaseValue = 0;
			return true;
		}
		// Clean up half-attached reader state while still holding `lock` (the previous reader was
		// already detached under `lifecycle` above, so there is no GPU wait to perform here).
		for (Entry& e : entries)
		{
			e.readerTex.Release();
			e.readerGeneration = 0;
			e.readerReleaseValue = timedOutFence ? timedOutValue : 0;
		}
		readerUploadedFenceR.Release();
		readerReleasedFenceR.Release();
		readerReleasedFence.Release();
		readerContext.Release();
		readerDevice.Release();
		nextReaderValue = 0;
		error = failReason;
		return false;
	}
}

void EarlyUpload::DetachReader()
{
	std::lock_guard<std::mutex> life(lifecycle);
	DetachReaderUnderLifecycle();
}

void EarlyUpload::RefreshTimedOutDetachLocked()
{
	if (!timedOutFence)
		return;
	const uint64_t completed = timedOutFence->GetCompletedValue();
	if (completed == UINT64_MAX || completed < timedOutValue)
		return;
	timedOutFence.Release();
	timedOutValue = 0;
	for (Entry& e : entries)
		e.readerReleaseValue = 0;
}

void EarlyUpload::DetachReaderUnderLifecycle()
{
	CComPtr<ID3D11DeviceContext4> ctx;
	CComPtr<ID3D11Fence> fenceR;
	CComPtr<ID3D11Fence> fence;
	uint64_t waitValue = 0;
	{
		std::lock_guard<std::mutex> guard(lock);
		RefreshTimedOutDetachLocked();
		if (readerContext && readerReleasedFenceR && readerReleasedFence)
		{
			// A final release after everything the reader queued (a dead reader's acquired slots included), then a
			// bounded wait for it outside `lock`: no slot goes back while the reader's GPU may still read it,
			// unless the wait runs out (counted: readerDetachTimeouts).
			waitValue = ++nextReaderValue;
			ctx = readerContext;
			fenceR = readerReleasedFenceR;
			fence = readerReleasedFence;
			readerDetaching = true;
			timedOutFence = fence;
			timedOutValue = waitValue;
			for (Entry& e : entries)
				e.readerReleaseValue = waitValue;
			ctx->Signal(fenceR, waitValue);
			ctx->Flush();
		}
	}
	if (fence && waitValue != 0)
	{
		const uint64_t initialCompleted = fence->GetCompletedValue();
		if (initialCompleted != UINT64_MAX && initialCompleted < waitValue)
		{
			HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			if (done && SUCCEEDED(fence->SetEventOnCompletion(waitValue, done)))
				WaitForSingleObject(done, 100);
			if (done)
				CloseHandle(done);
		}
	}
	std::lock_guard<std::mutex> guard(lock);
	if (fence && waitValue != 0 && readerReleasedFence == fence)
	{
		const uint64_t afterCompleted = fence->GetCompletedValue();
		if (afterCompleted == UINT64_MAX || afterCompleted < waitValue)
		{
			++stats.readerDetachTimeouts;
			// IN-A-09: the reader's GPU work may still read the slots: keep them busy until the fence reaches
			// `waitValue` (the final release was queued after everything the reader submitted).
			timedOutFence = fence;
			timedOutValue = waitValue;
		}
		else
		{
			timedOutFence.Release();
			timedOutValue = 0;
		}
	}
	readerDetaching = false;
	for (Entry& e : entries)
	{
		e.readerTex.Release();
		e.readerGeneration = 0;
		e.readerReleaseValue = timedOutFence ? timedOutValue : 0;
	}
	readerUploadedFenceR.Release();
	readerReleasedFenceR.Release();
	readerReleasedFence.Release();
	readerContext.Release();
	readerDevice.Release();
	nextReaderValue = 0;
}

bool EarlyUpload::HasReader() const
{
	std::lock_guard<std::mutex> guard(lock);
	return readerDevice != nullptr && !readerDetaching;
}

ID3D11Texture2D* EarlyUpload::AcquireReaderImplLocked(Slot& slot)
{
	if (!ready.load(std::memory_order_acquire) || slot.pool != poolId.load(std::memory_order_acquire) ||
		!readerDevice || readerDetaching || static_cast<size_t>(slot.index) >= entries.size())
		return nullptr;
	// The reader's opened copies of freed slots go (they keep the shared memory alive), as in Acquire.
	for (Entry& stale : entries)
		if (!stale.uploadTex && !stale.busy && stale.readerTex)
			stale.readerTex.Release();
	Entry& e = entries[static_cast<size_t>(slot.index)];
	if (!e.uploadTex || !e.shared)
		return nullptr;
	if (!e.readerTex || e.readerGeneration != e.generation)
	{
		e.readerTex.Release();
		if (FAILED(readerDevice->OpenSharedResource1(e.shared, IID_PPV_ARGS(&e.readerTex))))
		{
			error = "cannot open the shared texture on the reader device";
			return nullptr;
		}
		e.readerGeneration = e.generation;
	}
	// Held for the reader from here until UsedReader (or DetachReader).
	e.readerReleaseValue = kReaderPending;
	readerContext->Wait(readerUploadedFenceR, slot.uploadValue);
	return e.readerTex;
}

ID3D11Texture2D* EarlyUpload::AcquireReader(Slot& slot)
{
	if (!ready.load(std::memory_order_acquire) || slot.owner != this || slot.pool != poolId.load(std::memory_order_acquire) || slot.index < 0)
		return nullptr;
	std::lock_guard<std::mutex> guard(lock);
	return AcquireReaderImplLocked(slot);
}

CComPtr<ID3D11Texture2D> EarlyUpload::AcquireReaderShared(Slot& slot)
{
	if (!ready.load(std::memory_order_acquire) || slot.owner != this || slot.pool != poolId.load(std::memory_order_acquire) || slot.index < 0)
		return CComPtr<ID3D11Texture2D>();
	std::lock_guard<std::mutex> guard(lock);
	return CComPtr<ID3D11Texture2D>(AcquireReaderImplLocked(slot));
}

void EarlyUpload::UsedReader(Slot& slot)
{
	if (!ready.load(std::memory_order_acquire) || slot.owner != this || slot.pool != poolId.load(std::memory_order_acquire) || slot.index < 0)
		return;
	std::lock_guard<std::mutex> guard(lock);
	if (!ready.load(std::memory_order_acquire) || slot.pool != poolId.load(std::memory_order_acquire) ||
		!readerContext || !readerReleasedFenceR || readerDetaching || static_cast<size_t>(slot.index) >= entries.size())
		return;
	const uint64_t value = ++nextReaderValue;
	readerContext->Signal(readerReleasedFenceR, value);
	readerContext->Flush();
	entries[static_cast<size_t>(slot.index)].readerReleaseValue = value;
}

EarlyUpload::Stats EarlyUpload::GetStats() const
{
	std::lock_guard<std::mutex> guard(lock);
	return stats;
}

std::string EarlyUpload::LastError() const
{
	std::lock_guard<std::mutex> guard(lock);
	return error;
}

void EarlyUploadHandoff::SetOnWaitForTest(std::function<void()> callback)
{
	std::lock_guard<std::mutex> lock(m);
	onWaitForTest = std::move(callback);
}

std::shared_ptr<void> EarlyUploadHandoff::Take(Outcome* outcome, bool* firstTake)
{
	std::unique_lock<std::mutex> lock(m);
	if (firstTake)
		*firstTake = !taken;
	taken = true;
	bool waited = false;
	if (state == State::Pending)
	{
		state = State::Abandoned;
		if (outcome)
			*outcome = Outcome::Late;
		return nullptr;
	}
	if (state == State::Uploading)
	{
		waited = true;
		if (onWaitForTest)
			onWaitForTest();   // invoked under m right before cv.wait: producer cannot Finish until Take is parked
		cv.wait(lock, [this] { return state == State::Attached || state == State::None; });
	}
	if (state == State::Attached)
	{
		if (outcome)
			*outcome = waited ? Outcome::WaitedThenEarly : Outcome::Early;
		return slot;
	}
	if (outcome)
		*outcome = waited ? Outcome::WaitedThenNone : (state == State::Abandoned ? Outcome::AbandonedAgain : Outcome::NoSlot);
	return nullptr;
}

void EarlyUpload::LogClosedAndClose(uint64_t used, uint64_t fallback, uint64_t late, uint64_t waited)
{
	if (IsOpen())
	{
		const Stats es = GetStats();
		DebugLog::Log("Early upload: closed (%llu frames read early, %llu took the render upload (%llu before the early upload started), %llu waited for a running upload; %llu uploads, %llu with no free slot (held %llu, GPU release pending %llu), %llu failed)", // VPV-FALLBACK early-upload-close-stats: shutdown diagnostic summary only, live fallbacks reported via FallbackCatalog::EarlyUpload
			static_cast<unsigned long long>(used), static_cast<unsigned long long>(fallback),
			static_cast<unsigned long long>(late), static_cast<unsigned long long>(waited),
			static_cast<unsigned long long>(es.uploads), static_cast<unsigned long long>(es.noFreeSlot),
			static_cast<unsigned long long>(es.noFreeHeld), static_cast<unsigned long long>(es.noFreeGpu),
			static_cast<unsigned long long>(es.failures));
	}
	Close();
}
