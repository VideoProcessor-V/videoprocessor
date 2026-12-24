// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// =========================================================================
// LvrHostStatusAndDiagnostics.cpp — Status, Diagnostics & HDR-Veto Queries
// =========================================================================
// Purpose:
//   Hosts UI/GUI/ABI-facing status and diagnostics queries (AppendProfileDeltaText,
//   IsRebaseWarmupPending, ActivityToast overlay/snapshot, HdrVeto scene-demand
//   & sequence queries, AppendActiveCustomShaders, AppendPresentationTimingStatus)
//   plus StatusMethods.inl.
//
// Thread-Affinity Contract:
//   - UI / GUI / ABI polling threads; every query uses lock-guarded snapshots
//     or VpvHostStore::FindImplShared() without blocking the render loop.
//
// TU Membership:
//   - Compiled STRICTLY into renderer DLLs (VPRenderer.dll / VPRendererBeta.dll)
//     via src/VP-V/build/VpvRendererCommon.items.props.
//   - NEVER compiled into VideoProcessor-Lib.lib.
// =========================================================================
#include <pch.h>

#include <VP-V/host/LvrHostInternal.h>
#include <atomic>
#include <cstdint>
#include <exception>
#include <VP-V/modules/control/diagnostics/ActivityToastGpu.h>

#include <cmath>

namespace
{
	using VpvHostInternal::AlphaSourceFormatKey;
	using VpvHostInternal::ClearSceneSeamDemand;
	using VpvHostInternal::IsNativeRgbUpload;
	using VpvHostInternal::LoadTestShaderCacheOverrideOnce;
	using VpvHostInternal::OriginalPathwayOf;
	using VpvHostInternal::PerformanceCounterNow;
	using VpvHostInternal::ReadUserShader;
	using VpvHostInternal::ResolveVerticalPictureAlignment;
	using VpvHostInternal::SaveTestShaderCacheOverride;
	using VpvHostInternal::SteadyClock;
}

// VPV-GATED
void VpvHostAccess::AppendProfileDeltaText(const void* h, std::string& changedFields)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(h);
	const auto& staging = VpvHostStore::ThreadSettings();
	if (!s || !staging.hasLastLoaded)
		return;
	RendererSettingsExtension published;
	{
		std::lock_guard<std::mutex> lock(s->publishedVpvMutex);
		if (!s->publishedVpvAvailable)
			return;
		published = s->publishedVpvSettings;
	}
	RendererSettingsHooks::AppendDeltaText(published, staging.lastLoaded, changedFields);
}


bool VpvHostAccess::TryGetExitLatencyMs(const LibplaceboVideoRenderer& r, double& outMs)
{
	if (OriginalPathwayOf(r))
		return false;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	if (!s || s->pipelineSlots.OriginalPathway())
		return false;
	const double v = s->vpvExitLatencyMs.load(std::memory_order_acquire);
	if (!std::isfinite(v) || v < 0.0)
		return false;
	outMs = v;
	return true;
}

bool VpvHostAccess::IsRebaseWarmupPending(const LibplaceboVideoRenderer& r)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs || rs->m_unattachedOriginalLock.load(std::memory_order_acquire))
		return false;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	if (!s || s->unattachedOriginalLock.load(std::memory_order_acquire) || s->pipelineSlots.OriginalPathway())
		return false;
	return s->rebaseWarmup.Pending() || s->motionWarmup.Pending() || s->contrastRecoveryWarmup.Pending();
}

bool VpvHostAccess::SetActivityToastOverlay(
	LibplaceboVideoRenderer& r,
	const uint32_t* bgraPixels,
	int width,
	int height,
	int strideBytes,
	int corner)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs || rs->m_unattachedOriginalLock.load(std::memory_order_acquire))
		return false;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	if (!s || s->unattachedOriginalLock.load(std::memory_order_acquire) || s->pipelineSlots.OriginalPathway())
		return false;
	return Vpv::Diagnostics::ActivityToastGpu::SetOverlay(s.get(), bgraPixels, width, height, strideBytes, corner);
}

bool VpvHostAccess::GetActivityToastSnapshot(
	const LibplaceboVideoRenderer& r,
	VpvActivityToast::LiveActivitySnapshot& snapshot)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs || rs->m_unattachedOriginalLock.load(std::memory_order_acquire))
		return false;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	if (!s || s->unattachedOriginalLock.load(std::memory_order_acquire) || s->pipelineSlots.OriginalPathway())
		return false;
	return Vpv::Diagnostics::ActivityToastGpu::GetSnapshot(s.get(), snapshot);
}

uint64_t VpvHostAccess::GetActivityToastHostInstanceId(const LibplaceboVideoRenderer& r)
{
	if (const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get()))
		return s->hostInstanceId;
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	return rs ? rs->m_hostInstanceId : 0;
}

void VpvHostAccess::SyncHdrVetoSceneDemand(LibplaceboVideoRenderer& r, bool running)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	const bool rsOriginal = !rs || rs->m_unattachedOriginalLock.load(std::memory_order_acquire);
	if (const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get()))
	{
		const bool active = running && !rsOriginal &&
			!s->unattachedOriginalLock.load(std::memory_order_acquire) &&
			!s->pipelineSlots.OriginalPathway();
		HdrInference::SyncSceneDemand(s.get(), active);
	}
}

bool VpvHostAccess::ResolveHdrVetoCaptureSequence(
	const LibplaceboVideoRenderer& r,
	uint64_t captureCounter,
	int64_t timestampTicks,
	uint64_t& sourceSeqOut)
{
	sourceSeqOut = 0;
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs || rs->m_unattachedOriginalLock.load(std::memory_order_acquire))
		return false;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	if (!s || s->unattachedOriginalLock.load(std::memory_order_acquire) || s->pipelineSlots.OriginalPathway())
		return false;
	return VpSkeleton::SceneRecordReader::ResolveCaptureSequenceForOwner(
		s.get(), captureCounter, timestampTicks, sourceSeqOut);
}

bool VpvHostAccess::PeekHdrVetoSceneCut(
	const LibplaceboVideoRenderer& r,
	uint64_t sequence,
	bool& cutOut)
{
	cutOut = false;
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs || rs->m_unattachedOriginalLock.load(std::memory_order_acquire))
		return false;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	if (!s || s->unattachedOriginalLock.load(std::memory_order_acquire) || s->pipelineSlots.OriginalPathway())
		return false;
	return VpSkeleton::SceneRecordReader::CutOfForOwner(s.get(), sequence, cutOut);
}

uint64_t VpvHostAccess::LatestSealedHdrVetoSceneSequence(
	const LibplaceboVideoRenderer& r,
	uint64_t* storeDepthOut)
{
	if (storeDepthOut)
		*storeDepthOut = 0;
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs || rs->m_unattachedOriginalLock.load(std::memory_order_acquire))
		return 0;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	if (!s || s->unattachedOriginalLock.load(std::memory_order_acquire) || s->pipelineSlots.OriginalPathway())
		return 0;
	return VpSkeleton::SceneRecordReader::LatestSealedSceneSequenceForOwner(s.get(), storeDepthOut);
}


void VpvHostAccess::AppendActiveCustomShaders(
	const LibplaceboVideoRenderer& r,
	std::vector<CString>& shaders)
{
	if (IsRendererOriginalPathway(r))
		return;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	if (!s)
		return;
	{
		std::lock_guard<std::mutex> guard(s->shaderStatusMutex);
		for (const std::string& custom : s->activeCustomShaders)
			shaders.push_back(CString(custom.c_str()));
	}
	std::string rebaseLine;
	if (s->rebaseP0Status.Text(rebaseLine) && !rebaseLine.empty())
		shaders.push_back(CString(("Re-base: " + rebaseLine).c_str()));
	{
		std::lock_guard<std::mutex> guard(s->dejudderStatusMutex);
		if (!s->dejudderStatus.empty())
			shaders.push_back(CString(("Motion: " + s->dejudderStatus).c_str()));
	}
	const std::string tdStatus = s->tdHost.StatusShown();
	if (!tdStatus.empty())
		shaders.push_back(CString(("TD: " + tdStatus).c_str()));
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	const int delayBudgetMs = rs ? rs->m_queueDelayBudgetMs.load(std::memory_order_relaxed) : 0;
	if (delayBudgetMs > 0)
	{
		CStringA delayLine;
		delayLine.Format("Delay: %d ms", delayBudgetMs);
		shaders.push_back(CString(delayLine));
	}
	const std::vector<FallbackStatus::Entry> activeFallbacks = s->fallbacks.Entries();
	for (const FallbackStatus::Entry& entry : activeFallbacks)
	{
		std::string line = "FB: " + entry.id;
		if (!entry.reason.empty())
			line += " (" + entry.reason + ")";
		shaders.push_back(CString(line.c_str()));
	}
}

void VpvHostAccess::AppendPresentationTimingStatus(
	const LibplaceboVideoRenderer& r,
	CString& status)
{
	if (IsRendererOriginalPathway(r))
		return;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	if (!s)
		return;
	const double estimatedLeadMs =
		s->renderAheadPresenter.estimatedLeadMs.load(std::memory_order_relaxed);
	if (estimatedLeadMs > 0.0)
	{
		CStringA estimate;
		estimate.Format("; render-ahead lead %.1f ms (estimated, open loop)", estimatedLeadMs);
		status += CString(estimate);
	}
}


// RendererState status & diagnostics member bodies
#include <VP-V/modules/control/diagnostics/StatusMethods.inl>
