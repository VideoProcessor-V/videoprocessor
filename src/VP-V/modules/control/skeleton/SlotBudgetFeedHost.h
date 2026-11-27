// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// S0 / S0-HOST-RENDERMS: adapts R12 AfterPresent payloads to SlotBudgetFeed::SlotPresentFacts.
// Uses host PresentContext::renderMs and FrameContext::captureRateHz when provided (> 0),
// falling back to moduleRenderMs and the Entrance-cached / nominal rate when absent (unit tests).

#include <vprenderer/RendererExtension.h>
#include <VP-V/modules/control/skeleton/SlotBudgetFeed.h>

namespace Vpv
{
	namespace Skeleton
	{
		inline SlotPresentFacts FactsOf(const RendererExtension::FrameContext& c, const RendererExtension::PresentContext& p, VpSkeleton::SpareTrigger trigger,
			double moduleRenderMs, double lanePeriodMs)
		{
			SlotPresentFacts f;
			f.sourceSequence = c.seq > 0 ? static_cast<uint64_t>(c.seq) : 0u;
			f.trigger = trigger;
			f.plain = p.kind == RendererExtension::AfterPresentKind::Plain;
			f.rendered = p.rendered;
			f.cadenceRepeat = p.cadenceRepeat;
			f.renderMs = p.renderMs > 0.0 ? p.renderMs : moduleRenderMs;
			f.captureRateHz = c.captureRateHz > 0.0 ? c.captureRateHz : 0.0;
			f.nominalRateHz = lanePeriodMs > 0.0 ? 1000.0 / lanePeriodMs : 0.0;
			return f;
		}
	}
}
