// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/FallbackCatalog.h>

#include <string>

// The "Fallbacks engaged" entry for a Dolby Vision tunnel picture presented black because its metadata or
// tunnel header was lost (IN-A-01; ADR-0001 no silent fallbacks). Header-only, pure, C++14. The renderer, not the
// reader adapter, is the caller: DvHostStage::OnTunnelState (render thread, from PlanOutputs, before Bill's black
// branch) builds the facts from the frame's converted payload and lists the existing "Dolby Vision metadata" row.
namespace VpDvResync
{
	// Stable id of the entry (the plain text in FallbackPlainText.h keys on it).
	inline const char* DvMetadataBlackId() { return "Dolby Vision metadata"; }

	struct DvBlackFacts
	{
		bool tunnelActive;         // a DV tunnel picture (not the SDR passthrough fallback)
		bool havePayload;          // the conversion produced a payload for this frame
		bool dmValid;              // the payload's DM is valid
		bool requiresBlackFrame;   // the formatter's verdict: confirmed tunnel, header or DM lost
		bool container12Bit;       // R12B / R12L: a 12-bit RGB container cannot carry the tunnel
	};

	// The constant reason (a literal) while the picture is black for a lost DM or header, else nullptr.
	// A pre-lock picture (no DM yet, requiresBlackFrame false) is normal acquisition and is not listed.
	inline const char* DvMetadataBlackReason(const DvBlackFacts& f)
	{
		if (!f.tunnelActive || (f.havePayload && !f.requiresBlackFrame))
			return nullptr;
		if (!f.havePayload)
			return "no converted Dolby Vision picture: black";
		if (f.container12Bit)
			return "a 12-bit RGB container cannot carry the Dolby Vision tunnel: black";
		if (!f.dmValid)
			return "metadata lost: black until fresh metadata";
		return "no valid tunnel header: black until a trusted picture";
	}

	inline FallbackCatalog::Decision DvMetadataBlack(const DvBlackFacts& f)
	{
		const char* reason = DvMetadataBlackReason(f);
		if (!reason)
			return FallbackCatalog::Released(DvMetadataBlackId());
		return FallbackCatalog::Engaged(DvMetadataBlackId(), reason);
	}
}
