// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Plan 58 T1 / B3 (call-site group B): the vector engine's fallback entries synced in one call.
// The host (LibplaceboVideoRenderer::Impl::UpdateVectorEngine) used to sync three entries inline;
// this adds the fourth, "vector producer" (the look-ahead stopped and is restarting with back-off,
// FallbackCatalog::VectorProducer), which had no call site. Render thread only.
//
// Templated on the host Impl, which provides: vectorDemand, vectorProducerSkipSustained,
// vectorGlobalMissSustained, motionProducer (a smart pointer to MotionAhead::Producer, may be
// null) and SyncFallback(const FallbackCatalog::Decision&).
#include <VP-V/core/FallbackCatalog.h>

#include "MotionAheadProducer.h"

namespace VectorEngineFallbackSync
{
	template <class Impl>
	void Sync(Impl& impl)
	{
		impl.SyncFallback(FallbackCatalog::VectorEngine(impl.vectorDemand));
		impl.SyncFallback(FallbackCatalog::VectorEngineProducer(impl.vectorProducerSkipSustained));
		impl.SyncFallback(FallbackCatalog::VectorEngineGlobal(impl.vectorGlobalMissSustained));
		MotionAhead::Producer::Health health;   // no producer: not recovering
		if (impl.motionProducer)
			health = impl.motionProducer->GetHealth();
		impl.SyncFallback(FallbackCatalog::VectorProducer(impl.vectorDemand.producer, health.recovering, health.stops, health.error));
	}

	// vector_demand off: every entry of the group is released.
	template <class Impl>
	void Release(Impl& impl)
	{
		impl.SyncFallback(FallbackCatalog::Released("vector_engine"));
		impl.SyncFallback(FallbackCatalog::Released("vector_engine_producer"));
		impl.SyncFallback(FallbackCatalog::Released("vector_engine_global"));
		impl.SyncFallback(FallbackCatalog::Released("vector producer"));
	}
}
