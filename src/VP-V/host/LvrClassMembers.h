// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CC slice 12 step 12.3 (refs/112 P2 interim; A20-CC ruling L2, 2026-11-21): the VP-V PRIVATE member-function declarations of
// class LibplaceboVideoRenderer, moved VERBATIM out of LibplaceboVideoRenderer.h. An Impl-extension FRAGMENT, not a header:
// included exactly ONCE, by one `// VPV-HOOK` line at the end of the class body (private section). Only declarations: no data
// member moved (class layout and construction order unchanged), no body changed (the bodies stay in the .inl files named on
// each line). Every user is a member-function body or a default member initializer (complete-class contexts), so declaring
// them at the end of the class changes no call.
// Lines moved to this fragment at 12.3: 9 declarations (8 of them counted by the Bill hook-LINE metric).
// Tracked follow-up (CC-2): the subclass / HostAccess route (refs/112 P2/P3) removes these from Bill's class.
	size_t QueueTargetVp() const;   // P10-6: defined in VP-V/modules/input/queue_timing/QueueTarget.inl   // VPV-HOOK
	static void QueueTargetThunk(const void* self, RendererExtension::QueueTargetContext& qc);   // VPV-HOOK
	static void IngressFaultThunk(void* self);   // VPV-HOOK
	void IngressHardwareArrival(VideoFrame& videoFrame);   // P10-5: defined in VP-V/modules/input/queue_timing/IngressPolicy.inl   // VPV-HOOK
	void IngressCountersBefore();   // VPV-HOOK
	void IngressAfterRate(int64_t callbackQpc);   // VPV-HOOK
	bool IngressPulldown(RendererExtension::IngressContext& ic);   // VPV-HOOK
	static bool IngressDecideThunk(void* self, RendererExtension::IngressContext& ic);   // VPV-HOOK
	double CurrentQueueHoldFraction() const;   // VPV-HOOK M2 P5b-5: defined in VP-V/modules/motion/consumers/PhaseTimeline.inl
