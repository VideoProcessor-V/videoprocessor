// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SK-MV (doc 83 section 5, guard 1): the runtime ONE-ENGINE GUARD. NvOpticalFlow::Sessions (NvOpticalFlow.h) counts every open
// Engine / HintedEngine per GPU. The CPU test pins the counting rules; the hardware test (VP_TEST_GPU=hardware, NVIDIA) runs the
// look-ahead producer, the de-judder's matcher (with and without a pair) and the long-pair service and asserts that exactly one
// NvOpticalFlow::Engine is open on the GPU throughout and that no second one was ever opened. CFA-4 (owner 2026-12-05, OD:1176): the
// long pair runs on that one session (no Hinted session; LongPairOneSessionTests.cpp).
// Owner decision P-NVOF-SPLIT 2026-12-05: the camera fit's own unhinted session is counted apart (SessionKind::Camera); the hardware
// proofs of the split (camera stream unhinted, shared stream hinted, visible session failure, session counts) are in NvofCameraStreamTests.cpp.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/NvOpticalFlow.h>
#include <VP-V/modules/motion/estimation/longpair/LongPairService.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <dxgi1_2.h>
#include <libplacebo/d3d11.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>

#include <chrono>
#include <memory>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	// LS-MO-VEC 7 (MOA-10 = S02 N-12): when may a hardware NVOF test skip? Only when the hardware it needs is missing: nvofapi64.dll
	// (no NVIDIA driver with the optical flow engine) or an optical flow engine that does not open on the test's device (an older
	// GPU / driver: NvOpticalFlow::Engine::Open fails). Any OTHER producer error, with the library present and the engine opening,
	// is a producer regression and FAILS the test (the old tests called RequireOrSkip(false) on any producer error: a green SKIP).
	// R4 (owner rulings): a missing-hardware skip FAILS CLOSED on a machine that must have the hardware: VP_TEST_REQUIRE_HARDWARE=1
	// (the owner's local gates), VP_TEST_REQUIRE_GPU=1 or VP_TEST_REQUIRE_ALL=1. HardwarePrerequisites::RequireOrSkip(Kind::Gpu) is
	// armed only by VP_TEST_REQUIRE_GPU / _ALL, so the rule is applied here, not left to it.
	namespace NvofProducerFailure
	{
		enum class Verdict { SkipNoDriverLibrary, SkipNoEngine, Fail };
		enum class Outcome { Skipped, FailedHardwareRequired, FailedProducerRegression };

		// The rule, from the two hardware facts (the producer's own error text plays no part: it is what is being judged).
		inline Verdict Classify(bool driverLibraryPresent, bool engineOpens)
		{
			if (!driverLibraryPresent)
				return Verdict::SkipNoDriverLibrary;
			if (!engineOpens)
				return Verdict::SkipNoEngine;
			return Verdict::Fail;
		}

		// The exit for a verdict on a machine that does (or need not) have the hardware: a regression always fails; missing hardware
		// fails when the hardware is required, and is a skip otherwise.
		inline Outcome ExitFor(Verdict verdict, bool hardwareRequired)
		{
			if (verdict == Verdict::Fail)
				return Outcome::FailedProducerRegression;
			return hardwareRequired ? Outcome::FailedHardwareRequired : Outcome::Skipped;
		}

		// VP_TEST_REQUIRE_HARDWARE=1 / VP_TEST_REQUIRE_ALL=1 (RequireHardware) or VP_TEST_REQUIRE_GPU=1 (Required(Kind::Gpu)).
		inline bool HardwareRequired()
		{
			return HardwarePrerequisites::RequireHardware() || HardwarePrerequisites::Required(HardwarePrerequisites::Kind::Gpu);
		}

		// The old rule of these tests (a skip for every producer error), kept as the negative control of the CPU pin.
		inline bool OldRuleSkips(bool, bool) { return true; }
		// The old missing-hardware exit (RequireOrSkip(Kind::Gpu)): it failed only under VP_TEST_REQUIRE_GPU / _ALL, never under
		// VP_TEST_REQUIRE_HARDWARE alone (HardwarePrerequisites::Required).
		inline bool OldExitFailsUnder(bool requireHardwareOnly, bool requireGpu) { return !requireHardwareOnly && requireGpu; }

		// The library, loaded as NvOpticalFlow.cpp loads it (System32 only).
		inline bool DriverLibraryPresent()
		{
			HMODULE module = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			if (!module)
				return false;
			FreeLibrary(module);
			return true;
		}

		// An engine opened (and closed again) on `device`. Call it only after the test's producer stopped: a second open engine on the
		// GPU would be counted by NvOpticalFlow::Sessions and could be refused as busy.
		inline bool EngineOpens(ID3D11Device* device, std::string& why)
		{
			if (!device)
			{
				why = "no device";
				return false;
			}
			CComPtr<ID3D11DeviceContext> context;
			device->GetImmediateContext(&context);
			NvOpticalFlow::Engine probe;
			if (probe.Open(device, context, 640, 360, NvOpticalFlow::Preset::Fast))
				return true;
			why = probe.LastError();
			return false;
		}

		inline Verdict Probe(ID3D11Device* device, std::string& why)
		{
			if (!DriverLibraryPresent())
			{
				why = "nvofapi64.dll not found";
				return Classify(false, false);
			}
			return Classify(true, EngineOpens(device, why));
		}

		// Where the exit's words go: `fail` must not return normally in a real test (Assert::Fail); `skip` writes the searchable
		// SKIP-NO-HARDWARE marker. A test of the exit itself passes recorders.
		struct Reporter
		{
			void (*fail)(const std::string& text);
			void (*skip)(const char* test, const std::string& reason);
		};
		inline void AssertFail(const std::string& text) { Assert::Fail(std::wstring(text.begin(), text.end()).c_str()); }
		inline void LogSkip(const char* test, const std::string& reason)
		{
			Logger::WriteMessage((std::string(HardwarePrerequisites::KindMarker(HardwarePrerequisites::Kind::Gpu)) + " " + test + ": " +
				reason + "\n").c_str());
		}
		inline Reporter TestReporter() { return Reporter{ &AssertFail, &LogSkip }; }

		// The one exit of a hardware test whose hardware or producer failed. Missing hardware: a skip with the searchable marker, or a
		// FAILURE when the hardware is required (HardwareRequired). The library present and the engine opening: always a failure with
		// the producer's error (a producer regression, not missing hardware). Returns what it did.
		inline Outcome SkipOrFail(const char* test, Verdict verdict, const std::string& why, const std::string& producerError,
			const Reporter& report)
		{
			const Outcome outcome = ExitFor(verdict, HardwareRequired());
			if (outcome == Outcome::FailedProducerRegression)
				report.fail(std::string(test) + ": producer error with nvofapi64.dll present and the optical flow engine opening on this "
					"device (a producer regression, not missing hardware): " + producerError);
			else if (outcome == Outcome::FailedHardwareRequired)
				report.fail(std::string(test) + ": the optical flow hardware is missing (" + why + ") on a machine that must have it "
					"(VP_TEST_REQUIRE_HARDWARE / VP_TEST_REQUIRE_GPU / VP_TEST_REQUIRE_ALL = 1): " + producerError);
			else
				report.skip(test, "the optical flow engine is not available (" + why + "): " + producerError);
			return outcome;
		}
		inline Outcome SkipOrFail(const char* test, ID3D11Device* device, const std::string& producerError)
		{
			std::string why;
			const Verdict verdict = Probe(device, why);
			return SkipOrFail(test, verdict, why, producerError, TestReporter());
		}
		// No NVIDIA adapter at all: the same fail-closed rule (the library and the engine cannot be there without it).
		inline bool RequireNvidiaOrSkip(const char* test, bool found)
		{
			if (found)
				return true;
			SkipOrFail(test, Verdict::SkipNoDriverLibrary, "no NVIDIA adapter", "no NVIDIA adapter", TestReporter());
			return false;
		}
	}

	// F-36: Renamed from NvofOneEngineGuardTests / SessionTableCountsPerGpuAndFlagsASecondEngine (0 Cpu exemptions).
	TEST_CLASS(OneEngineGuardTests)
	{
	public:
		TEST_METHOD(SessionTableCountsPerAdapterAndFlagsASecondEngine)
		{
			using NvOpticalFlow::Sessions;
			using NvOpticalFlow::SessionKind;
			Sessions::ResetForTest();
			Assert::AreEqual(0, Sessions::Open(SessionKind::Engine, 0));
			Assert::IsTrue(Sessions::AdapterKey(nullptr) == Sessions::kUnknownAdapterKey, L"an unknown adapter has its own key, never 0 (all GPUs)");
			Sessions::Opened(SessionKind::Engine, 11);
			Sessions::Opened(SessionKind::Engine, 22);   // another GPU: not a second engine
			Assert::AreEqual(1, Sessions::Open(SessionKind::Engine, 11));
			Assert::AreEqual(2, Sessions::Open(SessionKind::Engine, 0), L"all GPUs");
			Assert::AreEqual<unsigned long long>(0, Sessions::Violations(), L"one engine per GPU is the rule");
			Sessions::Opened(SessionKind::Hinted, 11);   // the long-pair session is counted apart, never a violation
			Assert::AreEqual<unsigned long long>(0, Sessions::Violations());
			Assert::AreEqual(1, Sessions::Open(SessionKind::Hinted, 11));
			Assert::AreEqual(1, Sessions::MostOpenOnOneGpu(SessionKind::Engine), L"not above one yet");
			Sessions::Opened(SessionKind::Engine, 11);   // a second Engine on GPU 11
			Assert::AreEqual<unsigned long long>(1, Sessions::Violations());
			Assert::AreEqual(2, Sessions::MostOpenOnOneGpu(SessionKind::Engine), L"above one: the guard's fallback entry engages");
			Sessions::Opened(SessionKind::Engine, Sessions::kUnknownAdapterKey);   // an unknown GPU counts as a GPU of its own
			Assert::AreEqual<unsigned long long>(1, Sessions::Violations());
			Sessions::Closed(SessionKind::Engine, Sessions::kUnknownAdapterKey);
			Assert::AreEqual(2, Sessions::Peak(SessionKind::Engine, 11));
			Sessions::Closed(SessionKind::Engine, 11);
			Sessions::Closed(SessionKind::Engine, 11);
			Sessions::Closed(SessionKind::Engine, 11);   // closing more than were opened never goes below zero
			Assert::AreEqual(0, Sessions::Open(SessionKind::Engine, 11));
			Assert::AreEqual(1, Sessions::Open(SessionKind::Engine, 22));
			Assert::AreEqual(2, Sessions::Peak(SessionKind::Engine, 11), L"the peak stays");
			Sessions::ResetForTest();
			Assert::AreEqual<unsigned long long>(0, Sessions::Violations());
		}

		// LS-MO-VEC 7 (MOA-10 + R4): the exit rule of the hardware tests, pinned on the CPU. A producer error with the driver library
		// present and the engine opening FAILS; a missing library or an engine that does not open skips only where the hardware is not
		// required, and FAILS under VP_TEST_REQUIRE_HARDWARE (or _GPU / _ALL).
		// Old behaviour that fails it: the tests skipped on ANY producer error (OldRuleSkips), and their missing-hardware exit
		// (RequireOrSkip(Kind::Gpu)) skipped under VP_TEST_REQUIRE_HARDWARE=1 alone (OldExitFailsUnder(true, false) == false).
		// Negative control: the genuine hardware absences still skip where nothing requires the hardware.
		TEST_METHOD(AProducerErrorFailsUnlessTheDriverLibraryOrTheEngineIsMissing)
		{
			using NvofProducerFailure::Classify;
			using NvofProducerFailure::ExitFor;
			using NvofProducerFailure::Outcome;
			using NvofProducerFailure::Verdict;
			Assert::IsTrue(Classify(true, true) == Verdict::Fail, L"MOA-10: library present, engine opens: a producer error fails");
			Assert::IsTrue(NvofProducerFailure::OldRuleSkips(true, true), L"the old rule skipped that same case (the defect)");
			Assert::IsTrue(Classify(false, false) == Verdict::SkipNoDriverLibrary, L"control: no nvofapi64.dll is a hardware absence");
			Assert::IsTrue(Classify(false, true) == Verdict::SkipNoDriverLibrary, L"control: no library is decisive");
			Assert::IsTrue(Classify(true, false) == Verdict::SkipNoEngine, L"control: an engine that does not open is a hardware absence");
			for (const bool required : { false, true })
			{
				Assert::IsTrue(ExitFor(Verdict::Fail, required) == Outcome::FailedProducerRegression, L"a regression fails, required or not");
				for (const Verdict absent : { Verdict::SkipNoDriverLibrary, Verdict::SkipNoEngine })
					Assert::IsTrue(ExitFor(absent, required) == (required ? Outcome::FailedHardwareRequired : Outcome::Skipped),
						required ? L"R4: missing hardware FAILS where the hardware is required" : L"control: missing hardware skips otherwise");
			}
			Assert::IsFalse(NvofProducerFailure::OldExitFailsUnder(true, false),
				L"the old exit skipped under VP_TEST_REQUIRE_HARDWARE=1 alone (the R4 defect)");
		}

		// LS-MO-VEC 7 (MOA-10 + R4), end to end on the hardware, through the REAL exit: a producer start failure INJECTED through the
		// vector engine's own seam (FailProducerStartsForTesting: PlanProducer fails the start with that reason) is handed to
		// NvofProducerFailure::SkipOrFail exactly as WarmEngineThroughThePlanHasAValidPairOnTheFirstTransientFrame hands its start error,
		// with recording reporters in place of Assert::Fail / the skip log. On an NVIDIA machine whose library is present and whose
		// engine opens the exit FAILS with the injected error in its words; it never records a skip. Where the hardware is missing the
		// exit's own skip / required-failure is forwarded to the real reporters (VP_TEST_REQUIRE_HARDWARE=1 then fails this test).
		// Old behaviour that fails it: the old exit was RequireOrSkip(Kind::Gpu, false, ...) for this exact situation: a SKIP.
		BEGIN_TEST_METHOD_ATTRIBUTE(AnInjectedProducerStartFailureIsJudgedAFailureNotASkip)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AnInjectedProducerStartFailureIsJudgedAFailureNotASkip)
		{
			const char* const test = "AnInjectedProducerStartFailureIsJudgedAFailureNotASkip";
			CComPtr<IDXGIFactory1> factory;
			CComPtr<IDXGIAdapter1> nvidia;
			if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
				for (UINT i = 0;; ++i)
				{
					CComPtr<IDXGIAdapter1> adapter;
					if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
					DXGI_ADAPTER_DESC1 desc{};
					adapter->GetDesc1(&desc);
					if (desc.VendorId == 0x10DE) nvidia = adapter;
				}
			if (!NvofProducerFailure::RequireNvidiaOrSkip(test, nvidia != nullptr))
				return;
			CComPtr<ID3D11Device> device;
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nvidia, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
				nullptr, nullptr)));

			const std::string injected = "injected producer start failure (LS-MO-VEC MOA-10)";
			VpMotion::VectorEngine engine;
			engine.FailProducerStartsForTesting(injected);
			std::atomic<bool> lowLatency{ false };
			std::atomic<size_t> queued{ 8 };
			VpMotion::VectorEngine::ProducerInputs pin;
			pin.lowLatency = &lowLatency;
			pin.queuedFutureFrames = &queued;
			pin.opticalFlow = true;
			pin.motionAheadFrames = 4;
			pin.generalRateFixes = true;
			pin.sourceHz = 24.0;
			pin.dejudderPresent = true;
			pin.dejudderCanEngage = true;
			engine.PlanProducer(pin);
			Assert::IsTrue(engine.LoopProducer() == nullptr, L"plausibility: the injected failure left no producer");
			Assert::AreEqual(injected, engine.motionProducerStartError, L"plausibility: the start error is the injected one");

			// The real exit, with recorders (static: the reporter takes plain function pointers).
			static std::vector<std::string> failures;
			static std::vector<std::string> skips;
			failures.clear();
			skips.clear();
			const NvofProducerFailure::Reporter recorder{
				[](const std::string& text) { failures.push_back(text); },
				[](const char*, const std::string& reason) { skips.push_back(reason); } };
			std::string why;
			const NvofProducerFailure::Verdict verdict = NvofProducerFailure::Probe(device, why);
			const NvofProducerFailure::Outcome outcome =
				NvofProducerFailure::SkipOrFail(test, verdict, why, "the producer did not start: " + engine.motionProducerStartError, recorder);
			if (verdict != NvofProducerFailure::Verdict::Fail)
			{
				// The hardware is missing: forward the exit's own decision (a skip, or a failure where the hardware is required).
				NvofProducerFailure::SkipOrFail(test, verdict, why, "probing for the injected-failure test", NvofProducerFailure::TestReporter());
				return;
			}
			Assert::IsTrue(outcome == NvofProducerFailure::Outcome::FailedProducerRegression,
				L"MOA-10: with the library present and the engine opening, the exit judges the injected producer error a failure");
			Assert::AreEqual(size_t(1), failures.size(), L"MOA-10: the exit reported exactly one failure");
			Assert::IsTrue(skips.empty(), L"MOA-10: and no skip");
			Assert::IsTrue(failures[0].find(injected) != std::string::npos, L"the failure names the injected producer error");
			Assert::IsTrue(failures[0].find("producer regression") != std::string::npos, L"and says it is a regression, not missing hardware");
		}

		// SK-MV guard 3 for the long pair: an ACTIVE optical-flow user that declared nothing is flagged by the governor's population guard
		// (skeleton_vram_users), and a declared one (what the producer and the long-pair service do, RingBytes) is not.
		TEST_METHOD(AnActiveOpticalFlowUserWithoutADeclarationIsFlaggedAndADeclaredOneIsNot)
		{
			VpSkeleton::VramUsers& users = VpSkeleton::VramUsers::Instance();
			users.ResetForTesting();
			int owner = 0;
			users.MarkActive(&owner, VpSkeleton::kUserLongPair, true);
			VpSkeleton::VramUsers::Snapshot s = users.Take();
			Assert::AreEqual(size_t(1), s.unpopulated.size(), L"active and undeclared: flagged");
			Assert::IsTrue(s.unpopulated[0] == VpSkeleton::kUserLongPair);
			const uint64_t bytes = NvOpticalFlow::RingBytes(960, 540, false, true);   // the long pair's ring: input, flow, cost x2 and the hint
			Assert::IsTrue(bytes > 960u * 540u * 2u, L"the ring is more than the two inputs");
			users.DeclareSheddable(&owner, VpSkeleton::kUserLongPair, bytes, VpSkeleton::Tier::T2);
			s = users.Take();
			Assert::IsTrue(s.unpopulated.empty(), L"declared: not flagged");
			Assert::AreEqual(size_t(1), s.heldById.size());
			Assert::AreEqual<uint64_t>(bytes, s.heldById[0].second);
			// Its own user at T2 with a shed level: NOT the producer's protected, fixed T0 user.
			Assert::IsTrue(s.users[0].tier == VpSkeleton::Tier::T2 && s.users[0].levels.size() == 2 && s.users[0].levels[1] == 0);
			users.Withdraw(&owner, VpSkeleton::kUserLongPair);
			users.MarkActive(&owner, VpSkeleton::kUserLongPair, false);
			Assert::IsTrue(users.Take().unpopulated.empty());
			users.ResetForTesting();
		}

		// SK-MV warm engine (owner MUST KEEP 3): the engine behind the de-judder's standing demand is a PROTECTED tier. The producer declares
		// its rings as a fixed T0 user (VramUsers::DeclareFixed: one level, counted, never stepped down), so when the governor sheds it takes
		// the lower tiers first (T2, then T1) and never this user; when even that is not enough the plan says so in its own words.
		TEST_METHOD(TheStandingEngineDemandIsNeverShedBeforeLowerTiersAndShortfallIsVisible)
		{
			using namespace VpSkeleton;
			VramUsers& registry = VramUsers::Instance();
			registry.ResetForTesting();
			int owner = 0;
			// Size everything from the real budget so the numbers do not depend on the headroom constants.
			GovernorInput probe;
			probe.card.vramBudgetBytes = 1000ull << 20;
			const uint64_t budget = PlanVram(probe).budgetBytes;
			Assert::IsTrue(budget > 0);
			registry.DeclareFixed(&owner, kUserNvofProducer, budget / 4);   // what the producer's EnsureSize declares
			auto user = [](uint16_t id, const char* name, Tier tier, std::vector<uint64_t> levels) {
				VramUser u;
				u.id = id;
				u.name = name;
				u.tier = tier;
				u.levels = std::move(levels);
				u.levelText.assign(u.levels.size(), nullptr);
				return u;
			};
			GovernorInput in = probe;
			in.users = registry.Take().users;   // the engine's declared ring
			Assert::AreEqual(size_t(1), in.users.size());
			Assert::IsTrue(in.users[0].tier == Tier::T0 && in.users[0].levels.size() == 1, L"fixed T0: one level, never stepped down");
			in.users.push_back(user(kUserLibplacebo, "libplacebo", Tier::T0, { budget / 4 }));
			in.users.push_back(user(kUserEnhancers, "enhancers", Tier::T1, { budget / 2, budget / 4, 0 }));
			in.users.push_back(user(kUserInterpolator, "interpolator", Tier::T2, { budget / 2, 0 }));
			in.users.push_back(user(kUserLongPair, "long pair", Tier::T2, { budget / 8, 0 }));   // the long pair: sheddable, never the engine's
			GovernorPlan plan = PlanVram(in);
			Assert::IsTrue(plan.fits);
			const UserGrant* engine = plan.Find(kUserNvofProducer);
			Assert::IsNotNull(engine);
			Assert::IsTrue(!engine->reduced && !engine->shed && engine->level == 0, L"the engine's ring is untouched");
			Assert::IsTrue(plan.Find(kUserInterpolator)->shed, L"the lower tier went first");
			Assert::IsTrue(plan.Find(kUserLongPair)->shed || plan.Find(kUserLongPair)->level == 0, L"the long pair is shed-first material, not protected");
			// Not enough even with every lower tier at its minimum: the engine still keeps its ring and the shortfall is said, never silent.
			in.card.vramBudgetBytes = (budget / 4) * 2 / 2;   // less than the two fixed T0 users together
			plan = PlanVram(in);
			Assert::IsFalse(plan.fits);
			Assert::IsTrue(!plan.lines.empty() && plan.lines.back().find("over budget") != std::string::npos, L"the shortfall is a status line");
			engine = plan.Find(kUserNvofProducer);
			Assert::IsTrue(engine->level == 0 && !engine->shed, L"still not shed: the standing demand is the last to go (never)");
			for (uint16_t id : { kUserEnhancers, kUserInterpolator })
				Assert::IsTrue(plan.Find(id)->level + 1 == (id == kUserEnhancers ? 3u : 2u), L"every lower tier is at its minimum first");
			registry.ResetForTesting();
		}

		// SK-MV warm engine, REAL WIRING (owner MUST KEEP 2): VectorEngine::PlanProducer sets the standing demand and starts the producer, the
		// look-ahead walk's hand-off (emulated here by the same Submit calls at motionAheadDepth) feeds it while the de-judder is idle, and at
		// the transient the first estimate's pair is in the P2 slot and valid for the epoch (MotionValidity::PairValid). Hardware only.
		BEGIN_TEST_METHOD_ATTRIBUTE(WarmEngineThroughThePlanHasAValidPairOnTheFirstTransientFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WarmEngineThroughThePlanHasAValidPairOnTheFirstTransientFrame)
		{
			CComPtr<IDXGIFactory1> factory;
			CComPtr<IDXGIAdapter1> nvidia;
			if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
				for (UINT i = 0;; ++i)
				{
					CComPtr<IDXGIAdapter1> adapter;
					if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
					DXGI_ADAPTER_DESC1 desc{};
					adapter->GetDesc1(&desc);
					if (desc.VendorId == 0x10DE) nvidia = adapter;
				}
			// R4: the adapter check fails closed when the hardware is required.
			if (!NvofProducerFailure::RequireNvidiaOrSkip("WarmEngineThroughThePlanHasAValidPairOnTheFirstTransientFrame", nvidia != nullptr))
				return;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu plgpu = fixture.Gpu();
			CComPtr<ID3D11Device> device;
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nvidia, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)));
			pl_d3d11 d3dFixture = pl_d3d11_get(plgpu);
			Assert::IsTrue(d3dFixture && d3dFixture->device &&
				NvOpticalFlow::Sessions::AdapterKey(d3dFixture->device) == NvOpticalFlow::Sessions::AdapterKey(device),
				L"the libplacebo fixture device is not on the NVIDIA adapter (VP_TEST_GPU=hardware, VP_TEST_ADAPTER=NVIDIA)");

			const int W = 1280, H = 720, dx = 6, dy = 2, BW = W + 64, BH = H + 64;
			std::vector<uint8_t> base(static_cast<size_t>(BW) * BH);
			uint32_t seed = 99u;
			for (uint8_t& v : base) { seed = seed * 1664525u + 1013904223u; v = static_cast<uint8_t>(seed >> 24); }
			auto source = [&](uint64_t index) {
				auto buffer = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(W) * H * 3 / 2, static_cast<uint16_t>(512 << 6));
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						int sx = x - static_cast<int>(index) * dx + 32, sy = y - static_cast<int>(index) * dy + 32;
						sx = sx < 0 ? 0 : sx >= BW ? BW - 1 : sx;
						sy = sy < 0 ? 0 : sy >= BH ? BH - 1 : sy;
						(*buffer)[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((64 + base[static_cast<size_t>(sy) * BW + sx] * 3) << 6);
					}
				AnalysisLumaSource s;
				s.data = reinterpret_cast<const uint8_t*>(buffer->data());
				s.dataBytes = buffer->size() * 2;
				s.width = W;
				s.height = H;
				s.rowBytes = static_cast<size_t>(W) * 2;
				s.chromaRowBytes = static_cast<size_t>(W) * 2;
				s.format = AnalysisLumaFormat::P010;
				s.backingOwner = buffer;
				return s;
			};

			VpMotion::VectorEngine engine;
			std::atomic<bool> lowLatency{ false };
			std::atomic<size_t> queued{ 8 };
			VpMotion::VectorEngine::ProducerInputs pin;
			pin.lowLatency = &lowLatency;
			pin.queuedFutureFrames = &queued;
			pin.opticalFlow = true;
			pin.motionAheadFrames = 4;
			pin.generalRateFixes = true;
			pin.sourceHz = 24.0;
			pin.gpu = plgpu;
			pin.dejudderPresent = true;
			pin.dejudderCanEngage = true;   // the standing reasons (UnknownRates ...): the host's hook line
			const uint64_t transient = 40;
			uint64_t submitted = 0;
			bool pairBeforeThePlan = false, valid = false;
			for (uint64_t n = 1; n <= transient; ++n)
			{
				if (n == transient)
				{
					const uint64_t epoch = engine.motionValidity.Epoch();
					pairBeforeThePlan = static_cast<bool>(engine.P2().Find(transient, transient + 1));
					valid = engine.motionValidity.PairValid(transient, transient + 1, epoch, epoch);
				}
				pin.dejudderEstimating = n >= transient;   // the de-judder is idle until the transient
				engine.PlanProducer(pin);
				const std::shared_ptr<MotionAhead::Producer> producer = engine.LoopProducer();
				if (!producer)
				{
					// MOA-10: a skip only for missing hardware; any other start error fails.
					NvofProducerFailure::SkipOrFail("WarmEngineThroughThePlanHasAValidPairOnTheFirstTransientFrame", device,
						"the producer did not start: " + engine.motionProducerStartError);
					return;
				}
				const int depth = engine.motionAheadDepth.load(std::memory_order_acquire);
				while (depth > 0 && submitted < n + static_cast<uint64_t>(depth))
				{
					++submitted;
					producer->Submit(submitted, engine.motionValidity.StreamGeneration(), source(submitted));
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(42));   // one 24p period: the producer's pair (about 10 ms) is done well within it
			}
			Assert::IsTrue(pairBeforeThePlan, L"the idle but standing de-judder found the pair of its first transient estimate already made");
			Assert::IsTrue(valid, L"and it is valid for the epoch (MotionValidity::PairValid)");
			Assert::IsFalse(engine.motionStandingLine.empty(), L"the standing cost is a status line");
			Logger::WriteMessage((engine.motionStandingLine + "\n").c_str());
		}

		// SK-MV: when "no pair ahead" becomes visible: not a bare frame count, and a partial miss ratio shows too.
		TEST_METHOD(NoPairTrackerThresholdFollowsTheDepthAndShowsPartialMisses)
		{
			using VpMotion::NoPairTracker;
			Assert::AreEqual(8u, NoPairTracker::Threshold(0), L"the floor");
			Assert::AreEqual(8u, NoPairTracker::Threshold(2), L"24p depth 2 + margin 4 is under the floor");
			Assert::AreEqual(8u, NoPairTracker::Threshold(4), L"60p depth 4 + margin 4");
			Assert::AreEqual(20u, NoPairTracker::Threshold(16), L"240p depth 16: a refill takes that long");
			NoPairTracker t;
			for (int i = 0; i < 7; ++i) t.Note(true, 4);
			Assert::IsFalse(t.Sustained(4), L"7 in a row is below the threshold");
			t.Note(true, 4);
			Assert::IsTrue(t.Sustained(4), L"8 in a row");
			Assert::IsTrue(t.Describe(4).find("in a row") != std::string::npos);
			t.Note(false, 4);
			Assert::IsFalse(t.Sustained(4), L"a pair resets the run");
			// 7 misses in 8 (a run counter that keeps resetting): the window ratio shows it.
			NoPairTracker r;
			for (int i = 0; i < 32; ++i) r.Note(i % 8 != 7, 4);
			Assert::IsTrue(r.run < NoPairTracker::Threshold(4), L"the run never reaches the threshold");
			Assert::IsTrue(r.Sustained(4), L"but 28 of 32 estimates missed");
			Assert::IsTrue(r.Describe(4).find("28 of the last 32") != std::string::npos, r.Describe(4).empty() ? L"empty" : L"text");
			for (int i = 0; i < 32; ++i) r.Note(false, 4);
			Assert::IsFalse(r.Sustained(4), L"a clean window releases it");
		}

		// Camfix R1: the temporal-hint switch defaults OFF (owner 2026-11-12 04:52, doc 91 A/H, register 115 #40) unless the diagnostic
		// environment variable says exactly 1, and a set is read back; a producer that has run no pair has run none hinted.
		TEST_METHOD(TemporalHintsSwitchDefaultsOffAndIsSettable)
		{
			char value[8] = {};
			const DWORD n = GetEnvironmentVariableA("VP_NVOF_TEMPORAL_HINTS", value, static_cast<DWORD>(sizeof(value)));
			const bool envOn = n == 1 && value[0] == '1';
			using HC = MotionAhead::Producer::HintConsumer;
			MotionAhead::Producer producer;
			Assert::AreEqual(envOn, producer.TemporalHints(HC::Camera), L"camera class: default off (on only with VP_NVOF_TEMPORAL_HINTS=1)");
			Assert::IsTrue(producer.TemporalHints(HC::Other), L"everyday setting: default ON (governs the shared stream while the camera fit is inactive)");
			producer.SetTemporalHints(HC::Camera, true);
			Assert::IsTrue(producer.TemporalHints(HC::Camera));
			producer.SetTemporalHints(HC::Camera, false);
			Assert::IsFalse(producer.TemporalHints(HC::Camera));
			Assert::IsTrue(producer.TemporalHints(HC::Other), L"the camera setting does not touch the others");
			Assert::AreEqual(0ull, producer.GetStats().hintedPairs, L"no pair, none hinted");
		}

		// Owner decision P-NVOF-SPLIT 2026-12-05: every RunPair call site names its stream, and one decision (HintsApply(stream, chain))
		// governs the scheduled and on-demand paths alike. Shared (de-judder, interpolation, statistics) follows the everyday setting;
		// Camera (the camera fit's own session) follows the camera setting. A broken chain never hints on either stream.
		// Fails on the base: HintsApply took no stream and resolved the shared stream to the Camera setting while the camera consumed,
		// so the Shared assertions below (true while the camera consumes with the camera setting off) were false there.
		// Negative control: the everyday setting off turns Shared off on both paths, and the camera opt-in turns Camera on.
		TEST_METHOD(ScheduledAndOnDemandPathsAgreeOnTheHintsState)
		{
			using HC = MotionAhead::Producer::HintConsumer;
			using PS = MotionAhead::Producer::PairStream;
			MotionAhead::Producer producer;
			producer.SetCameraConsumes(true);
			producer.SetTemporalHints(HC::Camera, false);
			producer.SetTemporalHints(HC::Other, true);
			Assert::IsTrue(producer.HintsApply(PS::Shared, true), L"camera active, everyday ON: the shared stream stays hinted");
			Assert::IsFalse(producer.HintsApply(PS::Shared, false), L"shared stream, broken chain: not hinted");
			Assert::IsFalse(producer.HintsApply(PS::Camera, true), L"camera stream, camera setting off: unhinted");
			Assert::IsFalse(producer.HintsApply(PS::Camera, false));
			producer.SetTemporalHints(HC::Camera, true);
			Assert::IsTrue(producer.HintsApply(PS::Camera, true), L"camera opt-in on + continuous camera chain: hinted");
			Assert::IsFalse(producer.HintsApply(PS::Camera, false), L"camera opt-in on + broken camera chain: not hinted");
			producer.SetCameraConsumes(false);
			producer.SetTemporalHints(HC::Other, false);
			Assert::IsFalse(producer.HintsApply(PS::Shared, true), L"everyday off: not hinted (scheduled and on-demand)");
			Assert::IsFalse(producer.HintsApply(PS::Shared, false), L"everyday off + broken chain: not hinted");
		}

		// N-14 pin UPDATED to the owner decision P-NVOF-SPLIT 2026-12-05 (supersedes the OD-15 interim ruling, register 115 #40 / MOA-5 /
		// S02 N-14 "one shared stream, the camera setting governs all consumers"). The camera fit's pairs come from their OWN unhinted
		// stream; the shared stream (de-judder etc.) follows the everyday setting whether or not the camera consumes, and the two settings
		// never govern each other's stream.
		// Fails on the base: with SetCameraConsumes(true) and the camera setting off, the base resolved the shared stream to the Camera
		// setting (HintsApply(true) == false, the R1 slow-pan bias +0.036 -> +0.464 px for the de-judder); here Shared must be true.
		TEST_METHOD(HintsResolvePerStreamThroughHintsApply)
		{
			using HC = MotionAhead::Producer::HintConsumer;
			using PS = MotionAhead::Producer::PairStream;
			MotionAhead::Producer producer;
			producer.SetTemporalHints(HC::Camera, false);   // independent of the environment opt-in
			producer.SetCameraConsumes(false);
			Assert::IsTrue(producer.HintsApply(PS::Shared, true), L"camera inactive: shared hints ON by default on a continuous chain");
			Assert::IsFalse(producer.HintsApply(PS::Shared, false), L"a broken chain never hints");
			producer.SetCameraConsumes(true);
			Assert::IsTrue(producer.HintsApply(PS::Shared, true), L"camera active: the shared stream is NOT governed by the camera setting");
			Assert::IsFalse(producer.HintsApply(PS::Camera, true), L"camera active: its own stream is unhinted (camera default OFF)");
			producer.SetTemporalHints(HC::Camera, true);
			Assert::IsTrue(producer.HintsApply(PS::Camera, true), L"camera diagnostic opt-in: the camera stream is hinted");
			Assert::IsTrue(producer.HintsApply(PS::Shared, true), L"and the shared stream is unchanged");
			producer.SetTemporalHints(HC::Other, false);
			Assert::IsFalse(producer.HintsApply(PS::Shared, true), L"everyday off: the shared stream is unhinted even while the camera consumes");
			Assert::IsTrue(producer.HintsApply(PS::Camera, true), L"the camera stream does not follow the everyday setting");
			producer.SetCameraConsumes(false);
			Assert::IsFalse(producer.HintsApply(PS::Shared, true), L"everyday off, camera inactive: not hinted");
			Assert::IsTrue(producer.TemporalHints(HC::Camera), L"the classes are independent");
		}

		// Red A (CPU), owner decision P-NVOF-SPLIT 2026-12-05: camera pairs are requested UNHINTED with the defaults. The camera setting
		// defaults OFF unless VP_NVOF_TEMPORAL_HINTS=1 (the camera diagnostic opt-in), so with the environment opt-in set the default
		// assertion follows it (as TemporalHintsSwitchDefaultsOffAndIsSettable does); the explicit-off assertion always runs.
		// Fails on the base: there was no camera stream; the shared stream was the camera's, so nothing separated the camera pairs' state
		// from the de-judder's (HintsApply(PairStream::Camera, ...) did not exist and the one-arg HintsApply followed CameraConsumes).
		// Negative control: SetTemporalHints(Camera, true) -> the camera stream is hinted on a continuous chain.
		TEST_METHOD(CameraPairsAreRequestedUnhintedByDefault)
		{
			char value[8] = {};
			const DWORD n = GetEnvironmentVariableA("VP_NVOF_TEMPORAL_HINTS", value, static_cast<DWORD>(sizeof(value)));
			const bool envOn = n == 1 && value[0] == '1';
			using HC = MotionAhead::Producer::HintConsumer;
			using PS = MotionAhead::Producer::PairStream;
			MotionAhead::Producer producer;
			producer.SetCameraConsumes(true);
			Assert::AreEqual(envOn, producer.HintsApply(PS::Camera, true), L"defaults: camera pairs unhinted (hinted only with VP_NVOF_TEMPORAL_HINTS=1)");
			producer.SetTemporalHints(HC::Camera, false);
			Assert::IsFalse(producer.HintsApply(PS::Camera, true), L"camera setting off: camera pairs unhinted on a continuous chain");
			producer.SetTemporalHints(HC::Camera, true);
			Assert::IsTrue(producer.HintsApply(PS::Camera, true), L"negative control: the camera opt-in hints the camera stream");
			producer.SetTemporalHintsForTest(false);
			Assert::IsFalse(producer.HintsApply(PS::Camera, true), L"the test seam's hints-off reaches the camera stream too");
			Assert::IsFalse(producer.HintsApply(PS::Shared, true), L"and the shared stream");
			Assert::AreEqual(0ull, producer.GetStats().cameraPairs, L"no pair run: no camera pair");
			Assert::AreEqual(0ull, producer.GetStats().cameraHintedPairs, L"no pair run: none hinted");
		}

		// Red B (CPU), owner decision P-NVOF-SPLIT 2026-12-05: the de-judder's (shared) pairs stay hinted while the camera consumes.
		// HintsInForce() is the SHARED stream's state; HintsShown().inForce reports the same; neither depends on CameraConsumes().
		// Fails on the base: HintsInForce() was TemporalHints(CameraConsumes() ? Camera : Other), false here with the camera consuming and
		// the camera setting off, and HintsShown().inForce with it.
		// Negative control: the everyday setting off makes the shared stream (and only the everyday setting does) unhinted.
		TEST_METHOD(SharedPairsStayHintedWhileTheCameraConsumes)
		{
			using HC = MotionAhead::Producer::HintConsumer;
			using PS = MotionAhead::Producer::PairStream;
			MotionAhead::Producer producer;
			producer.SetTemporalHints(HC::Camera, false);   // the default, independent of the environment opt-in
			for (int consumes = 0; consumes <= 1; ++consumes)
			{
				producer.SetCameraConsumes(consumes != 0);
				Assert::IsTrue(producer.HintsInForce(), consumes ? L"camera consuming: shared hints still in force" : L"camera idle: in force");
				Assert::IsTrue(producer.HintsApply(PS::Shared, true), L"the de-judder's pairs are hinted");
				const MotionAhead::Producer::HintsState s = producer.HintsShown();
				Assert::IsTrue(s.inForce == producer.HintsInForce() && s.inForce == producer.HintsApply(PS::Shared, true),
					L"shown == in force == the shared stream's decision");
				Assert::IsTrue(s.cameraActive == (consumes != 0), L"the shown state still names whether the camera fit is active");
			}
			producer.SetTemporalHints(HC::Camera, true);   // the camera opt-in does not change the shared stream either
			Assert::IsTrue(producer.HintsInForce() && producer.HintsApply(PS::Shared, true));
			producer.SetTemporalHints(HC::Other, false);   // negative control: the everyday setting governs the shared stream
			Assert::IsFalse(producer.HintsInForce(), L"everyday off: shared hints not in force");
			Assert::IsFalse(producer.HintsApply(PS::Shared, true));
			Assert::IsFalse(producer.HintsShown().inForce);
		}

		// Item 7 of the P-NVOF-SPLIT spec: the Ctrl+I "nvof temporal hints" entry (args: cameraActive, inForce = the SHARED stream's
		// state, cameraOn, otherOn) states the shared stream's hints from the everyday setting and the camera stream apart. Released only
		// in today's everyday state (camera fit inactive, both settings at their defaults).
		// Fails on the base: with the camera fit active the base text said the camera setting governs the whole shared pair stream
		// ("whole shared pair stream ... its setting governs every pair"), which the owner decision reverses.
		// Negative control: the everyday setting off is shown as OFF, and the shown shared state follows inForce (text differs).
		TEST_METHOD(HintsFallbackEntryStatesEachStream)
		{
			Assert::IsFalse(FallbackCatalog::NvofTemporalHints(false, true, false, true).engaged, L"everyday defaults: released");
			const FallbackCatalog::Decision active = FallbackCatalog::NvofTemporalHints(true, true, false, true);
			// Kept from the base (reviewer R7 tamper table): camera fit active is never silent. Under the split the camera stream runs
			// unhinted on its own session while the shared stream stays hinted: a non-everyday state, so the entry is engaged.
			Assert::IsTrue(active.engaged, L"camera active: never silent");
			Assert::IsTrue(active.reason.find("whole shared pair stream") == std::string::npos &&
				active.reason.find("governs every pair") == std::string::npos,
				L"camera fit active: the text no longer says the camera setting governs every pair (owner decision P-NVOF-SPLIT)");
			const FallbackCatalog::Decision activeSharedOff = FallbackCatalog::NvofTemporalHints(true, false, false, false);
			Assert::IsTrue(activeSharedOff.engaged, L"shared stream unhinted: never silent");
			Assert::IsTrue(activeSharedOff.reason.find("OFF") != std::string::npos, L"the shared stream's OFF state is stated");
			Assert::IsTrue(activeSharedOff.reason != active.reason, L"the text is built from the shared state, not a fixed string");
			const FallbackCatalog::Decision other = FallbackCatalog::NvofTemporalHints(false, false, false, false);
			Assert::IsTrue(other.engaged && other.reason.find("OFF") != std::string::npos, L"everyday off shown");
			// Restored base text pins (Lead 3 ruling R5), adapted only where the owner decision changed the wording: the shared stream
			// is no longer "the whole" stream for "all consumers" (the camera fit has its own), so "hints X for the whole shared pair
			// stream" becomes "hints X for the shared pair stream"; the state and settings words are unchanged.
			Assert::IsTrue(other.reason.find("hints OFF for the shared pair stream") != std::string::npos &&
				other.reason.find("camera fit inactive") != std::string::npos && other.reason.find("everyday off") != std::string::npos,
				L"everyday off shown (base pin, adapted)");
			const FallbackCatalog::Decision optInIdle = FallbackCatalog::NvofTemporalHints(false, true, true, true);
			Assert::IsTrue(optInIdle.engaged, L"a non-default camera setting is shown even while the camera fit is inactive");
			const FallbackCatalog::Decision optInActive = FallbackCatalog::NvofTemporalHints(true, true, true, true);
			Assert::IsTrue(optInActive.engaged, L"camera opt-in shown (kept from the base)");
			Assert::IsTrue(optInActive.reason.find("hints ON for the shared pair stream") != std::string::npos &&
				optInActive.reason.find("camera fit active") != std::string::npos &&
				optInActive.reason.find("camera fit ON") != std::string::npos && optInActive.reason.find("everyday ON") != std::string::npos,
				L"camera opt-in text (base pin, adapted)");
			Assert::IsTrue(optInActive.reason != active.reason, L"the camera stream's hinted (diagnostic) state differs from unhinted");

			// R7 F1: the base's camera-active positive pins (3120565ac^ HintsStateIsPerSharedStreamAndShownAsInForce), adapted only where
			// the owner decision changed what they state:
			//   base "hints OFF for the whole shared pair stream (all consumers)" -> the shared stream is now ON (everyday setting) and
			//   not "the whole" stream: "hints ON for the shared pair stream (de-judder, interpolation and every other consumer";
			//   base "camera fit active" -> kept verbatim;
			//   base "de-judder and interpolation included" (the consumers the camera setting governed) -> the same consumers, now named
			//   as the shared stream's: "de-judder, interpolation and every other consumer".
			Assert::IsTrue(active.reason.find("hints ON for the shared pair stream (de-judder, interpolation and every other consumer") !=
				std::string::npos, L"names the state in force for the shared stream's consumers (base pin, adapted)");
			Assert::IsTrue(active.reason.find("camera fit active") != std::string::npos, L"names why (base pin)");
			Assert::IsTrue(active.reason.find("unhinted") != std::string::npos, L"and the camera stream's own state");
			Assert::IsTrue(optInActive.reason.find("hinted by the diagnostic setting") != std::string::npos, L"the opt-in's camera state");

			// R7 F1: the entry built from HintsShown (as VectorEngine does) == the state HintsApply uses (base assert restored).
			using HC = MotionAhead::Producer::HintConsumer;
			using PS = MotionAhead::Producer::PairStream;
			MotionAhead::Producer producer;
			producer.SetTemporalHints(HC::Camera, false);   // the default, independent of the environment opt-in
			const auto entryOf = [](const MotionAhead::Producer::HintsState& s)
			{ return FallbackCatalog::NvofTemporalHints(s.cameraActive, s.inForce, s.cameraOn, s.otherOn); };
			producer.SetCameraConsumes(false);
			MotionAhead::Producer::HintsState s = producer.HintsShown();
			Assert::IsTrue(s.inForce == producer.HintsApply(PS::Shared, true), L"shown == in force (camera inactive)");
			Assert::IsFalse(entryOf(s).engaged, L"today's everyday state: no entry");
			producer.SetCameraConsumes(true);
			s = producer.HintsShown();
			Assert::IsTrue(s.inForce && s.inForce == producer.HintsApply(PS::Shared, true), L"shown == in force (camera active): shared ON");
			const FallbackCatalog::Decision shown = entryOf(s);
			Assert::IsTrue(shown.engaged, L"camera active: never silent (built from HintsShown)");
			Assert::IsTrue(shown.reason.find("hints ON for the shared pair stream") != std::string::npos &&
				shown.reason.find("camera fit active") != std::string::npos, L"the entry states the shown state");
			producer.SetTemporalHints(HC::Camera, true);   // the diagnostic opt-in while the camera is active
			s = producer.HintsShown();
			Assert::IsTrue(s.inForce == producer.HintsInForce() && s.cameraOn, L"shown == in force (opt-in)");
			Assert::IsTrue(entryOf(s).reason.find("hinted by the diagnostic setting") != std::string::npos);
			producer.SetTemporalHints(HC::Camera, false);
			producer.SetCameraConsumes(false);
			s = producer.HintsShown();
			Assert::IsTrue(s.inForce && !entryOf(s).engaged, L"camera off again: hints ON, no entry");
		}

		// Red D (CPU), owner decision P-NVOF-SPLIT 2026-12-05: the camera fit's own session is counted under SessionKind::Camera, apart
		// from Engine; Engine + Camera on one GPU is the design (no violation); a SECOND Camera session on one GPU is a violation counted by
		// the same Violations(); Camera sessions on two GPUs are not.
		// Fails on the base: there was no Camera kind, so the only way to count a second engine was SessionKind::Engine, which the base
		// counts as a violation for Engine + camera on one GPU (the negative control below shows that rule still holds for Engine).
		TEST_METHOD(SessionTableCountsCameraApartFromEngine)
		{
			using NvOpticalFlow::Sessions;
			using NvOpticalFlow::SessionKind;
			Sessions::ResetForTest();
			Sessions::Opened(SessionKind::Engine, 11);
			Sessions::Opened(SessionKind::Camera, 11);
			Assert::AreEqual<unsigned long long>(0, Sessions::Violations(), L"Engine + Camera on one GPU: the owner's design, not a violation");
			Assert::AreEqual(1, Sessions::Open(SessionKind::Engine, 11), L"the camera session is not counted as an Engine");
			Assert::AreEqual(1, Sessions::Open(SessionKind::Camera, 11));
			Assert::AreEqual(1, Sessions::MostOpenOnOneGpu(SessionKind::Engine));
			Sessions::Opened(SessionKind::Hinted, 11);   // the long pair stays apart too
			Assert::AreEqual<unsigned long long>(0, Sessions::Violations());
			Sessions::Opened(SessionKind::Camera, 22);   // another GPU's camera session: not a second one on GPU 11
			Assert::AreEqual<unsigned long long>(0, Sessions::Violations());
			Assert::AreEqual(2, Sessions::Open(SessionKind::Camera, 0), L"all GPUs");
			Sessions::Opened(SessionKind::Camera, 11);   // a SECOND camera session on GPU 11
			Assert::AreEqual<unsigned long long>(1, Sessions::Violations(), L"a second Camera session on one GPU is a violation");
			Assert::AreEqual(2, Sessions::MostOpenOnOneGpu(SessionKind::Camera));
			Assert::AreEqual(2, Sessions::Peak(SessionKind::Camera, 11));
			Sessions::Closed(SessionKind::Camera, 11);
			Sessions::Closed(SessionKind::Camera, 11);
			Sessions::Closed(SessionKind::Camera, 11);   // never below zero
			Assert::AreEqual(0, Sessions::Open(SessionKind::Camera, 11));
			Assert::AreEqual(1, Sessions::Open(SessionKind::Engine, 11), L"closing the camera session leaves the engine");
			Sessions::Opened(SessionKind::Engine, 11);   // negative control: a second Engine is still a violation
			Assert::AreEqual<unsigned long long>(2, Sessions::Violations());
			Sessions::ResetForTest();
			Assert::AreEqual<unsigned long long>(0, Sessions::Violations());
			Assert::AreEqual(0, Sessions::Peak(SessionKind::Camera, 0));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ExactlyOneEngineAcrossProducerDejudderAndLongPair)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ExactlyOneEngineAcrossProducerDejudderAndLongPair)
		{
			using NvOpticalFlow::Sessions;
			using NvOpticalFlow::SessionKind;
			CComPtr<IDXGIFactory1> factory;
			CComPtr<IDXGIAdapter1> nvidia;
			if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
				for (UINT i = 0;; ++i)
				{
					CComPtr<IDXGIAdapter1> adapter;
					if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
					DXGI_ADAPTER_DESC1 desc{};
					adapter->GetDesc1(&desc);
					if (desc.VendorId == 0x10DE) nvidia = adapter;
				}
			// R4: the adapter check fails closed when the hardware is required.
			if (!NvofProducerFailure::RequireNvidiaOrSkip("ExactlyOneEngineAcrossProducerDejudderAndLongPair", nvidia != nullptr))
				return;
			CComPtr<ID3D11Device> device;
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nvidia, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)));
			const uint64_t gpu = Sessions::AdapterKey(device);
			Assert::IsTrue(gpu != Sessions::kUnknownAdapterKey, L"the adapter key");
			Sessions::ResetForTest();
			VpSkeleton::VramUsers::Instance().ResetForTesting();

			// A textured pair (1920 x 1080 P010 for the producer; the same texture family for the matcher).
			const int W = 1920, H = 1080, dx = 8, dy = 4, BW = W + 64, BH = H + 64;
			std::vector<uint8_t> base(static_cast<size_t>(BW) * BH);
			uint32_t seed = 777u;
			for (uint8_t& v : base) { seed = seed * 1664525u + 1013904223u; v = static_cast<uint8_t>(seed >> 24); }
			auto clampi = [](int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; };
			auto lumaAt = [&](int index, int x, int y) {
				return base[static_cast<size_t>(clampi(y - index * dy + 32, 0, BH - 1)) * BW + clampi(x - index * dx + 32, 0, BW - 1)];
			};
			auto source = [&](int index) {
				auto buffer = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(W) * H * 3 / 2, static_cast<uint16_t>(512 << 6));
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
						(*buffer)[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((64 + lumaAt(index, x, y) * 3) << 6);
				AnalysisLumaSource s;
				s.data = reinterpret_cast<const uint8_t*>(buffer->data());
				s.dataBytes = buffer->size() * 2;
				s.width = W;
				s.height = H;
				s.rowBytes = static_cast<size_t>(W) * 2;
				s.chromaRowBytes = static_cast<size_t>(W) * 2;
				s.format = AnalysisLumaFormat::P010;
				s.backingOwner = buffer;
				return s;
			};

			MotionAhead::Producer producer;
			Assert::IsTrue(producer.Start(device, NvOpticalFlow::Preset::Slow), L"producer started");
			producer.Submit(1, 1, source(0));
			producer.Submit(2, 1, source(1));
			MotionAhead::FlowPtr flow;
			for (int k = 0; k < 600 && !flow; ++k)
			{
				flow = producer.Take(1, 2);
				if (!flow && !producer.Running()) break;
				if (!flow) std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			if (!flow)
			{
				// MOA-10: stop the producer first (its engine would make the probe a second session), then skip only for missing
				// hardware; any other producer error (or no pair with no error) fails.
				const std::string err = producer.Error();
				producer.Stop();
				NvofProducerFailure::SkipOrFail("ExactlyOneEngineAcrossProducerDejudderAndLongPair", device,
					err.empty() ? std::string("no pair (1, 2) within 6 s and no producer error") : err);
				return;
			}
			Assert::AreEqual(1, Sessions::Open(SessionKind::Engine, gpu), L"the producer's engine is the one session");

			{
				// The de-judder's matcher: with the pair, then without one (the render-time engine of the old code would be the second).
				TargetLutGpuFixture fixture;
				Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
				pl_gpu plgpu = fixture.Gpu();
				// The matcher must run on the SAME GPU as the producer or the one-per-GPU count proves nothing: fail clearly otherwise
				// (VP_TEST_GPU=hardware and VP_TEST_ADAPTER=NVIDIA).
				pl_d3d11 d3dFixture = pl_d3d11_get(plgpu);
				Assert::IsTrue(d3dFixture && d3dFixture->device && Sessions::AdapterKey(d3dFixture->device) == gpu,
					L"the libplacebo fixture device is not on the NVIDIA adapter the producer uses");
				const DejudderFrame a = MakeDejudderFrame(W, H, [&](int x, int y) { return static_cast<uint16_t>(lumaAt(0, x, y) << 8); },
					[](int, int, int) { return static_cast<uint16_t>(32768); });
				const DejudderFrame b = MakeDejudderFrame(W, H, [&](int x, int y) { return static_cast<uint16_t>(lumaAt(1, x, y) << 8); },
					[](int, int, int) { return static_cast<uint16_t>(32768); });
				DejudderGpuPlanes pa, pb;
				UploadDejudderFrame(plgpu, a, pa);
				UploadDejudderFrame(plgpu, b, pb);
				Dejudder::Settings settings = DejudderTestSettings();
				settings.opticalFlow = true;
				settings.opticalFlowCandidate = true;
				settings.opticalFlowSeed = true;
				settings.estCandidates = true;
				Dejudder::MotionWarp warp(fixture.Log(), plgpu, settings);
				warp.SetExternalFlow(flow);
				Assert::IsTrue(warp.Estimate(pa.planes, pb.planes), L"estimate with the pair ahead");
				Assert::IsTrue(warp.ExternalFlowUsed(), L"the pair ahead was taken (size or device mismatch otherwise)");
				Assert::AreEqual(1, Sessions::Open(SessionKind::Engine, gpu), L"the de-judder opened no engine (pair)");
				Assert::IsTrue(warp.Estimate(pb.planes, pa.planes), L"estimate without a pair: the matcher");
				Assert::IsFalse(warp.OpticalFlowUsed(), L"no render-time engine: the block searches ran");
				Assert::IsTrue(warp.NoPairAhead(), L"and the miss is reported, not silent");
				Assert::AreEqual(1, Sessions::Open(SessionKind::Engine, gpu), L"the de-judder opened no engine (no pair)");
			}

			{
				// CFA-4 (owner 2026-12-05, OD:1176): the long pair runs on the producer's ONE session. Adapted from the old step (a standalone
				// service with its own hinted session, Peak(Hinted) == 1 accepted): the service is bound to the producer, needs no adapter of
				// its own, and the pair must run on the producer's Engine session (NVOF path, no seeded search here: the session is open).
				std::vector<uint8_t> hl(static_cast<size_t>(W / 2) * (H / 2)), hr(hl.size());
				for (int y = 0; y < H / 2; ++y)
					for (int x = 0; x < W / 2; ++x)
					{
						hl[static_cast<size_t>(y) * (W / 2) + x] = lumaAt(0, 2 * x, 2 * y);
						hr[static_cast<size_t>(y) * (W / 2) + x] = lumaAt(1, 2 * x, 2 * y);
					}
				// The producer's ledger (kUserNvofProducer) before the long pair: its ring only (no request, no long-pair texture yet).
				auto producerBytes = [] {
					uint64_t bytes = 0;
					for (const auto& h : VpSkeleton::VramUsers::Instance().Take().heldById)
						if (h.first == VpSkeleton::kUserNvofProducer) bytes = h.second;
					return bytes;
				};
				const uint64_t beforeLongPair = producerBytes();
				VpLongPair::Service service;
				service.SetNvofExecutor(std::shared_ptr<MotionAhead::Producer>(&producer, [](MotionAhead::Producer*) {}));   // non-owning
				const uint64_t ticket = service.SubmitLongPair(hl.data(), hr.data(), W / 2, H / 2, nullptr);
				Assert::IsTrue(ticket > 0, L"the long pair was accepted");
				VpLongPair::Result r;
				bool taken = false;
				for (int k = 0; k < 2000 && !taken; ++k)
				{
					taken = service.TryTake(ticket, r);
					if (!taken) std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				Assert::IsTrue(taken, L"the long pair finished");
				Assert::IsTrue(r.ok && r.path == VpLongPair::Path::NvofUnhinted,
					L"no hint: the producer's session ran the pair unhinted (never a second session, never the seeded search here)");
				Assert::AreEqual(1, Sessions::Open(SessionKind::Engine, gpu), L"the long pair opened no Engine");
				Assert::AreEqual(0, Sessions::Peak(SessionKind::Hinted, gpu), L"and no Hinted session: the long pair has none of its own");
				Assert::AreEqual(1ull, producer.GetStats().longPairs, L"the producer served it");
				// The producer's ledger, EXACT (R8: the >= bar is replaced by a derivation from the production declarations,
				// MotionAheadProducer.cpp; w x h = the session size W/2 x H/2, gw x gh = ceil(w/4) x ceil(h/4)):
				//   EnsureSize:              RingBytes(w, h, false, false) + (kLumaRingSlots - 2) * w * h, kLumaRingSlots = 3
				//                            (MotionAheadProducer.h, a private constant: the luma ring keeps 3 R8 planes, RingBytes counts 2);
				//   EnsureRequestTextures:   2 * w * h (the pair's two R8 inputs, shared with the off-chain requests; first used here);
				//   EnsureLongPairTextures:  gw * gh * 4 (the R16G16_SINT hint texture = RingBytes' hint term; the readback copies are
				//                            staging = system RAM, not declared). Made for every long pair, hinted or not.
				// So before the long pair: RingBytes(w, h, false, false) + w * h; after: + 2 * w * h + gw * gh * 4, i.e.
				// RingBytes(w, h, false, true) + 3 * w * h. No camera session (not consuming), no request ran before.
				// The long pair's hint texture is declared under the producer's user (kUserLongPair is no longer declared).
				const VpSkeleton::VramUsers::Snapshot held = VpSkeleton::VramUsers::Instance().Take();
				uint64_t nvof = 0, longPair = 0;
				for (const auto& h : held.heldById)
				{
					if (h.first == VpSkeleton::kUserNvofProducer) nvof = h.second;
					if (h.first == VpSkeleton::kUserLongPair) longPair = h.second;
				}
				const uint64_t plane = static_cast<uint64_t>(W / 2) * static_cast<uint64_t>(H / 2);
				const uint64_t gridCells = static_cast<uint64_t>((W / 2 + 3) / 4) * static_cast<uint64_t>((H / 2 + 3) / 4);
				Assert::AreEqual<uint64_t>(NvOpticalFlow::RingBytes(W / 2, H / 2, false, false) + plane, beforeLongPair,
					L"before the long pair: the producer's ring (RingBytes + the third luma-ring plane), exactly");
				Assert::AreEqual<uint64_t>(2 * plane + gridCells * 4, nvof - beforeLongPair,
					L"the long pair adds exactly its two input planes and its hint texture");
				Assert::AreEqual<uint64_t>(NvOpticalFlow::RingBytes(W / 2, H / 2, false, true) + 3 * plane, nvof,
					L"after the long pair: RingBytes with the hint term + three planes, exactly");
				Assert::IsTrue(held.unpopulated.empty(), L"no active optical-flow user is undeclared");
				Assert::AreEqual<uint64_t>(0, longPair, L"no separate long-pair ring (it runs in the producer's)");
				Logger::WriteMessage(("long-pair path " + std::string(VpLongPair::PathName(r.path)) + ", producer ring " + std::to_string(nvof) +
					" B, long-pair user " + std::to_string(longPair) + " B, hinted sessions at peak: " +
					std::to_string(Sessions::Peak(SessionKind::Hinted, gpu)) + "\n").c_str());
				service.SetNvofExecutor(nullptr);
			}

			Assert::AreEqual<unsigned long long>(0, Sessions::Violations(), L"a second Engine was never opened");
			Assert::AreEqual(1, Sessions::Peak(SessionKind::Engine, gpu), L"never more than one at once");
			// P-NVOF-SPLIT: the camera fit is not consuming (the default), so the producer opened no camera session (no extra work).
			Assert::AreEqual(0, Sessions::Peak(SessionKind::Camera, gpu), L"camera off: no second (camera) session");
			producer.Stop();
			Assert::AreEqual(0, Sessions::Open(SessionKind::Engine, gpu), L"the session closes with the producer");
		}

		// Seam-3 replacement (verify-gemini-ce-seams-1bde9f30e.md:43-51): real NVOF MotionAhead::Producer::Process()
		// attaches engine-size 8-bit luma pairs ONLY while SetCameraConsumes(true), sharing one immutable buffer across
		// consecutive pairs (1,2).lumaTo == (2,3).lumaFrom, and attaches nullptr when SetCameraConsumes(false).
		BEGIN_TEST_METHOD_ATTRIBUTE(TheFlowCarriesTheLumaPairOnlyWhileTheCameraConsumes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TheFlowCarriesTheLumaPairOnlyWhileTheCameraConsumes)
		{
			using NvOpticalFlow::Sessions;
			CComPtr<IDXGIFactory1> factory;
			CComPtr<IDXGIAdapter1> nvidia;
			if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
				for (UINT i = 0;; ++i)
				{
					CComPtr<IDXGIAdapter1> adapter;
					if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
					DXGI_ADAPTER_DESC1 desc{};
					adapter->GetDesc1(&desc);
					if (desc.VendorId == 0x10DE) nvidia = adapter;
				}
			// R4: the adapter check fails closed when the hardware is required.
			if (!NvofProducerFailure::RequireNvidiaOrSkip("TheFlowCarriesTheLumaPairOnlyWhileTheCameraConsumes", nvidia != nullptr))
				return;
			CComPtr<ID3D11Device> device;
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nvidia, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)));
			Sessions::ResetForTest();
			VpSkeleton::VramUsers::Instance().ResetForTesting();

			const int W = 1920, H = 1080, dx = 8, dy = 4, BW = W + 64, BH = H + 64;
			std::vector<uint8_t> base(static_cast<size_t>(BW) * BH);
			uint32_t seed = 919u;
			for (uint8_t& v : base) { seed = seed * 1664525u + 1013904223u; v = static_cast<uint8_t>(seed >> 24); }
			auto clampi = [](int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; };
			auto lumaAt = [&](int index, int x, int y) {
				return base[static_cast<size_t>(clampi(y - index * dy + 32, 0, BH - 1)) * BW + clampi(x - index * dx + 32, 0, BW - 1)];
			};
			auto source = [&](int index) {
				auto buffer = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(W) * H * 3 / 2, static_cast<uint16_t>(512 << 6));
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
						(*buffer)[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((64 + lumaAt(index, x, y) * 3) << 6);
				AnalysisLumaSource s;
				s.data = reinterpret_cast<const uint8_t*>(buffer->data());
				s.dataBytes = buffer->size() * 2;
				s.width = W;
				s.height = H;
				s.rowBytes = static_cast<size_t>(W) * 2;
				s.chromaRowBytes = static_cast<size_t>(W) * 2;
				s.format = AnalysisLumaFormat::P010;
				s.backingOwner = buffer;
				return s;
			};
			auto waitPair = [](MotionAhead::Producer& p, uint64_t from, uint64_t to) {
				MotionAhead::FlowPtr f;
				for (int k = 0; k < 600 && !f; ++k)
				{
					f = p.Take(from, to);
					if (!f && !p.Running()) break;
					if (!f) std::this_thread::sleep_for(std::chrono::milliseconds(10));
				}
				return f;
			};

			// Camera consuming: pairs (1,2) and (2,3) carry non-null engine-size luma buffers, distinct within a pair,
			// and sharing frame 2's immutable buffer across consecutive pairs.
			{
				MotionAhead::Producer producer;
				producer.SetCameraConsumes(true);
				Assert::IsTrue(producer.Start(device, NvOpticalFlow::Preset::Slow), L"producer started (camera consuming)");
				producer.Submit(1, 1, source(0));
				producer.Submit(2, 1, source(1));
				producer.Submit(3, 1, source(2));
				MotionAhead::FlowPtr flow23 = waitPair(producer, 2, 3);
				if (!flow23)
				{
					const std::string err = producer.Error();
					producer.Stop();
					// MOA-10: a skip only for missing hardware; any other producer error (or no pair with no error) fails.
					NvofProducerFailure::SkipOrFail("TheFlowCarriesTheLumaPairOnlyWhileTheCameraConsumes", device,
						err.empty() ? std::string("no pair (2, 3) within 6 s and no producer error") : err);
					return;
				}
				MotionAhead::FlowPtr flow12 = waitPair(producer, 1, 2);
				Assert::IsTrue(flow12 != nullptr, L"pair (1,2) must be present alongside (2,3)");
				// P-NVOF-SPLIT: luma pairs live on the camera stream's Flow (flow->camera), while the outer shared Flow stays null.
				Assert::IsTrue(flow23->lumaFrom == nullptr && flow23->lumaTo == nullptr,
					L"P-NVOF-SPLIT: outer shared Flow (2,3) must leave lumaFrom/lumaTo null");
				Assert::IsTrue(flow12->lumaFrom == nullptr && flow12->lumaTo == nullptr,
					L"P-NVOF-SPLIT: outer shared Flow (1,2) must leave lumaFrom/lumaTo null");
				Assert::IsTrue(flow23->camera != nullptr && flow12->camera != nullptr,
					L"P-NVOF-SPLIT: camera consuming must attach flow->camera on both pairs");
				Assert::IsTrue(flow23->camera->halfW > 0 && flow23->camera->halfH > 0, L"camera flow carries positive engine dimensions");
				const size_t expectedBytes = static_cast<size_t>(flow23->camera->halfW) * static_cast<size_t>(flow23->camera->halfH);
				Assert::IsTrue(flow23->camera->lumaFrom != nullptr && flow23->camera->lumaTo != nullptr,
					L"camera consuming: flow->camera->lumaFrom and lumaTo must be non-null");
				Assert::AreEqual<size_t>(expectedBytes, flow23->camera->lumaFrom->size(), L"lumaFrom must hold halfW * halfH bytes");
				Assert::AreEqual<size_t>(expectedBytes, flow23->camera->lumaTo->size(), L"lumaTo must hold halfW * halfH bytes");
				Assert::IsTrue(flow23->camera->lumaFrom.get() != flow23->camera->lumaTo.get(), L"lumaFrom and lumaTo must be distinct buffers");
				Assert::IsTrue(flow12->camera->lumaFrom != nullptr && flow12->camera->lumaTo != nullptr, L"pair (1,2) camera flow must also carry luma");
				Assert::IsTrue(flow12->camera->lumaTo.get() == flow23->camera->lumaFrom.get(),
					L"consecutive pairs (1,2) and (2,3) must share frame 2's immutable luma buffer on flow->camera");
				producer.Stop();
			}

			// Control: a fresh producer with SetCameraConsumes(false) attaches no camera stream and no luma buffers.
			{
				MotionAhead::Producer control;
				control.SetCameraConsumes(false);
				Assert::IsTrue(control.Start(device, NvOpticalFlow::Preset::Slow), L"control producer started (camera off)");
				control.Submit(1, 1, source(0));
				control.Submit(2, 1, source(1));
				control.Submit(3, 1, source(2));
				MotionAhead::FlowPtr off23 = waitPair(control, 2, 3);
				Assert::IsTrue(off23 != nullptr, L"control pair (2,3) must be produced");
				Assert::IsTrue(off23->camera == nullptr && off23->lumaFrom == nullptr && off23->lumaTo == nullptr,
					L"control: camera off must leave camera, lumaFrom and lumaTo null");
				control.Stop();
			}
		}
	};
}
