// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <d3d11_4.h>
#include <atlbase.h>
#include <libplacebo/gpu.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Roadmap (owner 2026-10-15, option A of the pinned-memory work): libplacebo's
// D3D11 backend has no host-mapped buffers or buffer transfers (probed:
// max_mapped_size 0, buf_transfer 0), so a raw capture frame's upload is a
// CPU copy into the driver (~2.4 ms at 4K 12-bit) plus the transfer (~3 ms),
// on the render thread. This uploads each frame on the thread that prepares
// it (the conversion thread), as it arrives, with a second D3D11 device on
// the same adapter into a ring of shared textures; the render thread then
// reads the uploaded texture (wrapped for libplacebo) after a GPU wait.
//
// Safety (anti-tearing):
//   - the render side's GPU work waits on the "uploaded" fence for that
//     slot's upload before reading it (Acquire);
//   - after each GPU use the render side signals the "released" fence
//     (Used); a slot is reused only when every use's release has completed
//     on the GPU AND the payload holding it is gone (its CPU readers done);
//   - never blocks: with no free slot, Upload returns nullptr and the frame
//     takes the normal upload.
// The pool: a slot count from the caller (frames in flight plus a margin),
// capped by bytes (1 GB by default).
class EarlyUpload
{
public:
	struct Slot;
	// Released when the last holder lets go (the payload and anything that
	// copied it): the slot goes back to the free list with its pending
	// release value.
	using SlotHandle = std::shared_ptr<Slot>;

	EarlyUpload() = default;
	~EarlyUpload();
	EarlyUpload(const EarlyUpload&) = delete;
	EarlyUpload& operator=(const EarlyUpload&) = delete;

	// Render thread: the render device (libplacebo's) and its pl_gpu; makes the
	// upload device on the same adapter and the shared fences.
	bool Open(ID3D11Device* renderDevice, pl_gpu gpu, int slots, size_t capBytes = size_t(1) << 30);
	// Render thread: everything released (call before the render device goes).
	void Close();
	void LogClosedAndClose(uint64_t used, uint64_t fallback, uint64_t late, uint64_t waited);
	bool IsOpen() const { return ready.load(std::memory_order_acquire); }
	// Owner 2026-12-25 (F34 point 5): pure target-slot computation bounded by CapBytes(), plus lock-safe dynamic growth.
	static int ComputeTargetSlots(int currentSlots, int desiredSlots, size_t frameBytes, size_t capBytesLimit)
	{
		const int cur = currentSlots > 0 ? currentSlots : 0;
		if (desiredSlots <= cur)
			return cur;
		int bounded = desiredSlots;
		if (frameBytes > 0)
		{
			const size_t byCap = capBytesLimit / frameBytes;
			if (byCap < static_cast<size_t>(bounded))
				bounded = static_cast<int>(byCap);
		}
		return bounded > cur ? bounded : cur;
	}
	int SlotCount() const;
	int EnsureSlotCount(int desiredSlots, size_t frameBytes);

	// Session-latched emergency VRAM shutdown valve: trips when live DXGI usage reaches >= 95%
	// while EarlyUpload holds shared textures, releasing all pool textures and the upload device
	// immediately and remaining latched off until ResetEmergencyLatch() on stream reset / restart.
	size_t AllocatedBytes() const;
	// Serialized kUserEarlyUpload VRAM accounting for `owner`: reads IsOpen() + AllocatedBytes() and updates
	// VramUsers::DeclareFixed / Release atomically with respect to Close() + ReleaseVramDeclaration(owner).
	void SyncVramDeclaration(const void* owner, bool active = true) const noexcept;
	static void ReleaseVramDeclaration(const void* owner) noexcept;
	bool IsEmergencyLatched() const { return emergencyLatched.load(std::memory_order_acquire); }
	std::string EmergencyLatchReason() const;
	bool TripEmergencyShutdown(const std::string& reason);
	void ResetEmergencyLatch();

	// Conversion thread: the raw frame into a free slot (width = rowBytes / 4
	// rgba8 texels x height), then the "uploaded" signal. nullptr when no
	// slot is free or anything fails (the caller uploads normally).
	SlotHandle Upload(const void* data, size_t rowBytes, int height);

	// Render thread: the slot's texture for libplacebo, with a GPU wait for its
	// upload queued first; nullptr on failure. Call Used after queuing the GPU
	// work that reads it (every time it is read).
	pl_tex Acquire(Slot& slot);
	// Frame-quiet-aware render-thread acquire: when DeferredCopies is armed, checks
	// uploadedFence->GetCompletedValue() on the CPU without issuing renderContext->Wait.
	// Sets *uploadPendingOut = true and returns nullptr when the upload fence has not retired yet.
	pl_tex AcquireQuietAware(Slot& slot, bool* uploadPendingOut = nullptr);
	void Used(Slot& slot);

	// refs/105 phase 5a (owner O3: one decode = one upload + one recipe per device): a SECOND reader of the same
	// slots on another D3D11 device of the same adapter (the optical-flow producer's own device). A slot is reused
	// only when the render side AND the second reader have released it on the GPU (SlotReusable); a reader that
	// acquired a slot and never released it (stopped, dead) holds that slot until DetachReader.
	// Attach / Detach: any thread, but not while the reader device's thread is inside AcquireReader / UsedReader
	// (call Detach from that thread, or after it stopped - Stop). Close detaches.
	bool AttachReader(ID3D11Device* readerDevice);
	// Signals a final release on the reader device after all its queued work, waits for it (bounded, ~100 ms), then
	// releases every slot the reader still held and the reader's objects.
	void DetachReader();
	bool HasReader() const;
	// Reader device's thread: the slot's texture opened on the reader device (R8G8B8A8_UNORM, rowBytes / 4 x height)
	// with a GPU wait for its upload queued first on the reader's immediate context; nullptr on failure. From here the
	// slot is held for the reader until UsedReader (call it after queuing the GPU work that reads it).
	ID3D11Texture2D* AcquireReader(Slot& slot);
	CComPtr<ID3D11Texture2D> AcquireReaderShared(Slot& slot);
	void UsedReader(Slot& slot);
	// The reuse law (unit-tested): free of payloads, the render side's last release complete, and - with a reader
	// attached - the reader's last release complete (kReaderPending: acquired, not yet released).
	static constexpr uint64_t kReaderPending = ~uint64_t(0);
	static bool SlotReusable(bool busy, uint64_t released, uint64_t releaseValue, bool reader, uint64_t readerReleased,
		uint64_t readerReleaseValue)
	{
		return !busy && released >= releaseValue && (!reader || readerReleaseValue == 0 ||
			(readerReleaseValue != kReaderPending && readerReleased >= readerReleaseValue));
	}

	// noFreeHeld / noFreeGpu: at each no-free-slot, the slots still held by a
	// payload and those free but waiting for their GPU release.
	// copyCpuMs*: the conversion thread's copy + signal per upload (efficiency timers T4).
	struct Stats { uint64_t uploads = 0, noFreeSlot = 0, failures = 0, noFreeHeld = 0, noFreeGpu = 0; int slotsMade = 0;
		uint64_t capDeferred = 0;   // bug hunt 38 M3: a new texture refused because live bytes + the frame exceed the cap
		uint64_t noFreeReader = 0;  // refs/105 5a: at each no-free-slot, slots free for the render side but held by the reader
		uint64_t readerDetachTimeouts = 0;   // DetachReader's bounded wait ran out (the reader's GPU work had not completed)
		double copyCpuMsTotal = 0.0, copyCpuMsMax = 0.0, copyCpuMsEma = 0.0; };
	Stats GetStats() const;
	std::string LastError() const;
	size_t CapBytes() const { return budgetCap; }   // the pool's byte cap after the memory budget

	struct Slot
	{
		EarlyUpload* owner = nullptr;
		uint64_t pool = 0;           // the pool it came from (a reopened pool refuses it)
		int index = -1;
		uint64_t uploadValue = 0;    // the "uploaded" fence value of its upload
	};

private:
	struct Entry
	{
		CComPtr<ID3D11Texture2D> uploadTex;   // on the upload device
		HANDLE shared = nullptr;              // NT handle of the texture
		CComPtr<ID3D11Texture2D> renderTex;   // opened on the render device
		pl_tex wrapped = nullptr;              // renderTex for libplacebo
		size_t rowBytes = 0;
		int height = 0;
		uint64_t generation = 0;               // bumped when the texture is remade
		uint64_t wrappedGeneration = 0;
		uint64_t releaseValue = 0;             // the last use's "released" value
		bool busy = false;                     // held by a payload
		CComPtr<ID3D11Texture2D> readerTex;    // refs/105 5a: opened on the second reader's device
		uint64_t readerGeneration = 0;
		uint64_t readerReleaseValue = 0;       // the reader's last "released" value (kReaderPending while it holds it)
	};
	void CloseLocked();                      // lifecycle held
	void DetachReaderUnderLifecycle();       // lifecycle held; lock NOT held (waits outside lock)
	void Return(int index);
	bool MakeTexture(Entry& e, size_t rowBytes, int height);
	ID3D11Texture2D* AcquireReaderImplLocked(Slot& slot);   // lock held
	static void FlushDeferredReleaseThunk(void* owner, int slot);
	void FlushDeferredRelease();

	pl_gpu gpu = nullptr;
	CComPtr<ID3D11Device> renderDevice;
	CComPtr<ID3D11DeviceContext4> renderContext;
	CComPtr<ID3D11Device5> uploadDevice;
	CComPtr<ID3D11DeviceContext4> uploadContext;
	CComPtr<ID3D11Fence> uploadedFence, releasedFence;               // upload device side
	CComPtr<ID3D11Fence> uploadedFenceR, releasedFenceR;             // opened on the render device
	uint64_t nextUploadValue = 0;                                    // conversion thread
	uint64_t nextReleaseValue = 0;                                   // render thread
	std::shared_ptr<int> quietAlive;                                 // invalidated in CloseLocked before renderContext.Release()
	uint64_t pendingQuietReleaseValue = 0;                           // highest deferred release value (guarded by `lock`)
	// refs/105 5a second reader (guarded by `lock`).
	CComPtr<ID3D11Device1> readerDevice;
	CComPtr<ID3D11DeviceContext4> readerContext;
	CComPtr<ID3D11Fence> readerReleasedFence;                        // upload device side (read by Upload)
	CComPtr<ID3D11Fence> readerReleasedFenceR, readerUploadedFenceR; // opened on the reader device
	uint64_t nextReaderValue = 0;
	bool readerDetaching = false;   // true during unlocked detach wait so concurrent reader calls cannot race
	// IN-A-09: a detach whose bounded wait ran out keeps the reader's "released" fence alive here, and every slot's
	// readerReleaseValue at the final value, so SlotReusable holds the slots until the reader's GPU work completes.
	CComPtr<ID3D11Fence> timedOutFence;
	uint64_t timedOutValue = 0;
	void RefreshTimedOutDetachLocked();   // drops timedOutFence once it completed (the slots are then free)
	mutable std::mutex lock;
	// Held by Upload while it uses the upload device, and by Close: the pool
	// cannot go while the conversion thread is mid-upload.
	std::mutex lifecycle;
	std::atomic<uint64_t> poolId{ 0 };
	std::vector<Entry> entries;
	size_t capBytes = 0, budgetCap = 0;
	// audit 2026-10-16: the last uploaded frame size (guarded by `lock`); a
	// change frees the textures the new size will not reuse.
	size_t lastRowBytes = 0;
	int lastHeight = 0;
	bool trimPending = false;   // some could not be freed yet (held or in GPU use)
	std::atomic<bool> ready{ false };
	std::atomic<bool> emergencyLatched{ false };
	std::string emergencyReason;
	Stats stats;
	std::string error;
	// Shared with every handle: a handle released after Close finds no owner.
	struct Control { std::mutex m; EarlyUpload* owner = nullptr; };
	std::shared_ptr<Control> control = std::make_shared<Control>();
};
