#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/tests/support/HardwarePrerequisites.h>

// newlldv repurposed (owner decision 2026-10-17): BT.2020 + no HDR InfoFrame
// + 10/12-bit is treated as PQ for LLDV and HDR10, with a picture-statistics
// SDR veto. These tests own the state machine, the veto statistics and the
// cut detector. PQ material is synthetic (no PQ masters on the laptop): SDR
// scenes are re-encoded through an SDR-to-PQ expansion, the approach of the
// design study (scratchpad hdrdetect, programme_sim.py / variants.py).
// HdrInferenceRealClipVeto runs on the D:\hfr SDR clips when
// VP_TEST_REAL_FOOTAGE names that folder; otherwise it logs and passes.

#include <VP-V/core/lib/AviInfoFrameColorimetry.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/input/signal/HdrInference.h>
#include <VP-V/modules/input/signal/HdrVetoCaptureGate.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <RendererProfileConfig.h>
#include <VideoState.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	constexpr int COLUMNS = 160;
	constexpr int ROWS = 90;

	HdrInferenceSignal Signal(int bitDepth, uint64_t key = 1)
	{
		HdrInferenceSignal signal;
		signal.enabled = true;
		signal.valid = true;
		signal.colorspace = ColorSpace::BT_2020;
		signal.eotf = EOTF::SDR;
		signal.hdrInfoFrame = false;
		signal.bitDepth = bitDepth;
		signal.signalKey = key;
		return signal;
	}

	// LLDV as a capture card reports it: BT.2020 + SDR, no DRM, 12-bit.
	HdrInferenceSignal LldvSignal() { return Signal(12, 0x1111); }
	// HDR10 behind an HDFury Integral 2 with its HDR toggle off: the DRM
	// InfoFrame is dropped, the AVI InfoFrame still says BT.2020; 10-bit.
	HdrInferenceSignal Hdr10FlagDroppedSignal() { return Signal(10, 0x2222); }

	HdrInferenceTracker InferredTracker(const HdrInferenceSignal& signal,
		uint64_t& now)
	{
		HdrInferenceTracker tracker;
		tracker.OnSignal(signal, now);
		now += 1500;
		tracker.OnSignal(signal, now);
		Assert::IsTrue(tracker.IsInferredPq());
		return tracker;
	}

	HdrPictureObservation Picture(bool sdrEvidence, bool cut = false)
	{
		HdrPictureObservation picture;
		picture.measured = true;
		picture.activePicture = true;
		picture.sdrEvidence = sdrEvidence;
		picture.cut = cut;
		return picture;
	}

	// Feeds one shot of `ms` at 20 Hz; the first picture carries the cut.
	HdrInferenceEvent Shot(HdrInferenceTracker& tracker, uint64_t& now,
		uint64_t ms, bool sdrEvidence, bool leadingCut = true)
	{
		HdrInferenceEvent last = HdrInferenceEvent::None;
		for (uint64_t t = 0; t < ms; t += 50)
		{
			const HdrInferenceUpdate update = tracker.OnPicture(
				Picture(sdrEvidence, leadingCut && t == 0), now);
			if (update.event != HdrInferenceEvent::None)
				last = update.event;
			now += 50;
			if (tracker.State() == HdrInferenceState::VetoedSdr)
				break;
		}
		return last;
	}

	// --- synthetic scenes (luma only, limited 10-bit codes) ---------------

	double PqOetf(double nits)
	{
		const double m1 = 2610.0 / 16384.0, m2 = 2523.0 / 32.0;
		const double c1 = 3424.0 / 4096.0, c2 = 2413.0 / 128.0, c3 = 2392.0 / 128.0;
		const double y = std::pow(std::min(std::max(nits / 10000.0, 0.0), 1.0), m1);
		return std::pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
	}

	// SDR linear (1 = diffuse white) -> nits, stretching above a 0.7 knee so
	// SDR white reaches `peak` (variants.py expand()).
	double Expand(double linear, double whiteNits, double peakNits)
	{
		const double knee = 0.7;
		const double f1 = peakNits / whiteNits;
		const double out = linear < knee ? linear :
			knee + (linear - knee) * (f1 - knee) / (1.0 - knee);
		return out * whiteNits;
	}

	uint16_t SdrCode(double linear)
	{
		const double v = std::pow(std::min(std::max(linear, 0.0), 1.0), 1.0 / 2.4);
		return static_cast<uint16_t>(std::lround(64.0 + 876.0 * v));
	}

	uint16_t PqCode(double nits)
	{
		return static_cast<uint16_t>(std::lround(64.0 + 876.0 * PqOetf(nits)));
	}

	// Scene linear light: a smooth gradient with texture and a few small
	// specular highlights (clip to SDR white). `exposure` scales it.
	std::vector<double> SceneLinear(uint32_t seed, double exposure,
		double highlightArea, int shift = 0, int letterboxRows = 0)
	{
		std::mt19937 random(seed);
		std::uniform_real_distribution<double> unit(0.0, 1.0);
		const double base = 0.05 + 0.3 * unit(random);
		const double gx = unit(random) * 0.4, gy = unit(random) * 0.4;
		const double fx = 2.0 + 6.0 * unit(random), fy = 2.0 + 6.0 * unit(random);
		std::vector<double> linear(static_cast<size_t>(COLUMNS) * ROWS);
		for (int y = 0; y < ROWS; ++y)
			for (int x = 0; x < COLUMNS; ++x)
			{
				const double u = static_cast<double>(x + shift) / COLUMNS;
				const double v = static_cast<double>(y) / ROWS;
				double value = base + gx * u + gy * v +
					0.08 * std::sin(fx * u * 6.283) * std::cos(fy * v * 6.283);
				linear[static_cast<size_t>(y) * COLUMNS + x] = std::max(0.0, value) * exposure;
			}
		const int highlights = static_cast<int>(highlightArea * COLUMNS * ROWS);
		for (int i = 0; i < highlights; ++i)
		{
			const int x = static_cast<int>(unit(random) * COLUMNS);
			const int y = letterboxRows + static_cast<int>(unit(random) * (ROWS - 2 * letterboxRows));
			linear[static_cast<size_t>(y) * COLUMNS + std::min(x + shift, COLUMNS - 1)] =
				1.5 + unit(random);
		}
		for (int y = 0; y < letterboxRows; ++y)
			for (int x = 0; x < COLUMNS; ++x)
			{
				linear[static_cast<size_t>(y) * COLUMNS + x] = 0.0;
				linear[static_cast<size_t>(ROWS - 1 - y) * COLUMNS + x] = 0.0;
			}
		return linear;
	}

	std::vector<uint16_t> SdrGrid(const std::vector<double>& linear)
	{
		std::vector<uint16_t> grid(linear.size());
		for (size_t i = 0; i < linear.size(); ++i)
			grid[i] = SdrCode(linear[i]);
		return grid;
	}

	std::vector<uint16_t> PqGrid(const std::vector<double>& linear,
		double whiteNits = 203.0, double peakNits = 1000.0)
	{
		std::vector<uint16_t> grid(linear.size());
		for (size_t i = 0; i < linear.size(); ++i)
			grid[i] = PqCode(Expand(std::min(linear[i], 1.0), whiteNits, peakNits));
		return grid;
	}

	HdrVetoFrameStats Measure(const std::vector<uint16_t>& grid)
	{
		return MeasureHdrVetoGrid(grid.data(), COLUMNS, ROWS);
	}
}

namespace Tests
{
	TEST_CLASS(HdrInferenceTests)
	{
	public:
		TEST_METHOD(EligibilityLldvAndHdr10FlagDroppedQualify)
		{
			Assert::IsTrue(EvaluateHdrInferenceEligibility(LldvSignal()).eligible);
			Assert::IsTrue(EvaluateHdrInferenceEligibility(Hdr10FlagDroppedSignal()).eligible);
		}

		TEST_METHOD(EligibilityNeverForTunnelBt709UnknownRealInfoFrameOr8Bit)
		{
			auto rejected = [](HdrInferenceSignal signal)
			{
				Assert::IsFalse(EvaluateHdrInferenceEligibility(signal).eligible);
				HdrInferenceTracker tracker;
				for (uint64_t now = 0; now <= 10000; now += 500)
					tracker.OnSignal(signal, now);
				Assert::IsFalse(tracker.IsInferredPq());
				Assert::IsFalse(tracker.IsCandidate());
			};
			HdrInferenceSignal s = Hdr10FlagDroppedSignal();
			s.dolbyVisionTunnel = true; rejected(s);
			s = Hdr10FlagDroppedSignal(); s.colorspace = ColorSpace::REC_709; rejected(s);
			s = Hdr10FlagDroppedSignal(); s.colorspace = ColorSpace::UNKNOWN; rejected(s);
			s = Hdr10FlagDroppedSignal(); s.colorspace = ColorSpace::P3_D65; rejected(s);
			s = Hdr10FlagDroppedSignal(); s.hdrInfoFrame = true; rejected(s);
			s = Hdr10FlagDroppedSignal(); s.eotf = EOTF::PQ; rejected(s);
			s = Hdr10FlagDroppedSignal(); s.eotf = EOTF::HLG; rejected(s);
			s = Hdr10FlagDroppedSignal(); s.bitDepth = 8; rejected(s);
			s = Hdr10FlagDroppedSignal(); s.bitDepth = 0; rejected(s);
			s = Hdr10FlagDroppedSignal(); s.valid = false; rejected(s);
			s = Hdr10FlagDroppedSignal(); s.enabled = false; rejected(s);
		}

		TEST_METHOD(PrecedenceExplicitSettingsOverrideInference)
		{
			// Explicit hdr_colorspace REC709 forbids the HDR10 reading.
			HdrInferenceSignal signal = Hdr10FlagDroppedSignal();
			signal.explicitSettingsForbid = true;
			const auto eligibility = EvaluateHdrInferenceEligibility(signal);
			Assert::IsFalse(eligibility.eligible);
			Assert::IsTrue(std::string(eligibility.reason).find("explicit") != std::string::npos);
			// Turning the explicit setting off returns to inference (a new epoch).
			HdrInferenceTracker tracker;
			tracker.OnSignal(signal, 0);
			Assert::IsFalse(tracker.IsCandidate());
			signal.explicitSettingsForbid = false;
			tracker.OnSignal(signal, 100);
			tracker.OnSignal(signal, 1600);
			Assert::IsTrue(tracker.IsInferredPq());
			// Profile metadata defaults used for the inferred path are sensible
			// for HDR10 tone mapping: libplacebo ignores MaxCLL/MaxFALL and
			// bounds by the mastering range, so 0.001..4000 never clips a
			// 1000- or 4000-nit grade and peak detection takes the scene level.
			const auto defaults = RendererProfileConfig::DefaultLldvMetadata(true);
			Assert::IsTrue(defaults.masteringMaxLuminance >= 4000.0);
			Assert::IsTrue(defaults.masteringMinLuminance > 0.0 &&
				defaults.masteringMinLuminance <= 0.005);
			Assert::IsTrue(defaults.maxCll >= 1000.0);
		}

		TEST_METHOD(FlagMissingSequencesInferPqForLldvAndHdr10)
		{
			for (const HdrInferenceSignal& signal :
				{ LldvSignal(), Hdr10FlagDroppedSignal() })
			{
				HdrInferenceTracker tracker;
				auto update = tracker.OnSignal(signal, 10000);
				Assert::IsTrue(update.event == HdrInferenceEvent::CandidateSeen);
				Assert::IsTrue(tracker.State() == HdrInferenceState::Waiting);
				Assert::IsFalse(update.effectiveChanged);
				update = tracker.OnTick(11499);
				Assert::IsFalse(tracker.IsInferredPq());
				update = tracker.OnTick(11500);
				Assert::IsTrue(update.event == HdrInferenceEvent::Inferred);
				Assert::IsTrue(update.effectiveChanged);
				Assert::IsTrue(tracker.IsInferredPq());
				Assert::IsTrue(tracker.WantsPictureStatistics());
				// The flag arriving later (a real HDR InfoFrame) ends inference.
				HdrInferenceSignal flagged = signal;
				flagged.hdrInfoFrame = true;
				flagged.eotf = EOTF::PQ;
				update = tracker.OnSignal(flagged, 12000);
				Assert::IsTrue(update.event == HdrInferenceEvent::Ended);
				Assert::IsTrue(update.effectiveChanged);
				Assert::IsFalse(tracker.IsInferredPq());
			}
		}

		TEST_METHOD(CandidateLostBeforeConfirmationNeverInfers)
		{
			HdrInferenceTracker tracker;
			const HdrInferenceSignal signal = Hdr10FlagDroppedSignal();
			tracker.OnSignal(signal, 0);
			HdrInferenceSignal menu = signal;
			menu.colorspace = ColorSpace::REC_709;
			const auto update = tracker.OnSignal(menu, 1000);
			Assert::IsTrue(update.event == HdrInferenceEvent::CandidateCleared);
			Assert::IsFalse(update.effectiveChanged);
			tracker.OnSignal(signal, 1200);
			tracker.OnSignal(signal, 2600);
			Assert::IsFalse(tracker.IsInferredPq());   // 1.4 s of the new candidate
			tracker.OnSignal(signal, 2700);
			Assert::IsTrue(tracker.IsInferredPq());
		}

		TEST_METHOD(SdrVetoReturnsToSdrOnlyAtACutAfterTwoShots)
		{
			uint64_t now = 0;
			HdrInferenceTracker tracker = InferredTracker(Hdr10FlagDroppedSignal(), now);
			// Shot 1: one second of SDR evidence. Counted, not armed.
			Assert::IsTrue(Shot(tracker, now, 1000, true) == HdrInferenceEvent::ShotEvidence);
			Assert::AreEqual(1u, tracker.ShotsWithEvidence());
			Assert::IsFalse(tracker.VetoArmed());
			// Shot 2: evidence arms the veto mid-shot, but PQ stays until a cut.
			Assert::IsTrue(Shot(tracker, now, 3000, true) == HdrInferenceEvent::VetoArmed);
			Assert::IsTrue(tracker.VetoArmed());
			Assert::IsTrue(tracker.IsInferredPq());
			// More pictures inside the same shot still do not flip.
			Shot(tracker, now, 2000, true, false);
			Assert::IsTrue(tracker.IsInferredPq());
			// The next cut flips.
			const auto update = tracker.OnPicture(Picture(false, true), now);
			Assert::IsTrue(update.event == HdrInferenceEvent::VetoAtCut);
			Assert::IsTrue(update.effectiveChanged);
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr);
			// F94: keep measuring in VetoedSdr so sustained HDR shots can disengage the veto.
			Assert::IsTrue(tracker.WantsPictureStatistics());
		}

		TEST_METHOD(SdrEvidenceInOneShotOrShortBurstsDoesNotVeto)
		{
			uint64_t now = 0;
			HdrInferenceTracker tracker = InferredTracker(LldvSignal(), now);
			// One long shot with evidence (under the no-cut interval).
			Shot(tracker, now, 15000, true);
			Assert::AreEqual(1u, tracker.ShotsWithEvidence());
			// Many shots with only 0.3 s of evidence each.
			for (int i = 0; i < 20; ++i)
			{
				Shot(tracker, now, 300, true);
				Shot(tracker, now, 2000, false, false);
			}
			Assert::AreEqual(1u, tracker.ShotsWithEvidence());
			Assert::IsTrue(tracker.IsInferredPq());
		}

		TEST_METHOD(PqProgrammeWithCutsNeverVetoes)
		{
			uint64_t now = 0;
			HdrInferenceTracker tracker = InferredTracker(Hdr10FlagDroppedSignal(), now);
			for (int shot = 0; shot < 100; ++shot)
				Shot(tracker, now, 3000, false);
			Assert::IsTrue(tracker.IsInferredPq());
			Assert::AreEqual(0u, tracker.ShotsWithEvidence());
		}

		TEST_METHOD(ArmedVetoWithoutACutSwitchesAfterTheFallbackInterval)
		{
			uint64_t now = 0;
			HdrInferenceTracker tracker = InferredTracker(Hdr10FlagDroppedSignal(), now);
			Shot(tracker, now, 1000, true);
			Shot(tracker, now, 1000, true);
			Assert::IsTrue(tracker.VetoArmed());
			const uint64_t armed = now - 500;   // armed 0.5 s into shot 2
			// No pictures and no cut (e.g. a frozen picture): the timer acts.
			Assert::IsTrue(tracker.OnTick(armed + 19000).event == HdrInferenceEvent::None);
			const auto update = tracker.OnTick(armed + 20100);
			Assert::IsTrue(update.event == HdrInferenceEvent::VetoWithoutCut);
			Assert::IsTrue(update.effectiveChanged);
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr);
		}

		// GEM-010 ([C]:134): the tick sources are unsigned 64-bit; "now - since" with an earlier "now" wraps to a huge
		// "elapsed" time. An earlier tick (a clock that stepped back, or a caller handing an older stamp) must not end a
		// suspension, confirm a candidate early, or add evidence time. Each case below fails on the unguarded subtraction.
		TEST_METHOD(EarlierTickNeverCountsAsElapsed)
		{
			// Suspended: an earlier tick is inside the window, not past it.
			{
				uint64_t now = 100000;
				const HdrInferenceSignal signal = LldvSignal();
				HdrInferenceTracker tracker = InferredTracker(signal, now);
				HdrInferenceSignal invalid = signal;
				invalid.valid = false;
				Assert::IsTrue(tracker.OnSignal(invalid, now).event == HdrInferenceEvent::Suspended);
				Assert::IsTrue(tracker.OnTick(1000).event == HdrInferenceEvent::None, L"an earlier tick does not end the suspension");
				Assert::IsTrue(tracker.State() == HdrInferenceState::Suspended);
				Assert::IsTrue(tracker.OnSignal(invalid, 1000).event == HdrInferenceEvent::None, L"nor does an earlier invalid notification");
				Assert::IsTrue(tracker.State() == HdrInferenceState::Suspended);
				// An eligible return stamped earlier is still inside the window: PQ resumes at once.
				Assert::IsTrue(tracker.OnSignal(signal, 1000).event == HdrInferenceEvent::NewEpoch);
				Assert::IsTrue(tracker.IsInferredPq());
				Assert::IsTrue(tracker.ResumedAfterGap());
			}
			// The window still runs out on a forward tick (the guard changes nothing for ordered ticks).
			{
				uint64_t now = 100000;
				const HdrInferenceSignal signal = LldvSignal();
				HdrInferenceTracker tracker = InferredTracker(signal, now);
				HdrInferenceSignal invalid = signal;
				invalid.valid = false;
				tracker.OnSignal(invalid, now);
				const uint64_t window = tracker.Options().resumeWindowMs;
				Assert::IsTrue(tracker.OnTick(now + window - 1).event == HdrInferenceEvent::None);
				Assert::IsTrue(tracker.OnTick(now + window).event == HdrInferenceEvent::Ended);
			}
			// Waiting: an earlier tick does not confirm the candidate.
			{
				HdrInferenceTracker tracker;
				Assert::IsTrue(tracker.OnSignal(LldvSignal(), 100000).event == HdrInferenceEvent::CandidateSeen);
				Assert::IsTrue(tracker.OnTick(10).event == HdrInferenceEvent::None, L"an earlier tick is not 'confirmMs elapsed'");
				Assert::IsFalse(tracker.IsInferredPq());
				Assert::IsTrue(tracker.State() == HdrInferenceState::Waiting);
				Assert::IsTrue(tracker.OnTick(101499).event == HdrInferenceEvent::None);
				Assert::IsTrue(tracker.OnTick(101500).event == HdrInferenceEvent::Inferred);
			}
			// Pictures: an earlier tick adds no evidence time (before the fix each added the 250 ms gap cap).
			{
				uint64_t now = 1000000;
				HdrInferenceTracker tracker = InferredTracker(Hdr10FlagDroppedSignal(), now);
				tracker.OnPicture(Picture(true), now);
				for (int k = 1; k <= 8; ++k)
					tracker.OnPicture(Picture(true), now - 1000u * k);
				Assert::AreEqual(0u, tracker.ShotsWithEvidence(), L"earlier stamps carry no SDR-evidence time");
				// Control: ordered pictures over 1 s do count a shot.
				uint64_t later = now;
				Shot(tracker, later, 1000, true, false);
				Assert::AreEqual(1u, tracker.ShotsWithEvidence());
			}
		}

		// GEM-010: the no-cut fallback timer ("armed with no cut: switch anyway after noCutFallbackMs") is measured from the
		// arming tick; a tick or picture stamped BEFORE the arming is not "20 s later" (the unguarded subtraction wrapped and
		// flipped to SDR at once). The fallback still fires at the real interval.
		TEST_METHOD(NoCutFallbackWaitsAfterAnEarlierTick)
		{
			uint64_t now = 0;
			HdrInferenceTracker tracker = InferredTracker(Hdr10FlagDroppedSignal(), now);
			Shot(tracker, now, 1000, true);
			Shot(tracker, now, 1000, true);
			Assert::IsTrue(tracker.VetoArmed());
			const uint64_t armed = now - 500;   // armed 0.5 s into shot 2
			Assert::IsTrue(armed > 1000);
			Assert::IsTrue(tracker.OnTick(100).event == HdrInferenceEvent::None, L"an earlier tick does not fire the fallback");
			Assert::IsTrue(tracker.State() == HdrInferenceState::InferredPq);
			Assert::IsTrue(tracker.VetoArmed());
			Assert::IsTrue(tracker.OnPicture(Picture(true), 100).event != HdrInferenceEvent::VetoWithoutCut, L"nor does an earlier picture");
			Assert::IsTrue(tracker.State() == HdrInferenceState::InferredPq);
			// The interval itself is unchanged.
			Assert::IsTrue(tracker.OnTick(armed + 19000).event == HdrInferenceEvent::None);
			const auto update = tracker.OnTick(armed + 20100);
			Assert::IsTrue(update.event == HdrInferenceEvent::VetoWithoutCut);
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr);
		}

		TEST_METHOD(StaticSdrShotArmsAndSwitchesWithoutACut)
		{
			// A static SDR menu sent as BT.2020: one uncut shot of evidence.
			uint64_t now = 0;
			HdrInferenceTracker tracker = InferredTracker(LldvSignal(), now);
			Shot(tracker, now, 20400, true);
			Assert::IsFalse(tracker.VetoArmed());
			Shot(tracker, now, 400, true, false);
			Assert::IsTrue(tracker.VetoArmed());
			Assert::IsTrue(tracker.IsInferredPq());
			Shot(tracker, now, 21000, true, false);
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr);
		}

		TEST_METHOD(AtMostOneFlipPerEpochAndANewEpochInfersAgain)
		{
			uint64_t now = 0;
			const HdrInferenceSignal signal = Hdr10FlagDroppedSignal();
			HdrInferenceTracker tracker = InferredTracker(signal, now);
			Shot(tracker, now, 1000, true);
			Shot(tracker, now, 1000, true);
			Shot(tracker, now, 1000, false);   // the cut flips
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr);
			Assert::AreEqual(1u, tracker.EpochFlips());
			const uint64_t epoch = tracker.Epoch();
			// Same signal: stays SDR; PQ-looking pictures cannot flip it back.
			for (int i = 0; i < 10; ++i)
			{
				tracker.OnSignal(signal, now);
				Shot(tracker, now, 3000, false);
				tracker.OnTick(now);
			}
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr);
			Assert::AreEqual(1u, tracker.EpochFlips());
			Assert::AreEqual(epoch, tracker.Epoch());
			// A change while eligible that also changes the colorimetry key is a new epoch: stabilise, then PQ.
			// (Owner HI-2 decision 12-05: a same-colorimetry epoch keeps the veto; here the Dolby VSIF now says LLDV.)
			HdrInferenceSignal changed = signal;
			changed.signalKey = 0x3333;
			changed.lldvIndicated = true;
			auto update = tracker.OnSignal(changed, now);
			Assert::IsTrue(update.event == HdrInferenceEvent::NewEpoch);
			Assert::AreEqual(epoch + 1, tracker.Epoch());
			Assert::IsTrue(tracker.State() == HdrInferenceState::Waiting);
			Assert::AreEqual(0u, tracker.EpochFlips());
			update = tracker.OnSignal(changed, now + 1500);
			Assert::IsTrue(update.effectiveChanged);
			Assert::IsTrue(tracker.IsInferredPq());
			// The signal leaving and returning is a new epoch too.
			HdrInferenceSignal invalid = changed;
			invalid.valid = false;
			tracker.OnSignal(invalid, now + 2000);
			tracker.OnSignal(changed, now + 2500);
			Assert::AreEqual(epoch + 2, tracker.Epoch());
		}

		// Bug hunt 37 S1: an HDMI re-sync (Apple TV match frame rate) drops the capture signal for
		// longer than the 1.5 s invalid-state grace. The PQ epoch is suspended, not ended, and
		// resumes at once when the signal returns eligible inside the window.
		TEST_METHOD(SignalGapSuspendsAndResumesPq)
		{
			uint64_t now = 0;
			HdrInferenceSignal signal = LldvSignal();
			HdrInferenceTracker tracker = InferredTracker(signal, now);
			Shot(tracker, now, 1000, true);
			Assert::AreEqual(1u, tracker.ShotsWithEvidence());
			const uint64_t epoch = tracker.Epoch();
			HdrInferenceSignal invalid = signal;
			invalid.valid = false;
			auto update = tracker.OnSignal(invalid, now);
			Assert::IsTrue(update.event == HdrInferenceEvent::Suspended);
			Assert::IsTrue(update.effectiveChanged);
			Assert::IsTrue(tracker.State() == HdrInferenceState::Suspended);
			Assert::IsFalse(tracker.IsInferredPq());
			Assert::IsFalse(tracker.WantsPictureStatistics());
			// Repeated invalid notifications and ticks inside the window change nothing.
			for (uint64_t t = 1000; t < 9000; t += 1000)
			{
				Assert::IsTrue(tracker.OnSignal(invalid, now + t).event == HdrInferenceEvent::None);
				Assert::IsTrue(tracker.OnTick(now + t).event == HdrInferenceEvent::None);
			}
			// Back at another rate (a new signal key) within the window: PQ at once, a new epoch,
			// fresh veto evidence. No stabilising pass through SDR.
			signal.signalKey = 0x5555;
			update = tracker.OnSignal(signal, now + 9000);
			Assert::IsTrue(update.event == HdrInferenceEvent::NewEpoch);
			Assert::IsTrue(update.effectiveChanged);
			Assert::IsTrue(tracker.IsInferredPq());
			Assert::IsTrue(tracker.ResumedAfterGap());
			Assert::AreEqual(epoch + 1, tracker.Epoch());
			Assert::AreEqual(0u, tracker.ShotsWithEvidence());
			// The same key returning resumes too, and the veto still works in the resumed epoch.
			tracker.OnSignal(invalid, now + 10000);
			Assert::IsTrue(tracker.OnSignal(signal, now + 12500).event == HdrInferenceEvent::NewEpoch);
			Assert::IsTrue(tracker.IsInferredPq());
			now += 12500;
			Shot(tracker, now, 1000, true);
			Shot(tracker, now, 1000, true);
			Shot(tracker, now, 1000, false);
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr);
		}

		TEST_METHOD(SignalGapLongerThanTheWindowOrIneligibleReturnEnds)
		{
			for (int variant = 0; variant < 4; ++variant)
			{
				uint64_t now = 0;
				const HdrInferenceSignal signal = Hdr10FlagDroppedSignal();
				HdrInferenceTracker tracker = InferredTracker(signal, now);
				HdrInferenceSignal invalid = signal;
				invalid.valid = false;
				Assert::IsTrue(tracker.OnSignal(invalid, now).event == HdrInferenceEvent::Suspended);
				const uint64_t window = tracker.Options().resumeWindowMs;
				if (variant == 0)
				{
					// The window runs out on a tick: ended; the return stabilises again.
					Assert::IsTrue(tracker.OnTick(now + window - 1).event == HdrInferenceEvent::None);
					const auto update = tracker.OnTick(now + window);
					Assert::IsTrue(update.event == HdrInferenceEvent::Ended);
					Assert::IsFalse(update.effectiveChanged);
					Assert::IsTrue(tracker.State() == HdrInferenceState::NotEligible);
					Assert::IsTrue(tracker.OnSignal(signal, now + window + 1).event == HdrInferenceEvent::CandidateSeen);
					Assert::IsFalse(tracker.IsInferredPq());
				}
				else if (variant == 1)
				{
					// The window runs out on an invalid notification.
					Assert::IsTrue(tracker.OnSignal(invalid, now + window).event == HdrInferenceEvent::Ended);
					Assert::IsTrue(tracker.State() == HdrInferenceState::NotEligible);
				}
				else if (variant == 2)
				{
					// Late return with no tick in between: stabilises from scratch, never PQ at once.
					const auto update = tracker.OnSignal(signal, now + window + 500);
					Assert::IsTrue(update.event == HdrInferenceEvent::CandidateSeen);
					Assert::IsTrue(tracker.State() == HdrInferenceState::Waiting);
					Assert::IsFalse(tracker.IsInferredPq());
				}
				else
				{
					// Back inside the window as real SDR (Rec.709): ended, not resumed.
					HdrInferenceSignal menu = signal;
					menu.colorspace = ColorSpace::REC_709;
					const auto update = tracker.OnSignal(menu, now + 2000);
					Assert::IsTrue(update.event == HdrInferenceEvent::Ended);
					Assert::IsFalse(update.effectiveChanged);
					Assert::IsTrue(tracker.State() == HdrInferenceState::NotEligible);
				}
			}
		}

		TEST_METHOD(SignalGapEndsAtOnceForTheOriginalHeuristicWindowZeroAndNonPqStates)
		{
			// Original heuristic (Bill's) and resumeWindowMs = 0: the gap ends the epoch as before.
			for (int variant = 0; variant < 2; ++variant)
			{
				HdrInferenceOptions options;
				if (variant == 0) options.originalHeuristic = true; else options.resumeWindowMs = 0;
				HdrInferenceTracker tracker;
				tracker.SetOptions(options);
				const HdrInferenceSignal signal = LldvSignal();
				tracker.OnSignal(signal, 0);
				tracker.OnSignal(signal, 1500);
				Assert::IsTrue(tracker.IsInferredPq());
				HdrInferenceSignal invalid = signal;
				invalid.valid = false;
				const auto update = tracker.OnSignal(invalid, 2000);
				Assert::IsTrue(update.event == HdrInferenceEvent::Ended);
				Assert::IsTrue(tracker.State() == HdrInferenceState::NotEligible);
				Assert::IsTrue(tracker.OnSignal(signal, 3000).event == HdrInferenceEvent::CandidateSeen);
			}
			// A waiting candidate is cleared by a gap as before (only PQ epochs are suspended).
			HdrInferenceTracker tracker;
			const HdrInferenceSignal signal = LldvSignal();
			tracker.OnSignal(signal, 0);
			HdrInferenceSignal invalid = signal;
			invalid.valid = false;
			Assert::IsTrue(tracker.OnSignal(invalid, 500).event == HdrInferenceEvent::CandidateCleared);
			// newlldv switched off while suspended: off, ended.
			tracker.OnSignal(signal, 1000);
			tracker.OnSignal(signal, 2500);
			Assert::IsTrue(tracker.OnSignal(invalid, 3000).event == HdrInferenceEvent::Suspended);
			HdrInferenceSignal off = invalid;
			off.enabled = false;
			Assert::IsTrue(tracker.OnSignal(off, 3500).event == HdrInferenceEvent::Ended);
			Assert::IsTrue(tracker.State() == HdrInferenceState::Off);
		}

		TEST_METHOD(ModeChangeDuringPqKeepsPqAndResetsVetoEvidence)
		{
			uint64_t now = 0;
			HdrInferenceSignal signal = LldvSignal();
			HdrInferenceTracker tracker = InferredTracker(signal, now);
			Shot(tracker, now, 1000, true);
			Assert::AreEqual(1u, tracker.ShotsWithEvidence());
			signal.signalKey = 0x4444;
			const auto update = tracker.OnSignal(signal, now);
			Assert::IsTrue(update.event == HdrInferenceEvent::NewEpoch);
			Assert::IsFalse(update.effectiveChanged);
			Assert::IsTrue(tracker.IsInferredPq());
			Assert::AreEqual(0u, tracker.ShotsWithEvidence());
		}

		TEST_METHOD(VetoSubSwitchOffKeepsPq)
		{
			uint64_t now = 0;
			HdrInferenceTracker tracker;
			HdrInferenceOptions options;
			options.sdrVeto = false;
			tracker.SetOptions(options);
			const HdrInferenceSignal signal = Hdr10FlagDroppedSignal();
			tracker.OnSignal(signal, now);
			now += 1500;
			tracker.OnSignal(signal, now);
			Assert::IsTrue(tracker.IsInferredPq());
			Assert::IsFalse(tracker.WantsPictureStatistics());
			for (int i = 0; i < 10; ++i)
				Shot(tracker, now, 2000, true);
			tracker.OnTick(now + 60000);
			Assert::IsTrue(tracker.IsInferredPq());
		}

		TEST_METHOD(VetoStatisticsSeparateSdrFromSyntheticPq)
		{
			int sdrEvidence = 0, pqEvidence = 0, scenes = 0;
			for (uint32_t seed = 1; seed <= 60; ++seed)
			{
				const auto linear = SceneLinear(seed, 1.0 + (seed % 3) * 0.6, 0.01);
				const auto sdr = Measure(SdrGrid(linear));
				Assert::IsTrue(sdr.activePicture);
				sdrEvidence += sdr.sdrEvidence ? 1 : 0;
				for (const auto& pq : { Measure(PqGrid(linear, 203.0, 1000.0)),
					Measure(PqGrid(linear, 100.0, 1000.0)),
					Measure(PqGrid(linear, 203.0, 4000.0)),
					Measure(PqGrid(linear, 400.0, 1000.0)) })
				{
					pqEvidence += pq.sdrEvidence ? 1 : 0;
					Assert::IsTrue(pq.p999 < 870);
				}
				++scenes;
			}
			// Every SDR scene with 1% clipped highlights is SDR evidence; no
			// PQ re-encoding of the same scenes is.
			Assert::AreEqual(scenes, sdrEvidence);
			Assert::AreEqual(0, pqEvidence);
		}

		// LS-IN-SRM HI-4 (red only; spec D:\codex\vp-handover\p3-audit\ls-in-srm-spec.md item 7). Tier: CPU.
		// A 10,000-nit PQ grade with speculars never arms the SDR veto; SDR in a BT.2020 container still does (negative control).
		// The scenes are VetoStatisticsSeparateSdrFromSyntheticPq's own (SceneLinear, the same 1% highlight share that makes every
		// SDR scene evidence). The PQ grade (fixed after blue's measurement: PqGrid's knee stretched EVERY clipped diffuse pixel to the
		// peak, so the exposure-1.6 / 2.2 PQ frames were pixel-identical to their SDR twins): the diffuse picture maps through the
		// BT.2408 reference white, nits = 203 x linear (linear 1 = 203 nits), with NO clip to the peak (a diffuse value above
		// reference white stays a few hundred nits, as graded HDR keeps headroom), and ONLY the designated speculars go to the PQ
		// ceiling (10,000 nits = code 940). The speculars are exactly SceneLinear's own highlight samples (the positions where the
		// scene with highlightArea 0.01 differs from the same seed with 0: SceneLinear draws the picture first, the highlights
		// after): 144 draws, i.e. 1% of the 14,400-sample grid less collisions, five times the 0.2% highFraction. The SDR twin is
		// unchanged (SdrGrid of the same scene: same highlights at the same positions, its clipped diffuse at SDR white 940).
		// Each scene is one shot of 1000 ms at 20 Hz (twice shotEvidenceMs = 500, so a shot with evidence counts; shotsRequired =
		// 2 shots arm it), with a cut on its first picture; 20 scenes.
		// Red prediction for the base (HdrVetoThresholds: highCode 880 ~ 5,209 nits, p999Code 870 ~ 4,683 nits): the clipped
		// highlights reach PqCode(10000) = 940 >= 880 on ~1% of the 14,400 grid samples (>= 0.2% highFraction), so every picture is
		// SDR evidence; shot 1 counts at 500 ms, shot 2 arms at 500 ms, shot 3's leading cut flips to VetoedSdr: this test FAILS on
		// the base at "never arms". A threshold change is an owner decision via the integrator (not changed in this package).
		TEST_METHOD(TenThousandNitGradeWithSpecularsNeverArmsTheVeto)
		{
			struct Result
			{
				int evidencePictures = 0, pictures = 0;
				bool everArmed = false;
				HdrInferenceState state = HdrInferenceState::Off;
				uint32_t shots = 0;
			};
			auto run = [](bool sdr) {
				uint64_t now = 0;
				HdrInferenceTracker tracker = InferredTracker(Hdr10FlagDroppedSignal(), now);
				Result r;
				for (uint32_t seed = 1; seed <= 20; ++seed)
				{
					const double exposure = 1.0 + (seed % 3) * 0.6;
					const auto linear = SceneLinear(seed, exposure, 0.01);
					std::vector<uint16_t> grid;
					if (sdr)
						grid = SdrGrid(linear);
					else
					{
						const auto diffuse = SceneLinear(seed, exposure, 0.0);   // the same picture without the speculars
						grid.resize(linear.size());
						for (size_t i = 0; i < linear.size(); ++i)
							grid[i] = linear[i] != diffuse[i] ? PqCode(10000.0) : PqCode(203.0 * std::min(diffuse[i], 1.0));
					}
					const HdrVetoFrameStats stats = Measure(grid);
					for (uint64_t t = 0; t < 1000; t += 50)
					{
						HdrPictureObservation picture;
						picture.measured = stats.measured;
						picture.activePicture = stats.activePicture;
						picture.sdrEvidence = stats.sdrEvidence;
						picture.cut = t == 0;
						picture.fractionAt880 = stats.fractionAtHigh;
						picture.p999 = stats.p999;
						tracker.OnPicture(picture, now);
						now += 50;
						++r.pictures;
						r.evidencePictures += stats.sdrEvidence ? 1 : 0;
						r.everArmed = r.everArmed || tracker.VetoArmed() || tracker.State() == HdrInferenceState::VetoedSdr;
					}
				}
				r.state = tracker.State();
				r.shots = tracker.ShotsWithEvidence();
				return r;
			};
			const Result sdr = run(true);
			const Result pq = run(false);
			char line[256];
			snprintf(line, sizeof(line), "SDR in BT.2020: %d/%d evidence pictures, armed %d, state %s; PQ 10000: %d/%d, armed %d, state %s, shots %u\n",
				sdr.evidencePictures, sdr.pictures, sdr.everArmed ? 1 : 0, ToString(sdr.state), pq.evidencePictures, pq.pictures,
				pq.everArmed ? 1 : 0, ToString(pq.state), pq.shots);
			Logger::WriteMessage(line);
			Assert::IsTrue(sdr.state == HdrInferenceState::VetoedSdr, L"control: SDR in a BT.2020 container still vetoes");
			Assert::IsFalse(pq.everArmed, L"a 10,000-nit grade with speculars never arms the SDR veto");
			Assert::IsTrue(pq.state == HdrInferenceState::InferredPq, L"the 10,000-nit grade stays PQ");
			Assert::AreEqual(0u, pq.shots, L"no shot of the 10,000-nit grade counts as SDR evidence");
		}

		// LS-IN-SRM HI-4, owner ruling R2 (ls-inmo-owner-rulings-spec.md). Tier: CPU. The boundary case: a PQ grade whose diffuse
		// picture sits at BT.2408 reference white (203 nits, PqCode(203) ~ 573 limited) with exactly 1% of the grid at the PQ ceiling
		// (10,000 nits = code 940), against its negative control: the same scene as SDR in a BT.2020 container (SDR white = code 940)
		// with the SAME highlight positions and fraction. Bars: 1% = 144 of the 160 x 90 grid, five times the 0.2% highFraction
		// (so the ceiling share alone is evidence on the base); every shot 1000 ms at 20 Hz (twice shotEvidenceMs), cut on its
		// first picture, 20 shots. Old behaviour that fails it: the veto judges only the highlight share / p99.9, which is the same
		// code 940 in both grids, so the PQ grade arms and flips to VetoedSdr. The SDR control must still end VetoedSdr.
		TEST_METHOD(TenThousandNitBoundaryDiffuseAtReferenceWhiteWithOnePercentAtTheCeiling)
		{
			const size_t samples = static_cast<size_t>(COLUMNS) * ROWS;
			const size_t highlights = samples / 100;   // exactly 1%
			auto grid = [&](uint32_t seed, bool sdr) {
				const auto linear = SceneLinear(seed, 1.0, 0.0);   // the scene without its own highlights
				std::vector<uint16_t> g(samples);
				// PQ: linear 1 = BT.2408 diffuse white (203 nits), no clip to the peak (as TenThousandNitGradeWithSpecularsNeverArmsTheVeto);
				// SDR: SdrCode clips at nominal white.
				for (size_t i = 0; i < samples; ++i)
					g[i] = sdr ? SdrCode(linear[i]) : PqCode(linear[i] * 203.0);
				// The same highlight positions in both grids (a stride coprime with the grid size: distinct positions).
				for (size_t k = 0; k < highlights; ++k)
					g[(k * 7919u + seed) % samples] = sdr ? SdrCode(1.0) : PqCode(10000.0);
				return g;
			};
			auto run = [&](bool sdr, int& evidence) {
				uint64_t now = 0;
				HdrInferenceTracker tracker = InferredTracker(Hdr10FlagDroppedSignal(), now);
				bool armed = false;
				evidence = 0;
				for (uint32_t seed = 1; seed <= 20; ++seed)
				{
					const HdrVetoFrameStats stats = Measure(grid(seed, sdr));
					evidence += stats.sdrEvidence ? 1 : 0;
					for (uint64_t t = 0; t < 1000; t += 50)
					{
						HdrPictureObservation picture;
						picture.measured = stats.measured;
						picture.activePicture = stats.activePicture;
						picture.sdrEvidence = stats.sdrEvidence;
						picture.cut = t == 0;
						picture.fractionAt880 = stats.fractionAtHigh;
						picture.p999 = stats.p999;
						tracker.OnPicture(picture, now);
						now += 50;
						armed = armed || tracker.VetoArmed() || tracker.State() == HdrInferenceState::VetoedSdr;
					}
				}
				return std::make_pair(armed, tracker.State());
			};
			Assert::AreEqual(940, static_cast<int>(PqCode(10000.0)), L"fixture: the PQ ceiling is code 940");
			Assert::AreEqual(940, static_cast<int>(SdrCode(1.0)), L"fixture: SDR nominal white is code 940");
			int sdrEvidence = 0, pqEvidence = 0;
			const auto sdr = run(true, sdrEvidence);
			const auto pq = run(false, pqEvidence);
			char line[200];
			snprintf(line, sizeof(line), "boundary: SDR %d/20 evidence scenes, state %s; PQ 203-nit diffuse + 1%% at 10000: %d/20, state %s\n",
				sdrEvidence, ToString(sdr.second), pqEvidence, ToString(pq.second));
			Logger::WriteMessage(line);
			Assert::IsTrue(sdr.second == HdrInferenceState::VetoedSdr, L"control: SDR in BT.2020 with the same 1% highlights still vetoes");
			Assert::IsFalse(pq.first, L"a 203-nit diffuse PQ grade with 1% at the 10,000-nit ceiling never arms the veto");
			Assert::IsTrue(pq.second == HdrInferenceState::InferredPq, L"the PQ grade stays PQ");
		}

		// LS-IN-SRM HI-4, owner option A (blue claude/ls-in-srm-hi4; red does not read it). Tier: CPU. SDR evidence also needs the
		// active picture's p95 at or above the diffuse-white cut HdrInference::SdrDiffuseWhiteCutCode (read from production, no
		// literal cut here). Checks:
		// (a) the cut lies strictly between the PQ BT.2408 diffuse white (203 nits: 64 + 876 x PqOetf(203) ~ 572.6, derived here
		//     from the PQ formula) and the lowest SDR p95 measured over the SDR scenes (code 587, kLowestMeasuredSdrP95: option-A brief data);
		// (b) a flat frame whose p95 is the first code at or above the cut, with 1% highlights at SDR white 940 (5x the 0.2%
		//     highFraction, p99.9 = 940), IS SDR evidence; (c) the same frame one code lower, with the SAME highlight positions, is
		//     NOT, and the disarm is visible: HdrVetoFrameStats::diffuseBlocked is set and the FallbackCatalog entry
		//     "input.hdr_veto_diffuse" is engaged, naming the frame's diffuse white p95 and the cut it needed (diffuseNeeded, the cut
		//     rounded up), both as the host passes them; (d) negative control: SDR in a BT.2020 container (the 20 SDR scenes
		//     of TenThousandNitGradeWithSpecularsNeverArmsTheVeto) still vetoes. The p95 of a flat body with 1% highlights is the
		//     body code (the highlights sit above the 95th percentile).
		// Old behaviour that fails it: no diffuse-white condition (no cut, no entry); the "below" frame is evidence.
		TEST_METHOD(HdrVetoDiffuseWhiteCutBoundaryAndVisibleDisarm)
		{
			constexpr double kLowestMeasuredSdrP95 = 587.0;   // blue's measurement of the SDR scenes' p95 (option A brief)
			const HdrVetoThresholds th;
			const double cut = HdrInference::SdrDiffuseWhiteCutCode(th);
			const double pq203 = 64.0 + 876.0 * PqOetf(203.0);
			char line[200];
			snprintf(line, sizeof(line), "cut %.3f; PQ 203-nit diffuse white %.3f; lowest measured SDR p95 %.0f\n", cut, pq203, kLowestMeasuredSdrP95);
			Logger::WriteMessage(line);
			Assert::IsTrue(cut > pq203 && cut < kLowestMeasuredSdrP95, L"the cut lies strictly between PQ 203-nit white and the lowest SDR p95");
			const size_t samples = static_cast<size_t>(COLUMNS) * ROWS;
			auto frame = [&](int body) {
				std::vector<uint16_t> g(samples, static_cast<uint16_t>(body));
				for (size_t k = 0; k < samples / 100; ++k)   // exactly 1%, distinct positions (7919 is coprime with 14,400)
					g[(k * 7919u + 13u) % samples] = SdrCode(1.0);
				return g;
			};
			const int atOrAbove = static_cast<int>(std::ceil(cut));
			const HdrVetoFrameStats above = Measure(frame(atOrAbove));
			const HdrVetoFrameStats below = Measure(frame(atOrAbove - 1));
			Assert::IsTrue(above.activePicture && below.activePicture, L"fixture: active pictures");
			Assert::IsTrue(below.fractionAtHigh >= th.highFraction && below.p999 >= th.p999Code, L"fixture: the highlight rules alone would fire");
			Assert::IsTrue(above.sdrEvidence, L"p95 at or above the cut, with highlights: SDR evidence");
			Assert::IsFalse(above.diffuseBlocked, L"above the cut nothing is blocked");
			Assert::IsFalse(below.sdrEvidence, L"p95 one code below the cut, same highlights: not SDR evidence");
			Assert::IsTrue(below.diffuseBlocked, L"the disarm is visible on the observation (diffuseBlocked)");
			Assert::AreEqual(atOrAbove - 1, static_cast<int>(below.diffuseWhite), L"diffuseWhite is the frame's p95 code");
			Assert::AreEqual(atOrAbove, static_cast<int>(below.diffuseNeeded), L"diffuseNeeded is the cut rounded up");
			// The host passes the frame's own diffuseWhite (p95 code) and diffuseNeeded (the cut rounded up), as here.
			const FallbackCatalog::Decision shown = FallbackCatalog::HdrVetoDiffuse(below.diffuseBlocked, below.diffuseWhite, below.diffuseNeeded);
			const std::string detail = "entry '" + shown.id + "': " + shown.reason;
			Logger::WriteMessage((detail + "\n").c_str());
			Assert::AreEqual(std::string("input.hdr_veto_diffuse"), shown.id, L"the entry id");
			Assert::IsTrue(shown.engaged, std::wstring(detail.begin(), detail.end()).c_str());
			const std::string p95Text = "diffuse white p95 " + std::to_string(below.diffuseWhite);
			const std::string cutText = "below the SDR cut " + std::to_string(below.diffuseNeeded);
			Assert::IsTrue(shown.reason.find(p95Text) != std::string::npos, L"the entry names the frame's diffuse white p95");
			Assert::IsTrue(shown.reason.find(cutText) != std::string::npos, L"the entry names the cut the frame needed");
			const FallbackCatalog::Decision released = FallbackCatalog::HdrVetoDiffuse(above.diffuseBlocked, above.diffuseWhite, above.diffuseNeeded);
			Assert::IsFalse(released.engaged, L"control: no entry above the cut");
			// (d) SDR in BT.2020 still vetoes.
			uint64_t now = 0;
			HdrInferenceTracker tracker = InferredTracker(Hdr10FlagDroppedSignal(), now);
			for (uint32_t seed = 1; seed <= 20; ++seed)
			{
				const HdrVetoFrameStats stats = Measure(SdrGrid(SceneLinear(seed, 1.0 + (seed % 3) * 0.6, 0.01)));
				for (uint64_t t = 0; t < 1000; t += 50)
				{
					HdrPictureObservation picture;
					picture.measured = stats.measured;
					picture.activePicture = stats.activePicture;
					picture.sdrEvidence = stats.sdrEvidence;
					picture.cut = t == 0;
					picture.fractionAt880 = stats.fractionAtHigh;
					picture.p999 = stats.p999;
					tracker.OnPicture(picture, now);
					now += 50;
				}
			}
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr, L"control: SDR in a BT.2020 container still vetoes");
		}

		TEST_METHOD(VetoStatisticsThresholdsAndLetterboxCrop)
		{
			// 0.2% of the active area at 940 is evidence; 0.1% is not.
			// HI-4 option A (owner, pre-authorised edit): SDR evidence also needs the picture's p95 at or above the diffuse-white cut,
			// so the flat base sits at 587, the lowest p95 blue measured over the SDR scenes (an SDR level, above the cut), not 500.
			// It stays below p999Code 870, so the highlight share alone still decides between 0.1% and 0.25% as before.
			std::vector<uint16_t> grid(COLUMNS * ROWS, 587);
			for (int i = 0; i < COLUMNS * ROWS / 1000; ++i)
				grid[i * 997 % grid.size()] = 940;
			auto stats = Measure(grid);
			Assert::IsTrue(stats.activePicture);
			Assert::IsFalse(stats.sdrEvidence);
			for (int i = 0; i < COLUMNS * ROWS / 400; ++i)
				grid[(i * 7919 + 13) % grid.size()] = 940;
			stats = Measure(grid);
			Assert::IsTrue(stats.sdrEvidence);
			// Letterbox: the same highlights over a 2.39 picture inside black
			// bars count against the active rows only.
			const auto boxed = SdrGrid(SceneLinear(7, 1.0, 0.002, 0, 12));
			const auto boxedStats = Measure(boxed);
			Assert::IsTrue(boxedStats.activePicture);
			Assert::IsTrue(boxedStats.activeSamples < boxedStats.samples);
			Assert::IsTrue(boxedStats.fractionAtHigh >= 0.002);
			// Black: not judged.
			const std::vector<uint16_t> black(COLUMNS * ROWS, 64);
			const auto blackStats = Measure(black);
			Assert::IsTrue(blackStats.measured);
			Assert::IsFalse(blackStats.activePicture);
			Assert::IsFalse(blackStats.sdrEvidence);
		}

		TEST_METHOD(CutDetectorSeparatesShotsFromMotion)
		{
			HdrVetoCutDetector detector;
			Assert::IsFalse(detector.Observe(Measure(SdrGrid(SceneLinear(3, 1.0, 0.01, 0)))));
			for (int shift = 1; shift <= 20; ++shift)
				Assert::IsFalse(detector.Observe(Measure(SdrGrid(SceneLinear(3, 1.0, 0.01, shift)))));
			int cuts = 0;
			for (uint32_t seed = 10; seed < 40; ++seed)
			{
				const double exposure = (seed % 2) ? 0.5 : 2.0;
				cuts += detector.Observe(Measure(SdrGrid(SceneLinear(seed, exposure, 0.01)))) ? 1 : 0;
			}
			Assert::IsTrue(cuts >= 25, std::to_wstring(cuts).c_str());
			// Entering and leaving black are boundaries.
			const std::vector<uint16_t> black(COLUMNS * ROWS, 64);
			Assert::IsTrue(detector.Observe(Measure(black)));
			Assert::IsFalse(detector.Observe(Measure(black)));
			Assert::IsTrue(detector.Observe(Measure(SdrGrid(SceneLinear(5, 1.0, 0.01)))));
		}

		TEST_METHOD(SamplerReadsP010GridInTheLimitedDomain)
		{
			const int width = 320, height = 180;
			std::vector<uint16_t> pixels(static_cast<size_t>(width) * height * 2, 512 << 6);
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < width; ++x)
					pixels[static_cast<size_t>(y) * width + x] =
						static_cast<uint16_t>((x < width / 2 ? 300 : 940) << 6);
			AnalysisLumaSource source;
			source.data = reinterpret_cast<const uint8_t*>(pixels.data());
			source.dataBytes = pixels.size() * sizeof(uint16_t);
			source.width = width;
			source.height = height;
			source.rowBytes = width * sizeof(uint16_t);
			source.chromaRowBytes = width * sizeof(uint16_t);
			source.format = AnalysisLumaFormat::P010;
			std::vector<uint16_t> grid;
			Assert::IsTrue(SampleHdrVetoGrid(source, COLUMNS, ROWS, grid));
			Assert::AreEqual(static_cast<size_t>(COLUMNS * ROWS), grid.size());
			Assert::AreEqual(static_cast<uint16_t>(300), grid[0]);
			Assert::AreEqual(static_cast<uint16_t>(940), grid[COLUMNS - 1]);
			Assert::IsTrue(Measure(grid).sdrEvidence);
		}

		// Bug hunt 3 (C2): with the veto armed, the cut frame itself is the
		// first one queued as SDR - at every source rate, never 1-5 frames
		// after it. The capture path asks the gate for each frame before the
		// renderer has it (WantsSample, Observe); a returned state is pushed
		// before that frame is queued.
		TEST_METHOD(ArmedVetoSwitchesOnTheCutFrameAtEveryRate)
		{
			const double rates[] = { 24000.0 / 1001.0, 24.0, 25.0, 30000.0 / 1001.0, 50.0, 60000.0 / 1001.0, 120.0 };
			for (const double rate : rates)
				for (const int cutFrame : { 1, 2, 3, 7, 13 })
				{
					HdrVetoCaptureGate gate;
					VideoStateComPtr sdr(new VideoState());
					sdr->valid = true;
					sdr->eotf = EOTF::SDR;
					const uint64_t generation = 7;
					// Shot A with a slow pan before the veto arms (measured at 20 Hz).
					int frame = 0;
					auto nowMs = [&](int n) { return static_cast<uint64_t>(std::floor(1000.0 + n * 1000.0 / rate)); };
					for (; frame < 30; ++frame)
						if (gate.WantsSample(generation, nowMs(frame)))
							Assert::IsFalse(gate.Observe(generation, Measure(SdrGrid(SceneLinear(3, 1.0, 0.01, frame / 3)))).cut);
					gate.Arm(generation, sdr);
					int switched = -1;
					for (int n = 0; n < 40; ++n, ++frame)
					{
						if (switched < 0)
							Assert::IsTrue(gate.WantsSample(generation, nowMs(frame)), L"armed: every frame is measured");
						else if (!gate.WantsSample(generation, nowMs(frame)))
							continue;   // spent: back to the 20 Hz cadence
						const std::vector<double> scene = n < cutFrame ? SceneLinear(3, 1.0, 0.01, frame / 3) :
							SceneLinear(29, 2.0, 0.01, (n - cutFrame) / 3);
						const HdrVetoCaptureGate::Observation observed =
							gate.Observe(generation, Measure(SdrGrid(scene)));
						if (observed.switchState)
						{
							Assert::AreEqual(-1, switched, L"one switch per arming");
							Assert::IsTrue(observed.cut);
							Assert::IsTrue(observed.switchState->eotf == EOTF::SDR);
							switched = n;
						}
					}
					Assert::AreEqual(cutFrame, switched, (L"switch frame at " + std::to_wstring(rate) + L" Hz").c_str());
					Assert::IsFalse(gate.Armed(generation), L"spent");
				}
		}

		TEST_METHOD(VetoGateNeverSwitchesUnarmedDisarmedOrForAnotherGeneration)
		{
			const auto cutBetween = [](HdrVetoCaptureGate& gate, uint64_t generation)
			{
				gate.WantsSample(generation, 1000);
				gate.Observe(generation, Measure(SdrGrid(SceneLinear(3, 1.0, 0.01))));
				gate.WantsSample(generation, 2000);
				return gate.Observe(generation, Measure(SdrGrid(SceneLinear(29, 2.0, 0.01))));
			};
			VideoStateComPtr sdr(new VideoState());
			{
				HdrVetoCaptureGate gate;   // never armed
				const HdrVetoCaptureGate::Observation o = cutBetween(gate, 1);
				Assert::IsTrue(o.cut);
				Assert::IsFalse(o.switchState != nullptr);
			}
			{
				HdrVetoCaptureGate gate;
				gate.Arm(1, sdr);
				gate.Disarm();
				Assert::IsFalse(cutBetween(gate, 1).switchState != nullptr, L"disarmed");
			}
			{
				HdrVetoCaptureGate gate;
				gate.Arm(1, sdr);
				Assert::IsFalse(cutBetween(gate, 2).switchState != nullptr, L"another measuring period");
				Assert::IsFalse(gate.Armed(2));
			}
			{
				HdrVetoCaptureGate gate;
				gate.Arm(1, nullptr);
				Assert::IsFalse(gate.Armed(1), L"no state: not armed");
			}
			// Not armed: the 20 Hz cadence for the shot evidence, as before.
			HdrVetoCaptureGate gate;
			Assert::IsTrue(gate.WantsSample(3, 1000));
			Assert::IsFalse(gate.WantsSample(3, 1016));
			Assert::IsFalse(gate.WantsSample(3, 1033));
			Assert::IsTrue(gate.WantsSample(3, 1050));
		}

		// Bug hunt 3 (C6): a container override to a non-BT.2020 colorspace
		// stops the inference, as an explicit Rec.709 hdr_colorspace does.
		TEST_METHOD(ContainerOverrideToRec709ForbidsTheInference)
		{
			Assert::IsTrue(HdrSettingsPermitInference(false, ColorSpace::UNKNOWN), L"follow input");
			Assert::IsTrue(HdrSettingsPermitInference(false, ColorSpace::BT_2020));
			Assert::IsFalse(HdrSettingsPermitInference(false, ColorSpace::REC_709), L"container Rec.709");
			Assert::IsFalse(HdrSettingsPermitInference(false, ColorSpace::P3_D65));
			Assert::IsFalse(HdrSettingsPermitInference(true, ColorSpace::UNKNOWN), L"hdr_colorspace Rec.709");
			HdrInferenceSignal signal = LldvSignal();
			signal.explicitSettingsForbid = !HdrSettingsPermitInference(false, ColorSpace::REC_709);
			HdrInferenceTracker tracker;
			uint64_t now = 0;
			tracker.OnSignal(signal, now);
			now += 5000;
			tracker.OnSignal(signal, now);
			Assert::IsFalse(tracker.IsInferredPq(), L"never PQ under a Rec.709 container");
		}

		TEST_METHOD(AviInfoFrameBytesDecodeBt2020)
		{
			// PB1: Y=0 (RGB); PB2: C=3 (extended); PB3: EC=6 (BT.2020 RGB/YCC).
			const uint8_t rgb2020[3] = { 0x00, 0xC0, 0x60 };
			auto avi = DecodeAviInfoFrameBytes(rgb2020, 3);
			Assert::IsTrue(avi.valid && avi.bt2020);
			Assert::AreEqual(0, avi.pixelEncoding);
			const uint8_t ycc2020cl[3] = { 0x40, 0xC8, 0x50 };   // Y=2, EC=5
			avi = DecodeAviInfoFrameBytes(ycc2020cl, 3);
			Assert::IsTrue(avi.bt2020);
			Assert::AreEqual(2, avi.pixelEncoding);
			const uint8_t bt709[3] = { 0x00, 0x80, 0x00 };       // C=2
			Assert::IsFalse(DecodeAviInfoFrameBytes(bt709, 3).bt2020);
			const uint8_t xvycc[3] = { 0x00, 0xC0, 0x10 };       // EC=1
			Assert::IsFalse(DecodeAviInfoFrameBytes(xvycc, 3).bt2020);
			Assert::IsFalse(DecodeAviInfoFrameBytes(rgb2020, 2).valid);
		}

		// Env-gated: VP_TEST_REAL_FOOTAGE=<folder with the D:\hfr clips>.
		BEGIN_TEST_METHOD_ATTRIBUTE(HdrInferenceRealClipVeto)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HdrInferenceRealClipVeto)
		{
			char* folderValue = nullptr;
			size_t folderLength = 0;
			std::string folder;
			if (_dupenv_s(&folderValue, &folderLength, "VP_TEST_REAL_FOOTAGE") == 0 &&
				folderValue)
				folder = folderValue;
			free(folderValue);
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage,
				"HdrInferenceRealClipVeto", !folder.empty(), "set VP_TEST_REAL_FOOTAGE"))
				return;
			struct Clip { std::string file; bool y4m; double fps; };
			const std::vector<Clip> clips = {
				{ "Bosphorus_3840x2160_120fps_420_10bit_YUV.yuv", false, 120.0 },
				{ "crowd_run_2160p50.y4m", true, 50.0 },
				{ "ReadySetGo_3840x2160_120fps_420_10bit_YUV.yuv", false, 120.0 },
				{ "Jockey_3840x2160_120fps_420_10bit_YUV.yuv", false, 120.0 },
				{ "YachtRide_3840x2160_120fps_420_10bit_YUV.yuv", false, 120.0 },
				{ "park_joy_2160p50.y4m", true, 50.0 },
				{ "ShakeNDry_3840x2160_120fps_420_10bit_YUV.yuv", false, 120.0 },
			};
			const int W = 3840, H = 2160;
			// Sampled luma grid of one frame, read row by row from the file.
			auto readGrid = [&](const Clip& clip, std::ifstream& file,
				std::streamoff headerBytes, int frame, std::vector<uint16_t>& grid)
			{
				grid.assign(COLUMNS * ROWS, 0);
				const std::streamoff frameBytes = clip.y4m ?
					static_cast<std::streamoff>(W) * H * 3 / 2 + 6 :
					static_cast<std::streamoff>(W) * H * 3;
				const std::streamoff lumaStart = headerBytes + frame * frameBytes +
					(clip.y4m ? 6 : 0);
				const int bytesPerSample = clip.y4m ? 1 : 2;
				std::vector<uint8_t> row(static_cast<size_t>(W) * bytesPerSample);
				for (int gy = 0; gy < ROWS; ++gy)
				{
					const int y = (2 * gy + 1) * H / (2 * ROWS);
					file.clear();
					file.seekg(lumaStart + static_cast<std::streamoff>(y) * W * bytesPerSample);
					if (!file.read(reinterpret_cast<char*>(row.data()), row.size()))
						return false;
					for (int gx = 0; gx < COLUMNS; ++gx)
					{
						const int x = (2 * gx + 1) * W / (2 * COLUMNS);
						grid[static_cast<size_t>(gy) * COLUMNS + gx] = clip.y4m ?
							static_cast<uint16_t>(row[x] << 2) :
							static_cast<uint16_t>(row[2 * x] | (row[2 * x + 1] << 8));
					}
				}
				return true;
			};
			// Luma-only synthetic PQ of the same frame (SDR white at 203 nits,
			// highlights stretched to 1000).
			auto toPq = [](const std::vector<uint16_t>& sdr)
			{
				std::vector<uint16_t> pq(sdr.size());
				for (size_t i = 0; i < sdr.size(); ++i)
				{
					const double v = std::min(std::max((sdr[i] - 64.0) / 876.0, 0.0), 1.0);
					pq[i] = PqCode(Expand(std::pow(v, 2.4), 203.0, 1000.0));
				}
				return pq;
			};

			struct FileGuard
			{
				FILE* handle = nullptr;
				~FileGuard()
				{
					if (handle)
						std::fclose(handle);
				}
			};
			for (const Clip& clip : clips)
			{
				const std::string clipPath = folder + "\\" + clip.file;
				FILE* raw = nullptr;
				const errno_t openErr = fopen_s(&raw, clipPath.c_str(), "rb");
				FileGuard guard{ raw };
				const std::wstring wpath(clipPath.begin(), clipPath.end());
				Assert::IsTrue(openErr == 0 && raw != nullptr,
					(L"Expected real footage clip in VP_TEST_REAL_FOOTAGE: " + wpath).c_str());
			}

			for (const bool pqProgramme : { false, true })
			{
				uint64_t now = 0;
				HdrInferenceTracker tracker = InferredTracker(Hdr10FlagDroppedSignal(), now);
				HdrVetoCutDetector detector;
				int shots = 0, cuts = 0, evidenceFrames = 0, frames = 0;
				uint64_t vetoMs = 0;
				for (int round = 0; round < 2 && tracker.IsInferredPq(); ++round)
					for (size_t c = 0; c < clips.size() && tracker.IsInferredPq(); ++c)
					{
						const Clip& clip = clips[c];
						const std::string clipPath = folder + "\\" + clip.file;
						const std::wstring wfile(clip.file.begin(), clip.file.end());
						std::ifstream file(clipPath, std::ios::binary);
						Assert::IsTrue(static_cast<bool>(file),
							(L"Failed to open footage clip: " + wfile).c_str());
						std::streamoff header = 0;
						if (clip.y4m)
						{
							std::string line;
							Assert::IsTrue(static_cast<bool>(std::getline(file, line)),
								(L"Failed to read Y4M header: " + wfile).c_str());
							header = static_cast<std::streamoff>(line.size() + 1);
						}
						++shots;
						// A 3 s shot at 20 Hz, starting at a different point each round.
						for (int i = 0; i < 60 && tracker.IsInferredPq(); ++i)
						{
							const int frame = static_cast<int>(
								(round * 3.0 + i * 0.05) * clip.fps);
							std::vector<uint16_t> grid;
							Assert::IsTrue(readGrid(clip, file, header, frame, grid),
								(L"Failed to decode sampled frame from footage clip: " + wfile).c_str());
							if (pqProgramme)
								grid = toPq(grid);
							const HdrVetoFrameStats stats = Measure(grid);
							HdrPictureObservation picture;
							picture.measured = stats.measured;
							picture.activePicture = stats.activePicture;
							picture.sdrEvidence = stats.sdrEvidence;
							picture.cut = detector.Observe(stats);
							cuts += picture.cut ? 1 : 0;
							evidenceFrames += stats.sdrEvidence ? 1 : 0;
							++frames;
							tracker.OnPicture(picture, now);
							if (!tracker.IsInferredPq() && vetoMs == 0)
								vetoMs = now;
							now += 50;
						}
					}
				char line[256];
				_snprintf_s(line, _TRUNCATE,
					"HdrInferenceRealClipVeto %s: shots=%d cuts=%d frames=%d sdr_evidence_frames=%d shots_with_evidence=%u state=%s veto_at_ms=%llu",
					pqProgramme ? "synthetic PQ" : "SDR", shots, cuts, frames,
					evidenceFrames, tracker.ShotsWithEvidence(), ToString(tracker.State()),
					static_cast<unsigned long long>(vetoMs));
				Logger::WriteMessage(line);
				Assert::IsTrue(shots > 0, L"at least one real clip shot must be analysed in VP_TEST_REAL_FOOTAGE");
				// Within-shot motion must not register as cuts.
				Assert::IsTrue(cuts <= shots + 1, L"false cuts inside shots");
				if (pqProgramme)
				{
					Assert::IsTrue(tracker.IsInferredPq(), L"synthetic PQ was vetoed");
					Assert::AreEqual(0, evidenceFrames);
					Assert::AreEqual(static_cast<int>(clips.size() * 2), shots, L"every clip must be decoded in both rounds");
					Assert::AreEqual(static_cast<int>(clips.size() * 2 * 60), frames, L"every sampled frame must be decoded");
				}
				else
					Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr,
						L"SDR programme was not vetoed");
			}
		}

		// W23-Final M1#7: HdrVetoCutDetector and HdrVetoCaptureGate prefer shared U7 cut verdicts with visible fallback diagnostics.
		TEST_METHOD(HdrVetoCutDetectorPrefersSharedU7WithVisibleFallbackAndNegativeControl)
		{
			const HdrVetoFrameStats s1 = Measure(SdrGrid(SceneLinear(3, 1.0, 0.01)));
			const HdrVetoFrameStats s2 = s1;   // identical stats: local GridHistCut returns false
			const HdrVetoFrameStats sDiff = Measure(SdrGrid(SceneLinear(29, 2.0, 0.01)));   // distinct shot: local GridHistCut returns true

			// 1. Shared U7 cut=true overrides identical local stats.
			HdrVetoCutDetector u7Det;
			u7Det.SetSceneReader([](uint64_t seq, bool& cutOut, const char**) -> bool {
				cutOut = (seq == 2);
				return true;
			});
			Assert::IsFalse(u7Det.Observe(s1, 1), L"first frame establishes previous stats");
			Assert::IsTrue(u7Det.Observe(s2, 2), L"shared U7 cut=true overrides identical local stats");
			Assert::AreEqual<uint64_t>(1, u7Det.SharedCutHits(), L"shared U7 hit counted");
			Assert::AreEqual<uint64_t>(0, u7Det.FallbackCutCount(), L"no fallback when U7 answers");
			Assert::IsFalse(u7Det.UsedFallbackOnLastObserve(), L"last observe used shared U7");
			Assert::IsNull(u7Det.LastFallbackReason(), L"no fallback reason on shared U7 hit");

			// Negative control on exact same (s1, s2): unkeyed sequence 0 falls back to local GridHistCut and returns false.
			HdrVetoCutDetector unkeyedDet;
			Assert::IsFalse(unkeyedDet.Observe(s1, 0));
			Assert::IsFalse(unkeyedDet.Observe(s2, 0),
				L"negative control: local GridHistCut without U7 returns false on identical (s1, s2)");
			Assert::AreEqual<uint64_t>(0, unkeyedDet.SharedCutHits());
			Assert::AreEqual<uint64_t>(1, unkeyedDet.FallbackCutCount(), L"unkeyed fallback counted visibly");
			Assert::IsTrue(unkeyedDet.UsedFallbackOnLastObserve(), L"fallback flag set");
			Assert::IsNotNull(unkeyedDet.LastFallbackReason(), L"fallback reason non-null");

			// 2. Shared U7 cut=false suppresses false local cut on radically different stats (s2 -> sDiff).
			Assert::IsFalse(u7Det.Observe(sDiff, 3), L"shared U7 cut=false overrides radically different local stats");
			Assert::AreEqual<uint64_t>(2, u7Det.SharedCutHits(), L"second shared U7 hit counted");
			Assert::AreEqual<uint64_t>(0, u7Det.FallbackCutCount());
			Assert::IsFalse(u7Det.UsedFallbackOnLastObserve());
			Assert::IsNull(u7Det.LastFallbackReason());

			// Negative control on exact same (s1, sDiff): unavailable U7 reader falls back visibly and local GridHistCut detects cut.
			HdrVetoCutDetector unavailDet;
			unavailDet.SetSceneReader([](uint64_t, bool&, const char** whyOut) -> bool {
				if (whyOut) *whyOut = "scene missing in test";
				return false;
			});
			Assert::IsFalse(unavailDet.Observe(s1, 10));
			Assert::IsTrue(unavailDet.Observe(sDiff, 11),
				L"negative control: unavailable U7 falls back to local GridHistCut and returns true on s1 -> sDiff");
			Assert::AreEqual<uint64_t>(0, unavailDet.SharedCutHits());
			Assert::AreEqual<uint64_t>(1, unavailDet.FallbackCutCount(), L"unavailable reader fallback counted visibly");
			Assert::IsTrue(unavailDet.UsedFallbackOnLastObserve());
			Assert::IsNotNull(unavailDet.LastFallbackReason());
			Assert::AreEqual(std::string("scene missing in test"), std::string(unavailDet.LastFallbackReason()),
				L"exact fallback reason from unavailable reader is preserved");

			// 3. HdrVetoCaptureGate forwarding: switches on U7-confirmed cut even when s1 == s2, and exposes diagnostics.
			HdrVetoCaptureGate gate;
			VideoStateComPtr sdr(new VideoState());
			sdr->valid = true;
			sdr->eotf = EOTF::SDR;
			gate.SetSceneReader([](uint64_t seq, bool& cutOut, const char**) -> bool {
				cutOut = (seq == 102);
				return true;
			});
			Assert::IsTrue(gate.WantsSample(5, 1000));
			Assert::IsFalse(gate.Observe(5, s1, 101).cut);
			gate.Arm(5, sdr);
			Assert::IsTrue(gate.WantsSample(5, 1016));
			const HdrVetoCaptureGate::Observation observed = gate.Observe(5, s2, 102);
			Assert::IsTrue(observed.cut, L"CaptureGate forwards shared U7 cut even for identical s1 == s2");
			Assert::IsTrue(observed.switchState != nullptr && observed.switchState->eotf == EOTF::SDR,
				L"armed CaptureGate switches to SDR on U7-confirmed cut");
			Assert::AreEqual<uint64_t>(1, gate.SharedCutHits(), L"CaptureGate exposes SharedCutHits");
			Assert::AreEqual<uint64_t>(0, gate.FallbackCutCount(), L"CaptureGate exposes FallbackCutCount");
			Assert::IsFalse(gate.UsedFallbackOnLastObserve());
			Assert::IsNull(gate.LastFallbackReason(), L"CaptureGate exposes null LastFallbackReason on U7 hit");
		}

		// W23-Audit-Fix1 BLOCKER-2: skipped 20 Hz interval scan (prevSeq, seq], capture-counter -> renderer sequence
		// alignment, armed pre-ingress visible fallback, sequence reset fallback, and cross-thread synchronization.
		TEST_METHOD(HdrVetoBlocker2SkippedIntervalAlignmentArmedFallbackAndThreadSafety)
		{
			const HdrVetoFrameStats s1 = Measure(SdrGrid(SceneLinear(3, 1.0, 0.01)));
			const HdrVetoFrameStats sDiff = Measure(SdrGrid(SceneLinear(29, 2.0, 0.01)));

			// 1. Skipped 20 Hz frames: cut on skipped seq 11 must be caught when observing seq 13 after seq 10,
			// even when s1 == s1 (so local GridHistCut would return false) and seq 13 itself has cut=false.
			HdrVetoCutDetector skipDet;
			auto readerCutAt11 = [](uint64_t seq, bool& cutOut, const char**) -> bool {
				cutOut = (seq == 11);
				return true;
			};
			skipDet.SetSceneReader(readerCutAt11);
			Assert::IsFalse(skipDet.Observe(s1, 10), L"baseline sample at seq 10");
			Assert::IsTrue(skipDet.Observe(s1, 13), L"cut on skipped seq 11 in (10, 13] must be detected");
			Assert::AreEqual<uint64_t>(1, skipDet.SharedCutHits());
			Assert::AreEqual<uint64_t>(0, skipDet.FallbackCutCount());
			Assert::IsFalse(skipDet.UsedFallbackOnLastObserve());

			// Negative control on exact same reader/seq 13: observing only single seq 13 (after seq 12) returns false.
			HdrVetoCutDetector singleSeqNeg;
			singleSeqNeg.SetSceneReader(readerCutAt11);
			Assert::IsFalse(singleSeqNeg.Observe(s1, 12));
			Assert::IsFalse(singleSeqNeg.Observe(s1, 13),
				L"negative control: seq 13 alone has cut=false, proving the cut came from scanning (10, 13]");

			// Partial unsealed interval (seq 21 sealed cut=false, seq 22 not sealed): must fall back visibly to GridHistCut.
			HdrVetoCutDetector partialDet;
			partialDet.SetSceneReader([](uint64_t seq, bool& cutOut, const char** whyOut) -> bool {
				if (seq == 21) { cutOut = false; return true; }
				if (whyOut) *whyOut = "seq 22 not sealed";
				return false;
			});
			Assert::IsFalse(partialDet.Observe(s1, 20));
			Assert::IsTrue(partialDet.Observe(sDiff, 22), L"incomplete interval falls back visibly to GridHistCut");
			Assert::IsTrue(partialDet.UsedFallbackOnLastObserve());
			Assert::AreEqual(std::string("seq 22 not sealed"), std::string(partialDet.LastFallbackReason()));

			// Sequence reset / backward jump (20 -> 1): must fall back visibly instead of trusting stale seq 1.
			HdrVetoCutDetector resetDet;
			resetDet.SetSceneReader([](uint64_t, bool& cutOut, const char**) -> bool { cutOut = false; return true; });
			Assert::IsFalse(resetDet.Observe(s1, 20));
			Assert::IsTrue(resetDet.Observe(sDiff, 1), L"backward sequence restart falls back to GridHistCut");
			Assert::IsTrue(resetDet.UsedFallbackOnLastObserve());
			Assert::IsNotNull(resetDet.LastFallbackReason());

			// 2. Capture-counter -> renderer sourceSequence alignment (never compare capture driver counter against store seq).
			{
				FrameAnalysis::Store store(8);
				int ownerToken = 0;
				struct Scope {
					void* o;
					Scope(void* owner, FrameAnalysis::Store* s) : o(owner) { VpFrameAnalysis::SourceFrameTap::SetStore(o, s); }
					~Scope() { VpSkeleton::SceneRecordReader::ClearCaptureSequences(o); VpFrameAnalysis::SourceFrameTap::SetStore(o, nullptr); }
				} scope(&ownerToken, &store);

				VpSkeleton::SceneRecordReader::RecordCaptureSequence(&ownerToken, 5000, 123456, 7);
				uint64_t resolved = 0;
				Assert::IsTrue(VpSkeleton::SceneRecordReader::ResolveCaptureSequence(5000, 123456, resolved));
				Assert::AreEqual<uint64_t>(7, resolved, L"capture counter 5000 resolves to renderer seq 7");
				// Negative controls: unmapped pre-ingress counter, wrong timestamp, and cleared mapping all return false.
				Assert::IsFalse(VpSkeleton::SceneRecordReader::ResolveCaptureSequence(5001, 123456, resolved));
				Assert::AreEqual<uint64_t>(0, resolved);
				Assert::IsFalse(VpSkeleton::SceneRecordReader::ResolveCaptureSequence(5000, 999999, resolved));
				VpSkeleton::SceneRecordReader::ClearCaptureSequences(&ownerToken);
				Assert::IsFalse(VpSkeleton::SceneRecordReader::ResolveCaptureSequence(5000, 123456, resolved),
					L"ClearCaptureSequences invalidates mappings after flush/restart");
			}

			// 3. Armed capture-before-renderer ingress: seq=0 while armed falls back visibly to GridHistCut and switches on cut.
			{
				HdrVetoCaptureGate gate;
				VideoStateComPtr sdr(new VideoState());
				sdr->valid = true;
				sdr->eotf = EOTF::SDR;
				Assert::IsTrue(gate.WantsSample(9, 1000));
				Assert::IsFalse(gate.Observe(9, s1, 10).cut);
				gate.Arm(9, sdr);
				Assert::IsTrue(gate.WantsSample(9, 1016));
				const HdrVetoCaptureGate::Observation obs = gate.Observe(9, sDiff, 0);
				Assert::IsTrue(obs.cut, L"armed pre-ingress fallback detects cut via GridHistCut");
				Assert::IsTrue(obs.switchState != nullptr && obs.switchState->eotf == EOTF::SDR);
				Assert::IsTrue(obs.usedFallback, L"armed pre-ingress fallback is visible");
				Assert::IsNotNull(obs.fallbackReason);
				Assert::IsTrue(std::string(obs.fallbackReason).find("armed before renderer ingress") != std::string::npos,
					L"armed pre-ingress fallback names exact cause");
			}

			// 4. Cross-thread synchronization on HdrVetoCaptureGate (capture vs UI diagnostics/arming, S6-M1).
			{
				HdrVetoCaptureGate gate;
				VideoStateComPtr sdr(new VideoState());
				sdr->valid = true;
				sdr->eotf = EOTF::SDR;
				std::atomic<bool> stop{ false };
				std::atomic<bool> uiReady{ false };
				std::atomic<uint64_t> uiIters{ 0 };
				struct UiJoinGuard
				{
					std::atomic<bool>& stopFlag;
					std::thread& t;
					~UiJoinGuard()
					{
						stopFlag.store(true, std::memory_order_release);
						if (t.joinable())
							t.join();
					}
				};
				std::thread uiThread([&]() {
					uiReady.store(true, std::memory_order_release);
					uint64_t localIters = 0;
					while (!stop.load(std::memory_order_acquire))
					{
						if ((localIters & 1u) == 0u) gate.Arm(1, sdr); else gate.Disarm();
						(void)gate.SharedCutHits();
						(void)gate.FallbackCutCount();
						(void)gate.LastFallbackReason();
						(void)gate.UsedFallbackOnLastObserve();
						(void)gate.LastGridDifference();
						(void)gate.LastHistogramDistance();
						++localIters;
						uiIters.store(localIters, std::memory_order_release);
					}
				});
				UiJoinGuard joinGuard{ stop, uiThread };
				while (!uiReady.load(std::memory_order_acquire) || uiIters.load(std::memory_order_acquire) == 0u)
					std::this_thread::yield();
				for (uint64_t i = 1; i <= 2000; ++i)
				{
					if (gate.WantsSample(1, 1000 + i * 50))
						(void)gate.Observe(1, (i & 1u) ? s1 : sDiff, 0);
				}
				stop.store(true, std::memory_order_release);
				uiThread.join();
				Assert::IsTrue(uiIters.load(std::memory_order_acquire) > 0u,
					L"uiThread must execute concurrently with main-thread Observe loop");
				Assert::IsTrue(gate.FallbackCutCount() > 0, L"synchronized concurrent observes completed cleanly");
			}
		}
	};

	// ---- P-INPUT F (HI-1) and G (HI-3): the SDR veto's fallbacks are visible ------------------------------------------------------
	// The MFC dialog (gui/VpvHdrInference.cpp) is not part of the test build, so its two call sites are pinned on the source text (as
	// SourceResolutionFrameQuietTests pins the host's call order); the capture gate they drive is tested as a unit.
	namespace HdrVetoVisibility
	{
		inline std::string RepositoryRoot()
		{
			std::string root = __FILE__;
			std::replace(root.begin(), root.end(), '/', '\\');
			const size_t at = root.rfind("\\src\\VP-V\\tests\\");
			return at == std::string::npos ? std::string() : root.substr(0, at);
		}

		inline std::string ReadSource(const char* relative)
		{
			std::ifstream in(RepositoryRoot() + "\\" + relative, std::ios::binary);
			return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		}

		// The brace block opened by the first '{' at or after `from` (braces inside it balanced), "" when there is none.
		inline std::string BlockAfter(const std::string& text, size_t from)
		{
			const size_t open = from == std::string::npos ? std::string::npos : text.find('{', from);
			if (open == std::string::npos) return std::string();
			int depth = 0;
			for (size_t i = open; i < text.size(); ++i)
			{
				if (text[i] == '{') ++depth;
				else if (text[i] == '}' && --depth == 0) return text.substr(open, i - open + 1);
			}
			return std::string();
		}

		// The FallbackCatalog function a block publishes through ("Engaged", or a named builder), "" when none.
		inline std::string CatalogCall(const std::string& block)
		{
			const std::string tag = "FallbackCatalog::";
			const size_t at = block.find(tag);
			if (at == std::string::npos) return std::string();
			const size_t end = block.find('(', at);
			return end == std::string::npos ? std::string() : block.substr(at + tag.size(), end - at - tag.size());
		}

		uint64_t g_cutAt = 0;
		bool SceneReader(uint64_t sequence, bool& cutOut, const char** whyOut)
		{
			cutOut = sequence == g_cutAt;
			if (whyOut) *whyOut = nullptr;
			return true;
		}
	}

	TEST_CLASS(HdrVetoVisibilityTests)
	{
	public:
		// HI-3 visibility: the fallback cut law is a catalog entry (input.hdr_veto_cut_law) with its count and reason, released when unused.
		TEST_METHOD(HI3FallbackCutLawCatalogEntryNamesCountAndReason)
		{
			const std::string why = "armed before renderer ingress (u7 not yet sealed)";
			const unsigned long long count = 7;
			const FallbackCatalog::Decision on = FallbackCatalog::HdrVetoCutLaw(true, count, why);
			Assert::IsTrue(on.engaged, L"engaged while the local law decides");
			Assert::AreEqual(std::string("input.hdr_veto_cut_law"), on.id);
			Assert::IsTrue(on.reason.find(std::to_string(count)) != std::string::npos,
				(L"names the count: " + std::wstring(on.reason.begin(), on.reason.end())).c_str());
			Assert::IsTrue(on.reason.find(why) != std::string::npos, L"names the reason");
			const FallbackCatalog::Decision off = FallbackCatalog::HdrVetoCutLaw(false, count, why);
			Assert::IsFalse(off.engaged, L"released when the shared U7 decision is used");
			Assert::AreEqual(std::string("input.hdr_veto_cut_law"), off.id);
			const std::string sentence = FallbackPlainText::Sentence("input.hdr_veto_cut_law");
			Assert::IsFalse(sentence.empty(), L"a plain-language sentence for the owner");
			Assert::IsTrue(sentence.find("input.hdr_veto_cut_law") == std::string::npos, L"the sentence does not show the raw id");
		}

		// HI-1 (red at c9a7edae8: DebugLog only): an unsupported capture format raises a visible fallback while it lasts and releases it.
		TEST_METHOD(HI1UnsupportedCaptureFormatIsAVisibleFallbackNotLogOnly)
		{
			using namespace HdrVetoVisibility;
			const std::string gui = ReadSource("src\\VP-V\\gui\\VpvHdrInference.cpp");
			Assert::IsFalse(gui.empty(), L"the dialog source");
			const size_t handlerAt = gui.find("LRESULT HandleHdrInferencePictureMessage(");
			const std::string handler = BlockAfter(gui, handlerAt);
			const size_t branchAt = handler.find("if (!message->supported)");
			const std::string branch = BlockAfter(handler, branchAt);
			// Negative control: the extractor reads the unsupported branch (its log line is there before and after the fix).
			Assert::IsTrue(branch.find("the veto cannot act") != std::string::npos, L"the unsupported branch was found");
			Assert::IsTrue(branch.find("DebugLog::Log") != std::string::npos, L"the log line is kept");
			const std::string raise = CatalogCall(branch);
			Assert::IsFalse(raise.empty(), L"the unsupported branch publishes through FallbackCatalog (visible), not only the log");
			const std::string ids = gui + ReadSource("src\\VP-V\\core\\FallbackCatalog.h") + ReadSource("src\\VP-V\\core\\FallbackCatalog.cpp");
			Assert::IsTrue(ids.find("input.hdr_veto_unsupported") != std::string::npos, L"the stable id input.hdr_veto_unsupported");
			// Released when a supported generation arrives: the handler outside the branch publishes the release.
			std::string rest = handler;
			rest.erase(rest.find(branch), branch.size());
			const std::string release = raise == "Engaged" ? "FallbackCatalog::Released(" : "FallbackCatalog::" + raise + "(";
			Assert::IsTrue(rest.find(release) != std::string::npos, L"a supported picture releases the entry");
		}

		// HI-3 (red at c9a7edae8): while the veto is armed (the only time a cut matters) the capture frame is still resolved to the renderer
		// sequence, so the shared U7 decision is used; the local law remains only for a frame that does not resolve, and is shown.
		TEST_METHOD(HI3ArmedVetoResolvesTheCaptureSequenceAndShowsItsFallback)
		{
			using namespace HdrVetoVisibility;
			const std::string gui = ReadSource("src\\VP-V\\gui\\VpvHdrInference.cpp");
			const std::string measure = BlockAfter(gui, gui.find("VideoStateComPtr MeasureHdrVetoPicture("));
			const size_t declared = measure.find("rendererSequence = 0");
			const size_t resolved = measure.find("ResolveCaptureSequence(");
			Assert::IsTrue(declared != std::string::npos && resolved != std::string::npos && declared < resolved,
				L"negative control: the sequence and its resolution were found");
			const std::string between = measure.substr(declared, resolved - declared);
			Assert::IsTrue(between.find("Armed(") == std::string::npos, L"resolved in the armed state too");
			Assert::IsTrue(gui.find("FallbackCutCount()") != std::string::npos,
				L"the gate's fallback cut count has a production reader (the HDR inference status)");
		}

		// HI-3 unit contract (green before and after): the armed gate given a resolved sequence uses the shared U7 decision; sequence 0
		// uses the local law and says so; unarmed, the same decision without a switch.
		TEST_METHOD(HI3ArmedGateUsesTheSharedCutForAResolvedSequence)
		{
			using namespace HdrVetoVisibility;
			VideoStateComPtr sdr(new VideoState());
			sdr->valid = true;
			sdr->eotf = EOTF::SDR;
			const uint64_t generation = 5, first = 100, second = 101;
			g_cutAt = second;
			// The same shot (a slow pan): the local grid / histogram law reads no cut; only the shared U7 reader says there is one.
			const HdrVetoFrameStats a = Measure(SdrGrid(SceneLinear(3, 1.0, 0.01, 0)));
			const HdrVetoFrameStats b = Measure(SdrGrid(SceneLinear(3, 1.0, 0.01, 1)));
			{
				HdrVetoCaptureGate gate;
				gate.SetSceneReader(&SceneReader);
				gate.Arm(generation, sdr);
				gate.WantsSample(generation, 1000);
				gate.Observe(generation, a, first);
				gate.WantsSample(generation, 1001);
				const HdrVetoCaptureGate::Observation o = gate.Observe(generation, b, second);
				Assert::IsTrue(o.cut && o.switchState != nullptr, L"armed + resolved: the shared cut switches");
				Assert::IsFalse(o.usedFallback);
				Assert::AreEqual<uint64_t>(0u, gate.FallbackCutCount());
				Assert::AreEqual<uint64_t>(1u, gate.SharedCutHits());
			}
			{
				HdrVetoCaptureGate gate;
				gate.SetSceneReader(&SceneReader);
				gate.Arm(generation, sdr);
				gate.WantsSample(generation, 1000);
				gate.Observe(generation, a, 0);
				gate.WantsSample(generation, 1001);
				const HdrVetoCaptureGate::Observation o = gate.Observe(generation, b, 0);
				Assert::IsFalse(o.cut, L"unresolved: the local law, which reads no cut in a pan");
				Assert::IsTrue(o.usedFallback && o.fallbackReason != nullptr, L"the fallback is reported with its reason");
				Assert::IsTrue(gate.FallbackCutCount() >= 1u);
			}
			{
				HdrVetoCaptureGate gate;   // negative control: never armed
				gate.SetSceneReader(&SceneReader);
				gate.WantsSample(generation, 1000);
				gate.Observe(generation, a, first);
				gate.WantsSample(generation, 1100);
				const HdrVetoCaptureGate::Observation o = gate.Observe(generation, b, second);
				Assert::IsTrue(o.cut && o.switchState == nullptr, L"unarmed: the same shared decision, no switch");
			}
		}
	};

	// ---- P-INPUT K (HI-2, owner Q1 YES): the SDR veto carries across an epoch change when the colorimetry is unchanged ----------
	// Colorimetry key = colorspace, eotf, hdrInfoFrame, lldvIndicated, dolbyVisionTunnel (not signalKey, rate, mode or bit depth).
	namespace HdrVetoCarry
	{
		inline HdrInferenceTracker VetoedTracker(const HdrInferenceSignal& signal, uint64_t& now)
		{
			HdrInferenceTracker tracker = InferredTracker(signal, now);
			Shot(tracker, now, 1000, true);
			Shot(tracker, now, 1000, true);
			Shot(tracker, now, 1000, false);   // the cut flips
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr, L"fixture: vetoed");
			return tracker;
		}

		inline bool Has(const char* text, const char* part) { return text != nullptr && std::strstr(text, part) != nullptr; }
		inline std::wstring W(const char* text) { const std::string s = text ? text : ""; return std::wstring(s.begin(), s.end()); }
	}

	TEST_CLASS(HdrVetoCarryTests)
	{
	public:
		// Red at c9a7edae8 (goes back to Waiting): a mode / rate change with the same colorimetry keeps the veto, visibly.
		TEST_METHOD(HI2VetoCarriesAcrossAModeChangeWithTheSameColorimetry)
		{
			using namespace HdrVetoCarry;
			uint64_t now = 0;
			const HdrInferenceSignal signal = LldvSignal();
			HdrInferenceTracker tracker = VetoedTracker(signal, now);
			const uint64_t epoch = tracker.Epoch();
			HdrInferenceSignal changed = signal;
			changed.signalKey = signal.signalKey + 1;   // another mode / rate: a new epoch
			changed.bitDepth = 10;                      // bit depth is not colorimetry
			tracker.OnSignal(changed, now);
			Assert::IsTrue(tracker.Epoch() > epoch, L"a new epoch");
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr, W(tracker.Reason()).c_str());
			Assert::IsFalse(tracker.IsInferredPq());
			Assert::IsTrue(Has(tracker.Reason(), "SDR veto kept"), W(tracker.Reason()).c_str());
			// It does not drift back to PQ after the stabilisation time either.
			const uint64_t confirm = tracker.Options().confirmMs;
			tracker.OnSignal(changed, now + 2 * confirm);
			tracker.OnTick(now + 2 * confirm);
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr, W(tracker.Reason()).c_str());
		}

		// Negative control (green before and after): another colorimetry ends the veto.
		TEST_METHOD(HI2ColorimetryChangeEndsTheVeto)
		{
			using namespace HdrVetoCarry;
			{
				uint64_t now = 0;
				const HdrInferenceSignal signal = LldvSignal();
				HdrInferenceTracker tracker = VetoedTracker(signal, now);
				HdrInferenceSignal lldv = signal;   // still eligible, another key: the Dolby VSIF now says LLDV
				lldv.lldvIndicated = true;
				lldv.signalKey = signal.signalKey + 1;
				tracker.OnSignal(lldv, now);
				Assert::IsTrue(tracker.State() == HdrInferenceState::Waiting, W(tracker.Reason()).c_str());
			}
			for (int field = 0; field < 3; ++field)
			{
				uint64_t now = 0;
				const HdrInferenceSignal signal = LldvSignal();
				HdrInferenceTracker tracker = VetoedTracker(signal, now);
				HdrInferenceSignal other = signal;
				other.signalKey = signal.signalKey + 1;
				if (field == 0) other.colorspace = ColorSpace::REC_709;
				if (field == 1) other.eotf = EOTF::PQ;
				if (field == 2) other.hdrInfoFrame = true;
				tracker.OnSignal(other, now);
				Assert::IsTrue(tracker.State() != HdrInferenceState::VetoedSdr, L"another colorimetry: the veto ends");
				HdrInferenceSignal back = signal;   // the BT.2020 SDR signal again, after a colorimetry change (not a gap)
				back.signalKey = signal.signalKey + 2;
				tracker.OnSignal(back, now + 100);
				Assert::IsTrue(tracker.State() == HdrInferenceState::Waiting, W(tracker.Reason()).c_str());
			}
		}

		// Red at c9a7edae8 for the carry: a signal gap within resumeWindowMs with the same colorimetry resumes the veto.
		TEST_METHOD(HI2VetoResumesAfterAGapWithinTheWindow)
		{
			using namespace HdrVetoCarry;
			uint64_t now = 0;
			const HdrInferenceSignal signal = LldvSignal();
			HdrInferenceTracker tracker = VetoedTracker(signal, now);
			const uint64_t window = tracker.Options().resumeWindowMs;
			Assert::IsTrue(window > 0, L"fixture: a resume window");
			HdrInferenceSignal invalid = signal;
			invalid.valid = false;
			tracker.OnSignal(invalid, now);
			Assert::IsFalse(tracker.IsInferredPq(), L"never PQ during the gap");
			tracker.OnTick(now + window / 2);
			Assert::IsFalse(tracker.IsInferredPq());
			HdrInferenceSignal back = signal;
			back.signalKey = signal.signalKey + 1;   // back at another rate (Apple TV match frame rate), same colorimetry
			tracker.OnSignal(back, now + window / 2);
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr, W(tracker.Reason()).c_str());
			Assert::IsFalse(tracker.IsInferredPq());
			Assert::IsTrue(Has(tracker.Reason(), "SDR veto"), W(tracker.Reason()).c_str());
		}

		// Green before and after: beyond the window the veto is not carried (stabilise from scratch, as today).
		TEST_METHOD(HI2GapBeyondTheWindowEndsTheVetoAsToday)
		{
			using namespace HdrVetoCarry;
			uint64_t now = 0;
			const HdrInferenceSignal signal = LldvSignal();
			HdrInferenceTracker tracker = VetoedTracker(signal, now);
			const uint64_t window = tracker.Options().resumeWindowMs;
			HdrInferenceSignal invalid = signal;
			invalid.valid = false;
			tracker.OnSignal(invalid, now);
			tracker.OnTick(now + window + 1);
			tracker.OnSignal(invalid, now + window + 1);
			tracker.OnSignal(signal, now + window + 2);
			Assert::IsTrue(tracker.State() == HdrInferenceState::Waiting, W(tracker.Reason()).c_str());
		}

		// Green before and after: the PQ paths (mode change keeps PQ; a gap suspends and resumes PQ) are unchanged.
		TEST_METHOD(HI2PqPathsAreUnchanged)
		{
			uint64_t now = 0;
			const HdrInferenceSignal signal = LldvSignal();
			HdrInferenceTracker tracker = InferredTracker(signal, now);
			HdrInferenceSignal changed = signal;
			changed.signalKey = signal.signalKey + 1;
			tracker.OnSignal(changed, now);
			Assert::IsTrue(tracker.State() == HdrInferenceState::InferredPq, L"PQ stays PQ across a mode change");
			HdrInferenceSignal invalid = changed;
			invalid.valid = false;
			tracker.OnSignal(invalid, now + 100);
			Assert::IsTrue(tracker.State() == HdrInferenceState::Suspended);
			tracker.OnSignal(changed, now + 100 + tracker.Options().resumeWindowMs / 2);
			Assert::IsTrue(tracker.IsInferredPq(), L"resumed PQ");
		}

		// Green before and after: Bill's original heuristic has no epochs, no veto and no suspension.
		TEST_METHOD(HI2OriginalHeuristicPathIsUnchanged)
		{
			HdrInferenceOptions options;
			options.originalHeuristic = true;
			HdrInferenceTracker tracker;
			tracker.SetOptions(options);
			const HdrInferenceSignal signal = LldvSignal();
			uint64_t now = 0;
			tracker.OnSignal(signal, now);
			now += options.confirmMs;
			tracker.OnSignal(signal, now);
			Assert::IsTrue(tracker.IsInferredPq(), L"fixture: confirmed");
			Assert::IsFalse(tracker.WantsPictureStatistics(), L"no SDR veto on the original path");
			HdrInferenceSignal changed = signal;
			changed.signalKey = signal.signalKey + 1;
			tracker.OnSignal(changed, now);
			Assert::IsTrue(tracker.IsInferredPq(), L"no signal epochs: a mode change keeps the candidate");
			HdrInferenceSignal invalid = changed;
			invalid.valid = false;
			tracker.OnSignal(invalid, now + 100);
			Assert::IsTrue(tracker.State() != HdrInferenceState::Suspended && !tracker.IsInferredPq(), L"no suspension");
			tracker.OnSignal(changed, now + 200);
			Assert::IsTrue(tracker.State() == HdrInferenceState::Waiting, L"stabilises again");
		}

		// F94: VetoedSdr keeps measuring pictures and disengages back to InferredPq only after
		// sustained real PQ HDR shots (shotsRequired cuts with BT.2408 diffuseWhite < diffuseNeeded
		// and specular highlights p999 > diffuseNeeded, !sdrEvidence). Negative controls prove
		// uninitialized frames (diffuseNeeded == 0), bright SDR without specular clip, and dim SDR
		// never falsely clear the SDR veto.
		TEST_METHOD(F94_VetoedSdr_ReturnsToInferredPqAfterSustainedHdrShots)
		{
			uint64_t now = 0;
			HdrInferenceTracker tracker = InferredTracker(Hdr10FlagDroppedSignal(), now);

			// 1. Drive tracker into VetoedSdr using real measured SDR frames across shotsRequired cuts.
			const auto sdrLinear = SceneLinear(3u, 1.6, 0.01);
			const HdrVetoFrameStats sdrStats = Measure(SdrGrid(sdrLinear));
			Assert::IsTrue(sdrStats.measured && sdrStats.activePicture && sdrStats.sdrEvidence);
			auto feedStatsShot = [&](const HdrVetoFrameStats& stats, uint64_t ms, bool leadingCut = true) {
				HdrInferenceUpdate last;
				for (uint64_t t = 0; t < ms; t += 50)
				{
					HdrPictureObservation obs;
					obs.measured = stats.measured;
					obs.activePicture = stats.activePicture;
					obs.sdrEvidence = stats.sdrEvidence;
					obs.cut = leadingCut && t == 0;
					obs.fractionAt880 = stats.fractionAtHigh;
					obs.p999 = stats.p999;
					obs.diffuseWhite = stats.diffuseWhite;
					obs.diffuseNeeded = stats.diffuseNeeded;
					obs.diffuseBlocked = stats.diffuseBlocked;
					const HdrInferenceUpdate u = tracker.OnPicture(obs, now);
					if (u.event != HdrInferenceEvent::None || u.effectiveChanged)
						last = u;
					now += 50;
				}
				return last;
			};
			feedStatsShot(sdrStats, 1000, true);
			feedStatsShot(sdrStats, 1000, true);
			Assert::IsTrue(tracker.VetoArmed());
			const HdrInferenceUpdate vetoed = feedStatsShot(sdrStats, 50, true);
			Assert::IsTrue(vetoed.event == HdrInferenceEvent::VetoAtCut && vetoed.effectiveChanged);
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr);
			Assert::IsTrue(tracker.WantsPictureStatistics(), L"F94: must keep measuring in VetoedSdr");

			// 2. Negative control A: uninitialized diffuseNeeded == 0 must NEVER clear VetoedSdr.
			{
				HdrVetoFrameStats zeroCut;
				zeroCut.measured = true;
				zeroCut.activePicture = true;
				zeroCut.sdrEvidence = false;
				zeroCut.diffuseWhite = 450u;
				zeroCut.diffuseNeeded = 0u;
				zeroCut.p999 = 800u;
				for (uint32_t s = 0; s < tracker.Options().shotsRequired + 1; ++s)
				{
					const HdrInferenceUpdate u = feedStatsShot(zeroCut, 1000, true);
					Assert::IsFalse(u.effectiveChanged, L"diffuseNeeded == 0 must not clear SDR veto");
				}
				Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr);
			}

			// 3. Negative control B: bright SDR without specular clip (diffuseWhite >= diffuseNeeded)
			// must NEVER clear VetoedSdr.
			{
				HdrVetoFrameStats brightSdr;
				brightSdr.measured = true;
				brightSdr.activePicture = true;
				brightSdr.sdrEvidence = false;
				brightSdr.diffuseWhite = 700u;
				brightSdr.diffuseNeeded = sdrStats.diffuseNeeded;
				brightSdr.p999 = 840u;
				for (uint32_t s = 0; s < tracker.Options().shotsRequired + 1; ++s)
				{
					const HdrInferenceUpdate u = feedStatsShot(brightSdr, 1000, true);
					Assert::IsFalse(u.effectiveChanged, L"bright SDR diffuseWhite >= diffuseNeeded must not clear SDR veto");
				}
				Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr);
			}

			// 4. Negative control C: dim SDR (p999 <= diffuseNeeded) must NEVER clear VetoedSdr.
			{
				HdrVetoFrameStats dimSdr;
				dimSdr.measured = true;
				dimSdr.activePicture = true;
				dimSdr.sdrEvidence = false;
				dimSdr.diffuseWhite = 400u;
				dimSdr.diffuseNeeded = sdrStats.diffuseNeeded;
				dimSdr.p999 = 520u;
				for (uint32_t s = 0; s < tracker.Options().shotsRequired + 1; ++s)
				{
					const HdrInferenceUpdate u = feedStatsShot(dimSdr, 1000, true);
					Assert::IsFalse(u.effectiveChanged, L"dim SDR without HDR speculars must not clear SDR veto");
				}
				Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr);
			}

			// 5. Positive control: sustained real measured PQ HDR shots (BT.2408 diffuse white <= 203 nits,
			// specular highlights > 221 nits) across shotsRequired cuts disengage VetoedSdr -> InferredPq.
			const auto pqLinear = SceneLinear(5u, 1.0, 0.01);
			const HdrVetoFrameStats pqStats = Measure(PqGrid(pqLinear, 203.0, 1000.0));
			Assert::IsTrue(pqStats.measured && pqStats.activePicture && !pqStats.sdrEvidence);
			Assert::IsTrue(pqStats.diffuseNeeded > 0u && pqStats.diffuseWhite < pqStats.diffuseNeeded && pqStats.p999 > pqStats.diffuseNeeded,
				L"real 1000-nit PQ frame satisfies BT.2408 HDR statistics");
			HdrInferenceUpdate restored;
			for (uint32_t s = 0; s < tracker.Options().shotsRequired; ++s)
				restored = feedStatsShot(pqStats, 1000, true);
			Assert::IsTrue(restored.event == HdrInferenceEvent::NewEpoch, L"F94: final HDR shot must emit NewEpoch");
			Assert::IsTrue(restored.effectiveChanged, L"F94: returning from VetoedSdr to InferredPq must set effectiveChanged");
			Assert::IsTrue(tracker.IsInferredPq(), L"F94: tracker must return to InferredPq");
			Assert::IsTrue(tracker.State() == HdrInferenceState::InferredPq);
			Assert::AreEqual(0u, tracker.ShotsWithEvidence(), L"F94: veto shot counters reset cleanly on recovery");
		}
	};
}
