// Intent interpreter items 2-5 (2026-10-17): the shot observer (runs when any one
// function is on, idle when all are off, shot boundaries, shadow statistics handed
// through, the descriptor), the ambient target-black identity at strength 0 / off,
// the GUI's lux feed and status text, and the renderer's parsing of every key
// (through the renderer DLL's settings dump, no GPU).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/colour/appearance/AmbientState.h>
#include <VP-V/core/lib/BlackIntent.h>
#include <VP-V/core/lib/IntentDescriptor.h>
#include <VP-V/core/lib/IntentInterpreterObserver.h>
#include <VP-V/core/lib/IntentInterpreterSupport.h>
#include <ActivePictureEvidence.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/modules/control/config/VpvProfileQueueAdvice.h>
#include <VP-V/modules/input/queue_timing/QueueLookahead.h>
#include <QueueConfiguration.h>
#include <ConfigFile.h>
#include <RendererProfileConfig.h>
#include <vprenderer/AlphaQueuePolicy.h>
#include <VP-V/modules/input/queue_timing/VpQueueRules.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <chrono>
#include <cstdlib>
#include <Windows.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>
#include <memory>
#include <sstream>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
    namespace
    {
        ContentIntent::LumaGrid TexturedGrid(uint32_t seed, int low, int high)
        {
            ContentIntent::LumaGrid g;
            g.width = 192;
            g.height = 108;
            g.luma.resize(192u * 108u);
            uint32_t state = seed;
            for (uint16_t& v : g.luma)
            {
                state = state * 1664525u + 1013904223u;
                v = static_cast<uint16_t>(low + static_cast<int>((state >> 8) % static_cast<uint32_t>(high - low)));
            }
            return g;
        }

        IntentInterpreter::FrameContext Film()
        {
            IntentInterpreter::FrameContext c;
            c.contentHz = 24.0;
            c.transfer = BlackIntent::Transfer::Gamma;
            c.sdrWhiteNits = 100.0;
            c.displayBlackNits = 0.05;
            return c;
        }

        std::string Here()
        {
            char here[MAX_PATH] = {};
            HMODULE self = nullptr;
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCSTR>(&Here), &self);
            GetModuleFileNameA(self, here, MAX_PATH);
            const std::string binary(here);
            return binary.substr(0, binary.find_last_of("\\/") + 1);
        }

        bool SameBits(double a, double b) { return std::memcmp(&a, &b, sizeof(double)) == 0; }
    }

    TEST_CLASS(IntentInterpreterTests)
    {
    public:
        TEST_METHOD(ObserverIdleWhenEveryFunctionIsOff)
        {
            IntentInterpreter::Observer observer;
            observer.Configure(IntentInterpreter::Switches(), IntentInterpreter::MotionSettings());
            Assert::IsFalse(observer.Active());
            for (uint64_t s = 1; s <= 10; ++s)
                observer.ObserveGrid(s, TexturedGrid(1, 100, 400), Film());
            Assert::AreEqual(uint64_t(0), observer.FramesObserved(), L"nothing computed");
            Assert::AreEqual(1.0, observer.AppliedMotionScale(5));
            Assert::IsFalse(observer.MotionStatus().enabled);
            Assert::AreEqual(uint64_t(0), observer.DisplayedCuts());
        }

        // CF-C AMBIENT: ambient_adapt is retired, so the ambient switch is no longer one of the functions that wake the
        // observer (its case was removed); the four live functions each still run it alone.
        TEST_METHOD(ObserverRunsWhenOnlyOneFunctionIsOn)
        {
            for (int which = 0; which < 4; ++which)
            {
                IntentInterpreter::Switches sw;
                sw.content = which == 0;
                sw.motion = which == 1;
                sw.black = which == 2;
                sw.display = which == 3;
                IntentInterpreter::Observer observer;
                observer.Configure(sw, IntentInterpreter::MotionSettings());
                Assert::IsTrue(observer.Active());
                for (uint64_t s = 1; s <= 4; ++s)
                    observer.ObserveGrid(s, TexturedGrid(1, 100, 400), Film());
                for (uint64_t s = 5; s <= 8; ++s)
                    observer.ObserveGrid(s, TexturedGrid(2, 500, 900), Film());
                Assert::AreEqual(uint64_t(8), observer.FramesObserved(), L"observed");
                Assert::AreEqual(size_t(2), observer.ShotsKnown(), L"the cut found");
                observer.AdvanceDisplay(1);
                observer.AdvanceDisplay(5);
                Assert::AreEqual(uint64_t(2), observer.DisplayedCuts(), L"both boundaries crossed");
                Assert::AreEqual(uint64_t(5), observer.DisplayedShotStart());
                // Motion intent off: the de-judder strength is never touched.
                if (!sw.motion)
                    Assert::AreEqual(1.0, observer.AppliedMotionScale(8));
            }
        }

        TEST_METHOD(ObserverShotBoundariesFormatChangeAndDiscontinuity)
        {
            // CF-C AMBIENT: the observer is woken by intent_content (the retired ambient switch was used before; neither
            // switch changes the shot logic).
            IntentInterpreter::Switches sw;
            sw.content = true;
            IntentInterpreter::Observer observer;
            observer.Configure(sw, IntentInterpreter::MotionSettings());
            uint64_t s = 0;
            for (int i = 0; i < 4; ++i) observer.ObserveGrid(++s, TexturedGrid(1, 100, 400), Film());
            // A discontinuity alone (lost frames) is no cut.
            IntentInterpreter::FrameContext gap = Film();
            gap.discontinuity = true;
            observer.ObserveGrid(++s, TexturedGrid(1, 100, 400), gap);
            Assert::AreEqual(size_t(1), observer.ShotsKnown(), L"no cut at a discontinuity");
            // A format change is a boundary.
            observer.ObserveGrid(++s, TexturedGrid(1, 100, 400), Film(), true);
            Assert::AreEqual(size_t(2), observer.ShotsKnown(), L"format change");
            // A hard cut.
            observer.ObserveGrid(++s, TexturedGrid(9, 520, 900), Film());
            Assert::AreEqual(size_t(3), observer.ShotsKnown(), L"cut");
            // Already-seen frames (a later walk) are ignored.
            observer.ObserveGrid(s, TexturedGrid(3, 100, 300), Film());
            Assert::AreEqual(uint64_t(7), observer.FramesObserved());
            // Display moves forward only.
            observer.AdvanceDisplay(7);
            observer.AdvanceDisplay(2);
            Assert::AreEqual(uint64_t(7), observer.DisplayedShotStart());
        }

        TEST_METHOD(ObserverHandsShadowStatisticsThrough)
        {
            IntentInterpreter::Switches sw;
            sw.black = true;
            IntentInterpreter::Observer observer;
            observer.Configure(sw, IntentInterpreter::MotionSettings());
            const ContentIntent::LumaGrid grid = TexturedGrid(5, 64, 300);
            const IntentInterpreter::FrameContext context = Film();
            observer.ObserveGrid(1, grid, context);
            observer.AdvanceDisplay(1);
            const BlackIntent::ShadowStats direct = BlackIntent::ShadowStatsFromCodes(grid.luma.data(), grid.luma.size(),
                10, true, context.transfer, context.gamma, context.sdrWhiteNits, context.displayBlackNits);
            const BlackIntent::ShadowStats handed = observer.DisplayedShadows();
            Assert::AreEqual(direct.valid, handed.valid);
            Assert::AreEqual(direct.p1Nits, handed.p1Nits);
            Assert::AreEqual(direct.p5Nits, handed.p5Nits);
            Assert::AreEqual(direct.p10Nits, handed.p10Nits);
            Assert::AreEqual(direct.samples, handed.samples);
            // Black protection off: no shadow measurement at all (CF-C AMBIENT: woken by intent_content, the retired
            // ambient switch was used before).
            IntentInterpreter::Switches contentOnly;
            contentOnly.content = true;
            IntentInterpreter::Observer other;
            other.Configure(contentOnly, IntentInterpreter::MotionSettings());
            other.ObserveGrid(1, grid, context);
            other.AdvanceDisplay(1);
            Assert::IsFalse(other.DisplayedShadows().valid);
            Assert::AreEqual(0u, other.DisplayedShadows().samples);
        }

        TEST_METHOD(DescriptorFieldsAndPrecedence)
        {
            IntentInterpreter::Switches sw;
            sw.display = true;
            IntentInterpreter::Observer observer;
            observer.Configure(sw, IntentInterpreter::MotionSettings());
            observer.SetContentField(IntentField<ContentClass>::Make(ContentClass::Film, IntentSource::DvL11));
            observer.SetDisplayField(IntentField<float>::Make(4.4f, IntentSource::DvL1));
            observer.SetAmbientField(IntentField<float>::Make(0.2f, IntentSource::Inferred));
            const IntentDescriptor d = observer.Descriptor();
            Assert::IsTrue(d.content.valid && d.content.value == ContentClass::Film && d.content.source == IntentSource::DvL11);
            Assert::AreEqual(4.4f, d.displayCompressionStops.value);
            Assert::IsFalse(d.motionScale.valid, L"motion off: no field");
            const IntentField<float> inferred = IntentField<float>::Make(0.55f, IntentSource::Inferred);
            const IntentField<float> dv2 = IntentField<float>::Make(0.40f, IntentSource::Dv2);
            Assert::AreEqual(0.40f, Prefer(inferred, dv2).value, L"Dv2 > Inferred");
            Assert::AreEqual(0.55f, Prefer(inferred, IntentField<float>()).value, L"Off never wins");
        }

        TEST_METHOD(AmbientTargetBlackIsBitIdenticalWhenOffOrAtStrengthZero)
        {
            const double owner = 0.0123456789;
            AmbientAdapt::Settings s;
            s.screenReflectNitsPerLux = 0.01;
            s.maxBlackNits = 1.0;
            AmbientAdapt::Filter filter;
            filter.Configure(s);
            for (double lux = 0.0; lux < 500.0; lux += 37.0)
            {
                filter.AddReading(lux, lux);
                IntentInterpreter::AmbientApplyState st;
                s.enabled = false;
                s.strength = 1.0;
                Assert::IsTrue(SameBits(owner, IntentInterpreter::AmbientStep(st, s, filter.Valid(), filter.SmoothedLux(),
                    owner, true, lux)), L"off: the owner's black, bit for bit");
                s.enabled = true;
                s.strength = 0.0;
                Assert::IsTrue(SameBits(owner, IntentInterpreter::AmbientStep(st, s, filter.Valid(), filter.SmoothedLux(),
                    owner, true, lux)), L"strength 0: the owner's black, bit for bit");
                Assert::IsFalse(st.valid);
            }
            // On: unchanged until a cut, then never below the owner's black.
            s.enabled = true;
            s.strength = 1.0;
            IntentInterpreter::AmbientApplyState st;
            filter.AddReading(100.0, 1000.0);
            const double before = IntentInterpreter::AmbientStep(st, s, true, 100.0, owner, false, 1000.0);
            Assert::IsTrue(SameBits(owner, before), L"no cut yet: no step");
            const double atCut = IntentInterpreter::AmbientStep(st, s, true, 100.0, owner, true, 1001.0);
            Assert::IsTrue(atCut >= owner, L"never below the owner's black");
            Assert::AreEqual(AmbientAdapt::QuantisedBlackNits(s, owner, 100.0), atCut, L"the quantised B_eff at the cut");
            // Sensor lost (filter invalid): back to the owner's black at a cut.
            const double lost = IntentInterpreter::AmbientStep(st, s, false, 0.0, owner, true, 1002.0);
            Assert::AreEqual(owner, lost);
        }

        TEST_METHOD(AmbientStepHoldsHysteresisAcrossSmallLuxFluctuationsAndResetsWhenCleared)
        {
            const double ownerBlack = 0.05;
            AmbientAdapt::Settings s;
            s.enabled = true;
            s.strength = 1.0;
            s.screenReflectNitsPerLux = 0.01;
            s.maxBlackNits = 1.0;

            // Invert B_eff = B * 2^(x / kStepsPerStop) = B + strength * reflect * lux.
            auto luxForStepPosition = [](double displayBlack, const AmbientAdapt::Settings& cfg, double stepPos) {
                const double targetNits = displayBlack * std::exp2(stepPos / AmbientAdapt::kStepsPerStop);
                return (targetNits - displayBlack) / (cfg.strength * cfg.screenReflectNitsPerLux);
            };

            // Step k = 6 (1 stop above ownerBlack = 0.05 nits -> 0.10 nits, well below maxBlackNits = 1.0).
            // Boundary between step k and k + 1 lies at x = k + 1 = 7.0; hysteresis half-band is kHysteresisSteps (0.25).
            constexpr int kBaseStep = 6;
            const double boundary = static_cast<double>(kBaseStep + 1);
            const double h = AmbientAdapt::kHysteresisSteps;
            const double luxInit = luxForStepPosition(ownerBlack, s, static_cast<double>(kBaseStep) + 0.5);
            const double luxJustBelow = luxForStepPosition(ownerBlack, s, boundary - 0.5 * h);
            const double luxJustAbove = luxForStepPosition(ownerBlack, s, boundary + 0.5 * h);
            const double luxBeyondUp = luxForStepPosition(ownerBlack, s, boundary + 2.0 * h);
            const double luxBeyondDown = luxForStepPosition(ownerBlack, s, boundary - 2.0 * h);

            const double step6 = ownerBlack * std::exp2(static_cast<double>(kBaseStep) / AmbientAdapt::kStepsPerStop);
            const double step7 = ownerBlack * std::exp2(static_cast<double>(kBaseStep + 1) / AmbientAdapt::kStepsPerStop);
            Assert::IsTrue(step7 > step6, L"adjacent 1/6-stop quantized levels must be distinct");

            const std::vector<double> jitterLux = {
                luxJustAbove, luxJustBelow, luxJustAbove, luxJustBelow, luxJustAbove, luxJustBelow
            };

            // 1. Same-input negative control (Rule 3): pre-fix 3-arg stateless QuantisedBlackNits MUST chatter
            //    across the step boundary on every fluctuation in jitterLux.
            double prevStateless = AmbientAdapt::QuantisedBlackNits(s, ownerBlack, luxInit);
            Assert::IsTrue(std::fabs(prevStateless - step6) <= 1e-12, L"initial stateless level lands on step k");
            size_t statelessTransitions = 0;
            for (size_t i = 0; i < jitterLux.size(); ++i)
            {
                const double q = AmbientAdapt::QuantisedBlackNits(s, ownerBlack, jitterLux[i]);
                const double expected = (i % 2 == 0) ? step7 : step6;
                Assert::IsTrue(std::fabs(q - expected) <= 1e-12,
                    L"negative control: stateless 3-arg QuantisedBlackNits alternates across the step boundary");
                if (!SameBits(q, prevStateless))
                    ++statelessTransitions;
                prevStateless = q;
            }
            Assert::AreEqual(jitterLux.size(), statelessTransitions,
                L"negative control: stateless 3-arg QuantisedBlackNits must chatter on every boundary crossing");

            // 2. Protected path: IntentInterpreter::AmbientStep at cuts holds step k across the EXACT SAME jitterLux.
            IntentInterpreter::AmbientApplyState st;
            double now = 10.0;
            const double initial = IntentInterpreter::AmbientStep(st, s, true, luxInit, ownerBlack, true, now);
            Assert::IsTrue(std::fabs(initial - step6) <= 1e-12, L"initial cut lands on step k");
            size_t protectedTransitions = 0;
            double prevProtected = initial;
            for (double lux : jitterLux)
            {
                now += 1.0;
                const double applied = IntentInterpreter::AmbientStep(st, s, true, lux, ownerBlack, true, now);
                Assert::IsTrue(SameBits(initial, applied),
                    L"AmbientStep must hold previous quantized black across small fluctuations within hysteresis band");
                if (!SameBits(applied, prevProtected))
                    ++protectedTransitions;
                prevProtected = applied;
            }
            Assert::AreEqual(size_t(0), protectedTransitions, L"no chatter within hysteresis band around lower step");

            // 3. Larger swing beyond the upper hysteresis band steps cleanly to step k + 1,
            //    holds step k + 1 across the exact same jitterLux, then steps back down beyond the lower band.
            now += 1.0;
            const double steppedUp = IntentInterpreter::AmbientStep(st, s, true, luxBeyondUp, ownerBlack, true, now);
            Assert::IsTrue(std::fabs(steppedUp - step7) <= 1e-12,
                L"lux swing beyond k + 1 + h must step cleanly to step k + 1");
            for (double lux : jitterLux)
            {
                now += 1.0;
                const double heldHigh = IntentInterpreter::AmbientStep(st, s, true, lux, ownerBlack, true, now);
                Assert::IsTrue(SameBits(steppedUp, heldHigh),
                    L"AmbientStep must also hold step k + 1 across small fluctuations within its hysteresis band");
            }
            now += 1.0;
            const double steppedDown = IntentInterpreter::AmbientStep(st, s, true, luxBeyondDown, ownerBlack, true, now);
            Assert::IsTrue(std::fabs(steppedDown - step6) <= 1e-12,
                L"lux swing below (k + 1) - h must step cleanly back down to step k");

            // 4a. Reset via s.enabled = false (and s.strength = 0.0): no stale step-7 hysteresis leaks across re-enable.
            now += 1.0;
            Assert::IsTrue(std::fabs(IntentInterpreter::AmbientStep(st, s, true, luxBeyondUp, ownerBlack, true, now) - step7) <= 1e-12,
                L"re-enter step k + 1 before disable-reset check");
            now += 1.0;
            Assert::IsTrue(std::fabs(IntentInterpreter::AmbientStep(st, s, true, luxJustBelow, ownerBlack, true, now) - step7) <= 1e-12,
                L"control before disable: luxJustBelow still holds step k + 1 while state is active");
            s.enabled = false;
            now += 1.0;
            Assert::IsTrue(SameBits(ownerBlack, IntentInterpreter::AmbientStep(st, s, true, luxBeyondUp, ownerBlack, true, now)),
                L"disabling returns ownerBlack bit-for-bit");
            Assert::IsFalse(st.valid, L"disabling clears AmbientApplyState::valid");
            s.enabled = true;
            now += 1.0;
            const double afterDisable = IntentInterpreter::AmbientStep(st, s, true, luxJustBelow, ownerBlack, true, now);
            Assert::IsTrue(std::fabs(afterDisable - step6) <= 1e-12,
                L"re-enabling after disable must reset hysteresis so luxJustBelow lands on step k, not stale step k + 1");

            // Also verify strength == 0 clears hysteresis identically.
            now += 1.0;
            Assert::IsTrue(std::fabs(IntentInterpreter::AmbientStep(st, s, true, luxBeyondUp, ownerBlack, true, now) - step7) <= 1e-12,
                L"enter step k + 1 before strength=0 reset check");
            s.strength = 0.0;
            now += 1.0;
            Assert::IsTrue(SameBits(ownerBlack, IntentInterpreter::AmbientStep(st, s, true, luxBeyondUp, ownerBlack, true, now)),
                L"strength 0 returns ownerBlack bit-for-bit");
            Assert::IsFalse(st.valid, L"strength 0 clears AmbientApplyState::valid");
            s.strength = 1.0;
            now += 1.0;
            const double afterZeroStrength = IntentInterpreter::AmbientStep(st, s, true, luxJustBelow, ownerBlack, true, now);
            Assert::IsTrue(std::fabs(afterZeroStrength - step6) <= 1e-12,
                L"restoring strength > 0 must reset hysteresis so luxJustBelow lands on step k, not stale step k + 1");

            // 4b. Reset via filterValid = false: no stale step-7 hysteresis leaks when the filter recovers.
            now += 1.0;
            Assert::IsTrue(std::fabs(IntentInterpreter::AmbientStep(st, s, true, luxBeyondUp, ownerBlack, true, now) - step7) <= 1e-12,
                L"enter step k + 1 before filterValid=false reset check");
            now += 1.0;
            Assert::IsTrue(std::fabs(IntentInterpreter::AmbientStep(st, s, true, luxJustBelow, ownerBlack, true, now) - step7) <= 1e-12,
                L"control before filterValid=false: luxJustBelow holds step k + 1");
            now += 1.0;
            Assert::IsTrue(SameBits(ownerBlack, IntentInterpreter::AmbientStep(st, s, false, 0.0, ownerBlack, true, now)),
                L"filterValid=false returns ownerBlack at cut");
            now += 1.0;
            const double afterFilterInvalid = IntentInterpreter::AmbientStep(st, s, true, luxJustBelow, ownerBlack, true, now);
            Assert::IsTrue(std::fabs(afterFilterInvalid - step6) <= 1e-12,
                L"recovering after filterValid=false must reset hysteresis so luxJustBelow lands on step k, not stale step k + 1");

            // 4c. Reset via ownerBlackNits change: halving ownerBlack shifts step 7 (0.05 * 2^(7/6)) onto step 13 of
            //     the new grid (0.025 * 2^(13/6)). Stale quantised state would hold step 13 at x = 13 - 0.5*h;
            //     a clean reset must land on step 12.
            now += 1.0;
            const double priorStep7 = IntentInterpreter::AmbientStep(st, s, true, luxBeyondUp, ownerBlack, true, now);
            Assert::IsTrue(std::fabs(priorStep7 - step7) <= 1e-12, L"enter step k + 1 before ownerBlack change");
            const double ownerBlack2 = ownerBlack * 0.5;
            constexpr int kShiftedStep = kBaseStep + 6;   // 1 stop lower ownerBlack => +6 steps on the 1/6-stop grid
            const double luxProbeOwner2 = luxForStepPosition(ownerBlack2, s, static_cast<double>(kShiftedStep + 1) - 0.5 * h);
            const double step12Owner2 = ownerBlack2 * std::exp2(static_cast<double>(kShiftedStep) / AmbientAdapt::kStepsPerStop);
            const double step13Owner2 = ownerBlack2 * std::exp2(static_cast<double>(kShiftedStep + 1) / AmbientAdapt::kStepsPerStop);
            // Negative control for 4c: prove stale priorStep7 WOULD hold step 13 on the new grid if not reset.
            const double staleIfNotReset = AmbientAdapt::QuantisedBlackNits(s, ownerBlack2, luxProbeOwner2, priorStep7);
            Assert::IsTrue(std::fabs(staleIfNotReset - step13Owner2) <= 1e-12,
                L"negative control: stale prior quantised level would falsely hold step 13 on the new ownerBlack grid");
            now += 1.0;
            const double afterOwnerChange = IntentInterpreter::AmbientStep(st, s, true, luxProbeOwner2, ownerBlack2, true, now);
            Assert::IsTrue(std::fabs(afterOwnerChange - step12Owner2) <= 1e-12,
                L"changing ownerBlackNits must reset hysteresis so probe lands on step 12, not stale step 13");
        }

        TEST_METHOD(AmbientLuxFromTheDetector)
        {
            Ambient::Settings settings;
            settings.luxLit = 25.0;
            Ambient::State state;
            double lux = -1.0;
            state.Configure(settings);
            Assert::IsFalse(IntentInterpreter::AmbientLuxFromDetector(state, 10.0, lux), L"off: invalid");
            settings.mode = Ambient::Mode::Manual;
            settings.room = Ambient::Room::Dark;
            state.Configure(settings);
            Assert::IsTrue(IntentInterpreter::AmbientLuxFromDetector(state, 10.0, lux));
            Assert::AreEqual(0.0, lux, L"manual dark = 0 lux");
            const Ambient::Room lit = Ambient::Room::Lit;
            Assert::IsTrue(IntentInterpreter::AmbientLuxFromDetector(state, 10.0, lux, &lit));
            Assert::AreEqual(25.0, lux, L"key override lit = lux_lit");
            settings.room = Ambient::Room::Lit;
            state.Configure(settings);
            Assert::IsTrue(IntentInterpreter::AmbientLuxFromDetector(state, 10.0, lux));
            Assert::AreEqual(25.0, lux, L"manual lit = lux_lit");
            settings.mode = Ambient::Mode::Sensor;
            settings.lostSeconds = 10.0;
            state.Configure(settings);
            Assert::IsFalse(IntentInterpreter::AmbientLuxFromDetector(state, 10.0, lux), L"no reading yet");
            state.AddReading(42.5, 11.0);
            Assert::IsTrue(IntentInterpreter::AmbientLuxFromDetector(state, 12.0, lux));
            Assert::AreEqual(42.5, lux, L"the newest reading");
            Assert::IsFalse(IntentInterpreter::AmbientLuxFromDetector(state, 30.0, lux), L"lost: invalid");
        }

        TEST_METHOD(StatusTextEmptyWhenOffAndLedLimitChanges)
        {
            IntentStatus off;
            Assert::IsTrue(IntentInterpreter::MotionIntentLine(off.motion).empty());
            Assert::IsTrue(IntentInterpreter::AmbientIntentLine(off.ambient).empty());
            Assert::IsTrue(IntentInterpreter::BlackIntentLine(off.black).empty());
            Assert::IsTrue(IntentInterpreter::DisplayIntentLine(off.display).empty());
            IntentStatus on;
            on.motion.enabled = true;
            on.motion.policy = MotionIntentPolicy::Visibility;
            on.motion.appliedScale = 0.62f;
            CopyIntentText(on.motion.reason, "judder visibility");
            on.ambient.enabled = true;
            on.black.mode = BlackIntentMode::Report;
            on.display.enabled = true;
            Assert::IsTrue(IntentInterpreter::MotionIntentLine(on.motion).find("visibility x0.62") == 0);
            Assert::IsFalse(IntentInterpreter::AmbientIntentLine(on.ambient).empty());
            Assert::IsTrue(IntentInterpreter::BlackIntentLine(on.black).find("report: no shadow statistics") == 0);
            Assert::AreEqual(std::string("no scene maximum"), IntentInterpreter::DisplayIntentLine(on.display));
            IntentInterpreter::LedIntentLimits a, b;
            Assert::IsFalse(IntentInterpreter::LedLimitsDiffer(a, b), L"0 / 0 = nothing to send");
            b.shadowMinimumShare = 0.002;
            Assert::IsTrue(IntentInterpreter::LedLimitsDiffer(a, b), L"from no cap to a cap");
            a.shadowMinimumShare = 0.3;
            b.shadowMinimumShare = 0.302;
            Assert::IsFalse(IntentInterpreter::LedLimitsDiffer(a, b), L"small changes are not resent");
            b.ambientBlackNits = 0.1;
            Assert::IsTrue(IntentInterpreter::LedLimitsDiffer(a, b));
        }

        // The renderer's parsing (LoadRendererSettings) through its settings dump: every
        // key's default, valid values, invalid values (kept) and the live-apply fingerprint.
        TEST_METHOD(RendererParsesEveryIntentKey)
        {
            const std::string folder = Here();
            const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll");
            HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr,
                LOAD_WITH_ALTERED_SEARCH_PATH);
            struct DllGuard { HMODULE h; ~DllGuard() { if (h) FreeLibrary(h); } } dllGuard{ dll };
            Assert::IsNotNull(dll, L"the renderer DLL next to the tests");
            using Export = int(__cdecl*)(const char*, char*, int);
            const auto describe = reinterpret_cast<Export>(GetProcAddress(dll, "VideoProcessorLibplaceboDescribeSettingsForTest"));
            const auto fingerprintOf = reinterpret_cast<Export>(GetProcAddress(dll, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
            Assert::IsNotNull(reinterpret_cast<void*>(describe));
            Assert::IsNotNull(reinterpret_cast<void*>(fingerprintOf));
            // A new file per call: the configuration cache keys on path, size and
            // modification time, so rewriting one file within the same second with a
            // same-length value (ease_fast -> ease_slow) would read the cached copy.
            int callIndex = 0;
            std::vector<std::string> writtenFiles;
            std::vector<std::string> writtenDirs;
            auto call = [&](Export function, const std::string& keys) {
                const std::string runDir = folder + "vp-intent-keys-test-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(callIndex++) + "\\";
                CreateDirectoryA(runDir.c_str(), nullptr);
                writtenDirs.push_back(runDir);
                const std::string hostPath = runDir + "VideoProcessor.cfg";
                writtenFiles.push_back(hostPath);
                {
                    std::ofstream config(hostPath, std::ios::trunc | std::ios::binary);
                    config << "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";
                }
                if (!keys.empty())
                {
                    const std::string vpvPath = runDir + "vpv.cfg";
                    writtenFiles.push_back(vpvPath);
                    std::ofstream sidecar(vpvPath, std::ios::trunc | std::ios::binary);
                    sidecar << "[vprenderer.Default]\n" << keys;
                }
                std::vector<char> buffer(1 << 20);
                const int length = function(hostPath.c_str(), buffer.data(), static_cast<int>(buffer.size()));
                Assert::IsTrue(length > 0, L"the export ran");
                return std::string(buffer.data());
            };
            auto line = [](const std::string& dump, const std::string& key) {
                const size_t at = dump.find("\n" + key + "=");
                if (at == std::string::npos) return std::string("(missing)");
                const size_t start = at + key.size() + 2;
                return dump.substr(start, dump.find('\n', start) - start);
            };
            auto expect = [&](const std::string& dump, const char* key, const char* value) {
                const std::string got = line(dump, key);
                Assert::AreEqual(std::string(value), got, (std::wstring(key, key + std::strlen(key)) + L"=" +
                    std::wstring(got.begin(), got.end())).c_str());
            };
            const std::string base = call(describe, "");
            // CF-C AMBIENT (owner 2026-11-12, 2026-12-05 10:18): ambient_adapt and ambient_adapt_strength are retired; their
            // rows (default, set value, invalid value, fingerprint change) were removed with the live keys. That a saved value
            // now changes nothing is AmbientRetiredTests (this export's fingerprint also carries the raw profile values).
            const std::pair<const char*, const char*> defaults[] = {
                { "intent_motion", "off" }, { "intent_motion_policy", "display" }, { "intent_motion_min", "0.5" },
                { "intent_motion_min_shot_s", "2" },
                { "ambient_screen_reflect", "0.01" }, { "ambient_max_black_nits", "1" }, { "ambient_tau_up_s", "15" },
                { "ambient_tau_down_s", "90" }, { "intent_black", "off" }, { "intent_display", "off" },
                { "intent_ease_s", "1.5" } };
            for (const auto& d : defaults)
                expect(base, d.first, d.second);
            const std::string set = call(describe,
                "intent_motion: on\nintent_motion_policy: ease_slow\nintent_motion_min: 0.25\nintent_motion_min_shot_s: 4\n"
                "ambient_screen_reflect: 0.02\nambient_max_black_nits: 2.5\n"
                "ambient_tau_up_s: 30\nambient_tau_down_s: 120\nintent_black: led_protect\nintent_display: report\n"
                "intent_ease_s: 0\n");
            const std::pair<const char*, const char*> values[] = {
                { "intent_motion", "on" }, { "intent_motion_policy", "ease_slow" }, { "intent_motion_min", "0.25" },
                { "intent_motion_min_shot_s", "4" },
                { "ambient_screen_reflect", "0.02" }, { "ambient_max_black_nits", "2.5" }, { "ambient_tau_up_s", "30" },
                { "ambient_tau_down_s", "120" }, { "intent_black", "led_protect" }, { "intent_display", "report" },
                { "intent_ease_s", "0" } };
            for (const auto& v : values)
                expect(set, v.first, v.second);
            for (const char* policy : { "display", "ease_fast", "ease_slow", "visibility", "metadata" })
                expect(call(describe, std::string("intent_motion_policy: ") + policy + "\n"), "intent_motion_policy", policy);
            expect(call(describe, "intent_black: report\n"), "intent_black", "report");
            // Invalid values: the default is kept (out of range, wrong words).
            const std::string invalid = call(describe,
                "intent_motion: auto\nintent_motion_policy: fast\nintent_motion_min: 1.5\nintent_motion_min_shot_s: 0.2\n"
                "ambient_screen_reflect: 2\nambient_max_black_nits: 11\n"
                "ambient_tau_up_s: 0.5\nambient_tau_down_s: 2000\nintent_black: on\nintent_display: on\n"
                "intent_ease_s: 6\n");
            for (const auto& d : defaults)
                expect(invalid, d.first, d.second);
            // Every key changes the fingerprint (live-apply change detection).
            const std::string baseFingerprint = call(fingerprintOf, "");
            for (const char* key : { "intent_motion: on\n", "intent_motion_policy: visibility\n", "intent_motion_min: 0.7\n",
                "intent_motion_min_shot_s: 3\n",
                "ambient_screen_reflect: 0.03\n", "ambient_max_black_nits: 3\n", "ambient_tau_up_s: 20\n",
                "ambient_tau_down_s: 100\n", "intent_black: report\n", "intent_display: report\n", "intent_ease_s: 0.5\n" })
                Assert::AreNotEqual(baseFingerprint, call(fingerprintOf, key), std::wstring(key, key + std::strlen(key)).c_str());
            for (const std::string& file : writtenFiles)
                DeleteFileA(file.c_str());
            for (const std::string& dir : writtenDirs)
                RemoveDirectoryA(dir.c_str());
        }
    };
    // Owner decision 2026-10-18 (integration round 3): hiccup repair
    // (interpolation_fill_gaps) is on by default; motion smoothing (interpolation)
    // stays off. Read through the renderer DLL's settings dump.
    TEST_CLASS(HiccupRepairDefaultTests)
    {
    public:
        TEST_METHOD(HiccupRepairDefaultsOnAndInterpolationStaysOff)
        {
            const std::string folder = Here();
            const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll");
            HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr,
                LOAD_WITH_ALTERED_SEARCH_PATH);
            struct DllGuard { HMODULE h; ~DllGuard() { if (h) FreeLibrary(h); } } dllGuard{ dll };
            Assert::IsNotNull(dll, L"the renderer DLL next to the tests");
            using Export = int(__cdecl*)(const char*, char*, int);
            const auto describe = reinterpret_cast<Export>(GetProcAddress(dll, "VideoProcessorLibplaceboDescribeSettingsForTest"));
            Assert::IsNotNull(reinterpret_cast<void*>(describe));
            int callIndex = 0;
            auto dump = [&](const std::string& keys) {
                const std::string runDir = folder + "vp-hiccup-default-test-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(callIndex++) + "\\";
                CreateDirectoryA(runDir.c_str(), nullptr);
                const std::string hostPath = runDir + "VideoProcessor.cfg";
                const std::string vpvPath = runDir + "vpv.cfg";
                {
                    std::ofstream config(hostPath, std::ios::trunc | std::ios::binary);
                    config << "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";
                }
                if (!keys.empty())
                {
                    std::ofstream sidecar(vpvPath, std::ios::trunc | std::ios::binary);
                    sidecar << "[vprenderer.Default]\n" << keys;
                }
                std::vector<char> buffer(1 << 20);
                const int length = describe(hostPath.c_str(), buffer.data(), static_cast<int>(buffer.size()));
                DeleteFileA(hostPath.c_str());
                DeleteFileA(vpvPath.c_str());
                RemoveDirectoryA(runDir.c_str());
                Assert::IsTrue(length > 0, L"the export ran");
                return std::string(buffer.data());
            };
            auto line = [](const std::string& text, const std::string& key) {
                const size_t at = text.find("\n" + key + "=");
                if (at == std::string::npos) return std::string("(missing)");
                const size_t start = at + key.size() + 2;
                return text.substr(start, text.find('\n', start) - start);
            };
            const std::string base = dump("");
            Assert::AreEqual(std::string("on"), line(base, "interpolation_fill_gaps"), L"hiccup repair default");
            Assert::AreEqual(std::string("off"), line(base, "interpolation"), L"motion smoothing default");
            Assert::AreEqual(std::string("off"), line(dump("interpolation_fill_gaps: off\n"),"interpolation_fill_gaps"),
                L"an explicit off still wins");
        }
    };
    // Owner 2026-10-17: active_picture_lookahead_frames follows the queue unless set.
    TEST_CLASS(QueueLookaheadTests)
    {
    public:
        TEST_METHOD(AbsentFollowsTheQueue)
        {
            using QueueLookahead::ResolveActivePictureLookahead;
            Assert::AreEqual(size_t(4), ResolveActivePictureLookahead(false, 0, false, 5, 32), L"Normal: target 5 -> 4");
            Assert::AreEqual(size_t(0), ResolveActivePictureLookahead(false, 0, true, 5, 32), L"Low latency: 0");
            Assert::AreEqual(size_t(2), ResolveActivePictureLookahead(false, 0, false, 5, 3), L"short queue: queue_size - 1");
            Assert::AreEqual(size_t(8), ResolveActivePictureLookahead(false, 0, false, 20, 32), L"cap 8");
            Assert::AreEqual(size_t(0), ResolveActivePictureLookahead(false, 0, false, 1, 1), L"one frame: nothing ahead");
            Assert::AreEqual(size_t(0), ResolveActivePictureLookahead(false, 0, false, 0, 0), L"nothing known");
        }

        TEST_METHOD(AnExplicitValueAlwaysWins)
        {
            using QueueLookahead::ResolveActivePictureLookahead;
            Assert::AreEqual(size_t(0), ResolveActivePictureLookahead(true, 0, false, 5, 32), L"explicit 0");
            Assert::AreEqual(size_t(6), ResolveActivePictureLookahead(true, 6, false, 5, 3), L"explicit above the queue");
            Assert::AreEqual(size_t(3), ResolveActivePictureLookahead(true, 3, true, 1, 1), L"explicit on low latency");
            Assert::AreEqual(size_t(8), ResolveActivePictureLookahead(true, 12, false, 5, 32), L"explicit still capped at 8");
        }
        // The runtime matches the Config editor: a named queue profile without the key
        // takes the default (first) queue section's explicit value, and that counts as
        // configured; absent everywhere = auto (QueueLookahead).
        TEST_METHOD(InheritedExplicitValueCountsAsConfigured)
        {
            auto resolveFor = [](const char* text, const char* name) {
                char directory[MAX_PATH]{}, file[MAX_PATH]{};
                GetTempPathA(MAX_PATH, directory);
                GetTempFileNameA(directory, "vpq", 0, file);
                { std::ofstream(file) << text; }
                ConfigFile config;
                Assert::IsTrue(config.Load(file));
                std::string error;
                RendererProfileConfig::Model model;
                Assert::IsTrue(RendererProfileConfig::Read(config, model, error), std::wstring(error.begin(), error.end()).c_str());
                RendererProfileConfig::ResolvedQueue queue;
                Assert::IsTrue(RendererProfileConfig::ResolveQueue(model, name, queue, error), std::wstring(error.begin(), error.end()).c_str());
                // As VideoProcessorApp (default section) and the queue-profile apply do.
                std::string raw;
                const bool defaultHas = QueueConfiguration::TryGetDefaultString(config, "active_picture_lookahead_frames", raw);
                const size_t defaultValue = defaultHas ? static_cast<size_t>(std::stoul(raw)) : 0;
                DeleteFileA(file);
                const size_t target = queue.hasTargetFrames ? queue.targetFrames : 4;
                const size_t size = queue.hasQueueSize ? queue.queueSize : 32;
                const auto extras = Vpv::ProfileQueueAdvice::ResolveQueueExtras(config, name);
                return QueueLookahead::ResolveActivePictureLookahead(queue.hasActivePictureLookaheadFrames || defaultHas,
                    queue.hasActivePictureLookaheadFrames ? queue.activePictureLookaheadFrames : defaultValue,
                    extras.lowLatencyPath, target, size);
            };
            const char* inherited = "[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\nactive_picture_lookahead_frames: 3\n"
                "[queue.Cinema]\nqueue_size: 32\ntarget_frames: 7\n[queue.Low_Latency]\nqueue_size: 1\ntarget_frames: 1\n";
            Assert::AreEqual(size_t(3), resolveFor(inherited, "normal"), L"explicit");
            Assert::AreEqual(size_t(3), resolveFor(inherited, "cinema"), L"inherited explicit value: configured, not auto 6");
            Assert::AreEqual(size_t(3), resolveFor(inherited, "low_latency"), L"inherited explicit value wins on low latency too");
            const char* absent = "[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\n"
                "[queue.Cinema]\nqueue_size: 32\ntarget_frames: 7\n[queue.Low_Latency]\nqueue_size: 1\ntarget_frames: 1\n";
            Assert::AreEqual(size_t(4), resolveFor(absent, "normal"), L"absent everywhere: auto");
            Assert::AreEqual(size_t(6), resolveFor(absent, "cinema"), L"auto from its own target");
            Assert::AreEqual(size_t(0), resolveFor(absent, "low_latency"), L"auto low latency: 0");
            const char* explicitZero = "[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\nactive_picture_lookahead_frames: 0\n"
                "[queue.Cinema]\nqueue_size: 32\ntarget_frames: 7\n";
            Assert::AreEqual(size_t(0), resolveFor(explicitZero, "cinema"), L"an inherited explicit 0 stays 0");
        }
    };

    // The queue-fed intent observer (owner 2026-10-17): the walk covers the queue ahead
    // while an intent function is on, with active_picture_lookahead_frames 0 and no LED.
    TEST_CLASS(QueueFedIntentWalkTests)
    {
        struct Entry { bool cadenceRepeat = false; uint64_t sequence = 0; };

    public:
        TEST_METHOD(WantedDepthIsTheQueueAheadAndAtLeastTheCurrentFrame)
        {
            Assert::AreEqual(size_t(1), IntentInterpreter::WantedWalkFrames(0));
            Assert::AreEqual(size_t(1), IntentInterpreter::WantedWalkFrames(1), L"low latency: current frame");
            Assert::AreEqual(size_t(4), IntentInterpreter::WantedWalkFrames(5));
            Assert::AreEqual(IntentInterpreter::kMaxWalkFrames, IntentInterpreter::WantedWalkFrames(200), L"bounded");
        }

        TEST_METHOD(ObserverSeesTheQueueWithActivePictureLookaheadZero)
        {
            IntentInterpreter::Switches sw;
            sw.motion = true;
            IntentInterpreter::Observer observer;
            observer.Configure(sw, IntentInterpreter::MotionSettings());
            std::vector<Entry> queue;
            for (uint64_t s = 1; s <= 6; ++s)
                queue.push_back(Entry{ s == 4, s });   // one cadence repeat
            // active_picture_lookahead_frames 0, no LED: only the intent depth.
            const auto walk = VpQueueRules::SelectLookaheadWalk(queue, 0, (std::max)(size_t{0},
                IntentInterpreter::WantedWalkFrames(queue.size())), 8);
            Assert::AreEqual(size_t(0), walk.activePictureFrames, L"no active-picture work");
            Assert::AreEqual(size_t(5), walk.window.indices.size(), L"the current frame and the queue ahead (repeat skipped)");
            // The walk (observeStatisticsOnly) skips frames already observed before decoding.
            uint64_t decoded = 0;
            for (int round = 0; round < 3; ++round)
                for (const size_t index : walk.window.indices)
                {
                    if (queue[index].sequence <= observer.LastObservedSequence())
                        continue;
                    ++decoded;
                    observer.ObserveGrid(queue[index].sequence, TexturedGrid(1, 100, 400), Film());
                }
            Assert::AreEqual(uint64_t(5), decoded, L"one analysis per source frame");
            Assert::AreEqual(uint64_t(5), observer.FramesObserved());
            Assert::AreEqual(uint64_t(6), observer.LastObservedSequence());
        }

        TEST_METHOD(LowLatencyWalksTheCurrentFrameOnly)
        {
            IntentInterpreter::Switches sw;
            sw.motion = true;
            IntentInterpreter::MotionSettings ms;
            ms.policy = MotionIntentPolicy::Visibility;
            ms.easeSeconds = 0.0;   // the instant rule (the fade model is checked below)
            IntentInterpreter::Observer observer;
            observer.Configure(sw, ms);
            std::vector<Entry> queue = { Entry{ false, 1 } };
            const auto walk = VpQueueRules::SelectLookaheadWalk(queue, 0, IntentInterpreter::WantedWalkFrames(queue.size()), 8);
            Assert::AreEqual(size_t(1), walk.window.indices.size(), L"current frame only");
            // Frame by frame as they arrive: a cut has no measured pair yet when shown, so
            // it waits (the missed-cut rule); nothing changes mid-shot.
            uint64_t s = 0;
            for (int i = 0; i < 24; ++i)
            {
                observer.ObserveGrid(++s, TexturedGrid(1, 100, 400), Film());
                Assert::AreEqual(1.0, observer.AppliedMotionScale(s), L"first shot: missed at its cut");
            }
            const uint64_t cut = s + 1;
            observer.ObserveGrid(++s, TexturedGrid(2, 500, 900), Film());
            Assert::AreEqual(1.0, observer.AppliedMotionScale(cut), L"the cut arrives alone: missed");
            Assert::AreEqual(std::string("missed cut: waits for the next cut"), std::string(observer.MotionStatus().reason));
            // The fade model (intent_ease_s 1.5): in low latency the value carries over at the
            // cut and eases toward the shot's estimate as its frames arrive, then holds.
            {
                IntentInterpreter::MotionSettings eased = ms;
                eased.easeSeconds = 1.5;
                IntentInterpreter::Observer o;
                o.Configure(sw, eased);
                uint64_t q = 0;
                double previous = 1.0;
                for (int i = 0; i < 60; ++i)
                {
                    o.ObserveGrid(++q, TexturedGrid(1, 100, 400), Film());
                    const double now = o.AppliedMotionScale(q);
                    Assert::IsTrue(now <= previous + 1e-12 && previous - now <= 0.5 / 1.5 / 24.0 + 1e-9,
                        L"eases in, rate-limited");
                    previous = now;
                }
                Assert::IsTrue(previous < 1.0, L"the static shot's estimate eased in without look-ahead");
            }
        }
    };

    // CPU cost of the walk per frame (owner 2026-10-17). Off by default: set
    // VP_TEST_BENCH=1 (and optionally VP_TEST_BENCH_OUT=<file>). Times the CPU work the
    // walk does per source frame: PrepareAnalysisFrame (native v210), the active-picture
    // evidence (ExtractActivePictureEvidence) and the intent observer's step (grid +
    // measure), on synthetic 3840x2160 and 1920x1080 frames. No GPU.
    TEST_CLASS(IntentWalkBenchmark)
    {
        static double Ms(std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b)
        {
            return std::chrono::duration<double, std::milli>(b - a).count();
        }

    public:
        BEGIN_TEST_METHOD_ATTRIBUTE(WalkCpuCostPerFrame)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(WalkCpuCostPerFrame)
        {
            if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench,
                "WalkCpuCostPerFrame", HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1"))
                return;
            std::ostringstream report;
            const int sizes[2][2] = { { 3840, 2160 }, { 1920, 1080 } };
            constexpr int kIterations = 12;
            for (const auto& size : sizes)
            {
                const int w = size[0], h = size[1];
                const int bars = h / 8;   // letterbox bars top and bottom
                // ---- P010 (Y plane, then interleaved UV), textured with bars ----
                auto p010 = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(w) * h * 3);
                uint32_t state = 12345u;
                uint16_t* y = reinterpret_cast<uint16_t*>(p010->data());
                for (int row = 0; row < h; ++row)
                    for (int x = 0; x < w; ++x)
                    {
                        state = state * 1664525u + 1013904223u;
                        const int code = row < bars || row >= h - bars ? 0 : 100 + static_cast<int>((state >> 8) % 800u);
                        y[static_cast<size_t>(row) * w + x] = static_cast<uint16_t>(code << 6);
                    }
                uint16_t* uv = y + static_cast<size_t>(w) * h;
                for (size_t i = 0; i < static_cast<size_t>(w) * h / 2; ++i) uv[i] = static_cast<uint16_t>(512 << 6);
                VpvAnalysisLumaSource p010Source;
                p010Source.data = p010->data();
                p010Source.dataBytes = p010->size();
                p010Source.width = w;
                p010Source.height = h;
                p010Source.rowBytes = static_cast<size_t>(w) * 2;
                p010Source.chromaRowBytes = static_cast<size_t>(w) * 2;
                p010Source.format = AnalysisLumaFormat::P010;
                p010Source.colorspace = ColorSpace::REC_709;
                p010Source.fullRangeYuv = false;
                p010Source.backingOwner = p010;
                // ---- native v210 ----
                const size_t v210Row = static_cast<size_t>((w + 47) / 48) * 128;
                auto v210 = std::make_shared<std::vector<uint8_t>>(v210Row * h);
                uint32_t* words = reinterpret_cast<uint32_t*>(v210->data());
                for (size_t i = 0; i < v210->size() / 4; ++i)
                {
                    state = state * 1664525u + 1013904223u;
                    const uint32_t a = 64 + (state >> 8) % 876u, b = 64 + (state >> 12) % 876u, c = 512;
                    words[i] = (i % 2 == 0) ? (c | (a << 10) | (c << 20)) : (b | (c << 10) | (a << 20));
                }
                VpvAnalysisFrameInput input;
                input.nativeData = v210->data();
                input.nativeBytes = v210->size();
                input.nativeRowBytes = v210Row;
                input.nativeOwner = v210;
                input.width = w;
                input.height = h;
                input.encoding = VideoFrameEncoding::V210;
                input.colorspace = ColorSpace::REC_709;
                input.sourceGeneration = 1;
                input.profile = AnalysisSourceProfile::QueuedCapture;
                double prepareMs = 0.0, v210EvidenceMs = 0.0, p010EvidenceMs = 0.0, observeP010Ms = 0.0, observeV210Ms = 0.0;
                bool v210Valid = false;
                IntentInterpreter::Switches sw;
                sw.motion = true;
                sw.black = true;
                IntentInterpreter::Observer observer;
                observer.Configure(sw, IntentInterpreter::MotionSettings());
                observer.SetFrameContext(Film());
                QueuedFrameStatistics::PictureRect rect;
                rect.top = bars;
                rect.right = w;
                rect.bottom = h - bars;
                uint64_t seq = 0;
                for (int i = 0; i < kIterations; ++i)
                {
                    auto t0 = std::chrono::steady_clock::now();
                    const VpvPreparedAnalysisFrame prepared = VpvPrepareAnalysisFrame(input);
                    auto t1 = std::chrono::steady_clock::now();
                    v210Valid = prepared.IsValid();
                    Assert::IsTrue(v210Valid, L"v210 PrepareAnalysisFrame must succeed");
                    const ActivePictureEvidence e = ExtractActivePictureEvidence(prepared.source);
                    Assert::IsTrue(e.available, L"v210 active picture evidence must be available");
                    auto t2 = std::chrono::steady_clock::now();
                    const ActivePictureEvidence e2 = ExtractActivePictureEvidence(p010Source);
                    Assert::IsTrue(e2.available, L"P010 active picture evidence must be available");
                    auto t3 = std::chrono::steady_clock::now();
                    observer.ObserveFrame(++seq, 0, p010Source, rect);
                    auto t4 = std::chrono::steady_clock::now();
                    observer.ObserveFrame(++seq, 0, prepared.source, rect);
                    auto t5 = std::chrono::steady_clock::now();
                    if (i == 0) continue;   // warm-up
                    prepareMs += Ms(t0, t1);
                    v210EvidenceMs += Ms(t1, t2);
                    p010EvidenceMs += Ms(t2, t3);
                    observeP010Ms += Ms(t3, t4);
                    observeV210Ms += Ms(t4, t5);
                }
                const double n = kIterations - 1;
                const double v210Frame = (prepareMs + v210EvidenceMs + observeV210Ms) / n;
                const double p010Frame = (p010EvidenceMs + observeP010Ms) / n;
                report << w << "x" << h << ": v210 prepare " << prepareMs / n << " ms, v210 evidence " << v210EvidenceMs / n
                    << " ms, v210 intent step " << observeV210Ms / n << " ms (valid " << v210Valid << "); P010 evidence "
                    << p010EvidenceMs / n << " ms, P010 intent step " << observeP010Ms / n << " ms. Per source frame: v210 "
                    << v210Frame << " ms, P010 " << p010Frame << " ms. At 24 fps: intent-only walk (each frame once) v210 "
                    << 24.0 * v210Frame << " ms/s, P010 " << 24.0 * p010Frame << " ms/s; uncached walk of current + 4 ahead "
                    << "(5 analyses per render) v210 " << 120.0 * v210Frame << " ms/s, P010 " << 120.0 * p010Frame << " ms/s\n";
                Assert::AreEqual(static_cast<uint64_t>(kIterations * 2), observer.FramesObserved(),
                    L"both P010 and v210 iterations must be observed");
            }
            Logger::WriteMessage(report.str().c_str());
            char out[MAX_PATH] = {};
            if (GetEnvironmentVariableA("VP_TEST_BENCH_OUT", out, sizeof(out)) > 0)
            {
                std::ofstream file(out, std::ios::trunc);
                file << report.str();
            }
        }
    };
}
