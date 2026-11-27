// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V Dolby Vision fidelity host helpers (libplacebo-facing, Tier 1: T1.1, T1.2, T1.4).
// Declaration-only header; all bodies live in DvHostFidelity.cpp.
#include <VP-V/modules/input/signal/DvFidelityMetadata.h>
#include <libplacebo/colorspace.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/colorspace.h>

#include <cstdint>

namespace DvHostFidelity
{
	struct FrameState
	{
		bool authoritativeDvL1 = false;
		bool lastFrameSceneRefresh = false;
		bool hasSceneRefreshSequence = false;
		uint64_t lastSceneRefreshSequence = 0;
	};

	struct ColorMapSwitchState
	{
		enum pl_hdr_metadata_type configuredMeta = PL_HDR_METADATA_ANY;
		enum pl_hdr_metadata_type appliedMeta = PL_HDR_METADATA_ANY;
		bool metaOverridden = false;
		bool configuredDynamicTarget = true;
		bool appliedDynamicTarget = false;
		float configuredFilmStrength = 0.3f;
		float appliedFilmStrength = 0.0f;
		bool dolbyOverridden = false;
	};

	DvFidelity::GamutClass GamutFromPlPrimaries(enum pl_color_primaries prim);
	void PrepareDvFidelityFrame(FrameState& st, pl_frame& renderImage, const DolbyVisionTunnelFrameMetadata* dm, const DvFidelity::FrameExtension* ext, bool dolbyStyleWanted, bool isFreshFrame, uint64_t sourceSequence, pl_renderer processingRenderer);
	void ApplyColorMapSwitch(ColorMapSwitchState& st, pl_color_map_params& params, bool wantCieY, bool wantDolbyStyle);
	void ResetColorMapSwitch(ColorMapSwitchState& st);
}
