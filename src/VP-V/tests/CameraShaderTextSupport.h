// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Test support for the camera-variant shader texts (lane A, T2/T6/T10/T14): the camera text is the base text with ONE small region
// replaced, so a camera-off frame builds today's shader and cache key. These helpers compare the two texts structurally.
#include <algorithm>
#include <string>

namespace CameraShaderText
{
	inline std::string StripCr(std::string s)
	{
		s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
		return s;
	}

	inline bool Has(const std::string& text, const char* needle)
	{
		return text.find(needle) != std::string::npos;
	}

	// The size of the region of `base` that the variant changed: the base minus its common prefix and common suffix with the variant.
	inline size_t ChangedBaseBytes(const std::string& baseIn, const std::string& variantIn)
	{
		const std::string base = StripCr(baseIn), variant = StripCr(variantIn);
		size_t p = 0;
		while (p < base.size() && p < variant.size() && base[p] == variant[p])
			++p;
		size_t s = 0;
		while (s < base.size() - p && s < variant.size() - p && base[base.size() - 1 - s] == variant[variant.size() - 1 - s])
			++s;
		return base.size() - p - s;
	}

	inline bool HasAnyCameraToken(const std::string& text)
	{
		return Has(text, "camera_field_vector") || Has(text, "camera_grid") || Has(text, "camera_enabled") ||
			Has(text, "camera_model") || Has(text, "gcr_prev_centre");
	}
}
