// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>

namespace Vpv
{
	namespace Ingress
	{
		struct CaptureSignature;
		struct CadenceFacts;
		struct IngressState;

		// Updates capture-repeat and (when pulldownOn) pulldown-repeat state from a single frame signature.
		// Defined out-of-line in IngressPolicy.cpp so IngressPolicy.inl and unit tests share the exact production law.
		bool StepSignatureAndPulldown(
			uint64_t sig,
			CaptureSignature& cap,
			uint64_t& pdSig,
			bool pdOn,
			CadenceFacts& f);

		// Applies pulldown_fixes / cadence_class_fixes toggles onto IngressState's detector and film clock.
		void ApplyPulldownSettingsIfChanged(IngressState& state, bool fixes, bool classFixes);

		// Must-Fix #4 (keep film lock on seek with timestamp break): when resync_event is not driving,
		// a live seek reset (liveResetReq && !resetReq) on a locked film cadence keeps the lock AND
		// sets absorb = true so a concurrent timestamp gap (gapBefore) does not reset m_pulldown.
		inline bool ResolveKeepFilmLockOnLiveReset(
			bool driving,
			bool liveResetReq,
			bool resetReq,
			bool locked,
			bool& outAbsorb)
		{
			const bool keep = !driving && liveResetReq && !resetReq && locked;
			if (keep)
				outAbsorb = true;
			return keep;
		}
	}
}
