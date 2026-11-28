// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>

#include "VpvRenderer.h"

#include <ConfigFile.h>
#include <DebugLog.h>
#include <VP-V/abi/RendererAbiBridge.h>

#include <type_traits>

static_assert(std::is_base_of<LibplaceboVideoRenderer, Vpv::Renderer>::value,
	"Vpv::Renderer must inherit publicly from LibplaceboVideoRenderer");
static_assert(std::is_nothrow_destructible<Vpv::Renderer>::value,
	"Vpv::Renderer must not throw from its destructor");

namespace Vpv
{
	Ingress::CallbackGate& HostAccess::IngressGate(LibplaceboVideoRenderer& r)
	{
		return r.m_ingressGate;
	}

	Renderer::Renderer(
		IRendererCallback& callback,
		uint32_t rendererGeneration,
		HWND videoHwnd,
		ITimingClock* timingClock,
		bool useFrameQueue,
		size_t frameQueueMaxSize,
		VideoConversionOverride videoConversionOverride)
		: LibplaceboVideoRenderer(
			callback,
			rendererGeneration,
			videoHwnd,
			timingClock,
			useFrameQueue,
			frameQueueMaxSize,
			videoConversionOverride)
		, m_abiBridge(MakeRendererAbiBridge(*this))
	{
	}

	Renderer::~Renderer() noexcept
	{
		// L-01: drain all in-flight ingress callbacks (including TimedImpl file frames) BEFORE destroying m_abiBridge.
		HostAccess::IngressGate(*this).CloseAndDrain();
		m_abiBridge.reset();
	}

	bool Renderer::OnVideoState(VideoStateComPtr& videoState)
	{
		const Ingress::CallbackGate::Use ingressUse(HostAccess::IngressGate(*this));
		if (!ingressUse)
			return false;
		return LibplaceboVideoRenderer::OnVideoState(videoState);
	}

	void Renderer::OnVideoFrame(VideoFrame& videoFrame)
	{
		const Ingress::CallbackGate::Use ingressUse(HostAccess::IngressGate(*this));
		if (!ingressUse)
			return;
		LibplaceboVideoRenderer::OnVideoFrame(videoFrame);
	}

	void Renderer::Build()
	{
		Ingress::CallbackGate& gate = HostAccess::IngressGate(*this);
		gate.CloseAndDrain();
		struct GateReopen
		{
			Ingress::CallbackGate& gate;
			~GateReopen() { gate.Open(); }
		} reopen{ gate };
		LibplaceboVideoRenderer::Build();
	}

	void Renderer::Retire() noexcept
	{
		HostAccess::IngressGate(*this).CloseAndDrain();
		LibplaceboVideoRenderer::Retire();
	}

	bool Renderer::FinalizeRetirementForShutdown() noexcept
	{
		HostAccess::IngressGate(*this).CloseAndDrain();
		return LibplaceboVideoRenderer::FinalizeRetirementForShutdown();
	}

	void Renderer::Reset()
	{
		HostAccess::BeforeReset(*this);
		LibplaceboVideoRenderer::Reset();
	}

	void Renderer::ResetLiveQueue()
	{
		HostAccess::BeforeResetLiveQueue(*this);
		LibplaceboVideoRenderer::ResetLiveQueue();
	}

	void Renderer::OnDisplayChange()
	{
		HostAccess::BeforeDisplayChange(*this);
		LibplaceboVideoRenderer::OnDisplayChange();
	}

	bool Renderer::GetRenderStallStatus(CString& status) const
	{
		if (HostAccess::IsRebaseWarmupPending(*this))
		{
			status = TEXT("Preparing shaders...");
			return true;
		}
		return LibplaceboVideoRenderer::GetRenderStallStatus(status);
	}

	void* Renderer::QueryExtension(const char* iid)
	{
		return m_abiBridge ? m_abiBridge->Query(iid) : nullptr;
	}

	IVideoRenderer* CreateRenderer(
		IRendererCallback* callback,
		uint32_t rendererGeneration,
		HWND videoHwnd,
		ITimingClock* timingClock,
		bool useFrameQueue,
		size_t frameQueueMaxSize,
		VideoConversionOverride videoConversionOverride,
		const char* rendererConfigPath,
		const wchar_t* versionUrl,
		const wchar_t* versionBranch,
		int versionDirty,
		const wchar_t* versionDescribe,
		const char* buildId)
	{
		if (!AttachedForCreate())
			return nullptr;
		DebugLog::Log("VP build identity: module=renderer commit=%ls branch=%ls dirty=%d build=%ls build_id=%s",
			versionUrl ? versionUrl : L"",
			versionBranch ? versionBranch : L"",
			versionDirty,
			versionDescribe ? versionDescribe : L"",
			buildId ? buildId : "");
		ConfigFile::SetRendererConfigurationPath(
			rendererConfigPath ? rendererConfigPath : "");
		if (!callback)
		{
			DebugLog::Log("libplacebo plugin factory rejected a null renderer callback");
			return nullptr;
		}
		return new Renderer(
			*callback,
			rendererGeneration,
			videoHwnd,
			timingClock,
			useFrameQueue,
			frameQueueMaxSize,
			videoConversionOverride);
	}
}
