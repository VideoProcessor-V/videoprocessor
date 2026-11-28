// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Audit H2 (one motion source, vp-reuse-vectors-downstream / vp-vector-validity): the ONLY production camera input of Fast
// Objects is the shared camera product (P7 CameraMotion records, CameraLink::Usable is the one verdict gate). This header maps
// two records onto ResidualInput's camera fields. A record that is missing, stale (another pair) or not usable leaves that
// side unusable: Stage A then abstains (AbstainReason::NoUsableCamera, "paused (shared camera unusable for this pair)") and
// Diagnostics::sharedCameraUnusable is set. Nothing here searches, estimates or overrides a camera.
// The evaluation-only stand-in (Config::evaluationCameraStandIn, FastObjectResidualRef.h) is a separate, default-OFF test aid.
// Pure, header-only, C++14, no Windows headers.
#pragma once

#include <cmath>
#include <cstdint>

#include "../global_model/CameraMotion.h"
#include "../global_model/link/CameraUsable.h"
#include "FastObjectResidualRef.h"

namespace FastObjects
{
	struct SharedCameraVerdict
	{
		bool prevUsable = false;       // H_{t-1 -> t}
		bool nextUsable = false;       // H_{t -> t+1} (bidirectional) or H_{t-2 -> t-1} (causalTwoBack)
		bool prevMissing = false;      // no record, or the record is for another pair
		bool nextMissing = false;
		bool dynamicTexture = false;   // either record carries kVerdictDynamicTexture
		const char* prevWhy = nullptr; // CameraLink::NotUsedText of the prev record (null = usable / missing)
		const char* nextWhy = nullptr;

		bool BothUsable() const { return prevUsable && nextUsable; }
	};

	// Registration sigma of one record in source px: the fit's 3-sigma agreement threshold / 3 (ResidualInput::camSigmaPx contract).
	inline double SharedCameraSigmaPx(const CameraModel::CameraMotion& r)
	{
		return (r.absThresholdPx > 0.0 && std::isfinite(r.absThresholdPx)) ? r.absThresholdPx / 3.0 : 0.0;
	}

	// Fills io.camPrevToCur / camCurToNext / camPrevUsable / camNextUsable / camSigmaPx / dynamicTextureVeto from the shared records.
	//  prev: the record of pair (prevFrom -> prevTo) = (t-1 -> t).
	//  next: bidirectional (t -> t+1); with io.causalTwoBack, (t-2 -> t-1) (ResidualInput's causal convention).
	// A record is taken only when its pairFrom / pairTo equal the expected pair (a stale record is never borrowed).
	inline SharedCameraVerdict ApplySharedCamera(
		const CameraModel::CameraMotion* prev, uint64_t prevFrom, uint64_t prevTo,
		const CameraModel::CameraMotion* next, uint64_t nextFrom, uint64_t nextTo,
		ResidualInput& io)
	{
		SharedCameraVerdict v;
		io.camPrevUsable = false;
		io.camNextUsable = false;
		io.camSigmaPx = 0.0;
		io.dynamicTextureVeto = false;
		double sigma = 0.0;

		const bool prevMatches = prev != nullptr && prev->pairFrom == prevFrom && prev->pairTo == prevTo;
		v.prevMissing = !prevMatches;
		if (prevMatches)
		{
			v.dynamicTexture = v.dynamicTexture || (prev->verdictFlags & CameraModel::kVerdictDynamicTexture) != 0u;
			if (CameraLink::Usable(*prev))
			{
				io.camPrevToCur = prev->params;
				io.camPrevUsable = true;
				v.prevUsable = true;
				sigma = std::fmax(sigma, SharedCameraSigmaPx(*prev));
			}
			else
			{
				v.prevWhy = CameraLink::NotUsedText(*prev);
			}
		}

		const bool nextMatches = next != nullptr && next->pairFrom == nextFrom && next->pairTo == nextTo;
		v.nextMissing = !nextMatches;
		if (nextMatches)
		{
			v.dynamicTexture = v.dynamicTexture || (next->verdictFlags & CameraModel::kVerdictDynamicTexture) != 0u;
			if (CameraLink::Usable(*next))
			{
				io.camCurToNext = next->params;
				io.camNextUsable = true;
				v.nextUsable = true;
				sigma = std::fmax(sigma, SharedCameraSigmaPx(*next));
			}
			else
			{
				v.nextWhy = CameraLink::NotUsedText(*next);
			}
		}

		io.camSigmaPx = sigma;
		io.dynamicTextureVeto = v.dynamicTexture;
		v.prevUsable = io.camPrevUsable;
		v.nextUsable = io.camNextUsable;
		return v;
	}
}
