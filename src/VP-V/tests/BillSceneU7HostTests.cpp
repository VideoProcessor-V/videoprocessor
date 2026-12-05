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
//
// ADDENDUM 2 (U7 lane demand; THE ONE PLACE for the live rig, adjust here only): export kLiveHostExport, contract
//   int VideoProcessorLibplaceboAnalyzeSceneLiveHostForTest(
//       const uint16_t* luma, uint32_t width, uint32_t height,   // frames x (width * height) 10-bit codes, LSB-aligned (msbShift 6)
//       size_t frames, double sourceRateHz, int vpvPathway,      // 1: VP-V pathway host; 0: Original pathway host
//       void* results, size_t resultSize,                        // SceneDetectorResult[frames]
//       void* answers, size_t answerSize,                        // Vpv::Skeleton::SceneAnswer[frames] (vpvPathway 1 only)
//       char* raiseReason, size_t raiseReasonSize,               // SkeletonModule::RaiseReasonOf(implKey) after the last frame
//       size_t* externalEntries,                                 // SkeletonModule::ExternalEntriesOf(implKey) after the last frame
//       uint64_t* billSceneAnalyses, int* u7UnknownFallbackEngaged,   // as above (vpvPathway 1 only; else unwritten)
//       void* keys, size_t keysSize);                            // R2-B3: LiveHostKeys (below); keysSize != sizeof -> -1; null skips
// R2-B3 (integrator 12-05): the rig runs on the renderer's real key pair: Bill's renderer object (rendererKey) and, on the
// VP-V pathway, its ImplState (implKey, the extension host key the skeleton matches); never one address for both. On the
// Original pathway there is no ImplState, so rendererKey == implKey. skeletonHostKey = the first of {implKey, rendererKey}
// the module holds host state for (OverloadStateOf != null), 0 = none. The raise reason / entries above are read on implKey.
// It builds in the DLL one REAL SkeletonModule from the DEFAULT configuration (an empty configuration: every key at its
// shipped default, so analysis_lane and frame_analysis_store are off; never a cfg file from disk), lane worker threads
// off, and makes it the DLL hub's IExternalDemand for the call (the SigmaDeltaHookTests live rig pattern). No fake demand.
// vpvPathway 1: one host registered in the VP-V host store (as RegisterSceneTestHost) and the one store owner; 0: a host
// the renderer runs on the Original pathway (not in the VP-V store). For seq = 1..frames at sourceRateHz it drives the
// module as the renderer does: frame seq's luma delivered through SourceFrameTap::Deliver, the Begin phase, the lane's
// CPU workers stepped until idle, VpvHostAccess::AnalyzeScene(host, results[seq - 1], ..., seq, ...) (valid source, no
// cadence repeat), then (vpvPathway 1) answers[seq - 1] = Vpv::Skeleton::Demand()->SceneOf(host, seq), then AfterRender.
// raiseReason and LiveHostKeys::raiseReasonOnRendererKey are NUL-terminated (truncated to their size - 1). Results not written by AnalyzeScene stay as given.
// Returns 1 when every AnalyzeScene returned true, 0 when any returned false, -1 on a throw, a size mismatch or a rig that
// cannot be built. Everything (demand entries, host, owner, hub query) is undone before it returns.

#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <vprenderer/OptionalRendererLayout.h>
#include <SceneDetector.h>
#include <VP-V/modules/input/source_analysis/SceneDetector12.h>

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
		constexpr const char* kLiveHostExport = "VideoProcessorLibplaceboAnalyzeSceneLiveHostForTest";
		// Addendum 2: the reason the scene seam's raising demand names (p6-cutlaw-spec.md, pinned).
		constexpr const char* kSceneRaiseReason = "scene cuts (Bill resets)";

		using VpvHostFn = int(__cdecl*)(const void* answers, size_t answerSize, size_t frames, double sourceRateHz,
			void* results, size_t resultSize, uint64_t* billSceneAnalyses, int* u7UnknownFallbackEngaged);
		using UnregisteredFn = int(__cdecl*)(void* out, size_t outSize, uint32_t* analyzeCalls, uint32_t* resetCalls);
		using LiveHostFn = int(__cdecl*)(const uint16_t* luma, uint32_t width, uint32_t height, size_t frames, double sourceRateHz,
			int vpvPathway, void* results, size_t resultSize, void* answers, size_t answerSize, char* raiseReason, size_t raiseReasonSize,
			size_t* externalEntries, uint64_t* billSceneAnalyses, int* u7UnknownFallbackEngaged, void* keys, size_t keysSize);

		// R2-B3: the key report of the live export (pinned layout, identical in the export).
		struct LiveHostKeys
		{
			uint64_t rendererKey;                  // the Bill-side host
			uint64_t implKey;                      // the ImplState (extension host key)
			uint64_t skeletonHostKey;              // first of {implKey, rendererKey} with module host state; 0 = none
			char raiseReasonOnRendererKey[256];    // RaiseReasonOf(rendererKey)
			uint32_t externalEntriesOnRendererKey;
			uint32_t reserved;                     // 0
		};
		static_assert(sizeof(LiveHostKeys) == 288, "LiveHostKeys is the pinned 288-byte layout");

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

		// ---- Addendum 2 live rig -----------------------------------------------------------------------------------------
		// The first frame index whose source time (index / rate) is past one second. Spec item 3 makes unanswered frames
		// persisting for over 1 s of source time a visible fault, so from here on U7 must answer: the warm-up bar is the
		// spec's own, not fitted to how many frames the lane needs.
		size_t FirstIndexPastOneSecond(double rateHz) { return static_cast<size_t>(std::floor(rateHz)) + 1; }

		// Picture content in Bill's 10-bit codes, every bar from SceneDetector12's constants (Bill's law scaled to 12 bits):
		// both scenes stay above Bill's dark-sample bar (so no sample and no mean is near black: no darkness entry can add a
		// reset), and their code ranges are disjoint, so the normalised histogram distance between them is 1 (above U7's
		// CutFadeJudge::kCutHistFrac 0.5) and the mean step is over twice Bill's own hard-cut average bar.
		using SD12 = Vpv::SceneDetector12;
		constexpr uint32_t kDarkSampleMax10 = SD12::kDarkSampleMax12 / SD12::kScale10To12;
		constexpr uint32_t kHardCutAvg10 = SD12::kHardCutAverageDiffMin12 / SD12::kScale10To12;
		constexpr uint32_t kTextureCodes = kHardCutAvg10;                 // the ramp width inside one scene
		constexpr uint32_t kSceneALow10 = 2 * kDarkSampleMax10;
		constexpr uint32_t kSceneBLow10 = kSceneALow10 + kTextureCodes + 2 * kHardCutAvg10;
		constexpr uint32_t kBillLumaMax10 = (1u << SD12::kBillLumaBits) - 1u;
		static_assert(kSceneALow10 > kDarkSampleMax10, "scene A is above Bill's dark-sample bar");
		static_assert(kSceneALow10 + kTextureCodes <= kSceneBLow10, "scene code ranges are disjoint");
		static_assert(kSceneBLow10 + kTextureCodes <= kBillLumaMax10, "scene B fits Bill's 10-bit range");

		// A small picture (the size the skeleton live rigs use); the ramp moves one sample per frame so no two frames of a
		// scene are identical (a moving shot, never a hold), while its histogram stays the scene's.
		constexpr uint32_t kW = 64;
		constexpr uint32_t kH = 48;

		struct LiveClip
		{
			std::vector<uint16_t> luma;
			std::vector<size_t> contentCuts;   // frame indices where the picture changes scene
			size_t frames = 0;
		};

		// Scene A for two seconds plus, scene B for one second plus, scene A again: two content cuts, both past the warm-up.
		LiveClip MakeClip(double rateHz)
		{
			const size_t k = FramesOverOneSecond(rateHz);
			LiveClip c;
			c.frames = 4 * k;
			c.contentCuts = { 2 * k, 3 * k };
			c.luma.resize(c.frames * kW * kH);
			for (size_t f = 0; f < c.frames; ++f)
			{
				const bool sceneB = f >= c.contentCuts[0] && f < c.contentCuts[1];
				const uint32_t low = sceneB ? kSceneBLow10 : kSceneALow10;
				for (uint32_t y = 0; y < kH; ++y)
					for (uint32_t x = 0; x < kW; ++x)
					{
						const uint32_t ramp = static_cast<uint32_t>((x + y + f) % kTextureCodes);
						c.luma[(f * kH + y) * kW + x] = static_cast<uint16_t>(low + ramp);
					}
			}
			return c;
		}

		struct LiveRun
		{
			int handled = -2;
			std::vector<SceneDetectorResult> results;
			std::vector<Answer> answers;
			std::string raiseReason;
			size_t externalEntries = ~size_t{ 0 };
			uint64_t billSceneAnalyses = ~uint64_t{ 0 };
			int fallbackEngaged = -1;
			LiveHostKeys keys;
			std::string raiseReasonOnRendererKey;
		};

		// The live rig (see the ADDENDUM 2 contract at the top). Sentinels make an unwritten output visible.
		LiveRun RunLiveHost(const RendererDll& dll, const LiveClip& clip, double rateHz, bool vpvPathway)
		{
			const auto run = Export<LiveHostFn>(dll, kLiveHostExport);
			LiveRun r;
			r.results.resize(clip.frames);
			for (SceneDetectorResult& x : r.results)
			{
				x.status = SceneDetectorStatus::Failed;
				x.safeBoundary = true;
			}
			r.answers.resize(clip.frames);
			char reason[256] = {};
			reason[0] = '?';
			// Sentinels: an unwritten key report shows as zero keys, a '?' reason and an impossible entry count.
			std::memset(&r.keys, 0, sizeof(r.keys));
			r.keys.raiseReasonOnRendererKey[0] = '?';
			r.keys.externalEntriesOnRendererKey = ~uint32_t{ 0 };
			r.handled = run(clip.luma.data(), kW, kH, clip.frames, rateHz, vpvPathway ? 1 : 0,
				r.results.data(), sizeof(SceneDetectorResult), r.answers.data(), sizeof(Answer), reason, sizeof(reason),
				&r.externalEntries, &r.billSceneAnalyses, &r.fallbackEngaged, &r.keys, sizeof(LiveHostKeys));
			reason[sizeof(reason) - 1] = '\0';
			r.keys.raiseReasonOnRendererKey[sizeof(r.keys.raiseReasonOnRendererKey) - 1] = '\0';
			r.raiseReason = reason;
			r.raiseReasonOnRendererKey = r.keys.raiseReasonOnRendererKey;
			return r;
		}

		// R2-B3 wrong-key control: nothing is declared on Bill's renderer key.
		void AssertNothingOnRendererKey(const LiveRun& r)
		{
			Assert::AreEqual(std::string(), r.raiseReasonOnRendererKey, L"no raising demand on Bill's renderer key (R2-B3)");
			Assert::AreEqual(uint32_t{ 0 }, r.keys.externalEntriesOnRendererKey, L"no external demand entry on Bill's renderer key (R2-B3)");
		}

		std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }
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

		// ADDENDUM 2. Default configuration (analysis_lane off), VP-V pathway, REAL skeleton module and U7 (no injected
		// answers): the scene seam raises the lane with the reason "scene cuts (Bill resets)", so U7 answers (Active, not
		// Warming) once the warm-up second has passed, and Bill's resets fall exactly on U7's delivered cut frames.
		// R2-B3: the demand must sit on the ImplState key the skeleton matches, never on Bill's renderer key; on bc134b3de
		// (declared on the renderer key) the reason sits on rendererKey, implKey shows none and the scene stays Warming.
		// Fails on f74409ac3: there the seam declares no demand, so with analysis_lane off the host has no lane, every
		// SceneOf is unknown ("no analysis lane"), every frame stays Warming, no reset ever fires and RaiseReasonOf is
		// empty (the export itself is new in Addendum 2: on f74409ac3 the first failure is its absence).
		TEST_METHOD(DefaultConfigVpvHostRaisesTheLaneSoResetsFollowU7)
		{
			for (const bool beta : { false, true })
				for (const double rate : kRates)
				{
					const LiveClip clip = MakeClip(rate);
					RendererDll dll;
					LoadRenderer(beta, dll);
					const LiveRun r = RunLiveHost(dll, clip, rate, true);
					Assert::AreEqual(1, r.handled, L"VP-V pathway: AnalyzeScene handles every frame (returns true)");
					Assert::AreNotEqual(r.keys.rendererKey, r.keys.implKey,
						L"VP-V: Bill's renderer key and the ImplState key are different objects (else R2-B3 is invisible)");
					Assert::AreNotEqual(uint64_t{ 0 }, r.keys.implKey, L"VP-V: the rig reports the ImplState key");
					Assert::AreEqual(r.keys.implKey, r.keys.skeletonHostKey, L"VP-V: the skeleton's host state is the ImplState's");
					Assert::AreEqual(std::string(kSceneRaiseReason), r.raiseReason,
						L"the scene seam's raising demand is on the ImplState key with reason \"scene cuts (Bill resets)\"");
					Assert::AreEqual(size_t{ 1 }, r.externalEntries, L"one external demand entry on the ImplState key: the scene seam's");
					AssertNothingOnRendererKey(r);
					Assert::AreEqual(uint64_t{ 0 }, r.billSceneAnalyses, L"Bill's scene law (SceneDetector12::Analyze) never runs on VP-V");
					const size_t answeredFrom = FirstIndexPastOneSecond(rate);
					size_t u7Cuts = 0;
					for (size_t i = 0; i < clip.frames; ++i)
					{
						const Answer& a = r.answers[i];
						const SceneDetectorResult& x = r.results[i];
						if (i >= answeredFrom)
						{
							const std::wstring why = a.why != nullptr ? Wide(a.why) : std::wstring(L"(null)");
							Assert::IsTrue(a.known, (L"U7 answers past the warm-up second on the default config; why: " + why + Frame(i)).c_str());
						}
						const SceneDetectorStatus want = a.known ? SceneDetectorStatus::Active : SceneDetectorStatus::Warming;
						Assert::IsTrue(x.status == want, (L"status follows U7 (known -> Active, unknown -> Warming)" + Frame(i)).c_str());
						Assert::AreEqual(a.cut, x.safeBoundary, (L"reset exactly on U7's delivered cut frames" + Frame(i)).c_str());
						Assert::AreEqual(a.cut, x.hardCutConfirmed, (L"confirmed exactly on U7's delivered cut frames" + Frame(i)).c_str());
						if (i > 0)
						{
							const uint64_t step = x.eventId - r.results[i - 1].eventId;
							Assert::AreEqual(uint64_t{ a.cut ? 1u : 0u }, step, (L"event id +1 per U7 cut only" + Frame(i)).c_str());
						}
						u7Cuts += a.cut ? 1u : 0u;
					}
					// Not vacuous: the clip's scene changes are past the warm-up, so U7 must have delivered at least one cut.
					Assert::IsTrue(u7Cuts >= 1, L"U7 delivered a cut for the clip's scene changes (resets actually fired)");
					Assert::AreEqual(0, r.fallbackEngaged, L"U7 answered: no input.scene_cut_u7_unknown fallback");
				}
		}

		// ADDENDUM 2 NEGATIVE CONTROL: the same live rig and clip on the Original pathway -> the seam leaves the frame to Bill
		// (false, `out` untouched) and declares NO demand: no raise reason, no external entry, so the default configuration's
		// lane stays off for an Original host. (OriginalPathwayStillLeavesTheFrameToBill above stays unchanged.)
		TEST_METHOD(OriginalPathwayDeclaresNoSceneDemand)
		{
			for (const bool beta : { false, true })
				for (const double rate : kRates)
				{
					const LiveClip clip = MakeClip(rate);
					RendererDll dll;
					LoadRenderer(beta, dll);
					const LiveRun r = RunLiveHost(dll, clip, rate, false);
					Assert::AreEqual(0, r.handled, L"Original: AnalyzeScene returns false, Bill's block runs");
					Assert::AreEqual(std::string(), r.raiseReason, L"Original: no raising demand (empty RaiseReasonOf)");
					Assert::AreEqual(size_t{ 0 }, r.externalEntries, L"Original: no external demand entry");
					// No ImplState on the Original pathway (rendererKey == implKey): both reads are of Bill's renderer key.
					AssertNothingOnRendererKey(r);
					for (size_t i = 0; i < clip.frames; ++i)
					{
						Assert::IsTrue(r.results[i].status == SceneDetectorStatus::Failed, (L"Original: `out` untouched" + Frame(i)).c_str());
						Assert::IsTrue(r.results[i].safeBoundary, (L"Original: `out` untouched (sentinel kept)" + Frame(i)).c_str());
					}
				}
		}
	};
}
