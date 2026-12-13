// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Internal shared constants for split TdV2ChromaGpu translation units.
#pragma once

namespace TdV2
{
namespace Gpu
{
	// Width of chCounterSummaryTex_: texels 0-1 = C5 live summary, texel 2 = P-TD2 D1 anchor held-out veto count.
	constexpr int kChCounterTexW = 3;
} // namespace Gpu
} // namespace TdV2
