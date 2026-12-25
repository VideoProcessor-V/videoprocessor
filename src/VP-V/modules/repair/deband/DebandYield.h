// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// deband_vp_exclusive: the one law and the pure apply step for "VP's debander replaces libplacebo's automatic
// deband". Header-only, no host includes; the host captures Bill's projected deband once per projection
// (Capture), decides (Decide) and applies (Apply) on every projection and every live settings change.
#pragma once

#include <libplacebo/renderer.h>

#include <string>

namespace Vpv
{
namespace DebandYield
{
	// Bill's projected deband for the current projection, before any VP-V grain edit.
	// eligible = deband_strength is "auto" and deband is AUTO (an explicit light/default/off or on/off never yields).
	struct BillDebandSnapshot
	{
		bool eligible = false;
		bool on = false;
		pl_deband_params params{};
	};

	inline BillDebandSnapshot Capture(const std::string& debandStrength, bool debandIsAuto, const pl_render_params& rp)
	{
		BillDebandSnapshot snap;
		snap.eligible = debandStrength == "auto" && debandIsAuto;
		snap.on = rp.deband_params != nullptr;
		if (snap.on)
			snap.params = *rp.deband_params;
		return snap;
	}

	// F54: true when source transfer is HDR (PQ or HLG).
	inline bool IsHdrTransfer(pl_color_transfer trc)
	{
		return trc == PL_COLOR_TRC_PQ || trc == PL_COLOR_TRC_HLG;
	}

	// The single yield law. Never under the Original pathway, and never on HDR PQ/HLG sources (F54).
	inline bool Decide(const BillDebandSnapshot& bill, bool exclusive, const std::string& debandVp, bool grainGuard,
		bool originalPathway, bool hdrSource = false, double vpThreshold = -1.0)
	{
		if (originalPathway || hdrSource)
			return false;
		if (vpThreshold >= 0.0 && !(vpThreshold > 0.0))
			return false;
		return exclusive && debandVp != "off" && grainGuard && bill.eligible;
	}

	// yield: rp.deband_params = nullptr; Bill's params are kept for temporal frames (yieldedParams).
	// no yield: Bill's projected deband is restored exactly (active = bill.params) or stays off. Idempotent.
	inline void Apply(bool yield, const BillDebandSnapshot& bill, pl_render_params& rp, pl_deband_params& active,
		bool& yieldedToVp, bool& yieldedOn, pl_deband_params& yieldedParams)
	{
		if (yield)
		{
			rp.deband_params = nullptr;
			yieldedOn = bill.on;
			yieldedParams = bill.params;
			yieldedToVp = true;
			return;
		}
		if (bill.on)
		{
			active = bill.params;
			rp.deband_params = &active;
		}
		else
		{
			rp.deband_params = nullptr;
		}
		yieldedToVp = false;
		yieldedOn = false;
	}
}
}
