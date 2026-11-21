// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CC slice 12 step 12.4 (refs/112 P2 interim; A20-CC ruling L2): the vector engine and estimate state members and their alias
// references, moved VERBATIM out of LibplaceboVideoRenderer.cpp's Impl struct. Included exactly ONCE, by one `// VPV-HOOK` line
// at the SAME place in the Impl body, so the member order, the class layout and the construction order are unchanged. Not a
// header; no other translation unit may include it. Tracked follow-up (CC-2): each alias goes with its last reader
// (VP-V/modules/motion/estimation/HOOKS.md), then the state moves to the hub keyed by host (refs/112 P2 end state).
// Lines moved to this fragment at 12.4: 27 (27 metric-counted: the whole `// VPV-HOOK` ... `// VPV-HOOK-END` block).
	// VPV-HOOK
	VpMotion::VectorEngine vectorEngine{ this, &VpMotion::InvalidateHost<Impl> };   // registered for IVectorEngine (vpv.vector_engine.v1) under this host; queue-event invalidations reach RequestMotionInvalidate
	VectorDemand::Decision& vectorDemand = vectorEngine.vectorDemand;
	std::atomic<int>& queueAheadCapacity = vectorEngine.queueAheadCapacity;
	MotionValidity::State& motionValidity = vectorEngine.motionValidity;
	using MotionShadowField = VpMotion::VectorEngineState::MotionShadowField;
	VpMotion::MotionSegment<MotionShadowField>& motionSegment = vectorEngine.motionSegment;
	std::atomic<double>& motionHandoffMaxMs = vectorEngine.motionHandoffMaxMs;
	std::atomic<double>& motionHandoffTotalMs = vectorEngine.motionHandoffTotalMs;
	std::atomic<unsigned long long>& motionHandoffCount = vectorEngine.motionHandoffCount;
	uint64_t& motionInvalidations = vectorEngine.motionInvalidations;
	// P5a-5: the estimate state (item a; VP-V/modules/motion/estimation/EstimateState.h).
	VpMotion::EstimateState<QueuedFrame::ConvertedPayload> vectorEstimate{ vectorEngine };
	pl_tex (&dejudderNextTextures)[2] = vectorEstimate.dejudderNextTextures;
	std::shared_ptr<const QueuedFrame::ConvertedPayload>& dejudderAheadPayload = vectorEstimate.dejudderAheadPayload;
	uint64_t& dejudderAheadPayloadSequence = vectorEstimate.dejudderAheadPayloadSequence;
	pl_tex (&dejudderAheadTextures)[2] = vectorEstimate.dejudderAheadTextures;
	Dejudder::AheadSchedule& dejudderAhead = vectorEstimate.dejudderAhead;
	using DejudderUploadLayout = VpMotion::EstimateState<QueuedFrame::ConvertedPayload>::DejudderUploadLayout;
	DejudderUploadLayout& dejudderLayout = vectorEstimate.dejudderLayout;
	std::unique_ptr<Dejudder::MotionWarp>& dejudder = vectorEstimate.dejudder;
	uint64_t& dejudderEstimatedSequence = vectorEstimate.dejudderEstimatedSequence;
	uint64_t& dejudderEstimatedEpoch = vectorEstimate.dejudderEstimatedEpoch;
	CComPtr<IDXGIAdapter3>& motionEngineBudgetAdapter = vectorEstimate.motionEngineBudgetAdapter;
	bool& motionEngineWarmPending = vectorEstimate.motionEngineWarmPending;
	uint64_t& dejudderLiveFieldFrom = vectorEstimate.dejudderLiveFieldFrom;
	// VPV-HOOK-END
