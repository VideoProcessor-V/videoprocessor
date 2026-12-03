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
		const char kFileUse[] = "const Vpv::Ingress::CallbackGate::Use ingressUse(m_ingressGate);";
		const char kRendererUse[] = "const Ingress::CallbackGate::Use ingressUse(VpvHostAccess::IngressGate(*this));";

		// CC-14: Strip C++ // and /* */ comments so commented-out guards/drains cannot satisfy coverage checks.
		std::string StripComments(const std::string& text)
		{
			std::string out;
			out.reserve(text.size());
			const size_t n = text.size();
			size_t i = 0;
			while (i < n)
			{
				if (text[i] == '/' && i + 1 < n && text[i + 1] == '/')
				{
					while (i < n && text[i] != '\n') ++i;
					continue;
				}
				if (text[i] == '/' && i + 1 < n && text[i + 1] == '*')
				{
					i += 2;
					while (i + 1 < n && !(text[i] == '*' && text[i + 1] == '/'))
					{
						if (text[i] == '\n') out.push_back('\n');
						++i;
					}
					if (i + 1 < n) i += 2;
					out.push_back(' ');
					continue;
				}
				if (text[i] == '"')
				{
					out.push_back(text[i++]);
					while (i < n && text[i] != '"' && text[i] != '\n')
					{
						if (text[i] == '\\' && i + 1 < n) { out.push_back(text[i++]); out.push_back(text[i++]); }
						else out.push_back(text[i++]);
					}
					if (i < n && text[i] == '"') out.push_back(text[i++]);
					continue;
				}
				out.push_back(text[i++]);
			}
			return out;
		}

		// Extract the balanced-brace body of `signature` from comment-stripped code.
		std::string FunctionBody(const std::string& code, const std::string& signature)
		{
			const size_t at = code.find(signature);
			if (at == std::string::npos) return std::string();
			const size_t open = code.find('{', at);
			if (open == std::string::npos) return std::string();
			int depth = 0;
			for (size_t i = open; i < code.size(); ++i)
			{
				if (code[i] == '{') ++depth;
				else if (code[i] == '}')
				{
					--depth;
					if (depth == 0)
						return code.substr(open, i + 1 - open);
				}
			}
			return std::string();
		}

		// True when `signature` opens a body (comments stripped) whose first few lines take `useToken` and immediately guard `!ingressUse`.
		bool TakesUseFirst(const std::string& text, const std::string& signature, const std::string& useToken, size_t window)
		{
			const std::string body = FunctionBody(StripComments(text), signature);
			if (body.empty())
				return false;
			const size_t use = body.find(useToken);
			if (use == std::string::npos || use >= window)
				return false;
			const size_t check = body.find("if (!ingressUse)", use);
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
			Assert::IsTrue(TakesUseFirst(file, "void VpvHostAccess::RendererState::OnTimedVideoFrame(", kFileUse, 260), L"OnTimedVideoFrame");
			// CC-14 negative control: commented-out ingressUse must NOT satisfy TakesUseFirst.
			const std::string commented = "void FakeEntry() { // " + std::string(kRendererUse) + " if (!ingressUse) return;\n doWork(); }";
			Assert::IsFalse(TakesUseFirst(commented, "void FakeEntry()", kRendererUse, 100),
				L"negative control: commented-out CallbackGate::Use must fail");
		}

		TEST_METHOD(EveryImplResetIsDrainedFirst)
		{
			// Stage B Y#1: Vpv::Renderer drains m_ingressGate in ~Renderer (before base ~LibplaceboVideoRenderer resets m_impl),
			// Build (with RAII GateReopen before LibplaceboVideoRenderer::Build swaps m_impl), Retire, and FinalizeRetirementForShutdown.
			const std::string root = SettingsTestSupport::RepoRoot();
			const std::string vpvRenderer = StripComments(SettingsTestSupport::ReadFile(root +
				"src\\VP-V\\modules\\control\\renderer\\VpvRenderer.cpp"));
			const std::string lvr = StripComments(SettingsTestSupport::ReadFile(root +
				"src\\VideoProcessor-Lib\\vprenderer\\LibplaceboVideoRenderer.cpp"));
			Assert::IsFalse(vpvRenderer.empty() || lvr.empty(), L"sources found");

			const char* const drainedOverrides[] = {
				"Renderer::~Renderer() noexcept",
				"void Renderer::Build()",
				"void Renderer::Retire() noexcept",
				"bool Renderer::FinalizeRetirementForShutdown() noexcept",
			};
			for (const char* sig : drainedOverrides)
			{
				const std::string body = FunctionBody(vpvRenderer, sig);
				Assert::IsFalse(body.empty(), L"override present in VpvRenderer.cpp");
				Assert::IsTrue(body.find(".CloseAndDrain();") != std::string::npos, L"override drains CallbackGate before base m_impl mutation");
			}
			const std::string buildBody = FunctionBody(vpvRenderer, "void Renderer::Build()");
			const std::string reopenBody = FunctionBody(buildBody, "~GateReopen()");
			const size_t reopenAt = buildBody.find("~GateReopen()");
			const size_t baseBuildAt = buildBody.find("LibplaceboVideoRenderer::Build();");
			Assert::IsTrue(
				!reopenBody.empty() &&
				reopenBody.find("gate.Open();") != std::string::npos &&
				reopenAt != std::string::npos &&
				baseBuildAt != std::string::npos &&
				reopenAt < baseBuildAt,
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
			const std::string vpvRenderer = StripComments(SettingsTestSupport::ReadFile(
				SettingsTestSupport::RepoRoot() + "src\\VP-V\\modules\\control\\renderer\\VpvRenderer.cpp"));
			Assert::IsFalse(vpvRenderer.empty(), L"VpvRenderer.cpp readable");
			const std::string dtorBody = FunctionBody(vpvRenderer, "Renderer::~Renderer() noexcept");
			Assert::IsFalse(dtorBody.empty());
			const size_t close = dtorBody.find(".CloseAndDrain();");
			const size_t bridge = dtorBody.find("m_abiBridge.reset();");
			Assert::IsTrue(close != std::string::npos && bridge != std::string::npos && close < bridge,
				L"L-01: ~Renderer() must call IngressGate.CloseAndDrain() before m_abiBridge.reset()");
		}
	};
}
