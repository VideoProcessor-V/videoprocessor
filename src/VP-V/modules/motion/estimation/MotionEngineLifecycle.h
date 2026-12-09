// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Vector Engine Reorganization Phase 1: single owner of the motion matcher's lifecycle state,
// kUserMotionMatcher VRAM accounting (VramUsers), idle demotion, and emergency low-VRAM keeper.
//
// Previously these transitions were split across five files (VectorEngineEstimate.inl,
// EngineKeeper.inl, DejudderExtrasPresent.cpp, DejudderPolicyRunner.inl, PhaseTimeline.inl)
// where ReleaseIdleConsumers cleared VramUsers::MarkActive without updating EstimateState and
// VramReleaseActive was duplicated across call sites.
//
// Pure C++14 header: no GPU, DXGI, or renderer Impl dependencies, so every lifecycle transition
// and emergency low-VRAM rule is directly CPU-tested. Render thread (renderMutex held).

#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/motion/estimation/MotionEngineIdle.h>

#include <cstdint>

namespace VpMotion
{
	class MatcherLifecycle
	{
	public:
		struct BudgetPollResult
		{
			bool polled = false;
			bool reported = false;
			bool pressured = false;
			bool vramRelease = false;
			uint64_t usage = 0;
			uint64_t budget = 0;
		};

		struct IdleDecision
		{
			bool keepForGaps = false;
			bool shouldWarm = false;
			bool shouldClearWarmPending = false;
			bool shouldRelease = false;
			bool shouldLogPressureRelease = false;
			uint64_t pressures = 0;
		};

		// Called immediately after creating Dejudder::MotionWarp for an estimate at (width, height).
		// Declares fixed VRAM under kUserMotionMatcher and marks it active; returns total create count.
		unsigned long long OnCreated(const void* owner, int width, int height,
			VpSkeleton::VramUsers& vram = VpSkeleton::VramUsers::Instance())
		{
			++creates_;
			DeclareAndActivate(owner, width, height, vram);
			return creates_;
		}

		// Idempotent refresh before running an estimate on an existing matcher.
		// Refreshes VramUsers whenever source dimensions change or the matcher re-activates after
		// OnConsumersIdled() demoted kUserMotionMatcher to inactive. Returns true if updated.
		bool EnsureActive(const void* owner, int width, int height,
			VpSkeleton::VramUsers& vram = VpSkeleton::VramUsers::Instance())
		{
			if (width == declaredW_ && height == declaredH_ && active_)
				return false;
			DeclareAndActivate(owner, width, height, vram);
			return true;
		}

		// Called on ReleaseBranch when the matcher stays loaded idle for hiccup repair while heavy
		// consumer buffers (interpolator, caches, ahead planes) are shed. Marks kUserMotionMatcher
		// inactive in VramUsers and clears local active_ atomically in one place.
		void OnConsumersIdled(const void* owner,
			VpSkeleton::VramUsers& vram = VpSkeleton::VramUsers::Instance())
		{
			vram.MarkActive(owner, VpSkeleton::kUserMotionMatcher, false);
			active_ = false;
		}

		// Called when the matcher itself is destroyed (ReleaseDejudder: emergency pressure release,
		// settings off, or device teardown). Releases kUserMotionMatcher from VramUsers and clears
		// tracked dimensions/active state.
		void OnReleased(const void* owner,
			VpSkeleton::VramUsers& vram = VpSkeleton::VramUsers::Instance())
		{
			vram.Release(owner, VpSkeleton::kUserMotionMatcher);
			declaredW_ = 0;
			declaredH_ = 0;
			active_ = false;
		}

		// Records a GPU texture / upload allocation failure for the emergency low-VRAM keeper.
		void NoteAllocationFailure(double nowSeconds)
		{
			keeper_.NoteAllocationFailure(nowSeconds);
		}

		// True only when the emergency keeper is under pressure AND the matcher has actually been
		// released (a still-held matcher is not in VramRelease state).
		bool VramReleaseActive(bool matcherHeld) const
		{
			return keeper_.Pressured() && !matcherHeld;
		}

		// Rate-limited (1 Hz) DXGI video-memory budget poll feeding MotionEngineIdle::Keeper.
		// `query(uint64_t& usage, uint64_t& budget) -> bool` is called only when BudgetDue(nowSeconds).
		template<class QueryFn>
		BudgetPollResult PollBudget(int width, int height, bool matcherHeld, double nowSeconds, QueryFn&& query)
		{
			BudgetPollResult out;
			keeper_.NoteTime(nowSeconds);
			if (!keeper_.BudgetDue(nowSeconds))
				return out;
			out.polled = true;
			out.reported = query(out.usage, out.budget);
			keeper_.NoteBudgetReported(out.reported);
			keeper_.NoteBudget(out.reported ? out.usage : 0, out.reported ? out.budget : 0,
				matcherHeld ? 0 : MotionEngineIdle::IdleBytes(width, height), nowSeconds);
			out.pressured = keeper_.Pressured();
			out.vramRelease = VramReleaseActive(matcherHeld);
			return out;
		}

		// Pure idle-keep / warm / emergency-release decision used by both RunDejudderDecision and
		// direct lifecycle callers. Updates `idleReleasesLogged` only when logging a new pressure release.
		static IdleDecision EvaluateIdleDecision(const MotionEngineIdle::Keeper& keeper,
			bool fillGaps, bool repairPossible, bool held, bool warmPending,
			unsigned long long& idleReleasesLogged)
		{
			IdleDecision d;
			d.keepForGaps = keeper.Keep(fillGaps, repairPossible);
			if (!held && d.keepForGaps && warmPending)
				d.shouldWarm = true;
			else if (!d.keepForGaps)
				d.shouldClearWarmPending = true;
			if (held && !d.keepForGaps)
			{
				d.shouldRelease = true;
				d.shouldClearWarmPending = true;
				if (fillGaps && repairPossible && keeper.Pressured() &&
					idleReleasesLogged != keeper.Pressures())
				{
					idleReleasesLogged = keeper.Pressures();
					d.shouldLogPressureRelease = true;
					d.pressures = keeper.Pressures();
				}
			}
			return d;
		}

		IdleDecision DecideIdle(bool fillGaps, bool repairPossible, bool held, bool warmPending)
		{
			return EvaluateIdleDecision(keeper_, fillGaps, repairPossible, held, warmPending, idleReleasesLogged_);
		}

		MotionEngineIdle::Keeper& Keeper() { return keeper_; }
		const MotionEngineIdle::Keeper& Keeper() const { return keeper_; }
		unsigned long long& IdleReleasesLogged() { return idleReleasesLogged_; }
		unsigned long long IdleReleasesLogged() const { return idleReleasesLogged_; }
		int DeclaredWidth() const { return declaredW_; }
		int DeclaredHeight() const { return declaredH_; }
		bool Active() const { return active_; }
		unsigned long long Creates() const { return creates_; }

	private:
		void DeclareAndActivate(const void* owner, int width, int height, VpSkeleton::VramUsers& vram)
		{
			// Opus A-M1: declare matcher bytes as a non-sheddable Tier::T1 floor (matching VramGovernor.h:55
			// and VectorEngine::DeclareAheadRingVram's Tier::T1 stepped ahead ring) so VramUsers::Take()
			// always merges kUserMotionMatcher as Tier::T1 regardless of declaration order.
			const uint64_t bytes = MotionEngineIdle::IdleBytes(width, height);
			VpSkeleton::VramUser u;
			u.id = VpSkeleton::kUserMotionMatcher;
			u.name = VpSkeleton::VramUserName(VpSkeleton::kUserMotionMatcher);
			u.tier = VpSkeleton::Tier::T1;
			u.lossless = false;
			u.levels.push_back(bytes);
			u.levelText.push_back(nullptr);
			vram.Declare(owner, u, bytes);
			vram.MarkActive(owner, VpSkeleton::kUserMotionMatcher, true);
			declaredW_ = width;
			declaredH_ = height;
			active_ = true;
		}

		MotionEngineIdle::Keeper keeper_;
		int declaredW_ = 0;
		int declaredH_ = 0;
		bool active_ = false;
		unsigned long long creates_ = 0;
		unsigned long long idleReleasesLogged_ = 0;
	};
}
