// The room-light sensor filter (AmbientAdapt::Filter): step responses (asymmetric taus), median
// rejection, sensor loss hold and decay. CF-C CLEANUP: the ambient_adapt black-lift maths built on it
// (quantisation with hysteresis, cut-only jumps and slew, strength / off guards, FillStatus) was
// deleted with its tests, as were the SDR black-lift (SdrAmbientLift) tests when that dead code went.
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/colour/display_mapping/AmbientAdaptation.h>
#include <cmath>
#include <cstring>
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
    };
}
