// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CC slice 12 step 12.4 (refs/112 P2 interim; A20-CC ruling L2): the de-judder policy state member and its alias references,
// moved VERBATIM out of LibplaceboVideoRenderer.cpp's Impl struct. Included exactly ONCE, by one `// VPV-HOOK` line at the SAME
// place in the Impl body, so the member order, the class layout and the construction order are unchanged. Not a header; no
// other translation unit may include it. Tracked follow-up (CC-2): each alias goes with its last reader (module README alias
// table), then the state moves to the hub keyed by host (refs/112 P2 end state).
// Lines moved to this fragment at 12.4: 24 (1 metric-counted).
	// VPV-HOOK M2 P5b-2: the de-judder policy and per-vsync timeline state (VP-V/modules/motion/consumers/DejudderState.h);
	// one alias per moved member, deleted with its last reader outside the module (module README, alias table).
	VpMotion::DejudderPolicyState dejudderPolicy;
	DejudderPolicy::Reason& dejudderReason = dejudderPolicy.dejudderReason;
	unsigned long long& dejudderReasonChangesNotLogged = dejudderPolicy.dejudderReasonChangesNotLogged;
	uint32_t& diagLastHoldCode = dejudderPolicy.diagLastHoldCode;
	bool& dejudderExtrasAllowed = dejudderPolicy.dejudderExtrasAllowed;
	bool& interpolating = dejudderPolicy.interpolating;
	float& dejudderEffectiveStrength = dejudderPolicy.dejudderEffectiveStrength;
	int& dejudderEvenCycle = dejudderPolicy.dejudderEvenCycle;
	bool& smoothMotionEngine = dejudderPolicy.smoothMotionEngine;
	double& dejudderSourceHz = dejudderPolicy.dejudderSourceHz;
	DejudderPolicy::LatencyFloor& dejudderLatencyFloor = dejudderPolicy.dejudderLatencyFloor;
	double& dejudderCallLatency = dejudderPolicy.dejudderCallLatency;
	double& dejudderLoggedFloor = dejudderPolicy.dejudderLoggedFloor;
	uint64_t& dejudderPhaseGeneration = dejudderPolicy.dejudderPhaseGeneration;
	bool& dejudderPhaseLogPending = dejudderPolicy.dejudderPhaseLogPending;
	double& dejudderPredictedVsync = dejudderPolicy.dejudderPredictedVsync;
	uint64_t& dejudderPredictedGeneration = dejudderPolicy.dejudderPredictedGeneration;
	uint64_t& dejudderPredictedSequence = dejudderPolicy.dejudderPredictedSequence;
	bool& vpTimelineActive = dejudderPolicy.vpTimelineActive;
	bool& vpSkipOutput = dejudderPolicy.vpSkipOutput;
	double& vpOutputPhase = dejudderPolicy.vpOutputPhase;
	// VPV-HOOK-END
