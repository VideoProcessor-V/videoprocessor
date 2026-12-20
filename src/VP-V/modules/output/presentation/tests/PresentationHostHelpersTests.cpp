// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/output/presentation/DisplayTopologyPolicy.h>

#include <DisplayRefreshRatePolicy.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/RateBounds.h>
#include <DisplayTopologySession.h>
#include <VP-V/modules/output/presentation/MonitorRefreshQuery.h>
#include <VP-V/modules/output/presentation/PresentationHostHelpers.h>
#include <VP-V/modules/output/presentation/RenderAheadHostSteps.h>
#include <VP-V/modules/output/presentation/RepeatReuseGlue.h>
#include <VP-V/modules/output/presentation/TemporalShaders.h>

#include <atomic>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

// Declared in MonitorRefreshQuery.cpp (compiled into VideoProcessor-Lib).
double ExtractDisplayConfigRefreshHz(const DISPLAYCONFIG_PATH_INFO& path,
	const DISPLAYCONFIG_MODE_INFO* modes, UINT32 modeCount);

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		bool FakeDwm60(double& hz, int64_t& vblankQpc)
		{
			hz = 60.0;
			vblankQpc = 10'000'000; // 10.0 s at 1 MHz QPC
			return true;
		}

		bool FakeDwm75(double& hz, int64_t& vblankQpc)
		{
			hz = 75.0;
			vblankQpc = 10'000'000;
			return true;
		}

		bool FakeDwmFail(double&, int64_t&)
		{
			return false;
		}
	}

	TEST_CLASS(PresentationHostHelpersTests)
	{
	public:
		TEST_METHOD(ChainRatioComputesDisplayOverSourceAndRejectsNonPositive)
		{
			Assert::AreEqual(2.5, Vpv::PresentationHost::RenderAheadChainRatio(24.0, 60.0), 1e-12);
			Assert::AreEqual(2.0, Vpv::PresentationHost::RenderAheadChainRatio(25.0, 50.0), 1e-12);
			// Negative controls: zero or negative source/display rates return 0.0.
			Assert::AreEqual(0.0, Vpv::PresentationHost::RenderAheadChainRatio(0.0, 60.0), 1e-12);
			Assert::AreEqual(0.0, Vpv::PresentationHost::RenderAheadChainRatio(24.0, 0.0), 1e-12);
			Assert::AreEqual(0.0, Vpv::PresentationHost::RenderAheadChainRatio(-24.0, 60.0), 1e-12);
		}

		TEST_METHOD(OpenLoopGridVsyncAcceptsAgreeingDwmAndRejectsDriftOrStale)
		{
			const double qpcFreq = 1'000'000.0;
			// Agreeing DWM (60 Hz vs 60 Hz) and recent vblank (10.0 s vs now=10.2 s): accepted.
			Assert::AreEqual(10.0,
				Vpv::PresentationHost::OpenLoopGridVsync(60.0, 10.2, qpcFreq, &FakeDwm60), 1e-9);
			// Negative controls:
			// 1. DWM rate disagrees with displayHz (75 Hz vs 60 Hz).
			Assert::AreEqual(0.0,
				Vpv::PresentationHost::OpenLoopGridVsync(60.0, 10.2, qpcFreq, &FakeDwm75), 1e-9);
			// 2. Stale vblank (>= 1.0 s from now).
			Assert::AreEqual(0.0,
				Vpv::PresentationHost::OpenLoopGridVsync(60.0, 11.5, qpcFreq, &FakeDwm60), 1e-9);
			// 3. Failing or null DWM callback.
			Assert::AreEqual(0.0,
				Vpv::PresentationHost::OpenLoopGridVsync(60.0, 10.2, qpcFreq, &FakeDwmFail), 1e-9);
			Assert::AreEqual(0.0,
				Vpv::PresentationHost::OpenLoopGridVsync(60.0, 10.2, qpcFreq, nullptr), 1e-9);
		}

		TEST_METHOD(DisplayLutSignatureIsDeterministicAndSensitiveToEveryField)
		{
			const uint64_t base = Vpv::PresentationHost::DisplayLutSignature(1024, 999999, true, true);
			Assert::AreEqual(base, Vpv::PresentationHost::DisplayLutSignature(1024, 999999, true, true));
			// Negative controls: changing any single field must change the signature.
			Assert::AreNotEqual(base, Vpv::PresentationHost::DisplayLutSignature(2048, 999999, true, true));
			Assert::AreNotEqual(base, Vpv::PresentationHost::DisplayLutSignature(1024, 999998, true, true));
			Assert::AreNotEqual(base, Vpv::PresentationHost::DisplayLutSignature(1024, 999999, false, true));
			Assert::AreNotEqual(base, Vpv::PresentationHost::DisplayLutSignature(1024, 999999, true, false));
		}

		TEST_METHOD(UpdateRenderAheadBudgetEngagesVetoAndReleasesWhenDisabled)
		{
			bool veto = false;
			size_t credit = 0;
			std::atomic<double> displayHz{ 60.0 };
			std::atomic<size_t> queueTarget{ 1 }; // too small for 24p->60Hz render-ahead delay budget -> veto
			AlphaPresentationTelemetry telemetry;
			RenderAhead::Presenter presenter;
			RenderAhead::PresenterCommit commit;
			commit.nextFirstVsync = 10.0;
			commit.nextInterval = 2;
			presenter.Commit(commit, { { 1u, 9.98 } });

			std::string engagedId, engagedReason;
			std::vector<std::string> releasedIds;
			Vpv::PresentationHost::BudgetHost host{
				true, true, veto, credit, displayHz, queueTarget, telemetry, presenter,
				[&](const char* id, const std::string& reason) { engagedId = id; engagedReason = reason; },
				[&](const char* id) { releasedIds.emplace_back(id); }
			};

			// 1. Unknown capture rate leaves prior state undecided (negative control).
			Vpv::PresentationHost::UpdateRenderAheadBudget(host, 0.0);
			Assert::IsFalse(veto, L"zero capture rate must leave budget undecided");
			Assert::IsTrue(presenter.schedule.Active());

			// 2. Active capture rate with 1-frame queue triggers budget veto, breaks schedule, engages fallback.
			Vpv::PresentationHost::UpdateRenderAheadBudget(host, 24.0);
			Assert::IsTrue(veto, L"1-frame queue must veto render-ahead at 24->60 Hz");
			Assert::AreEqual(size_t{ 0 }, credit);
			Assert::IsFalse(presenter.schedule.Active(), L"veto must break active schedule");
			Assert::AreEqual(std::string("render-ahead"), engagedId);
			Assert::IsFalse(engagedReason.empty());

			// 3. Disabling render-ahead clears veto/credit and releases both fallbacks.
			releasedIds.clear();
			host.renderAheadEnabled = false;
			Vpv::PresentationHost::UpdateRenderAheadBudget(host, 24.0);
			Assert::IsFalse(veto);
			Assert::AreEqual(size_t{ 0 }, credit);
			// SW-OUTPUT S05 N13: the exact ids, in order (was `size() >= 2`, which a wrong or repeated id passed). The two
			// entries this budget step can engage: "render-ahead" (the delay-budget veto, step 2 above) and
			// "queue analysis floor" (the queue floor of the same step, engageFallback in UpdateRenderAheadBudget).
			const std::vector<std::string> expectedReleased = { "render-ahead", "queue analysis floor" };
			Assert::IsTrue(releasedIds == expectedReleased,
				(L"disabling render-ahead must release exactly the two budget entries; released " +
					std::to_wstring(releasedIds.size()) + L" id(s)").c_str());
			// Negative controls of the comparison: a wrong id, a missing id or a repeated id fail it.
			Assert::IsFalse(std::vector<std::string>{ "render-ahead", "queue floor" } == expectedReleased);
			Assert::IsFalse(std::vector<std::string>{ "render-ahead" } == expectedReleased);
			Assert::IsFalse(std::vector<std::string>{ "render-ahead", "render-ahead" } == expectedReleased);
		}

		TEST_METHOD(DispatchAfterPresentOriginalPathwayReturnsHostLeadUntouched)
		{
			RenderAhead::Presenter presenter;
			presenter.matchedRate.enabled = false;
			presenter.matchedRate.sourceHz = 0.0;
			presenter.matchedRate.displayHz = 0.0;
			const double returned = Vpv::PresentationHost::DispatchAfterPresentWithSwapchain(
				nullptr, true /* originalPathway */, 1, 1,
				RendererExtension::AfterPresentKind::Plain, presenter, nullptr,
				true, 24.0, 60.0, 60.0, true, true, false, false, 0, true, 17.25, 4.0, 24.0);
			Assert::AreEqual(17.25, returned, 1e-9, L"Original pathway must return hostTargetLeadMs unchanged");
			Assert::IsFalse(presenter.matchedRate.enabled, L"Original pathway must not mutate presenter.matchedRate");
			Assert::AreEqual(0.0, presenter.matchedRate.sourceHz, 1e-9);
		}

		TEST_METHOD(RenderAheadHostStepsSettleAndDelayBudgetContracts)
		{
			// Delay budget: zero rates undecided; ample queue fits without veto.
			const auto undecided = RenderAhead::HostSteps::StepDelayBudget(false, 0.0, 60.0, 8, true);
			Assert::IsFalse(undecided.decided, L"zero capture rate must be undecided");

			const auto fits = RenderAhead::HostSteps::StepDelayBudget(false, 24.0, 60.0, 8, true);
			Assert::IsTrue(fits.decided);
			Assert::IsFalse(fits.veto, L"8-frame queue must fit 24p->60Hz delay budget");
			Assert::IsFalse(fits.changed);

			// Chain depth settle: requires >= kChainSettleSeconds of persistent difference.
			const RenderAhead::ChainDepth cur = RenderAhead::ChainDepthFor(false, false, 2.5);
			const RenderAhead::ChainDepth want = RenderAhead::ChainDepthFor(true, false, 2.5);
			Assert::IsFalse(cur == want, L"precondition: active vs inactive depth differs");
			double wantedSince = -1.0;
			Assert::IsFalse(RenderAhead::HostSteps::ChainDepthSettled(wantedSince, cur, want, 10.0, 2.5, false));
			Assert::AreEqual(10.0, wantedSince, 1e-9);
			// Negative control: before kChainSettleSeconds elapses, must not settle.
			Assert::IsFalse(RenderAhead::HostSteps::ChainDepthSettled(
				wantedSince, cur, want, 10.0 + RenderAhead::HostSteps::kChainSettleSeconds - 0.05, 2.5, false));
			// At/after kChainSettleSeconds: settles.
			Assert::IsTrue(RenderAhead::HostSteps::ChainDepthSettled(
				wantedSince, cur, want, 10.0 + RenderAhead::HostSteps::kChainSettleSeconds, 2.5, false));
			// Returning to current resets wantedSince to -1.0.
			Assert::IsFalse(RenderAhead::HostSteps::ChainDepthSettled(wantedSince, cur, cur, 12.0, 2.5, false));
			Assert::AreEqual(-1.0, wantedSince, 1e-9);
		}

		TEST_METHOD(RepeatReuseGlueInactiveGuardAndSubtitleSignature)
		{
			int released = 0;
			VpRepeatReuse::Glue glue(nullptr, [&](const char*) { ++released; });
			// Negative control: inactive glue ignores PrepareFirstPresent & NoteSubtitleComposition.
			Assert::IsFalse(glue.Active());
			std::vector<const pl_hook*> hooks;
			RepeatRenderReuse::RepeatFrameKey hostKey;
			hostKey.sourceSequence = 5;
			glue.PrepareFirstPresent(hostKey, hooks);
			Assert::IsTrue(hooks.empty());

			// Enabling repeat reuse activates glue; Release() resets cleanly.
			VpRepeatReuse::Options opts;
			opts.enabled = true;
			glue.SetOptions(opts);
			Assert::IsTrue(glue.Active());

			// Negative control: originalPathway disables glue even when enabled is true.
			VpRepeatReuse::Options origOpts = opts;
			origOpts.originalPathway = true;
			glue.SetOptions(origOpts);
			Assert::IsFalse(glue.Active(), L"Original pathway must disable repeat reuse");
			glue.SetOptions(opts);
			Assert::IsTrue(glue.Active());

			SubtitleCutPasteGeometry geom{};
			geom.valid = true;
			geom.source = { 0, 900, 1920, 1080 };
			geom.destination = { 0, 820, 1920, 1000 };
			glue.NoteSubtitleComposition(geom, 1, true);
			// Without a cache, TryDrawRepeat safely returns false (no crash / silent corruption).
			pl_frame dummyDest{};
			pl_render_params dummyParams{};
			Assert::IsFalse(glue.TryDrawRepeat(hostKey, nullptr, dummyDest, dummyParams));
			glue.Release();
			// SW-OUTPUT S05 N13: the exact status text (was only non-empty). No refresh was drawn or reused through the
			// glue (no cache: TryDrawRepeat refused before counting), so the stats line reads zero of zero
			// (RepeatRenderReuse::Stats::Line: "Repeats reused: <reused> of <repeats>", no refusal part when equal).
			Assert::AreEqual(std::string("Repeats reused: 0 of 0"), glue.StatusLine());
			// Negative control: a line with counted repeats differs (a wrong count fails the exact check).
			RepeatRenderReuse::Stats counted;
			counted.repeats = 2;
			counted.reused = 2;
			Assert::AreNotEqual(glue.StatusLine(), counted.Line());
		}

		TEST_METHOD(DisplayTopologyPolicyCanonicalizesRatesAndPrefersNativeProgressive)
		{
			Assert::AreEqual(23.976, Vpv::DisplayTopologyPolicy::CanonicalRefreshRateHz(23.976023976), 1e-6);
			Assert::AreEqual(59.94, Vpv::DisplayTopologyPolicy::CanonicalRefreshRateHz(59.94005994), 1e-6);
			// Non-fractional 60.0 Hz stays exact 60.0 Hz.
			Assert::AreEqual(60.0, Vpv::DisplayTopologyPolicy::CanonicalRefreshRateHz(60.0), 1e-9);

			std::vector<Vpv::DisplayTopologyPolicy::DisplayModeCandidate> modes;
			Vpv::DisplayTopologyPolicy::DisplayModeCandidate hd120{ 1920, 1080, 120, 32, false };
			Vpv::DisplayTopologyPolicy::DisplayModeCandidate uhd60Interlaced{ 3840, 2160, 60, 32, true };
			Vpv::DisplayTopologyPolicy::DisplayModeCandidate uhd60{ 3840, 2160, 60, 32, false };
			Vpv::DisplayTopologyPolicy::DisplayModeCandidate oversized{ 4096, 2160, 60, 32, false };
			modes.push_back(hd120);
			modes.push_back(uhd60Interlaced);
			modes.push_back(uhd60);
			modes.push_back(oversized);

			// With fixes=true and native 3840x2160: selects index 2 (native progressive 3840x2160@60),
			// skipping interlaced (index 1) and oversized 4096x2160 (index 3).
			Assert::AreEqual(2, Vpv::DisplayTopologyPolicy::ChooseMaximumMode(modes, 3840, 2160, true));
			// Negative control: fixes=false ranks purely by highest refresh rate first -> index 0 (120 Hz).
			Assert::AreEqual(0, Vpv::DisplayTopologyPolicy::ChooseMaximumMode(modes, 3840, 2160, false));
		}

		TEST_METHOD(ExtractDisplayConfigRefreshHzHandlesRationalAndInvalidInputs)
		{
			DISPLAYCONFIG_PATH_INFO path{};
			DISPLAYCONFIG_MODE_INFO mode{};
			mode.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
			mode.targetMode.targetVideoSignalInfo.vSyncFreq = { 60000u, 1001u };
			path.targetInfo.modeInfoIdx = 0;
			path.targetInfo.targetAvailable = TRUE;
			path.targetInfo.refreshRate = { 60u, 1u };

			// Target mode's exact rational vSyncFreq takes precedence over integer path refreshRate.
			Assert::AreEqual(60000.0 / 1001.0, ExtractDisplayConfigRefreshHz(path, &mode, 1), 1e-6);

			// Fallback to path.targetInfo.refreshRate when modeInfoIdx is invalid.
			path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
			Assert::AreEqual(60.0, ExtractDisplayConfigRefreshHz(path, &mode, 1), 1e-6);

			// Negative controls: zero denominator, out-of-bounds refresh rate, unavailable target -> 0.0.
			path.targetInfo.refreshRate = { 60000u, 0u };
			Assert::AreEqual(0.0, ExtractDisplayConfigRefreshHz(path, nullptr, 0), 1e-9,
				L"zero denominator must return 0.0 safely");
			path.targetInfo.refreshRate = { 5000u, 1u }; // above DisplayRefreshBounds
			Assert::AreEqual(0.0, ExtractDisplayConfigRefreshHz(path, nullptr, 0), 1e-9,
				L"out-of-bounds rate must return 0.0");
			path.targetInfo.refreshRate = { 60u, 1u };
			path.targetInfo.targetAvailable = FALSE;
			Assert::AreEqual(0.0, ExtractDisplayConfigRefreshHz(path, nullptr, 0), 1e-9,
				L"unavailable target with invalid mode index must return 0.0");
		}

		// R9-F4-S4: derived NTSC 0.5/1001 relative tolerance for exact DisplayConfig rates,
		// integer floor/round fallback for EnumDisplaySettingsExW, invalid-input guards, and null HWND.
		TEST_METHOD(RefreshRateMatchesEnforcesExactNtscToleranceAndIntegerFallback)
		{
			constexpr double kNtsc24 = 24000.0 / 1001.0;
			constexpr double kNtsc48 = 48000.0 / 1001.0;
			constexpr double kNtsc60 = 60000.0 / 1001.0;
			constexpr double kNtsc120 = 120000.0 / 1001.0;

			struct MatchRow
			{
				double actualHz;
				double targetHz;
				bool exactSource;
				bool expected;
				const wchar_t* label;
			};

			const MatchRow rows[] = {
				// exactSource = true: reject NTSC/integer mismatches.
				{ 24.0, kNtsc24, true, false, L"exact: 24.0 must not match 24000/1001" },
				{ kNtsc24, 24.0, true, false, L"exact: 24000/1001 must not match 24.0" },
				{ 60.0, kNtsc60, true, false, L"exact: 60.0 must not match 60000/1001" },
				{ kNtsc60, 60.0, true, false, L"exact: 60000/1001 must not match 60.0" },
				{ 48.0, kNtsc24, true, false, L"exact: 48.0 must not match 24000/1001" },
				{ 120.0, kNtsc24, true, false, L"exact: 120.0 must not match 24000/1001" },
				{ 23.0, kNtsc24, true, false, L"exact: 23.0 must not match 24000/1001" },
				{ 59.0, kNtsc60, true, false, L"exact: 59.0 must not match 60000/1001" },
				// exactSource = true: accept exact matches, integer multiples, and EDID/CVT rounding within 0.5/1001.
				{ kNtsc24, kNtsc24, true, true, L"exact: 24000/1001 matches 24000/1001" },
				{ 23.976, kNtsc24, true, true, L"exact: 23.976 matches 24000/1001" },
				{ kNtsc48, kNtsc24, true, true, L"exact: 48000/1001 matches 24000/1001" },
				{ 119.88, kNtsc24, true, true, L"exact: 119.88 matches 24000/1001" },
				{ kNtsc120, kNtsc24, true, true, L"exact: 120000/1001 matches 24000/1001" },
				{ 50.0, 25.0, true, true, L"exact: 50.0 matches 25.0" },
				{ 60.0, 30.0, true, true, L"exact: 60.0 matches 30.0" },
				{ kNtsc24 * (1.0 + 0.45 / 1001.0), kNtsc24, true, true, L"exact: inside 0.5/1001 tolerance" },
				{ kNtsc24 * (1.0 + 0.55 / 1001.0), kNtsc24, true, false, L"exact: outside 0.5/1001 tolerance" },
				// exactSource = false (integer fallback): accepts floor and nearest integer quantization.
				{ 23.0, kNtsc24, false, true, L"fallback: 23.0 matches 24000/1001" },
				{ 24.0, kNtsc24, false, true, L"fallback: 24.0 matches 24000/1001" },
				{ 59.0, kNtsc60, false, true, L"fallback: 59.0 matches 60000/1001" },
				{ 60.0, kNtsc60, false, true, L"fallback: 60.0 matches 60000/1001" },
				// exactSource = false: still rejects true cadence mismatches.
				{ 24.0, 25.0, false, false, L"fallback: 24.0 must not match 25.0" },
				{ 50.0, 24.0, false, false, L"fallback: 50.0 must not match 24.0" },
				{ 60.0, 23.976, false, false, L"fallback: 60.0 must not match 23.976" },
				{ 25.0, kNtsc24, false, false, L"fallback: 25.0 must not match 24000/1001" },
			};

			for (const MatchRow& row : rows)
			{
				Assert::AreEqual(row.expected,
					RefreshRateMatches(row.actualHz, row.targetHz, row.exactSource),
					row.label);
			}

			// In-test negative controls on identical inputs: exactSource=false admits integer-quantized
			// 24.0 vs 24000/1001 and 60.0 vs 60000/1001, whereas exactSource=true strictly rejects them.
			Assert::IsTrue(RefreshRateMatches(24.0, kNtsc24, false),
				L"negative control: integer fallback accepts 24.0 for 24000/1001");
			Assert::IsFalse(RefreshRateMatches(24.0, kNtsc24, true),
				L"exact source rejects 24.0 for 24000/1001 on the same input");
			Assert::IsTrue(RefreshRateMatches(60.0, kNtsc60, false),
				L"negative control: integer fallback accepts 60.0 for 60000/1001");
			Assert::IsFalse(RefreshRateMatches(60.0, kNtsc60, true),
				L"exact source rejects 60.0 for 60000/1001 on the same input");

			// Invalid and sub-half-rate inputs must always return false regardless of exactSource.
			const double nanVal = std::numeric_limits<double>::quiet_NaN();
			const double infVal = std::numeric_limits<double>::infinity();
			for (const bool exact : { true, false })
			{
				Assert::IsFalse(RefreshRateMatches(0.0, 24.0, exact), L"zero actualHz must fail");
				Assert::IsFalse(RefreshRateMatches(24.0, 0.0, exact), L"zero targetHz must fail");
				Assert::IsFalse(RefreshRateMatches(-24.0, 24.0, exact), L"negative actualHz must fail");
				Assert::IsFalse(RefreshRateMatches(24.0, -24.0, exact), L"negative targetHz must fail");
				Assert::IsFalse(RefreshRateMatches(nanVal, 24.0, exact), L"NaN actualHz must fail");
				Assert::IsFalse(RefreshRateMatches(24.0, nanVal, exact), L"NaN targetHz must fail");
				Assert::IsFalse(RefreshRateMatches(infVal, 24.0, exact), L"Inf actualHz must fail");
				Assert::IsFalse(RefreshRateMatches(11.9, 24.0, exact), L"actual < 0.5 * target must fail");
				Assert::IsFalse(RefreshRateMatches(20.0, 60.0, exact), L"actual < 0.5 * 60 must fail");
			}

			// MonitorExactRefreshHz(nullptr) must return { 0.0, false } cleanly.
			const MonitorRefreshReading nullReading = MonitorExactRefreshHz(nullptr);
			Assert::AreEqual(0.0, nullReading.hz, 0.0, L"MonitorExactRefreshHz(nullptr).hz must be 0.0");
			Assert::IsFalse(nullReading.exact, L"MonitorExactRefreshHz(nullptr).exact must be false");
		}
	};

	TEST_CLASS(PresentationSeamAuditTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(TemporalShaderClassifierDetectsStorageDirectivesAndImageStore)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TemporalShaderClassifierDetectsStorageDirectivesAndImageStore)
		{
			auto isTemporal = [](const char* s) { return VpRepeatReuse::ShaderTextIsTemporal(s, std::strlen(s)); };
			Assert::IsTrue(isTemporal("//!HOOK MAIN\n//!STORAGE accum_buf\nvec4 hook(){return vec4(0);}"));
			Assert::IsTrue(isTemporal("//!HOOK MAIN\n//!BUFFER state_buf\nvec4 hook(){return vec4(0);}"));
			Assert::IsTrue(isTemporal("void run(){ imageStore(historyTex, ivec2(0), vec4(1.0)); }"));
			Assert::IsTrue(isTemporal("vec4 hook(){ float f = float(frame); return vec4(f); }"));
			Assert::IsTrue(isTemporal("vec4 hook(){ float r = random; return vec4(r); }"));
			// Negative control: stateless spatial hook without STORAGE / BUFFER / imageStore / frame / random.
			Assert::IsFalse(isTemporal("//!HOOK MAIN\nvec4 hook(){ return HOOKED_texOff(0); }"));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(FailedSwapchainResizePreservesLiveChainDepthAndEngagesFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FailedSwapchainResizePreservesLiveChainDepthAndEngagesFallback)
		{
			const RenderAhead::ChainDepth liveDepth = RenderAhead::ChainDepthFor(false, false, 2.5);
			const RenderAhead::ChainDepth wantedDepth = RenderAhead::ChainDepthFor(true, false, 2.5);
			Assert::IsFalse(liveDepth == wantedDepth);

			RenderAhead::Presenter presenter;
			presenter.chainDepth = liveDepth;
			double wantedSince = 0.0; // elapsed > kChainSettleSeconds against live RenderAheadNow()
			int recreateCalls = 0;
			std::string engagedId;
			std::string engagedReason;

			Vpv::PresentationHost::ChainDepthHost host{
				true,  // renderAheadEnabled
				true,  // renderAheadActive
				true,  // hasVpOwnedSwapchain
				false, // swapchainBlit
				true,  // hasSwapchain
				false, // lowLatency
				2.5,   // ratio
				wantedSince,
				presenter,
				[&]() { ++recreateCalls; return false; },
				{},
				[&](const char* id, const std::string& reason) { engagedId = id; engagedReason = reason; }
			};

			Vpv::PresentationHost::CheckRenderAheadChainDepthLocked(host);
			Assert::AreEqual(1, recreateCalls);
			Assert::IsTrue(presenter.chainDepth == liveDepth, L"failed recreateSwapchain must keep chainDepth at live depth");
			Assert::IsTrue(wantedSince > 0.0, L"failed resize must restart wantedSince cooldown timer");
			Assert::AreEqual(std::string("render-ahead"), engagedId);
			Assert::IsFalse(engagedReason.empty());

			// Immediate retry must be throttled by the restarted settle timer (no recreation storm).
			Vpv::PresentationHost::CheckRenderAheadChainDepthLocked(host);
			Assert::AreEqual(1, recreateCalls, L"restarted cooldown must prevent immediate recreation storm");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(BudgetSyncsPresenterCreditAndResetsDisabledState)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BudgetSyncsPresenterCreditAndResetsDisabledState)
		{
			bool veto = false;
			size_t credit = 0;
			std::atomic<double> displayHz{ 60.0 };
			std::atomic<size_t> queueTarget{ 8 };
			AlphaPresentationTelemetry telemetry;
			RenderAhead::Presenter presenter;

			std::string engagedId;
			std::vector<std::string> releasedIds;
			Vpv::PresentationHost::BudgetHost host{
				true, true, veto, credit, displayHz, queueTarget, telemetry, presenter,
				[&](const char* id, const std::string&) { engagedId = id; },
				[&](const char* id) { releasedIds.emplace_back(id); }
			};

			Vpv::PresentationHost::UpdateRenderAheadBudget(host, 24.0);
			Assert::IsFalse(veto);
			Assert::IsTrue(credit > 0, L"ample queue at 24->60 Hz awards render-ahead queue credit");
			Assert::AreEqual(credit, presenter.budgetCredit, L"Presenter::budgetCredit must mirror host credit");

			// Unknown rate preserves existing Presenter::budgetCredit.
			Vpv::PresentationHost::UpdateRenderAheadBudget(host, 0.0);
			Assert::AreEqual(credit, presenter.budgetCredit);

			RenderAhead::PresenterCommit commit;
			commit.nextFirstVsync = 10.0;
			commit.nextInterval = 2;
			commit.storeCredit = true;
			commit.queueCredit = true;
			commit.cadenceRatio = 2.5;
			presenter.Commit(commit, { { 1u, 9.98 } });
			Assert::AreEqual(credit, presenter.creditFrames.load(std::memory_order_acquire),
				L"Presenter::Commit must consume synced budgetCredit");
			Assert::IsTrue(presenter.schedule.Active());

			// Disabling render-ahead clears Presenter budgetCredit, schedule, and latched credit while
			// preserving the exact two-entry fallback release sequence.
			releasedIds.clear();
			host.renderAheadEnabled = false;
			Vpv::PresentationHost::UpdateRenderAheadBudget(host, 24.0);
			Assert::IsFalse(veto);
			Assert::AreEqual(size_t{ 0 }, credit);
			Assert::AreEqual(size_t{ 0 }, presenter.budgetCredit);
			Assert::IsFalse(presenter.budgetVeto);
			Assert::IsFalse(presenter.schedule.Active(), L"disabling without TD must break active schedule");
			Assert::AreEqual(size_t{ 0 }, presenter.credit.Frames(), L"disabling without TD must reset credit latch");
			Assert::AreEqual(size_t{ 0 }, presenter.creditFrames.load(std::memory_order_acquire));
			const std::vector<std::string> expectedReleased = { "render-ahead", "queue analysis floor" };
			Assert::IsTrue(releasedIds == expectedReleased);

			// Negative control: when Temporal Detail owns the schedule (tdOn), disabling render-ahead still clears
			// budgetCredit without breaking TD's active schedule.
			presenter.tdOn = true;
			presenter.budgetCredit = 2;
			presenter.Commit(commit, { { 2u, 10.02 } });
			Assert::IsTrue(presenter.schedule.Active());
			Vpv::PresentationHost::UpdateRenderAheadBudget(host, 24.0);
			Assert::AreEqual(size_t{ 0 }, presenter.budgetCredit);
			Assert::IsTrue(presenter.schedule.Active(), L"TD-owned schedule remains intact when render-ahead is off");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(BudgetAndAfterPresentPreferMeasuredDisplayRateOverNominal)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BudgetAndAfterPresentPreferMeasuredDisplayRateOverNominal)
		{
			// Feed stable 48 Hz closed-loop DXGI telemetry while nominal displayHz remains stale at 120 Hz.
			AlphaPresentationTelemetry measuredTelemetry;
			constexpr int64_t kSampleQpcHz = 12000000;
			constexpr int64_t kPeriod48Qpc = kSampleQpcHz / 48;
			for (uint32_t i = 0; i < 20; ++i)
			{
				AlphaDxgiPresentationSample sample;
				sample.generation = 1;
				sample.timingStatus = AlphaPresentationTimingStatus::Available;
				sample.available = true;
				sample.presentCount = 10 + i;
				sample.presentRefreshCount = 100 + i;
				sample.syncRefreshCount = 100 + i;
				sample.syncQpc = 1000000 + static_cast<int64_t>(i) * kPeriod48Qpc;
				sample.qpcFrequency = kSampleQpcHz;
				measuredTelemetry.Observe(sample);
			}
			Assert::AreEqual(48.0, measuredTelemetry.Snapshot().measuredDisplayHz, 1e-6);

			bool vetoMeasured = false;
			size_t creditMeasured = 0;
			std::atomic<double> staleNominalHz{ 120.0 };
			std::atomic<size_t> smallQueue{ 1 };
			RenderAhead::Presenter presenterMeasured;
			Vpv::PresentationHost::BudgetHost hostMeasured{
				true, false, vetoMeasured, creditMeasured, staleNominalHz, smallQueue,
				measuredTelemetry, presenterMeasured, {}, {}
			};
			Vpv::PresentationHost::UpdateRenderAheadBudget(hostMeasured, 48.0);
			Assert::IsFalse(vetoMeasured, L"measured 48->48 Hz has zero lead and fits 1-frame queue");

			// Same-input negative control: without measuredDisplayHz, stale 120 Hz nominal rate vetoes 1-frame queue.
			AlphaPresentationTelemetry unmeasuredTelemetry;
			bool vetoNominal = false;
			size_t creditNominal = 0;
			RenderAhead::Presenter presenterNominal;
			Vpv::PresentationHost::BudgetHost hostNominal{
				true, false, vetoNominal, creditNominal, staleNominalHz, smallQueue,
				unmeasuredTelemetry, presenterNominal, {}, {}
			};
			Vpv::PresentationHost::UpdateRenderAheadBudget(hostNominal, 48.0);
			Assert::IsTrue(vetoNominal, L"fallback to nominal 120 Hz at 48 fps must veto 1-frame queue");

			// DispatchAfterPresentWithSwapchain prefers accepted measuredDisplayHz over nominal displayHz.
			RenderAhead::Presenter afterPresenter;
			const double ntsc60 = 60000.0 / 1001.0;
			(void)Vpv::PresentationHost::DispatchAfterPresentWithSwapchain(
				nullptr, false, 1, 1, RendererExtension::AfterPresentKind::Plain,
				afterPresenter, nullptr, true, ntsc60, 60.0, ntsc60,
				false, false, false, false, 0, false, 12.5, 2.0, ntsc60);
			Assert::AreEqual(ntsc60, afterPresenter.matchedRate.displayHz, 1e-9,
				L"accepted measuredDisplayHz must win over nominal displayHz");

			// Negative control: unmeasured 0.0 falls back to nominal displayHz.
			(void)Vpv::PresentationHost::DispatchAfterPresentWithSwapchain(
				nullptr, false, 2, 1, RendererExtension::AfterPresentKind::Plain,
				afterPresenter, nullptr, true, ntsc60, 60.0, 0.0,
				false, false, false, false, 0, false, 12.5, 2.0, ntsc60);
			Assert::AreEqual(60.0, afterPresenter.matchedRate.displayHz, 1e-9);

			// Swapchain recreation clears stale present-ID bookkeeping on Presenter.
			int dummySwapchainTag = 0;
			RenderAhead::Presenter recreatePresenter;
			recreatePresenter.chainDepth = RenderAhead::ChainDepthFor(false, false, 2.5);
			recreatePresenter.NoteIdsSwapchain(&dummySwapchainTag);
			recreatePresenter.NoteExtraPresent(42u);
			recreatePresenter.expectedPresent = 43u;
			double wantedSince = 0.0;
			int recreateCount = 0;
			Vpv::PresentationHost::ChainDepthHost depthHost{
				true, true, true, false, true, false, 2.5, wantedSince, recreatePresenter,
				[&]() { ++recreateCount; return true; }, {}, {}
			};
			Vpv::PresentationHost::CheckRenderAheadChainDepthLocked(depthHost);
			Assert::AreEqual(1, recreateCount);
			Assert::IsTrue(recreatePresenter.idsSwapchain == nullptr, L"recreated swapchain must clear stale idsSwapchain");
			Assert::IsTrue(recreatePresenter.extraIds.empty(), L"recreated swapchain must clear stale extraIds");
			Assert::AreEqual(0u, recreatePresenter.expectedPresent);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OpenLoopGridVsyncGuardsQpcAndRejectsNtscDwmHijack)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OpenLoopGridVsyncGuardsQpcAndRejectsNtscDwmHijack)
		{
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = std::numeric_limits<double>::infinity();
			Assert::AreEqual(0.0, Vpv::PresentationHost::OpenLoopGridVsync(60.0, 10.0, 0.0, FakeDwm60), 1e-12);
			Assert::AreEqual(0.0, Vpv::PresentationHost::OpenLoopGridVsync(60.0, 10.0, -1000000.0, FakeDwm60), 1e-12);
			Assert::AreEqual(0.0, Vpv::PresentationHost::OpenLoopGridVsync(60.0, 10.0, nan, FakeDwm60), 1e-12);
			Assert::AreEqual(0.0, Vpv::PresentationHost::OpenLoopGridVsync(60.0, 10.0, inf, FakeDwm60), 1e-12);
			Assert::AreEqual(0.0, Vpv::PresentationHost::OpenLoopGridVsync(nan, 10.0, 1000000.0, FakeDwm60), 1e-12);
			Assert::AreEqual(0.0, Vpv::PresentationHost::OpenLoopGridVsync(60.0, nan, 1000000.0, FakeDwm60), 1e-12);
			Assert::AreEqual(10.0, Vpv::PresentationHost::OpenLoopGridVsync(60.0, 10.0, 1000000.0, FakeDwm60), 1e-9);

			struct DwmClock
			{
				static double& ReportedHz() { static double v = 60.0; return v; }
				static int64_t& VblankQpc() { static int64_t q = 0; return q; }
				static double& ExactDisplayConfigHz() { static double d = 0.0; return d; }
				static double& IntegerModeHz() { static double m = 0.0; return m; }
				static double QueryDisplayConfig(HWND) { return ExactDisplayConfigHz(); }
				static double QueryModeInteger(HWND) { return IntegerModeHz(); }
				static bool QueryDwm(double& hz, int64_t& vblank)
				{
					hz = ReportedHz();
					vblank = VblankQpc();
					return true;
				}
			};

			LARGE_INTEGER qpcFreq{};
			Assert::IsTrue(QueryPerformanceFrequency(&qpcFreq) != FALSE && qpcFreq.QuadPart > 0);
			const double qpcHz = static_cast<double>(qpcFreq.QuadPart);
			const double ntsc60 = 60000.0 / 1001.0;

			// Case 1: Secondary monitor has exact DisplayConfig 59.94 Hz while primary monitor DWM runs at 60.00 Hz.
			// SelectDejudderDisplayRate must preserve 59.94 Hz and refuse DWM's 60.00 Hz vblank grid.
			AlphaPresentationTelemetry telemetry;
			std::atomic<double> hostRefresh{ 0.0 };
			ULONGLONG candTick = 0, cadTick = 0;
			double cachedDisplayConfig = 0.0, cachedModeInt = 0.0;
			OpenLoopDisplayRate::VBlankCadence cadence;
			OpenLoopDisplayRate::VBlankGridRate gridRate;
			bool gridLogged = false;
			OpenLoopDisplayRate::Choice loggedChoice;

			DwmClock::ExactDisplayConfigHz() = ntsc60;
			DwmClock::IntegerModeHz() = 60.0;
			DwmClock::ReportedHz() = 60.0;

			Vpv::PresentationHost::DisplayRateHost rateHost{
				true, true, false, nullptr, nullptr, telemetry, hostRefresh,
				candTick, cadTick, cachedDisplayConfig, cachedModeInt, cadence, gridRate,
				gridLogged, loggedChoice,
				&DwmClock::QueryDisplayConfig, &DwmClock::QueryModeInteger, &DwmClock::QueryDwm, {}
			};

			OpenLoopDisplayRate::Choice selected;
			for (int i = 0; i < 900; ++i)
			{
				DwmClock::VblankQpc() = static_cast<int64_t>((100.0 + static_cast<double>(i) / 60.0) * qpcHz);
				selected = Vpv::PresentationHost::SelectDejudderDisplayRate(rateHost);
			}
			Assert::AreEqual(ntsc60, selected.hz, 1e-9,
				L"60.00 Hz DWM clock from another monitor must never hijack exact 59.94 Hz DisplayConfig");
			Assert::AreEqual(0.0, gridRate.Hz(), 1e-12, L"mismatched DWM clock must not accumulate into gridRate");

			// Case 2 (in-test control): When DisplayConfig is unavailable and only integer 60 Hz mode + DWM exist,
			// DWM vblanks running at 59.94 Hz DO refine the planned open-loop rate to 59.94 Hz.
			candTick = 0;
			gridRate.Reset();
			gridLogged = false;
			DwmClock::ExactDisplayConfigHz() = 0.0;
			DwmClock::IntegerModeHz() = 60.0;
			DwmClock::ReportedHz() = 60.0;
			for (int i = 0; i < 900; ++i)
			{
				DwmClock::VblankQpc() = static_cast<int64_t>((200.0 + static_cast<double>(i) / ntsc60) * qpcHz);
				selected = Vpv::PresentationHost::SelectDejudderDisplayRate(rateHost);
			}
			Assert::AreEqual(ntsc60, selected.hz, 1e-4,
				L"non-DisplayConfig source must still refine integer 60 Hz to real 59.94 Hz vblank cadence");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RepeatReuseClassifierShaderLexerAndGlueHardening)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RepeatReuseClassifierShaderLexerAndGlueHardening)
		{
			// 1. ClassifyHooks: MultiStageWithOutput must take precedence over KnownHook::Static,
			// while PictureNeutral multi-stage hooks remain PictureNeutral and null parameters do not crash.
			auto dummyHookFn = [](void*, const pl_hook_params*) -> pl_hook_res { return {}; };
			pl_hook multiStageStatic{};
			multiStageStatic.stages = static_cast<pl_hook_stage>(PL_HOOK_RGB | PL_HOOK_OUTPUT);
			multiStageStatic.hook = dummyHookFn;

			pl_hook outputOnlyStatic{};
			outputOnlyStatic.stages = PL_HOOK_OUTPUT;
			outputOnlyStatic.hook = dummyHookFn;

			pl_hook multiStageNeutral{};
			multiStageNeutral.stages = static_cast<pl_hook_stage>(PL_HOOK_RGB | PL_HOOK_OUTPUT);
			multiStageNeutral.hook = dummyHookFn;

			pl_hook nullParamMpv{};
			nullParamMpv.stages = PL_HOOK_OUTPUT;
			nullParamMpv.hook = dummyHookFn;
			nullParamMpv.num_parameters = 3;
			nullParamMpv.parameters = nullptr;

			const std::vector<VpRepeatReuse::KnownHook> known = {
				{ &multiStageStatic, VpRepeatReuse::HookKind::Static, 1, "bad-multistage-static" },
				{ &outputOnlyStatic, VpRepeatReuse::HookKind::Static, 1, "good-output-static" },
				{ &multiStageNeutral, VpRepeatReuse::HookKind::PictureNeutral, 0, "neutral-measure" }
			};
			const std::vector<const pl_hook*> hooksToClassify = {
				&multiStageStatic, &outputOnlyStatic, &multiStageNeutral, &nullParamMpv
			};
			const auto infos = VpRepeatReuse::ClassifyHooks(
				hooksToClassify, known, reinterpret_cast<const void*>(nullParamMpv.hook));
			Assert::AreEqual(size_t{ 5 }, infos.size());
			Assert::IsTrue(infos[0].kind == VpRepeatReuse::HookKind::Opaque,
				L"multi-stage hook with OUTPUT pass must be Opaque even if misregistered as Static");
			Assert::IsTrue(infos[1].kind == VpRepeatReuse::HookKind::Static,
				L"single-stage OUTPUT KnownHook remains Static");
			Assert::IsTrue(infos[2].kind == VpRepeatReuse::HookKind::PictureNeutral,
				L"PictureNeutral multi-stage hook remains PictureNeutral");
			Assert::IsTrue(infos[3].kind == VpRepeatReuse::HookKind::Parameters,
				L"mpv hook with null parameters pointer must classify safely without dereferencing nullptr");
			Assert::IsTrue(infos[4].kind == VpRepeatReuse::HookKind::Static,
				L"ClassifyHooks appends the shader-set generation HookInfo entry");

			// 2. Adapter::DrawFromCache rejects degenerate or non-finite cacheTargetCrop before touching renderer.
			VpRepeatReuse::Adapter adapter;
			pl_renderer dummyRenderer = reinterpret_cast<pl_renderer>(static_cast<uintptr_t>(1));
			pl_tex dummyTex = reinterpret_cast<pl_tex>(static_cast<uintptr_t>(1));
			pl_frame dummyDest{};
			pl_render_params dummyParams{};
			const float nanF = std::numeric_limits<float>::quiet_NaN();
			Assert::IsFalse(adapter.DrawFromCache(dummyRenderer, dummyTex, {}, {},
				{ 0.0f, 0.0f, 0.0f, 0.0f }, dummyParams, {}, {}, nullptr, dummyDest));
			Assert::IsFalse(adapter.DrawFromCache(dummyRenderer, dummyTex, {}, {},
				{ 16.0f, 16.0f, 16.0f, 64.0f }, dummyParams, {}, {}, nullptr, dummyDest));
			Assert::IsFalse(adapter.DrawFromCache(dummyRenderer, dummyTex, {}, {},
				{ 0.0f, 0.0f, nanF, 64.0f }, dummyParams, {}, {}, nullptr, dummyDest));

			// 3. ShaderTextIsTemporal catches whitespace directives and GLSL atomics, rejecting comments/substrings.
			auto isTemp = [](const char* src) { return VpRepeatReuse::ShaderTextIsTemporal(src, std::string(src).size()); };
			Assert::IsTrue(isTemp("//! BUFFER hist\nvoid hook() {}"));
			Assert::IsTrue(isTemp("//!\tSTORAGE state\nvoid hook() {}"));
			Assert::IsTrue(isTemp("void hook() { imageAtomicAdd(histImg, ivec2(0), 1u); }"));
			Assert::IsTrue(isTemp("void hook() { uint v = atomicCounterIncrement(counter0); }"));
			Assert::IsTrue(isTemp("void hook() { atomicExchange(ssbo.slot, 1u); }"));
			Assert::IsFalse(isTemp("/* //! BUFFER commented_out */\nvoid hook() { float my_atomicAdd_var = 1.0; }"),
				L"block-commented directives and non-matching identifier substrings must not false-trigger");

			// 4. Glue consumes subtitleSignature on PrepareFirstPresent even on early abort and clamps counts.
			VpRepeatReuse::Glue glue;
			VpRepeatReuse::Options opts;
			opts.enabled = true;
			glue.SetOptions(opts);
			DejudderRendered::Cache cache;
			VpRepeatReuse::VpContext ctx;
			ctx.cache = &cache;
			ctx.knownCount = -7;
			ctx.excludeCount = 500;
			glue.SetContext(ctx);

			SubtitleCutPasteGeometry sub{};
			sub.valid = true;
			sub.source = { 10, 20, 300, 80 };
			sub.destination = { 10, 20, 300, 80 };
			glue.NoteSubtitleComposition(sub, 1, true);

			std::vector<const pl_hook*> frameHooks;
			RepeatRenderReuse::RepeatFrameKey hostKey;
			hostKey.sourceSequence = 1;
			hostKey.frameGeneration = 1;
			glue.PrepareFirstPresent(hostKey, frameHooks);
			const uint64_t extWithSubtitle = glue.Key().extension;

			// Early abort before NoteRendered: next frame without subtitles must NOT inherit stale subtitleSignature.
			frameHooks.clear();
			hostKey.sourceSequence = 2;
			glue.PrepareFirstPresent(hostKey, frameHooks);
			const uint64_t extWithoutSubtitle = glue.Key().extension;
			Assert::AreNotEqual(extWithSubtitle, extWithoutSubtitle,
				L"early abort without NoteRendered must not leak previous frame subtitleSignature");

			glue.Release();
			Assert::AreEqual(uint64_t{ 0 }, glue.Key().sourceSequence);
			Assert::IsFalse(glue.TryDrawRepeat(hostKey, dummyRenderer, dummyDest, dummyParams));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VBlankGridRateCenteredWelfordHoldsPrecisionAtFiftyMillionRefreshes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VBlankGridRateCenteredWelfordHoldsPrecisionAtFiftyMillionRefreshes)
		{
			// Drive VBlankGridRate past 51,000,000 refreshes (~10 days at 60 Hz, x^2 > 2.6e15) where
			// uncentered E[X^2] - (E[X])^2 suffers IEEE-754 double cancellation, and compare directly
			// against the uncentered recurrence on the exact same sample stream.
			const double nominalHz = 480.0;
			const double trueHz = 480000.0 / 1001.0;
			OpenLoopDisplayRate::VBlankGridRate grid;

			double uncenteredW = 0.0, sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
			double t0 = 100.0, last = 100.0, idx = 0.0;
			auto feedBoth = [&](double vblankSec, double stepPeriods)
			{
				grid.Add(vblankSec, nominalHz);
				if (uncenteredW == 0.0)
				{
					t0 = last = vblankSec;
					uncenteredW = 1.0;
					return;
				}
				idx += stepPeriods;
				const double keep = std::exp(-(vblankSec - last) / OpenLoopDisplayRate::VBlankGridRate::kWindowSeconds);
				last = vblankSec;
				const double y = vblankSec - t0;
				uncenteredW = uncenteredW * keep + 1.0;
				sx = sx * keep + idx;
				sy = sy * keep + y;
				sxx = sxx * keep + idx * idx;
				sxy = sxy * keep + idx * y;
			};

			double t = 100.0;
			feedBoth(t, 0.0);
			// Advance 450,000 steps of 115 refreshes each (dt ~0.2398 s < 0.25 s gap threshold) -> index = 51,750,000.
			for (int i = 0; i < 450000; ++i)
			{
				t += 115.0 / trueHz;
				feedBoth(t, 115.0);
			}
			for (int i = 0; i < 1500; ++i)
			{
				t += 1.0 / trueHz;
				feedBoth(t, 1.0);
			}

			const double centeredHz = grid.Hz();
			const double mx = sx / uncenteredW, my = sy / uncenteredW;
			const double vxx = sxx / uncenteredW - mx * mx;
			const double vxy = sxy / uncenteredW - mx * my;
			const double uncenteredHz = (vxx > 0.0 && vxy > 0.0) ? (vxx / vxy) : 0.0;

			const double centeredErr = std::abs(centeredHz - trueHz);
			const double uncenteredErr = std::abs(uncenteredHz - trueHz);
			Assert::AreEqual(trueHz, centeredHz, 1e-6,
				L"centered Welford estimator must retain sub-ppm accuracy past 50M refreshes");
			Assert::IsTrue(uncenteredErr > centeredErr * 50.0,
				L"negative control: uncentered recurrence loses precision on the same 50M-refresh stream");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RecoverPendingAtStartupQuarantinesNonAsciiUtf8StatePath)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RecoverPendingAtStartupQuarantinesNonAsciiUtf8StatePath)
		{
			wchar_t tempDir[MAX_PATH] = {};
			const DWORD tempLen = ::GetTempPathW(MAX_PATH, tempDir);
			Assert::IsTrue(tempLen > 0 && tempLen < MAX_PATH);

			const std::wstring wideDir = std::wstring(tempDir) +
				L"vpv-pres-\u00E9-\u65E5\u672C\u8A9E-\u0422\u0435\u0441\u0442-" +
				std::to_wstring(::GetCurrentProcessId()) + L"-" +
				std::to_wstring(::GetTickCount64());
			const std::wstring wideState = wideDir + L"\\vp_\u00E9_\u65E5\u672C_state.cfg";
			const std::wstring wideAsciiLeaf = wideDir + L"\\state.cfg";
			const std::wstring wideMissingDir = wideDir + L"-absent-\u65E5\u672C";

			struct WideCleanup
			{
				std::wstring dir;
				std::wstring file1;
				std::wstring file2;
				~WideCleanup()
				{
					auto cleanFile = [](const std::wstring& p) {
						if (p.empty())
							return;
						::DeleteFileW(p.c_str());
						::DeleteFileW((p + L".tmp").c_str());
						::DeleteFileW((p + L".display.tmp").c_str());
					};
					cleanFile(file1);
					cleanFile(file2);
					if (!dir.empty())
						::RemoveDirectoryW(dir.c_str());
				}
			} cleanup{ wideDir, wideState, wideAsciiLeaf };

			Assert::IsTrue(::CreateDirectoryW(wideDir.c_str(), nullptr) != FALSE ||
				::GetLastError() == ERROR_ALREADY_EXISTS);

			auto toUtf8 = [](const std::wstring& w) -> std::string
			{
				const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
					nullptr, 0, nullptr, nullptr);
				if (n <= 0)
					return std::string();
				std::string out(static_cast<size_t>(n), '\0');
				::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
					&out[0], n, nullptr, nullptr);
				return out;
			};

			const std::string utf8State = toUtf8(wideState);
			const std::string utf8AsciiLeaf = toUtf8(wideAsciiLeaf);
			const std::string missingUtf8Dir = toUtf8(wideMissingDir);
			const std::string utf8Missing = missingUtf8Dir + "\\vp_\xC3\xA9_\xE6\x97\xA5\xE6\x9C\xAC_state.cfg";
			Assert::IsFalse(utf8State.empty());
			Assert::IsFalse(missingUtf8Dir.empty());
			Assert::IsTrue(utf8State.find("vp_\xC3\xA9_\xE6\x97\xA5\xE6\x9C\xAC_state.cfg") != std::string::npos);

			// Negative controls: absent non-ASCII UTF-8 path has no pending recovery and is a clean no-op.
			Assert::IsFalse(Vpv::DisplayTopologyPolicy::HasPendingRecovery(utf8Missing));
			bool restoredMissingDirect = true;
			std::string errorMissingDirect = "stale";
			Assert::IsTrue(Vpv::DisplayTopologyPolicy::RestorePending(
				utf8Missing, "test-missing", restoredMissingDirect, errorMissingDirect));
			Assert::IsFalse(restoredMissingDirect);
			Assert::IsTrue(errorMissingDirect.empty());

			bool restoredMissing = true;
			bool quarantinedMissing = true;
			std::string errorMissing;
			Assert::IsTrue(Vpv::DisplayTopologyPolicy::RecoverPendingAtStartup(
				utf8Missing, "test", restoredMissing, quarantinedMissing, errorMissing));
			Assert::IsFalse(restoredMissing);
			Assert::IsFalse(quarantinedMissing);

			// BeginTargetOnly fast-path & pre-flight writability checks on non-ASCII UTF-8 paths (no display change).
			std::string emptyMonitorErr;
			Assert::IsFalse(Vpv::DisplayTopologyPolicy::BeginTargetOnly(L"", utf8State, emptyMonitorErr));
			Assert::IsFalse(emptyMonitorErr.empty());

			std::string preflightErr;
			Assert::IsFalse(Vpv::DisplayTopologyPolicy::BeginTargetOnly(
				L"DummyMonitor", missingUtf8Dir + "\\state.cfg", preflightErr));
			Assert::IsTrue(preflightErr.find("cannot open display recovery temporary state") != std::string::npos,
				L"BeginTargetOnly must fail closed in pre-flight writability check without touching display config");

			// Write a corrupt pending recovery record to both non-ASCII leaf and ASCII leaf inside the non-ASCII UTF-8 directory.
			const std::string payload =
				"# Managed by VideoProcessor.\n"
				"profile.viewport: scope\n"
				"display_recovery.v1: DEADBEEF\n";
			auto writeWidePayload = [&](const std::wstring& target)
			{
				HANDLE hFile = ::CreateFileW(target.c_str(), GENERIC_WRITE, 0, nullptr,
					CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
				Assert::IsTrue(hFile != INVALID_HANDLE_VALUE);
				DWORD written = 0;
				const BOOL ok = ::WriteFile(hFile, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr);
				::CloseHandle(hFile);
				Assert::IsTrue(ok != FALSE && written == static_cast<DWORD>(payload.size()));
			};
			writeWidePayload(wideState);
			writeWidePayload(wideAsciiLeaf);

			Assert::IsTrue(Vpv::DisplayTopologyPolicy::HasPendingRecovery(utf8State),
				L"HasPendingRecovery must read non-ASCII UTF-8 directory + non-ASCII UTF-8 leaf");
			Assert::IsTrue(Vpv::DisplayTopologyPolicy::HasPendingRecovery(utf8AsciiLeaf),
				L"HasPendingRecovery must read non-ASCII UTF-8 directory + ASCII leaf");

			// Before quarantining, RestorePending must deliver DEADBEEF through the UTF-8 -> ASCII bridge
			// to DisplayTopologySession::RestorePending's validator (failing with restored=false, !error.empty())
			// while retaining the pending recovery record.
			bool restoredBad = true;
			std::string errorBad;
			Assert::IsFalse(Vpv::DisplayTopologyPolicy::RestorePending(
				utf8State, "test-bad-hex", restoredBad, errorBad));
			Assert::IsFalse(restoredBad);
			Assert::IsFalse(errorBad.empty());
			Assert::IsTrue(Vpv::DisplayTopologyPolicy::HasPendingRecovery(utf8State),
				L"failed RestorePending must retain pending recovery record in non-ASCII UTF-8 state file");

			bool restoredBadInPlace = true;
			std::string errorBadInPlace;
			Assert::IsFalse(Vpv::DisplayTopologyPolicy::RestorePending(
				utf8AsciiLeaf, "test-bad-hex-inplace", restoredBadInPlace, errorBadInPlace));
			Assert::IsFalse(restoredBadInPlace);
			Assert::IsFalse(errorBadInPlace.empty());
			Assert::IsTrue(Vpv::DisplayTopologyPolicy::HasPendingRecovery(utf8AsciiLeaf));

			bool restored = true;
			bool quarantined = false;
			std::string error;
			Assert::IsFalse(Vpv::DisplayTopologyPolicy::RecoverPendingAtStartup(
				utf8State, "test", restored, quarantined, error));
			Assert::IsFalse(restored);
			Assert::IsTrue(quarantined, L"UTF-8 non-ASCII state file must be read and quarantined");
			Assert::IsFalse(error.empty());
			Assert::IsTrue(::GetFileAttributesW((wideState + L".tmp").c_str()) == INVALID_FILE_ATTRIBUTES,
				L"atomic replace must leave no temporary file behind");
			Assert::IsTrue(::GetFileAttributesW((wideState + L".display.tmp").c_str()) == INVALID_FILE_ATTRIBUTES,
				L"staging must leave no .display.tmp file behind");

			// After quarantine, HasPendingRecovery is false and RestorePending is a clean no-op.
			Assert::IsFalse(Vpv::DisplayTopologyPolicy::HasPendingRecovery(utf8State),
				L"HasPendingRecovery must return false after RecoverPendingAtStartup quarantines the record");
			bool restoredAfter = true;
			std::string errorAfter = "stale";
			Assert::IsTrue(Vpv::DisplayTopologyPolicy::RestorePending(
				utf8State, "test-after-quarantine", restoredAfter, errorAfter));
			Assert::IsFalse(restoredAfter);
			Assert::IsTrue(errorAfter.empty());

			std::string rewritten;
			{
				HANDLE hRead = ::CreateFileW(wideState.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
					OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
				Assert::IsTrue(hRead != INVALID_HANDLE_VALUE);
				char buf[512] = {};
				DWORD got = 0;
				const BOOL ok = ::ReadFile(hRead, buf, sizeof(buf), &got, nullptr);
				::CloseHandle(hRead);
				Assert::IsTrue(ok != FALSE && got > 0);
				rewritten.assign(buf, static_cast<size_t>(got));
			}
			Assert::IsTrue(rewritten.find("profile.viewport: scope") != std::string::npos);
			const size_t qPos = rewritten.find("display_recovery.v1.quarantined-");
			Assert::IsTrue(qPos != std::string::npos, L"recovery key must be rewritten to quarantined record");
			Assert::IsTrue(rewritten.find(": DEADBEEF", qPos) != std::string::npos);
		}

		// Unit test + negative control for Vpv::PresentationHost::RepeatReuseFallbacksSignature:
		// non-picture look-ahead / async-worker fallbacks must stay visible in FallbackStatus::Registry::Heading()
		// (Rule 4) without invalidating repeat-frame reuse, whereas picture-affecting fallbacks must change the
		// signature and force ExtensionChanged refusal in VpRepeatReuse::Policy.
		BEGIN_TEST_METHOD_ATTRIBUTE(RepeatReuseFallbacksSignatureIgnoresNonPictureLookaheadAndDetectsPictureFallbacks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RepeatReuseFallbacksSignatureIgnoresNonPictureLookaheadAndDetectsPictureFallbacks)
		{
			FallbackStatus::Registry reg;
			const uint64_t baseSig = Vpv::PresentationHost::RepeatReuseFallbacksSignature(reg);
			Assert::AreEqual(baseSig, Vpv::PresentationHost::RepeatReuseFallbacksSignature(reg),
				L"RepeatReuseFallbacksSignature must be deterministic on empty registry");

			const char* const kNonPictureIds[] = {
				"motion ahead P1",
				"fast objects camera",
				"fast objects noise",
				"nvof camera session"
			};
			// Positive control: each non-picture fallback individually stays visible in Heading() and preserves baseSig.
			for (const char* id : kNonPictureIds)
			{
				reg.Engage(id, "worker look-ahead state A");
				const std::string headingA = reg.Heading();
				Assert::IsTrue(headingA.find(id) != std::string::npos,
					L"non-picture fallback must remain visible in FallbackStatus::Registry::Heading()");
				Assert::AreEqual(baseSig, Vpv::PresentationHost::RepeatReuseFallbacksSignature(reg),
					L"non-picture fallback engagement must not invalidate RepeatReuseFallbacksSignature");

				reg.Engage(id, "worker look-ahead state B");
				Assert::AreEqual(baseSig, Vpv::PresentationHost::RepeatReuseFallbacksSignature(reg),
					L"non-picture fallback reason update must not invalidate RepeatReuseFallbacksSignature");
				reg.Release(id);
			}
			// All four engaged simultaneously still preserve baseSig while all four remain visible in Heading().
			for (const char* id : kNonPictureIds)
				reg.Engage(id, "active concurrently");
			const std::string allNonPicHeading = reg.Heading();
			for (const char* id : kNonPictureIds)
			{
				Assert::IsTrue(allNonPicHeading.find(id) != std::string::npos,
					L"concurrent non-picture fallback must remain visible in Heading()");
			}
			const uint64_t nonPicSig = Vpv::PresentationHost::RepeatReuseFallbacksSignature(reg);
			Assert::AreEqual(baseSig, nonPicSig,
				L"concurrent non-picture fallbacks must preserve RepeatReuseFallbacksSignature");

			// End-to-end policy check: repeat reuse stays allowed when only non-picture fallbacks engage.
			VpRepeatReuse::Policy policy;
			VpRepeatReuse::Options opts;
			opts.enabled = true;
			policy.SetOptions(opts);
			VpRepeatReuse::VpExtension extBase;
			extBase.fallbacksSignature = baseSig;
			RepeatRenderReuse::RepeatFrameKey firstKey;
			firstKey.sourceSequence = 10u;
			firstKey.frameGeneration = 1u;
			firstKey.settingsGeneration = 1u;
			firstKey.extension = extBase.Signature();
			policy.NoteFullRender(firstKey, true);

			RepeatRenderReuse::RepeatFrameKey nonPicRepeat = firstKey;
			nonPicRepeat.cadenceRepeat = true;
			VpRepeatReuse::VpExtension extNonPic;
			extNonPic.fallbacksSignature = nonPicSig;
			nonPicRepeat.extension = extNonPic.Signature();
			const RepeatRenderReuse::Decision dNonPic = policy.Decide(nonPicRepeat, true, 1.0);
			Assert::IsTrue(dNonPic.reuse && dNonPic.refusal == RepeatRenderReuse::Refusal::None,
				L"non-picture look-ahead fallbacks must allow cadence repeat reuse");

			// Negative controls: picture-affecting fallbacks must change RepeatReuseFallbacksSignature
			// (both alongside non-picture fallbacks and alone) and refuse repeat reuse via ExtensionChanged.
			const char* const kPictureIds[] = {
				"product.temporal_detail",
				"geometry"
			};
			for (const char* picId : kPictureIds)
			{
				reg.Engage(picId, "picture path degraded");
				Assert::IsTrue(reg.Heading().find(picId) != std::string::npos,
					L"picture-affecting fallback must remain visible in Heading()");
				const uint64_t picWithNonPicSig = Vpv::PresentationHost::RepeatReuseFallbacksSignature(reg);
				Assert::AreNotEqual(baseSig, picWithNonPicSig,
					L"picture-affecting fallback alongside non-picture fallbacks must change signature");

				RepeatRenderReuse::RepeatFrameKey picRepeat = firstKey;
				picRepeat.cadenceRepeat = true;
				VpRepeatReuse::VpExtension extPic;
				extPic.fallbacksSignature = picWithNonPicSig;
				picRepeat.extension = extPic.Signature();
				const RepeatRenderReuse::Decision dPic = policy.Decide(picRepeat, true, 2.0);
				Assert::IsFalse(dPic.reuse,
					L"picture-affecting fallback must refuse cadence repeat reuse");
				Assert::IsTrue(dPic.refusal == RepeatRenderReuse::Refusal::ExtensionChanged,
					L"picture-affecting fallback must refuse repeat reuse via ExtensionChanged");

				reg.Release(picId);
				Assert::AreEqual(baseSig, Vpv::PresentationHost::RepeatReuseFallbacksSignature(reg),
					L"releasing picture-affecting fallback must restore RepeatReuseFallbacksSignature");
			}

			// Picture-affecting fallback alone on an empty registry must also differ from baseSig.
			FallbackStatus::Registry picOnlyReg;
			picOnlyReg.Engage("product.temporal_detail", "active");
			Assert::AreNotEqual(baseSig, Vpv::PresentationHost::RepeatReuseFallbacksSignature(picOnlyReg),
				L"product.temporal_detail alone must change RepeatReuseFallbacksSignature");
			picOnlyReg.Clear();
			picOnlyReg.Engage("geometry", "NLS safe fit");
			Assert::AreNotEqual(baseSig, Vpv::PresentationHost::RepeatReuseFallbacksSignature(picOnlyReg),
				L"geometry alone must change RepeatReuseFallbacksSignature");

			// Picture-affecting fallback reason change (A -> B) must change RepeatReuseFallbacksSignature
			// and trigger ExtensionChanged refusal in VpRepeatReuse::Policy.
			FallbackStatus::Registry picReasonReg;
			picReasonReg.Engage("product.temporal_detail", "reason A");
			const uint64_t picReasonASig = Vpv::PresentationHost::RepeatReuseFallbacksSignature(picReasonReg);
			VpRepeatReuse::VpExtension extReasonA;
			extReasonA.fallbacksSignature = picReasonASig;
			RepeatRenderReuse::RepeatFrameKey reasonAKey = firstKey;
			reasonAKey.extension = extReasonA.Signature();
			policy.NoteFullRender(reasonAKey, true);

			picReasonReg.Engage("product.temporal_detail", "reason B");
			const uint64_t picReasonBSig = Vpv::PresentationHost::RepeatReuseFallbacksSignature(picReasonReg);
			Assert::AreNotEqual(picReasonASig, picReasonBSig,
				L"picture-affecting fallback reason change must change RepeatReuseFallbacksSignature");
			RepeatRenderReuse::RepeatFrameKey reasonBRepeat = reasonAKey;
			reasonBRepeat.cadenceRepeat = true;
			VpRepeatReuse::VpExtension extReasonB;
			extReasonB.fallbacksSignature = picReasonBSig;
			reasonBRepeat.extension = extReasonB.Signature();
			const RepeatRenderReuse::Decision dReasonB = policy.Decide(reasonBRepeat, true, 3.0);
			Assert::IsFalse(dReasonB.reuse,
				L"picture-affecting fallback reason change must refuse cadence repeat reuse");
			Assert::IsTrue(dReasonB.refusal == RepeatRenderReuse::Refusal::ExtensionChanged,
				L"picture-affecting fallback reason change must refuse repeat reuse via ExtensionChanged");

			// BuildRepeatReuseContext must propagate the filtered signature when hasFallbacksSignature is true
			// and fall back to hashing fallbacksHeading only when hasFallbacksSignature is false.
			std::vector<const pl_hook*> frameHooks;
			::ExtendedRange::Hooks erHooks = {};
			::AdaptiveDownscale::Module ad;
			::PipelineSlots::Registry slots;
			pl_frame img = {};
			pl_frame tgt = {};
			const std::string nonEmptyHeading = "Fallbacks engaged: motion ahead P1 (worker look-ahead)";
			const uint64_t headingSig = RepeatRenderReuse::Signature().Add(nonEmptyHeading).Value();
			Vpv::PresentationHost::RepeatReuseHost hostFiltered{
				false, false, false, false, false, false,
				frameHooks, nullptr, nullptr, nullptr, nullptr, nullptr,
				erHooks, ad, 1.0, 1.0, -1, 0, nonEmptyHeading, slots, nullptr,
				nullptr, {}, 0, true, 0, true, nonPicSig
			};
			const VpRepeatReuse::VpContext ctxFiltered =
				Vpv::PresentationHost::BuildRepeatReuseContext(hostFiltered, img, tgt);
			Assert::AreEqual(nonPicSig, ctxFiltered.extension.fallbacksSignature,
				L"BuildRepeatReuseContext must propagate filtered fallbacksSignature when hasFallbacksSignature is true");
			Assert::AreNotEqual(headingSig, ctxFiltered.extension.fallbacksSignature,
				L"filtered fallbacksSignature must not collapse to raw fallbacksHeading hash");

			Vpv::PresentationHost::RepeatReuseHost hostLegacy = hostFiltered;
			hostLegacy.hasFallbacksSignature = false;
			const VpRepeatReuse::VpContext ctxLegacy =
				Vpv::PresentationHost::BuildRepeatReuseContext(hostLegacy, img, tgt);
			Assert::AreEqual(headingSig, ctxLegacy.extension.fallbacksSignature,
				L"BuildRepeatReuseContext must hash fallbacksHeading when hasFallbacksSignature is false");
			Assert::AreNotEqual(ctxFiltered.extension.fallbacksSignature, ctxLegacy.extension.fallbacksSignature,
				L"filtered and legacy heading fallback signatures must differ for non-picture heading");

			// Order independence: engaging picture-affecting fallbacks A then B vs B then A
			// must yield the exact same RepeatReuseFallbacksSignature.
			FallbackStatus::Registry regAB;
			regAB.Engage("product.temporal_detail", "picture degraded A");
			regAB.Engage("geometry", "picture degraded B");
			FallbackStatus::Registry regBA;
			regBA.Engage("geometry", "picture degraded B");
			regBA.Engage("product.temporal_detail", "picture degraded A");
			const uint64_t sigAB = Vpv::PresentationHost::RepeatReuseFallbacksSignature(regAB);
			Assert::AreNotEqual(baseSig, sigAB,
				L"order-independence control must differ from empty base signature");
			Assert::AreEqual(
				sigAB,
				Vpv::PresentationHost::RepeatReuseFallbacksSignature(regBA),
				L"RepeatReuseFallbacksSignature must be independent of picture fallback engagement order");
		}
	};
}
