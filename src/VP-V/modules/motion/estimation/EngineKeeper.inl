// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P5a-5 (doc 52 section 3.1 item e): the idle motion engine keeper - the warm-up estimate at a source's start and
// the DXGI video-memory budget reading behind MotionEngineIdle::Keeper. Moved VERBATIM out of
// LibplaceboVideoRenderer.cpp (only the signatures gained the Impl:: qualification; default arguments stay on the
// declarations in Impl). These are out-of-line member definitions of the renderer's Impl: this file is included ONCE,
// by VectorEngineEstimate.inl, which LibplaceboVideoRenderer.cpp includes right after the Impl struct. It is not a
// stand-alone header and no other translation unit may include it. Render thread (renderMutex held), as before.
// The engine state they use (dejudder, motionEngineIdle, motionEngineBudgetAdapter, motionEngineWarm*) lives in
// VpMotion::EstimateState (EstimateState.h) and is reached through the Impl aliases (HOOKS.md section 4).
#pragma once

#include <VP-V/core/VramUsers.h>

#include "MotionWarmupHost.inl"

// H3 F4 follow-up: create the matcher, its optical-flow engine and textures, and the
// interpolator's planes and passes once, on A's own planes (A -> A); nothing they produce
// is used (no live field, no picture), and the history is forgotten.
void VpvHostAccess::ImplFn::WarmIdleMotionEngine(
	VpvHostAccess::ImplState& self,
	const VideoFrameFormatterOutputContract& contract,
	bool lossless422,
	bool nativeRgb)
{
	// W2-C1 (H3Idle): a permanent bail (the source's format never takes the matcher) ends the warm-up for this source; a transient
	// one (textures or the render device not there yet) keeps it pending for the next frame. Every bail is logged (a transient
	// reason once per change).
	if (nativeRgb || self.dejudderRgbLuma)
	{
		self.motionEngineWarmPending = false;
		DebugLog::Log("Motion engine: idle warm-up skipped (%s)", nativeRgb ? "native RGB" : "RGB luma");
		return;
	}
	const char* transient = !self.d3d11 || !self.d3d11->gpu ? "no render device yet" : (!self.textures[0] || !self.textures[1]) ? "no source textures yet" :
		self.MotionEstimateHeld() ? "motion shader warm-up not ready" : nullptr;   // fix soak-shader: the worker compiles, this finds a cache hit
	if (transient)
	{
		if (self.vectorEngine.motionWarmSkipLogged != transient)
		{
			self.vectorEngine.motionWarmSkipLogged = transient;
			DebugLog::Log("Motion engine: idle warm-up skipped (%s; retried next frame)", transient);
		}
		return;
	}
	self.motionEngineWarmPending = false;
	self.vectorEngine.motionWarmSkipLogged = nullptr;
	++self.vectorEngine.WorkCounters().warmUps;
	::Dejudder::Planes a;
	a.luma = self.textures[0];
	a.chroma = self.textures[1];
	a.chromaShiftX = 1;
	a.chromaShiftY = lossless422 ? 0 : 1;
	a.fullRange = contract.sampleRange == VideoFrameSampleRange::FULL;
	const auto started = std::chrono::steady_clock::now();
	self.vectorEstimate.motionEngineWarming = true;
	const bool estimated = self.RunDejudderEstimate(a, a, 0, 0);
	self.vectorEstimate.motionEngineWarming = false;
	self.dejudderLiveFieldFrom = 0;
	self.motionSegment.Retract(VpMotion::Direction::Forward);
	self.vpPhasePlanesValid = false;
	if (self.dejudder)
		self.dejudder->ForgetHistory();
	// W23-C2-S4-M2: ReleaseIdleConsumers sheds kUserInterpolator (~160 MB at 4K) while idle, so warm only the matcher here.
	DebugLog::Log("Motion engine: loaded idle for hiccup repair at the source's start (%.1f ms; estimate %s)",
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count(),
		estimated ? "ok" : "failed");
}

// Bug hunt 3 F4: one DXGI video memory reading a second for the idle motion engine's
// low-memory fallback (engineHeld: its bytes are already in the usage).
void VpvHostAccess::ImplFn::PollMotionEngineBudget(
	VpvHostAccess::ImplState& self,
	int width,
	int height,
	bool engineHeld)
{
	const double now = static_cast<double>(GetTickCount64()) / 1000.0;
	self.vectorEstimate.motionEngineIdle.NoteTime(now);
	if (!self.vectorEstimate.motionEngineIdle.BudgetDue(now))
		return;
	uint64_t usage = 0, budget = 0;
	const bool reported = VpvImpl::QueryMotionEngineBudget(self, usage, budget);
	self.vectorEstimate.motionEngineIdle.NoteBudgetReported(reported);
	self.vectorEstimate.motionEngineIdle.NoteBudget(reported ? usage : 0, reported ? budget : 0,
		engineHeld ? 0 : MotionEngineIdle::IdleBytes(width, height), now);
	self.SyncFallback(FallbackCatalog::MotionEnginePressure(self.vectorEstimate.motionEngineIdle.Pressured()));   // SK-MV: dropping the standing demand is visible
	// W2-C1 (B9): the release is a hard engine state (VramRelease), and the one reading is shared with the skeleton's tier plan
	// (QueryCard reads it while fresh instead of querying DXGI again).
	self.vectorEngine.NoteVramRelease(self.vectorEstimate.motionEngineIdle.Pressured() && !engineHeld);   // a held matcher is not released
	DXGI_ADAPTER_DESC desc{};
	if (reported && self.motionEngineBudgetAdapter && SUCCEEDED(self.motionEngineBudgetAdapter->GetDesc(&desc)))
		VpSkeleton::VramUsers::Instance().NoteBudget((static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32) |
			static_cast<uint64_t>(desc.AdapterLuid.LowPart), usage, budget, now);
}

bool VpvHostAccess::ImplFn::QueryMotionEngineBudget(
	VpvHostAccess::ImplState& self,
	uint64_t& usage,
	uint64_t& budget)
{
	if (!self.d3d11 || !self.d3d11->gpu)
		return false;
	if (!self.motionEngineBudgetAdapter)
	{
		pl_d3d11 d3d = pl_d3d11_get(self.d3d11->gpu);
		CComPtr<IDXGIDevice> dxgiDevice;
		CComPtr<IDXGIAdapter> adapter;
		if (!d3d || !d3d->device || FAILED(d3d->device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) ||
			FAILED(dxgiDevice->GetAdapter(&adapter)) || FAILED(adapter->QueryInterface(IID_PPV_ARGS(&self.motionEngineBudgetAdapter))))
			return false;
	}
	// Local: a discrete card's own memory; on an integrated GPU Windows reports its shared budget here.
	DXGI_QUERY_VIDEO_MEMORY_INFO info{};
	if (FAILED(self.motionEngineBudgetAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || info.Budget == 0)
		return false;
	usage = info.CurrentUsage;
	budget = info.Budget;
	return true;
}
