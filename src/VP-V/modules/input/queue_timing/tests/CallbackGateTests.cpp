// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P10-8 (fix C F2): the capture / file callback gate. A callback that entered keeps the owner's CloseAndDrain
// waiting until it leaves; after CloseAndDrain no callback enters until Open. The stress test plays the renderer:
// a "capture thread" reads a heap object inside Uses while the owner closes, frees, rebuilds and reopens it
// (doc 59 section 5.3 CaptureExtensionLifetimeTests form, 1e5 iterations). CPU only.
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/input/queue_timing/CallbackGate.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(CallbackGateTests)
	{
	public:
		TEST_METHOD(ClosedGateRefusesAndOpenGateAdmits)
		{
			Vpv::Ingress::CallbackGate gate;
			{
				Vpv::Ingress::CallbackGate::Use use(gate);
				Assert::IsTrue(static_cast<bool>(use));
				Assert::AreEqual(1, gate.Active());
			}
			Assert::AreEqual(0, gate.Active());
			gate.CloseAndDrain();
			{
				Vpv::Ingress::CallbackGate::Use use(gate);
				Assert::IsFalse(static_cast<bool>(use));
				Assert::AreEqual(0, gate.Active(), L"a refused use leaves no count");
			}
			gate.Open();
			Vpv::Ingress::CallbackGate::Use use(gate);
			Assert::IsTrue(static_cast<bool>(use));
		}

		TEST_METHOD(DrainWaitsForTheCallbackInside)
		{
			Vpv::Ingress::CallbackGate gate;
			std::atomic<bool> inside{ false }, release{ false }, drained{ false };
			struct ScopedGateThreads
			{
				std::atomic<bool>& rel;
				std::thread callback;
				std::thread owner;
				~ScopedGateThreads()
				{
					rel.store(true, std::memory_order_release);
					if (callback.joinable()) callback.join();
					if (owner.joinable()) owner.join();
				}
			} threads{ release };
			threads.callback = std::thread([&]
			{
				Vpv::Ingress::CallbackGate::Use use(gate);
				inside.store(true, std::memory_order_release);
				while (!release.load(std::memory_order_acquire))
					std::this_thread::yield();
			});
			const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (!inside.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < startDeadline)
				std::this_thread::yield();
			Assert::IsTrue(inside.load(std::memory_order_acquire), L"callback must enter gate within 5 s");
			threads.owner = std::thread([&] { gate.CloseAndDrain(); drained.store(true, std::memory_order_release); });
			const auto closeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (!gate.Closed() && std::chrono::steady_clock::now() < closeDeadline)
				std::this_thread::yield();
			Assert::IsTrue(gate.Closed(), L"owner must enter CloseAndDrain and mark gate closed within 5 s");
			for (int i = 0; i < 256; ++i)
				std::this_thread::yield();
			Assert::AreEqual(1, gate.Active(), L"callback must still be active inside gate");
			Assert::IsFalse(drained.load(std::memory_order_acquire), L"the owner waits while a callback is inside");
			release.store(true, std::memory_order_release);
			threads.callback.join();
			threads.owner.join();
			Assert::IsTrue(drained.load(std::memory_order_acquire));
			Assert::AreEqual(0, gate.Active(), L"drained gate has zero active callbacks");
			{
				Vpv::Ingress::CallbackGate::Use postDrain(gate);
				Assert::IsFalse(static_cast<bool>(postDrain), L"post-drain Use must be refused while gate remains closed");
			}
		}

		TEST_METHOD(OwnerFreeingTheStateNeverRacesACallback)
		{
			struct State { std::atomic<int> alive{ 0x5eed }; };
			Vpv::Ingress::CallbackGate gate;
			std::shared_ptr<State> holder = std::make_shared<State>();
			State* raw = holder.get();   // what the callback reads (no ownership, as m_impl-> today)
			std::atomic<State*> current{ raw };
			std::atomic<bool> ready{ false };
			std::atomic<bool> stop{ false };
			std::atomic<int> entries{ 0 };
			std::atomic<int> bad{ 0 };
			struct ScopedCaptureThread
			{
				Vpv::Ingress::CallbackGate& g;
				std::atomic<bool>& stopFlag;
				std::thread th;
				~ScopedCaptureThread()
				{
					stopFlag.store(true, std::memory_order_release);
					g.Open();
					if (th.joinable()) th.join();
				}
			} captureGuard{ gate, stop };
			captureGuard.th = std::thread([&]
			{
				ready.store(true, std::memory_order_release);
				while (!stop.load(std::memory_order_acquire))
				{
					Vpv::Ingress::CallbackGate::Use use(gate);
					if (!use)
						continue;
					entries.fetch_add(1);
					State* s = current.load();
					if (!s || s->alive.load() != 0x5eed)
						bad.fetch_add(1);
				}
			});
			while (!ready.load(std::memory_order_acquire))
				std::this_thread::yield();
			for (int i = 0; i < 100000; ++i)
			{
				gate.CloseAndDrain();
				current.store(nullptr);
				holder->alive.store(0);   // "freed"
				holder = std::make_shared<State>();
				current.store(holder.get());
				gate.Open();
			}
			stop.store(true, std::memory_order_release);
			captureGuard.th.join();
			Assert::IsTrue(entries.load() > 0, L"capture callback must enter the gate at least once");
			Assert::AreEqual(0, bad.load(), L"no callback ever saw a freed or missing state");
		}
	};
}
