// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

// SW-HOSTCORE item 5 (CORE-9): a VP-V RendererState is keyed by the renderer's address. On e25669215 the ungated host hooks
// (OnQueueFlush, OnStateAccepted, BeforeReset, BeforeResetLiveQueue) created one for a PLAIN LibplaceboVideoRenderer through
// RendererOf, and no teardown seam erased it: the state outlived the renderer, and a later renderer at the same address
// inherited it.
// The host bodies compile only into the renderer DLLs, so the test reaches them through a test-only export of the Release
// renderer DLLs (both flavours), as BillSceneU7HostTests does. CONTRACT (blue, claude/sw-hostcore e78cf09da):
//   int VideoProcessorLibplaceboRendererStateCycleForTest(int32_t* plainAfterHooks, int32_t* plainAfterTeardown,
//       int32_t* plainSecondFresh, int32_t* vpvAfterCtor, int32_t* vpvAfterDestroy,
//       int32_t* plainOriginalOverVpvImpl, int32_t* vpvOriginalOverVpvImpl);   // the last two: 832e19b52 (R10 LOW-2)
// Each output is 1 while a VP-V RendererState exists for that renderer address (VpvHostAccess::HasRendererStateForTest),
// else 0. Returns 1 when the cycle ran, -1 on a null output or a throw.
//   plainAfterHooks    a plain renderer after the four hooks above were driven on it
//   plainAfterTeardown the same address after that renderer was destroyed
//   plainSecondFresh   a second plain renderer built at the same address, after the same hooks
//   vpvAfterCtor       an unattached Vpv::Renderer after construction (the probe's negative control: a state IS seen)
//   vpvAfterDestroy    the same address after its delete
//   plainOriginalOverVpvImpl  1 = Original: a plain renderer (no RendererState) asked over a non-Original VP-V ImplState
//                             (a scene test host, VpvHostAccess::IsRendererOriginalPathwayForTest). The CORE-9 `!rs` line.
//   vpvOriginalOverVpvImpl    the same over a Vpv::Renderer (unattached lock cleared): it follows its Impl, 0 (control)
// RED on e25669215: the export does not exist (and behaviourally plainAfterHooks / plainAfterTeardown / plainSecondFresh read 1).

#include <VP-V/tests/SettingsTestSupport.h>
#include <vprenderer/OptionalRendererLayout.h>

#include <cstdint>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace RendererStateLifetimeTestsNs
{
	namespace
	{
		constexpr const char* kCycleExport = "VideoProcessorLibplaceboRendererStateCycleForTest";
		using CycleFn = int(__cdecl*)(int32_t* plainAfterHooks, int32_t* plainAfterTeardown, int32_t* plainSecondFresh,
			int32_t* vpvAfterCtor, int32_t* vpvAfterDestroy, int32_t* plainOriginalOverVpvImpl, int32_t* vpvOriginalOverVpvImpl);

		struct RendererDll
		{
			HMODULE module = nullptr;
			~RendererDll() { if (module) FreeLibrary(module); }
		};

		void LoadRenderer(bool beta, RendererDll& dll)
		{
			HMODULE self = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&LoadRenderer), &self) != FALSE);
			wchar_t modulePath[MAX_PATH] = {};
			GetModuleFileNameW(self, modulePath, MAX_PATH);
			const std::wstring fullPath(modulePath);
			const std::wstring root = fullPath.substr(0, fullPath.find_last_of(L"\\/"));
			const std::wstring pluginPath = SettingsTestSupport::ResolveBesideOrParentW(root,
				std::wstring(OptionalRendererLayout::DirectoryName(beta)) + L"\\" + OptionalRendererLayout::PluginFileName(beta));
			dll.module = LoadLibraryExW(pluginPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
			Assert::IsNotNull(dll.module, (L"Build the Release renderer DLLs before this test: " + pluginPath).c_str());
		}

		// One cycle in the DLL of the given flavour. Every output starts at a sentinel (-1) so an unwritten one is visible.
		struct Cycle
		{
			int ran = -2;
			int32_t plainAfterHooks = -1;
			int32_t plainAfterTeardown = -1;
			int32_t plainSecondFresh = -1;
			int32_t vpvAfterCtor = -1;
			int32_t vpvAfterDestroy = -1;
			int32_t plainOriginalOverVpvImpl = -1;
			int32_t vpvOriginalOverVpvImpl = -1;
		};

		Cycle RunCycle(bool beta)
		{
			RendererDll dll;
			LoadRenderer(beta, dll);
			const auto fn = reinterpret_cast<CycleFn>(GetProcAddress(dll.module, kCycleExport));
			Assert::IsNotNull(reinterpret_cast<void*>(fn), L"the renderer DLL exports VideoProcessorLibplaceboRendererStateCycleForTest");
			Cycle c;
			c.ran = fn(&c.plainAfterHooks, &c.plainAfterTeardown, &c.plainSecondFresh, &c.vpvAfterCtor, &c.vpvAfterDestroy,
				&c.plainOriginalOverVpvImpl, &c.vpvOriginalOverVpvImpl);
			Assert::AreEqual(1, c.ran, L"the cycle ran (no throw)");
			return c;
		}

		const wchar_t* Flavour(bool beta) { return beta ? L"beta renderer" : L"release renderer"; }
	}

	TEST_CLASS(RendererStateLifetimeTests)
	{
	public:
		// RED on e25669215: no export; behaviourally the hooks created a RendererState that nothing erased (all three read 1).
		TEST_METHOD(PlainRendererCycleLeavesNoRendererState)
		{
			for (const bool beta : { false, true })
			{
				const Cycle c = RunCycle(beta);
				Assert::AreEqual<int32_t>(0, c.plainAfterHooks, Flavour(beta));
				Assert::AreEqual<int32_t>(0, c.plainAfterTeardown, Flavour(beta));
				Assert::AreEqual<int32_t>(0, c.plainSecondFresh, Flavour(beta));
			}
		}

		// Negative control of the probe: a Vpv::Renderer has a RendererState after construction (the probe reads 1 when a state
		// exists) and its destroy path removes it.
		TEST_METHOD(VpvRendererStateIsSeenAndRemovedOnDestroy)
		{
			for (const bool beta : { false, true })
			{
				const Cycle c = RunCycle(beta);
				Assert::AreEqual<int32_t>(1, c.vpvAfterCtor, Flavour(beta));
				Assert::AreEqual<int32_t>(0, c.vpvAfterDestroy, Flavour(beta));
			}
		}

		// R10 LOW-2: a renderer with no RendererState is Original even when its Impl key names a non-Original VP-V ImplState
		// (the `!rs` line). Without that line the Impl decides and the plain renderer reads non-Original (0).
		TEST_METHOD(PlainRendererWithoutStateIsOriginalOverAVpvImpl)
		{
			for (const bool beta : { false, true })
				Assert::AreEqual<int32_t>(1, RunCycle(beta).plainOriginalOverVpvImpl, Flavour(beta));
		}

		// Negative control: a renderer WITH state follows the same non-Original Impl (the predicate is not stuck at Original).
		TEST_METHOD(VpvRendererWithStateFollowsTheVpvImpl)
		{
			for (const bool beta : { false, true })
				Assert::AreEqual<int32_t>(0, RunCycle(beta).vpvOriginalOverVpvImpl, Flavour(beta));
		}
	};
}
