// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CC slice 12 step 12.4 (refs/112 P2 interim; A20-CC ruling L2): the render-ahead Presenter member and its first alias
// references, moved VERBATIM out of LibplaceboVideoRenderer.cpp's Impl struct. Included exactly ONCE, by one `// VPV-HOOK` line
// at the SAME place in the Impl body, so the member order, the class layout and the construction order are unchanged. Not a
// header; no other translation unit may include it. The later render-ahead aliases (renderAheadHeld's line,
// renderAheadIntervalPresents, renderAheadLastMainInterval) sit between Bill-era members and stay in place. Tracked follow-up
// (CC-2): the aliases go with their last readers (P6 rest), then the Presenter moves to the hub keyed by host.
// Lines moved to this fragment at 12.4: 13 (12 metric-counted; renderAheadExtraTimerModes is an untagged VP-V member that
// sits inside the run and keeps its place in the order).
	// VPV-HOOK M2 P6-4: the state lives in the Presenter (VP-V/modules/output/presentation/   // VPV-HOOK
	// RenderAheadPolicy.h); one alias per member until P6 rest moves the present clusters.   // VPV-HOOK
	RenderAhead::Presenter renderAheadPresenter;   // VPV-HOOK
	RenderAhead::Schedule& renderAheadSchedule = renderAheadPresenter.schedule;   // VPV-HOOK
	RenderAhead::CostWindow& renderAheadNewFrameCost = renderAheadPresenter.newFrameCost;   // VPV-HOOK
	RenderAhead::KnownCost& renderAheadExtraCostOwn = renderAheadPresenter.extraCostOwn;   // VPV-HOOK
	RenderAhead::KnownCost& renderAheadExtraCostExternal = renderAheadPresenter.extraCostExternal;   // VPV-HOOK
	RenderAhead::KnownCost& renderAheadEstimateCost = renderAheadPresenter.estimateCost;   // VPV-HOOK
	std::deque<std::pair<unsigned long long, bool>> renderAheadExtraTimerModes;   // timer serial -> de-judder vectors
	RenderAhead::GateEpoch& renderAheadEpoch = renderAheadPresenter.epoch;   // VPV-HOOK
	RenderAhead::SustainedLateness& renderAheadDriftLateness = renderAheadPresenter.driftLateness;   // VPV-HOOK
	RenderAhead::CreditLatch& renderAheadCredit = renderAheadPresenter.credit;   // VPV-HOOK
	RenderAhead::ChainDepth& renderAheadChainDepth = renderAheadPresenter.chainDepth;   // VPV-HOOK
