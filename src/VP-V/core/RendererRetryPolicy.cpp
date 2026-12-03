// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VP-V/gui/RendererRetryPolicy.h>

const uint32_t RendererFailureRetryMaxAttempts = 10u;
const uint32_t ShutdownBlockedRetirementDeadlineMs = 10000u;
const uint32_t ShutdownLedRestoreTimeoutMs = 3000u;

uint32_t RendererFailureRetryDelayMs(uint32_t attempt)
{
	return attempt == 0 ? 2000u :
		attempt == 1 ? 5000u :
		attempt == 2 ? 10000u :
		30000u;
}

bool RendererFailureRetryAllowed(uint32_t attemptsMade)
{
	return attemptsMade < RendererFailureRetryMaxAttempts;
}

uint32_t RendererFailureRetryStableRenderingMs()
{
	return 2u * RendererFailureRetryDelayMs(RendererFailureRetryMaxAttempts);
}

bool RendererFailureRetryShouldClear(
	bool rendering, uint64_t renderingSinceTick, uint64_t now)
{
	return rendering && renderingSinceTick != 0 && now >= renderingSinceTick &&
		now - renderingSinceTick >= RendererFailureRetryStableRenderingMs();
}

bool RendererFailureRetryShouldSchedule(uint64_t nextRetryTick)
{
	return nextRetryTick == 0;
}
