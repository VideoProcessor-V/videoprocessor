// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// FinalSeal Zone C additive red-team hardening tests (CPU-only, MSVC C++14 clean).
// Covers real production C++ code paths with same-input negative controls across
// live UI-to-Pixel sweep coverage gaps and compliance-hardened helpers:
//   - SdrToneShape (sdr_tone_shape, knee monotonicity, headroom, sdr_contrast_recovery, GrainGate)
//   - DetailPulse (detail_pulse_stabilise cap clamp, window frames, decay, scale)
//   - TextureRestore (texture_restore clamp, scale, tile size, shared U2/grain law constants)
//   - VpResync::PulldownResyncPolicy (modules/input/queue_timing/PulldownResync.h)
//   - Calibration::CctMcCamy (singular denominator quiet-NaN contract + D65 / D50 controls)

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "CppUnitTest.h"

#include <cmath>
#include <cstdint>
#include <limits>

#include <VP-V/modules/colour/sdr_tone_shape/SdrToneShape.h>
#include <VP-V/modules/input/queue_timing/PulldownResync.h>
#include <VP-V/modules/output/calibration_lut/pattern_lib/ColorMath.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvFinalSealZoneCTestHardeningRedTests
{
	TEST_CLASS(FinalSealZoneCTestHardeningRedTests)
	{
	public:
		// SdrToneShape: knee strength monotonicity + above-white preservation + non-finite headroom negative control.
		BEGIN_TEST_METHOD_ATTRIBUTE(SdrToneShape_KneeMonotonicityAndAboveWhiteCarry)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SdrToneShape_KneeMonotonicityAndAboveWhiteCarry)
		{
			SdrToneShape::Settings off{};
			Assert::IsFalse(SdrToneShape::Active(off), L"Default SdrToneShape settings must be inactive");
			Assert::AreEqual(0.0, SdrToneShape::EffectiveStrength(off), 0.0);

			SdrToneShape::Settings on{};
			on.knee = true;
			on.kneeStart = 0.80;
			on.kneeStrength = 0.75;
			Assert::IsTrue(SdrToneShape::Active(on), L"Enabling knee must activate SdrToneShape");
			Assert::AreEqual(0.75, SdrToneShape::EffectiveStrength(on), 1e-12);

			// Above knee start, stronger roll-off strictly compresses output relative to linear identity (strength=0).
			const double yIdentity = SdrToneShape::Map(0.95, 2.4, 0.0, 0.80, 0.0);
			const double yMild = SdrToneShape::Map(0.95, 2.4, 0.0, 0.80, 0.40);
			const double yStrong = SdrToneShape::Map(0.95, 2.4, 0.0, 0.80, 1.00);
			Assert::IsTrue(yIdentity > yMild && yMild > yStrong,
				L"SdrToneShape::Map must compress highlights strictly monotonically with kneeStrength");

			// Above-white (> 1.0) must remain strictly above reference white even at full strength=1.0.
			const double yRefWhite = SdrToneShape::Map(1.0, 2.4, 0.0, 0.80, 1.00);
			const double yAboveWhite = SdrToneShape::Map(1.15, 2.4, 0.0, 0.80, 1.00);
			Assert::IsTrue(yAboveWhite > yRefWhite,
				L"SdrToneShape::Map must preserve strictly increasing above-white at strength=1.0");

			// Below-black sign preservation (same-input negative control vs unshaped).
			const double yBelow = SdrToneShape::Map(-0.08, 2.4, 0.0, 0.80, 1.00);
			Assert::AreEqual(-0.08, yBelow, 1e-12, L"Below-black input must preserve exact sign and magnitude");

			// Non-finite headroom must sanitize to 0.0 (identity at v=1.0, strength=0).
			const double nan = std::numeric_limits<double>::quiet_NaN();
			Assert::AreEqual(1.0, SdrToneShape::Map(1.0, 2.4, nan, 0.80, 0.0), 1e-12);
		}

		// SdrToneShape: EffectiveRecovery and GrainGate enforce bounds and sanitize hostile inputs.
		BEGIN_TEST_METHOD_ATTRIBUTE(SdrToneShape_EffectiveRecoveryAndGrainGateBounds)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SdrToneShape_EffectiveRecoveryAndGrainGateBounds)
		{
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = (std::numeric_limits<double>::infinity)();

			SdrToneShape::Settings autoRec{};
			autoRec.recovery = -1.0; // auto follows profile recovery
			Assert::AreEqual(1.25, SdrToneShape::EffectiveRecovery(autoRec, 1.25), 1e-12);
			Assert::AreEqual(2.0, SdrToneShape::EffectiveRecovery(autoRec, 5.0), 1e-12);
			Assert::AreEqual(0.0, SdrToneShape::EffectiveRecovery(autoRec, nan), 0.0);
			Assert::AreEqual(0.0, SdrToneShape::EffectiveRecovery(autoRec, inf), 0.0);

			// Negative control: explicit recovery=0.0 overrides non-zero profile recovery.
			SdrToneShape::Settings explicitOff{};
			explicitOff.recovery = 0.0;
			Assert::AreEqual(0.0, SdrToneShape::EffectiveRecovery(explicitOff, 1.5), 0.0);

			// GrainGate: clean image (0 codes) stays open (1.0); heavy grain (3.0 10-bit codes) closes (0.0).
			Assert::AreEqual(1.0, SdrToneShape::GrainGate(0.0, 10), 1e-12);
			Assert::AreEqual(1.0, SdrToneShape::GrainGate(nan, 10), 1e-12);
			const double midGate = SdrToneShape::GrainGate(1.5, 10);
			Assert::IsTrue(midGate > 0.0 && midGate < 1.0, L"GrainGate at midpoint must smoothly attenuate");
			Assert::AreEqual(0.0, SdrToneShape::GrainGate(3.0, 10), 1e-12);
		}

		// DetailPulse (detail_pulse_stabilise): ClampCap, WindowFrames, and DecayPerFrame reject hostile inputs.
		BEGIN_TEST_METHOD_ATTRIBUTE(DetailPulse_CapWindowAndDecaySanitizeHostileInputs)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DetailPulse_CapWindowAndDecaySanitizeHostileInputs)
		{
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = (std::numeric_limits<double>::infinity)();

			// Valid interior control preserved exactly.
			Assert::AreEqual(1.25, DetailPulse::ClampCap(1.25), 1e-12);
			// Hostile/out-of-range inputs clamped strictly to [kCapMin, kCapMax].
			Assert::AreEqual(DetailPulse::kCapMin, DetailPulse::ClampCap(nan), 0.0);
			Assert::AreEqual(DetailPulse::kCapMin, DetailPulse::ClampCap(0.25), 0.0);
			Assert::AreEqual(DetailPulse::kCapMax, DetailPulse::ClampCap(inf), 0.0);
			Assert::AreEqual(DetailPulse::kCapMax, DetailPulse::ClampCap(99.0), 0.0);

			// WindowFrames scales strictly with higher frame rate and falls back cleanly on non-finite rate.
			const int w24 = DetailPulse::WindowFrames(23.976);
			const int w60 = DetailPulse::WindowFrames(60.0);
			Assert::IsTrue(w60 > w24 && w24 >= 1, L"DetailPulse window frames must scale up with higher source Hz");
			Assert::AreEqual(w24, DetailPulse::WindowFrames(nan), L"Non-finite Hz must fall back to kReferenceHz");
			Assert::AreEqual(w24, DetailPulse::WindowFrames(-24.0), L"Negative Hz must fall back to kReferenceHz");

			// DecayPerFrame strictly in (0, 1) and closer to 1.0 at higher frame rate.
			const double d24 = DetailPulse::DecayPerFrame(23.976);
			const double d60 = DetailPulse::DecayPerFrame(60.0);
			Assert::IsTrue(d24 > 0.0 && d24 < d60 && d60 < 1.0,
				L"Per-frame decay must remain in (0,1) and increase toward 1.0 at higher frame rates");
		}

		// TextureRestore (texture_restore): Scale, TilePx, Clamp, and shared GrainSplit law constants.
		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestore_ScaleTilePxAndLawParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestore_ScaleTilePxAndLawParity)
		{
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = (std::numeric_limits<double>::infinity)();

			// At <= 2160 lines or hostile height, Scale stays exactly 1.0.
			Assert::AreEqual(1.0, TextureRestore::Scale(1080.0), 0.0);
			Assert::AreEqual(1.0, TextureRestore::Scale(2160.0), 0.0);
			Assert::AreEqual(1.0, TextureRestore::Scale(nan), 0.0);
			// Above 2160 lines, finite Scale grows linearly up to kMaxScale (2.5); +Inf returns 1.0 safely.
			Assert::IsTrue(TextureRestore::Scale(4320.0) > 1.0 && TextureRestore::Scale(4320.0) <= TextureRestore::kMaxScale);
			Assert::AreEqual(TextureRestore::kMaxScale, TextureRestore::Scale(100000.0), 0.0);
			Assert::AreEqual(1.0, TextureRestore::Scale(inf), 0.0);

			// TilePx must always be a positive multiple of kSubBlocks.
			const int t1 = TextureRestore::TilePx(1.0);
			const int t2 = TextureRestore::TilePx(2.0);
			Assert::IsTrue(t1 > 0 && (t1 % TextureRestore::kSubBlocks) == 0);
			Assert::IsTrue(t2 > t1 && (t2 % TextureRestore::kSubBlocks) == 0);

			// Clamp guards NaN and out-of-range values to [kCapMin, kCapMax].
			Assert::AreEqual(TextureRestore::kCapMin, TextureRestore::Clamp(nan, TextureRestore::kCapMin, TextureRestore::kCapMax), 0.0);
			Assert::AreEqual(TextureRestore::kCapMax, TextureRestore::Clamp(9.0, TextureRestore::kCapMin, TextureRestore::kCapMax), 0.0);
			Assert::AreEqual(1.5, TextureRestore::Clamp(1.5, TextureRestore::kCapMin, TextureRestore::kCapMax), 1e-12);
		}

		// PulldownResyncPolicy (modules/input/queue_timing/PulldownResync.h): LiveQueueReset absorb vs mixed FULL reset.
		BEGIN_TEST_METHOD_ATTRIBUTE(PulldownResync_AbsorbOnlyPureLiveQueueResetAndGuardUnknownRates)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PulldownResync_AbsorbOnlyPureLiveQueueResetAndGuardUnknownRates)
		{
			auto classOf = [](double hz) { return hz >= 50.0 ? 60 : 24; };

			// Pure LiveQueueReset FULL absorbs without resetting.
			VpResync::PulldownResyncPolicy::Input pureSeek{};
			pureSeek.changed = VpIndicator::Bit(VpIndicator::kFull);
			pureSeek.fullCause = VpResync::Cause::LiveQueueReset;
			pureSeek.anyOtherFull = false;
			const auto aAbsorb = VpResync::PulldownResyncPolicy::Decide(pureSeek, classOf);
			Assert::IsTrue(aAbsorb.absorb && !aAbsorb.reset,
				L"Pure LiveQueueReset FULL must absorb without dropping pulldown lock");

			// Same-input negative control: mixed interval (anyOtherFull=true) MUST reset.
			VpResync::PulldownResyncPolicy::Input mixed = pureSeek;
			mixed.anyOtherFull = true;
			const auto aMixed = VpResync::PulldownResyncPolicy::Decide(mixed, classOf);
			Assert::IsTrue(aMixed.reset && !aMixed.absorb,
				L"Mixed FULL interval (e.g. RendererReset + LiveQueueReset) must reset pulldown lock");

			// Timing-only with known class change resets; non-finite rate only rederives.
			VpResync::PulldownResyncPolicy::Input classChange{};
			classChange.changed = VpIndicator::Bit(VpIndicator::kTiming);
			classChange.oldHz = 23.976;
			classChange.newHz = 59.94;
			const auto aClass = VpResync::PulldownResyncPolicy::Decide(classChange, classOf);
			Assert::IsTrue(aClass.rederiveHz && aClass.reset && aClass.resetOnClassChange);

			VpResync::PulldownResyncPolicy::Input unknownRate = classChange;
			unknownRate.newHz = std::numeric_limits<double>::quiet_NaN();
			const auto aUnknown = VpResync::PulldownResyncPolicy::Decide(unknownRate, classOf);
			Assert::IsTrue(aUnknown.rederiveHz && !aUnknown.reset && !aUnknown.resetOnClassChange,
				L"Non-finite rate must rederive only without triggering false class-change reset");
		}

		// Calibration::CctMcCamy: singular denominator returns quiet NaN (never +/-Inf); D65 & D50 controls hold.
		BEGIN_TEST_METHOD_ATTRIBUTE(CctMcCamy_SingularDenominatorReturnsQuietNanWithControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CctMcCamy_SingularDenominatorReturnsQuietNanWithControls)
		{
			const double cctSingular = Calibration::CctMcCamy(Calibration::Chromaticity{ 0.4, 0.1858 });
			Assert::IsTrue(std::isnan(cctSingular) && !std::isinf(cctSingular),
				L"CctMcCamy must return quiet NaN on singular denominator c.y == 0.1858");

			const double cctD65 = Calibration::CctMcCamy(Calibration::Gamuts::D65());
			Assert::IsTrue(std::isfinite(cctD65) && std::fabs(cctD65 - 6504.0) <= 15.0,
				L"CctMcCamy D65 control must match ~6504 K");

			const double cctD50 = Calibration::CctMcCamy(Calibration::Chromaticity{ 0.34567, 0.35850 });
			Assert::IsTrue(std::isfinite(cctD50) && std::fabs(cctD50 - 5003.0) <= 25.0,
				L"CctMcCamy D50 control must match ~5003 K");
		}
	};
}
