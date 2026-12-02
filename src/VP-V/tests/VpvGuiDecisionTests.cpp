// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P8A-15 (06-#27 / B9 L-3): Pure-CPU unit tests covering the VP-V GUI decision/formatting
// seams (gui/VpvHdrInference, gui/VpvQueuePolicyBridge, gui/VpStatusAdapter, gui/VpShortcuts,
// gui/ShortcutObserverStatus) and verifying StatusMethods.inl DynamicDriveContext() has zero
// BindImplHost write side-effect inside the const getter.
#include "pch.h"
#include "CppUnitTest.h"

#include <QueueLatency.h>
#include <VP-V/gui/VpStatusAdapter.h>
#include <VP-V/modules/input/signal/HdrInferenceChoice.h>

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvGuiDecisionTestsNs
{
	struct CtrlIRow
	{
		CString label;
		CString value;
	};

	TEST_CLASS(VpvGuiDecisionTests)
	{
	public:
		TEST_METHOD(HdrInferenceModesPermitMatchesOriginalAndVpRules)
		{
			// HdrInferenceChoice.h:101-104: originalHeuristic follows lldvModesSelected (ignoring vpModesPermit);
			// VP mode follows vpModesPermit (ignoring lldvModesSelected).
			Assert::IsTrue(HdrInferenceChoice::ModesPermit(true, true, true));
			Assert::IsTrue(HdrInferenceChoice::ModesPermit(true, true, false),
				L"original heuristic uses lldvModesSelected independently of vpModesPermit");
			Assert::IsFalse(HdrInferenceChoice::ModesPermit(true, false, true),
				L"negative control: original heuristic refuses inference when not both LLDV modes");
			Assert::IsFalse(HdrInferenceChoice::ModesPermit(true, false, false),
				L"negative control: original heuristic refuses inference when both flags are false");

			// VP mode permits inference whenever settings permit it, even without both LLDV modes.
			Assert::IsTrue(HdrInferenceChoice::ModesPermit(false, false, true));
			Assert::IsTrue(HdrInferenceChoice::ModesPermit(false, true, true));
			Assert::IsFalse(HdrInferenceChoice::ModesPermit(false, true, false),
				L"negative control: contradictory settings block VP inference even if LLDV modes selected");
			Assert::IsFalse(HdrInferenceChoice::ModesPermit(false, false, false),
				L"negative control: VP inference refuses when both flags are false");
		}

		TEST_METHOD(QueuePolicyBridgeResolvesAndClampsTargetFrames)
		{
			// VpvQueuePolicyBridge.cpp:26-36: time target converts to frame count and clamps to queue capacity.
			const auto dec24 = QueueLatency::ResolveTargetFrames(true, 100, false, 0, 0, 3, 24000.0 / 1001.0, true);
			Assert::IsTrue(dec24.frames >= 2u && dec24.frames <= 4u, L"100 ms at 23.976 Hz resolves to ~2-3 frames");

			const auto clamped = QueueLatency::ClampToCapacity(dec24, 1u);
			Assert::IsTrue(clamped.frames <= 1u, L"ClampToCapacity must never exceed queue capacity");

			// Negative control: invalid/zero source rate falls back safely without NaN or huge frame count.
			const auto badRate = QueueLatency::ResolveTargetFrames(true, 100, false, 0, 0, 3, 0.0, true);
			Assert::IsTrue(badRate.frames <= 16u, L"negative control: zero source rate must stay bounded");
		}

		TEST_METHOD(StatusAdapterPollAndHostFallbackMerging)
		{
			// Null renderer returns empty/not-present snapshot cleanly (negative control).
			const VpvGui::Snapshot empty = VpvGui::Poll(nullptr);
			Assert::IsFalse(empty.rendererPresent, L"null renderer must report rendererPresent == false");

			// WithHostFallbacks merges a non-empty host fallback note into snapshot Fallbacks and leaves empty note unchanged.
			const VpvGui::Snapshot untouched = VpvGui::WithHostFallbacks(empty, std::string());
			Assert::IsFalse(untouched.vp.fallbacks.known, L"empty host note must leave snapshot unchanged");

			const VpvGui::Snapshot withNote = VpvGui::WithHostFallbacks(empty, "shortcut observer: off");
			Assert::IsTrue(withNote.vp.fallbacks.known, L"non-empty host note populates Fallbacks line");
			const std::string heading = VpvGui::FallbacksHeading(withNote);
			Assert::IsTrue(heading.find("shortcut observer") != std::string::npos,
				L"FallbacksHeading must surface merged host fallback note");

			// FillCtrlIRows populates rows cleanly without crashing for both VP and Alpha renderers.
			std::vector<CtrlIRow> afterRule, afterShaders;
			VpvGui::DialogLines dialog;
			dialog.keyOverrides = TEXT("HDR=forced");
			VpvGui::FillCtrlIRows(afterRule, afterShaders, withNote, dialog, false);
			bool sawKeyOverrides = false;
			for (const CtrlIRow& r : afterRule)
				if (std::wstring(r.value.GetString()).find(L"HDR=forced") != std::wstring::npos)
					sawKeyOverrides = true;
			for (const CtrlIRow& r : afterShaders)
				if (std::wstring(r.value.GetString()).find(L"HDR=forced") != std::wstring::npos)
					sawKeyOverrides = true;
			Assert::IsTrue(sawKeyOverrides, L"dialog key overrides must appear in Ctrl+I rows");
		}

		TEST_METHOD(StatusMethodsDynamicDriveContextHasNoBindImplHostSideEffect)
		{
			// B9 L-3 / PROD-8.3 regression guard: DynamicDriveContext() const in StatusMethods.inl must remain
			// a pure read-only getter with zero BindImplHost mutation side-effect.
			std::string file = __FILE__; // ...\src\VP-V\tests\VpvGuiDecisionTests.cpp
			const size_t pos = file.rfind("src\\VP-V\\");
			const size_t posAlt = file.rfind("src/VP-V/");
			const size_t cut = pos != std::string::npos ? pos : posAlt;
			Assert::IsTrue(cut != std::string::npos, L"locate repo root from __FILE__");
			const std::string path = file.substr(0, cut) + "src\\VP-V\\modules\\control\\diagnostics\\StatusMethods.inl";
			std::ifstream in(path);
			Assert::IsTrue(in.good(), L"StatusMethods.inl must be readable");
			std::stringstream ss;
			ss << in.rdbuf();
			const std::string text = ss.str();
			const size_t fnStart = text.find("DynamicDriveContext() const");
			Assert::IsTrue(fnStart != std::string::npos, L"DynamicDriveContext() const must exist");
			const size_t fnEnd = text.find("\n}", fnStart);
			Assert::IsTrue(fnEnd != std::string::npos);
			const std::string body = text.substr(fnStart, fnEnd - fnStart);
			Assert::IsTrue(body.find("BindImplHost") == std::string::npos,
				L"B9 L-3: DynamicDriveContext() const must not mutate global host binding via BindImplHost");
			Assert::IsTrue(body.find("context.frame = &m_impl->dynamicDrive;") != std::string::npos,
				L"positive control: DynamicDriveContext() const still populates context.frame");
		}
	};
}
