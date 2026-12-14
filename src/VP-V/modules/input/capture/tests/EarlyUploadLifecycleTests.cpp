// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Red-First adversarial tests for EarlyUpload lifecycle & concurrency defects:
//   - S1-B1: EarlyUpload::Open() holds non-recursive std::mutex lifecycle and previously called Close()
//            (which re-locks lifecycle) on init failure -> guaranteed render-thread self-deadlock.
//   - S1-H3: EarlyUpload::LastError() must return std::string by value under lock (not const std::string&),
//            and poolId / error must be race-safe across concurrent Open/Close/AttachReader/AcquireReader/UsedReader.
// Pure CPU (no GPU fixture / no D3D11 runtime device created).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/input/capture/EarlyUpload.h>
#include <VP-V/modules/drive/led_measure/NativeReadback.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		// Minimal COM stub for ID3D11Device (pure CPU, no GPU created).
		// Owned by std::shared_ptr so AddRef/Release track COM refcount without self-deletion,
		// keeping detached pre-fix deadlock probes free of UAF on watchdog timeout.
		class StubNoContextD3D11Device final : public ID3D11Device
		{
		public:
			std::atomic<ULONG> comRefs{ 1 };
			std::atomic<int> getImmediateContextCalls{ 0 };

			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
			{
				if (!ppvObject)
					return E_POINTER;
				if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11Device))
				{
					*ppvObject = static_cast<ID3D11Device*>(this);
					AddRef();
					return S_OK;
				}
				*ppvObject = nullptr;
				return E_NOINTERFACE;
			}
			ULONG STDMETHODCALLTYPE AddRef() override { return comRefs.fetch_add(1, std::memory_order_acq_rel) + 1; }
			ULONG STDMETHODCALLTYPE Release() override { return comRefs.fetch_sub(1, std::memory_order_acq_rel) - 1; }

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
			D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override { return D3D_FEATURE_LEVEL_11_0; }
			UINT STDMETHODCALLTYPE GetCreationFlags() override { return 0; }
			HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { return S_OK; }
			void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext** ppImmediateContext) override
			{
				getImmediateContextCalls.fetch_add(1, std::memory_order_relaxed);
				if (ppImmediateContext)
					*ppImmediateContext = nullptr;
			}
			HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT) override { return E_NOTIMPL; }
			UINT STDMETHODCALLTYPE GetExceptionMode() override { return 0; }
		};

		struct WatchdogState
		{
			std::mutex m;
			std::condition_variable cv;
			bool finished = false;
			bool openResult = true;
			bool threwSystemError = false;
			std::string exceptionWhat;
		};
	}

	TEST_CLASS(EarlyUploadLifecycleTests)
	{
	public:
		// S1-B1: EarlyUpload::Open() failure after acquiring lifecycle mutex must clean up via CloseLocked()
		// without self-deadlocking, release its renderDevice COM reference, preserve the descriptive LastError(),
		// and leave lifecycle unlocked for subsequent Close()/Open() calls.
		TEST_METHOD(OpenInitFailureCleansUpWithoutSelfDeadlock)
		{
			auto uploader = std::make_shared<EarlyUpload>();
			auto stubDevice = std::make_shared<StubNoContextD3D11Device>();
			// Non-null sentinel pl_gpu (never dereferenced when entries is empty and Open fails before MakeTexture).
			const pl_gpu sentinelGpu = reinterpret_cast<pl_gpu>(uintptr_t(0x1));

			// 1. Pre-lock argument-validation control (does not call CloseLocked): returns false immediately.
			Assert::IsFalse(uploader->Open(nullptr, nullptr, 0));
			Assert::IsFalse(uploader->IsOpen());
			Assert::AreEqual(std::string("no render device"), std::string(uploader->LastError()));
			Assert::IsFalse(uploader->Open(stubDevice.get(), sentinelGpu, 0));
			Assert::AreEqual(0, stubDevice->getImmediateContextCalls.load());
			Assert::AreEqual(ULONG(1), stubDevice->comRefs.load());

			// 2. S1-B1 failure path: valid args -> acquires lifecycle mutex -> renderDevice->GetImmediateContext returns null
			// -> hits the error cleanup branch (pre-fix calls Close() which re-locks lifecycle -> self-deadlock!).
			auto state = std::make_shared<WatchdogState>();
			std::thread worker([uploader, stubDevice, sentinelGpu, state]()
			{
				bool res = true;
				bool threw = false;
				std::string what;
				try
				{
					res = uploader->Open(stubDevice.get(), sentinelGpu, 4);
				}
				catch (const std::system_error& e)
				{
					threw = true;
					what = e.what();
				}
				{
					std::lock_guard<std::mutex> g(state->m);
					state->openResult = res;
					state->threwSystemError = threw;
					state->exceptionWhat = what;
					state->finished = true;
				}
				state->cv.notify_one();
			});

			bool completed = false;
			{
				std::unique_lock<std::mutex> lk(state->m);
				completed = state->cv.wait_for(lk, std::chrono::seconds(2), [&]() { return state->finished; });
			}
			if (!completed)
			{
				// Detach with shared_ptr owners captured inside worker so the pre-fix deadlocked thread
				// cannot cause stack-UAF before vstest records this failure cleanly.
				worker.detach();
				Assert::Fail(L"S1-B1: EarlyUpload::Open() deadlocked on init failure (re-locked non-recursive lifecycle mutex via Close())");
			}
			worker.join();

			Assert::IsFalse(state->threwSystemError,
				std::wstring(state->exceptionWhat.begin(), state->exceptionWhat.end()).c_str());
			Assert::IsFalse(state->openResult, L"Open must return false when render context has no D3D11.4 fences");
			Assert::IsFalse(uploader->IsOpen(), L"failed Open must leave pool closed");
			Assert::AreEqual(1, stubDevice->getImmediateContextCalls.load(),
				L"Open must have reached GetImmediateContext before failing");

			// Verify CloseLocked() actually released renderDevice (catches a broken fix that merely deletes Close()).
			Assert::AreEqual(ULONG(1), stubDevice->comRefs.load(),
				L"CloseLocked() on Open failure must release the renderDevice COM reference (zero leak)");

			// Verify descriptive LastError() is preserved across CloseLocked().
			const std::string err = uploader->LastError();
			Assert::IsFalse(err.empty(), L"failed Open must preserve a non-empty LastError()");
			Assert::IsTrue(err.find("fences") != std::string::npos,
				std::wstring(err.begin(), err.end()).c_str());

			// Verify lifecycle mutex is unlocked and uploader remains reusable.
			uploader->Close();
			Assert::IsFalse(uploader->Open(nullptr, nullptr, 0));
			Assert::AreEqual(std::string("no render device"), std::string(uploader->LastError()));
		}

		// S1-H3: EarlyUpload::LastError() must return std::string by value under lock (never a racy reference to
		// member `error`), and concurrent Open/AttachReader/Close vs AcquireReader/UsedReader/LastError must stay race-free.
		TEST_METHOD(LastErrorReturnsByValueAndConcurrentLifecycleReadsAreSafe)
		{
			// Runtime contract check (compiles both pre-fix and post-fix; fails pre-fix when LastError returns const std::string&).
			constexpr bool lastErrorReturnsByValue =
				!std::is_reference<decltype(std::declval<const EarlyUpload&>().LastError())>::value;
			Assert::IsTrue(lastErrorReturnsByValue,
				L"S1-H3: EarlyUpload::LastError() must return std::string by value under lock, not a reference to member error");

			EarlyUpload early;
			EarlyUpload::Slot dummySlot{ &early, 1, 0, 1 };
			std::atomic<bool> readerReady{ false };
			std::atomic<bool> stop{ false };
			std::atomic<uint64_t> readerIters{ 0 };
			std::atomic<int> badErrorObserved{ 0 };
			std::atomic<int> unexpectedNonNull{ 0 };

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

			readerGuard.th = std::thread([&]()
			{
				readerReady.store(true, std::memory_order_release);
				while (!stop.load(std::memory_order_acquire))
				{
					if (early.AcquireReader(dummySlot) != nullptr)
						unexpectedNonNull.fetch_add(1, std::memory_order_relaxed);
					early.UsedReader(dummySlot);
					const std::string err = early.LastError();
					if (!err.empty()
						&& err != "no render device"
						&& err != "no pool or no reader device")
					{
						badErrorObserved.fetch_add(1, std::memory_order_relaxed);
					}
					readerIters.fetch_add(1, std::memory_order_relaxed);
				}
			});
			while (!readerReady.load(std::memory_order_acquire))
				std::this_thread::yield();

			for (int i = 0; i < 2000; ++i)
			{
				Assert::IsFalse(early.Open(nullptr, nullptr, 0));
				Assert::IsFalse(early.AttachReader(nullptr));
				early.Close();
			}

			readerGuard.Join();

			Assert::IsTrue(readerIters.load() > 0u,
				L"reader thread must execute concurrently with Open/AttachReader/Close stress loop");
			Assert::AreEqual(0, badErrorObserved.load(), L"every concurrent LastError() snapshot must be a valid complete message");
			Assert::AreEqual(0, unexpectedNonNull.load(), L"closed pool must never return a texture from AcquireReader");

			Assert::IsFalse(early.Open(nullptr, nullptr, 0));
			Assert::AreEqual(std::string("no render device"), std::string(early.LastError()));
			Assert::IsFalse(early.AttachReader(nullptr));
			Assert::AreEqual(std::string("no pool or no reader device"), std::string(early.LastError()));
		}
	};

	TEST_CLASS(EarlyUploadEmergencyValveTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(EmergencyShutdownLatchesPoolRefusesReopenUntilReset)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EmergencyShutdownLatchesPoolRefusesReopenUntilReset)
		{
			EarlyUpload early;
			auto stubDevice = std::make_shared<StubNoContextD3D11Device>();
			const pl_gpu sentinelHandle = reinterpret_cast<pl_gpu>(uintptr_t(0x1));

			Assert::AreEqual<size_t>(0u, early.AllocatedBytes());
			Assert::IsFalse(early.IsEmergencyLatched());
			Assert::IsTrue(early.EmergencyLatchReason().empty());

			// First trip transitions unlatched -> latched (returns true) even while closed.
			const std::string customReason = "DXGI usage 96% >= 95% ceiling";
			Assert::IsTrue(early.TripEmergencyShutdown(customReason));
			Assert::IsTrue(early.IsEmergencyLatched());
			Assert::AreEqual(customReason, early.EmergencyLatchReason());
			Assert::AreEqual(customReason, early.LastError());

			// Idempotent repeat trip preserves the initial reason.
			Assert::IsFalse(early.TripEmergencyShutdown("ignored second reason"));
			Assert::AreEqual(customReason, early.EmergencyLatchReason());

			// Open() must refuse immediately while latched without touching the render device.
			Assert::IsFalse(early.Open(stubDevice.get(), sentinelHandle, 4));
			Assert::IsFalse(early.IsOpen());
			Assert::AreEqual(0, stubDevice->getImmediateContextCalls.load());
			Assert::AreEqual(ULONG(1), stubDevice->comRefs.load());
			Assert::AreEqual(customReason, early.LastError());

			// Routine Close() must NOT clear the session emergency latch.
			early.Close();
			Assert::IsTrue(early.IsEmergencyLatched());
			Assert::AreEqual(customReason, early.EmergencyLatchReason());

			// Explicit ResetEmergencyLatch() on mode/device reset clears the latch, and empty reason uses default text.
			early.ResetEmergencyLatch();
			Assert::IsFalse(early.IsEmergencyLatched());
			Assert::IsTrue(early.EmergencyLatchReason().empty());

			Assert::IsTrue(early.TripEmergencyShutdown(std::string()));
			Assert::IsTrue(early.IsEmergencyLatched());
			Assert::AreEqual(std::string("emergency VRAM valve latched off for session"),
				early.EmergencyLatchReason());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ConcurrentAcquireUsedAndEmergencyLatchStayRaceSafe)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ConcurrentAcquireUsedAndEmergencyLatchStayRaceSafe)
		{
			EarlyUpload early;
			EarlyUpload::Slot dummySlot{ &early, 1, 0, 1 };
			std::atomic<bool> workerReady{ false };
			std::atomic<bool> stop{ false };
			std::atomic<uint64_t> workerIters{ 0 };
			std::atomic<int> unexpectedAcquire{ 0 };

			struct WorkerJoinGuard
			{
				std::atomic<bool>& stopFlag;
				std::thread th;
				~WorkerJoinGuard()
				{
					stopFlag.store(true, std::memory_order_release);
					if (th.joinable()) th.join();
				}
			} workerGuard{ stop };
			workerGuard.th = std::thread([&]()
			{
				workerReady.store(true, std::memory_order_release);
				while (!stop.load(std::memory_order_acquire))
				{
					if (early.Acquire(dummySlot) != nullptr)
						unexpectedAcquire.fetch_add(1, std::memory_order_relaxed);
					early.Used(dummySlot);
					const size_t bytes = early.AllocatedBytes();
					if (bytes != 0u)
						unexpectedAcquire.fetch_add(1, std::memory_order_relaxed);
					(void)early.IsEmergencyLatched();
					(void)early.EmergencyLatchReason();
					(void)early.LastError();
					workerIters.fetch_add(1, std::memory_order_relaxed);
				}
			});

			while (!workerReady.load(std::memory_order_acquire))
				std::this_thread::yield();

			for (int i = 0; i < 1500; ++i)
			{
				early.TripEmergencyShutdown("pressure trip");
				Assert::IsFalse(early.Open(nullptr, nullptr, 0));
				early.Close();
				early.ResetEmergencyLatch();
			}

			stop.store(true, std::memory_order_release);
			workerGuard.th.join();

			Assert::IsTrue(workerIters.load() > 0u);
			Assert::AreEqual(0, unexpectedAcquire.load());
			Assert::IsFalse(early.IsEmergencyLatched());
		}
	};

	TEST_CLASS(EarlyUploadFenceFlushWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(UsedFlushesReleaseFenceForImmediateSlotReuseAndEmergencyShutdownFreesPool)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(UsedFlushesReleaseFenceForImmediateSlotReuseAndEmergencyShutdownFreesPool)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");

			EarlyUpload early;
			Assert::IsTrue(early.Open(fixture.Device(), fixture.Gpu(), 1),
				ExtendedRangeGpuProbe::ToWide("EarlyUpload::Open failed: " + early.LastError()).c_str());
			Assert::AreEqual<size_t>(0u, early.AllocatedBytes());

			constexpr size_t kRowBytes = 256;
			constexpr int kHeight = 16;
			constexpr size_t kFrameBytes = kRowBytes * static_cast<size_t>(kHeight);
			std::vector<uint8_t> frame0(kFrameBytes, 0x3Cu);
			std::vector<uint8_t> frame1(kFrameBytes, 0xA5u);

			EarlyUpload::SlotHandle slot0 = early.Upload(frame0.data(), kRowBytes, kHeight);
			Assert::IsTrue(slot0 != nullptr, L"initial upload into 1-slot pool must succeed");
			Assert::AreEqual(kFrameBytes, early.AllocatedBytes());

			// Negative control: while slot0 is still held, the 1-slot pool refuses a second upload.
			Assert::IsTrue(early.Upload(frame1.data(), kRowBytes, kHeight) == nullptr);
			Assert::AreEqual<uint64_t>(1ull, early.GetStats().noFreeHeld);

			// Acquire + Used signals releasedFenceR AND flushes renderContext immediately (Input P0-1)
			// without needing any subsequent render work or pl_gpu_finish on the render device.
			EarlyUpload::Slot* raw0 = static_cast<EarlyUpload::Slot*>(slot0.get());
			pl_tex acquired = early.Acquire(*raw0);
			Assert::IsNotNull(acquired, L"Acquire on render device must open shared texture");
			early.Used(*raw0);
			slot0.reset();

			EarlyUpload::SlotHandle slot1;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
			while (!slot1 && std::chrono::steady_clock::now() < deadline)
			{
				slot1 = early.Upload(frame1.data(), kRowBytes, kHeight);
				if (!slot1)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			Assert::IsTrue(slot1 != nullptr, L"Used() must flush releasedFenceR so uploadDevice can reuse the slot");
			Assert::AreEqual(kFrameBytes, early.AllocatedBytes());

			// Emergency shutdown on an open pool returns true, releases all pool textures (AllocatedBytes == 0),
			// and blocks Open() until ResetEmergencyLatch().
			Assert::IsTrue(early.TripEmergencyShutdown("VRAM pressure >= 95%"));
			Assert::IsFalse(early.IsOpen());
			Assert::AreEqual<size_t>(0u, early.AllocatedBytes());
			Assert::IsTrue(early.IsEmergencyLatched());
			slot1.reset();

			Assert::IsFalse(early.Open(fixture.Device(), fixture.Gpu(), 1),
				L"latched pool must refuse Open() while emergencyLatched is set");
			early.ResetEmergencyLatch();
			Assert::IsTrue(early.Open(fixture.Device(), fixture.Gpu(), 1),
				L"ResetEmergencyLatch() must allow re-opening the pool");
			early.Close();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AcquireQuietAwareDefersFenceWaitAndUsedUntilDeferredCopiesFlush)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AcquireQuietAwareDefersFenceWaitAndUsedUntilDeferredCopiesFlush)
		{
			struct DeferredCopiesGuard
			{
				DeferredCopiesGuard() { LedDrive::DeferredCopies::ForThisThread().Flush(); }
				~DeferredCopiesGuard() { LedDrive::DeferredCopies::ForThisThread().Flush(); }
			} deferredGuard;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");

			EarlyUpload early;
			struct EarlyCloseGuard
			{
				EarlyUpload& eu;
				~EarlyCloseGuard() { eu.Close(); }
			} earlyGuard{ early };
			Assert::IsTrue(early.Open(fixture.Device(), fixture.Gpu(), 1),
				ExtendedRangeGpuProbe::ToWide("EarlyUpload::Open failed: " + early.LastError()).c_str());

			constexpr size_t kRowBytes = 256;
			constexpr int kHeight = 16;
			constexpr size_t kFrameBytes = kRowBytes * static_cast<size_t>(kHeight);
			std::vector<uint8_t> frame0(kFrameBytes, 0x2Au);
			std::vector<uint8_t> frame1(kFrameBytes, 0x7Bu);

			EarlyUpload::SlotHandle slot0 = early.Upload(frame0.data(), kRowBytes, kHeight);
			Assert::IsTrue(slot0 != nullptr, L"initial upload into 1-slot pool must succeed");
			EarlyUpload::Slot* raw0 = slot0.get();

			auto& deferred = LedDrive::DeferredCopies::ForThisThread();
			deferred.Arm();
			Assert::IsTrue(deferred.Armed());

			// Unretired upload fence while armed: AcquireQuietAware returns nullptr and sets pending = true.
			EarlyUpload::Slot unretiredSlot = *raw0;
			unretiredSlot.uploadValue = raw0->uploadValue + 1000ull;
			bool pending = false;
			pl_tex unretiredTex = early.AcquireQuietAware(unretiredSlot, &pending);
			Assert::IsNull(unretiredTex, L"unretired fence under armed DeferredCopies must return nullptr");
			Assert::IsTrue(pending, L"unretired fence under armed DeferredCopies must set pending = true");

			// Negative control: disarmed AcquireQuietAware falls back to Acquire() and returns non-null pl_tex.
			deferred.Flush();
			Assert::IsFalse(deferred.Armed());
			bool disarmedPending = true;
			pl_tex disarmedTex = early.AcquireQuietAware(*raw0, &disarmedPending);
			Assert::IsNotNull(disarmedTex, L"disarmed AcquireQuietAware must return non-null pl_tex");
			Assert::IsFalse(disarmedPending, L"disarmed AcquireQuietAware must clear pending");

			// Arm DeferredCopies again, wait for real upload fence retirement, then verify deferred Used() holds slot until Flush().
			deferred.Arm();
			pl_tex quietTex = nullptr;
			const auto retireDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
			while (!quietTex && std::chrono::steady_clock::now() < retireDeadline)
			{
				pending = false;
				quietTex = early.AcquireQuietAware(*raw0, &pending);
				if (!quietTex)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			Assert::IsNotNull(quietTex, L"retired upload fence under armed DeferredCopies must return wrapped pl_tex");
			Assert::IsFalse(pending);

			early.Used(*raw0);
			slot0.reset();
			Assert::AreEqual<size_t>(1u, deferred.Pending(), L"Used() while armed must defer release signal into DeferredCopies");

			// Same-input negative control: before Flush(), the 1-slot pool refuses a new upload (noFreeGpu >= 1).
			Assert::IsTrue(early.Upload(frame1.data(), kRowBytes, kHeight) == nullptr,
				L"1-slot pool must remain busy before DeferredCopies::Flush()");
			Assert::IsTrue(early.GetStats().noFreeGpu >= 1ull, L"deferred release must account under noFreeGpu");

			const size_t flushed = deferred.Flush();
			Assert::AreEqual<size_t>(1u, flushed, L"Flush() must issue the deferred release signal");
			Assert::AreEqual<size_t>(0u, deferred.Pending());

			EarlyUpload::SlotHandle slot1;
			const auto reuseDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
			while (!slot1 && std::chrono::steady_clock::now() < reuseDeadline)
			{
				slot1 = early.Upload(frame1.data(), kRowBytes, kHeight);
				if (!slot1)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			Assert::IsTrue(slot1 != nullptr, L"Flush() must signal releasedFenceR so the 1-slot pool can be reused");

			// Close() before Flush() expires quietAlive safely with zero UAF when Flush() runs afterwards.
			deferred.Arm();
			EarlyUpload::Slot* raw1 = slot1.get();
			pl_tex quietTex1 = nullptr;
			const auto retireDeadline1 = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
			while (!quietTex1 && std::chrono::steady_clock::now() < retireDeadline1)
			{
				quietTex1 = early.AcquireQuietAware(*raw1, &pending);
				if (!quietTex1)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			Assert::IsNotNull(quietTex1);
			early.Used(*raw1);
			slot1.reset();
			Assert::AreEqual<size_t>(1u, deferred.Pending());

			early.Close();
			Assert::IsFalse(early.IsOpen());
			const size_t postCloseFlushed = deferred.Flush();
			Assert::AreEqual<size_t>(0u, postCloseFlushed, L"Close() before Flush() must expire quietAlive so thunk is not invoked");
			Assert::AreEqual<size_t>(0u, deferred.Pending());
		}
	};
}
