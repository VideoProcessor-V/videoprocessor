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

#include <VP-V/modules/drive/led_compensation/LedController.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>

#include <VP-V/tests/support/LedDriveTestSupport.h>

#include <algorithm>
#include <cmath>
#include <string>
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
							const int expected = SmallestCovering(need);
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
					for (const double biasPct : { 3.0, 20.0 })
					{
						const NeedRun run = RunCut(fps, dump, biasPct);
						Logger::WriteMessage((run.trace + L"\n").c_str());
						const std::wstring both = run.trace + L" | unbiased " + reference.trace;
						Assert::IsTrue(run.started && run.recoveryStarted && run.recovered, both.c_str());
						Assert::AreEqual(reference.assist.size(), run.assist.size(), both.c_str());
						bool inFadeUp = true;
						for (size_t i = 0; i < run.assist.size(); ++i)
						{
							const std::wstring at = L"frame " + std::to_wstring(i) + L" after the cut: " + both;
							Assert::IsTrue(run.assist[i] <= reference.assist[i], (L"CNTR asked above the need, " + at).c_str());
							Assert::IsTrue(run.written[i] <= reference.written[i], (L"CNTR written above the need, " + at).c_str());
							if (i > 0 && inFadeUp)
								Assert::IsTrue(run.assist[i] <= run.assist[i - 1], (L"CNTR rose during the fade-up, " + at).c_str());
							if (i > 0 && run.recovering[i - 1] && !run.recovering[i])
								inFadeUp = false;
						}
						Assert::AreEqual(reference.final, run.final, (L"ends at the need, " + both).c_str());
						Assert::AreEqual(reference.projector, run.projector, (L"the projector ends at the need, " + both).c_str());
					}
				}
		}
	};
}
