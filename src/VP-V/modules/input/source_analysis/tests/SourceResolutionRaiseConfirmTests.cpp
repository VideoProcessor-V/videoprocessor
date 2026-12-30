// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <CppUnitTest.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionDetector.h>

#include <cmath>
#include <cstdint>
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

		// Alternating higher non-native readings (0.667 -> 0.750 -> 0.667, and 0.667 -> 0.750 -> 0.800)
		// must confirm cleanly without stalling raiseAgreeCount, and unconfirmed spikes must NOT be
		// pushed into Tracker::window / EvidenceSeconds() prematurely.
		TEST_METHOD(F36_AlternatingHigherNonNativeReadingsConfirmWithoutStallingAndDeferWindowEvidence)
		{
			SourceResolution::Tracker::Settings s;
			s.minimumShots = 1;
			s.minimumSeconds = 2.0;
			s.latchFixes = true;

			// Case 1: 0.667 -> 0.750 -> 0.667 (alternates back to pending lower bound).
			{
				SourceResolution::Tracker t(s);
				int idx = 0;
				double now = 0.0;
				EstablishDeclared(t, 0.5, idx, now);
				const double evBefore = t.EvidenceSeconds();

				t.Update(MakeReading(0.667, idx++), now);
				now += 0.5;
				Assert::AreEqual(0.5, t.Ratio(), 1e-6, L"First spike 0.667 must not raise.");
				Assert::AreEqual(evBefore, t.EvidenceSeconds(), 1e-9,
					L"Unconfirmed first spike 0.667 must NOT be pushed into window/evidence.");

				t.Update(MakeReading(0.750, idx++), now);
				now += 0.5;
				Assert::AreEqual(0.5, t.Ratio(), 1e-6, L"Second alternating spike 0.750 must not raise.");
				Assert::AreEqual(evBefore, t.EvidenceSeconds(), 1e-9,
					L"Unconfirmed alternating spike 0.750 must NOT be pushed into window/evidence.");

				t.Update(MakeReading(0.667, idx++), now);
				Assert::AreEqual(0.667, t.Ratio(), 1e-6,
					L"0.667 -> 0.750 -> 0.667 must confirm cleanly at 0.667 without stalling.");
				Assert::IsTrue(t.EvidenceSeconds() > evBefore,
					L"Confirmed 3rd reading must advance window/evidence.");
			}

			// Case 2: 0.667 -> 0.750 -> 0.800 (strictly distinct 3rd higher non-native reading).
			{
				SourceResolution::Tracker t(s);
				int idx = 0;
				double now = 0.0;
				EstablishDeclared(t, 0.5, idx, now);
				const double evBefore = t.EvidenceSeconds();

				t.Update(MakeReading(0.667, idx++), now);
				now += 0.5;
				Assert::AreEqual(0.5, t.Ratio(), 1e-6);
				Assert::AreEqual(evBefore, t.EvidenceSeconds(), 1e-9);

				t.Update(MakeReading(0.750, idx++), now);
				now += 0.5;
				Assert::AreEqual(0.5, t.Ratio(), 1e-6);
				Assert::AreEqual(evBefore, t.EvidenceSeconds(), 1e-9);

				t.Update(MakeReading(0.800, idx++), now);
				Assert::AreEqual(0.667, t.Ratio(), 1e-6,
					L"0.667 -> 0.750 -> 0.800 must confirm conservative lower bound 0.667 without stalling.");
				Assert::IsTrue(t.EvidenceSeconds() > evBefore,
					L"Confirmed 3rd reading must advance window/evidence.");
			}
		}

		// L11 false-positive negative control: two stray higher non-native spikes (0.67) 99 s apart
		// MUST NOT falsely raise declared ratio to 0.67.
		//   - Part A (no intervening frames, dt = 99.0 s > maximumGapSeconds): Tracker::Update calls
		//     Discontinuity("gap"), resetting raiseAgreeCount/raisePendingRatio and disengaging declared to 1.0.
		//   - Part B (continuous 0.5 stream at 1.0 s cadence between spikes): no discontinuity fires, and
		//     the intervening 0.5 readings reset raiseAgreeCount so declared stays 0.5.
		TEST_METHOD(F36_TwoStraySpikesNinetyNineSecondsApartDoNotRaise)
		{
			SourceResolution::Tracker::Settings s;
			s.minimumShots = 1;
			s.minimumSeconds = 2.0;
			s.latchFixes = true;

			// Part A: no intervening frames -> gap discontinuity disengages to native (1.0), not 0.67.
			{
				SourceResolution::Tracker t(s);
				int idx = 0;
				double now = 0.0;
				EstablishDeclared(t, 0.5, idx, now);

				t.Update(MakeReading(0.67, idx++), now);   // t = 3.0 s
				Assert::AreEqual(0.5, t.Ratio(), 1e-6, L"First stray spike must not raise.");

				now += 99.0;                               // t = 102.0 s (> maximumGapSeconds = 2.0 s)
				t.Update(MakeReading(0.67, idx++), now);
				Assert::AreEqual(std::string("gap"), t.LastDiscontinuity(),
					L"99 s gap without frames must trigger Discontinuity(\"gap\").");
				Assert::AreEqual(1.0, t.Ratio(), 1e-6,
					L"Gap discontinuity must disengage declared to native (1.0), not raise to 0.67.");
			}

			// Part B: intervening 0.5 frames every 1.0 s keep stream continuous -> declared remains 0.5, no false raise.
			{
				SourceResolution::Tracker t(s);
				int idx = 0;
				double now = 0.0;
				EstablishDeclared(t, 0.5, idx, now);
				const unsigned long long discBefore = t.Discontinuities();

				t.Update(MakeReading(0.67, idx++), now);   // t = 3.0 s
				Assert::AreEqual(0.5, t.Ratio(), 1e-6, L"First stray spike must not raise.");

				for (double ts = 4.0; ts <= 101.0; ts += 1.0)
					t.Update(MakeReading(0.5, idx++), ts);
				Assert::AreEqual(discBefore, t.Discontinuities(),
					L"Continuous 1.0 s cadence (<= maximumGapSeconds = 2.0 s) must not trigger a discontinuity.");

				t.Update(MakeReading(0.67, idx++), 102.0); // 99 s after first spike
				Assert::AreEqual(discBefore, t.Discontinuities(),
					L"Final 1.0 s step to t = 102.0 s must not trigger a discontinuity.");
				Assert::AreEqual(0.5, t.Ratio(), 1e-6,
					L"Two stray 0.67 spikes 99 s apart on a continuous 0.5 stream must NOT falsely raise.");
			}
		}

		// Real Analyse() -> ReadFrame() -> Tracker::Update() end-to-end test using synthetic 128x128 tiles
		// bilinearly upscaled from deterministic noise grids (range [0.35, 0.65] keeps sharpSteps == 0 and
		// stays > 4 decades above the 10-bit quantization floor).
		TEST_METHOD(RealAnalyseAndReadFrame_DriveNonNativeRaiseConfirmAndNativeImmediate)
		{
			auto nextUnit = [](uint32_t& state) -> float {
				state = state * 1664525u + 1013904223u;
				return 0.35f + 0.30f * (static_cast<float>(state >> 8) / static_cast<float>(0x01000000u));
			};
			auto makeUpscaledReading = [&](int srcSize, uint32_t seedBase, int idx) -> SourceResolution::FrameReading {
				constexpr int kTileN = 128;
				constexpr int kTileCount = 8;
				SourceResolution::Thresholds th;
				th.gridColumns = 4;
				std::vector<SourceResolution::Spectrum> tiles;
				tiles.reserve(kTileCount);
				std::vector<float> buf(static_cast<size_t>(kTileN) * static_cast<size_t>(kTileN), 0.5f);
				std::vector<float> base(static_cast<size_t>(srcSize) * static_cast<size_t>(srcSize), 0.5f);
				for (int tileIdx = 0; tileIdx < kTileCount; ++tileIdx)
				{
					uint32_t rng = seedBase + static_cast<uint32_t>(tileIdx * 7919 + idx * 104729);
					for (float& v : base)
						v = nextUnit(rng);
					if (srcSize == kTileN)
					{
						buf = base;
					}
					else
					{
						const float scale = static_cast<float>(srcSize) / static_cast<float>(kTileN);
						for (int y = 0; y < kTileN; ++y)
						{
							const float fy = (static_cast<float>(y) + 0.5f) * scale - 0.5f;
							const int y0 = (std::max)(0, (std::min)(srcSize - 1, static_cast<int>(std::floor(fy))));
							const int y1 = (std::max)(0, (std::min)(srcSize - 1, y0 + 1));
							const float wy = fy - std::floor(fy);
							for (int x = 0; x < kTileN; ++x)
							{
								const float fx = (static_cast<float>(x) + 0.5f) * scale - 0.5f;
								const int x0 = (std::max)(0, (std::min)(srcSize - 1, static_cast<int>(std::floor(fx))));
								const int x1 = (std::max)(0, (std::min)(srcSize - 1, x0 + 1));
								const float wx = fx - std::floor(fx);
								const float v00 = base[static_cast<size_t>(y0) * srcSize + x0];
								const float v01 = base[static_cast<size_t>(y0) * srcSize + x1];
								const float v10 = base[static_cast<size_t>(y1) * srcSize + x0];
								const float v11 = base[static_cast<size_t>(y1) * srcSize + x1];
								const float top = v00 + (v01 - v00) * wx;
								const float bot = v10 + (v11 - v10) * wx;
								buf[static_cast<size_t>(y) * kTileN + x] = top + (bot - top) * wy;
							}
						}
					}
					SourceResolution::Spectrum spec;
					Assert::IsTrue(SourceResolution::Analyse(buf.data(), kTileN, kTileN, spec, 1023),
						L"SourceResolution::Analyse must succeed on 128x128 tile.");
					tiles.push_back(std::move(spec));
				}
				SourceResolution::FrameReading r = SourceResolution::ReadFrame(tiles, th);
				// Ensure distinct signatures across distinct frames so frozen-frame dedup never drops a frame.
				r.signature += 0.001 * static_cast<double>(idx);
				return r;
			};

			// Sanity check real Analyse() + ReadFrame() detections before feeding Tracker.
			const SourceResolution::FrameReading nativeProbe = makeUpscaledReading(128, 1001u, 0);
			Assert::IsTrue(nativeProbe.informative(), L"Native real tile reading must be informative.");
			Assert::AreEqual(1.0, nativeProbe.ratio, 0.01, L"Native real tile reading must detect ratio == 1.0.");

			SourceResolution::Tracker::Settings s;
			s.minimumShots = 1;
			s.minimumSeconds = 2.0;
			s.latchFixes = true;
			SourceResolution::Tracker tracker(s);

			double now = 0.0;
			for (int i = 0; i < 6; ++i)
			{
				const SourceResolution::FrameReading rHalf = makeUpscaledReading(64, 2003u, i);
				Assert::IsTrue(rHalf.informative(), L"2x upscaled real tile reading must be informative.");
				Assert::AreEqual(0.5, rHalf.ratio, 0.04, L"2x upscaled real tile reading must detect ~0.5.");
				tracker.Update(rHalf, now);
				now += 0.5;
			}
			Assert::AreEqual(0.5, tracker.Ratio(), 0.04,
				L"Real Analyse/ReadFrame 2x upscaled readings must establish declared ~0.5.");

			// Real 1.5x upscaled reading (~0.664): first frame waits for confirmation.
			const SourceResolution::FrameReading rUp1 = makeUpscaledReading(85, 4001u, 10);
			Assert::IsTrue(rUp1.informative(), L"1.5x upscaled real tile reading #1 must be informative.");
			Assert::AreEqual(85.0 / 128.0, rUp1.ratio, 0.04, L"1.5x upscaled real tile reading #1 must detect ~0.664.");
			const double evBeforeRaise = tracker.EvidenceSeconds();
			tracker.Update(rUp1, now);
			now += 0.5;
			Assert::AreEqual(0.5, tracker.Ratio(), 0.04,
				L"Single real 1.5x upscaled frame must NOT immediately raise declared ratio.");
			Assert::AreEqual(evBeforeRaise, tracker.EvidenceSeconds(), 1e-9,
				L"Unconfirmed real 1.5x spike must NOT advance window/evidence.");

			// Second agreeing real 1.5x upscaled reading confirms the raise.
			const SourceResolution::FrameReading rUp2 = makeUpscaledReading(85, 5003u, 11);
			Assert::IsTrue(rUp2.informative(), L"1.5x upscaled real tile reading #2 must be informative.");
			Assert::AreEqual(85.0 / 128.0, rUp2.ratio, 0.04, L"1.5x upscaled real tile reading #2 must detect ~0.664.");
			tracker.Update(rUp2, now);
			now += 0.5;
			Assert::AreEqual(85.0 / 128.0, tracker.Ratio(), 0.04,
				L"Two agreeing real 1.5x upscaled readings must confirm raise to ~0.664.");

			// Real native frame raises immediately to 1.0.
			const SourceResolution::FrameReading rNative = makeUpscaledReading(128, 6007u, 12);
			tracker.Update(rNative, now);
			Assert::AreEqual(1.0, tracker.Ratio(), 0.01,
				L"Real native Analyse/ReadFrame reading must raise immediately to 1.0.");
		}

		// L5: When a non-native raise confirms at a conservative lower bound (e.g. 0.667 from 0.667 -> 0.750 -> 0.800
		// or 0.667 -> 0.750 -> 0.667), Tracker recomputes DetailAbove at the confirmed ratio rather than the raw higher
		// reading, keeping ReferenceDetail aligned with the actual declared cutoff.
		TEST_METHOD(L5_DetailAboveRecomputedAtConfirmedLowerBoundRatio)
		{
			auto makeSpecReading = [](double ratio, int idx, double kneeFreq) -> SourceResolution::FrameReading {
				SourceResolution::FrameReading r = MakeReading(ratio, idx);
				r.verticalPower.assign(65, 1e-6);
				r.horizontalPower.assign(65, 1e-6);
				const int kneeBin = static_cast<int>(std::floor(kneeFreq * 64.0));
				for (int b = 1; b <= 64; ++b)
				{
					// Sharp roll-off right at kneeBin so DetailAbove(0.667) differs unmistakably from DetailAbove(0.750).
					const double p = (b <= kneeBin) ? 1.0 : 1e-3;
					r.verticalPower[static_cast<size_t>(b)] = p;
					r.horizontalPower[static_cast<size_t>(b)] = p;
				}
				return r;
			};

			// Knee at 0.86 (bin 55 of 64): sits inside DetailAbove's above-band [50..62] for 0.667,
			// but below the above-band [56..62] for 0.750 and [59..62] for 0.800.
			const SourceResolution::FrameReading probe = makeSpecReading(0.800, 100, 0.86);
			const double dAt0667 = SourceResolution::DetailAbove(probe, 0.667);
			const double dAt0750 = SourceResolution::DetailAbove(probe, 0.750);
			const double dAt0800 = SourceResolution::DetailAbove(probe, 0.800);
			Assert::IsTrue(std::isfinite(dAt0667) && std::isfinite(dAt0750) && std::isfinite(dAt0800));
			Assert::IsTrue(std::fabs(dAt0667 - dAt0750) > 0.1 && std::fabs(dAt0667 - dAt0800) > 0.1,
				L"L5 precondition: DetailAbove at confirmed 0.667 must differ materially from raw 0.750 / 0.800");

			SourceResolution::Tracker::Settings s;
			s.minimumShots = 1;
			s.minimumSeconds = 2.0;
			s.latchFixes = true;

			SourceResolution::Tracker t(s);
			int idx = 0;
			double now = 0.0;
			EstablishDeclared(t, 0.5, idx, now);

			t.Update(makeSpecReading(0.667, idx++, 0.86), now);
			now += 0.5;
			t.Update(makeSpecReading(0.750, idx++, 0.86), now);
			now += 0.5;
			t.Update(makeSpecReading(0.800, idx++, 0.86), now);
			Assert::AreEqual(0.667, t.Ratio(), 1e-6,
				L"L5: 0.667 -> 0.750 -> 0.800 confirms cleanly at conservative lower bound 0.667");
			// H1/L5 discriminating assertions: pre-fix stored raw ratio (0.800) and raw DetailAbove(0.800),
			// leaving ReferenceDetail(0.667) == +infinity and ReferenceDetail(0.800) finite.
			Assert::AreEqual(dAt0667, t.ReferenceDetail(0.667), 1e-6,
				L"L5: window must record confirmed ratio 0.667 with DetailAbove recomputed at 0.667");
			Assert::IsTrue(std::isinf(t.ReferenceDetail(0.800)),
				L"L5: raw unconfirmed ratio 0.800 must NOT be pushed into window/ReferenceDetail");
		}
	};
}
