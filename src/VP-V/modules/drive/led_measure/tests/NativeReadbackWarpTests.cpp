// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// LedDrive::NativeTexReadback on the libplacebo WARP device (VP_TEST_GPU=hardware for a real GPU):
// Create, Queue, poll until the staging copy is Ready without ever blocking, Read matches the
// source exactly; a queued slot is reusable; an error HRESULT other than DXGI_ERROR_WAS_STILL_DRAWING
// is reported as Failed (not as a copy that is still pending) until the slot is queued again.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/drive/led_measure/NativeReadback.h>

#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		std::vector<float> Known(int w, int h, int salt)
		{
			std::vector<float> v(static_cast<size_t>(w) * static_cast<size_t>(h));
			for (size_t i = 0; i < v.size(); ++i)
				v[i] = static_cast<float>(static_cast<int>((i * 53 + static_cast<size_t>(salt) * 17) % 997) - 400) * 0.125f;
			return v;
		}

		// Polls (never waits inside a call) until the slot is Ready; false on Failed or after about 5 s.
		bool WaitReady(LedDrive::NativeTexReadback& rb, int slot)
		{
			for (int i = 0; i < 5000; ++i)
			{
				const LedDrive::ReadState state = rb.Poll(slot);
				if (state == LedDrive::ReadState::Ready)
					return true;
				if (state == LedDrive::ReadState::Failed)
					return false;
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			return false;
		}
	}

	TEST_CLASS(NativeReadbackWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(QueuedCopyBecomesReadyAndReadsBackTheSourceExactly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(QueuedCopyBecomesReadyAndReadsBackTheSourceExactly)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int w = 13, h = 5;
			LedDrive::NativeTexReadback rb;
			Assert::IsTrue(rb.Create(gpu, 2, w, h, DXGI_FORMAT_R32_FLOAT), L"Create");
			Assert::IsTrue(rb.Active() && rb.Slots() == 2);
			Assert::IsNotNull(rb.Target(0));
			ID3D11DeviceContext* ctx = nullptr;
			pl_d3d11_get(gpu)->device->GetImmediateContext(&ctx);
			Assert::IsNotNull(ctx);

			// Slot 0: Queue, Poll until Ready, Read. The first Poll may be Pending; none may be Failed.
			const std::vector<float> a = Known(w, h, 1);
			ctx->UpdateSubresource(rb.Texture(0), 0, nullptr, a.data(), static_cast<UINT>(w * sizeof(float)), 0);
			rb.Queue(0);
			Assert::IsTrue(WaitReady(rb, 0), L"slot 0 never became Ready");
			Assert::IsTrue(rb.Ready(0), L"a Ready slot stays Ready until it is read");
			std::vector<float> got(a.size(), -1.0f);
			Assert::IsTrue(rb.Read(0, got.data(), static_cast<size_t>(w) * sizeof(float), h), L"Read after Ready");
			Assert::IsTrue(std::memcmp(a.data(), got.data(), a.size() * sizeof(float)) == 0, L"slot 0 differs from the source");
			Assert::IsFalse(rb.Failed(), L"no error expected");

			// Slot 1: Read without a prior Poll (the Read maps for itself, false while pending).
			const std::vector<float> b = Known(w, h, 2);
			ctx->UpdateSubresource(rb.Texture(1), 0, nullptr, b.data(), static_cast<UINT>(w * sizeof(float)), 0);
			rb.Queue(1);
			std::vector<float> gotB(b.size(), -1.0f);
			bool read = false;
			for (int i = 0; i < 5000 && !read; ++i)
			{
				read = rb.Read(1, gotB.data(), static_cast<size_t>(w) * sizeof(float), h);
				if (!read) std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			Assert::IsTrue(read, L"slot 1 never read");
			Assert::IsTrue(std::memcmp(b.data(), gotB.data(), b.size() * sizeof(float)) == 0, L"slot 1 differs from the source");

			// Reuse: slot 0 again with other data; a Ready slot queued again (mapping dropped) shows the new copy.
			const std::vector<float> c = Known(w, h, 3);
			ctx->UpdateSubresource(rb.Texture(0), 0, nullptr, c.data(), static_cast<UINT>(w * sizeof(float)), 0);
			rb.Queue(0);
			Assert::IsTrue(WaitReady(rb, 0), L"slot 0 (second round)");
			rb.Queue(0);   // queued again while Ready and unread: the held mapping is dropped first
			Assert::IsTrue(WaitReady(rb, 0), L"slot 0 (queued over a held mapping)");
			Assert::IsTrue(rb.Read(0, got.data(), static_cast<size_t>(w) * sizeof(float), h));
			Assert::IsTrue(std::memcmp(c.data(), got.data(), c.size() * sizeof(float)) == 0, L"slot 0 second round differs");

			// Out-of-range slots are never ready and never crash.
			Assert::IsTrue(rb.Poll(-1) == LedDrive::ReadState::Pending && rb.Poll(2) == LedDrive::ReadState::Pending);
			Assert::IsFalse(rb.Read(7, got.data(), 4, 1));

			ctx->Release();
			rb.Release(gpu);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AnErrorOtherThanStillDrawingIsFailedNotPending)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AnErrorOtherThanStillDrawingIsFailedNotPending)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int w = 8, h = 4;
			LedDrive::NativeTexReadback rb;
			Assert::IsTrue(rb.Create(gpu, 1, w, h, DXGI_FORMAT_R32_FLOAT), L"Create");
			ID3D11DeviceContext* ctx = nullptr;
			pl_d3d11_get(gpu)->device->GetImmediateContext(&ctx);
			Assert::IsNotNull(ctx);
			const std::vector<float> a = Known(w, h, 5);
			ctx->UpdateSubresource(rb.Texture(0), 0, nullptr, a.data(), static_cast<UINT>(w * sizeof(float)), 0);
			rb.Queue(0);
			Assert::IsTrue(WaitReady(rb, 0));
			rb.Discard(0);   // the copy is complete and unmapped

			// Map the staging copy from outside: the readback's own Map is now an invalid call (not "still drawing").
			D3D11_MAPPED_SUBRESOURCE outside{};
			Assert::IsTrue(SUCCEEDED(ctx->Map(rb.Staging(0), 0, D3D11_MAP_READ, 0, &outside)), L"outside map");
			const LedDrive::ReadState state = rb.Poll(0);
			Assert::IsTrue(state == LedDrive::ReadState::Failed, L"an invalid Map must be Failed, not Pending");
			Assert::IsTrue(rb.Failed() && rb.LastError() != DXGI_ERROR_WAS_STILL_DRAWING, L"the HRESULT is recorded");
			Assert::IsTrue(rb.Poll(0) == LedDrive::ReadState::Failed, L"the failure latches for the slot");
			std::vector<float> got(a.size(), -1.0f);
			Assert::IsFalse(rb.Read(0, got.data(), static_cast<size_t>(w) * sizeof(float), h), L"no Read of a failed slot");
			ctx->Unmap(rb.Staging(0), 0);

			// Queued again, the slot starts a new round and reads back exactly.
			rb.Queue(0);
			Assert::IsTrue(WaitReady(rb, 0), L"the slot recovers after a new Queue");
			Assert::IsTrue(rb.Read(0, got.data(), static_cast<size_t>(w) * sizeof(float), h));
			Assert::IsTrue(std::memcmp(a.data(), got.data(), a.size() * sizeof(float)) == 0);

			ctx->Release();
			rb.Release(gpu);
		}
	};
}
