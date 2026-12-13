// The room-light sensor filter (AmbientAdapt::Filter): step responses (asymmetric taus), median
// rejection, sensor loss hold and decay. CF-C CLEANUP: the ambient_adapt black-lift maths built on it
// (quantisation with hysteresis, cut-only jumps and slew, strength / off guards, FillStatus) was
// deleted with its tests, as were the SDR black-lift (SdrAmbientLift) tests when that dead code went.
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/colour/display_mapping/AmbientAdaptation.h>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
    AmbientAdapt::Settings On()
    {
        AmbientAdapt::Settings s;
        s.screenReflectNitsPerLux = 0.01;
        s.maxBlackNits = 1.0;
        s.tauUpSeconds = 15.0;
        s.tauDownSeconds = 90.0;
        return s;
    }

    double LogState(const AmbientAdapt::Filter& f)
    {
        return std::log2(f.SmoothedLux() + AmbientAdapt::kLuxOffset);
    }

    bool SameBits(double a, double b)
    {
        return std::memcmp(&a, &b, sizeof(double)) == 0;
    }
}

namespace VideoProcessorTest
{
    TEST_CLASS(AmbientAdaptationTests)
    {
    public:
        TEST_METHOD(StepUpFollowsTauUpInLogLux)
        {
            AmbientAdapt::Filter f;
            f.Configure(On());
            double t = 0.0;
            for (; t < 10.0; t += 1.0) f.AddReading(0.0, t);
            Assert::AreEqual(0.0, f.SmoothedLux(), 0.0, L"dark room: exactly 0 lux");
            const double from = LogState(f);
            const double to = std::log2(100.0 + AmbientAdapt::kLuxOffset);
            // The median of 5 turns at the third 100-lux reading (t = 12).
            f.AddReading(100.0, 10.0);
            f.AddReading(100.0, 11.0);
            Assert::AreEqual(from, LogState(f), 1e-12, L"two readings do not move the median");
            for (t = 12.0; t < 12.0 + 15.0; t += 1.0) f.AddReading(100.0, t);
            const double fraction = (LogState(f) - from) / (to - from);
            Assert::AreEqual(1.0 - std::exp(-1.0), fraction, 1e-9, L"63 % after tau_up (15 s)");
        }

        TEST_METHOD(StepDownFollowsTauDown)
        {
            AmbientAdapt::Filter f;
            f.Configure(On());
            double t = 0.0;
            for (; t < 10.0; t += 1.0) f.AddReading(200.0, t);
            const double from = LogState(f);
            const double to = std::log2(5.0 + AmbientAdapt::kLuxOffset);
            f.AddReading(5.0, 10.0);
            f.AddReading(5.0, 11.0);
            for (t = 12.0; t < 12.0 + 90.0; t += 1.0) f.AddReading(5.0, t);
            const double fraction = (LogState(f) - from) / (to - from);
            Assert::AreEqual(1.0 - std::exp(-1.0), fraction, 1e-9, L"63 % after tau_down (90 s)");
            // Asymmetric: after 15 s down it is far less than 63 % of the way.
            AmbientAdapt::Filter g;
            g.Configure(On());
            for (t = 0.0; t < 10.0; t += 1.0) g.AddReading(200.0, t);
            for (; t < 12.0 + 15.0; t += 1.0) g.AddReading(5.0, t);
            Assert::IsTrue((LogState(g) - from) / (to - from) < 0.2);
        }

        TEST_METHOD(MedianRejectsFlickerAndAPersonWalkingPast)
        {
            AmbientAdapt::Filter f;
            f.Configure(On());
            double t = 0.0;
            for (; t < 10.0; t += 1.0) f.AddReading(50.0, t);
            const double steady = f.SmoothedLux();
            f.AddReading(5000.0, t); t += 1.0;   // a flash / lamp flicker
            Assert::IsTrue(SameBits(steady, f.SmoothedLux()), L"one outlier changes nothing");
            for (int i = 0; i < 3; ++i) { f.AddReading(50.0, t); t += 1.0; }
            f.AddReading(1.0, t); t += 1.0;       // a person shading the sensor for two readings
            f.AddReading(1.0, t); t += 1.0;
            Assert::IsTrue(SameBits(steady, f.SmoothedLux()), L"two outliers change nothing");
            f.AddReading(std::nan(""), t);
            Assert::IsTrue(SameBits(steady, f.SmoothedLux()), L"non-finite readings are ignored");
        }

        TEST_METHOD(SensorLossHoldsThenDecaysTowardOff)
        {
            AmbientAdapt::Filter f;
            f.Configure(On());
            for (double t = 0.0; t <= 10.0; t += 1.0) f.AddReading(100.0, t);
            const double held = f.SmoothedLux();
            f.Tick(14.0);
            Assert::IsFalse(f.Holding(), L"within the loss time nothing happens");
            f.Tick(20.0);
            Assert::IsTrue(f.Holding());
            Assert::IsTrue(SameBits(held, f.SmoothedLux()), L"held exactly");
            f.Tick(10.0 + AmbientAdapt::kSensorLossSeconds + AmbientAdapt::kHoldSeconds);
            Assert::IsTrue(f.Holding() && SameBits(held, f.SmoothedLux()), L"held for the whole hold time");
            f.Tick(10.0 + AmbientAdapt::kSensorLossSeconds + AmbientAdapt::kHoldSeconds + 30.0);
            Assert::IsTrue(f.Decaying());
            Assert::IsTrue(f.SmoothedLux() < held && f.SmoothedLux() > 0.0, L"decaying toward off");
            Assert::IsTrue(f.Valid());
            f.Tick(10000.0);
            Assert::IsTrue(f.Lost());
            Assert::IsFalse(f.Valid(), L"decayed to off: invalid");
            Assert::AreEqual(0.0, f.SmoothedLux(), 0.0);
            // A new reading starts afresh (no ramp from the old state).
            f.AddReading(30.0, 10001.0);
            Assert::AreEqual(30.0, f.SmoothedLux(), 1e-9);
        }

        TEST_METHOD(InvalidTauSettingsSanitizeToDefaults)
        {
            const AmbientAdapt::Settings defaults{};
            AmbientAdapt::Filter f;

            AmbientAdapt::Settings bad = On();
            bad.tauUpSeconds = 0.0;
            bad.tauDownSeconds = -10.0;
            f.Configure(bad);
            Assert::AreEqual(defaults.tauUpSeconds, f.GetSettings().tauUpSeconds, 0.0,
                L"zero tauUpSeconds must sanitize to default");
            Assert::AreEqual(defaults.tauDownSeconds, f.GetSettings().tauDownSeconds, 0.0,
                L"negative tauDownSeconds must sanitize to default");

            bad.tauUpSeconds = std::numeric_limits<double>::quiet_NaN();
            bad.tauDownSeconds = std::numeric_limits<double>::infinity();
            f.Configure(bad);
            Assert::AreEqual(defaults.tauUpSeconds, f.GetSettings().tauUpSeconds, 0.0,
                L"NaN tauUpSeconds must sanitize to default");
            Assert::AreEqual(defaults.tauDownSeconds, f.GetSettings().tauDownSeconds, 0.0,
                L"infinite tauDownSeconds must sanitize to default");

            for (double t = 0.0; t < 10.0; t += 1.0) f.AddReading(0.0, t);
            const double from = LogState(f);
            const double to = std::log2(100.0 + AmbientAdapt::kLuxOffset);
            f.AddReading(100.0, 10.0);
            f.AddReading(100.0, 11.0);
            for (double t = 12.0; t < 12.0 + defaults.tauUpSeconds; t += 1.0) f.AddReading(100.0, t);
            Assert::AreEqual(1.0 - std::exp(-1.0), (LogState(f) - from) / (to - from), 1e-9,
                L"sanitized filter follows default tau_up");

            // Negative control: positive finite non-default taus are preserved verbatim.
            AmbientAdapt::Settings custom = On();
            custom.tauUpSeconds = 5.0;
            custom.tauDownSeconds = 30.0;
            AmbientAdapt::Filter g;
            g.Configure(custom);
            Assert::AreEqual(5.0, g.GetSettings().tauUpSeconds, 0.0);
            Assert::AreEqual(30.0, g.GetSettings().tauDownSeconds, 0.0);
        }

        TEST_METHOD(NonMonotonicTimestampsDoNotRewindStateOrPhase)
        {
            AmbientAdapt::Filter f;
            f.Configure(On());
            for (double t = 0.0; t <= 10.0; t += 1.0) f.AddReading(0.0, t);
            const double from = LogState(f);
            const double to = std::log2(100.0 + AmbientAdapt::kLuxOffset);

            // Out-of-order timestamps (< 10.0) enter the median window with dt == 0 without rewinding
            // m_lastUpdate or m_lastReading back from 10.0.
            f.AddReading(100.0, 4.0);
            f.AddReading(100.0, 3.0);
            f.AddReading(100.0, 2.0);
            Assert::AreEqual(0.0, f.SmoothedLux(), 0.0, L"backward timestamp advances state by dt = 0");
            f.Tick(14.0);   // 14.0 - 10.0 = 4.0 <= kSensorLossSeconds (would be 12.0 > 5.0 if rewound to 2.0)
            Assert::IsFalse(f.Holding(), L"m_lastReading must stay monotonic at 10.0");
            f.AddReading(100.0, 11.0);   // dt must be 11.0 - 10.0 = 1.0, not 11.0 - 2.0 = 9.0
            const double expectedOneSec = 1.0 - std::exp(-1.0 / 15.0);
            Assert::AreEqual(expectedOneSec, (LogState(f) - from) / (to - from), 1e-9,
                L"m_lastUpdate must stay monotonic at 10.0 so next step uses dt = 1.0 s");

            // Once Tick enters Decaying at t = 95.0, an out-of-order Tick(20.0) must return early
            // without reverting phase to Holding or altering SmoothedLux.
            const double decayTick = 11.0 + AmbientAdapt::kSensorLossSeconds + AmbientAdapt::kHoldSeconds + 20.0;
            f.Tick(decayTick);
            Assert::IsTrue(f.Decaying());
            const double decayed = f.SmoothedLux();
            f.Tick(20.0);
            Assert::IsTrue(f.Decaying(), L"backward Tick must not revert Decaying to Holding");
            Assert::IsTrue(SameBits(decayed, f.SmoothedLux()), L"backward Tick must not alter state");
        }
    };
}
