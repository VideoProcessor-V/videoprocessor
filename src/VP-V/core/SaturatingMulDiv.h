// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <stdint.h>

// Bug hunt 2 (2026-10-17, M2/L11): overflow-safe round((a * b) / div) for
// clock conversions. The 128-bit product never overflows; when the quotient
// itself would not fit the result saturates instead of faulting (_udiv128
// raises #DE on quotient overflow) or wrapping.
uint64_t U64_MulDivRoundSaturating(uint64_t a, uint64_t b, uint64_t div);

// Signed variant: round half away from zero, saturating at INT64_MIN/MAX.
// Exact for every input whose true result fits in int64 (any tick count and
// any clock frequency), so long sessions keep sub-tick precision.
int64_t I64_MulDivRoundSaturating(int64_t a, int64_t b, int64_t div);
