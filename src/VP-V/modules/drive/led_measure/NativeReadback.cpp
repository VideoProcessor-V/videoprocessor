// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line D3D11 fence-gated staging readback and deferred copy queue (see NativeReadback.h).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/drive/led_measure/NativeReadback.h>

#include <DebugLog.h>

#include <cassert>
#include <cstring>
#include <memory>
#include <vector>

namespace LedDrive
{
	std::atomic<unsigned>& FenceUnavailableReadbacks()
	{
		static std::atomic<unsigned> live{ 0 };
		return live;
	}

	std::atomic<unsigned long long>& SignalFailures()
	{
		static std::atomic<unsigned long long> failed{ 0 };
		return failed;
	}

	bool AcceptSignal(long hr, uint64_t& signalValue)
	{
		if (hr >= 0) return true;
		signalValue = 0;
		SignalFailures().fetch_add(1, std::memory_order_relaxed);
		return false;
	}

	DeferredCopies& DeferredCopies::ForThisThread()
	{
		static thread_local DeferredCopies instance;
		return instance;
	}

	bool DeferredCopies::Defer(const std::shared_ptr<int>& alive, void* owner, int slot, IssueFn fn)
	{
		if (!armed) return false;
		for (const Entry& e : entries)
			if (e.owner == owner && e.slot == slot)
				return true;
		Entry e;
		e.alive = alive;
		e.owner = owner;
		e.slot = slot;
		e.fn = fn;
		e.epoch = epoch;
		entries.push_back(e);
		return true;
	}

	size_t DeferredCopies::Flush()
	{
		// COL-08: reuse member scratch buffer on the non-reentrant hot path (O(1) swap preserves
		// both entries and scratch capacities across frames); fall back to a local vector if Flush()
		// is ever entered recursively from inside a callback so outer iterators stay valid.
		const bool nested = flushing;
		std::vector<Entry> nestedWork;
		std::vector<Entry>& work = nested ? nestedWork : scratch;
		work.clear();
		work.swap(entries);
		armed = false;
		// GEM-198 (PERF-1): stay marked flushing across deferred callbacks so a trailing Poll() (slot = -1)
		// does not fire a redundant immediate->Flush() right before FrameQuiet::EndFrame()'s own pl_gpu_flush.
		flushing = true;
		struct FlushGuard
		{
			bool& f;
			bool prev;
			std::vector<Entry>& buf;
			FlushGuard(bool& fIn, bool prevIn, std::vector<Entry>& bufIn)
				: f(fIn), prev(prevIn), buf(bufIn) {}
			FlushGuard(const FlushGuard&) = delete;
			FlushGuard& operator=(const FlushGuard&) = delete;
			~FlushGuard()
			{
				buf.clear();
				f = prev;
			}
		} guard(flushing, nested, work);
		size_t issued = 0;
		for (const Entry& e : work)
		{
			if (e.alive.expired()) continue;
			if (e.epoch != epoch) ++lateIssued;
			e.fn(e.owner, e.slot);
			if (e.slot >= 0) ++issued;   // a slot < 0 is an after-submit task (no native copy): it does not count as VP GPU work
		}
		return issued;
	}

	std::atomic<unsigned long long>& NativeTexReadback::LeakedCounter()
	{
		static std::atomic<unsigned long long> leaked{ 0 };
		return leaked;
	}

	unsigned long long NativeTexReadback::LeakedOnDestroyCount()
	{
		return LeakedCounter().load(std::memory_order_relaxed);
	}

	NativeTexReadback::~NativeTexReadback()
	{
		// SCO-D-5: Release(gpu) clears `owner`; still set here means the pl_d3d11_wrap wrappers were never
		// destroyed (ReleaseNative alone cannot do it without the gpu).
		if (owner)
		{
			LeakedCounter().fetch_add(1, std::memory_order_relaxed);
			DebugLog::Log("native readback destroyed without Release(gpu): D3D11 wrappers leaked");
			assert(!"native readback destroyed without Release(gpu): D3D11 wrappers leaked");
		}
		ReleaseNative();
	}

	bool NativeTexReadback::Create(pl_gpu gpu, int slots, int w, int h, DXGI_FORMAT format)
	{
		Release(gpu);
		const pl_d3d11 d3d = gpu ? pl_d3d11_get(gpu) : nullptr;
		if (!d3d || !d3d->device || slots <= 0 || w <= 0 || h <= 0)
			return false;
		d3d->device->GetImmediateContext(&immediate);
		alive = std::make_shared<int>(0);
		CreateFence(d3d->device);
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = static_cast<UINT>(w);
		desc.Height = static_cast<UINT>(h);
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = format;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
		D3D11_TEXTURE2D_DESC staging = desc;
		staging.Usage = D3D11_USAGE_STAGING;
		staging.BindFlags = 0;
		staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		bool ok = immediate != nullptr;
		slot.resize(static_cast<size_t>(slots));
		for (Slot& s : slot)
		{
			if (!ok) break;
			ok = AllocateSlotTextures(d3d->device, desc, staging, s);
			if (ok)
			{
				pl_d3d11_wrap_params wrap{};
				wrap.tex = s.tex;
				s.wrapped = pl_d3d11_wrap(gpu, &wrap);
				ok = s.wrapped && s.wrapped->params.storable;
			}
		}
		owner = gpu;
		if (!ok)
		{
			Release(gpu);
			return false;
		}
		return true;
	}

	void NativeTexReadback::Queue(int i)
	{
		if (!Valid(i) || !immediate) return;
		Slot& s = slot[static_cast<size_t>(i)];
		Unmap(s);
		s.failed = false;
		s.deferred = false;
		IssueCopy(s);
	}

	void NativeTexReadback::QueueDeferred(int i)
	{
		if (!Valid(i) || !immediate) return;
		Slot& s = slot[static_cast<size_t>(i)];
		Unmap(s);
		s.failed = false;
		if (!DeferredCopies::ForThisThread().Defer(alive, this, i, &IssueDeferredThunk))
		{
			s.deferred = false;
			IssueCopy(s);
			return;
		}
		s.issued = false;
		s.deferred = true;
	}

	ReadState NativeTexReadback::Poll(int i)
	{
		if (!Valid(i) || !immediate) return ReadState::Pending;
		Slot& s = slot[static_cast<size_t>(i)];
		if (s.failed) return ReadState::Failed;
		if (s.mapped) return ReadState::Ready;
		const bool haveFence = FenceAvailable();
		const ReadyGate::Step step = ReadyGate::Decide(s.issued, haveFence, s.signalValue, haveFence ? fence->GetCompletedValue() : 0);
		if (step != ReadyGate::Step::MapProbe)
		{
			// An issued copy and its signal sit in the immediate context's batch until a flush submits them. The
			// renderer flushes right after it issues them (FrameQuiet End), and Poll then runs inside its frame
			// (armed): no flush here. The Original pathway holds it (SHOULD-5). A host that does not flush (tests, other
			// hosts) gets one flush per copy.
			const DeferredCopies& deferral = DeferredCopies::ForThisThread();
			if (ReadyGate::PollFlushes(step, s.flushed, deferral.Armed() || deferral.Flushing(), deferral.PollFlushHeld()))
			{
				immediate->Flush();
				s.flushed = true;
			}
			return ReadState::Pending;
		}
		const HRESULT hr = immediate->Map(s.staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &s.map);
		const ReadState state = ClassifyMapResult(hr);
		if (state == ReadState::Ready)
			s.mapped = true;
		else if (state == ReadState::Failed)
		{
			s.failed = true;
			lastError = hr;
		}
		return state;
	}

	ReadState NativeTexReadback::ClassifyMapResult(HRESULT hr)
	{
		if (SUCCEEDED(hr)) return ReadState::Ready;
		return hr == DXGI_ERROR_WAS_STILL_DRAWING ? ReadState::Pending : ReadState::Failed;
	}

	bool NativeTexReadback::Read(int i, void* dst, size_t rowBytes, int rows)
	{
		if (!dst) return false;
		return ReadRows(i, rows, [dst, rowBytes](const unsigned char* from, size_t pitch, int nRows)
		{
			unsigned char* to = static_cast<unsigned char*>(dst);
			for (int r = 0; r < nRows; ++r)
				std::memcpy(to + static_cast<size_t>(r) * rowBytes, from + static_cast<size_t>(r) * pitch, rowBytes);
		});
	}

	void NativeTexReadback::Discard(int i)
	{
		if (!Valid(i)) return;
		Slot& s = slot[static_cast<size_t>(i)];
		Unmap(s);
		s.deferred = false;
		s.issued = false;
		s.flushed = false;
		s.failed = false;
		s.signalValue = 0;
	}

	void NativeTexReadback::ReplaceStagingForTest(int i, ID3D11Texture2D* staging)
	{
		if (!Valid(i)) {
			if (staging) staging->Release();
			return;
		}
		Slot& s = slot[static_cast<size_t>(i)];
		Unmap(s);
		if (s.staging) s.staging->Release();
		s.staging = staging;
	}

	void NativeTexReadback::Release(pl_gpu gpu)
	{
		// SCO-S-3: only destroy libplacebo wrapper textures when caller passes the owning live pl_gpu;
		// nullptr (or mismatched gpu) forgets wrapper pointers without dereferencing a possibly destroyed owner.
		const bool canDestroy = (gpu != nullptr) && (owner != nullptr) && (gpu == owner);
		for (Slot& s : slot)
		{
			if (s.wrapped && canDestroy)
				pl_tex_destroy(owner, &s.wrapped);
			s.wrapped = nullptr;
		}
		ReleaseNative();
	}

	void NativeTexReadback::IssueCopy(Slot& s)
	{
		immediate->CopyResource(s.staging, s.tex);
		s.signalValue = 0;
		if (FenceAvailable())
		{
			s.signalValue = ++fenceValue;
			AcceptSignal(static_cast<long>(context4->Signal(fence, s.signalValue)), s.signalValue);
		}
		s.issued = true;
		s.deferred = false;
		s.flushed = false;
	}

	void NativeTexReadback::IssueDeferredThunk(void* self, int i)
	{
		NativeTexReadback* rb = static_cast<NativeTexReadback*>(self);
		if (!rb->Valid(i) || !rb->immediate) return;
		Slot& s = rb->slot[static_cast<size_t>(i)];
		if (s.deferred) rb->IssueCopy(s);
	}

	void NativeTexReadback::CreateFence(ID3D11Device* device)
	{
		ID3D11Device5* device5 = nullptr;
		if (device && SUCCEEDED(device->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&device5))) && device5)
		{
			if (immediate && SUCCEEDED(immediate->QueryInterface(__uuidof(ID3D11DeviceContext4), reinterpret_cast<void**>(&context4))) &&
				context4 && SUCCEEDED(device5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), reinterpret_cast<void**>(&fence))) &&
				fence)
			{
				fenceValue = 0;
			}
			else
			{
				if (fence) {
					fence->Release();
					fence = nullptr;
				}
				if (context4) {
					context4->Release();
					context4 = nullptr;
				}
			}
			device5->Release();
		}
		if (!FenceAvailable() && !countedWithoutFence)
		{
			countedWithoutFence = true;
			FenceUnavailableReadbacks().fetch_add(1, std::memory_order_relaxed);
		}
	}

	void NativeTexReadback::Unmap(Slot& s)
	{
		if (s.mapped && immediate) immediate->Unmap(s.staging, 0);
		s.mapped = false;
	}

	void NativeTexReadback::ReleaseNative()
	{
		for (Slot& s : slot)
		{
			Unmap(s);
			if (s.tex) s.tex->Release();
			if (s.staging) s.staging->Release();
		}
		slot.clear();
		alive.reset();   // recorded deferred copies of this readback are skipped by the next Flush
		if (fence) {
			fence->Release();
			fence = nullptr;
		}
		if (context4) {
			context4->Release();
			context4 = nullptr;
		}
		if (countedWithoutFence)
		{
			countedWithoutFence = false;
			FenceUnavailableReadbacks().fetch_sub(1, std::memory_order_relaxed);
		}
		if (immediate) {
			immediate->Release();
			immediate = nullptr;
		}
		owner = nullptr;
		lastError = S_OK;
	}
}
