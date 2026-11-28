// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>

// Post-merge audit 2026-10-17 & Bug hunt 2026-10-17: automatic renderer retry
// cap and shutdown retirement/LED-restore timeouts.
constexpr uint32_t RendererFailureRetryMaxAttempts = 10u;
constexpr uint32_t ShutdownBlockedRetirementDeadlineMs = 10000u;
constexpr uint32_t ShutdownLedRestoreTimeoutMs = 3000u;

uint32_t RendererFailureRetryDelayMs(uint32_t attempt);
bool RendererFailureRetryAllowed(uint32_t attemptsMade);
uint32_t RendererFailureRetryStableRenderingMs();
bool RendererFailureRetryShouldClear(bool rendering, uint64_t renderingSinceTick, uint64_t now);
bool RendererFailureRetryShouldSchedule(uint64_t nextRetryTick);
