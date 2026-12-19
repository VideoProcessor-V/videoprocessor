// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// capture_upload early: the hand-off of an early-uploaded slot between the
// conversion thread (which uploads AFTER it has published the payload, so the
// upload never delays the frame's readiness) and the render thread (which
// reads the slot, or takes the render upload when the upload has not started).
//
// Threading: every access to state and slot is under m. The conversion thread
// calls BeginUpload / Finish (through UploadScope); the render thread calls
// Take. The render waits only while an upload is actually running (Uploading),
// and an UploadScope guarantees Finish runs on every exit path, so a waiter is
// always released. A payload the render reaches before the upload has started
// is marked Abandoned: the conversion thread then skips its upload and the
// render uploads (the "late" fallback, counted and shown).
//
// Lifetime: the conversion thread holds its own shared_ptr to the handoff for
// the whole RunUpload call (the notify after the unlock in Finish relies on
// the object still being alive even if the render has dropped the payload).
#pragma once

#include <DebugLog.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

class EarlyUploadHandoff
{
public:
	enum class State { Pending, Uploading, Attached, None, Abandoned };
	enum class Outcome
	{
		Early,            // the slot was attached before the render asked
		WaitedThenEarly,  // the upload was running; the render waited and got the slot
		WaitedThenNone,   // the upload was running; it produced no slot (no free slot / failed)
		Late,             // the upload had not started; abandoned now (once), the render uploads
		AbandonedAgain,   // a later draw of a payload abandoned earlier: the render uploads (not re-counted)
		NoSlot            // the upload ran and produced no slot
	};

	EarlyUploadHandoff() = default;
	EarlyUploadHandoff(const EarlyUploadHandoff&) = delete;
	EarlyUploadHandoff& operator=(const EarlyUploadHandoff&) = delete;

	// Conversion thread: true when this caller now owns the upload (and must
	// call Finish). False when the render already abandoned it.
	bool BeginUpload()
	{
		std::lock_guard<std::mutex> lock(m);
		if (state != State::Pending)
			return false;
		state = State::Uploading;
		return true;
	}

	// Conversion thread: the upload's result (null: no slot). When the state is
	// not Uploading the handle is dropped after the lock is released.
	void Finish(std::shared_ptr<void> s)
	{
		std::shared_ptr<void> dropped;   // declared before the lock: destroyed after it
		{
			std::lock_guard<std::mutex> lock(m);
			if (state == State::Uploading)
			{
				if (s)
				{
					slot = std::move(s);
					state = State::Attached;
				}
				else
					state = State::None;
			}
			else
				dropped = std::move(s);
		}
		cv.notify_all();
	}

	// Calls Finish(nullptr) on scope exit unless Finish was called through it.
	class UploadScope
	{
	public:
		explicit UploadScope(EarlyUploadHandoff& handoff) : h(handoff) {}
		UploadScope(const UploadScope&) = delete;
		UploadScope& operator=(const UploadScope&) = delete;
		~UploadScope()
		{
			if (!done)
				h.Finish(nullptr);
		}
		void Finish(std::shared_ptr<void> s)
		{
			done = true;
			h.Finish(std::move(s));
		}
	private:
		EarlyUploadHandoff& h;
		bool done = false;
	};

	// Conversion thread: runs `upload` (returns the slot handle, null for none)
	// when the render has not abandoned the payload; Finish runs on every path,
	// including an exception. Returns false when the upload was skipped.
	template <class F>
	bool RunUpload(F&& upload) noexcept
	{
		if (!BeginUpload())
			return false;
		UploadScope scope(*this);
		std::shared_ptr<void> s;
		try
		{
			s = upload();
		}
		catch (const std::exception& e)
		{
			s = nullptr;
			static std::atomic<uint64_t> s_earlyUploadFaults{ 0 };
			const uint64_t n = s_earlyUploadFaults.fetch_add(1, std::memory_order_relaxed) + 1;
			if (n <= 3u || (n & 255u) == 0u)
				try { DebugLog::Log("EarlyUpload handoff exception (#%llu): %s", static_cast<unsigned long long>(n), e.what() ? e.what() : ""); } catch (...) {}
		}
		catch (...)
		{
			s = nullptr;
			static std::atomic<uint64_t> s_earlyUploadFaults{ 0 };
			const uint64_t n = s_earlyUploadFaults.fetch_add(1, std::memory_order_relaxed) + 1;
			if (n <= 3u || (n & 255u) == 0u)
				try { DebugLog::Log("EarlyUpload handoff unknown exception (#%llu)", static_cast<unsigned long long>(n)); } catch (...) {}
		}
		scope.Finish(std::move(s));
		return true;
	}

	// Render thread: the slot (a copy; a payload may be drawn several times) or
	// null. Never blocks unless an upload is running. firstTake: true on the
	// payload's first Take only (count per payload, not per draw).
	// Body compiled in EarlyUpload.cpp so Bill TUs carry declarations only.
	std::shared_ptr<void> Take(Outcome* outcome, bool* firstTake = nullptr);

	// Tests (TQ-IN-S2): optional hook invoked under `m` right before cv.wait when Take() observes
	// State::Uploading, letting a test deterministically park Take() before calling Finish(). Null in production.
	void SetOnWaitForTest(std::function<void()> callback);

	// P10 D5 (refs/118 s3): a NON-MUTATING read for a second reader of a queued frame's slot (the P13 source ring). Returns the
	// slot (a copy) only in the Attached state; otherwise null, with the state in *observed (Pending / Uploading = not yet; None /
	// Abandoned = there will be no slot). Never waits, never abandons, never sets `taken`: the render's own Take() counts
	// (Early / Late / WaitedThenEarly) are unchanged by any number of peeks.
	std::shared_ptr<void> PeekAttached(State* observed = nullptr) const
	{
		std::lock_guard<std::mutex> lock(m);
		if (observed)
			*observed = state;
		return state == State::Attached ? slot : std::shared_ptr<void>();
	}

	State Peek() const
	{
		std::lock_guard<std::mutex> lock(m);
		return state;
	}

private:
	mutable std::mutex m;
	std::condition_variable cv;
	State state = State::Pending;
	std::shared_ptr<void> slot;
	bool taken = false;   // render thread, under m
	std::function<void()> onWaitForTest;   // under m; null in production
};
