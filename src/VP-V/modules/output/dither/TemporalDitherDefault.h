// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <string>

// The VP-V default for temporal_dither (owner 2026-12-05): "auto" runs VP's temporal sigma-delta, and says so.
// Header-only, no libplacebo; usable from Config text and from the renderer's status lines.
namespace TemporalDitherDefault
{
	constexpr const char* kReason = "VP-V default: it keeps gradients smooth on 8-bit display links";

	// True when the mode puts VP's sigma-delta rule in the shader list: auto (the default) and sigma_delta.
	inline bool LoadsSigmaDelta(const std::string& mode)
	{
		return mode == "auto" || mode == "sigma_delta";
	}

	// The Ctrl+I line. sigmaDeltaLoaded: the chain really holds the loaded sigma-delta hook.
	inline std::string StatusLine(const std::string& mode, bool sigmaDeltaLoaded)
	{
		if (LoadsSigmaDelta(mode))
		{
			if (!sigmaDeltaLoaded)
				return "Dither: VP temporal sigma-delta wanted but not loaded (see Fallbacks engaged)";
			return mode == "auto"
				? std::string("Dither: VP temporal sigma-delta (") + kReason + ")"
				: std::string("Dither: VP temporal sigma-delta (chosen)");
		}
		if (mode == "off")
			return "Dither: off (chosen)";
		return "Dither: libplacebo (chosen)";
	}
}
