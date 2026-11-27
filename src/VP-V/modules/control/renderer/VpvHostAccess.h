// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Stage B1/B2 (refs/112 P2): single friend struct granting VP-V host adapters read/write
// access to LibplaceboVideoRenderer and its Impl without adding per-feature declarations or
// virtuals to Bill's header. Shared VP-V header (compiled by VpvRenderer.cpp -> 0 TU).

#include <cstdint>

class LibplaceboVideoRenderer;

namespace Vpv
{
	namespace Ingress
	{
		class CallbackGate;
	}

	namespace Dejudder
	{
		struct ExtrasFrame;
	}

	struct HostAccess
	{
		// Defined in VpvRenderer.cpp (uses LibplaceboVideoRenderer's private IngressState base).
		static Ingress::CallbackGate& IngressGate(LibplaceboVideoRenderer& r);

		// Defined in src/VP-V/host/LvrHostAccess.inl (needs complete LibplaceboVideoRenderer::Impl).
		static void BeforeReset(LibplaceboVideoRenderer& r);
		static void BeforeResetLiveQueue(LibplaceboVideoRenderer& r);
		static void BeforeDisplayChange(LibplaceboVideoRenderer& r);
		static bool IsRebaseWarmupPending(const LibplaceboVideoRenderer& r);

		template<class HostImpl>
		static bool PresentDejudderExtras(HostImpl& i, const Dejudder::ExtrasFrame& f);

		template<class HostImpl>
		static void PlanMotionProducer(HostImpl& i);

		template<class HostImpl>
		static double AfterPresentFor(HostImpl& i, uint64_t sourceSequence, uint64_t frameGeneration,
			bool rendered, bool submitted, bool cadenceRepeat, bool extrasSpentTime, int64_t swapEndQpc,
			bool targetTimingKnown, double hostTargetLeadMs, double renderMs, double captureRateHz);
	};
}
