// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// capture_upload early: the conversion/render hand-off (CPU only, no GPU).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/input/capture/EarlyUploadHandoff.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(EarlyUploadHandoffTests)
	{
	public:
		using H = EarlyUploadHandoff;

		TEST_METHOD(AttachedBeforeTakeIsEarlyAndRepeatedTakesShareTheSlot)
		{
			H h;
			auto slot = std::make_shared<int>(7);
			Assert::IsTrue(h.BeginUpload());
			h.Finish(slot);
			H::Outcome o1{}, o2{};
			auto a = h.Take(&o1);
			auto b = h.Take(&o2);
			Assert::IsTrue(o1 == H::Outcome::Early);
			Assert::IsTrue(o2 == H::Outcome::Early);
			Assert::IsTrue(a == slot && b == slot);
			Assert::IsTrue(h.Peek() == H::State::Attached);
		}

		TEST_METHOD(TakeWhilePendingIsLateAndTheUploadIsSkipped)
		{
			H h;
			H::Outcome o{};
			Assert::IsTrue(h.Take(&o) == nullptr);
			Assert::IsTrue(o == H::Outcome::Late);
			Assert::IsTrue(h.Peek() == H::State::Abandoned);
			Assert::IsFalse(h.BeginUpload());
			Assert::IsTrue(h.Take(&o) == nullptr);
			Assert::IsTrue(o == H::Outcome::AbandonedAgain, L"a late payload is counted once");
		}

		TEST_METHOD(TakeWhileUploadingBlocksUntilFinishWithTheSlot)
		{
			H h;
			std::promise<void> parked;
			h.SetOnWaitForTest([&] { parked.set_value(); });
			Assert::IsTrue(h.BeginUpload());
			auto slot = std::make_shared<int>(3);
			H::Outcome o{};
			std::shared_ptr<void> got;
			struct HandoffRenderJoinGuard
			{
				H& handoff;
				std::thread th;
				~HandoffRenderJoinGuard()
				{
					if (th.joinable())
					{
						handoff.Finish(nullptr);
						th.join();
					}
				}
			} renderGuard{ h };
			renderGuard.th = std::thread([&]
			{
				got = h.Take(&o);
			});
			Assert::IsTrue(parked.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready,
				L"render thread must deterministically enter Take() wait before Finish(slot)");
			h.Finish(slot);
			renderGuard.th.join();
			Assert::IsTrue(o == H::Outcome::WaitedThenEarly, L"parked waiter must report exact WaitedThenEarly");
			Assert::IsTrue(got == slot);
			H::Outcome o2{};
			Assert::IsTrue(h.Take(&o2) == slot && o2 == H::Outcome::Early,
				L"negative control: subsequent non-blocked Take() reports Early, not WaitedThenEarly");
		}

		TEST_METHOD(TakeWhileUploadingBlocksUntilFinishWithNoSlot)
		{
			// TQ-IN-S2: Deterministically park Take() inside State::Uploading via SetOnWaitForTest before
			// calling Finish(nullptr), proving the blocking wait path returns exact WaitedThenNone.
			H h;
			std::promise<void> parked;
			h.SetOnWaitForTest([&] { parked.set_value(); });
			Assert::IsTrue(h.BeginUpload());
			H::Outcome o{};
			std::shared_ptr<void> got = std::make_shared<int>(1);
			struct HandoffRenderJoinGuard
			{
				H& handoff;
				std::thread th;
				~HandoffRenderJoinGuard()
				{
					if (th.joinable())
					{
						handoff.Finish(nullptr);
						th.join();
					}
				}
			} renderGuard{ h };
			renderGuard.th = std::thread([&]
			{
				got = h.Take(&o);
			});
			Assert::IsTrue(parked.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready,
				L"render thread must deterministically park in Take() before Finish(nullptr)");
			h.Finish(nullptr);
			renderGuard.th.join();
			Assert::IsTrue(o == H::Outcome::WaitedThenNone, L"parked Take() must return exact WaitedThenNone");
			Assert::IsTrue(got == nullptr);
			Assert::IsTrue(h.Peek() == H::State::None);

			// Mandatory non-blocked negative controls:
			// 1. Subsequent Take() after State::None returns NoSlot immediately without waiting.
			H::Outcome oAfter{};
			Assert::IsTrue(h.Take(&oAfter) == nullptr);
			Assert::IsTrue(oAfter == H::Outcome::NoSlot, L"negative control: post-Finish Take() must return NoSlot");
			// 2. Fresh handoff where Finish(nullptr) completes BEFORE Take() never invokes wait hook and returns NoSlot.
			H unblocked;
			bool waitFired = false;
			unblocked.SetOnWaitForTest([&] { waitFired = true; });
			Assert::IsTrue(unblocked.BeginUpload());
			unblocked.Finish(nullptr);
			H::Outcome oUnblocked{};
			Assert::IsTrue(unblocked.Take(&oUnblocked) == nullptr);
			Assert::IsFalse(waitFired, L"negative control: non-blocked Take() must not enter wait path");
			Assert::IsTrue(oUnblocked == H::Outcome::NoSlot, L"negative control: non-blocked path must return NoSlot, not WaitedThenNone");
		}

		TEST_METHOD(UploadScopeWithoutFinishReleasesAWaiterWithNone)
		{
			// TQ-IN-S2: Deterministically park Take() inside State::Uploading before UploadScope unwinds
			// on an exception without Finish(), proving the waiter is released with exact WaitedThenNone.
			H h;
			std::promise<void> parked;
			h.SetOnWaitForTest([&] { parked.set_value(); });
			Assert::IsTrue(h.BeginUpload());
			H::Outcome o{};
			std::shared_ptr<void> got = std::make_shared<int>(1);
			struct HandoffRenderJoinGuard
			{
				H& handoff;
				std::thread th;
				~HandoffRenderJoinGuard()
				{
					if (th.joinable())
					{
						handoff.Finish(nullptr);
						th.join();
					}
				}
			} renderGuard{ h };
			renderGuard.th = std::thread([&]
			{
				got = h.Take(&o);
			});
			Assert::IsTrue(parked.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready,
				L"render thread must deterministically park in Take() before UploadScope unwinds");
			try
			{
				H::UploadScope scope(h);
				throw std::runtime_error("upload failed");
			}
			catch (const std::exception&)
			{
			}
			renderGuard.th.join();
			Assert::IsTrue(o == H::Outcome::WaitedThenNone, L"exception-unwound UploadScope must release waiter with exact WaitedThenNone");
			Assert::IsTrue(got == nullptr);
			Assert::IsTrue(h.Peek() == H::State::None);
			H::Outcome oAfter{};
			Assert::IsTrue(h.Take(&oAfter) == nullptr && oAfter == H::Outcome::NoSlot,
				L"negative control: subsequent non-blocked Take() returns NoSlot");
		}

		TEST_METHOD(FinishWhenNotUploadingDropsTheHandleOutsideTheLock)
		{
			// Abandoned by the render: the late handle is released, and its deleter
			// can take the handoff's own lock (Peek) without deadlocking.
			H h;
			H::Outcome o{};
			h.Take(&o);   // Pending -> Abandoned
			std::atomic<int> released{ 0 };
			H::State seen = H::State::Pending;
			std::shared_ptr<void> handle(new int(5), [&](void* p)
			{
				seen = h.Peek();   // would deadlock if destroyed under the lock
				delete static_cast<int*>(p);
				++released;
			});
			h.Finish(std::move(handle));
			Assert::AreEqual(1, released.load());
			Assert::IsTrue(seen == H::State::Abandoned);
			Assert::IsTrue(h.Peek() == H::State::Abandoned);
		}

		TEST_METHOD(RunUploadAttachesTheSlot)
		{
			H h;
			auto slot = std::make_shared<int>(9);
			Assert::IsTrue(h.RunUpload([&] { return std::shared_ptr<void>(slot); }));
			H::Outcome o{};
			Assert::IsTrue(h.Take(&o) == slot);
			Assert::IsTrue(o == H::Outcome::Early);
		}

		TEST_METHOD(RunUploadAfterTakeWhilePendingIsSkipped)
		{
			H h;
			H::Outcome o{};
			h.Take(&o);
			bool called = false;
			Assert::IsFalse(h.RunUpload([&] { called = true; return std::shared_ptr<void>(); }));
			Assert::IsFalse(called);
		}

		TEST_METHOD(RunUploadWithAThrowingLambdaLeavesNone)
		{
			H h;
			Assert::IsTrue(h.RunUpload([&]() -> std::shared_ptr<void> { throw std::runtime_error("x"); }));
			Assert::IsTrue(h.Peek() == H::State::None);
			H::Outcome o{};
			Assert::IsTrue(h.Take(&o) == nullptr);
			Assert::IsTrue(o == H::Outcome::NoSlot);
		}

		TEST_METHOD(RepeatedTakesAfterAbandonCountLateOnceAndFirstTakeOnce)
		{
			H h;
			H::Outcome o{};
			bool first = false;
			h.Take(&o, &first);
			Assert::IsTrue(o == H::Outcome::Late && first);
			for (int i = 0; i < 5; ++i)
			{
				Assert::IsTrue(h.Take(&o, &first) == nullptr);
				Assert::IsTrue(o == H::Outcome::AbandonedAgain && !first);
			}
			bool called = false;
			Assert::IsFalse(h.RunUpload([&] { called = true; return std::shared_ptr<void>(); }));
			Assert::IsFalse(called, L"no upload after the render abandoned it");
			H a;
			auto slot = std::make_shared<int>(2);
			a.RunUpload([&] { return std::shared_ptr<void>(slot); });
			a.Take(&o, &first);
			Assert::IsTrue(o == H::Outcome::Early && first);
			a.Take(&o, &first);
			Assert::IsTrue(o == H::Outcome::Early && !first);
		}

		TEST_METHOD(StressRunUploadVersusTakeVersusDestruction)
		{
			// Thousands of payloads: the conversion thread runs the upload while the render takes,
			// each side holding its own shared_ptr, the last holder destroying the handoff. Every
			// slot is released exactly once, no upload runs after an abandon, and a Take that
			// returns a slot only ever sees an attached one.
			const int n = 4000;
			std::atomic<int> made{ 0 }, released{ 0 }, uploadsAfterAbandon{ 0 }, bad{ 0 };
			std::vector<std::shared_ptr<H>> handoffs(n);
			for (auto& p : handoffs)
				p = std::make_shared<H>();
			std::vector<std::shared_ptr<H>> forRender = handoffs, forConversion = handoffs;
			handoffs.clear();
			std::thread conversion([&]
			{
				for (int i = 0; i < n; ++i)
				{
					std::shared_ptr<H> mine = std::move(forConversion[i]);
					mine->RunUpload([&]() -> std::shared_ptr<void>
					{
						if (mine->Peek() != H::State::Uploading)
							++uploadsAfterAbandon;
						if (i % 7 == 3)
							return nullptr;   // no free slot
						if (i % 11 == 5)
							throw std::runtime_error("upload failed");
						++made;
						return std::shared_ptr<void>(new int(i), [&](void* p) { delete static_cast<int*>(p); ++released; });
					});
				}
			});
			std::thread render([&]
			{
				for (int i = 0; i < n; ++i)
				{
					std::shared_ptr<H> mine = std::move(forRender[i]);
					if (i % 3 == 0)
						std::this_thread::yield();
					H::Outcome o{};
					for (int draw = 0; draw < 2; ++draw)
					{
						auto s = mine->Take(&o);
						if (s && !(o == H::Outcome::Early || o == H::Outcome::WaitedThenEarly))
							++bad;
						if (!s && (o == H::Outcome::Early || o == H::Outcome::WaitedThenEarly))
							++bad;
					}
				}
			});
			conversion.join();
			render.join();
			forRender.clear();
			forConversion.clear();
			Assert::AreEqual(0, uploadsAfterAbandon.load());
			Assert::AreEqual(0, bad.load());
			Assert::AreEqual(made.load(), released.load(), L"every slot released exactly once");
		}
	};
}
