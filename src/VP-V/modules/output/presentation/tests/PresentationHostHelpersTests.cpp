// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/output/presentation/DisplayTopologyPolicy.h>

#include <DisplayRefreshRatePolicy.h>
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
	};
}
