// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// refs/105 phase 5a (owner O3): EarlyUpload's second reader. The reuse law (SlotReusable) as a truth table; on the
// libplacebo test device (WARP unless VP_TEST_GPU=hardware) with a one-slot pool: the slot is not handed out again until
// the payload, the render side AND the reader have released it; the reader reads the uploaded bytes exactly; a reader
// that acquired a slot and never released it (dead) holds it only until DetachReader; a reader attaches again after a
// detach; Close with a reader attached leaves nothing to read.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/input/capture/EarlyUpload.h>

#include <d3d11_4.h>
#include <dxgi.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		CComPtr<ID3D11Device> ReaderDeviceOn(ID3D11Device* fixtureDevice)
		{
			CComPtr<IDXGIDevice> dxgiDevice;
			CComPtr<IDXGIAdapter> adapter;
			CComPtr<ID3D11Device> device;
			if (!fixtureDevice || FAILED(fixtureDevice->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) ||
				FAILED(dxgiDevice->GetAdapter(&adapter)))
				return device;
			const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
			D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &device, nullptr, nullptr);
			return device;
		}

		// The reader's copy of a slot, read back on the reader device (after the queued wait for its upload).
		std::vector<uint8_t> ReadBytes(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* tex)
		{
			D3D11_TEXTURE2D_DESC desc{};
			tex->GetDesc(&desc);
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			desc.MiscFlags = 0;
			CComPtr<ID3D11Texture2D> staging;
			Assert::IsTrue(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)), L"staging texture");
			context->CopyResource(staging, tex);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			Assert::IsTrue(SUCCEEDED(context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)), L"map");
			const size_t rowBytes = size_t(desc.Width) * 4;
			std::vector<uint8_t> out(rowBytes * desc.Height);
			for (UINT y = 0; y < desc.Height; ++y)
				std::memcpy(&out[size_t(y) * rowBytes], static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch, rowBytes);
			context->Unmap(staging, 0);
			return out;
		}

		// Upload until a slot comes back (GPU releases complete asynchronously), at most ~2 s.
		EarlyUpload::SlotHandle UploadWhenFree(EarlyUpload& early, const std::vector<uint8_t>& frame, size_t rowBytes, int height)
		{
			const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
			for (;;)
			{
				EarlyUpload::SlotHandle slot = early.Upload(frame.data(), rowBytes, height);
				if (slot || std::chrono::steady_clock::now() > until)
					return slot;
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
		}

		// No slot for ~150 ms (the GPU has long passed every queued release by then).
		bool StaysHeld(EarlyUpload& early, const std::vector<uint8_t>& frame, size_t rowBytes, int height)
		{
			const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
			while (std::chrono::steady_clock::now() < until)
			{
				if (early.Upload(frame.data(), rowBytes, height))
					return false;
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			return true;
		}
	}

	TEST_CLASS(EarlyUploadSecondReaderTests)
	{
	public:
		TEST_METHOD(SlotReusableTruthTable)
		{
			const uint64_t P = EarlyUpload::kReaderPending;
			// No reader: the render side's law, unchanged.
			Assert::IsTrue(EarlyUpload::SlotReusable(false, 5, 5, false, 0, 0));
			Assert::IsTrue(EarlyUpload::SlotReusable(false, 6, 5, false, 0, 9));    // reader terms ignored without a reader
			Assert::IsFalse(EarlyUpload::SlotReusable(true, 5, 5, false, 0, 0));    // held by a payload
			Assert::IsFalse(EarlyUpload::SlotReusable(false, 4, 5, false, 0, 0));   // render release pending on the GPU
			// A reader attached.
			Assert::IsTrue(EarlyUpload::SlotReusable(false, 5, 5, true, 0, 0));     // never read by the reader
			Assert::IsTrue(EarlyUpload::SlotReusable(false, 5, 5, true, 3, 3));     // reader release complete
			Assert::IsTrue(EarlyUpload::SlotReusable(false, 5, 5, true, 4, 3));
			Assert::IsFalse(EarlyUpload::SlotReusable(false, 5, 5, true, 2, 3));    // reader release pending on the GPU
			Assert::IsFalse(EarlyUpload::SlotReusable(false, 5, 5, true, P, P));    // acquired, not released (even at ~0 completed)
			Assert::IsFalse(EarlyUpload::SlotReusable(false, 5, 5, true, 0, P));
			Assert::IsFalse(EarlyUpload::SlotReusable(true, 5, 5, true, 3, 3));     // both released, still held
			Assert::IsFalse(EarlyUpload::SlotReusable(false, 4, 5, true, 3, 3));    // reader done, render pending
		}

		TEST_METHOD(SlotWaitsForBothReadersAndADeadReaderIsReleasedOnDetach)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			EarlyUpload early;
			auto wide = [&early]() { const std::string err = early.LastError(); return std::wstring(err.begin(), err.end()); };
			Assert::IsTrue(early.Open(fixture.Device(), fixture.Gpu(), 1), wide().c_str());
			CComPtr<ID3D11Device> reader = ReaderDeviceOn(fixture.Device());
			Assert::IsNotNull(reader.p, L"no reader device on the fixture adapter");
			CComPtr<ID3D11DeviceContext> readerContext;
			reader->GetImmediateContext(&readerContext);
			Assert::IsFalse(early.HasReader());
			Assert::IsTrue(early.AttachReader(reader), wide().c_str());
			Assert::IsTrue(early.HasReader());

			uint32_t seed = 0x2ead3e5u;
			auto next = [&seed]() { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
			const int height = 64;
			const size_t rowBytes = 1920 * 2;
			std::vector<uint8_t> frames[4];
			for (auto& f : frames) { f.resize(rowBytes * height); for (uint8_t& b : f) b = static_cast<uint8_t>(next()); }

			// 1. Both readers use the slot. The payload goes while the reader still holds its copy of the handle: not
			//    reused; the reader releases (UsedReader) and lets go: the slot comes back.
			EarlyUpload::SlotHandle a = early.Upload(frames[0].data(), rowBytes, height);
			Assert::IsTrue(a != nullptr, L"the one slot");
			Assert::IsTrue(early.Upload(frames[1].data(), rowBytes, height) == nullptr, L"held by the payload: none");
			EarlyUpload::SlotHandle readerHold = a;
			Assert::IsNotNull(early.Acquire(*a), wide().c_str());
			early.Used(*a);
			CComPtr<ID3D11Texture2D> readerTex = early.AcquireReaderShared(*readerHold);
			Assert::IsNotNull(readerTex.p, wide().c_str());
			Assert::IsTrue(ReadBytes(reader, readerContext, readerTex) == frames[0], L"the reader reads the uploaded bytes");
			a.reset();
			pl_gpu_finish(fixture.Gpu());
			Assert::IsTrue(StaysHeld(early, frames[1], rowBytes, height), L"payload and render released, reader still reading: not reused");
			early.UsedReader(*readerHold);
			readerHold.reset();
			EarlyUpload::SlotHandle b = UploadWhenFree(early, frames[1], rowBytes, height);
			Assert::IsTrue(b != nullptr, L"both released: the slot comes back");

			// 2. A dead reader: it acquires the slot and lets go of it without UsedReader. The payload and the render
			//    side release; the slot stays held for the reader.
			Assert::IsNotNull(early.Acquire(*b), wide().c_str());
			early.Used(*b);
			readerTex = early.AcquireReaderShared(*b);
			Assert::IsNotNull(readerTex.p, wide().c_str());
			Assert::IsTrue(ReadBytes(reader, readerContext, readerTex) == frames[1], L"the reused slot holds the new bytes");
			b.reset();
			pl_gpu_finish(fixture.Gpu());
			Assert::IsTrue(StaysHeld(early, frames[2], rowBytes, height), L"dead reader: the slot stays held");
			Assert::IsTrue(early.GetStats().noFreeReader >= 1, L"counted as held by the reader");

			// 3. Stop: DetachReader releases what the dead reader held.
			early.DetachReader();
			Assert::IsFalse(early.HasReader());
			EarlyUpload::SlotHandle c = UploadWhenFree(early, frames[2], rowBytes, height);
			Assert::IsTrue(c != nullptr, L"after DetachReader the slot comes back");
			Assert::IsNull(early.AcquireReaderShared(*c).p, L"no reader: nothing to read");
			Assert::IsNotNull(early.Acquire(*c), wide().c_str());
			early.Used(*c);
			c.reset();

			// 4. A reader attaches again and the law holds as before.
			Assert::IsTrue(early.AttachReader(reader), wide().c_str());
			EarlyUpload::SlotHandle d = UploadWhenFree(early, frames[3], rowBytes, height);
			Assert::IsTrue(d != nullptr, L"re-attached: a slot");
			readerTex = early.AcquireReaderShared(*d);
			Assert::IsNotNull(readerTex.p, wide().c_str());
			Assert::IsTrue(ReadBytes(reader, readerContext, readerTex) == frames[3], L"re-attached reader reads the bytes");
			EarlyUpload::SlotHandle dead = d;
			d.reset();
			Assert::IsTrue(StaysHeld(early, frames[0], rowBytes, height), L"re-attached: held while the reader holds it");
			early.UsedReader(*dead);
			dead.reset();
			EarlyUpload::SlotHandle e = UploadWhenFree(early, frames[0], rowBytes, height);
			Assert::IsTrue(e != nullptr, L"re-attached: released slot comes back");

			const EarlyUpload::Stats stats = early.GetStats();
			Assert::IsTrue(stats.failures == 0 && stats.readerDetachTimeouts == 0, L"no failures, detach completed in time");

			// 5. Close with a reader attached: nothing is left to read; a handle released after Close is harmless.
			early.Close();
			Assert::IsFalse(early.HasReader());
			Assert::IsNull(early.AcquireReaderShared(*e).p, L"closed: nothing to read");
			e.reset();
			Logger::WriteMessage(("EarlyUpload second reader: " + std::to_string(stats.uploads) + " uploads, " +
				std::to_string(stats.noFreeSlot) + " with no free slot (" + std::to_string(stats.noFreeReader) + " held by the reader)\n").c_str());
		}

		// S2-M3 / S1-H3: Concurrent Open -> AttachReader -> Upload -> DetachReader/Close reopen cycles on real D3D11.4
		// render + reader devices while a reader thread hammers AcquireReader / UsedReader / LastError(), genuinely
		// transitioning ready (true <-> false) and advancing poolId across the post-lock EarlyUpload.cpp:501-502 re-check.
		BEGIN_TEST_METHOD_ATTRIBUTE(ConcurrentOpenCloseReopenAgainstAcquireAndUsedReaderIsRaceFree)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ConcurrentOpenCloseReopenAgainstAcquireAndUsedReaderIsRaceFree)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			CComPtr<ID3D11Device> reader = ReaderDeviceOn(fixture.Device());
			Assert::IsNotNull(reader.p, L"no reader device on the fixture adapter");

			EarlyUpload early;
			const size_t rowBytes = 256;
			const int height = 16;
			std::vector<uint8_t> frame(rowBytes * height, 0x5Au);

			std::mutex slotMutex;
			EarlyUpload::Slot sharedSlot{ &early, 1, 0, 1 };
			std::atomic<bool> readerReady{ false };
			std::atomic<bool> stop{ false };
			std::atomic<uint64_t> readerIters{ 0 };
			std::atomic<uint64_t> liveReads{ 0 };
			std::atomic<int> badErrors{ 0 };

			struct ReaderJoinGuard
			{
				std::atomic<bool>& stopFlag;
				std::thread th;
				explicit ReaderJoinGuard(std::atomic<bool>& s) : stopFlag(s) {}
				void Join()
				{
					stopFlag.store(true, std::memory_order_release);
					if (th.joinable())
						th.join();
				}
				~ReaderJoinGuard() { Join(); }
			} readerGuard(stop);

			// Seed an initial live pool + uploaded slot so the reader thread immediately exercises the live lock path too.
			Assert::IsTrue(early.Open(fixture.Device(), fixture.Gpu(), 2));
			Assert::IsTrue(early.AttachReader(reader));
			EarlyUpload::SlotHandle liveHandle = early.Upload(frame.data(), rowBytes, height);
			Assert::IsTrue(liveHandle != nullptr);
			{
				std::lock_guard<std::mutex> g(slotMutex);
				sharedSlot = *liveHandle;
			}

			readerGuard.th = std::thread([&]()
			{
				readerReady.store(true, std::memory_order_release);
				while (!stop.load(std::memory_order_acquire))
				{
					EarlyUpload::Slot s{};
					{
						std::lock_guard<std::mutex> g(slotMutex);
						s = sharedSlot;
					}
					CComPtr<ID3D11Texture2D> tex = early.AcquireReaderShared(s);
					if (tex != nullptr)
					{
						D3D11_TEXTURE2D_DESC desc{};
						tex->GetDesc(&desc);
						liveReads.fetch_add(1, std::memory_order_relaxed);
						early.UsedReader(s);
					}
					else
					{
						early.UsedReader(s);
					}
					const std::string err = early.LastError();
					for (char ch : err)
					{
						if (static_cast<unsigned char>(ch) < 0x20u)
						{
							badErrors.fetch_add(1, std::memory_order_relaxed);
							break;
						}
					}
					readerIters.fetch_add(1, std::memory_order_relaxed);
				}
			});
			const auto startupDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (!readerReady.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < startupDeadline)
				std::this_thread::yield();
			Assert::IsTrue(readerReady.load(std::memory_order_acquire),
				L"reader thread failed to start within bounded timeout");
			while (liveReads.load(std::memory_order_relaxed) == 0u && std::chrono::steady_clock::now() < startupDeadline)
				std::this_thread::yield();
			Assert::IsTrue(liveReads.load(std::memory_order_relaxed) > 0u,
				L"initial live AcquireReader must succeed within bounded timeout before churn begins");

			const uint64_t preChurnReads = liveReads.load(std::memory_order_relaxed);
			liveHandle.reset();
			early.Close();

			// Churn real Open -> AttachReader -> Upload -> DetachReader -> Close cycles while reader thread contends.
			for (int iter = 0; iter < 40; ++iter)
			{
				Assert::IsTrue(early.Open(fixture.Device(), fixture.Gpu(), 2));
				Assert::IsTrue(early.AttachReader(reader));
				EarlyUpload::SlotHandle h = early.Upload(frame.data(), rowBytes, height);
				Assert::IsTrue(h != nullptr);
				{
					std::lock_guard<std::mutex> g(slotMutex);
					sharedSlot = *h;
				}
				if (early.Acquire(*h) != nullptr)
					early.Used(*h);
				h.reset();
				if ((iter & 1) == 0)
					early.DetachReader();
				Assert::IsFalse(early.AttachReader(nullptr));   // mutates error under lock concurrently with LastError()
				early.Close();
			}

			readerGuard.Join();
			Assert::IsTrue(readerIters.load() > 0u);
			Assert::IsTrue(liveReads.load() > preChurnReads, L"reader thread exercised live AcquireReaderShared+UsedReader during churn");
			Assert::AreEqual(0, badErrors.load(), L"concurrent LastError() snapshots stayed valid");
			Assert::IsFalse(early.IsOpen());
		}

		// LS-IN-CAP item 4 (IN-A-09). Contract (ls-in-cap-spec.md 4): when DetachReader's bounded wait runs out, a slot the
		// reader may still read stays out of the pool until the reader's final release fence completes (SlotReusable);
		// Stats::readerDetachTimeouts counts the timeouts.
		// The reader "that never signals in time" is real GPU queue order, not a mock: after AcquireReader the reader's
		// immediate context queues a Wait on a fence that only a THIRD device signals, so DetachReader's final release
		// (queued behind that Wait) cannot complete within its bounded wait. The test signals the fence afterwards (and an
		// RAII guard always does, so the reader device never stays blocked).
		// Bars: readerDetachTimeouts rises by exactly 1 per timed-out detach (one detach, one timeout) and by 0 for a reader
		// that signals in time; "not handed out" = no slot for StaysHeld's 150 ms window (WARP completes any queued signal
		// within a few ms, so a free slot would show; the reader stays blocked for the whole window).
		// Negative control (first): a dead reader whose detach completes in time - no timeout, the slot comes straight back.
		// RED on the base: DetachReaderLocked releases every slot after the timeout (readerReleaseValue = 0 and the reader
		// fence dropped), so the next Upload hands the slot out while the reader's GPU may still read it.
		// Visible (round 2, blue's names): FallbackCatalog::EarlyUploadReaderDetach(N) built from the pool's
		// Stats::readerDetachTimeouts is released at N == 0 and engaged as id "early upload reader detach" with the reason
		// "early upload: reader detach timed out (N)" at N > 0 (the catalog function is pure; its sync site,
		// CaptureImpl.inl SyncEarlyUpload, is a reviewer check). While a timed-out detach is still pending on the GPU,
		// AttachReader refuses visibly (false, LastError non-empty); once the fence completed it accepts again.
		BEGIN_TEST_METHOD_ATTRIBUTE(DetachTimeoutKeepsTheSlotUntilTheReaderFenceCompletes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DetachTimeoutKeepsTheSlotUntilTheReaderFenceCompletes)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			EarlyUpload early;
			auto wide = [&early]() { const std::string err = early.LastError(); return std::wstring(err.begin(), err.end()); };
			Assert::IsTrue(early.Open(fixture.Device(), fixture.Gpu(), 1), wide().c_str());
			CComPtr<ID3D11Device> reader = ReaderDeviceOn(fixture.Device());
			CComPtr<ID3D11Device> unblocker = ReaderDeviceOn(fixture.Device());
			Assert::IsNotNull(reader.p, L"no reader device on the fixture adapter");
			Assert::IsNotNull(unblocker.p, L"no third device on the fixture adapter");
			CComPtr<ID3D11Device5> reader5, unblocker5;
			CComPtr<ID3D11DeviceContext> readerImmediate, unblockerImmediate;
			CComPtr<ID3D11DeviceContext4> readerContext, unblockerContext;
			reader->GetImmediateContext(&readerImmediate);
			unblocker->GetImmediateContext(&unblockerImmediate);
			Assert::IsTrue(SUCCEEDED(reader->QueryInterface(IID_PPV_ARGS(&reader5))) &&
				SUCCEEDED(unblocker->QueryInterface(IID_PPV_ARGS(&unblocker5))) &&
				SUCCEEDED(readerImmediate->QueryInterface(IID_PPV_ARGS(&readerContext))) &&
				SUCCEEDED(unblockerImmediate->QueryInterface(IID_PPV_ARGS(&unblockerContext))), L"D3D11.4 fences");
			// The blocker: made on the third device, opened on the reader device.
			CComPtr<ID3D11Fence> blocker, blockerOnReader;
			HANDLE blockerHandle = nullptr;
			const bool blockerMade = SUCCEEDED(unblocker5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&blocker))) &&
				SUCCEEDED(blocker->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &blockerHandle)) &&
				SUCCEEDED(reader5->OpenSharedFence(blockerHandle, IID_PPV_ARGS(&blockerOnReader)));
			if (blockerHandle)
				CloseHandle(blockerHandle);
			Assert::IsTrue(blockerMade, L"the blocker fence shared with the reader device");
			// Always lets the reader's queue go before the devices are released (also when an assert throws).
			struct Release
			{
				ID3D11DeviceContext4* context;
				ID3D11Fence* fence;
				bool done = false;
				void Now()
				{
					if (done)
						return;
					done = true;
					context->Signal(fence, 1);
					context->Flush();
				}
				~Release() { Now(); }
			} release{ unblockerContext, blocker };

			uint32_t seed = 0x51ab0e7u;
			auto next = [&seed]() { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
			const int height = 64;
			const size_t rowBytes = 1920 * 2;
			std::vector<uint8_t> frames[4];
			for (auto& f : frames) { f.resize(rowBytes * height); for (uint8_t& b : f) b = static_cast<uint8_t>(next()); }

			// 1. Negative control: a dead reader whose detach completes in time.
			Assert::IsTrue(early.AttachReader(reader), wide().c_str());
			EarlyUpload::SlotHandle a = early.Upload(frames[0].data(), rowBytes, height);
			Assert::IsTrue(a != nullptr, L"the one slot");
			Assert::IsNotNull(early.AcquireReaderShared(*a).p, wide().c_str());
			a.reset();
			const uint64_t timeoutsBefore = early.GetStats().readerDetachTimeouts;
			early.DetachReader();
			Assert::AreEqual<uint64_t>(timeoutsBefore, early.GetStats().readerDetachTimeouts,
				L"negative control: a reader that signals in time is no timeout");
			EarlyUpload::SlotHandle b = UploadWhenFree(early, frames[1], rowBytes, height);
			Assert::IsTrue(b != nullptr, L"negative control: detached in time, the slot comes back");
			const FallbackCatalog::Decision inTime = FallbackCatalog::EarlyUploadReaderDetach(early.GetStats().readerDetachTimeouts);
			Assert::AreEqual(std::string("early upload reader detach"), inTime.id);
			Assert::IsFalse(inTime.engaged, L"negative control: no timeout, no fallback entry");

			// 2. A reader that never signals in time: its queue waits on the blocker after acquiring the slot.
			Assert::IsTrue(early.AttachReader(reader), wide().c_str());
			Assert::IsNotNull(early.AcquireReaderShared(*b).p, wide().c_str());
			readerContext->Wait(blockerOnReader, 1);
			readerContext->Flush();
			b.reset();
			early.DetachReader();
			Assert::AreEqual<uint64_t>(timeoutsBefore + 1, early.GetStats().readerDetachTimeouts,
				L"the detach's bounded wait ran out once (counted)");
			Assert::IsFalse(early.HasReader(), L"the reader is detached");
			Assert::IsTrue(StaysHeld(early, frames[2], rowBytes, height),
				L"timed-out detach: the slot is not handed out before the reader's release fence completes");
			const unsigned long long timeouts = early.GetStats().readerDetachTimeouts;
			const FallbackCatalog::Decision timedOut = FallbackCatalog::EarlyUploadReaderDetach(timeouts);
			Assert::AreEqual(std::string("early upload reader detach"), timedOut.id);
			Assert::IsTrue(timedOut.engaged, L"a timed-out detach is a visible fallback entry");
			Assert::IsTrue(timedOut.reason.find("early upload: reader detach timed out (" + std::to_string(timeouts) + ")") != std::string::npos,
				std::wstring(timedOut.reason.begin(), timedOut.reason.end()).c_str());
			Assert::IsFalse(early.AttachReader(reader), L"a timed-out detach still pending on the GPU: AttachReader refuses");
			Assert::IsFalse(early.LastError().empty(), L"the refusal is visible (LastError names it)");

			// 3. The reader's queue goes on: its final release completes and the slot comes back.
			release.Now();
			EarlyUpload::SlotHandle c = UploadWhenFree(early, frames[3], rowBytes, height);
			Assert::IsTrue(c != nullptr, L"the reader's fence completed: the slot comes back");
			Assert::AreEqual<uint64_t>(timeoutsBefore + 1, early.GetStats().readerDetachTimeouts, L"no further timeout");
			Assert::IsTrue(early.AttachReader(reader), (L"the fence completed: AttachReader accepts again: " + wide()).c_str());
			early.DetachReader();
			Assert::AreEqual<uint64_t>(timeoutsBefore + 1, early.GetStats().readerDetachTimeouts, L"an idle reader detaches in time");
			c.reset();
			early.Close();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AttachReaderRefusesDeviceWithoutMultithreadProtection)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AttachReaderRefusesDeviceWithoutMultithreadProtection)
		{
			class NoMultithreadStubDevice final : public ID3D11Device
			{
			public:
				std::atomic<ULONG> refs{ 1 };
				HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
				{
					if (!ppv) return E_POINTER;
					if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11Device))
					{
						*ppv = static_cast<ID3D11Device*>(this);
						AddRef();
						return S_OK;
					}
					*ppv = nullptr;
					return E_NOINTERFACE;
				}
				ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1, std::memory_order_acq_rel) + 1; }
				ULONG STDMETHODCALLTYPE Release() override { return refs.fetch_sub(1, std::memory_order_acq_rel) - 1; }
				HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture1D**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture3D**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*, ID3D11ShaderResourceView**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource*, const D3D11_UNORDERED_ACCESS_VIEW_DESC*, ID3D11UnorderedAccessView**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*, ID3D11RenderTargetView**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource*, const D3D11_DEPTH_STENCIL_VIEW_DESC*, ID3D11DepthStencilView**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, SIZE_T, ID3D11InputLayout**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateVertexShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11GeometryShader**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void*, SIZE_T, const D3D11_SO_DECLARATION_ENTRY*, UINT, const UINT*, UINT, UINT, ID3D11ClassLinkage*, ID3D11GeometryShader**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreatePixelShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateHullShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11HullShader**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateDomainShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11DomainShader**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateComputeShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11ComputeShader**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC*, ID3D11BlendState**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC*, ID3D11DepthStencilState**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC*, ID3D11RasterizerState**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC*, ID3D11SamplerState**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC*, ID3D11Query**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC*, ID3D11Predicate**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC*, ID3D11Counter**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT, ID3D11DeviceContext**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE, REFIID, void**) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT, UINT*) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT, UINT, UINT*) override { return E_NOTIMPL; }
				void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO*) override {}
				HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC*, D3D11_COUNTER_TYPE*, UINT*, LPSTR, UINT*, LPSTR, UINT*, LPSTR, UINT*) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE, void*, UINT) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
				HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
				D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override { return D3D_FEATURE_LEVEL_11_1; }
				UINT STDMETHODCALLTYPE GetCreationFlags() override { return 0; }
				HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { return S_OK; }
				void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext** pp) override { if (pp) *pp = nullptr; }
				HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT) override { return S_OK; }
				UINT STDMETHODCALLTYPE GetExceptionMode() override { return 0; }
			};

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");

			EarlyUpload early;
			struct EarlyCloseGuard
			{
				EarlyUpload& eu;
				~EarlyCloseGuard() { eu.Close(); }
			} earlyGuard{ early };
			Assert::IsTrue(early.Open(fixture.Device(), fixture.Gpu(), 1), L"EarlyUpload::Open");

			NoMultithreadStubDevice stubDevice;
			Assert::IsFalse(early.AttachReader(&stubDevice),
				L"AttachReader must refuse a device lacking ID3D11Multithread");
			Assert::IsFalse(early.HasReader());
			const std::string err = early.LastError();
			Assert::IsTrue(err.find("no multithread protection") != std::string::npos,
				std::wstring(err.begin(), err.end()).c_str());

			// Positive control: real D3D11 reader device on same adapter attaches and detaches cleanly.
			CComPtr<ID3D11Device> realReader = ReaderDeviceOn(fixture.Device());
			Assert::IsNotNull(realReader.p, L"real D3D11 reader device");
			Assert::IsTrue(early.AttachReader(realReader), L"real D3D11 reader must attach cleanly");
			Assert::IsTrue(early.HasReader());
			early.DetachReader();
			Assert::IsFalse(early.HasReader());
		}
	};
}
