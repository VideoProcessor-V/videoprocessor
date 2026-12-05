// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/gpu.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// A non-blocking GPU-to-CPU readback for D3D11 (bug hunt 34 item 1, 2026-10-31), shared by the
// adaptive scaling statistics, the source-resolution tiles, the LED measurement and the camera link.
//
// Readiness (fx/dv-frame-quiet): a real D3D11 FENCE (ID3D11DeviceContext4::Signal after the copy,
// ID3D11Fence::GetCompletedValue on the CPU). Render thread only, like libplacebo's immediate context.
namespace LedDrive
{
	// The outcome of polling one slot (a DO_NOT_WAIT Map: it does not wait for the GPU).
	enum class ReadState
	{
		Pending,   // DXGI_ERROR_WAS_STILL_DRAWING: the GPU still holds the copy; poll again later
		Ready,     // the copy is complete and mapped: Read returns it without waiting
		Failed     // any other HRESULT: an error (LastError); release the slot and surface it
	};

	// The readiness rule, pure (no D3D): what Poll does for a slot, given the fence. CPU-tested.
	struct ReadyGate
	{
		enum class Step
		{
			NotIssued,      // the copy has not been issued yet (never queued, or deferred): Pending
			FenceWaiting,   // issued, the fence has not reached its signal: Pending, no Map is attempted
			MapProbe        // the copy is complete (or there is no fence): the DO_NOT_WAIT Map decides
		};
		static Step Decide(bool copyIssued, bool haveFence, uint64_t signalValue, uint64_t completedValue)
		{
			if (!copyIssued) return Step::NotIssued;
			if (haveFence && completedValue < signalValue) return Step::FenceWaiting;
			return Step::MapProbe;
		}
		static bool PollFlushes(Step step, bool alreadyFlushed, bool armed, bool pollFlushHeld)
		{
			return step == Step::FenceWaiting && !alreadyFlushed && !armed && !pollFlushHeld;
		}
	};

	// Live readbacks that have no fence (their readiness is the Map probe alone). Process-wide per
	// module; the renderer shows it through FallbackCatalog::NativeReadback.
	std::atomic<unsigned>& FenceUnavailableReadbacks();

	// Fence signals the driver refused (audit fix 1): the slot then polls the Map probe alone (signalValue 0), and the count
	// is shown through FallbackCatalog::NativeReadback; never a slot stuck waiting for a value that was not signalled.
	std::atomic<unsigned long long>& SignalFailures();

	// The rule for one ID3D11DeviceContext4::Signal result (pure, no D3D; CPU-tested): a failed signal zeroes the slot's
	// signal value (no fence wait is ever attempted on it) and is counted. Returns true when the signal was accepted.
	bool AcceptSignal(long hr, uint64_t& signalValue);

	// Native copies recorded inside a frame and issued after it (pure bookkeeping, no D3D). Per render thread.
	class DeferredCopies
	{
	public:
		typedef void (*IssueFn)(void* owner, int slot);

		static DeferredCopies& ForThisThread();

		void Arm() {
			armed = true;
			pollFlushHeld = false;
			++epoch;
		}
		void HoldPollFlush() { pollFlushHeld = true; }
		bool PollFlushHeld() const { return pollFlushHeld; }
		bool Armed() const { return armed; }
		bool Flushing() const { return flushing; }

		// False when not armed (the caller issues the copy now). A slot already recorded is not recorded twice.
		bool Defer(const std::shared_ptr<int>& alive, void* owner, int slot, IssueFn fn);

		// Issues the recorded copies (FIFO) and disarms. Returns how many native copies were issued.
		size_t Flush();

		size_t Pending() const { return entries.size(); }
		unsigned long long LateIssued() const { return lateIssued; }

	private:
		struct Entry
		{
			std::weak_ptr<int> alive;
			void* owner = nullptr;
			int slot = 0;
			IssueFn fn = nullptr;
			uint64_t epoch = 0;
		};
		std::vector<Entry> entries;
		std::vector<Entry> scratch;   // COL-08: reusable Flush() buffer (avoids per-frame heap alloc/free)
		bool armed = false, pollFlushHeld = false, flushing = false;
		uint64_t epoch = 0;
		unsigned long long lateIssued = 0;
	};

	class NativeTexReadback
	{
	public:
		NativeTexReadback() = default;
		NativeTexReadback(const NativeTexReadback&) = delete;
		NativeTexReadback& operator=(const NativeTexReadback&) = delete;
		~NativeTexReadback();   // the pl_tex wrappers need Release(gpu) first
		// SCO-D-5: process-wide count of destructions that found the pl_tex wrappers still owned (Release(gpu) not
		// called first); each also logs, and asserts in a debug build.
		static unsigned long long LeakedOnDestroyCount();

		// `slots` textures of w x h in `format` (DXGI_FORMAT_R32_FLOAT or R32G32B32A32_FLOAT).
		bool Create(pl_gpu gpu, int slots, int w, int h, DXGI_FORMAT format);

		bool Active() const { return !slot.empty() && immediate != nullptr; }
		int Slots() const { return static_cast<int>(slot.size()); }
		// The storage image a pass writes slot `i` into.
		pl_tex Target(int i) const { return Valid(i) ? slot[static_cast<size_t>(i)].wrapped : nullptr; }

		void Queue(int i);
		void QueueDeferred(int i);
		ReadState Poll(int i);

		// True when the readiness comes from a D3D11 fence; false: the Map probe alone (shown by the host).
		bool FenceAvailable() const { return fence != nullptr && context4 != nullptr; }
		// Test inspection hook (GEM-198): true iff Poll() issued a standalone immediate->Flush() on slot i.
		bool SlotFlushedForTest(int i) const { return Valid(i) && slot[static_cast<size_t>(i)].flushed; }

		// The one rule for a DO_NOT_WAIT Map: success is Ready, DXGI_ERROR_WAS_STILL_DRAWING is the
		// only Pending, every other HRESULT is Failed.
		static ReadState ClassifyMapResult(HRESULT hr);

		bool Ready(int i) { return Poll(i) == ReadState::Ready; }

		HRESULT LastError() const { return lastError; }
		bool Failed() const { return FAILED(lastError); }

		bool Read(int i, void* dst, size_t rowBytes, int rows);

		// GEM-143 (MC-READBACK): zero-copy row reader over the mapped staging surface (e.g. direct FP16 -> FP32
		// unpack without an intermediate staging copy). Always unmaps the slot before returning.
		template <typename Fn>
		bool ReadRows(int i, int rows, Fn&& fn)
		{
			if (!Valid(i) || !immediate) return false;
			Slot& s = slot[static_cast<size_t>(i)];
			if (Poll(i) != ReadState::Ready) return false;
			fn(static_cast<const unsigned char*>(s.map.pData), static_cast<size_t>(s.map.RowPitch), rows);
			Unmap(s);
			return true;
		}

		void Discard(int i);
		void ReplaceStagingForTest(int i, ID3D11Texture2D* staging);

		// Diagnostics and tests: the native textures behind slot i (not owned, no reference taken).
		ID3D11Texture2D* Texture(int i) const { return Valid(i) ? slot[static_cast<size_t>(i)].tex : nullptr; }
		ID3D11Texture2D* Staging(int i) const { return Valid(i) ? slot[static_cast<size_t>(i)].staging : nullptr; }

		void Release(pl_gpu gpu);

	private:
		struct Slot
		{
			ID3D11Texture2D* tex = nullptr;
			ID3D11Texture2D* staging = nullptr;
			pl_tex wrapped = nullptr;
			D3D11_MAPPED_SUBRESOURCE map{};
			bool mapped = false;   // Poll mapped the staging copy; Read / Discard / Queue unmap it
			bool failed = false;   // Poll got an error HRESULT (until the next Queue)
			bool issued = false;   // the copy (and its fence signal) is on the immediate context
			bool deferred = false; // recorded in DeferredCopies, not issued yet
			bool flushed = false;  // a flush has been issued since the copy (Poll's one-shot, see Poll)
			uint64_t signalValue = 0;   // the fence value this slot's copy signals (0: no fence)
		};

		// Keep the D3D11 texture allocations in NativeReadback.h (allow-listed in PrivateTextureScanTests).
		static bool AllocateSlotTextures(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc,
			const D3D11_TEXTURE2D_DESC& staging, Slot& s)
		{
			return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &s.tex)) &&
				SUCCEEDED(device->CreateTexture2D(&staging, nullptr, &s.staging));
		}

		void IssueCopy(Slot& s);
		static void IssueDeferredThunk(void* self, int i);
		void CreateFence(ID3D11Device* device);
		bool Valid(int i) const { return i >= 0 && static_cast<size_t>(i) < slot.size(); }
		void Unmap(Slot& s);
		void ReleaseNative();

		std::vector<Slot> slot;
		ID3D11DeviceContext* immediate = nullptr;
		ID3D11DeviceContext4* context4 = nullptr;
		ID3D11Fence* fence = nullptr;
		uint64_t fenceValue = 0;
		bool countedWithoutFence = false;
		std::shared_ptr<int> alive;   // deferred entries hold a weak reference
		pl_gpu owner = nullptr;
		HRESULT lastError = S_OK;
		static std::atomic<unsigned long long>& LeakedCounter();
	};
}
