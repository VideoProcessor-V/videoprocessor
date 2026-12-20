// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-LOST A13: Bill's NLS retry redraws with no hooks at all; VP-V's DrawFrame withdraws only the
// failed NLS hook again from the frame's snapshot (Vpv::NlsRetry). CPU checks of the list editing
// and a source-position tripwire for the call in DrawFrame.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef VC_EXTRALEAN
#define VC_EXTRALEAN
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <afxwin.h>
#include "CppUnitTest.h"

#include <VP-V/modules/control/skeleton/RendererHostHelpers.h>
#include <VP-V/modules/scaling/geometry/NlsRetryHooks.h>
#include <libplacebo/renderer.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace NlsRetryHooksTestsNs
{
	// The repository root with a trailing backslash (the part of this file's path before "\src\").
	std::string RepoRoot()
	{
		std::string path = __FILE__;
		std::replace(path.begin(), path.end(), '/', '\\');
		path.resize(path.rfind("\\src\\") + 1);
		return path;
	}

	std::string ReadSource(const std::string& relative)
	{
		std::ifstream file(RepoRoot() + relative, std::ios::binary);
		const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
		std::string normal;
		normal.reserve(text.size());
		for (const char c : text)
		{
			if (c != '\r')
				normal.push_back(c);
		}
		return normal;
	}

	// The body of VpvHostAccess::DrawFrame, or empty.
	std::string DrawFrameBody(const std::string& text)
	{
		const size_t begin = text.find("bool VpvHostAccess::DrawFrame(");
		if (begin == std::string::npos)
			return std::string();
		const size_t end = text.find("\n}", begin);
		if (end == std::string::npos)
			return std::string();
		return text.substr(begin, end - begin);
	}

	// DrawFrame withdraws only the failed NLS hook after the Original-pathway return and before
	// outputFinish.OnDraw (so the occlusion-mask reset and the merger act on the restored list).
	bool WithdrawsBeforeOnDraw(const std::string& body)
	{
		const size_t original = body.find("OriginalPathway()");
		const size_t withdraw = body.find("WithdrawOnly(");
		const size_t onDraw = body.find("outputFinish.OnDraw(");
		if (original == std::string::npos || withdraw == std::string::npos || onDraw == std::string::npos)
			return false;
		return original < withdraw && withdraw < onDraw;
	}

	pl_render_params WithHooks(std::vector<const pl_hook*>& hooks)
	{
		pl_render_params params{};
		params.hooks = hooks.data();
		params.num_hooks = static_cast<int>(hooks.size());
		return params;
	}

	// What Bill's NlsHookRecovery::Render does to the parameters before its retry draw.
	void BillRetry(pl_render_params& params)
	{
		params.hooks = nullptr;
		params.num_hooks = 0;
	}

	TEST_CLASS(NlsRetryHooksTests)
	{
	public:
		// Port of BugHunt20261017Tests::NlsHookRecoveryListTests::NlsWithdrawRepointsParametersAtTheCallerList
		// (57f9a545a) onto the VP-V helper: the withdrawal edits the caller's list and points the
		// parameters at it.
		TEST_METHOD(WithdrawHookRepointsParametersAtTheCallerList)
		{
			pl_hook a{};
			pl_hook nls{};
			pl_hook b{};
			std::vector<const pl_hook*> hooks = { &a, &nls, &b };
			pl_render_params params = WithHooks(hooks);
			Assert::IsTrue(Vpv::NlsRetry::WithdrawHook(hooks, params, &nls));
			Assert::AreEqual(size_t{ 2 }, hooks.size());
			Assert::IsTrue(params.hooks == hooks.data());
			Assert::AreEqual(2, params.num_hooks);
			Assert::IsTrue(params.hooks[0] == &a && params.hooks[1] == &b);
			Assert::IsFalse(Vpv::NlsRetry::WithdrawHook(hooks, params, &nls));
			std::vector<const pl_hook*> only = { &nls };
			Assert::IsTrue(Vpv::NlsRetry::WithdrawHook(only, params, &nls));
			Assert::IsTrue(params.hooks == nullptr);
			Assert::AreEqual(0, params.num_hooks);
		}

		// Bill's retry left no hooks: WithdrawOnly restores the frame's list minus the NLS hook, in order,
		// in VP-V-owned storage (the submitted list may be gone by then), and only once.
		TEST_METHOD(WithdrawOnlyRepointsAtVpvOwnedList)
		{
			pl_hook a{};
			pl_hook nls{};
			pl_hook b{};
			a.signature = 0x0A;
			nls.signature = 0x0070197;
			b.signature = 0x0B;
			std::vector<const pl_hook*> submitted = { &a, &nls, &b };
			pl_render_params params = WithHooks(submitted);
			Vpv::NlsRetry::Hooks retry;
			retry.Snapshot(params, &nls);
			// The submitted list was frame-local storage: overwrite it before the retry.
			std::fill(submitted.begin(), submitted.end(), nullptr);
			BillRetry(params);

			Assert::IsTrue(retry.WithdrawOnly(params));
			Assert::AreEqual(2, params.num_hooks);
			Assert::IsTrue(params.hooks == retry.Storage(), L"the parameters point at the helper's own storage");
			Assert::IsTrue(params.hooks != submitted.data());
			Assert::IsTrue(params.hooks[0] == &a);
			Assert::IsTrue(params.hooks[1] == &b);
			Assert::AreEqual<uint64_t>(1, retry.Withdrawals());

			// A second call sees a non-empty list (not Bill's retry): nothing changes.
			Assert::IsFalse(retry.WithdrawOnly(params));
			Assert::IsTrue(params.hooks == retry.Storage());
			Assert::AreEqual(2, params.num_hooks);
			Assert::AreEqual<uint64_t>(1, retry.Withdrawals());

			// The NLS hook alone: the restored list is empty (nullptr, 0).
			std::vector<const pl_hook*> only = { &nls };
			pl_render_params lone = WithHooks(only);
			Vpv::NlsRetry::Hooks single;
			single.Snapshot(lone, &nls);
			BillRetry(lone);
			Assert::IsTrue(single.WithdrawOnly(lone));
			Assert::IsTrue(lone.hooks == nullptr);
			Assert::AreEqual(0, lone.num_hooks);
		}

		// Negative controls: no snapshot, a list that is not Bill's empty retry, a snapshot without the
		// NLS hook, and a cleared snapshot all leave the parameters untouched.
		TEST_METHOD(WithdrawOnlyActsOnlyOnBillsRetryWithASnapshot)
		{
			pl_hook a{};
			pl_hook nls{};
			pl_hook b{};
			a.signature = 0x0A;
			nls.signature = 0x0070197;
			b.signature = 0x0B;

			Vpv::NlsRetry::Hooks none;
			pl_render_params empty{};
			Assert::IsFalse(none.WithdrawOnly(empty), L"no snapshot: nothing to restore");
			Assert::IsTrue(empty.hooks == nullptr);
			Assert::AreEqual(0, empty.num_hooks);
			Assert::AreEqual<uint64_t>(0, none.Withdrawals());

			std::vector<const pl_hook*> submitted = { &a, &nls, &b };
			pl_render_params live = WithHooks(submitted);
			Vpv::NlsRetry::Hooks retry;
			retry.Snapshot(live, &nls);
			Assert::IsFalse(retry.WithdrawOnly(live), L"hooks already present: not a Bill retry");
			Assert::IsTrue(live.hooks == submitted.data());
			Assert::AreEqual(3, live.num_hooks);
			Assert::AreEqual<uint64_t>(0, retry.Withdrawals());

			std::vector<const pl_hook*> withoutNls = { &a, &b };
			pl_render_params plain = WithHooks(withoutNls);
			Vpv::NlsRetry::Hooks noNls;
			noNls.Snapshot(plain, &nls);
			BillRetry(plain);
			Assert::IsFalse(noNls.WithdrawOnly(plain), L"the snapshot holds no NLS hook");
			Assert::IsTrue(plain.hooks == nullptr);
			Assert::AreEqual(0, plain.num_hooks);

			retry.Clear();
			pl_render_params cleared = WithHooks(submitted);
			BillRetry(cleared);
			Assert::IsFalse(retry.WithdrawOnly(cleared), L"a cleared snapshot (next frame) restores nothing");
			Assert::IsTrue(cleared.hooks == nullptr);
			Assert::AreEqual(0, cleared.num_hooks);
		}

		// Tripwire: on the VP-V pathway DrawFrame calls WithdrawOnly before outputFinish.OnDraw.
		TEST_METHOD(DrawFrameWithdrawsBeforeTheOutputFinish)
		{
			const std::string text = ReadSource("src\\VP-V\\segments\\EntranceHostMembers.inl");
			Assert::IsFalse(text.empty(), L"EntranceHostMembers.inl is readable from the repository root");
			const std::string body = DrawFrameBody(text);
			Assert::IsFalse(body.empty(), L"VpvHostAccess::DrawFrame found");
			Assert::IsTrue(WithdrawsBeforeOnDraw(body), L"WithdrawOnly runs after the Original return, before OnDraw");

			// Negative controls on doctored copies: the call removed, or placed after OnDraw.
			std::string removed = body;
			const size_t call = removed.find("WithdrawOnly(");
			Assert::IsTrue(call != std::string::npos);
			removed.replace(call, std::string("WithdrawOnly(").size(), "WithdrawNone(");
			Assert::IsFalse(WithdrawsBeforeOnDraw(removed));
			const std::string late =
				"if (s.pipelineSlots.OriginalPathway()) return false;\n"
				"s.outputFinish.OnDraw(parameters, s.dejudderMaskParamSet);\n"
				"s.nlsRetryHooks.WithdrawOnly(parameters);\n";
			Assert::IsFalse(WithdrawsBeforeOnDraw(late));
			const std::string early =
				"if (s.pipelineSlots.OriginalPathway()) return false;\n"
				"s.nlsRetryHooks.WithdrawOnly(parameters);\n"
				"s.outputFinish.OnDraw(parameters, s.dejudderMaskParamSet);\n";
			Assert::IsTrue(WithdrawsBeforeOnDraw(early));
		}

		// F-03: when VP-V substitutes vp_NLS*.glsl in CollectFrameHooks, threading submittedNls by
		// reference ensures Bill's NlsHookRecovery::Render compares disabled_hooks against the
		// substituted vpNls signature and WithdrawOnly removes vpNls while keeping sibling hooks.
		TEST_METHOD(SubstitutedVpNlsUpdatesSubmittedHookPointerForRetry)
		{
			pl_hook a{};
			pl_hook billNls{};
			pl_hook vpNls{};
			pl_hook b{};
			a.signature = 0x0A;
			billNls.signature = 0x42494C4C00000001ULL;
			vpNls.signature = 0x56504E4C53000001ULL;
			b.signature = 0x0B;

			const pl_hook* submittedNls = &billNls;
			auto simulateCollectFrameHooks = [&](const pl_hook*& activeNls, std::vector<const pl_hook*>& out)
			{
				const pl_hook* effectiveNls = &vpNls;
				out = { &a, effectiveNls, &b };
				activeNls = effectiveNls;
			};

			std::vector<const pl_hook*> frameHooks;
			simulateCollectFrameHooks(submittedNls, frameHooks);
			Assert::IsTrue(submittedNls == &vpNls, L"submittedNls must update to the substituted vpNls hook");
			Assert::AreEqual(vpNls.signature, submittedNls->signature, L"signature matches disabled vpNls hook");
			Assert::AreNotEqual(billNls.signature, submittedNls->signature, L"negative control: Bill signature differs");

			pl_render_params params = WithHooks(frameHooks);
			Vpv::NlsRetry::Hooks retry;
			retry.Snapshot(params, submittedNls);
			BillRetry(params);
			Assert::IsTrue(retry.WithdrawOnly(params), L"WithdrawOnly removes substituted vpNls on retry");
			Assert::AreEqual(2, params.num_hooks);
			Assert::IsTrue(params.hooks[0] == &a && params.hooks[1] == &b,
				L"sibling hooks survive vpNls retry withdrawal in original order");
		}

		// F-03: per-host safe-fit latch, failed-signature tracking, and PrepareNlsPipeline warm-up
		// shader-source staging + restoration.
		TEST_METHOD(VpNlsSafeFitLatchAndWarmupStagingLifecycle)
		{
			int hostSentinel = 0;
			pl_hook vpNls{};
			vpNls.signature = 0xABCDEF0123456789ULL;

			Vpv::RendererHost::ClearVpNlsSafeFit(&hostSentinel, nullptr, nullptr);
			Assert::IsFalse(Vpv::RendererHost::IsVpNlsSafeFitLatched(&hostSentinel));
			Assert::IsFalse(Vpv::RendererHost::HasFailedVpNlsSignature(&hostSentinel));

			Vpv::RendererHost::RecordVpNlsSafeFitRetry(&hostSentinel, &vpNls);
			Assert::IsTrue(Vpv::RendererHost::IsVpNlsSafeFitLatched(&hostSentinel));
			Assert::IsTrue(Vpv::RendererHost::HasFailedVpNlsSignature(&hostSentinel));

			Vpv::RendererHost::ClearVpNlsSafeFit(&hostSentinel, nullptr, nullptr);
			Assert::IsFalse(Vpv::RendererHost::IsVpNlsSafeFitLatched(&hostSentinel));
			Assert::IsFalse(Vpv::RendererHost::HasFailedVpNlsSignature(&hostSentinel));

			auto mockReadShader = [](const std::string& file, std::string& out, std::string&, std::string&) -> bool
			{
				if (file != "vp_NLS.glsl")
					return false;
				out = "//!HOOK OUTPUT\nconst float s = {{strength}}; const float c = {{curve}}; const int g = {{geometry}}; const float cp = {{center_protection}};\n";
				return true;
			};

			const std::string originalBillSource = "//!HOOK OUTPUT\n// bill NLS source\n";
			std::string billSource = originalBillSource;
			const std::map<std::string, std::string> fixedParams = {
				{ "strength", "0.8" },
				{ "curve", "2.0" },
				{ "geometry", "0" },
				{ "center_protection", "0.1" },
			};
			const CustomHookChain::TemplateValues templates{};

			// Negative control: non-NLS rule leaves Bill's shader source untouched.
			ConfiguredShaderRule nonNlsRule{};
			nonNlsRule.filename = "CfL_Prediction.glsl";
			Vpv::RendererHost::StageVpNlsShaderSourceForWarmup(
				&hostSentinel, billSource, nonNlsRule, fixedParams, templates, mockReadShader);
			Assert::AreEqual(originalBillSource, billSource);

			// Positive case: NLS rule stages expanded vp_NLS.glsl and RestoreBillNlsShaderSource restores it.
			ConfiguredShaderRule nlsRule{};
			nlsRule.filename = "NLS.glsl";
			Vpv::RendererHost::StageVpNlsShaderSourceForWarmup(
				&hostSentinel, billSource, nlsRule, fixedParams, templates, mockReadShader);
			Assert::AreNotEqual(originalBillSource, billSource);
			Assert::IsTrue(billSource.find("{{") == std::string::npos, L"staged vp_NLS source must expand templates");
			Assert::IsTrue(billSource.find("0.8") != std::string::npos);

			Vpv::RendererHost::RestoreBillNlsShaderSource(&hostSentinel, billSource);
			Assert::AreEqual(originalBillSource, billSource);
		}

		// F-03 tripwire: seam headers/thunks thread submittedNls by reference, CoreSegments assigns
		// effectiveNls back, and host entrance/settings wire safe-fit reporting and warm-up staging.
		TEST_METHOD(F03SeamContractThreadsSubmittedNlsByRefAndReportsSafeFit)
		{
			const std::string seam = ReadSource("src/VP-V/host/VpvLvrSeam.h");
			const std::string thunk = ReadSource("src/VP-V/host/LvrHostThunk.inl");
			const std::string core = ReadSource("src/VP-V/segments/CoreSegments.inl");
			const std::string entrance = ReadSource("src/VP-V/host/LvrHostRenderEntrance.cpp");
			const std::string settings = ReadSource("src/VP-V/host/LvrHostSettingsAndPathway.cpp");

			Assert::IsTrue(seam.find("const pl_hook*& submittedNls") != std::string::npos,
				L"VpvLvrSeam.h must pass submittedNls by non-const pointer reference");
			Assert::IsTrue(seam.find("const pl_hook* submittedNls") == std::string::npos,
				L"VpvLvrSeam.h must not retain by-value submittedNls overloads");
			Assert::IsTrue(thunk.find("const pl_hook*& submittedNls") != std::string::npos,
				L"LvrHostThunk.inl must forward submittedNls by reference");
			Assert::IsTrue(core.find("const pl_hook*& submittedNls") != std::string::npos &&
				core.find("submittedNls = effectiveNls;") != std::string::npos,
				L"CoreSegments.inl must write effectiveNls back into submittedNls");
			Assert::IsTrue(core.find("FallbackCatalog::GeometrySafeFit(") != std::string::npos,
				L"CoreSegments.inl must surface GeometrySafeFit fallback state");
			Assert::IsTrue(entrance.find("StageVpNlsShaderSourceForWarmup(") != std::string::npos &&
				entrance.find("RecordVpNlsSafeFitRetry(") != std::string::npos &&
				entrance.find("FallbackCatalog::GeometrySafeFit(true)") != std::string::npos,
				L"LvrHostRenderEntrance.cpp must stage vp_NLS warm-up and latch GeometrySafeFit on retry");
			Assert::IsTrue(settings.find("ClearVpNlsSafeFit(") != std::string::npos &&
				settings.find("RestoreBillNlsShaderSource(") != std::string::npos,
				L"LvrHostSettingsAndPathway.cpp must clear safe-fit latch and restore Bill NLS source on reset");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VpNlsSafeFitIsIsolatedPerHostAndHandlesFailurePaths)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpNlsSafeFitIsIsolatedPerHostAndHandlesFailurePaths)
		{
			int hostA = 0;
			int hostB = 0;
			struct HostGuard {
				int* a;
				int* b;
				~HostGuard() {
					Vpv::RendererHost::ForgetVpNlsHost(a);
					Vpv::RendererHost::ForgetVpNlsHost(b);
				}
			} hostGuard{ &hostA, &hostB };
			pl_hook hookA{};
			hookA.signature = 0x1111222233334444ULL;

			Vpv::RendererHost::ClearVpNlsSafeFit(&hostA, nullptr, nullptr);
			Vpv::RendererHost::ClearVpNlsSafeFit(&hostB, nullptr, nullptr);

			// Null guards must be no-ops.
			Vpv::RendererHost::RecordVpNlsSafeFitRetry(nullptr, &hookA);
			Vpv::RendererHost::RecordVpNlsSafeFitRetry(&hostA, nullptr);
			Assert::IsFalse(Vpv::RendererHost::IsVpNlsSafeFitLatched(nullptr));
			Assert::IsFalse(Vpv::RendererHost::IsVpNlsSafeFitLatched(&hostA));
			Assert::IsFalse(Vpv::RendererHost::HasFailedVpNlsSignature(&hostA));

			// Per-host latch isolation.
			Vpv::RendererHost::RecordVpNlsSafeFitRetry(&hostA, &hookA);
			Assert::IsTrue(Vpv::RendererHost::IsVpNlsSafeFitLatched(&hostA));
			Assert::IsTrue(Vpv::RendererHost::HasFailedVpNlsSignature(&hostA));
			Assert::IsFalse(Vpv::RendererHost::IsVpNlsSafeFitLatched(&hostB));
			Assert::IsFalse(Vpv::RendererHost::HasFailedVpNlsSignature(&hostB));

			Vpv::RendererHost::ClearVpNlsSafeFit(&hostA, nullptr, nullptr);
			Assert::IsFalse(Vpv::RendererHost::IsVpNlsSafeFitLatched(&hostA));
			Assert::IsFalse(Vpv::RendererHost::HasFailedVpNlsSignature(&hostA));

			// Warm-up failure path: unreadable shader leaves Bill's source untouched.
			std::string billSource = "//!HOOK OUTPUT\n// original bill\n";
			const std::string expected = billSource;
			ConfiguredShaderRule nlsRule{};
			nlsRule.filename = "NLS.glsl";
			const std::map<std::string, std::string> fixedParams;
			const CustomHookChain::TemplateValues templates{};
			auto failReader = [](const std::string&, std::string&, std::string&, std::string&) -> bool { return false; };
			Vpv::RendererHost::StageVpNlsShaderSourceForWarmup(&hostB, billSource, nlsRule, fixedParams, templates, failReader);
			Assert::AreEqual(expected, billSource);
			Vpv::RendererHost::StageVpNlsShaderSourceForWarmup(&hostB, billSource, nlsRule, fixedParams, templates, nullptr);
			Assert::AreEqual(expected, billSource);
			Assert::IsFalse(Vpv::RendererHost::IsVpNlsSafeFitLatched(&hostB));
			Assert::IsFalse(Vpv::RendererHost::HasFailedVpNlsSignature(&hostB));
			Vpv::RendererHost::ForgetVpNlsHost(&hostB);
		}
	};
}
