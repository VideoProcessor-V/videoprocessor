// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Minimal Extended Range history-color override helper for Bill's TemporalRenderer.h
// (Hunt 2 08 #1, coordinator ruling #798). When historyColor is nullptr (the default
// on Bill's Original pathway), every helper is a complete no-op preserving 100% Bill
// Original identity. Pure C++14.

#include <libplacebo/colorspace.h>

namespace Vpv
{
	namespace TemporalHistoryColor
	{
		struct CacheEntry
		{
			bool hasOverride = false;
			pl_color_space color{};

			bool Matches(const pl_color_space* overrideColor) const noexcept
			{
				return hasOverride == (overrideColor != nullptr) &&
					(!overrideColor || pl_color_space_equal(&color, overrideColor));
			}

			void Record(const pl_color_space* overrideColor) noexcept
			{
				hasOverride = (overrideColor != nullptr);
				if (overrideColor)
					color = *overrideColor;
			}
		};

		struct Scope
		{
			const pl_color_space** slot = nullptr;

			Scope(const pl_color_space*& target, const pl_color_space* value) noexcept
				: slot(&target)
			{
				target = value;
			}

			Scope(Scope&& other) noexcept
				: slot(other.slot)
			{
				other.slot = nullptr;
			}

			Scope(const Scope&) = delete;
			Scope& operator=(const Scope&) = delete;
			Scope& operator=(Scope&&) = delete;

			~Scope() noexcept
			{
				if (slot)
					*slot = nullptr;
			}
		};

		inline Scope MakeScope(const pl_color_space*& target, const pl_color_space* value) noexcept
		{
			return Scope(target, value);
		}

		inline void Apply(const pl_color_space* overrideColor, pl_color_space& inputColor) noexcept
		{
			if (overrideColor)
				inputColor = *overrideColor;
		}
	}
}
