// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

// Efficiency audit 2026-10-24 #3: capture_upload auto = early upload in EVERY mode (it was early
// only in the low-latency path), so the normal film / de-judder mode no longer copies and
// transfers each raw frame on the render thread (~5.4 ms per 4K 12-bit frame, EarlyUpload.h), and
// with native RGB + de-judder both unpacks read the same uploaded slot.
//
// Byte-identical: the same raw bytes reach the same GPU unpack, after a fence (EarlyUpload's
// anti-tearing contract); only the thread and device that copy them change.
//
// VRAM guard (the 4 GB laptop & 8-24 GB pressure headroom): the pool is sized by need - the slots
// the queue needs (frames in flight plus the margin, VpQueueRules::EarlyUploadSlots) x one raw
// frame - and opened only when that fits in the free budget with a reserve left over (at least
// min(25%, 256 MB) AND at least 5% of the DXGI budget so post-open usage stays below the 95%
// motion/TD pressure ceiling). If live DXGI usage reaches >= 95% while EarlyUpload holds textures,
// the session-latched emergency valve closes the pool and keeps it off until stream reset.
// Otherwise the render upload is kept and the reason is VISIBLE (owner rule vp-no-silent-fallbacks),
// through FallbackCatalog's "early upload" entry: "early upload (the render upload (video memory
// short, needs N MB, M MB free))". A frame size not known yet (0) decides nothing: no pool, no
// entry, asked again (audit 2026-10-25: 0 used to mean "needs nothing" and bypassed the guard).
// An explicit "early" setting is guarded the same way (it cannot work without the memory).
// "render" is never a fallback.
//
// Pure, CPU-tested; the renderer supplies the DXGI budget reading and the frame size.
namespace EarlyUploadPolicy
{
	enum class Mode { Render, Early, Auto };
	enum class Reason
	{
		Active,
		SettingRender,
		NoDevice,
		NoBudget,
		MemoryShort,
		OpenFailed,
		FrameSizeUnknown,
		Unguarded,
		InvalidSlots,
		EmergencyLatched
	};

	// Modularity 2026-10-25: whether the pool is wanted. efficiency_fixes on: "auto" = early in
	// every mode (#3). Off (the Original pathway): the old rule, "auto" = early only in the
	// low-latency path. "early" is early either way, "render" never.
	inline bool Requested(Mode mode, bool efficiencyFixes, bool lowLatency)
	{
		return mode == Mode::Early || (mode == Mode::Auto && (efficiencyFixes || lowLatency));
	}

	struct Input
	{
		Mode mode = Mode::Auto;
		bool device = true;              // a D3D11 render device (the second device needs one)
		int slots = 0;                   // the pool the queue needs (VpQueueRules::EarlyUploadSlots)
		size_t frameBytes = 0;           // one raw frame (rowBytes x height); 0 = not known yet
		uint64_t budgetBytes = 0;        // DXGI local budget (0 = not reported)
		uint64_t usageBytes = 0;         // DXGI local current usage
		uint64_t poolBytesHeld = 0;      // what an open pool already holds (counted in usage)
		bool openFailed = false;         // EarlyUpload::Open failed this session
		bool guard = true;               // efficiency_fixes: the VRAM guard (off: opened as before, unguarded)
		bool emergencyLatched = false;   // session-latched emergency VRAM shutdown valve tripped
		std::string emergencyReason;     // diagnostic message recorded when the emergency valve tripped
	};

	// The reserve kept free after the pool: max(min(25% of budget, 256 MB), 5% of budget).
	// Preserves 128 MB on 512 MB and 256 MB on 3584 MB (4 GB laptop), while reserving 5% headroom
	// on 8-24 GB cards (410-1229 MB) to match MotionEngineIdle::kPressureShare (0.95).
	constexpr double kReserveShare = 0.25;
	constexpr uint64_t kReserveMaxBytes = uint64_t(256) << 20;
	constexpr double kPressureCeilingShare = 0.95;

	inline uint64_t ReserveBytes(uint64_t budgetBytes)
	{
		const uint64_t shareReserve = (std::min)(
			kReserveMaxBytes,
			static_cast<uint64_t>(kReserveShare * static_cast<double>(budgetBytes)));
		const uint64_t pressureHeadroom = static_cast<uint64_t>(
			(1.0 - kPressureCeilingShare) * static_cast<double>(budgetBytes));
		return (std::max)(shareReserve, pressureHeadroom);
	}

	// Reconciled byte cap for EarlyUpload::Open (replaces stale budget / 4 clamp): allows up to
	// hardCapBytes (1 GB default) bounded by (budgetBytes - ReserveBytes(budgetBytes)).
	inline uint64_t PoolCapBytes(uint64_t budgetBytes, uint64_t hardCapBytes = (uint64_t(1) << 30))
	{
		if (budgetBytes == 0)
			return hardCapBytes;
		const uint64_t reserve = ReserveBytes(budgetBytes);
		const uint64_t usable = budgetBytes > reserve ? budgetBytes - reserve : 0;
		return (std::min)(hardCapBytes, usable);
	}

	// Session-latched emergency VRAM valve predicate: trips whenever live DXGI usage reaches or
	// exceeds the 95% pressure ceiling while EarlyUpload actually holds allocated pool textures.
	inline bool ShouldTripEmergencyShutdown(
		uint64_t usageBytes,
		uint64_t budgetBytes,
		uint64_t poolAllocatedBytes)
	{
		if (budgetBytes == 0 || poolAllocatedBytes == 0)
			return false;
		const uint64_t pressureLimit = static_cast<uint64_t>(
			kPressureCeilingShare * static_cast<double>(budgetBytes));
		return usageBytes >= pressureLimit;
	}

	struct Decision
	{
		bool early = false;
		Reason reason = Reason::SettingRender;
		uint64_t needBytes = 0;          // the pool by need
		uint64_t freeBytes = 0;          // budget - usage - reserve (+ the pool's own bytes when open)
		std::string emergencyReason;     // carried from Input when Reason::EmergencyLatched
		// Why the render upload is kept, for FallbackCatalog::EarlyUpload's error text (empty: no
		// fallback - early, the "render" setting, or a frame size not known yet).
		std::string FallbackReason() const
		{
			char text[160];
			switch (reason)
			{
			case Reason::MemoryShort:
				std::snprintf(text, sizeof(text), "video memory short, needs %llu MB, %llu MB free",
					static_cast<unsigned long long>(needBytes >> 20), static_cast<unsigned long long>(freeBytes >> 20));
				return text;
			case Reason::NoDevice: return "no D3D11 device";
			case Reason::OpenFailed: return "the second upload device could not be opened";
			case Reason::InvalidSlots: return "invalid early-upload slot count";
			case Reason::EmergencyLatched:
				return !emergencyReason.empty() ? emergencyReason : "emergency VRAM valve latched off for session";
			default: return std::string();
			}
		}
	};

	inline Decision Decide(const Input& in)
	{
		Decision d;
		if (in.mode == Mode::Render) {
			d.reason = Reason::SettingRender;
			return d;
		}
		if (!in.device) {
			d.reason = Reason::NoDevice;
			return d;
		}
		if (in.emergencyLatched) {
			d.reason = Reason::EmergencyLatched;
			d.emergencyReason = in.emergencyReason;
			return d;
		}
		if (in.openFailed) {
			d.reason = Reason::OpenFailed;
			return d;
		}
		if (in.slots <= 0) {
			d.reason = Reason::InvalidSlots;
			return d;
		}
		if (!in.guard) { // efficiency_fixes off: as before
			d.early = true;
			d.reason = Reason::Unguarded;
			return d;
		}
		if (in.frameBytes == 0) {
			d.reason = Reason::FrameSizeUnknown;
			return d;
		}
		const uint64_t slotCount = static_cast<uint64_t>(in.slots);
		const uint64_t frameSize = static_cast<uint64_t>(in.frameBytes);
		d.needBytes = slotCount > (~uint64_t(0)) / frameSize ? (~uint64_t(0)) : (slotCount * frameSize);
		if (in.budgetBytes == 0)
		{
			// Not reported: EarlyUpload::Open's own byte cap (1 GB) still bounds the pool.
			d.early = true;
			d.reason = Reason::NoBudget;
			return d;
		}
		const uint64_t reserve = ReserveBytes(in.budgetBytes);
		const uint64_t used = in.usageBytes > in.poolBytesHeld ? in.usageBytes - in.poolBytesHeld : 0;
		const uint64_t afterUsed = in.budgetBytes > used ? in.budgetBytes - used : 0;
		d.freeBytes = afterUsed > reserve ? afterUsed - reserve : 0;
		if (d.needBytes > d.freeBytes) {
			d.reason = Reason::MemoryShort;
			return d;
		}
		d.early = true;
		d.reason = Reason::Active;
		return d;
	}

	// M9 / L6 runtime seam: drain the async early-upload worker when early upload is disallowed,
	// re-check earlyOpenFailedAsync immediately AFTER drain completes (preserving any worker failure
	// that landed during drain instead of clearing it silently), reset pending flags, and close the pool.
	// Returns true when an async worker failure was observed during drain.
	template <typename DrainFn, typename CloseFn, typename SyncFallbackFn, typename OnAsyncFailureFn>
	inline bool HandleEarlyUploadDisallowed(
		const Decision& decision,
		std::atomic<bool>& earlyOpenAllowed,
		std::atomic<bool>& earlyOpenPending,
		std::atomic<bool>& earlyOpenFailedAsync,
		std::atomic<bool>& earlyOpenSyncFallbackNeeded,
		DrainFn&& drainWorker,
		CloseFn&& closePool,
		SyncFallbackFn&& syncFallback,
		OnAsyncFailureFn&& onAsyncFailure)
	{
		if (decision.early)
			return false;
		earlyOpenAllowed.store(false, std::memory_order_release);
		drainWorker();
		earlyOpenPending.store(false, std::memory_order_release);
		const bool failedDuringDrain = earlyOpenFailedAsync.exchange(false, std::memory_order_acq_rel);
		earlyOpenSyncFallbackNeeded.store(false, std::memory_order_release);
		closePool();
		if (failedDuringDrain)
		{
			onAsyncFailure();
			const std::string asyncMsg = "the second upload device could not be opened";
			const std::string why = decision.FallbackReason();
			syncFallback(why.empty()
				? asyncMsg
				: (asyncMsg + " (" + why + ")"));
			return true;
		}
		const std::string why = decision.FallbackReason();
		if (!why.empty())
			syncFallback(why);
		return false;
	}
}
