// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// M2 P10-8 (fix C F2, audit slice 4 F1): every renderer entry point that a capture or file thread calls takes a
// CallbackGate Use before it touches anything else, and every m_impl reset / replacement is preceded by CloseAndDrain.
// CPU only: scans the source text (the renderer cannot be built in-process here).

#include "SettingsTestSupport.h"

#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		const char kFileUse[] = "const Vpv::Ingress::CallbackGate::Use ingressUse(m_ingressGate); if (!ingressUse) return";
		const char kRendererUse[] = "const Ingress::CallbackGate::Use ingressUse(HostAccess::IngressGate(*this));";

		// True when `signature` opens a body whose first few lines take `useToken` and immediately guard `!ingressUse`.
		bool TakesUseFirst(const std::string& text, const std::string& signature, const std::string& useToken, size_t window)
		{
			const size_t at = text.find(signature);
			if (at == std::string::npos)
				return false;
			const size_t body = text.find('{', at);
			if (body == std::string::npos)
				return false;
			const size_t use = text.find(useToken, body);
			if (use == std::string::npos || use - body >= window)
				return false;
			const size_t check = text.find("if (!ingressUse)", use);
			return check != std::string::npos && check - use < 120;
		}
	}

	TEST_CLASS(CallbackGateCoverageTests)
	{
	public:
		TEST_METHOD(CaptureAndFileEntryPointsTakeTheGateFirst)
		{
			const std::string root = SettingsTestSupport::RepoRoot();
			// Stage B Y#1 (refs/112 P3): Vpv::Renderer overrides OnVideoFrame and OnVideoState in VpvRenderer.cpp,
			// acquiring CallbackGate::Use before forwarding to Bill's LibplaceboVideoRenderer base methods.
			const std::string vpvRenderer = SettingsTestSupport::ReadFile(root + "src\\VP-V\\modules\\control\\renderer\\VpvRenderer.cpp");
			const std::string file = SettingsTestSupport::ReadFile(root + "src\\VP-V\\modules\\input\\queue_timing\\TimedFileFrames.inl");
			Assert::IsFalse(vpvRenderer.empty() || file.empty(), L"sources found");
			Assert::IsTrue(TakesUseFirst(vpvRenderer, "void Renderer::OnVideoFrame(VideoFrame& videoFrame)", kRendererUse, 100), L"OnVideoFrame");
			Assert::IsTrue(TakesUseFirst(vpvRenderer, "bool Renderer::OnVideoState(VideoStateComPtr& videoState)", kRendererUse, 100), L"OnVideoState");
			Assert::IsTrue(TakesUseFirst(file, "void LibplaceboVideoRenderer::OnTimedVideoFrame(", kFileUse, 260), L"OnTimedVideoFrame");
		}

		TEST_METHOD(EveryImplResetIsDrainedFirst)
		{
			// Stage B Y#1: Vpv::Renderer drains m_ingressGate in ~Renderer (before base ~LibplaceboVideoRenderer resets m_impl),
			// Build (with RAII GateReopen before LibplaceboVideoRenderer::Build swaps m_impl), Retire, and FinalizeRetirementForShutdown.
			const std::string root = SettingsTestSupport::RepoRoot();
			const std::string vpvRenderer = SettingsTestSupport::ReadFile(root +
				"src\\VP-V\\modules\\control\\renderer\\VpvRenderer.cpp");
			const std::string lvr = SettingsTestSupport::ReadFile(root +
				"src\\VideoProcessor-Lib\\vprenderer\\LibplaceboVideoRenderer.cpp");
			Assert::IsFalse(vpvRenderer.empty() || lvr.empty(), L"sources found");

			const char* const drainedOverrides[] = {
				"Renderer::~Renderer() noexcept",
				"void Renderer::Build()",
				"void Renderer::Retire() noexcept",
				"bool Renderer::FinalizeRetirementForShutdown() noexcept",
			};
			for (const char* sig : drainedOverrides)
			{
				const size_t at = vpvRenderer.find(sig);
				Assert::IsTrue(at != std::string::npos, L"override present in VpvRenderer.cpp");
				const size_t close = vpvRenderer.find(".CloseAndDrain();", at);
				Assert::IsTrue(close != std::string::npos && close - at < 260, L"override drains CallbackGate before base m_impl mutation");
			}
			const size_t buildAt = vpvRenderer.find("void Renderer::Build()");
			const size_t reopenAt = vpvRenderer.find("~GateReopen() { gate.Open(); }", buildAt);
			const size_t baseBuildAt = vpvRenderer.find("LibplaceboVideoRenderer::Build();", buildAt);
			Assert::IsTrue(reopenAt != std::string::npos && baseBuildAt != std::string::npos && reopenAt < baseBuildAt,
				L"Build reopens CallbackGate via RAII after LibplaceboVideoRenderer::Build()");

			// Verify Bill's base LibplaceboVideoRenderer.cpp still has only the 4 m_impl.reset() sites (and 0 m_impl.swap() sites) covered by those 4 overrides.
			size_t resets = 0;
			for (size_t at = lvr.find("m_impl.reset("); at != std::string::npos; at = lvr.find("m_impl.reset(", at + 1))
				++resets;
			Assert::AreEqual(size_t(4), resets, L"exact m_impl.reset sites: ~LibplaceboVideoRenderer, Build, Retire, FinalizeRetirementForShutdown");
			Assert::IsTrue(lvr.find("m_impl.swap(") == std::string::npos, L"no untracked m_impl.swap site");
		}

		// W5-SEAL-FIX (L-01): Vpv::Renderer::~Renderer() drains m_ingressGate BEFORE resetting m_abiBridge.
		TEST_METHOD(RendererDestructorDrainsIngressGateBeforeAbiBridgeReset)
		{
			const std::string vpvRenderer = SettingsTestSupport::ReadFile(
				SettingsTestSupport::RepoRoot() + "src\\VP-V\\modules\\control\\renderer\\VpvRenderer.cpp");
			Assert::IsFalse(vpvRenderer.empty(), L"VpvRenderer.cpp readable");
			const size_t dtor = vpvRenderer.find("Renderer::~Renderer() noexcept");
			Assert::IsTrue(dtor != std::string::npos);
			const size_t close = vpvRenderer.find(".CloseAndDrain();", dtor);
			const size_t bridge = vpvRenderer.find("m_abiBridge.reset();", dtor);
			Assert::IsTrue(close != std::string::npos && bridge != std::string::npos && close < bridge,
				L"L-01: ~Renderer() must call IngressGate.CloseAndDrain() before m_abiBridge.reset()");
		}
	};
}
