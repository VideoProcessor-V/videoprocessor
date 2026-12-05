// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

// P6-CUTLAW red (host level). On the VP-V pathway VpvHostAccess::AnalyzeScene returns U7's confirmed-cut decision
// (BillSceneFromU7) instead of running Bill's scene law (SceneDetector12::Analyze), so Bill's NLS / crop / subtitle
// resets fire on U7 cuts and the per-host counter `billSceneAnalyses` stays 0. Original pathway: unchanged (false, `out`
// untouched, Bill's block analyses).
// The AnalyzeScene bodies compile only into the renderer DLLs (VpvHostImpl.cpp), so the tests reach them through
// test-only exports of the Release renderer DLLs (both flavours), as BillLinesInPlaceTests (P-BILL A1) does.
//
// THE ONE PLACE THAT KNOWS THE VP-V HOST RIG (adjust here only): export kVpvHostExport, contract
//   int VideoProcessorLibplaceboAnalyzeSceneVpvHostForTest(
//       const void* answers, size_t answerSize,            // Vpv::Skeleton::SceneAnswer[frames], answerSize == sizeof(SceneAnswer)
//       size_t frames, double sourceRateHz,
//       void* results, size_t resultSize,                  // SceneDetectorResult[frames], resultSize == sizeof(SceneDetectorResult)
//       uint64_t* billSceneAnalyses,                       // the host's counter after the last frame
//       int* u7UnknownFallbackEngaged);                    // 1 when FallbackCatalog id input.scene_cut_u7_unknown is engaged
// It builds one host registered in the VP-V host store (VP-V pathway, a valid analysis source, no cadence repeat, no
// P4 record so no mean), installs a fake IExternalDemand in the DLL's hub answering SceneOf(owner, seq) = answers[seq - 1]
// for the one registered store owner, and calls VpvHostAccess::AnalyzeScene(host, out, ...) for seq = 1..frames at
// sourceRateHz. Returns 1 when every call returned true (VP-V handled the site), 0 when any returned false, -1 on a
// throw or a size mismatch. On the base the export does not exist: the VP-V tests fail on that (the counter and the
// U7 route are missing), the Original-pathway guard passes.

#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <vprenderer/OptionalRendererLayout.h>
#include <SceneDetector.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace BillSceneU7HostTestsNs
{
	namespace
	{
		using Answer = Vpv::Skeleton::SceneAnswer;

		constexpr const char* kVpvHostExport = "VideoProcessorLibplaceboAnalyzeSceneVpvHostForTest";
		constexpr const char* kUnregisteredExport = "VideoProcessorLibplaceboAnalyzeSceneUnregisteredHostForTest";
		constexpr const char* kUnknownFallbackId = "input.scene_cut_u7_unknown";

		using VpvHostFn = int(__cdecl*)(const void* answers, size_t answerSize, size_t frames, double sourceRateHz,
			void* results, size_t resultSize, uint64_t* billSceneAnalyses, int* u7UnknownFallbackEngaged);
		using UnregisteredFn = int(__cdecl*)(void* out, size_t outSize, uint32_t* analyzeCalls, uint32_t* resetCalls);

		// Example measured source rates (film at NTSC timing, 60p); the 1 s persistence bar is derived from each.
		const double kRates[] = { 24000.0 / 1001.0, 60.0 };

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

		template <class Fn>
		Fn Export(const RendererDll& dll, const char* name)
		{
			const auto fn = reinterpret_cast<Fn>(GetProcAddress(dll.module, name));
			const std::string text = std::string("the renderer DLL exports ") + name;
			Assert::IsNotNull(reinterpret_cast<void*>(fn), std::wstring(text.begin(), text.end()).c_str());
			return fn;
		}

		struct HostRun
		{
			int handled = -2;
			std::vector<SceneDetectorResult> results;
			uint64_t billSceneAnalyses = ~uint64_t{ 0 };
			int fallbackEngaged = -1;
		};

		// The VP-V host rig (see the contract at the top). Sentinels make an unwritten output visible.
		HostRun RunVpvHost(const RendererDll& dll, const std::vector<Answer>& answers, double rateHz)
		{
			const auto run = Export<VpvHostFn>(dll, kVpvHostExport);
			HostRun r;
			r.results.resize(answers.size());
			for (SceneDetectorResult& x : r.results)
			{
				x.status = SceneDetectorStatus::Failed;
				x.safeBoundary = true;
			}
			r.handled = run(answers.data(), sizeof(Answer), answers.size(), rateHz,
				r.results.data(), sizeof(SceneDetectorResult), &r.billSceneAnalyses, &r.fallbackEngaged);
			return r;
		}

		Answer Known(bool cut, bool cutLate = false)
		{
			Answer a;
			a.known = true;
			a.cut = cut;
			a.cutLate = cut && cutLate;
			a.cutHere = cut && !cutLate;
			a.confirmed = true;
			a.from = Answer::From::Live;
			return a;
		}

		Answer Unknown()
		{
			Answer a;
			a.why = "no analysis lane";
			return a;
		}

		std::wstring Frame(size_t i) { return L" (frame " + std::to_wstring(i + 1) + L")"; }

		// Frames that span strictly more than one second of source time at `rateHz`.
		size_t FramesOverOneSecond(double rateHz) { return static_cast<size_t>(std::floor(rateHz)) + 2; }
	}

	TEST_CLASS(BillSceneU7HostTests)
	{
	public:
		// Fails on the base (no export: SceneDetector12 decides and the counter does not exist), when a reset lands
		// off a U7 cut frame, when an event id does not advance once per cut, or when Bill's law runs on VP-V.
		TEST_METHOD(VpvHostResetsFollowU7CutsAndBillsLawNeverRuns)
		{
			const bool cuts[] = { false, true, false, false, true, false, true, false };
			const bool late[] = { false, false, false, false, true, false, false, false };
			std::vector<Answer> answers;
			for (size_t i = 0; i < sizeof(cuts) / sizeof(cuts[0]); ++i)
				answers.push_back(Known(cuts[i], late[i]));
			for (const bool beta : { false, true })
				for (const double rate : kRates)
				{
					RendererDll dll;
					LoadRenderer(beta, dll);
					const HostRun r = RunVpvHost(dll, answers, rate);
					Assert::AreEqual(1, r.handled, L"VP-V pathway: AnalyzeScene handles every frame (returns true)");
					Assert::AreEqual(uint64_t{ 0 }, r.billSceneAnalyses, L"Bill's scene law (SceneDetector12::Analyze) never runs on VP-V");
					for (size_t i = 0; i < answers.size(); ++i)
					{
						const SceneDetectorResult& x = r.results[i];
						Assert::IsTrue(x.status == SceneDetectorStatus::Active, (L"known -> Active" + Frame(i)).c_str());
						Assert::AreEqual(cuts[i], x.safeBoundary, (L"reset exactly on U7 cut frames" + Frame(i)).c_str());
						Assert::AreEqual(cuts[i], x.hardCutConfirmed, (L"confirmed exactly on U7 cut frames" + Frame(i)).c_str());
						Assert::AreEqual(late[i] ? 1 : 0, static_cast<int>(x.eventFramesBack), (L"cutLate -> 1 frame back" + Frame(i)).c_str());
						if (i > 0)
						{
							const uint64_t step = x.eventId - r.results[i - 1].eventId;
							Assert::AreEqual(uint64_t{ cuts[i] ? 1u : 0u }, step, (L"event id +1 per cut only" + Frame(i)).c_str());
						}
					}
					Assert::AreEqual(0, r.fallbackEngaged, L"every frame answered: no U7-unknown fallback");
				}
		}

		// NEGATIVE CONTROL: U7 answers every frame without a cut (some only possible) for over a second -> no reset at all,
		// one event id throughout, Bill's law still not run.
		TEST_METHOD(VpvHostWithoutU7CutsNeverResets)
		{
			for (const bool beta : { false, true })
				for (const double rate : kRates)
				{
					std::vector<Answer> answers;
					for (size_t i = 0; i < FramesOverOneSecond(rate); ++i)
					{
						Answer a = Known(false);
						a.cutPossible = (i % 5) == 2;
						answers.push_back(a);
					}
					RendererDll dll;
					LoadRenderer(beta, dll);
					const HostRun r = RunVpvHost(dll, answers, rate);
					Assert::AreEqual(1, r.handled, L"VP-V pathway handles every frame");
					Assert::AreEqual(uint64_t{ 0 }, r.billSceneAnalyses, L"Bill's scene law never runs on VP-V");
					for (size_t i = 0; i < answers.size(); ++i)
					{
						Assert::IsTrue(r.results[i].status == SceneDetectorStatus::Active, (L"known -> Active" + Frame(i)).c_str());
						Assert::IsFalse(r.results[i].safeBoundary, (L"no U7 cut -> no reset" + Frame(i)).c_str());
						Assert::AreEqual(r.results[0].eventId, r.results[i].eventId, (L"one event id without cuts" + Frame(i)).c_str());
					}
					Assert::AreEqual(0, r.fallbackEngaged, L"every frame answered: no U7-unknown fallback");
				}
		}

		// U7 cannot answer for over a second -> Warming, no reset, never Bill's analysis, and visible as the FallbackCatalog
		// entry; NEGATIVE CONTROL: under half a second unanswered, then answered -> no entry.
		TEST_METHOD(VpvHostUnansweredFramesAreVisibleNeverBillsLaw)
		{
			for (const bool beta : { false, true })
				for (const double rate : kRates)
				{
					RendererDll dll;
					LoadRenderer(beta, dll);
					const std::vector<Answer> longGap(FramesOverOneSecond(rate), Unknown());
					const HostRun r = RunVpvHost(dll, longGap, rate);
					Assert::AreEqual(1, r.handled, L"VP-V pathway handles unanswered frames too (no Bill fallback)");
					Assert::AreEqual(uint64_t{ 0 }, r.billSceneAnalyses, L"unanswered: still no Bill analysis");
					for (size_t i = 0; i < longGap.size(); ++i)
					{
						Assert::IsTrue(r.results[i].status == SceneDetectorStatus::Warming, (L"!known -> Warming" + Frame(i)).c_str());
						Assert::IsFalse(r.results[i].safeBoundary, (L"!known -> no reset" + Frame(i)).c_str());
					}
					const std::string id(kUnknownFallbackId);
					Assert::AreEqual(1, r.fallbackEngaged, (L"over 1 s unanswered engages " + std::wstring(id.begin(), id.end())).c_str());

					std::vector<Answer> shortGap(static_cast<size_t>(std::floor(rate / 2.0)), Unknown());
					shortGap.push_back(Known(false));
					shortGap.push_back(Known(false));
					const HostRun c = RunVpvHost(dll, shortGap, rate);
					Assert::AreEqual(1, c.handled, L"control: VP-V pathway handles every frame");
					Assert::AreEqual(0, c.fallbackEngaged, L"control: under half a second unanswered, then answered: no entry");
				}
		}

		// Original pathway guard (passes on the base and must keep passing): a host never registered in the VP-V store gets
		// false, `out` byte-unchanged, and no detector call, so Bill's own block analyses as before.
		TEST_METHOD(OriginalPathwayStillLeavesTheFrameToBill)
		{
			for (const bool beta : { false, true })
			{
				RendererDll dll;
				LoadRenderer(beta, dll);
				const auto analyze = Export<UnregisteredFn>(dll, kUnregisteredExport);
				std::vector<unsigned char> out(sizeof(SceneDetectorResult));
				for (size_t i = 0; i < out.size(); ++i)
					out[i] = static_cast<unsigned char>(0x3C ^ i);
				const std::vector<unsigned char> before = out;
				uint32_t analyzeCalls = 0xFFFFFFFFu;
				uint32_t resetCalls = 0xFFFFFFFFu;
				Assert::AreEqual(0, analyze(out.data(), out.size(), &analyzeCalls, &resetCalls), L"Original: false, Bill's block runs");
				Assert::IsTrue(std::memcmp(before.data(), out.data(), out.size()) == 0, L"Original: `out` byte-unchanged");
				Assert::AreEqual(0u, analyzeCalls, L"Original: the guard never analyses (Bill's block does, once)");
				Assert::AreEqual(0u, resetCalls, L"Original: no reset without an armed sentinel");
			}
		}
	};
}
