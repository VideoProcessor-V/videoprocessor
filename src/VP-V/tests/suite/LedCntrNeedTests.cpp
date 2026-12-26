// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-TOOLS Item 4 (SCO-D-7, coordinator ruling 2026-12-05; owner rule "CNTR never above need", 2026-10-11 / 10-17):
// during a bright cut's fade-up the CNTR the pairing chooses is the smallest whole value covering the UNBIASED need
// (compensation / software). recovery_bias_pct (default 3.0) may not change which CNTR is chosen.
// R4.1: the pairing unit, swept over the CNTR light table's edges. R4.2: the real LedDriveModule with the fake port.
// Mutation proof (R4.4): with `* (1.0 + bias)` in CntrPairing::Update (c9a7edae8), a former bias input raises the
// chosen CNTR one step above the need just under each table edge, so both tests fail there.
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveHost.h>
#include <VP-V/modules/drive/led_compensation/LedController.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_measure/LedLookahead.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>

#include <VP-V/tests/support/LedDriveTestSupport.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <regex>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace LedDrive;

namespace
{
	// SCO-D-7 removes CntrPairing::SetBias. The tests apply the former bias input where the setter still exists (so the
	// same test is red before the fix) and nothing once it is gone (the bias then has no way to reach the pairing).
	template <class Pairing>
	auto ApplyFormerBias(Pairing& pairing, double bias, int) -> decltype(pairing.SetBias(bias), void())
	{
		pairing.SetBias(bias);
	}

	template <class Pairing>
	void ApplyFormerBias(Pairing&, double, long)
	{
	}

	constexpr double EOTF = 2.41;
	constexpr int MAX_USABLE = 74;

	// The CNTR light law ((c / 50)^E), computed here independently of the pairing.
	double LightOf(int value)
	{
		return std::pow(value / 50.0, EOTF);
	}

	// The smallest whole CNTR c >= 50 with Light(c) >= max(1, need).
	int SmallestCovering(double need)
	{
		const double required = std::max(1.0, need);
		int value = 50;
		while (value < MAX_USABLE && LightOf(value) < required) ++value;
		return value;
	}

	std::wstring Where(double bias, double software, double compensation)
	{
		return L"(bias " + std::to_wstring(bias) + L", software " + std::to_wstring(software) + L", compensation " +
			std::to_wstring(compensation) + L") ";
	}

	// One frame: most blocks at `code`, `bright` blocks at `highlight`.
	RawMeasurement Frame(double code, uint32_t bright, int highlight, uint32_t blocks = 10000)
	{
		RawMeasurement raw{};
		raw.histogram[static_cast<int>(code)] += blocks - bright;
		raw.histogram[highlight] += bright;
		raw.blocks = blocks;
		raw.sum = static_cast<uint32_t>((code * (blocks - bright) + highlight * bright) * SUM_SCALE);
		return raw;
	}

	// A dark scene with highlights (CNTR raised by the assist), then a bright cut and its shaped fade-up, through the
	// real module on the test clock. Per frame from the cut on: the CNTR the assist asked for, and the last CNTR written
	// to the projector so far.
	struct NeedRun
	{
		bool started = false;
		bool recoveryStarted = false;
		bool recovered = false;
		std::vector<int> assist;
		std::vector<int> written;
		std::vector<bool> recovering;
		int final = 0;
		int projector = 0;
		std::wstring trace;
	};

	NeedRun RunCut(double fps, bool dump, double biasPct)
	{
		NeedRun run;
		auto projector = std::make_shared<FakeProjector>();
		projector->contrast = 50;
		LedDriveConfig config;
		config.enabled = true;
		config.mode = Mode::Compensate;
		config.ledFloor = 60;
		config.ledFloorReactive = 60;
		ParseCurve("0:60, 20:60, 40:200, 70:230, 100:255, 255:255", config.curve);
		config.cntrAssist = true;
		ApplyRatePreset(config, true);
		config.maxCutDip = 0.3;
		config.shapedRecovery = true;
		config.cutCntrDump = dump;
		config.cutCntrLevel = 55;
		config.lookahead = false;
		config.cntrPairPredict = true;
		// The 7c-3 pre-position hold is out of this ruling (owner question Q2): 255 = no pre-positioning.
		config.blackPreliftMax = 255;
		config.recoveryBiasPct = biasPct;
		ProjectorConfig port;
		port.protocol = "barco_ascii";
		port.terminator = Terminator::Cr;
		port.ackTimeoutMs = 60;
		port.minCommandGapMs = 0;   // every CNTR the pairing asks for is written
		port.readBack = true;
		TestClock clock;
		LedDriveModule module(port, config, [projector] { return std::make_unique<FakePort>(projector); }, clock);
		Bind(clock, module, projector);
		module.Start();
		if (!clock.RunUntil([&] { return module.DrivingProjector(); }, 5000))
			return run;
		run.started = true;

		const double period = 1000.0 / fps;
		const double time0 = clock.Ms();
		const uint64_t cut = static_cast<uint64_t>(std::lround(10.0 * fps)) + 1;
		const uint64_t last = cut + static_cast<uint64_t>(std::lround(8.0 * fps));
		auto rawFor = [&](uint64_t s) { return s < cut ? Frame(18.0, 100, 200) : Frame(120.0, 100, 235); };
		module.SetSceneReaderForTesting(SceneCutsAt({ cut }));
		size_t seen = 0;
		int lastWritten = -1;
		for (uint64_t s = 1; s <= last; ++s)
		{
			module.SubmitMeasurement(rawFor(s), s);
			const double t = time0 + s * period;
			clock.To(t);
			module.BeginFrameAt(s, t, fps);
			clock.Settle();
			const auto writes = projector->Writes();
			for (; seen < writes.size(); ++seen)
				if (writes[seen].rfind(":CNTR", 0) == 0 && writes[seen].find('?') == std::string::npos)
					lastWritten = std::stoi(writes[seen].substr(5));
			if (s < cut) continue;
			const bool recovering = module.Recovering();
			if (recovering) run.recoveryStarted = true;
			else if (run.recoveryStarted) run.recovered = true;
			run.assist.push_back(module.AssistContrast());
			run.written.push_back(lastWritten);
			run.recovering.push_back(recovering);
		}
		run.final = module.AssistContrast();
		{
			std::lock_guard<std::mutex> guard(projector->mutex);
			run.projector = projector->contrast;
		}
		run.trace = L"(" + std::to_wstring(fps) + L" fps, " + (dump ? L"dump" : L"held") + L", bias " +
			std::to_wstring(biasPct) + L"%) CNTR per frame from the cut:";
		for (size_t i = 0; i < run.assist.size(); ++i)
			if (i == 0 || run.assist[i] != run.assist[i - 1])
				run.trace += L" " + std::to_wstring(run.assist[i]) + L"@" + std::to_wstring(i);
		module.Stop();
		return run;
	}

	// P-TOOLS Item 4b (owner 12-05: CNTR above need is a defect, no named exceptions): a scene (true black, or a dim scene
	// with highlights) and a bright cut through the real module on the test clock, with the LED's settle off so the
	// modelled LED is the landed LED. Records every CNTR write (time on the module clock, value) and, per frame, the
	// modelled LED; a write lands cntr_latency_ms after it is written.
	struct LandingRun
	{
		bool started = false;
		double period = 0.0;
		double cutMs = 0.0;
		double latencyMs = 0.0;
		size_t cutIndex = 0;
		int before = 0;
		std::vector<std::pair<double, int>> contrastWrites;
		std::vector<double> frameMs;
		std::vector<double> ledLevel;
		bool settledBlack = false;
		int maxLightBeforeCut = 0;
		FluxModel flux;
		std::wstring trace;

		// The CNTR on screen at `ms`: the last write landed by then (the projector starts at 50).
		int LandedAt(double ms) const
		{
			int value = 50;
			for (const auto& write : contrastWrites)
				if (write.first + latencyMs <= ms + 0.5 * period)
					value = write.second;
			return value;
		}

		// The largest CNTR the frame's need can call for: software 1 (VP's gain adding nothing), the LED as landed.
		int NeedCeilingAt(size_t frame) const
		{
			return SmallestCovering(flux.Gain(255, std::max(1.0, ledLevel[frame])));
		}
	};

	LandingRun RunLanding(double fps, bool blackBefore, size_t depth, int cutLevel)
	{
		LandingRun run;
		auto projector = std::make_shared<FakeProjector>();
		projector->contrast = 50;
		LedDriveConfig config;
		config.enabled = true;
		config.mode = Mode::Compensate;
		config.ledFloor = 60;
		config.ledFloorReactive = 60;
		config.ledFloorBlack = 60;
		ParseCurve("0:60, 20:60, 40:200, 70:230, 100:255, 255:255", config.curve);
		config.cntrAssist = true;
		ApplyRatePreset(config, true);
		config.maxCutDip = 0.3;
		config.shapedRecovery = true;
		config.cutCntrDump = true;
		config.cutCntrLevel = cutLevel;
		config.blackPreliftMax = 120;   // the LED's own pre-lift stays (LED light, not CNTR)
		config.lookahead = depth > 0;
		config.cntrPairPredict = true;
		ProjectorConfig port;
		port.protocol = "barco_ascii";
		port.terminator = Terminator::Cr;
		port.ackTimeoutMs = 60;
		port.minCommandGapMs = 0;
		port.readBack = true;
		// Keep default non-zero ledSettleMs (300 ms, matching RunCut): an instantaneous 0 ms LED settle
		// with 0 ms gap and equal 80 ms LED/CNTR latency would reach 255 on the cut frame with zero CNTR need.
		run.latencyMs = port.cntrLatencyMs;
		run.flux = port.fluxTable.empty() ? FluxModel() : FluxModel(port.fluxTable);
		TestClock clock;
		LedDriveModule module(port, config, [projector] { return std::make_unique<FakePort>(projector); }, clock);
		Bind(clock, module, projector);
		module.Start();
		if (!clock.RunUntil([&] { return module.DrivingProjector(); }, 5000))
			return run;
		run.started = true;
		run.period = 1000.0 / fps;
		const double time0 = clock.Ms();
		const uint64_t cut = static_cast<uint64_t>(std::lround(6.0 * fps)) + 1;
		const uint64_t last = cut + static_cast<uint64_t>(std::lround(3.0 * fps));
		run.cutMs = time0 + cut * run.period;
		auto rawFor = [&](uint64_t s) {
			if (s >= cut) return Frame(120.0, 100, 235);
			return blackBefore ? Frame(16.0, 0, 16) : Frame(18.0, 100, 200);
		};
		module.SetSceneReaderForTesting(SceneCutsAt({ cut }));
		if (depth > 0)
		{
			StatsBuilder builder(module.Config());
			builder.SetSceneReader(module.SceneReader());
			for (uint64_t s = 1; s <= last + depth; ++s)
				module.SubmitPrediction(s, builder.Build(rawFor(s), time0 + s * run.period, 0.0, s));
		}
		for (uint64_t s = 1; s <= last; ++s)
		{
			module.SubmitMeasurement(rawFor(s), s);
			const double t = time0 + s * run.period;
			clock.To(t);
			if (depth > 0) module.SetLookaheadDepth(depth);
			module.BeginFrameAt(s, t, fps);
			clock.Settle();
			if (s == cut) run.cutIndex = run.frameMs.size();
			if (s + 1 == cut) run.before = module.AssistContrast();
			const double modelled = module.ModelledLight();
			run.frameMs.push_back(t);
			run.ledLevel.push_back(modelled);
			// Track on-screen ModelledLight() after settling to black (not raw wire-send projector->light,
			// which starts at 255 on takeover and sends the cut jump led_latency_ms early so it lands on cut).
			if (s < cut && modelled <= config.ledFloorBlack + 1.0)
				run.settledBlack = true;
			if (run.settledBlack && s < cut)
				run.maxLightBeforeCut = std::max(run.maxLightBeforeCut, static_cast<int>(std::lround(modelled)));
		}
		const auto writes = projector->Writes();
		const auto times = projector->WriteTimes();
		run.trace = L"(" + std::to_wstring(fps) + L" fps, " + (blackBefore ? L"black" : L"dim") + L", depth " +
			std::to_wstring(depth) + L", cut level " + std::to_wstring(cutLevel) + L") CNTR writes (ms from the cut):";
		for (size_t i = 0; i < writes.size(); ++i)
			if (writes[i].rfind(":CNTR", 0) == 0 && writes[i].find('?') == std::string::npos)
			{
				const double ms = std::chrono::duration<double, std::milli>(times[i] - clock.origin).count();
				const int value = std::stoi(writes[i].substr(5));
				run.contrastWrites.push_back({ ms, value });
				run.trace += L" " + std::to_wstring(value) + L"@" + std::to_wstring(static_cast<int>(std::lround(ms - run.cutMs)));
			}
		module.Stop();
		return run;
	}

	// No CNTR above 50 (the black frames' need) lands before the cut frame is on screen.
	void AssertNothingAboveTheBlackNeedLandsBeforeTheCut(const LandingRun& run)
	{
		for (const auto& write : run.contrastWrites)
			if (write.second > 50 && write.first + run.latencyMs < run.cutMs - 1e-6)
				Assert::Fail((L"CNTR " + std::to_wstring(write.second) + L" lands " +
					std::to_wstring(run.cutMs - write.first - run.latencyMs) + L" ms before the cut, on black " + run.trace).c_str());
	}

	// From the cut frame on, the landed CNTR is never above what the frame's need can call for.
	void AssertLandedNeverAboveTheNeedFromTheCut(const LandingRun& run)
	{
		for (size_t i = run.cutIndex; i < run.frameMs.size(); ++i)
		{
			const int landed = run.LandedAt(run.frameMs[i]);
			const int ceiling = run.NeedCeilingAt(i);
			if (landed > ceiling)
				Assert::Fail((L"frame " + std::to_wstring(i - run.cutIndex) + L" after the cut: CNTR " + std::to_wstring(landed) +
					L" on screen, the need calls for at most " + std::to_wstring(ceiling) + L" (LED " +
					std::to_wstring(run.ledLevel[i]) + L") " + run.trace).c_str());
		}
	}

	// The "CNTR pre-position late" counter in the Dynamic Drive status text (0 when it is not shown).
	unsigned long long PrepositionLateCount(const std::string& status)
	{
		static const std::regex rx("pre-position late\\D{0,4}(\\d+)", std::regex::icase);
		std::smatch m;
		return std::regex_search(status, m, rx) ? std::stoull(m[1].str()) : 0ULL;
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(LedCntrNeedTests)
	{
	public:
		// R4.1: in a fade-up (ceiling set), for any former bias input, Update(x, s) goes to the smallest whole CNTR c >= 50
		// with Light(c) >= max(1, x / s), or returns -1 when already there; x swept over the table's edges +- 1e-6.
		TEST_METHOD(PairingChoosesTheSmallestValueCoveringTheUnbiasedNeed)
		{
			for (const double bias : { 0.0, 0.03, 0.20 })
				for (const double software : { 1.0, 1.5 })
					for (int edge = 50; edge <= MAX_USABLE; ++edge)
						for (const double offset : { -1e-6, 1e-6 })
						{
							const double compensation = LightOf(edge) * software + offset;
							const double need = compensation / software;
							if (need > LightOf(MAX_USABLE))
								continue;   // past the table: no whole value covers it
							// F127 (A11): downward return toward CNTR 50 accepts up to 0.1% (1.001) as 50; all else unchanged.
							const int expected = (need <= 1.001) ? 50 : SmallestCovering(need);
							CntrPairing pairing;
							pairing.Configure(EOTF, MAX_USABLE, true, true);
							pairing.Reset(MAX_USABLE);
							pairing.SetCeiling(MAX_USABLE);
							ApplyFormerBias(pairing, bias, 0);
							const std::wstring where = Where(bias, software, compensation);
							const int sent = pairing.Update(compensation, software);
							Assert::AreEqual(expected == MAX_USABLE ? -1 : expected, sent,
								(where + L"the smallest CNTR covering the unbiased need, at once").c_str());
							Assert::AreEqual(expected, pairing.Contrast(), (where + L"never above the need").c_str());
							Assert::AreEqual(-1, pairing.Update(compensation, software),
								(where + L"kept while the need is unchanged").c_str());
							Assert::AreEqual(expected, pairing.Contrast(), (where + L"kept").c_str());
						}

			// Rising from 50 still requires the full 2% anti-chatter margin (unchanged by the 0.1% downward tolerance).
			{
				CntrPairing rise;
				rise.Configure(EOTF, MAX_USABLE, true, true);
				rise.Reset(50);
				rise.SetCeiling(MAX_USABLE);
				Assert::AreEqual(-1, rise.Update(1.019, 1.0), L"rising from 50 within 2% stays at 50");
				Assert::AreEqual(50, rise.Contrast(), L"contrast still 50 below 2% margin");
				const int up = rise.Update(1.021, 1.0);
				Assert::IsTrue(up > 50, L"rising from 50 past 2% steps up");
			}
		}

		// R4.1 along a fade-up: the need falls as the LED climbs; with the ceiling following each descent (the module's
		// cntr_pair_predict rule) CNTR is at every step the smallest covering value of that step's unbiased need.
		TEST_METHOD(PairingFollowsAFallingNeedNeverAboveIt)
		{
			for (const double bias : { 0.0, 0.03, 0.20 })
			{
				CntrPairing pairing;
				pairing.Configure(EOTF, MAX_USABLE, true, true);
				const int start = 70;
				pairing.Reset(start);
				pairing.SetCeiling(start);
				ApplyFormerBias(pairing, bias, 0);
				int previous = start;
				const double top = LightOf(start);
				const int steps = 400;
				for (int i = 0; i <= steps; ++i)
				{
					const double need = top + (0.9 - top) * i / steps;
					pairing.Update(need, 1.0);
					pairing.SetCeiling(std::min(pairing.Ceiling(), pairing.Contrast()));
					const std::wstring where = Where(bias, 1.0, need);
					Assert::AreEqual(SmallestCovering(need), pairing.Contrast(), (where + L"at the need, never above").c_str());
					Assert::IsTrue(pairing.Contrast() <= previous, (where + L"never rises during the fade-up").c_str());
					previous = pairing.Contrast();
				}
				Assert::AreEqual(50, pairing.Contrast(), L"ends at 50 once VP's gain covers the need");
			}
		}

		// R4.2: the real module with the fake port, bright cut + shaped recovery, recovery_bias_pct 3.0 (the default)
		// and 20.0 against the same run with no bias (the pairing's unbiased need, computed by the module itself):
		// every CNTR asked for and written during the fade-up is at or below the unbiased run's CNTR of that frame;
		// CNTR never rises during the fade-up; it ends where the unbiased run ends. Pre-position hold disabled.
		TEST_METHOD(ModuleFadeUpCntrNeverAboveTheUnbiasedNeed)
		{
			Assert::AreEqual(3.0, LedDriveConfig().recoveryBiasPct, L"defaults unchanged: recovery_bias_pct 3.0");
			for (const double fps : { 24.0, 60.0 })
				for (const bool dump : { true, false })
				{
					const NeedRun reference = RunCut(fps, dump, 0.0);
					Logger::WriteMessage((reference.trace + L"\n").c_str());
					Assert::IsTrue(reference.started && reference.recoveryStarted && reference.recovered, reference.trace.c_str());
					Assert::IsFalse(reference.assist.empty(), reference.trace.c_str());
					const int maxRefAssist = *std::max_element(reference.assist.begin(), reference.assist.end());
					Assert::IsTrue(maxRefAssist > 50, (L"reference CNTR assist must actively engage above 50, " + reference.trace).c_str());
					for (const double biasPct : { 3.0, 20.0 })
					{
						const NeedRun run = RunCut(fps, dump, biasPct);
						Logger::WriteMessage((run.trace + L"\n").c_str());
						const std::wstring both = run.trace + L" | unbiased " + reference.trace;
						Assert::IsTrue(run.started && run.recoveryStarted && run.recovered, both.c_str());
						Assert::AreEqual(reference.assist.size(), run.assist.size(), both.c_str());
						bool inFadeUp = true;
						int maxAssist = 0;
						for (size_t i = 0; i < run.assist.size(); ++i)
						{
							maxAssist = std::max(maxAssist, run.assist[i]);
							const std::wstring at = L"frame " + std::to_wstring(i) + L" after the cut: " + both;
							Assert::IsTrue(run.assist[i] <= reference.assist[i], (L"CNTR asked above the need, " + at).c_str());
							Assert::IsTrue(run.written[i] <= reference.written[i], (L"CNTR written above the need, " + at).c_str());
							if (i > 0 && inFadeUp)
								Assert::IsTrue(run.assist[i] <= run.assist[i - 1], (L"CNTR rose during the fade-up, " + at).c_str());
							if (i > 0 && run.recovering[i - 1] && !run.recovering[i])
								inFadeUp = false;
						}
						Assert::IsTrue(maxAssist > 50, (L"CNTR assist must actively engage above 50, " + both).c_str());
						Assert::AreEqual(reference.final, run.final, (L"ends at the need, " + both).c_str());
						Assert::AreEqual(reference.projector, run.projector, (L"the projector ends at the need, " + both).c_str());
					}
				}
		}
	};

	// P-TOOLS Item 4b red contract R4b (owner 12-05). Mutation proof (R4b.4): at c9a7edae8 the 7c-3 hold sends
	// cut_cntr_level (59) on black as soon as the bright scene is seen (it lands on black frames: R4b.1 red), and the
	// bright cut dumps to cut_cntr_level whatever the landing frame needs (R4b.2 red); there is no late counter (R4b.3).
	TEST_CLASS(LedCntrPrepositionTests)
	{
	public:
		// R4b.1: black, then a bright cut further ahead than cntr_latency_ms (the look-ahead covers 300 ms). Every CNTR on
		// screen on a black frame is 50 (true black's need); from the first bright frame on the CNTR on screen is never above
		// that frame's need; the LED's own pre-lift (black_prelift_max) still works.
		TEST_METHOD(PrepositionOnBlackNeverLandsAboveTheNeed)
		{
			for (const double fps : { 24.0, 60.0 })
			{
				const size_t depth = static_cast<size_t>(std::ceil(0.3 * fps));
				const LandingRun run = RunLanding(fps, true, depth, -1);
				Logger::WriteMessage((run.trace + L"\n").c_str());
				Assert::IsTrue(run.started, run.trace.c_str());
				Assert::IsTrue(depth * run.period > run.latencyMs, L"the cut is seen further ahead than the CNTR latency");
				for (size_t i = 0; i < run.cutIndex; ++i)
					Assert::AreEqual(50, run.LandedAt(run.frameMs[i]),
						(L"black frame " + std::to_wstring(i) + L": CNTR above the black need " + run.trace).c_str());
				AssertNothingAboveTheBlackNeedLandsBeforeTheCut(run);
				AssertLandedNeverAboveTheNeedFromTheCut(run);
				Assert::IsTrue(run.settledBlack, L"fixture: black scene settled to floor before the cut");
				Assert::IsTrue(run.maxLightBeforeCut <= 120, L"the LED's pre-lift is capped at black_prelift_max (unchanged)");
			}
		}

		// R4b.2: a dim scene that raised CNTR, then a bright cut (reactive): cut_cntr_level is an upper limit. The cut's CNTR
		// is never above it (need above the level: capped), and the CNTR on screen is never above the landing frame's need
		// (need below the level: the need, not the level); swept over cut levels from 51 up to the pre-cut CNTR.
		TEST_METHOD(CutLevelIsAnUpperLimitNeverATargetAboveTheNeed)
		{
			int levels = 0;
			for (int level = 51; level <= 59; level += 2)
			{
				const LandingRun run = RunLanding(60.0, false, 0, level);
				Logger::WriteMessage((run.trace + L"\n").c_str());
				Assert::IsTrue(run.started, run.trace.c_str());
				Assert::IsTrue(run.before > 50, (L"the dim scene raised CNTR " + run.trace).c_str());
				if (run.before <= level)
					continue;   // no dump: CNTR is already at or below this level
				++levels;
				const auto first = std::find_if(run.contrastWrites.begin(), run.contrastWrites.end(),
					[&](const std::pair<double, int>& w) { return w.first >= run.frameMs[run.cutIndex] - 1e-6; });
				Assert::IsTrue(first != run.contrastWrites.end(), (L"a CNTR command on the cut " + run.trace).c_str());
				Assert::IsTrue(first->second <= level, (L"the cut's CNTR above cut_cntr_level " + run.trace).c_str());
				AssertLandedNeverAboveTheNeedFromTheCut(run);
			}
			Assert::IsTrue(levels >= 2, L"at least two cut levels below the pre-cut CNTR were exercised");
		}

		// R4b.3 (timing): the cut nearer than the CNTR latency (one frame of look-ahead): the raise goes out at once and lands
		// at or after the cut, never before it, and never above the need once on screen.
		TEST_METHOD(ShortQueueRaiseGoesOutAtOnceAndNeverLandsBeforeTheCut)
		{
			const LandingRun run = RunLanding(60.0, true, 1, -1);
			Logger::WriteMessage((run.trace + L"\n").c_str());
			Assert::IsTrue(run.started, run.trace.c_str());
			Assert::IsTrue(run.period < run.latencyMs, L"the queue is shorter than the CNTR latency");
			AssertNothingAboveTheBlackNeedLandsBeforeTheCut(run);
			const auto raise = std::find_if(run.contrastWrites.begin(), run.contrastWrites.end(),
				[](const std::pair<double, int>& w) { return w.second > 50; });
			Assert::IsTrue(raise != run.contrastWrites.end(), (L"the bright scene needs a raise " + run.trace).c_str());
			Assert::IsTrue(raise->first <= run.cutMs + 1e-6, (L"the raise goes out at once, by the cut frame " + run.trace).c_str());
			AssertLandedNeverAboveTheNeedFromTheCut(run);
		}

		// R4b.3 (visibility): the late pre-position is counted and shown in the Dynamic Drive status text (not log-only).
		TEST_METHOD(ShortQueuePrepositionLateIsCountedInTheStatus)
		{
			const VpvTestSupport::ScopedTempFile cfgFile(VpvTestSupport::UniqueTempPath("vpc", ".cfg"));
			std::ofstream(cfgFile.path, std::ios::trunc) <<
				"[projector.default]\nprotocol: barco_ascii\nport: COM250\nterminator: cr\nack_timeout_ms: 60\n"
				"min_command_gap_ms: 0\nread_back: true\nled_settle_ms: 300\n"
				"[led_drive.default]\nenabled: true\nmode: compensate\nrate_preset: compensated\nlookahead: true\nblack_prelift_max: 120\n";
			auto config = std::make_shared<ConfigFile>();
			Assert::IsTrue(config->Load(cfgFile.path.c_str()));

			auto waitUntil = [](const std::function<bool()>& pred, int timeoutMs = 5000)
			{
				const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
				while (std::chrono::steady_clock::now() < end)
				{
					if (pred())
						return true;
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				return pred();
			};

			auto projector = std::make_shared<FakeProjector>();
			projector->contrast = 50;
			std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
			LedDrive::DynamicDriveShared shared(walkObserver);
			std::mutex state;
			// Declare `module` before `host` and wrap `host` in `HostStop` so stack unwind stops `host` before `module` destroys.
			std::shared_ptr<LedDriveModule> module;
			LedDrive::DynamicDriveHost host(state);
			host.SetPortFactoryForTest([projector] { return std::make_unique<FakePort>(projector); });
			LedDrive::HostContext context;
			context.frame = &shared;
			struct HostStop
			{
				LedDrive::DynamicDriveHost& h;
				const LedDrive::HostContext& ctx;
				bool stopped = false;
				void Stop()
				{
					if (!stopped)
					{
						stopped = true;
						h.StopForShutdown(ctx);
					}
				}
				~HostStop() { Stop(); }
			} hostStop{ host, context };

			{
				std::lock_guard<std::mutex> lock(state);
				host.ApplySnapshot(config, std::string(), context);
			}
			Assert::IsTrue(host.Rejection().empty(), std::wstring(host.Rejection().begin(), host.Rejection().end()).c_str());
			module = host.Module();
			Assert::IsTrue(static_cast<bool>(module), L"the host runs a Dynamic Drive module");
			Assert::IsTrue(waitUntil([&] { return module->DrivingProjector() && projector->light == 255; }, 10000),
				L"driving the fake projector");

			const double fps = 60.0;
			const double periodMs = 1000.0 / fps;
			// Black lead-ins before cut1 and cut2 must exceed 222 frames (3.69 s) so rate_preset: compensated
			// (rateGainDown=1.2, rateMinDown=10/s) genuinely settles from 255 to <= 60 before each wait check.
			const uint64_t cut1 = 261;
			const uint64_t end1 = cut1 + 30;
			const uint64_t cut2 = end1 + 260;
			const uint64_t end2 = cut2 + 30;
			auto rawFor = [&](uint64_t s)
			{
				if (s < cut1) return Frame(16.0, 0, 16);
				if (s <= end1) return Frame(120.0, 100, 235);
				if (s < cut2) return Frame(16.0, 0, 16);
				return Frame(120.0, 100, 235);
			};
			module->SetSceneReaderForTesting(SceneCutsAt({ cut1, cut2 }));
			StatsBuilder builder(module->Config());
			builder.SetSceneReader(module->SceneReader());
			for (uint64_t s = 1; s <= end2 + 10; ++s)
				module->SubmitPrediction(s, builder.Build(rawFor(s), s * periodMs, 0.0, s));

			// 1) Short queue (SetLookaheadDepth(1), 16.7 ms < cntr_latency_ms 80 ms): late pre-position increments.
			const unsigned long long before = PrepositionLateCount(host.StatusText());
			for (uint64_t s = 1; s <= end1; ++s)
			{
				module->SubmitMeasurement(rawFor(s), s);
				module->SetLookaheadDepth(1);
				module->BeginFrameAt(s, s * periodMs, fps);
				if (s == cut1 - 20)
				{
					Assert::IsTrue(waitUntil([&]
					{
						const DriverStatus st = module->ProjectorStatus();
						return !st.busy && projector->light <= 60;
					}), L"black floor LPW1 write must flush before short-queue cut");
				}
			}
			Assert::IsTrue(waitUntil([&] { return PrepositionLateCount(host.StatusText()) > before; }),
				L"late pre-position counter must increment within bounded wait");
			const std::string status = host.StatusText();
			Logger::WriteMessage((status + "\n").c_str());
			const unsigned long long after = PrepositionLateCount(status);
			Assert::IsTrue(status.find("pre-position late") != std::string::npos,
				(L"the Dynamic Drive status shows the late pre-position: " + std::wstring(status.begin(), status.end())).c_str());
			Assert::IsTrue(after > before, L"the late counter increments on a cut nearer than the CNTR latency");

			// 2) Negative control (SetLookaheadDepth(8), 133.3 ms > cntr_latency_ms 80 ms): CNTR pre-positions on time with zero late increment.
			int contrastSendsBeforeDeep = 0;
			for (uint64_t s = end1 + 1; s <= end2; ++s)
			{
				module->SubmitMeasurement(rawFor(s), s);
				module->SetLookaheadDepth(8);
				module->BeginFrameAt(s, s * periodMs, fps);
				if (s == cut2 - 20)
				{
					Assert::IsTrue(waitUntil([&]
					{
						const DriverStatus st = module->ProjectorStatus();
						return !st.busy && !st.contrastBusy && projector->light <= 60 && projector->contrast == 50;
					}), L"black floor LPW1 and CNTR 50 writes must flush before deep-queue cut");
					contrastSendsBeforeDeep = module->ProjectorStatus().contrastSends;
				}
			}
			Assert::IsTrue(waitUntil([&] { return module->ProjectorStatus().contrastSends > contrastSendsBeforeDeep; }),
				L"deep queue (depth 8) must still pre-position CNTR for the bright cut");
			const unsigned long long afterDeep = PrepositionLateCount(host.StatusText());
			Assert::AreEqual(after, afterDeep,
				L"negative control: SetLookaheadDepth(8) covers cntr_latency_ms and must not increment pre-position late");
			hostStop.Stop();
		}
	};
}
