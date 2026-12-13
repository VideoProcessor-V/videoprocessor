// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <DebugLog.h>
#include <VP-V/core/lib/DisplayProfile.h>
#include <VP-V/core/lib/MappingPolicy.h>
#include <VP-V/core/lib/SceneDescriptor.h>
#include <VP-V/modules/output/dither/OutputDepthPolicy.h>
#include <vprenderer/LibplaceboRenderParameters.h>

#include <libplacebo/colorspace.h>

#include <cstdint>
#include <string>

namespace
{
	// DV next step (f): the display profile's EOTF from the target transfer.
	DisplayEotf TransferToDisplayEotf(enum pl_color_transfer transfer)
	{
		switch (transfer)
		{
		case PL_COLOR_TRC_BT_1886: return DisplayEotf::Bt1886;
		case PL_COLOR_TRC_SRGB: return DisplayEotf::Srgb;
		case PL_COLOR_TRC_GAMMA22: return DisplayEotf::Gamma22;
		case PL_COLOR_TRC_GAMMA24: return DisplayEotf::Gamma24;
		case PL_COLOR_TRC_PQ: return DisplayEotf::Pq;
		case PL_COLOR_TRC_HLG: return DisplayEotf::Hlg;
		case PL_COLOR_TRC_LINEAR: return DisplayEotf::Linear;
		case PL_COLOR_TRC_UNKNOWN: return DisplayEotf::Unknown;
		default: return DisplayEotf::Other;
		}
	}

	DisplayGamut PrimariesToDisplayGamut(enum pl_color_primaries primaries)
	{
		switch (primaries)
		{
		case PL_COLOR_PRIM_BT_709: return DisplayGamut::Bt709;
		case PL_COLOR_PRIM_DCI_P3:
		case PL_COLOR_PRIM_DISPLAY_P3: return DisplayGamut::DisplayP3;
		case PL_COLOR_PRIM_BT_2020: return DisplayGamut::Bt2020;
		default: return DisplayGamut::Unknown;
		}
	}
}

DisplayProfile BuildRendererDisplayProfile(double targetNits, double renderBlackNits,
	enum pl_color_transfer transfer, enum pl_color_primaries primaries,
	const std::string& displayBitDepth,
	const OutputDepthPolicy::OutputDepthDecision* outputDepth)
{
	DisplayProfileRendererSettings settings;
	settings.targetNits = targetNits;
	settings.resolvedBlackNits = LibplaceboRenderParameters::ResolveTargetBlack(
		static_cast<float>(renderBlackNits));
	settings.outputEotf = TransferToDisplayEotf(transfer);
	settings.targetGamut = PrimariesToDisplayGamut(primaries);
	settings.displayBitDepth = displayBitDepth;
	if (outputDepth != nullptr)
	{
		settings.queriedLinkBitDepth = outputDepth->linkBitDepth;
		settings.resolvedEffectiveBitDepth = outputDepth->effectiveColorDepth;
		settings.linkDepthAutoMatched = outputDepth->autoMatched;
	}
	return DisplayProfiles::FromRendererSettings(settings);
}

DisplayProfile BuildRendererDisplayProfile(double targetNits, double renderBlackNits,
	enum pl_color_transfer transfer, enum pl_color_primaries primaries,
	const std::string& displayBitDepth)
{
	return BuildRendererDisplayProfile(targetNits, renderBlackNits, transfer, primaries, displayBitDepth, nullptr);
}

// DV next step (f): build the display profile from target settings and verify
// the mapping policy reproduces the HDR metadata given to libplacebo bit for bit.
DisplayProfile EvaluateSceneDisplayProfileShadow(const SceneDescriptor& frameScene,
	const pl_hdr_metadata& imageHdr, double targetNits, double renderBlackNits,
	enum pl_color_transfer transfer, enum pl_color_primaries primaries,
	const std::string& displayBitDepth,
	uint32_t& matchLoggedSources, uint32_t& mismatchLoggedSources,
	const OutputDepthPolicy::OutputDepthDecision* outputDepth,
	const MappingPolicy* activePolicy)
{
	const DisplayProfile displayProfile = BuildRendererDisplayProfile(
		targetNits, renderBlackNits, transfer, primaries, displayBitDepth, outputDepth);
	const MappingPolicy mappingPolicy = activePolicy ? *activePolicy : MappingPolicies::Default();
	const pl_hdr_metadata mapped = MappingPolicies::ToLibplaceboHdrMetadata(
		frameScene, displayProfile, mappingPolicy);
	const bool sameMapping = MappingPolicies::SameHdrMetadataBits(mapped, imageHdr);
	const uint32_t sourceBit = 1u << static_cast<unsigned>(frameScene.source);
	if (sameMapping && !(matchLoggedSources & sourceBit))
	{
		matchLoggedSources |= sourceBit;
		DebugLog::Log("Scene descriptor: source=%s mapping=%s reproduces the HDR metadata given to libplacebo "
			"(bit-identical); display profile peak=%.2f black=%.5f eotf=%s gamut=%s link_bits=%d own_dynamic_mapping=%d",
			ToString(frameScene.source), ToString(mappingPolicy.curve), displayProfile.peakNits,
			displayProfile.blackNits, ToString(displayProfile.eotf), ToString(displayProfile.gamut),
			displayProfile.linkBitDepth, displayProfile.doesOwnDynamicMapping ? 1 : 0);
	}
	else if (!sameMapping && !(mismatchLoggedSources & sourceBit))
	{
		mismatchLoggedSources |= sourceBit;
		DebugLog::Log("Scene descriptor: MISMATCH source=%s mapping=%s: mapped min=%.7g max=%.7g cll=%.7g fall=%.7g "
			"max_pq_y=%.7g avg_pq_y=%.7g; libplacebo min=%.7g max=%.7g cll=%.7g fall=%.7g max_pq_y=%.7g avg_pq_y=%.7g "
			"(the existing values stay in use)",
			ToString(frameScene.source), ToString(mappingPolicy.curve),
			mapped.min_luma, mapped.max_luma, mapped.max_cll, mapped.max_fall, mapped.max_pq_y, mapped.avg_pq_y,
			imageHdr.min_luma, imageHdr.max_luma, imageHdr.max_cll,
			imageHdr.max_fall, imageHdr.max_pq_y, imageHdr.avg_pq_y);
	}
	return displayProfile;
}

DisplayProfile EvaluateSceneDisplayProfileShadow(const SceneDescriptor& frameScene,
	const pl_hdr_metadata& imageHdr, double targetNits, double renderBlackNits,
	enum pl_color_transfer transfer, enum pl_color_primaries primaries,
	const std::string& displayBitDepth,
	uint32_t& matchLoggedSources, uint32_t& mismatchLoggedSources)
{
	return EvaluateSceneDisplayProfileShadow(frameScene, imageHdr, targetNits, renderBlackNits,
		transfer, primaries, displayBitDepth, matchLoggedSources, mismatchLoggedSources, nullptr, nullptr);
}
