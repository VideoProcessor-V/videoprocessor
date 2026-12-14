// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Header-only concurrency gate for the RS-232 projector connection test RPC
// (VpvGui::StartProjectorTest / HandleProjectorTestDoneMessage), extracted so
// VideoProcessor-Test can exercise the real production gate directly without
// linking MFC dialogs or VpvRpcSidecarServer.

#include <ConfigurationRpcProtocol.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace VpvGui
{
	constexpr const char* kProjectorTestBusyMessage = "A projector test is already running.";

	struct ProjectorTestShared
	{
		std::shared_ptr<std::atomic<bool>> cancel =
			std::make_shared<std::atomic<bool>>(false);
		std::mutex mutex;
		std::condition_variable doneChanged;
		bool done = false;
		ConfigurationRpcProtocol::Frame response;
	};

	struct ProjectorTestPendingSlot
	{
		ConfigurationRpcProtocol::Frame request;
		ConfigurationRpcProtocol::Frame response;
	};

	inline ConfigurationRpcProtocol::Frame MakeProjectorTestErrorFrame(
		uint16_t operation, const std::string& message)
	{
		ConfigurationRpcProtocol::Frame response;
		response.operation = static_cast<uint16_t>(operation |
			ConfigurationRpcProtocol::ResponseFlag |
			ConfigurationRpcProtocol::ErrorFlag);
		ConfigurationRpcProtocol::WriteString(response.payload, message);
		return response;
	}

	// Checks whether an incoming projector test request can proceed:
	// - No active pending test -> returns true.
	// - Prior pending test has finished (`previousShared->done == true`) -> invokes
	//   `drainCompleted()` to drain prior state and returns true.
	// - Prior pending test is still running -> sets `incomingPending->response` to an
	//   RPC error frame with `"A projector test is already running."`, populates
	//   `*outErrorMessage` when non-null, and returns false.
	template <typename PendingT, typename DrainFn>
	inline bool TryPrepareProjectorTestSlot(
		std::shared_ptr<PendingT>& activePending,
		std::mutex& sharedMutex,
		std::shared_ptr<ProjectorTestShared>& activeShared,
		const std::shared_ptr<PendingT>& incomingPending,
		DrainFn&& drainCompleted,
		std::string* outErrorMessage = nullptr)
	{
		if (outErrorMessage)
			outErrorMessage->clear();
		if (!incomingPending)
			return false;
		if (activePending)
		{
			bool previousDone = false;
			std::shared_ptr<ProjectorTestShared> previousShared;
			{
				std::lock_guard<std::mutex> lock(sharedMutex);
				previousShared = activeShared;
			}
			if (previousShared)
			{
				std::lock_guard<std::mutex> guard(previousShared->mutex);
				previousDone = previousShared->done;
			}
			if (previousDone)
			{
				drainCompleted();
			}
			else
			{
				if (outErrorMessage)
					*outErrorMessage = kProjectorTestBusyMessage;
				incomingPending->response = MakeProjectorTestErrorFrame(
					incomingPending->request.operation, kProjectorTestBusyMessage);
				return false;
			}
		}
		return true;
	}

	// Claims the active pending slot and installs a fresh ProjectorTestShared state.
	template <typename PendingT>
	inline std::shared_ptr<ProjectorTestShared> ClaimProjectorTestSlot(
		std::shared_ptr<PendingT>& activePending,
		std::mutex& sharedMutex,
		std::shared_ptr<ProjectorTestShared>& activeShared,
		const std::shared_ptr<PendingT>& incomingPending)
	{
		activePending = incomingPending;
		auto shared = std::make_shared<ProjectorTestShared>();
		{
			std::lock_guard<std::mutex> lock(sharedMutex);
			activeShared = shared;
		}
		return shared;
	}

	// Clears active pending/shared state on HandleProjectorTestDoneMessage and forwards
	// `shared->response` to `completePending(pending)` when `shouldComplete(pending)` holds.
	template <typename PendingT, typename ShouldCompleteFn, typename CompleteFn>
	inline void CompleteProjectorTestSlot(
		std::shared_ptr<PendingT>& activePending,
		std::mutex& sharedMutex,
		std::shared_ptr<ProjectorTestShared>& activeShared,
		ShouldCompleteFn&& shouldComplete,
		CompleteFn&& completePending)
	{
		const auto pending = std::move(activePending);
		activePending.reset();
		std::shared_ptr<ProjectorTestShared> shared;
		{
			std::lock_guard<std::mutex> lock(sharedMutex);
			shared = std::move(activeShared);
		}
		if (pending && shared && shouldComplete(pending))
		{
			std::lock_guard<std::mutex> guard(shared->mutex);
			pending->response = shared->response;
			completePending(pending);
		}
	}

	// Self-contained gate state wrapper delegating directly to the production slot helpers.
	template <typename PendingT = ProjectorTestPendingSlot>
	class ProjectorTestGate
	{
	public:
		template <typename CompleteFn>
		bool TryAcquire(
			const std::shared_ptr<PendingT>& incomingPending,
			std::shared_ptr<ProjectorTestShared>& outShared,
			CompleteFn&& onCompletePrevious,
			std::string* outErrorMessage = nullptr)
		{
			outShared.reset();
			if (!TryPrepareProjectorTestSlot(
					pending_,
					sharedMutex_,
					shared_,
					incomingPending,
					[&]() { HandleDone(onCompletePrevious); },
					outErrorMessage))
			{
				return false;
			}
			outShared = ClaimProjectorTestSlot(pending_, sharedMutex_, shared_, incomingPending);
			return true;
		}

		bool TryAcquire(
			const std::shared_ptr<PendingT>& incomingPending,
			std::shared_ptr<ProjectorTestShared>& outShared,
			std::string* outErrorMessage = nullptr)
		{
			return TryAcquire(
				incomingPending,
				outShared,
				[](const std::shared_ptr<PendingT>&) {},
				outErrorMessage);
		}

		template <typename CompleteFn>
		void HandleDone(CompleteFn&& onComplete)
		{
			CompleteProjectorTestSlot(
				pending_,
				sharedMutex_,
				shared_,
				[](const std::shared_ptr<PendingT>&) { return true; },
				std::forward<CompleteFn>(onComplete));
		}

		void HandleDone()
		{
			HandleDone([](const std::shared_ptr<PendingT>&) {});
		}

		bool HasPending() const { return static_cast<bool>(pending_); }

		std::shared_ptr<PendingT> ActivePending() const { return pending_; }

		std::shared_ptr<ProjectorTestShared> ActiveShared()
		{
			std::lock_guard<std::mutex> lock(sharedMutex_);
			return shared_;
		}

	private:
		std::shared_ptr<PendingT> pending_;
		std::mutex sharedMutex_;
		std::shared_ptr<ProjectorTestShared> shared_;
	};
}
