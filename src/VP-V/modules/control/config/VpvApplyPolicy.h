// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Header-only VP-V live-apply classification fallback invoked from Bill's
// ConfigurationApplyPolicy.h (2 minimal 1-line hooks). Keeps VP-V sections
// ([vpv], [vpv.camera], [vpv.skeleton], [ambient], [led_drive*], [dynamic_drive*],
// [projector*]) on live apply / renderer restart instead of Bill's default SaveOnly.

#include <string>

namespace Vpv
{
	namespace ApplyPolicyDetail
	{
		inline bool HasPrefix(const std::string& value, const char* prefix)
		{
			const size_t len = std::char_traits<char>::length(prefix);
			return value.size() >= len && value.compare(0, len, prefix) == 0;
		}

		inline bool IsVpvLiveSection(const std::string& normalized)
		{
			return normalized == "vpv" ||
				normalized == "vpv.camera" ||
				normalized == "vpv.skeleton" ||
				normalized == "ambient" ||
				normalized == "led_drive" ||
				HasPrefix(normalized, "led_drive.") ||
				normalized == "dynamic_drive" ||
				HasPrefix(normalized, "dynamic_drive.") ||
				normalized == "projector" ||
				HasPrefix(normalized, "projector.") ||
				normalized == "calibration" ||
				HasPrefix(normalized, "calibration.");
		}

		inline std::string ToLowerAscii(const std::string& value)
		{
			std::string out = value;
			for (size_t i = 0; i < out.size(); ++i)
			{
				const char c = out[i];
				if (c >= 'A' && c <= 'Z')
					out[i] = static_cast<char>(c - 'A' + 'a');
			}
			return out;
		}

		inline bool IsVpvRestartKey(const std::string& section, const std::string& key)
		{
			if (section != "vpv" && section != "vprenderer" && section != "vpvr.display" && section != "display")
				return false;
			return key == "pipeline_original_pathway" ||
				key == "pipeline_order" ||
				key == "pipeline_entrance_once" ||
				key == "output_segments_merged" ||
				key == "frame_analysis_store" ||
				key == "resync_event" ||
				key == "entrance_gpu_drain";
		}

		// OD-05: keys whose change rebuilds the renderer pipeline/FBO graph without a full process restart.
		inline bool IsVpvRendererRebuildKey(const std::string& normalizedSection, const std::string& normalizedKey)
		{
			const std::string sec = ToLowerAscii(normalizedSection);
			const std::string key = ToLowerAscii(normalizedKey);
			const bool rendererSection =
				sec == "vprenderer" ||
				HasPrefix(sec, "vprenderer.") ||
				HasPrefix(sec, "vpvr.") ||
				sec == "display" ||
				sec == "vpv";
			if (!rendererSection)
				return false;
			return key == "fbo_float32" || key == "dejudder_warp_stage";
		}

		inline bool IsVpvInterfaceKey(const std::string& section, const std::string& key)
		{
			if (section != "vpv")
				return false;
			return key == "activity_toast" ||
				key == "activity_toast_corner" ||
				key == "activity_toast_seconds" ||
				key == "retirement_a" ||
				key == "retirement_b" ||
				key == "retirement_c" ||
				key == "retirement_d";
		}

		template<class ActionT>
		inline ActionT ClassifySectionFallback(const std::string& normalized)
		{
			if (IsVpvLiveSection(normalized))
				return ActionT::ApplyProfiles;
			return ActionT::SaveOnly;
		}

		template<class ActionT>
		inline ActionT ClassifyChangeFallback(
			const std::string& section,
			const std::string& key,
			ActionT baseAction)
		{
			if (IsVpvRestartKey(section, key))
				return ActionT::RestartRenderer;
			if (section == "vpv" && key == "rpc_sidecar_allow_lan")
				return ActionT::SaveOnly;   // read when the sidecar server starts
			if (IsVpvInterfaceKey(section, key))
				return ActionT::ApplyInterface;
			return baseAction;
		}
	}

	namespace ApplyPolicy
	{
		inline bool IsVpvRendererRebuildKey(const std::string& normalizedSection, const std::string& normalizedKey)
		{
			return ApplyPolicyDetail::IsVpvRendererRebuildKey(normalizedSection, normalizedKey);
		}
		inline bool IsVpvDialogRendererRebuildKey(const std::string& normalizedSection, const std::string& normalizedKey)
		{
			const std::string sec = ApplyPolicyDetail::ToLowerAscii(normalizedSection);
			const std::string key = ApplyPolicyDetail::ToLowerAscii(normalizedKey);
			return ApplyPolicyDetail::IsVpvRendererRebuildKey(sec, key)
				|| ApplyPolicyDetail::IsVpvRestartKey(sec, key)
				|| (sec == "general" && key == "use_frame_queue");
		}
	}
}
