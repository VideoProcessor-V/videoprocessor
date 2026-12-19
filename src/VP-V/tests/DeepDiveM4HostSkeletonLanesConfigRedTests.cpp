// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Track M4 Deep-Dive Adversarial Audit — Additive Red-Team Tests (commit 13bd75b8b).
// Targets pure-CPU, header-only contracts across Core Lanes, Scheduler, OnePole,
// EarlyUploadWorkerQueue, and VpvSidecarRpcWire.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <ConfigurationRpcProtocol.h>
#include <VP-V/core/GapScheduler.h>
#include <VP-V/core/OnePole.h>
#include <VP-V/core/SchedulerContract.h>
#include <VP-V/modules/control/config/VpvSidecarRpcWire.h>
#include <VP-V/modules/input/capture/EarlyUploadWorkerQueue.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace DeepDiveM4RedTests
{
	namespace
	{
		class FakeGapWork : public VpSkeleton::IGapWork
		{
		public:
			FakeGapWork(uint16_t id, uint32_t predictUs)
				: m_id(id), m_predictUs(predictUs)
			{
			}

			VpSkeleton::GapClass Class() const override { return VpSkeleton::GapClass::LaneCompute; }
			uint16_t Id() const override { return m_id; }
			bool HasWork() const override { return !m_ran; }
			uint32_t PredictUs() const override { return m_predictUs; }
			void RunChunk(uint32_t) override { m_ran = true; }

		private:
			uint16_t m_id;
			uint32_t m_predictUs;
			bool m_ran = false;
		};

		struct LifetimeTrackedJob
		{
			std::shared_ptr<std::atomic<int>> liveCount;
			const void* owner = nullptr;
			bool active = false;

			LifetimeTrackedJob() = default;
			LifetimeTrackedJob(std::shared_ptr<std::atomic<int>> count, const void* own)
				: liveCount(std::move(count)), owner(own), active(true)
			{
				if (liveCount)
					liveCount->fetch_add(1, std::memory_order_relaxed);
			}
			LifetimeTrackedJob(const LifetimeTrackedJob& other)
				: liveCount(other.liveCount), owner(other.owner), active(other.active)
			{
				if (active && liveCount)
					liveCount->fetch_add(1, std::memory_order_relaxed);
			}
			LifetimeTrackedJob(LifetimeTrackedJob&& other) noexcept
				: liveCount(std::move(other.liveCount)), owner(other.owner), active(other.active)
			{
				other.active = false;
			}
			LifetimeTrackedJob& operator=(const LifetimeTrackedJob& other)
			{
				if (this == &other)
					return *this;
				Release();
				liveCount = other.liveCount;
				owner = other.owner;
				active = other.active;
				if (active && liveCount)
					liveCount->fetch_add(1, std::memory_order_relaxed);
				return *this;
			}
			LifetimeTrackedJob& operator=(LifetimeTrackedJob&& other) noexcept
			{
				if (this == &other)
					return *this;
				Release();
				liveCount = std::move(other.liveCount);
				owner = other.owner;
				active = other.active;
				other.active = false;
				return *this;
			}
			~LifetimeTrackedJob()
			{
				Release();
			}

		private:
			void Release()
			{
				if (active && liveCount)
				{
					// Deliberate hold during destruction so pre-fix WaitIdle() returning before
					// `job = JobT{}` deterministically observes liveCount > 0.
					std::this_thread::sleep_for(std::chrono::milliseconds(15));
					liveCount->fetch_sub(1, std::memory_order_release);
				}
				active = false;
			}
		};
	}

	TEST_CLASS(DeepDiveM4HostSkeletonLanesConfigRedTests)
	{
	public:
		// D4-6: EncodeFrame must reject payloads exceeding kMaxPayloadBytes instead of
		// emitting an unparseable frame (or truncating uint32_t on 64-bit builds).
		BEGIN_TEST_METHOD_ATTRIBUTE(VpvSidecarRpc_EncodeFrameRejectsOversizedPayload)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpvSidecarRpc_EncodeFrameRejectsOversizedPayload)
		{
			ConfigurationRpcProtocol::Frame okFrame;
			okFrame.operation = VpvSidecarRpc::kOpProjectorTest;
			okFrame.payload.assign(16u, static_cast<uint8_t>(0x41u));
			const std::vector<uint8_t> okWire = VpvSidecarRpc::EncodeFrame(okFrame);
			Assert::AreEqual(
				VpvSidecarRpc::kHeaderBytes + okFrame.payload.size(),
				okWire.size(),
				L"Valid payload should encode cleanly.");

			ConfigurationRpcProtocol::Frame oversized;
			oversized.operation = VpvSidecarRpc::kOpProjectorTest;
			oversized.payload.assign(static_cast<size_t>(VpvSidecarRpc::kMaxPayloadBytes) + 1u, static_cast<uint8_t>(0x42u));
			const std::vector<uint8_t> badWire = VpvSidecarRpc::EncodeFrame(oversized);
			Assert::IsTrue(
				badWire.empty(),
				L"Oversized payload exceeding kMaxPayloadBytes must be rejected by EncodeFrame.");
		}

		// D3-6: OnePole::AlphaPerFrame must return 1.0 (no smoothing) when rateHz <= 0 or NaN,
		// instead of returning a negative coefficient or NaN.
		BEGIN_TEST_METHOD_ATTRIBUTE(OnePole_AlphaPerFrameRejectsNonPositiveAndNaNRate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OnePole_AlphaPerFrameRejectsNonPositiveAndNaNRate)
		{
			const double validAlpha = OnePole::AlphaPerFrame(0.1, 60.0);
			Assert::IsTrue(std::isfinite(validAlpha) && validAlpha > 0.0 && validAlpha < 1.0,
				L"Valid (tau, rateHz) must yield alpha in (0, 1).");

			Assert::AreEqual(1.0, OnePole::AlphaPerFrame(0.1, 0.0), 0.0,
				L"Zero rateHz must return 1.0 (no smoothing).");
			Assert::AreEqual(1.0, OnePole::AlphaPerFrame(0.1, -60.0), 0.0,
				L"Negative rateHz must return 1.0 (no smoothing).");
			Assert::AreEqual(1.0, OnePole::AlphaPerFrame(0.1, std::numeric_limits<double>::quiet_NaN()), 0.0,
				L"NaN rateHz must return 1.0 (no smoothing).");
		}

		// D3-5: RenderBudget::Note must ignore +Inf so ewmaMs_ is never poisoned to NaN.
		BEGIN_TEST_METHOD_ATTRIBUTE(RenderBudget_NoteRejectsPositiveInfinity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RenderBudget_NoteRejectsPositiveInfinity)
		{
			VpSkeleton::RenderBudget budget;
			budget.Note(std::numeric_limits<double>::infinity());
			Assert::IsFalse(budget.Measured(), L"+Inf sample must not mark RenderBudget measured.");

			budget.Note(4.0);
			Assert::IsTrue(budget.Measured(), L"Valid finite sample must mark RenderBudget measured.");
			Assert::IsTrue(std::isfinite(budget.RenderMs()), L"RenderMs must remain finite.");
			Assert::AreEqual(4.0, budget.RenderMs(), 1e-9, L"First valid sample should seed EWMA cleanly.");
			Assert::IsTrue(budget.BudgetMs(60.0) > 0.0, L"BudgetMs at 60 Hz must stay positive.");
		}

		// D3-7: GapScheduler::RunGap must not overflow signed int64_t when timestamp delta exceeds INT64_MAX.
		BEGIN_TEST_METHOD_ATTRIBUTE(GapScheduler_RunGapHandlesLargeTimestampWithoutSignedOverflow)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GapScheduler_RunGapHandlesLargeTimestampWithoutSignedOverflow)
		{
			VpSkeleton::GapScheduler sched;
			sched.SetChunkCapUs(1000u);
			FakeGapWork work(42u, 100u);
			sched.Add(&work);

			int callIndex = 0;
			const uint64_t base = 100ULL;
			const uint64_t hugeDelta = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1000ULL;
			const uint64_t gapEnd = base + 500ULL;
			auto clock = [&callIndex, base, hugeDelta]() -> uint64_t {
				++callIndex;
				if (callIndex == 1)
					return base;
				return base + hugeDelta;
			};

			sched.RunGap(gapEnd, clock);
			const uint64_t learned = sched.LearnedUs(42u);
			const uint64_t expected = 100ULL + (hugeDelta - 100ULL) / 4ULL;
			Assert::AreEqual(expected, learned,
				L"LearnedUs must match unsigned-safe EMA update without signed overflow wrap.");
		}

		// D3-2: PersistentJobWorker must destroy the completed JobT BEFORE marking the worker/owner idle.
		BEGIN_TEST_METHOD_ATTRIBUTE(EarlyUploadWorkerQueue_JobDestroyedBeforeWaitIdleReturns)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EarlyUploadWorkerQueue_JobDestroyedBeforeWaitIdleReturns)
		{
			auto liveCount = std::make_shared<std::atomic<int>>(0);
			std::atomic<bool> ran{ false };
			int dummyOwner = 0;

			auto worker = VpEarlyUpload::PersistentJobWorker<LifetimeTrackedJob>::Create(
				[](const LifetimeTrackedJob& j) { return j.owner; },
				[&ran](const LifetimeTrackedJob&) {
					ran.store(true, std::memory_order_release);
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				},
				[](const LifetimeTrackedJob&) {});

			Assert::IsTrue(worker->Enqueue(LifetimeTrackedJob(liveCount, &dummyOwner)),
				L"Enqueue should succeed.");
			worker->WaitIdle();
			Assert::IsTrue(ran.load(std::memory_order_acquire), L"Job should have executed.");
			Assert::AreEqual(0, liveCount->load(std::memory_order_acquire),
				L"Job must be destroyed before WaitIdle() returns.");
			worker->Shutdown();
		}
	};
}
