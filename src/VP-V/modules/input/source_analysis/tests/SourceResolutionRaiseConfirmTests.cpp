// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <CppUnitTest.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionDetector.h>

#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SourceResolutionRaiseConfirmTestsNs
{
	// Distinct signature per frame index so Tracker::Update's frozen-frame deduplication never drops frames.
	SourceResolution::FrameReading MakeReading(double ratio, int idx, double coherence = 0.95)
	{
		SourceResolution::FrameReading r;
		r.tiles = 12;
		r.informativeTiles = 12;
		r.ratio = ratio;
		r.ratioV = ratio;
		r.ratioH = ratio;
		r.vertical.ratio = ratio;
		r.vertical.coherence = coherence;
		r.horizontal.ratio = ratio;
		r.horizontal.coherence = coherence;
		r.mean = 0.4;
		r.signature = 0.40 + 0.001 * static_cast<double>(idx);
		r.contrast = 0.5;
		return r;
	}

	// Build a reading with a distinct orthogonal 16-element quadrant pattern per shotIndex (0, 1, 2)
	// so PatternChange detects clean cuts between shots under latchFixes = true, cutFixes = false.
	SourceResolution::FrameReading MakeShotReading(double ratio, int shotIndex, int idx)
	{
		SourceResolution::FrameReading r = MakeReading(ratio, idx);
		const double baseMean = 0.30 + 0.25 * static_cast<double>(shotIndex % 3);
		r.mean = baseMean;
		r.pattern.resize(16);
		r.patternFlat.assign(16, 0);
		for (int i = 0; i < 16; ++i)
		{
			const int bit = (shotIndex == 0) ? (i & 1) : (shotIndex == 1) ? ((i >> 1) & 1) : ((i >> 2) & 1);
			r.pattern[static_cast<size_t>(i)] = baseMean + (bit == 0 ? 0.15 : -0.15);
		}
		return r;
	}

	void EstablishDeclared(SourceResolution::Tracker& tracker, double ratio, int& idx, double& t)
	{
		for (int i = 0; i < 6; ++i)
		{
			tracker.Update(MakeReading(ratio, idx++), t);
			t += 0.5;
		}
		Assert::AreEqual(ratio, tracker.Ratio(), 0.01,
			L"Baseline declared ratio must be established before testing raise confirmation.");
	}

	TEST_CLASS(SourceResolutionRaiseConfirmTests)
	{
	public:
		TEST_METHOD(NonNativeRaiseRequiresTwoAgreeingReadingsAndNativeRaisesImmediately)
		{
			SourceResolution::Tracker::Settings s;
			s.minimumShots = 1;
			s.minimumSeconds = 2.0;
			s.latchFixes = true;
			SourceResolution::Tracker t(s);

			int idx = 0;
			double now = 0.0;
			EstablishDeclared(t, 0.5, idx, now);

			// Single non-native higher reading (0.67) must NOT immediately raise declared.
			t.Update(MakeReading(0.67, idx++), now);
			now += 0.5;
			Assert::AreEqual(0.5, t.Ratio(), 0.01,
				L"Single non-native higher reading must wait for confirmation.");

			// Second agreeing higher reading confirms the raise.
			t.Update(MakeReading(0.67, idx++), now);
			now += 0.5;
			Assert::AreEqual(0.67, t.Ratio(), 0.01,
				L"Two agreeing higher readings must confirm non-native raise.");

			// Negative control / native safety: native reading (1.0 >= nativeAbove) still raises immediately.
			t.Update(MakeReading(1.0, idx++), now);
			Assert::AreEqual(1.0, t.Ratio(), 0.01,
				L"Native reading must still raise immediately without waiting for a second frame.");
		}

		TEST_METHOD(F36_RaiseConfirmEdgeCases)
		{
			SourceResolution::Tracker::Settings s;
			s.minimumShots = 1;
			s.minimumSeconds = 2.0;
			s.latchFixes = true;

			// (a) Non-consecutive spikes (0.67 -> 0.50 -> 0.67) must reset pending confirmation and NOT raise.
			{
				SourceResolution::Tracker t(s);
				int idx = 0;
				double now = 0.0;
				EstablishDeclared(t, 0.5, idx, now);

				t.Update(MakeReading(0.67, idx++), now);
				now += 0.5;
				Assert::AreEqual(0.5, t.Ratio(), 0.01, L"First spike 0.67 must not raise.");

				t.Update(MakeReading(0.50, idx++), now);
				now += 0.5;
				Assert::AreEqual(0.5, t.Ratio(), 0.01, L"Intervening 0.50 must clear pending raise.");

				t.Update(MakeReading(0.67, idx++), now);
				Assert::AreEqual(0.5, t.Ratio(), 0.01,
					L"Non-consecutive second 0.67 after 0.50 must NOT confirm a raise.");
			}

			// (b) Two consecutive disagreeing readings (0.60 -> 0.75, gap 0.15 > tolerance 0.03) must NOT raise on 2nd reading.
			{
				SourceResolution::Tracker t(s);
				int idx = 0;
				double now = 0.0;
				EstablishDeclared(t, 0.5, idx, now);

				t.Update(MakeReading(0.60, idx++), now);
				now += 0.5;
				Assert::AreEqual(0.5, t.Ratio(), 0.01);

				t.Update(MakeReading(0.75, idx++), now);
				Assert::AreEqual(0.5, t.Ratio(), 0.01,
					L"Disagreeing consecutive readings (0.60 -> 0.75) must NOT raise on the 2nd reading.");
			}

			// (c) Two agreeing readings within tolerance (0.68 -> 0.66) must conservatively declare min(0.68, 0.66) == 0.66.
			{
				SourceResolution::Tracker t(s);
				int idx = 0;
				double now = 0.0;
				EstablishDeclared(t, 0.5, idx, now);

				t.Update(MakeReading(0.68, idx++), now);
				now += 0.5;
				Assert::AreEqual(0.5, t.Ratio(), 0.01);

				t.Update(MakeReading(0.66, idx++), now);
				Assert::AreEqual(0.66, t.Ratio(), 1e-6,
					L"Agreeing pair (0.68 -> 0.66) must declare min(0.68, 0.66) == 0.66.");
			}
		}

		TEST_METHOD(F170_ShotEvidenceShareRequiresHalfMinimumSecondsBehaviorally)
		{
			// Verify defaults match the F170 contract (10 s, or 3 shots with at least 5 s).
			SourceResolution::Tracker::Settings defaults;
			Assert::AreEqual(0.5, defaults.shotEvidenceShare, 1e-9,
				L"F170: shotEvidenceShare default must be 0.5 (5 s for 10 s minimum).");
			Assert::AreEqual(10.0, defaults.minimumSeconds, 1e-9);
			Assert::AreEqual(3, defaults.minimumShots);

			// Build the exact same 3-shot sequence spanning 3.0 s (< 5.0 s):
			// t = 0.0, 0.5 (shot 0); t = 1.0, 1.5 (shot 1); t = 2.0, 2.5, 3.0 (shot 2).
			struct FrameStep { int shot; double seconds; };
			const FrameStep shortSeq[] = {
				{ 0, 0.0 }, { 0, 0.5 },
				{ 1, 1.0 }, { 1, 1.5 },
				{ 2, 2.0 }, { 2, 2.5 }, { 2, 3.0 },
			};

			// Negative control: with shotEvidenceShare = 0.0 on the exact same < 5.0 s 3-shot sequence,
			// the tracker declares 0.5 early as soon as 3 shots are reached.
			SourceResolution::Tracker::Settings naiveSettings;
			naiveSettings.latchFixes = true;
			naiveSettings.cutFixes = false;
			naiveSettings.minimumShots = 3;
			naiveSettings.minimumSeconds = 10.0;
			naiveSettings.shotEvidenceShare = 0.0;
			SourceResolution::Tracker naive(naiveSettings);
			int naiveIdx = 0;
			for (const FrameStep& st : shortSeq)
				naive.Update(MakeShotReading(0.5, st.shot, naiveIdx++), st.seconds);
			Assert::IsTrue(naive.Shots() >= 3, L"Negative control must observe >= 3 distinct shots.");
			Assert::AreEqual(0.5, naive.Ratio(), 0.01,
				L"Negative control (shotEvidenceShare = 0.0) must declare early before 5.0 s.");

			// Protected behavior: shotEvidenceShare = 0.5 holds at native (1.0) despite >= 3 shots at 3.0 s.
			SourceResolution::Tracker::Settings gatedSettings;
			gatedSettings.latchFixes = true;
			gatedSettings.cutFixes = false;
			gatedSettings.minimumShots = 3;
			gatedSettings.minimumSeconds = 10.0;
			gatedSettings.shotEvidenceShare = 0.5;
			SourceResolution::Tracker t(gatedSettings);
			int idx = 0;
			for (const FrameStep& st : shortSeq)
				t.Update(MakeShotReading(0.5, st.shot, idx++), st.seconds);
			Assert::IsTrue(t.Shots() >= 3, L"Protected tracker must observe >= 3 distinct shots in 3.0 s.");
			Assert::AreEqual(1.0, t.Ratio(), 1e-6,
				L"F170: 3 shots in 3.0 s (< 5.0 s) must NOT declare below native while shotEvidenceShare = 0.5.");

			// Advance past 5.0 s while staying strictly below minimumSeconds (10.0 s): must declare 0.5.
			t.Update(MakeShotReading(0.5, 2, idx++), 3.5);
			t.Update(MakeShotReading(0.5, 2, idx++), 4.0);
			t.Update(MakeShotReading(0.5, 2, idx++), 4.5);
			Assert::AreEqual(1.0, t.Ratio(), 1e-6, L"At 4.5 s (< 5.0 s) tracker must still hold native.");

			t.Update(MakeShotReading(0.5, 2, idx++), 5.0);
			t.Update(MakeShotReading(0.5, 2, idx++), 5.5);
			Assert::IsTrue(t.EvidenceSeconds() > 5.0 && t.EvidenceSeconds() < 10.0,
				L"Evidence time must lie between 5.0 s and 10.0 s.");
			Assert::AreEqual(0.5, t.Ratio(), 0.01,
				L"F170: once >= 3 shots AND >= 5.0 s evidence are reached (< 10.0 s), tracker must declare 0.5.");
		}
	};
}
