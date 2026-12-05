// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Minimal Extended Range history-color override helper for Bill's TemporalRenderer.h
// (Hunt 2 08 #1, coordinator ruling #798). When historyColor is nullptr (the default
// on Bill's Original pathway), every helper is a complete no-op preserving 100% Bill
// Original identity. Pure C++14.

#include <libplacebo/colorspace.h>
#include <libplacebo/renderer.h>

#include <cstdint>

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
			const pl_color_space* previous = nullptr;

			Scope(const pl_color_space*& target, const pl_color_space* value) noexcept
				: slot(&target), previous(target)
			{
				target = value;
			}

			Scope(Scope&& other) noexcept
				: slot(other.slot), previous(other.previous)
			{
				other.slot = nullptr;
			}

			Scope(const Scope&) = delete;
			Scope& operator=(const Scope&) = delete;
			Scope& operator=(Scope&&) = delete;

			~Scope() noexcept
			{
				if (slot)
					*slot = previous;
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

		// Renders through Bill's TemporalRenderer::Render with the history colour override set for this call only.
		template<class TemporalRendererT>
		inline bool RenderWithHistoryColor(
			TemporalRendererT& temporal,
			pl_renderer renderer,
			const pl_frame& source,
			const pl_frame& target,
			pl_render_params& params,
			uint64_t epoch,
			const pl_color_space* historyColor)
		{
			const auto scope = MakeScope(temporal.historyColorOverride, historyColor);
			return temporal.Render(renderer, source, target, params, epoch);
		}
	}
}
