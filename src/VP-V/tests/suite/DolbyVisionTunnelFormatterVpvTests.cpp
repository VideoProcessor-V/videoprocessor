// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// VP-V tests split out of Bill's DolbyVisionTunnelFormatterTests.cpp by tools/m2/move_tests.py.
/*
 * Copyright(C) 2026 Bill Slack
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "pch.h"
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include "CppUnitTest.h"
#include <VideoFrame.h>
#include <VideoState.h>
#include <CpuFeatures.h>
#include <DolbyVisionTunnelInput.h>
#include <video_frame_formatter/CRGBDolbyVisionTunnelFormatter.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionTunnelFormatter.h>
#include <VP-V/tests/support/DolbyVisionTunnelSender.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelUnpackReference.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/core/lib/SceneDescriptor.h>
#include <VP-V/core/lib/DisplayProfile.h>
#include <VP-V/core/lib/MappingPolicy.h>
#include <memory>
#include <chrono>
#include <cstring>
#include <string>
#include <vprenderer/AlphaNativeRgbIngress.h>
#include <algorithm>
#include "DolbyVisionTunnelTestSender.h"
#include <vprenderer/LibplaceboRendererPluginApi.h>
#include <atomic>
#include <chrono>
#include <fstream>
#include <thread>
#include <array>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>
#include <DebugLog.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
    namespace
    {
        using namespace DvSender;
        using Formatter = VpvDolbyVisionTunnelFormatter;

        VpvDolbyVisionMetadata Deliver(Formatter& formatter,
            SenderPicture& picture, uint64_t counter,
            std::vector<BYTE>* converted = nullptr)
        {
            std::vector<BYTE> output(formatter.GetOutFrameSize(), 0xCD);
            VideoFrame frame(picture.input.data(), counter, 0, nullptr);
            Assert::IsTrue(formatter.FormatVideoFrame(frame, output.data()));
            if (converted)
                *converted = std::move(output);
            return formatter.GetVpvDolbyVisionMetadata();
        }

        void AssertExactSamples(const SenderPicture& picture,
            const std::vector<BYTE>& output)
        {
            const auto* samples = reinterpret_cast<const uint16_t*>(output.data());
            Assert::IsTrue(output.size() >= picture.intensity.size() * 4);
            for (size_t pixel = 0; pixel < picture.intensity.size(); ++pixel)
            {
                // Only assert on a mismatch: 4K pictures have 16M samples.
                if (samples[pixel] != picture.intensity[pixel] * 16U)
                    Assert::AreEqual(static_cast<unsigned>(picture.intensity[pixel] * 16),
                        static_cast<unsigned>(samples[pixel]), L"12-bit intensity changed");
                if (samples[picture.intensity.size() + pixel] != picture.chroma[pixel] * 16U)
                    Assert::AreEqual(static_cast<unsigned>(picture.chroma[pixel] * 16),
                        static_cast<unsigned>(samples[picture.intensity.size() + pixel]),
                        L"12-bit chroma changed");
            }
        }

        // audit 2026-10-16: appends one extension block after the existing ones.
        void AddExtension(std::vector<uint8_t>& dm, uint8_t level,
            const std::vector<uint8_t>& payload)
        {
            const size_t at = dm.size();
            dm.resize(at + 5 + payload.size(), 0);
            Put32(dm.data() + at, static_cast<uint32_t>(payload.size()));
            dm[at + 4] = level;
            std::copy(payload.begin(), payload.end(), dm.begin() + at + 5);
            ++dm[70];
        }

        void Push16(std::vector<uint8_t>& bytes, uint16_t value)
        {
            bytes.push_back(static_cast<uint8_t>(value >> 8));
            bytes.push_back(static_cast<uint8_t>(value));
        }

        // Pictures shown as black until the derived SDR-exit window ends.
        uint64_t SdrExitPictures(unsigned timeScale, unsigned frameDuration)
        {
            return static_cast<uint64_t>(std::ceil(
                2.0 * timeScale / frameDuration - 1e-9));
        }

        bool AllZero(const std::vector<BYTE>& bytes)
        {
            return std::all_of(bytes.begin(), bytes.end(), [](BYTE b) { return b == 0; });
        }

        std::string tunnelLog;
        void __cdecl CollectTunnelLog(const char* message)
        {
            tunnelLog += std::string(message) + "\n";
        }
        struct TunnelLogSink
        {
            TunnelLogSink() { tunnelLog.clear(); DebugLog::SetExternalSink(CollectTunnelLog); }
            ~TunnelLogSink() { DebugLog::SetExternalSink(nullptr); }
        };

        size_t CountOccurrences(const std::string& text, const std::string& needle)
        {
            size_t count = 0;
            for (size_t at = text.find(needle); at != std::string::npos;
                at = text.find(needle, at + needle.size()))
                ++count;
            return count;
        }

        void AssertPeak(const VpvDolbyVisionMetadata& dm, uint16_t peak)
        {
            Assert::IsTrue(dm.valid && dm.hasSceneMetadata);
            Assert::AreEqual(static_cast<unsigned>(peak), static_cast<unsigned>(dm.sceneMaxPq));
            Assert::IsFalse(dm.allowSdrFallback);
        }

        // Bill's independent ARGB/BGRA/r210 sender lives in namespace DolbyVisionTestSender
        // (DolbyVisionTunnelTestSender.h); VP-V's r210/R10b/R10l sender is DvSender. Bill's tests
        // name his sender explicitly (using-declarations in each test) so the two never mix.



    }

    // Bill's tests use his independent sender (ARGB/BGRA/r210); VP-V's tests use DvSender.
    // The block-scope using-declarations hide the DvSender names inside Bill's tests.
#define DV_USE_BILL_SENDER \
    using DolbyVisionTestSender::SenderPicture; \
    using DolbyVisionTestSender::Deliver; \
    using DolbyVisionTestSender::AssertPeak; \
    using DolbyVisionTestSender::AssertExactSamples; \
    using DolbyVisionTestSender::Packetize; \
    using DolbyVisionTestSender::DmBody; \
    using DolbyVisionTestSender::FinishPacket;

    TEST_CLASS(DolbyVisionTunnelFormatterTestsVpv)
    {
    public:



        // VP-V side of DIV-DV-08: the R10b/R10l DeckLink containers are admitted (proven only by a
        // CRC-valid packet); every other non-tunnel encoding still throws.
        TEST_METHOD(VpvTunnelAdmissionAddsR10ContainersBehindTheSwitch)
        {
            VideoStateComPtr state = new VideoState();
            state->valid = true; state->eotf = EOTF::SDR;
            state->displayMode = std::make_shared<DisplayMode>(130, 128, false, 24, 1);
            state->dolbyVisionTunnel = true;
            for (const auto encoding : { VideoFrameEncoding::R10b, VideoFrameEncoding::R10l })
            {
                state->videoFrameEncoding = encoding;
                Formatter vpv;
                Assert::IsTrue(vpv.AcceptR10Containers());
                vpv.OnVideoState(state);
                Formatter original;
                original.SetAcceptR10Containers(false);
                Assert::ExpectException<std::runtime_error>([&] { original.OnVideoState(state); });
            }
            for (const auto encoding : { VideoFrameEncoding::UNKNOWN, VideoFrameEncoding::V210, VideoFrameEncoding::R12B })
            {
                state->videoFrameEncoding = encoding;
                Formatter vpv;
                Assert::ExpectException<std::runtime_error>([&] { vpv.OnVideoState(state); });
            }
        }

        // ---- audit 2026-10-16: metadata-ID wrap ---------------------------

        TEST_METHOD(AdvanceMetadataFollowsIdsAcrossRepeatedWrap)
        {
            // 20 consecutive advance transactions: IDs 13,14,15,0,1,...,0,1
            // (crossing 15 -> 0 twice). Each picture applies the previous
            // picture's DM and announces the next one.
            SenderPicture picture(false);
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            picture.Embed(Packetize(DmBody(1000), 13, 13));
            AssertPeak(Deliver(formatter, picture, 1), 1000);
            uint8_t id = 13;
            uint16_t expected = 1000;
            for (uint16_t step = 0; step < 20; ++step)
            {
                const uint8_t next = static_cast<uint8_t>((id + 1) & 15);
                picture.Embed(Packetize(DmBody(static_cast<uint16_t>(1100 + step)), id, next));
                const auto dm = Deliver(formatter, picture, 2U + step);
                AssertPeak(dm, expected);
                Assert::IsFalse(dm.requiresBlackFrame);
                expected = static_cast<uint16_t>(1100 + step);
                id = next;
            }
        }

        TEST_METHOD(ActiveIdMatchAfterSixteenHeaderlessPicturesIsAmbiguous)
        {
            for (const bool wrapPossible : { false, true })
            {
                SenderPicture picture(false);
                Formatter formatter;
                formatter.OnVideoState(picture.state);
                picture.Embed(Packetize(DmBody(), 3, 3));
                AssertPeak(Deliver(formatter, picture, 1), 3072);
                picture.CorruptAllCopies();
                // 14 lost pictures: the ID can have moved at most 15 steps.
                // 15 lost pictures: 16 steps, i.e. possibly all the way round.
                const uint64_t resume = wrapPossible ? 17 : 16;
                for (uint64_t counter = 2; counter < resume; ++counter)
                    Assert::IsTrue(Deliver(formatter, picture, counter).requiresBlackFrame);
                picture.Embed(Packetize({}, 3, 3, true));
                const auto dm = Deliver(formatter, picture, resume);
                if (!wrapPossible)
                {
                    AssertPeak(dm, 3072);
                    Assert::IsFalse(dm.requiresBlackFrame);
                    continue;
                }
                Assert::IsFalse(dm.valid || dm.allowSdrFallback);
                Assert::IsTrue(dm.requiresBlackFrame);
                picture.Embed(Packetize(DmBody(2048), 3, 3));
                AssertPeak(Deliver(formatter, picture, resume + 1), 2048);
            }
        }

        TEST_METHOD(PendingAdvanceDmIsNotAppliedAfterPossibleIdWrap)
        {
            SenderPicture picture(true);
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            picture.Embed(Packetize(DmBody(), 1, 1));
            AssertPeak(Deliver(formatter, picture, 10), 3072);
            picture.Embed(Packetize(DmBody(2048), 1, 2));
            AssertPeak(Deliver(formatter, picture, 11), 3072);
            // Picture 12 is skipped and 13..27 have no header (below the loss
            // limit). Picture 28 names ID 2 again, 17 pictures later: the
            // sender may have wrapped through 2 since, so the old pending DM
            // must not be applied.
            picture.CorruptAllCopies();
            for (uint64_t counter = 13; counter < 28; ++counter)
                Deliver(formatter, picture, counter);
            picture.Embed(Packetize({}, 2, 2, true));
            const auto dm = Deliver(formatter, picture, 28);
            Assert::IsFalse(dm.valid || dm.allowSdrFallback);
            Assert::IsTrue(dm.requiresBlackFrame);
            picture.Embed(Packetize(DmBody(1024), 2, 2));
            AssertPeak(Deliver(formatter, picture, 29), 1024);
        }

        // ---- audit 2026-10-16: SDR switch without EOS ---------------------

        TEST_METHOD(SdrSwitchWithoutEosFallsBackAfterRateDerivedWindow)
        {
            const unsigned rates[][2] = { { 24000, 1001 }, { 50, 1 }, { 60000, 1001 } };
            for (const auto& rate : rates)
            {
                for (const bool high8 : { false, true })
                {
                    SenderPicture tunnel(high8, 130, 128, VideoFrameEncoding::R210,
                        rate[0], rate[1]);
                    SenderPicture sdr(high8, 130, 128, VideoFrameEncoding::R210,
                        rate[0], rate[1]);
                    SenderPicture blank(high8, 130, 128, VideoFrameEncoding::R210,
                        rate[0], rate[1]);
                    sdr.FillSdrRamp();
                    std::fill(blank.input.begin(), blank.input.end(), 0);
                    Formatter formatter;
                    formatter.OnVideoState(tunnel.state);
                    tunnel.Embed(Packetize(DmBody()));
                    AssertPeak(Deliver(formatter, tunnel, 1), 3072);
                    const uint64_t window = SdrExitPictures(rate[0], rate[1]);
                    // Blank HDMI during the switch, then the SDR menu: black
                    // for the whole uncertainty window, never SDR pixels.
                    // (requiresBlackFrame is the renderer's contract; once the
                    // cached DM is dropped the formatter output is zero too.)
                    const uint64_t lossLimit = static_cast<uint64_t>(std::floor(
                        static_cast<double>(rate[0]) / rate[1] * 24.0 * 1001.0 / 24000.0 + 0.5));
                    std::vector<BYTE> output;
                    for (uint64_t counter = 2; counter <= window; ++counter)
                    {
                        SenderPicture& picture = counter < 6 ? blank : sdr;
                        const auto dm = Deliver(formatter, picture, counter, &output);
                        Assert::IsTrue(dm.requiresBlackFrame);
                        Assert::IsFalse(dm.allowSdrFallback);
                        if (counter >= 1 + lossLimit)
                            Assert::IsTrue(!dm.valid && AllZero(output));
                    }
                    std::vector<BYTE> exitOutput;
                    const auto exited = Deliver(formatter, sdr, window + 1, &exitOutput);
                    Assert::IsTrue(AllZero(exitOutput)); // renderer uses the raw RGB frame
                    Assert::IsFalse(exited.valid || exited.requiresBlackFrame);
                    Assert::IsTrue(exited.allowSdrFallback);
                    Assert::AreEqual(high8 ? 1U : 2U,
                        static_cast<unsigned>(exited.rgbBitAlignment));
                    Assert::IsTrue(Deliver(formatter, sdr, window + 2).allowSdrFallback);
                    // A later DV title locks again on its first CRC-valid DM.
                    tunnel.Embed(Packetize(DmBody(2048)));
                    std::vector<BYTE> relocked;
                    AssertPeak(Deliver(formatter, tunnel, window + 3, &relocked), 2048);
                    AssertExactSamples(tunnel, relocked);
                }
            }
        }

        TEST_METHOD(BriefLossShorterThanWindowHoldsBlackThenResumesDv)
        {
            SenderPicture picture(false);
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            picture.Embed(Packetize(DmBody()));
            AssertPeak(Deliver(formatter, picture, 1), 3072);
            SenderPicture blank(false);
            std::fill(blank.input.begin(), blank.input.end(), 0);
            const uint64_t window = SdrExitPictures(24000, 1001);
            for (uint64_t counter = 2; counter <= window; ++counter)
            {
                const auto dm = Deliver(formatter, blank, counter);
                Assert::IsTrue(dm.requiresBlackFrame);
                Assert::IsFalse(dm.allowSdrFallback);
            }
            picture.Embed(Packetize(DmBody(2048)));
            std::vector<BYTE> output;
            const auto resumed = Deliver(formatter, picture, window + 1, &output);
            AssertPeak(resumed, 2048);
            Assert::IsFalse(resumed.requiresBlackFrame);
            AssertExactSamples(picture, output);
        }

        TEST_METHOD(RealTunnelWithLostHeadersNeverFallsBackToSdr)
        {
            // Busy and flat-dark tunnel content, every header copy damaged,
            // for three SDR-exit windows: black throughout, never SDR.
            for (const bool flatDark : { false, true })
            {
                for (const bool high8 : { false, true })
                {
                    SenderPicture picture(high8);
                    if (flatDark)
                        picture.SetFlat(64, 2048);
                    picture.Embed(Packetize(DmBody()));
                    Formatter formatter;
                    formatter.OnVideoState(picture.state);
                    AssertPeak(Deliver(formatter, picture, 1), 3072);
                    picture.CorruptAllCopies();
                    const uint64_t window = SdrExitPictures(24000, 1001);
                    for (uint64_t counter = 2; counter < 2 + 3 * window; ++counter)
                    {
                        const auto dm = Deliver(formatter, picture, counter);
                        const std::wstring where = L"flatDark=" + std::to_wstring(flatDark) +
                            L" high8=" + std::to_wstring(high8) + L" counter=" +
                            std::to_wstring(counter) + L" valid=" + std::to_wstring(dm.valid);
                        Assert::IsFalse(dm.allowSdrFallback, where.c_str());
                        Assert::IsTrue(dm.requiresBlackFrame, where.c_str());
                    }
                    picture.Embed(Packetize(DmBody(2048)));
                    AssertPeak(Deliver(formatter, picture, 2 + 3 * window), 2048);
                }
            }
        }

        TEST_METHOD(LossLimitIsDerivedFromFrameRate)
        {
            // ~1.001 s: 24 pictures at 23.976, 50 at 50, 60 at 59.94.
            const unsigned rates[][3] = { { 24000, 1001, 24 }, { 50, 1, 50 }, { 60000, 1001, 60 } };
            for (const auto& rate : rates)
            {
                SenderPicture picture(true, 130, 128, VideoFrameEncoding::R210, rate[0], rate[1]);
                Formatter formatter;
                formatter.OnVideoState(picture.state);
                picture.Embed(Packetize(DmBody()));
                AssertPeak(Deliver(formatter, picture, 1), 3072);
                picture.CorruptAllCopies();
                for (uint64_t counter = 2; counter < 1U + rate[2]; ++counter)
                    AssertPeak(Deliver(formatter, picture, counter), 3072);
                const auto dm = Deliver(formatter, picture, 1U + rate[2]);
                Assert::IsFalse(dm.valid || dm.allowSdrFallback);
            }
        }

        // ---- audit 2026-10-16: metadata (L1 min, L2/L8 trims) -------------

        TEST_METHOD(SceneMinimumIsCarriedWithMaxAndAverage)
        {
            SenderPicture picture(false);
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            picture.Embed(Packetize(DmBody(2048)));
            const auto dm = Deliver(formatter, picture, 1);
            AssertPeak(dm, 2048);
            Assert::AreEqual(62U, static_cast<unsigned>(dm.sceneMinPq));
            Assert::AreEqual(1024U, static_cast<unsigned>(dm.sceneAvgPq));
            Assert::AreEqual(0U, static_cast<unsigned>(dm.trimCount));
        }

        TEST_METHOD(L2AndL8TrimsAreParsedWithoutAffectingDm)
        {
            auto body = DmBody(2048);
            std::vector<uint8_t> l2;
            for (const uint16_t value : { uint16_t(2081), uint16_t(2148), uint16_t(1998),
                uint16_t(2048), uint16_t(2060), uint16_t(2058), uint16_t(0xFFFF) })
                Push16(l2, value);
            AddExtension(body, 2, l2);
            std::vector<uint8_t> l8{ 1 };
            for (const uint16_t value : { uint16_t(2100), uint16_t(2000), uint16_t(2040),
                uint16_t(2050), uint16_t(2070), uint16_t(0xFFFE), uint16_t(2048), uint16_t(2200) })
                Push16(l8, value);
            for (uint8_t i = 0; i < 12; ++i)
                l8.push_back(static_cast<uint8_t>(120 + i));
            AddExtension(body, 8, l8);
            std::vector<uint8_t> shortL8{ 3 };
            for (int i = 0; i < 6; ++i)
                Push16(shortL8, static_cast<uint16_t>(2048 + i));
            AddExtension(body, 8, shortL8);
            AddExtension(body, 2, std::vector<uint8_t>(10, 0x11)); // too short: skipped
            for (const bool high8 : { false, true })
            {
                SenderPicture picture(high8);
                picture.Embed(Packetize(body));
                Formatter formatter;
                formatter.OnVideoState(picture.state);
                const auto dm = Deliver(formatter, picture, 1);
                AssertPeak(dm, 2048);
                Assert::AreEqual(62U, static_cast<unsigned>(dm.sceneMinPq));
                Assert::AreEqual(3U, static_cast<unsigned>(dm.trimCount));
                Assert::IsFalse(dm.trimOverflow);
                const auto& a = dm.trims[0];
                Assert::AreEqual(2U, static_cast<unsigned>(a.level));
                Assert::AreEqual(2081U, static_cast<unsigned>(a.targetMaxPq));
                Assert::AreEqual(2148U, static_cast<unsigned>(a.slope));
                Assert::AreEqual(1998U, static_cast<unsigned>(a.offset));
                Assert::AreEqual(2048U, static_cast<unsigned>(a.power));
                Assert::AreEqual(2060U, static_cast<unsigned>(a.chromaWeight));
                Assert::AreEqual(2058U, static_cast<unsigned>(a.saturationGain));
                Assert::AreEqual(-1, static_cast<int>(a.msWeight));
                const auto& b = dm.trims[1];
                Assert::AreEqual(8U, static_cast<unsigned>(b.level));
                Assert::AreEqual(1U, static_cast<unsigned>(b.targetDisplayIndex));
                Assert::AreEqual(2100U, static_cast<unsigned>(b.slope));
                Assert::AreEqual(2070U, static_cast<unsigned>(b.saturationGain));
                Assert::AreEqual(-2, static_cast<int>(b.msWeight));
                Assert::IsTrue(b.hasMidContrastAndClip && b.hasSaturationVector && b.hasHueVector);
                Assert::AreEqual(2048U, static_cast<unsigned>(b.midContrast));
                Assert::AreEqual(2200U, static_cast<unsigned>(b.clipTrim));
                Assert::AreEqual(120U, static_cast<unsigned>(b.saturationVector[0]));
                Assert::AreEqual(131U, static_cast<unsigned>(b.hueVector[5]));
                const auto& c = dm.trims[2];
                Assert::AreEqual(3U, static_cast<unsigned>(c.targetDisplayIndex));
                Assert::AreEqual(2053U, static_cast<unsigned>(c.msWeight));
                Assert::IsFalse(c.hasMidContrastAndClip || c.hasSaturationVector || c.hasHueVector);
                // Matrices and source range are unchanged by trims.
                Assert::AreEqual(-0.5f, dm.nonlinear[0][1]);
                Assert::AreEqual(3696U, static_cast<unsigned>(dm.sourceMaxPq));
            }
        }

        TEST_METHOD(ExtensionLevelsAreSummarisedOncePerTitle)
        {
            TunnelLogSink sink;
            auto body = DmBody(2048);
            std::vector<uint8_t> l2;
            for (int f = 0; f < 7; ++f)
                Push16(l2, 2048);
            AddExtension(body, 2, l2);
            AddExtension(body, 5, std::vector<uint8_t>(8, 0));
            AddExtension(body, 2, l2);
            SenderPicture picture(false);
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            picture.Embed(Packetize(body));
            for (uint64_t counter = 1; counter <= 5; ++counter)
                AssertPeak(Deliver(formatter, picture, counter), 2048);
            const std::string line = "title DM extension levels (first complete DM): "
                "L1=yes L2=x2 L3=no L4=no L5=yes L6=no L8=no L9=no L10=no L11=no L254=no other=none";
            Assert::AreEqual(size_t(1), CountOccurrences(tunnelLog, line));
            Assert::AreEqual(size_t(1), CountOccurrences(tunnelLog, "first L2 trim (not applied)"));
            // A level that appears later in the title is reported once more.
            auto withL6 = body;
            AddExtension(withL6, 6, std::vector<uint8_t>(8, 0));
            picture.Embed(Packetize(withL6));
            Deliver(formatter, picture, 6);
            Deliver(formatter, picture, 7);
            Assert::AreEqual(size_t(1), CountOccurrences(tunnelLog, "(new level in title)"));
            // EOS ends the title; the next title is summarised again.
            picture.Embed(Packetize({}, 3, 3, true, true));
            Deliver(formatter, picture, 8);
            picture.Embed(Packetize(DmBody(1024)));
            AssertPeak(Deliver(formatter, picture, 9), 1024);
            Assert::AreEqual(size_t(1), CountOccurrences(tunnelLog,
                "(first complete DM): L1=yes L2=no L3=no L4=no L5=no L6=no"));
        }

        // ---- content intent 2026-10-17: L5 / L6 / L11 ----------------------

        TEST_METHOD(L5L6L11AreParsedIntoTheDmAndTheSceneDescriptor)
        {
            auto body = DmBody(2048);
            AppendExtension(body, 5, L5Payload(0, 0, 140, 140));
            AppendExtension(body, 6, L6Payload(1000, 50, 950, 400));
            // content type 1 (movies), D65 (0), reference mode, hints: sharpness 1, NR 2, MPEG NR 0,
            // FRC 3; brightness 2, colour 1.
            AppendExtension(body, 11, L11Payload(1, 0, true, 0x63, 0x90));
            for (const bool high8 : { false, true })
            {
                SenderPicture picture(high8);
                picture.Embed(Packetize(body));
                Formatter formatter;
                formatter.OnVideoState(picture.state);
                const auto dm = Deliver(formatter, picture, 1);
                AssertPeak(dm, 2048);
                Assert::IsTrue(dm.hasActiveArea);
                Assert::AreEqual(0U, static_cast<unsigned>(dm.activeAreaLeft));
                Assert::AreEqual(140U, static_cast<unsigned>(dm.activeAreaTop));
                Assert::AreEqual(140U, static_cast<unsigned>(dm.activeAreaBottom));
                Assert::IsTrue(dm.hasL6 && dm.hasContentLight);
                Assert::AreEqual(1000U, static_cast<unsigned>(dm.l6MaxDisplayMasteringLuminance));
                Assert::AreEqual(50U, static_cast<unsigned>(dm.l6MinDisplayMasteringLuminance));
                Assert::AreEqual(950U, static_cast<unsigned>(dm.maxCll));
                Assert::AreEqual(400U, static_cast<unsigned>(dm.maxFall));
                Assert::IsTrue(dm.hasL11 && dm.l11ReferenceMode);
                Assert::AreEqual(1U, static_cast<unsigned>(dm.l11ContentType));
                Assert::AreEqual(0U, static_cast<unsigned>(dm.l11Whitepoint));
                Assert::AreEqual(1U, static_cast<unsigned>(dm.l11Sharpness));
                Assert::AreEqual(2U, static_cast<unsigned>(dm.l11NoiseReduction));
                Assert::AreEqual(0U, static_cast<unsigned>(dm.l11MpegNoiseReduction));
                Assert::AreEqual(3U, static_cast<unsigned>(dm.l11FrameRateConversion));
                Assert::AreEqual(2U, static_cast<unsigned>(dm.l11Brightness));
                Assert::AreEqual(1U, static_cast<unsigned>(dm.l11Color));
                // Matrices, source range and L1 are unchanged by the new levels.
                Assert::AreEqual(-0.5f, dm.nonlinear[0][1]);
                Assert::AreEqual(3696U, static_cast<unsigned>(dm.sourceMaxPq));
                Assert::AreEqual(62U, static_cast<unsigned>(dm.sceneMinPq));

                // The descriptor carries each with its source tag.
                const SceneDescriptor d = SceneDescriptorParsers::FromDolbyVisionTunnel(dm, SceneDescriptor());
                Assert::IsTrue(d.maxCll.present && d.maxCllSource == SceneFieldSource::DvL6);
                Assert::AreEqual(950.0f, d.maxCll.nits);
                Assert::IsTrue(d.maxFall.present && d.maxFallSource == SceneFieldSource::DvL6);
                Assert::IsTrue(d.activeArea.present && d.activeArea.source == SceneFieldSource::DvL5);
                Assert::IsTrue(d.activeArea.FitsIn(1920, 1080));
                Assert::IsFalse(d.activeArea.FitsIn(1920, 280));
                Assert::IsTrue(d.contentIntent.present && d.contentIntent.source == SceneFieldSource::DvL11);
                Assert::AreEqual(1U, static_cast<unsigned>(d.contentIntent.contentType));
                Assert::AreEqual(3U, static_cast<unsigned>(d.contentIntent.frameRateConversion));
                // L6 MaxCLL is status only: the libplacebo mapping is the same as without it.
                VpvDolbyVisionMetadata withoutL6 = dm;
                withoutL6.hasL6 = withoutL6.hasContentLight = false;
                withoutL6.maxCll = withoutL6.maxFall = 0;
                const SceneDescriptor reference = SceneDescriptorParsers::FromDolbyVisionTunnel(withoutL6, SceneDescriptor());
                Assert::IsFalse(reference.maxCll.present);
                Assert::IsTrue(MappingPolicies::SameHdrMetadataBits(
                    MappingPolicies::ToLibplaceboHdrMetadata(d, DisplayProfile(), MappingPolicies::Default()),
                    MappingPolicies::ToLibplaceboHdrMetadata(reference, DisplayProfile(), MappingPolicies::Default())));
            }
        }

        TEST_METHOD(PackedL5AndOutOfRangeOrShortBlocksAreBoundsChecked)
        {
            // L5 in the RPU's packed 7-byte form; the 13-bit fields at their limits.
            auto body = DmBody(2048);
            AppendExtension(body, 5, L5PackedPayload(8191, 1, 4095, 4096));
            // MaxCLL above 10000 nits: the L6 block is corrupt and skipped.
            AppendExtension(body, 6, L6Payload(1000, 50, 12000, 400));
            // A second L6 (the first valid one would win; this one is valid but MaxFALL > MaxCLL).
            AppendExtension(body, 6, L6Payload(1000, 50, 300, 400));
            // A short L11 (3 bytes) is skipped; a later full one is taken.
            AppendExtension(body, 11, { 3, 0, 0 });
            AppendExtension(body, 11, L11Payload(0x83, 0x21, false));
            SenderPicture picture(false);
            picture.Embed(Packetize(body));
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            const auto dm = Deliver(formatter, picture, 1);
            AssertPeak(dm, 2048);   // the DM itself is never rejected for these blocks
            Assert::IsTrue(dm.hasActiveArea);
            Assert::AreEqual(8191U, static_cast<unsigned>(dm.activeAreaLeft));
            Assert::AreEqual(1U, static_cast<unsigned>(dm.activeAreaRight));
            Assert::AreEqual(4095U, static_cast<unsigned>(dm.activeAreaTop));
            Assert::AreEqual(4096U, static_cast<unsigned>(dm.activeAreaBottom));
            // The second L6 is in range, so it is kept, but its content light is unknown.
            Assert::IsTrue(dm.hasL6);
            Assert::IsFalse(dm.hasContentLight);
            Assert::AreEqual(0U, static_cast<unsigned>(dm.maxCll));
            // The reserved upper bits of content_type are masked (0x83 -> 3).
            Assert::IsTrue(dm.hasL11);
            Assert::AreEqual(3U, static_cast<unsigned>(dm.l11ContentType));
            Assert::AreEqual(1U, static_cast<unsigned>(dm.l11Whitepoint));
            Assert::IsFalse(dm.l11ReferenceMode);
            const SceneDescriptor d = SceneDescriptorParsers::FromDolbyVisionTunnel(dm, SceneDescriptor());
            Assert::IsFalse(d.maxCll.present);
            Assert::IsFalse(d.activeArea.FitsIn(3840, 2160), L"offsets wider than the raster do not fit");

            // An 8-byte L5 with a value above 13 bits is corrupt and skipped.
            auto wide = DmBody(2048);
            AppendExtension(wide, 5, L5Payload(0x2000, 0, 0, 0));
            AppendExtension(wide, 5, std::vector<uint8_t>(5, 0));   // too short: skipped
            picture.Embed(Packetize(wide));
            const auto second = Deliver(formatter, picture, 2);
            AssertPeak(second, 2048);
            Assert::IsFalse(second.hasActiveArea);
            Assert::IsFalse(second.hasL6 || second.hasL11);
        }

        TEST_METHOD(TruncatedL11BlockRejectsThePacketAndKeepsTheActiveDm)
        {
            auto good = DmBody(2048);
            AppendExtension(good, 11, L11Payload(3, 0, false));
            SenderPicture picture(false);
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            picture.Embed(Packetize(good));
            AssertPeak(Deliver(formatter, picture, 1), 2048);
            // The last block declares 40 bytes but the body ends after 4: the whole body is malformed.
            auto bad = DmBody(1024);
            AppendExtension(bad, 11, L11Payload(1, 0, true), 40);
            picture.Embed(Packetize(bad));
            std::vector<BYTE> output(formatter.GetOutFrameSize(), 0xCD);
            VideoFrame frame(picture.input.data(), 2, 0, nullptr);
            formatter.FormatVideoFrame(frame, output.data());
            const auto kept = formatter.GetVpvDolbyVisionMetadata();
            Assert::IsTrue(kept.valid);
            Assert::AreEqual(2048U, static_cast<unsigned>(kept.sceneMaxPq), L"the damaged DM replaced the active one");
            Assert::AreEqual(3U, static_cast<unsigned>(kept.l11ContentType));
            // A declared length shorter than the payload leaves an L11 of 2 bytes: skipped, DM valid.
            auto shortDeclared = DmBody(1024);
            std::vector<uint8_t> payload = L11Payload(1, 0, true);
            payload.resize(2);
            AppendExtension(shortDeclared, 11, payload);
            picture.Embed(Packetize(shortDeclared));
            const auto third = Deliver(formatter, picture, 3);
            AssertPeak(third, 1024);
            Assert::IsFalse(third.hasL11);
        }

        TEST_METHOD(TitleLogNamesTheL11ContentTypeOncePerTitle)
        {
            TunnelLogSink sink;
            auto body = DmBody(2048);
            AppendExtension(body, 11, L11Payload(3, 0, false, 0x01));
            SenderPicture picture(false);
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            picture.Embed(Packetize(body));
            for (uint64_t counter = 1; counter <= 4; ++counter)
                AssertPeak(Deliver(formatter, picture, counter), 2048);
            Assert::AreEqual(size_t(1), CountOccurrences(tunnelLog, "title L11 content type=3 (sport)"));
            Assert::AreEqual(size_t(1), CountOccurrences(tunnelLog, "frc=1 brightness=0 color=0 raw=03000100"));
            // EOS ends the title; a title without L11 says so once.
            picture.Embed(Packetize({}, 3, 3, true, true));
            Deliver(formatter, picture, 5);
            picture.Embed(Packetize(DmBody(1024)));
            AssertPeak(Deliver(formatter, picture, 6), 1024);
            AssertPeak(Deliver(formatter, picture, 7), 1024);
            Assert::AreEqual(size_t(1), CountOccurrences(tunnelLog, "title L11 content type=absent; L5 absent; L6 absent"));
        }

        TEST_METHOD(MoreTrimsThanCapacityAreFlaggedNotRejected)
        {
            auto body = DmBody(2048);
            for (uint16_t i = 0; i < 9; ++i)
            {
                std::vector<uint8_t> l2;
                for (int f = 0; f < 7; ++f)
                    Push16(l2, static_cast<uint16_t>(1000 + i));
                AddExtension(body, 2, l2);
            }
            SenderPicture picture(false);
            picture.Embed(Packetize(body));
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            const auto dm = Deliver(formatter, picture, 1);
            AssertPeak(dm, 2048);
            Assert::AreEqual(8U, static_cast<unsigned>(dm.trimCount));
            Assert::IsTrue(dm.trimOverflow);
            Assert::AreEqual(1007U, static_cast<unsigned>(dm.trims[7].targetMaxPq));
        }

        // ---- Bug hunt 2026-10-17 -------------------------------------------

        TEST_METHOD(L8BlocksBeforeL2CannotCrowdOutL2Trims)
        {
            // Eight L8 blocks arrive first, then two L2 blocks: both L2 trims
            // (the ones dv_trims applies) keep a slot; L8 fills what is left.
            auto body = DmBody(2048);
            for (uint8_t i = 0; i < 8; ++i)
            {
                std::vector<uint8_t> l8{ i };
                for (int f = 0; f < 6; ++f)
                    Push16(l8, 2048);
                AddExtension(body, 8, l8);
            }
            for (uint16_t i = 0; i < 2; ++i)
            {
                std::vector<uint8_t> l2;
                Push16(l2, static_cast<uint16_t>(2000 + i));
                for (int f = 0; f < 6; ++f)
                    Push16(l2, 2048);
                AddExtension(body, 2, l2);
            }
            SenderPicture picture(false);
            picture.Embed(Packetize(body));
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            const auto dm = Deliver(formatter, picture, 1);
            AssertPeak(dm, 2048);
            Assert::AreEqual(8U, static_cast<unsigned>(dm.trimCount));
            Assert::IsTrue(dm.trimOverflow);
            unsigned l2Count = 0, l8Count = 0;
            for (uint8_t t = 0; t < dm.trimCount; ++t)
            {
                if (dm.trims[t].level == 2)
                {
                    Assert::AreEqual(2000U + l2Count, static_cast<unsigned>(dm.trims[t].targetMaxPq));
                    ++l2Count;
                }
                else if (dm.trims[t].level == 8)
                {
                    Assert::AreEqual(l8Count, static_cast<unsigned>(dm.trims[t].targetDisplayIndex));
                    ++l8Count;
                }
            }
            Assert::AreEqual(2U, l2Count);
            Assert::AreEqual(6U, l8Count);
        }

        TEST_METHOD(LetterboxedSdrResolvesAlignmentFromTheWholePicture)
        {
            // Black bars cover the top (and bottom) quarter, i.e. far more than
            // the first 4096 pixels the old probe looked at. Several rasters,
            // padded strides and containers; both placements.
            struct Case { uint32_t width, height; VideoFrameEncoding encoding; };
            const Case cases[] = {
                { 130, 128, VideoFrameEncoding::R210 },
                { 1920, 1080, VideoFrameEncoding::R210 },
                { 1280, 720, VideoFrameEncoding::R10l },
                { 720, 576, VideoFrameEncoding::R10b } };
            for (const auto& test : cases)
            {
                for (const bool high8 : { false, true })
                {
                    SenderPicture sdr(high8, test.width, test.height, test.encoding);
                    sdr.FillSdrRamp();
                    const uint32_t bar = test.height / 4;
                    for (size_t pixel = 0; pixel < sdr.intensity.size(); ++pixel)
                    {
                        const size_t row = pixel / test.width;
                        if (row < bar || row >= test.height - bar)
                            sdr.WriteRgb8(pixel, 0, 0, 0);
                    }
                    Formatter formatter;
                    formatter.OnVideoState(sdr.state);
                    std::vector<BYTE> output;
                    const auto dm = Deliver(formatter, sdr, 1, &output);
                    const std::wstring where = std::to_wstring(test.width) + L"x" +
                        std::to_wstring(test.height) + L" high8=" + std::to_wstring(high8);
                    Assert::IsFalse(dm.valid || dm.requiresBlackFrame, where.c_str());
                    Assert::IsTrue(dm.allowSdrFallback, where.c_str());
                    Assert::AreEqual(high8 ? 1U : 2U,
                        static_cast<unsigned>(dm.rgbBitAlignment), where.c_str());
                    Assert::IsTrue(AllZero(output)); // the renderer uses the raw RGB frame
                }
            }
        }

        TEST_METHOD(BlackAndDarkSdrNeverLockAWrongAlignment)
        {
            for (const bool high8 : { false, true })
            {
                SenderPicture sdr(high8);
                Formatter formatter;
                formatter.OnVideoState(sdr.state);
                // All black: nothing discriminates, the placement stays unknown.
                for (size_t pixel = 0; pixel < sdr.intensity.size(); ++pixel)
                    sdr.WriteRgb8(pixel, 0, 0, 0);
                for (uint64_t counter = 1; counter <= 10; ++counter)
                {
                    const auto dm = Deliver(formatter, sdr, counter);
                    Assert::AreEqual(0U, static_cast<unsigned>(dm.rgbBitAlignment));
                    Assert::IsTrue(dm.allowSdrFallback);
                }
                // Dark scene (RGB8 values below 64): high8 has no bits in the
                // top two of each field, so it stays unknown; low8 sets the
                // low bits and resolves correctly. Never the wrong placement.
                for (size_t pixel = 0; pixel < sdr.intensity.size(); ++pixel)
                {
                    const unsigned v = static_cast<unsigned>((pixel * 7) % 64);
                    sdr.WriteRgb8(pixel, v, (v + 9) % 64, (v + 21) % 64);
                }
                const unsigned expected = high8 ? 1U : 2U;
                const auto dark = Deliver(formatter, sdr, 11);
                Assert::AreEqual(high8 ? 0U : 2U, static_cast<unsigned>(dark.rgbBitAlignment));
                // A bright letterboxed picture then resolves the placement.
                sdr.FillSdrRamp();
                for (size_t pixel = 0; pixel < sdr.intensity.size() / 2; ++pixel)
                    sdr.WriteRgb8(pixel, 0, 0, 0);
                const auto bright = Deliver(formatter, sdr, 12);
                Assert::AreEqual(expected, static_cast<unsigned>(bright.rgbBitAlignment));
                Assert::IsTrue(bright.allowSdrFallback);
            }
        }

        TEST_METHOD(GreySdrMenuAfterTunnelExitsWithinTheWindow)
        {
            // A grey menu (R = G = B around 128) after the tunnel stops without
            // EOS used to satisfy the neutral-R cue and stay black for ever.
            for (const bool high8 : { false, true })
            {
                SenderPicture tunnel(high8);
                SenderPicture menu(high8);
                const size_t width = menu.state->displayMode->FrameWidth();
                for (size_t pixel = 0; pixel < menu.intensity.size(); ++pixel)
                {
                    const size_t x = pixel % width, y = pixel / width;
                    unsigned v = 128;                       // background
                    if (y >= 40 && y < 60 && x >= 20 && x < 110)
                        v = 150;                            // highlighted item
                    if (y % 16 == 3 && x % 5 < 3)
                        v = 108;                            // text strokes
                    menu.WriteRgb8(pixel, v, v, v);
                }
                Formatter formatter;
                formatter.OnVideoState(tunnel.state);
                tunnel.Embed(Packetize(DmBody()));
                AssertPeak(Deliver(formatter, tunnel, 1), 3072);
                const uint64_t window = SdrExitPictures(24000, 1001);
                for (uint64_t counter = 2; counter <= window; ++counter)
                {
                    const auto dm = Deliver(formatter, menu, counter);
                    Assert::IsTrue(dm.requiresBlackFrame);
                    Assert::IsFalse(dm.allowSdrFallback);
                }
                const auto exited = Deliver(formatter, menu, window + 1);
                Assert::IsFalse(exited.valid || exited.requiresBlackFrame);
                Assert::IsTrue(exited.allowSdrFallback);
                Assert::AreEqual(high8 ? 1U : 2U, static_cast<unsigned>(exited.rgbBitAlignment));
            }
        }

        TEST_METHOD(GrainyMidGreyTunnelWithLostHeadersStaysTunnel)
        {
            // Mid-grey tunnel content (G near R near 128) is no longer held by
            // the neutral-R cue; its noisy low nibbles (B) still are.
            for (const bool high8 : { false, true })
            {
                SenderPicture picture(high8);
                uint32_t seed = 12345;
                for (size_t pixel = 0; pixel < picture.intensity.size(); ++pixel)
                {
                    seed = seed * 1664525U + 1013904223U;
                    picture.intensity[pixel] = static_cast<uint16_t>(2040 + ((seed >> 16) & 15U));
                    picture.chroma[pixel] = static_cast<uint16_t>(2040 + ((seed >> 24) & 15U));
                    picture.Pack(pixel);
                }
                picture.Embed(Packetize(DmBody()));
                Formatter formatter;
                formatter.OnVideoState(picture.state);
                AssertPeak(Deliver(formatter, picture, 1), 3072);
                picture.CorruptAllCopies();
                const uint64_t window = SdrExitPictures(24000, 1001);
                for (uint64_t counter = 2; counter < 2 + 3 * window; ++counter)
                {
                    const auto dm = Deliver(formatter, picture, counter);
                    Assert::IsFalse(dm.allowSdrFallback);
                    Assert::IsTrue(dm.requiresBlackFrame);
                }
            }
        }

        TEST_METHOD(LossLimitCountsSourcePicturesIncludingSkippedCounters)
        {
            // Only every third source picture reaches the formatter: the limit
            // (24 pictures, ~1 s at 23.976 Hz) is reached by counter span.
            SenderPicture picture(true);
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            picture.Embed(Packetize(DmBody()));
            AssertPeak(Deliver(formatter, picture, 1), 3072);
            picture.CorruptAllCopies();
            for (uint64_t counter = 2; counter < 25; counter += 3)
                AssertPeak(Deliver(formatter, picture, counter), 3072);
            auto dm = Deliver(formatter, picture, 25); // 25 - 2 + 1 = 24 source pictures
            Assert::IsFalse(dm.valid || dm.allowSdrFallback);
            Assert::IsTrue(dm.requiresBlackFrame);
            // Recovery clears the run; a counter reset during a later loss
            // restarts the span at the new counter instead of underflowing.
            picture.Embed(Packetize(DmBody(2048)));
            AssertPeak(Deliver(formatter, picture, 100), 2048);
            picture.CorruptAllCopies();
            AssertPeak(Deliver(formatter, picture, 101), 2048);
            for (uint64_t counter = 5; counter < 28; ++counter)
                AssertPeak(Deliver(formatter, picture, counter), 2048);
            dm = Deliver(formatter, picture, 28); // 28 - 5 + 1 = 24
            Assert::IsFalse(dm.valid || dm.allowSdrFallback);
        }

        // Integration 2026-10-17: a Magewell recoverable fault cycle publishes an
        // invalid and then a valid video state; the formatter's OnVideoState must
        // start the loss run over, so pictures lost before the fault do not count
        // towards the limit after it.
        TEST_METHOD(VideoStateCycleResetsTheLossRun)
        {
            SenderPicture picture(true);
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            picture.Embed(Packetize(DmBody()));
            AssertPeak(Deliver(formatter, picture, 1), 3072);
            picture.CorruptAllCopies();
            for (uint64_t counter = 2; counter < 22; ++counter)   // 20 pictures lost
                AssertPeak(Deliver(formatter, picture, counter), 3072);
            formatter.OnVideoState(picture.state);   // the fault cycle's new valid state
            picture.Embed(Packetize(DmBody()));
            AssertPeak(Deliver(formatter, picture, 1), 3072);
            picture.CorruptAllCopies();
            for (uint64_t counter = 2; counter < 25; ++counter)   // 23 lost: below the limit
                AssertPeak(Deliver(formatter, picture, counter), 3072);
            // (Had the run carried over, the limit would have hit at the 4th picture above.)
            const auto dm = Deliver(formatter, picture, 25);   // the 24th: the limit
            Assert::IsFalse(dm.valid || dm.allowSdrFallback, L"the limit counts only the pictures lost since the new state");
        }

        // dv_tunnel_fixes off (restore switch): the loss limit counts analysed
        // pictures again, so every third picture reaching the formatter does not
        // reach the limit by counter span.
        TEST_METHOD(DvTunnelFixesOffCountsAnalysedPictures)
        {
            SenderPicture picture(true);
            Formatter formatter;
            Assert::IsTrue(formatter.BugHuntFixes(), L"on by default");
            formatter.SetBugHuntFixes(false);
            formatter.OnVideoState(picture.state);
            picture.Embed(Packetize(DmBody()));
            AssertPeak(Deliver(formatter, picture, 1), 3072);
            picture.CorruptAllCopies();
            for (uint64_t counter = 2; counter < 25; counter += 3)
                AssertPeak(Deliver(formatter, picture, counter), 3072);
            AssertPeak(Deliver(formatter, picture, 25), 3072);   // 9 analysed pictures: the DM is still held
        }

        // ---- audit 2026-10-16: faithful-unpack coverage -------------------

        TEST_METHOD(AllContainersTimingsAndRastersUnpackBitExact)
        {
            struct Case { uint32_t width, height; unsigned scale, duration;
                VideoFrameEncoding encoding; bool high8; unsigned padding; };
            const Case cases[] = {
                { 1920, 1080, 24000, 1001, VideoFrameEncoding::R210, false, 0 },
                { 1920, 1080, 24, 1, VideoFrameEncoding::R10b, true, 3 },
                { 1920, 1080, 25, 1, VideoFrameEncoding::R10l, false, 1 },
                { 1920, 1080, 30000, 1001, VideoFrameEncoding::R10b, false, 2 },
                { 1920, 1080, 30, 1, VideoFrameEncoding::R10l, true, 3 },
                { 1920, 1080, 50, 1, VideoFrameEncoding::R210, true, 0 },
                { 1920, 1080, 60000, 1001, VideoFrameEncoding::R10b, true, 0 },
                { 1920, 1080, 60, 1, VideoFrameEncoding::R10l, false, 0 },
                { 1280, 720, 60000, 1001, VideoFrameEncoding::R210, false, 0 },
                { 1282, 721, 50, 1, VideoFrameEncoding::R10l, true, 2 }, // tail + odd height
                { 3840, 2160, 24000, 1001, VideoFrameEncoding::R10b, true, 1 },
                { 3840, 2160, 60000, 1001, VideoFrameEncoding::R10l, false, 3 },
            };
            for (const auto& test : cases)
            {
                SenderPicture picture(test.high8, test.width, test.height, test.encoding,
                    test.scale, test.duration, false, test.padding);
                // Five packets: the DM spans several raster lines.
                picture.Embed(Packetize(DmBody(2048, true, 425)));
                // P7-08 (05-#13): run SCALAR unconditionally on every host; assert AVX2 explicitly (no silent skip/continue).
                Assert::IsTrue(CpuFeatures::SupportsAvx2Kernels(),
                    L"x64 test host must support AVX2 kernels so AVX2 unpack parity is verified unconditionally");
                std::vector<BYTE> scalarOut;
                for (const auto method : { Formatter::ConversionMethod::SCALAR,
                    Formatter::ConversionMethod::AVX2 })
                {
                    Formatter formatter;
                    formatter.SetConversionMethod(method);
                    formatter.OnVideoState(picture.state);
                    std::vector<BYTE> output;
                    const auto dm = Deliver(formatter, picture, 1, &output);
                    AssertPeak(dm, 2048);
                    Assert::AreEqual(test.high8 ? 1U : 2U,
                        static_cast<unsigned>(dm.rgbBitAlignment));
                    AssertExactSamples(picture, output);
                    if (method == Formatter::ConversionMethod::SCALAR)
                        scalarOut = output;
                    else
                        Assert::IsTrue(output == scalarOut, L"AVX2 and scalar unpack must match bit-for-bit");
                }
            }
            // Mandatory negative control (Rule 3): flipping 1 bit in one packed tunnel input word must produce
            // a mismatch against the unperturbed reference for both SCALAR and AVX2 unpackers.
            {
                SenderPicture clean(false, 256, 128, VideoFrameEncoding::R210, 24000, 1001, false, 0);
                clean.Embed(Packetize(DmBody(2048, true, 425)));
                SenderPicture flipped = clean;
                const size_t targetByte = flipped.input.size() / 2;
                flipped.input[targetByte] ^= 0x04u;   // single active bit flip in packed 10-bit pixel payload
                for (const auto method : { Formatter::ConversionMethod::SCALAR, Formatter::ConversionMethod::AVX2 })
                {
                    Formatter refFmt, badFmt;
                    refFmt.SetConversionMethod(method);
                    badFmt.SetConversionMethod(method);
                    refFmt.OnVideoState(clean.state);
                    badFmt.OnVideoState(flipped.state);
                    std::vector<BYTE> refOut, badOut;
                    Deliver(refFmt, clean, 1, &refOut);
                    Deliver(badFmt, flipped, 1, &badOut);
                    Assert::IsTrue(refOut != badOut,
                        L"negative control: 1-bit flip in packed tunnel input must alter unpacked samples");
                }
            }
        }

        TEST_METHOD(R10ContainersCoverEveryTwelveBitCodeAndTails)
        {
            Assert::IsTrue(CpuFeatures::SupportsAvx2Kernels(),
                L"x64 test host must support AVX2 kernels (zero silent continue)");
            for (const auto encoding : { VideoFrameEncoding::R10b, VideoFrameEncoding::R10l })
            {
                for (const bool high8 : { false, true })
                {
                    for (const unsigned width : { 128U, 130U, 134U })
                    {
                        SenderPicture picture(high8, width, 100, encoding, 24000, 1001,
                            false, width & 3U);
                        picture.Embed(Packetize(DmBody()));
                        for (const auto method : { Formatter::ConversionMethod::SCALAR,
                            Formatter::ConversionMethod::AVX2 })
                        {
                            Formatter formatter;
                            formatter.SetConversionMethod(method);
                            formatter.OnVideoState(picture.state);
                            std::vector<BYTE> output;
                            AssertPeak(Deliver(formatter, picture, 1, &output), 3072);
                            AssertExactSamples(picture, output);
                        }
                    }
                }
            }
        }

        TEST_METHOD(MaximumLengthDmReassemblesAcrossOneHundredPackets)
        {
            // 0x2F00 bytes = 100 packets (300 copies), spanning 160 lines at 1080p.
            const size_t unknown = 0x2F00 - 71 - 5 - 11;
            const auto body = DmBody(2048, true, unknown);
            Assert::AreEqual(size_t(0x2F00), body.size());
            const auto packets = Packetize(body);
            Assert::AreEqual(size_t(100), packets.size());
            SenderPicture picture(false, 1920, 1080);
            picture.Embed(packets);
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            std::vector<BYTE> output;
            AssertPeak(Deliver(formatter, picture, 1, &output), 2048);
            AssertExactSamples(picture, output);
            // The last continuation packet damaged in every copy: rejected, old DM kept.
            picture.Embed(Packetize(DmBody(1024, true, unknown)));
            picture.CorruptAllCopies(99);
            AssertPeak(Deliver(formatter, picture, 2), 2048);
        }

        TEST_METHOD(MajorityVoteRecoversDifferentErrorsInAllThreeCopies)
        {
            for (const bool high8 : { false, true })
            {
                SenderPicture picture(high8);
                picture.Embed(Packetize(DmBody(2048, true, 157)));
                // Header and a continuation: each copy has a different bad bit.
                for (const size_t packet : { size_t(0), size_t(1) })
                {
                    picture.CorruptCopy(packet, 0, 17);
                    picture.CorruptCopy(packet, 1, 300);
                    picture.CorruptCopy(packet, 2, 901);
                }
                Formatter formatter;
                formatter.OnVideoState(picture.state);
                AssertPeak(Deliver(formatter, picture, 1), 2048);
            }
            // The same bit wrong in two copies cannot be repaired: no lock.
            // S1/S2 (F82 refined): an unconfirmed progressive tunnel picture with corrupt header
            // is held black (allowSdrFallback == false) up to UnconfirmedTunnelHoldFrames() so a
            // damaged tunnel start never flashes as SDR, then releases cleanly if never confirmed.
            SenderPicture picture(false);
            picture.Embed(Packetize(DmBody()));
            picture.CorruptCopy(0, 0, 40);
            picture.CorruptCopy(0, 1, 40);
            picture.CorruptCopy(0, 2, 41);
            Formatter formatter;
            formatter.OnVideoState(picture.state);
            const auto dm = Deliver(formatter, picture, 1);
            Assert::IsFalse(dm.valid);
            Assert::IsFalse(dm.allowSdrFallback);
            const uint64_t holdFrames = formatter.UnconfirmedTunnelHoldFrames();
            Assert::IsTrue(holdFrames >= 2ull);
            const auto dmReleased = Deliver(formatter, picture, holdFrames);
            Assert::IsFalse(dmReleased.valid);
            Assert::IsTrue(dmReleased.allowSdrFallback);
        }

        TEST_METHOD(UnsupportedSignalsAreRejectedCleanly)
        {
            // Interlaced raster: a valid tunnel never locks DV; output black.
            {
                SenderPicture picture(false, 1920, 1080, VideoFrameEncoding::R210,
                    30000, 1001, true);
                picture.Embed(Packetize(DmBody()));
                Formatter formatter;
                formatter.OnVideoState(picture.state);
                std::vector<BYTE> output;
                const auto dm = Deliver(formatter, picture, 1, &output);
                Assert::IsFalse(dm.valid || dm.requiresBlackFrame);
                Assert::IsTrue(dm.allowSdrFallback);
                Assert::IsTrue(AllZero(output));
            }
            // A card that rescales RGB8 into R10's 64-940 range does not keep
            // the tunnel bytes: CRC never validates, DV never locks.
            for (const auto encoding : { VideoFrameEncoding::R10b, VideoFrameEncoding::R10l })
            {
                SenderPicture picture(true, 130, 128, encoding, 24000, 1001, false, 0, true);
                picture.Embed(Packetize(DmBody()));
                Formatter formatter;
                formatter.OnVideoState(picture.state);
                std::vector<BYTE> output;
                const auto dm = Deliver(formatter, picture, 1, &output);
                Assert::IsFalse(dm.valid || dm.requiresBlackFrame);
                Assert::IsTrue(AllZero(output));
            }
            // Odd width and non-RGB containers are refused at configuration.
            {
                SenderPicture odd(false, 131, 128);
                Formatter formatter;
                Assert::ExpectException<std::runtime_error>([&]() { formatter.OnVideoState(odd.state); });
            }
            for (const auto encoding : { VideoFrameEncoding::V210, VideoFrameEncoding::R12B })
            {
                SenderPicture picture(false);
                picture.state->videoFrameEncoding = encoding;
                Formatter formatter;
                Assert::ExpectException<std::runtime_error>([&]() { formatter.OnVideoState(picture.state); });
            }
        }

        // S1 / S2: bounded pre-lock both-cues rule (~1.001 s derived from kPacketLossSeconds).
        // 1. S1: black/flat tunnel opening with an unreadable first header (all 3 copies corrupt)
        //    stays black (allowSdrFallback == false, no dark red flash), then locks cleanly on valid header.
        // 2. S2: progressive SDR with noisy blue over smooth green stays held for 1..holdLimit-1,
        //    releases cleanly at UnconfirmedTunnelHoldFrames() (~1.001 s), stays released without
        //    oscillation, and re-arms only after m_sdrFallbackFrames non-tunnel pictures.
        // 3. Interlaced SDR passes through immediately (allowSdrFallback == true, 0 hold).
        // 4. Negative controls verify single-cue vs both-cues and unbounded locked behavior.
        BEGIN_TEST_METHOD_ATTRIBUTE(S1S2_BoundedPreLockBothCues_BlackOpeningNoFlash_NoisyBlueSdrReleasesAndRearms_InterlacedImmediate)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(S1S2_BoundedPreLockBothCues_BlackOpeningNoFlash_NoisyBlueSdrReleasesAndRearms_InterlacedImmediate)
        {
            constexpr uint32_t kW = 130u, kH = 128u;
            const auto validPackets = Packetize(DmBody(2048));

            // ---- 1. S1: Black/flat tunnel opening with unreadable first header (all 3 copies corrupt) ----
            {
                SenderPicture blackCorrupt(true, kW, kH);
                blackCorrupt.SetFlat(0u, 2048u);   // tunnel black: R=128, G=0, B=0 (Cue 2 true, Cue 1 smooth-B false!)
                blackCorrupt.Embed(validPackets);
                blackCorrupt.CorruptAllCopies(0);

                // Negative control proving S1 hazard is real: outside the 3072-px header region, B is flat 0
                // (Cue 1 noisy-B alone would miss a black/flat tunnel opening and flash dark red as SDR),
                // while LooksLikeTunnelContent (both cues) detects it via Cue 2 (R=128, |R-G|>32).
                uint32_t bodyBTransitions = 0u;
                for (size_t px = 3072u; px + 1u < blackCorrupt.intensity.size(); ++px)
                {
                    const unsigned bCur = (blackCorrupt.chroma[px] % 16u) * 16u + (blackCorrupt.intensity[px] % 16u);
                    const unsigned bNxt = (blackCorrupt.chroma[px + 1u] % 16u) * 16u + (blackCorrupt.intensity[px + 1u] % 16u);
                    if (bCur != bNxt)
                        ++bodyBTransitions;
                }
                Assert::AreEqual(0u, bodyBTransitions,
                    L"S1 negative control: black tunnel body must have 0 B transitions so single-cue (Cue 1 only) cannot save it");
                Formatter::RasterView blackRaster;
                blackRaster.data = blackCorrupt.input.data();
                blackRaster.width = kW;
                blackRaster.height = kH;
                blackRaster.stride = blackCorrupt.state->BytesPerRow();
                blackRaster.encoding = VideoFrameEncoding::R210;
                Assert::IsTrue(Formatter::LooksLikeTunnelContent(blackRaster),
                    L"S1 precondition: both-cues heuristic detects black/flat tunnel opening");

                Formatter fmt;
                fmt.OnVideoState(blackCorrupt.state);
                std::vector<BYTE> out1;
                const auto md1 = Deliver(fmt, blackCorrupt, 1u, &out1);
                Assert::IsFalse(md1.valid, L"S1: unreadable first header cannot lock DV");
                Assert::IsFalse(md1.allowSdrFallback,
                    L"S1: black/flat tunnel opening with corrupt first header must stay black (no dark red SDR flash)");
                Assert::IsTrue(AllZero(out1), L"S1: held pre-lock black opening outputs zero picture");

                // Next picture delivers a valid DV header -> locks cleanly!
                SenderPicture validLock(true, kW, kH);
                validLock.SetFlat(0u, 2048u);
                validLock.Embed(validPackets);
                const auto md2 = Deliver(fmt, validLock, 2u);
                AssertPeak(md2, 2048);
                Assert::IsFalse(md2.allowSdrFallback, L"S1: valid header locks cleanly after held black opening");
            }

            // Build progressive SDR with noisy low-nibble blue over smooth green (Cue 1 true, no valid DV header).
            auto buildNoisyBlueSdr = [&](bool interlaced, unsigned ts, unsigned fd) {
                SenderPicture pic(true, kW, kH, VideoFrameEncoding::R210, ts, fd, interlaced);
                for (uint32_t y = 0; y < kH; ++y)
                    for (uint32_t x = 0; x < kW; ++x)
                    {
                        const uint32_t idx = y * kW + x;
                        const unsigned r8 = 40u + ((x + y) & 3u);           // non-neutral R (Cue 2 false)
                        const unsigned g8 = static_cast<unsigned>((y * 2u) & 0xFFu); // smooth G
                        const unsigned b8 = static_cast<unsigned>(((idx * 73u + 19u) & 0x0Fu) * 16u + ((idx * 37u) & 0x0Fu));
                        pic.WriteRgb8(idx, r8, g8, b8);
                    }
                return pic;
            };

            // ---- 2. S2: Progressive noisy-blue SDR held up to UnconfirmedTunnelHoldFrames(), releases, stays released, re-arms ----
            {
                SenderPicture noisyBlueSdr = buildNoisyBlueSdr(false, 24000u, 1001u);
                Formatter::RasterView noisyRaster;
                noisyRaster.data = noisyBlueSdr.input.data();
                noisyRaster.width = kW;
                noisyRaster.height = kH;
                noisyRaster.stride = noisyBlueSdr.state->BytesPerRow();
                noisyRaster.encoding = VideoFrameEncoding::R210;
                Assert::IsTrue(Formatter::LooksLikeTunnelContent(noisyRaster),
                    L"S2 negative control: noisy-blue-over-smooth-green SDR genuinely triggers tunnel heuristic (unbounded hold would stay black forever)");

                Formatter fmt;
                fmt.OnVideoState(noisyBlueSdr.state);
                const uint64_t holdLimit = fmt.UnconfirmedTunnelHoldFrames();
                Assert::AreEqual<uint64_t>(24ull, holdLimit,
                    L"S2: at 23.976 Hz, derived UnconfirmedTunnelHoldFrames() must be 24 (~1.001 s)");

                for (uint64_t c = 1u; c < holdLimit; ++c)
                {
                    const auto md = Deliver(fmt, noisyBlueSdr, c);
                    Assert::IsFalse(md.valid, L"S2: unconfirmed SDR never sets md.valid");
                    Assert::IsFalse(md.allowSdrFallback,
                        L"S2: noisy-blue progressive raster must stay held before UnconfirmedTunnelHoldFrames()");
                }

                // Exact release boundary: frame `holdLimit` releases cleanly to SDR.
                const auto mdRelease = Deliver(fmt, noisyBlueSdr, holdLimit);
                Assert::IsFalse(mdRelease.valid);
                Assert::IsFalse(mdRelease.requiresBlackFrame);
                Assert::IsTrue(mdRelease.allowSdrFallback,
                    L"S2: unconfirmed noisy-blue SDR must release at UnconfirmedTunnelHoldFrames()");

                // Stays released on subsequent noisy-blue SDR frames (no oscillation back to black).
                uint64_t ctr = holdLimit;
                for (uint64_t k = 0; k < 5u; ++k)
                {
                    ++ctr;
                    const auto mdStay = Deliver(fmt, noisyBlueSdr, ctr);
                    Assert::IsFalse(mdStay.valid);
                    Assert::IsTrue(mdStay.allowSdrFallback,
                        L"S2: released unconfirmed SDR must stay released without oscillating back to black");
                }

                // Re-arm rule: fewer than m_sdrFallbackFrames non-tunnel pictures must NOT prematurely re-arm,
                // while >= m_sdrFallbackFrames non-tunnel pictures MUST re-arm the pre-lock guard.
                SenderPicture plainGreySdr(true, kW, kH, VideoFrameEncoding::R210, 24000u, 1001u, false);
                for (size_t px = 0; px < plainGreySdr.intensity.size(); ++px)
                    plainGreySdr.WriteRgb8(px, 67u, 67u, 67u);
                const uint64_t sdrExitFrames = SdrExitPictures(24000u, 1001u);
                Assert::AreEqual<uint64_t>(48ull, sdrExitFrames);

                for (uint64_t k = 0; k < sdrExitFrames - 1u; ++k)
                {
                    ++ctr;
                    Assert::IsTrue(Deliver(fmt, plainGreySdr, ctr).allowSdrFallback);
                }
                ++ctr;
                Assert::IsTrue(Deliver(fmt, noisyBlueSdr, ctr).allowSdrFallback,
                    L"S2 re-arm negative control: fewer than m_sdrFallbackFrames non-tunnel frames must not re-arm early");

                for (uint64_t k = 0; k < sdrExitFrames; ++k)
                {
                    ++ctr;
                    Assert::IsTrue(Deliver(fmt, plainGreySdr, ctr).allowSdrFallback);
                }
                ++ctr;
                const auto mdRearmed = Deliver(fmt, noisyBlueSdr, ctr);
                Assert::IsFalse(mdRearmed.valid);
                Assert::IsFalse(mdRearmed.allowSdrFallback,
                    L"S2 re-arm: after m_sdrFallbackFrames non-tunnel frames, pre-lock guard must re-arm");
            }

            // ---- 3. Negative control: once DV IS locked (m_tunnelConfirmed == true), the pre-lock release limit
            //         does NOT prematurely release header-less tunnel-like pictures to SDR! ----
            {
                SenderPicture validLock(true, kW, kH);
                validLock.Embed(validPackets);
                SenderPicture blackHeaderless(true, kW, kH);
                blackHeaderless.SetFlat(0u, 2048u);

                Formatter lockedFmt;
                lockedFmt.OnVideoState(validLock.state);
                AssertPeak(Deliver(lockedFmt, validLock, 1u), 2048);
                const uint64_t pastBothWindows = lockedFmt.UnconfirmedTunnelHoldFrames() + SdrExitPictures(24000u, 1001u) + 5u;
                (void)Deliver(lockedFmt, blackHeaderless, 2u);
                const auto mdLockedHold = Deliver(lockedFmt, blackHeaderless, 2u + pastBothWindows);
                Assert::IsFalse(mdLockedHold.valid);
                Assert::IsTrue(mdLockedHold.requiresBlackFrame,
                    L"S1/S2 locked negative control: locked tunnel retains black hold past pre-lock & SDR-exit windows");
                Assert::IsFalse(mdLockedHold.allowSdrFallback,
                    L"S1/S2 locked negative control: locked tunnel must NOT release header-less tunnel black to SDR");
            }

            // ---- 4. Interlaced SDR passes through immediately (allowSdrFallback == true, 0 hold) ----
            {
                SenderPicture interlacedNoisyBlue = buildNoisyBlueSdr(true, 30000u, 1001u);
                Formatter fmt;
                fmt.OnVideoState(interlacedNoisyBlue.state);
                const auto md = Deliver(fmt, interlacedNoisyBlue, 1u);
                Assert::IsFalse(md.valid);
                Assert::IsFalse(md.requiresBlackFrame);
                Assert::IsTrue(md.allowSdrFallback,
                    L"S1/S2 interlaced: noisy-blue interlaced SDR must pass through immediately with 0 hold");
            }
            {
                SenderPicture interlacedNeutralR(true, kW, kH, VideoFrameEncoding::R210, 30000u, 1001u, true);
                for (size_t px = 0; px < interlacedNeutralR.intensity.size(); ++px)
                    interlacedNeutralR.WriteRgb8(px, 128u, 20u, 20u);
                Formatter fmt;
                fmt.OnVideoState(interlacedNeutralR.state);
                const auto md = Deliver(fmt, interlacedNeutralR, 1u);
                Assert::IsFalse(md.valid);
                Assert::IsFalse(md.requiresBlackFrame);
                Assert::IsTrue(md.allowSdrFallback,
                    L"S1/S2 interlaced: neutral-R interlaced SDR must pass through immediately with 0 hold");
            }
        }
    };

    namespace
    {
        // dv_tunnel_gpu_unpack: AnalyzeFrame on a frame whose pixels beyond the
        // readable pages are PAGE_NOACCESS (SEH here: no C++ unwinding).
        bool AnalyzeWithinReadableBytes(Formatter& formatter, const VideoFrame& frame,
            Formatter::FrameResult& result)
        {
            __try
            {
                result = formatter.AnalyzeFrame(frame);
                return true;
            }
            __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ?
                EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
            {
                return false;
            }
        }

        bool SameTrim(const VpvDolbyVisionMetadata::Trim& a, const VpvDolbyVisionMetadata::Trim& b)
        {
            return a.level == b.level && a.targetDisplayIndex == b.targetDisplayIndex &&
                a.targetMaxPq == b.targetMaxPq && a.slope == b.slope && a.offset == b.offset &&
                a.power == b.power && a.chromaWeight == b.chromaWeight && a.saturationGain == b.saturationGain &&
                a.msWeight == b.msWeight && a.hasMidContrastAndClip == b.hasMidContrastAndClip &&
                a.midContrast == b.midContrast && a.clipTrim == b.clipTrim &&
                a.hasSaturationVector == b.hasSaturationVector &&
                std::memcmp(a.saturationVector, b.saturationVector, sizeof(a.saturationVector)) == 0 &&
                a.hasHueVector == b.hasHueVector &&
                std::memcmp(a.hueVector, b.hueVector, sizeof(a.hueVector)) == 0;
        }

        bool SameTargetDisplay(const VpvDolbyVisionMetadata::TargetDisplay& a,
            const VpvDolbyVisionMetadata::TargetDisplay& b)
        {
            return a.index == b.index && a.maxPq == b.maxPq && a.minPq == b.minPq &&
                a.primaryIndex == b.primaryIndex;
        }

        bool SameMetadata(const VpvDolbyVisionMetadata& a, const VpvDolbyVisionMetadata& b)
        {
            if (!(a.valid == b.valid && a.fullRange == b.fullRange && a.allowSdrFallback == b.allowSdrFallback &&
                a.requiresBlackFrame == b.requiresBlackFrame && a.rgbBitAlignment == b.rgbBitAlignment &&
                std::memcmp(a.nonlinear, b.nonlinear, sizeof(a.nonlinear)) == 0 &&
                std::memcmp(a.nonlinearOffset, b.nonlinearOffset, sizeof(a.nonlinearOffset)) == 0 &&
                std::memcmp(a.linear, b.linear, sizeof(a.linear)) == 0 &&
                a.sourceMinPq == b.sourceMinPq && a.sourceMaxPq == b.sourceMaxPq &&
                a.hasSceneMetadata == b.hasSceneMetadata && a.sceneMinPq == b.sceneMinPq &&
                a.sceneMaxPq == b.sceneMaxPq && a.sceneAvgPq == b.sceneAvgPq &&
                a.hasSourcePrimaries == b.hasSourcePrimaries &&
                a.sourcePrimariesMalformed == b.sourcePrimariesMalformed &&
                a.sourcePrimaryIndex == b.sourcePrimaryIndex &&
                a.hasCustomSourcePrimaries == b.hasCustomSourcePrimaries &&
                std::memcmp(a.sourcePrimaryCoordinates, b.sourcePrimaryCoordinates, sizeof(a.sourcePrimaryCoordinates)) == 0 &&
                a.trimCount == b.trimCount && a.trimOverflow == b.trimOverflow &&
                a.hasActiveArea == b.hasActiveArea && a.activeAreaLeft == b.activeAreaLeft &&
                a.activeAreaRight == b.activeAreaRight && a.activeAreaTop == b.activeAreaTop &&
                a.activeAreaBottom == b.activeAreaBottom &&
                a.hasL6 == b.hasL6 &&
                a.l6MaxDisplayMasteringLuminance == b.l6MaxDisplayMasteringLuminance &&
                a.l6MinDisplayMasteringLuminance == b.l6MinDisplayMasteringLuminance &&
                a.hasContentLight == b.hasContentLight && a.maxCll == b.maxCll && a.maxFall == b.maxFall &&
                a.hasL11 == b.hasL11 && a.l11ContentType == b.l11ContentType &&
                a.l11Whitepoint == b.l11Whitepoint && a.l11ReferenceMode == b.l11ReferenceMode &&
                a.l11Sharpness == b.l11Sharpness && a.l11NoiseReduction == b.l11NoiseReduction &&
                a.l11MpegNoiseReduction == b.l11MpegNoiseReduction &&
                a.l11FrameRateConversion == b.l11FrameRateConversion &&
                a.l11Brightness == b.l11Brightness && a.l11Color == b.l11Color &&
                std::memcmp(a.l11Raw, b.l11Raw, sizeof(a.l11Raw)) == 0 &&
                a.reusedPreviousDm == b.reusedPreviousDm &&
                a.targetDisplayCount == b.targetDisplayCount &&
                a.hasL9 == b.hasL9 && a.l9SourcePrimaryIndex == b.l9SourcePrimaryIndex &&
                a.dmHoldPhase == b.dmHoldPhase && a.dmRejectedPictures == b.dmRejectedPictures))
                return false;
            for (uint8_t i = 0; i < a.trimCount && i < VpvDolbyVisionMetadata::kMaxTrims; ++i)
                if (!SameTrim(a.trims[i], b.trims[i]))
                    return false;
            for (uint8_t i = 0; i < a.targetDisplayCount && i < VpvDolbyVisionMetadata::kMaxTargetDisplays; ++i)
                if (!SameTargetDisplay(a.targetDisplays[i], b.targetDisplays[i]))
                    return false;
            return true;
        }
    }

    // dv_tunnel_gpu_unpack (2026-10-16): the GPU path's two halves. The CPU keeps
    // the DM packet (AnalyzeFrame); the shader (transcribed in
    // DolbyVisionTunnelUnpackReference) must write exactly the CPU's planes.
    // P7-09 (05-#15): renamed from *GpuUnpackReferenceTests (pure CPU reference check, zero Cpu exemption).
    TEST_CLASS(DolbyVisionTunnelUnpackReferenceTests)
    {
    public:
        TEST_METHOD(ShaderFetchAndStoreRoundTripsAreExact)
        {
            // Every byte through the rgba8 fetch, every 16-bit sample through
            // the unorm16 store.
            for (uint32_t b = 0; b < 256; ++b)
                Assert::AreEqual(b, DolbyVisionTunnelUnpackReference::FetchByte(static_cast<uint8_t>(b)));
            for (uint32_t v = 0; v < 65536; ++v)
                if (DolbyVisionTunnelUnpackReference::StoreUnorm16(v) != v)
                    Assert::Fail((L"unorm16 store changed " + std::to_wstring(v)).c_str());
        }

        TEST_METHOD(ShaderReferenceMatchesCpuUnpackBitExactly)
        {
            Assert::IsTrue(CpuFeatures::SupportsAvx2Kernels(),
                L"x64 test host must support AVX2 kernels (zero silent continue)");
            // Sender pictures (every 12-bit code), then every pixel after the
            // packet replaced by arbitrary 32-bit words (the unused top bits and
            // the r210 bits outside the RGB8 placement set too) and the row
            // padding filled: the reference equals the CPU's scalar and AVX2
            // planes, for both RGB8 placements, in each container the CPU
            // decodes (r210, R10b, R10l with the padding bits set).
            uint32_t seed = 0x2545F491u;
            auto next = [&seed]() { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
            int cases = 0;
            for (const VideoFrameEncoding container : { VideoFrameEncoding::R210,
                VideoFrameEncoding::R10b, VideoFrameEncoding::R10l })
            for (const bool high8 : { false, true })
                for (const unsigned width : { 128U, 130U, 134U, 1922U })
                {
                    const unsigned height = width > 1000 ? 1081U : 100U;
                    SenderPicture picture(high8, width, height, container, 24000, 1001, false, 3);
                    picture.Embed(Packetize(DmBody()));
                    const size_t rowBytes = picture.state->BytesPerRow();
                    for (size_t row = 0; row < height; ++row)
                        for (size_t byte = 0; byte + 4 <= rowBytes; byte += 4)
                        {
                            const size_t pixel = row * width + byte / 4;
                            if (byte / 4 < width && pixel < 3072)
                                continue;
                            const uint32_t word = next();
                            std::memcpy(picture.input.data() + row * rowBytes + byte, &word, 4);
                        }
                    for (const auto method : { Formatter::ConversionMethod::SCALAR, Formatter::ConversionMethod::AVX2 })
                    {
                        Formatter formatter;
                        formatter.SetConversionMethod(method);
                        formatter.OnVideoState(picture.state);
                        std::vector<BYTE> output;
                        AssertPeak(Deliver(formatter, picture, 1, &output), 3072);
                        {
                            std::vector<uint16_t> reference(static_cast<size_t>(width) * height * 2, 0xEEEE);
                            DolbyVisionTunnelUnpackReference::UnpackFrame(picture.input.data(), rowBytes,
                                static_cast<int>(width), static_cast<int>(height), container, high8, reference.data());
                            Assert::AreEqual(reference.size() * 2, output.size());
                            if (std::memcmp(reference.data(), output.data(), output.size()) != 0)
                            {
                                const auto* cpu = reinterpret_cast<const uint16_t*>(output.data());
                                size_t i = 0;
                                while (cpu[i] == reference[i]) ++i;
                                Assert::Fail((std::wstring(container == VideoFrameEncoding::R210 ? L"r210 " :
                                    container == VideoFrameEncoding::R10b ? L"R10b " : L"R10l ") +
                                    (high8 ? L"high8 " : L"low8 ") + std::to_wstring(width) +
                                    L": the shader reference differs from the CPU at sample " + std::to_wstring(i) + L": " +
                                    std::to_wstring(reference[i]) + L" vs " + std::to_wstring(cpu[i])).c_str());
                            }
                            ++cases;
                        }
                    }
                }
            Logger::WriteMessage((L"shader reference: " + std::to_wstring(cases) + L" frames bit-exact with the CPU unpack\n").c_str());
        }

        TEST_METHOD(AnalyzeFrameTracksFormatVideoFrameOnEveryPicture)
        {
            // Two formatters fed the same pictures, one AnalyzeFrame only: the
            // same results, metadata, contract and alignment through lock, no_md,
            // advance metadata, an alignment change, CRC loss to the loss limit,
            // fresh DM with EOS and the SDR boundary after it.
            SenderPicture high(true), low(false);
            auto richDm = DmBody(3072, false);
            {
                std::vector<uint8_t> l2;
                for (const uint16_t value : { uint16_t(2081), uint16_t(2148), uint16_t(1998),
                    uint16_t(2048), uint16_t(2060), uint16_t(2058), uint16_t(0xFFFF) })
                    Push16(l2, value);
                AddExtension(richDm, 2, l2);
                AppendExtension(richDm, 5, L5Payload(12, 16, 140, 142));
                AppendExtension(richDm, 6, L6Payload(1000, 50, 950, 400));
                AppendExtension(richDm, 11, L11Payload(1, 0, true, 0x63, 0x90));
            }
            high.Embed(Packetize(richDm));
            Formatter full, analyzed;
            full.OnVideoState(high.state);
            analyzed.OnVideoState(high.state);
            uint64_t counter = 0;
            auto step = [&](SenderPicture& picture)
            {
                ++counter;
                std::vector<BYTE> output(full.GetOutFrameSize(), 0xCD);
                const VideoFrame frame(picture.input.data(), counter, 0, nullptr);
                Assert::IsTrue(full.FormatVideoFrame(frame, output.data()));
                const auto result = analyzed.AnalyzeFrame(frame);
                Assert::IsTrue(result != Formatter::FrameResult::REJECTED);
                const bool black = std::all_of(output.begin(), output.end(), [](BYTE b) { return b == 0; });
                Assert::IsTrue(SameMetadata(full.GetVpvDolbyVisionMetadata(), analyzed.GetVpvDolbyVisionMetadata()),
                    (L"metadata differs at picture " + std::to_wstring(counter)).c_str());
                const auto a = full.GetOutputContract(), b = analyzed.GetOutputContract();
                Assert::IsTrue(a.sampleRange == b.sampleRange && a.colorDepth == b.colorDepth && a.bitShift == b.bitShift);
                Assert::AreEqual(full.PlanesHighAligned(), analyzed.PlanesHighAligned());
                if (result == Formatter::FrameResult::PICTURE)
                {
                    // The planes the GPU writes: the CPU's, from the alignment reported.
                    std::vector<uint16_t> reference(output.size() / 2);
                    DolbyVisionTunnelUnpackReference::UnpackFrame(picture.input.data(), picture.state->BytesPerRow(),
                        static_cast<int>(picture.state->displayMode->FrameWidth()),
                        static_cast<int>(picture.state->displayMode->FrameHeight()),
                        VideoFrameEncoding::R210, analyzed.PlanesHighAligned(), reference.data());
                    Assert::IsTrue(std::memcmp(reference.data(), output.data(), output.size()) == 0,
                        (L"planes differ at picture " + std::to_wstring(counter)).c_str());
                }
                else
                    Assert::IsTrue(black, (L"BLACK but the CPU wrote a picture at " + std::to_wstring(counter)).c_str());
                return result;
            };
            Assert::IsTrue(step(high) == Formatter::FrameResult::PICTURE);           // lock
            {
                const auto& lockedMd = analyzed.GetVpvDolbyVisionMetadata();
                Assert::AreEqual<uint8_t>(1, lockedMd.trimCount);
                Assert::IsTrue(lockedMd.hasActiveArea && lockedMd.hasL6 && lockedMd.hasL11);
            }
            high.Embed(Packetize({}, 3, 3, true));
            Assert::IsTrue(step(high) == Formatter::FrameResult::PICTURE);           // no_md keeps DM
            high.Embed(Packetize(DmBody(2048), 3, 4));
            Assert::IsTrue(step(high) == Formatter::FrameResult::PICTURE);           // advance DM
            high.Embed(Packetize({}, 4, 4, true));
            Assert::IsTrue(step(high) == Formatter::FrameResult::PICTURE);
            low.Embed(Packetize(DmBody(1024), 4, 4));
            Assert::IsTrue(step(low) == Formatter::FrameResult::PICTURE);            // alignment change
            Assert::IsFalse(analyzed.PlanesHighAligned());
            low.CorruptAllCopies();
            for (int k = 0; k < 26; ++k)
                step(low);                                                            // loss to the limit
            Assert::IsTrue(step(low) == Formatter::FrameResult::BLACK);
            low.Embed(Packetize(DmBody(512), 5, 5, false, true));
            Assert::IsTrue(step(low) == Formatter::FrameResult::PICTURE);            // fresh DM with EOS
            std::fill(low.input.begin(), low.input.end(), 0);
            Assert::IsTrue(step(low) == Formatter::FrameResult::BLACK);              // past EOS: SDR allowed
            Assert::IsTrue(analyzed.GetVpvDolbyVisionMetadata().allowSdrFallback);
        }

        TEST_METHOD(PackedAnalysisSamplesEqualTheDecodedPlanes)
        {
            // With the GPU unpack the CPU analysis samples the raw r210 words:
            // every pixel gives the codes the CPU planes give (both placements,
            // full and limited DM range), with the same domain and contract;
            // an untrusted picture or a bad placement gives no source.
            for (const bool high8 : { false, true })
                for (const bool fullRange : { true, false })
                {
                    SenderPicture picture(high8, 130, 128);
                    picture.Embed(Packetize(DmBody(3072, fullRange)));
                    Formatter formatter;
                    formatter.OnVideoState(picture.state);
                    std::vector<BYTE> planes;
                    const auto dm = Deliver(formatter, picture, 1, &planes);
                    auto rawOwner = std::make_shared<std::vector<BYTE>>(picture.input);
                    auto planeOwner = std::make_shared<std::vector<BYTE>>(planes);
                    VpvAnalysisFrameInput input;
                    input.nativeData = rawOwner->data();
                    input.nativeBytes = rawOwner->size();
                    input.nativeRowBytes = picture.state->BytesPerRow();
                    input.nativeOwner = rawOwner;
                    input.convertedData = planeOwner->data();
                    input.convertedBytes = planeOwner->size();
                    input.convertedOwner = planeOwner;
                    input.convertedContract = formatter.GetOutputContract();
                    input.dolby = dm;
                    input.width = 130;
                    input.height = 128;
                    input.encoding = VideoFrameEncoding::R210;
                    input.colorspace = ColorSpace::BT_2020;
                    input.sourceGeneration = 7;
                    input.converted422 = true;
                    input.dolbyVisionTunnel = true;
                    const auto decoded = VpvPrepareAnalysisFrame(input);
                    VpvAnalysisFrameInput packedInput = input;
                    packedInput.convertedData = nullptr;
                    packedInput.convertedBytes = 0;
                    packedInput.convertedOwner = nullptr;
                    packedInput.dolbyTunnelPackedAlignment = formatter.PlanesHighAligned() ? 1 : 2;
                    const auto packed = VpvPrepareAnalysisFrame(packedInput);
                    Assert::IsTrue(decoded.IsValid() && packed.IsValid());
                    // R10b / R10l containers of the same picture sample the same codes.
                    for (const VideoFrameEncoding container : { VideoFrameEncoding::R10b, VideoFrameEncoding::R10l })
                    {
                        auto repacked = std::make_shared<std::vector<BYTE>>(rawOwner->size());
                        DolbyVisionTunnelUnpackReference::RepackR210(rawOwner->data(), repacked->data(), repacked->size(),
                            container, 2);
                        VpvAnalysisFrameInput r10 = packedInput;
                        r10.nativeData = repacked->data();
                        r10.nativeOwner = repacked;
                        r10.encoding = container;
                        const auto r10Packed = VpvPrepareAnalysisFrame(r10);
                        Assert::IsTrue(r10Packed.IsValid(), L"R10 packed analysis unavailable");
                        for (int y = 0; y < 128; ++y)
                            for (int x = 0; x < 130; ++x)
                            {
                                AnalysisLumaSample a, b;
                                Assert::IsTrue(decoded.source.Sample(x, y, a) && r10Packed.source.Sample(x, y, b));
                                if (a.luma != b.luma || a.chromaU != b.chromaU || a.chromaV != b.chromaV)
                                    Assert::Fail((L"R10 packed analysis differs at (" + std::to_wstring(x) + L", " +
                                        std::to_wstring(y) + L")").c_str());
                            }
                    }
                    Assert::AreEqual(static_cast<int>(Vpv::AnalysisLuma::kPackedDolbyVision422), static_cast<int>(packed.source.format));
                    Assert::AreEqual(static_cast<int>(decoded.domain), static_cast<int>(packed.domain));
                    Assert::IsTrue(decoded.sampleRange == packed.sampleRange && decoded.colorDepth == packed.colorDepth &&
                        decoded.bitShift == packed.bitShift && decoded.dolbyFullRange == packed.dolbyFullRange);
                    Assert::IsFalse(packed.usesConverted);
                    for (int y = 0; y < 128; ++y)
                        for (int x = 0; x < 130; ++x)
                        {
                            AnalysisLumaSample a, b;
                            Assert::IsTrue(decoded.source.Sample(x, y, a) && packed.source.Sample(x, y, b));
                            if (a.luma != b.luma || a.chromaU != b.chromaU || a.chromaV != b.chromaV)
                                Assert::Fail((L"packed analysis differs at (" + std::to_wstring(x) + L", " + std::to_wstring(y) + L")").c_str());
                        }
                    VpvAnalysisFrameInput untrusted = packedInput;
                    untrusted.dolby.requiresBlackFrame = true;
                    Assert::IsFalse(VpvPrepareAnalysisFrame(untrusted).IsValid());
                    VpvAnalysisFrameInput badPlacement = packedInput;
                    badPlacement.dolbyTunnelPackedAlignment = 3;
                    Assert::IsFalse(VpvPrepareAnalysisFrame(badPlacement).IsValid());
                }
        }

        TEST_METHOD(AnalyzeFrameReadsOnlyThePacketPixels)
        {
            // 4K: everything after the DM packets (and the 4096-pixel alignment
            // probe) up to the last row is PAGE_NOACCESS. AnalyzeFrame locks,
            // keeps DM and handles CRC loss without touching it, so with the GPU
            // unpack the CPU never reads the picture. The last row stays
            // readable: the truncated-frame check (DV input fixes 2026-10-18)
            // reads it. Timing against FormatVideoFrame logged.
            for (const bool high8 : { true, false })
            {
                SenderPicture picture(high8, 3840, 2160);
                const auto packets = Packetize(DmBody(3072, true, 400)); // continuation packets
                Assert::IsTrue(packets.size() >= 2);
                picture.Embed(packets);
                const size_t bytes = picture.input.size();
                const size_t rowBytes = picture.state->BytesPerRow();
                const size_t readablePixels = (std::max)(packets.size() * 3072, size_t(4096));
                const size_t readableBytes = ((readablePixels + 3839) / 3840) * rowBytes;
                SYSTEM_INFO info{};
                GetSystemInfo(&info);
                const size_t page = info.dwPageSize;
                const size_t readablePages = (readableBytes + page - 1) / page * page;
                const size_t total = (bytes + page - 1) / page * page;
                const size_t lastRowPage = (bytes - rowBytes) / page * page;
                const size_t guardedBytes = lastRowPage - readablePages;
                struct ScopedVirtualAlloc
                {
                    BYTE* ptr = nullptr;
                    explicit ScopedVirtualAlloc(BYTE* p) : ptr(p) {}
                    ~ScopedVirtualAlloc() { Free(); }
                    void Free()
                    {
                        if (ptr)
                        {
                            VirtualFree(ptr, 0, MEM_RELEASE);
                            ptr = nullptr;
                        }
                    }
                    ScopedVirtualAlloc(const ScopedVirtualAlloc&) = delete;
                    ScopedVirtualAlloc& operator=(const ScopedVirtualAlloc&) = delete;
                } guardedAlloc(static_cast<BYTE*>(VirtualAlloc(nullptr, total, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)));
                BYTE* guarded = guardedAlloc.ptr;
                Assert::IsNotNull(guarded);
                std::memcpy(guarded, picture.input.data(), bytes);
                DWORD old = 0;
                Assert::IsTrue(VirtualProtect(guarded + readablePages, guardedBytes, PAGE_NOACCESS, &old) != 0);
                Formatter formatter;
                formatter.OnVideoState(picture.state);
                Formatter::FrameResult result = Formatter::FrameResult::REJECTED;
                bool ok = true;
                double analyzeMs = 1e30;
                for (uint64_t counter = 1; counter <= 8 && ok; ++counter)
                {
                    const VideoFrame frame(guarded, counter, 0, nullptr);
                    const auto t0 = std::chrono::steady_clock::now();
                    ok = AnalyzeWithinReadableBytes(formatter, frame, result);
                    analyzeMs = (std::min)(analyzeMs, std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count());
                    ok = ok && result == Formatter::FrameResult::PICTURE;
                }
                // CRC loss after lock (r210 bit 22 of pixel 17 in each copy of the
                // first packet: an RGB8 bit in either placement): the picture is
                // black. Here the SDR-exit check samples about 16K sparse pixels
                // of the picture (LooksLikeTunnel), so the guard is lifted.
                VirtualProtect(guarded + readablePages, guardedBytes, PAGE_READWRITE, &old);
                for (size_t copy = 0; copy < 3; ++copy)
                    guarded[(copy * 1024 + 17) * 4 + 1] ^= 0x40;
                const VideoFrame damaged(guarded, 9, 0, nullptr);
                const bool okDamaged = AnalyzeWithinReadableBytes(formatter, damaged, result);
                const bool damagedBlack = okDamaged && formatter.GetVpvDolbyVisionMetadata().requiresBlackFrame;
                guardedAlloc.Free();
                Assert::IsTrue(ok, L"AnalyzeFrame read beyond the DM packet pixels, or did not lock");
                Assert::IsTrue(okDamaged, L"AnalyzeFrame failed on CRC loss");
                Assert::IsTrue(damagedBlack, L"a picture without a CRC-valid header must be black");
                // The CPU unpack it replaces, for the report.
                Formatter cpu;
                cpu.OnVideoState(picture.state);
                std::vector<BYTE> output(cpu.GetOutFrameSize());
                double fullMs = 1e30;
                for (uint64_t counter = 1; counter <= 8; ++counter)
                {
                    const VideoFrame frame(picture.input.data(), counter, 0, nullptr);
                    const auto t0 = std::chrono::steady_clock::now();
                    Assert::IsTrue(cpu.FormatVideoFrame(frame, output.data()));
                    fullMs = (std::min)(fullMs, std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count());
                }
                Logger::WriteMessage(("DV tunnel 4K " + std::string(high8 ? "high8" : "low8") + ": FormatVideoFrame " +
                    std::to_string(fullMs) + " ms (threaded unpack), AnalyzeFrame alone " + std::to_string(analyzeMs) +
                    " ms (packets only)\n").c_str());
            }
        }

        // OQ1(a) DV reader move: Bill's CRGBDolbyVisionTunnelFormatter runs Bill's a591ad3b5 admission
        // (rejecting R10b/R10l directly), while VpvDvTunnelSession hosts VpvDolbyVisionTunnelFormatter
        // with DvTunnelMetadataExtension for both CPU FormatFrame and GPU AnalyzeFrame/UnpackPicture.
        TEST_METHOD(VpvDvTunnelSessionSeparatesVpvReaderFromBillFormatter)
        {
            // 1. Bill's restored formatter rejects R10b/R10l directly (without any toggle).
            for (const auto encoding : { VideoFrameEncoding::R10b, VideoFrameEncoding::R10l })
            {
                VideoStateComPtr state = new VideoState();
                state->valid = true;
                state->eotf = EOTF::SDR;
                state->displayMode = std::make_shared<DisplayMode>(130, 128, false, 24, 1);
                state->dolbyVisionTunnel = true;
                state->videoFrameEncoding = encoding;
                CRGBDolbyVisionTunnelFormatter bill;
                Assert::ExpectException<std::runtime_error>([&] { bill.OnVideoState(state); });
            }

            // 2. VpvDvTunnelSession handles FormatFrame, AnalyzeFrame, UnpackPicture, ApplySettings, Reset.
            SenderPicture picture(true, 130, 128, VideoFrameEncoding::R210);
            picture.SetFlat(64, 2048);
            picture.Embed(Packetize(DmBody(2500)));

            std::mutex mtx;
            VpvDvTunnelSession session;
            session.ApplySettings(true, mtx);

            std::vector<BYTE> formatted;
            VideoFrame frame(picture.input.data(), 1, 0, nullptr);
            const auto fmt = session.FormatFrame(mtx, picture.state, frame, formatted);
            Assert::IsTrue(fmt.contract.IsValid());
            Assert::IsTrue(fmt.dolby.valid && fmt.dolby.hasSceneMetadata);
            Assert::AreEqual(2500U, static_cast<unsigned>(fmt.dolby.sceneMaxPq));
            AssertExactSamples(picture, formatted);

            // Live fixes toggle + GPU analyze + CPU unpack fallback match bit-for-bit.
            session.ApplySettings(false, mtx);
            session.ApplySettings(true, mtx);
            VideoFrame frame2(picture.input.data(), 2, 0, nullptr);
            const auto analysed = session.AnalyzeFrame(mtx, picture.state, frame2);
            Assert::IsTrue(analysed.result == VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
            Assert::IsTrue(analysed.highAligned);
            Assert::AreEqual(2500U, static_cast<unsigned>(analysed.dolby.sceneMaxPq));

            std::vector<BYTE> unpacked;
            Assert::IsTrue(session.UnpackPicture(mtx, picture.input.data(), VideoFrameEncoding::R210,
                picture.state->BytesPerRow(), 130, 128, analysed.highAligned, unpacked));
            Assert::IsTrue(formatted == unpacked, L"UnpackPicture must match FormatFrame bit-for-bit");

            session.Reset(mtx);
            Assert::IsFalse(session.UnpackPicture(mtx, picture.input.data(), VideoFrameEncoding::R210,
                picture.state->BytesPerRow(), 130, 128, true, unpacked), L"Reset drops active formatter state");
        }

        TEST_METHOD(DvSenderReExportsBillCanonicalPrimitives)
        {
            // Exact function-pointer identity proves Bill's 18 unmodified tests in DolbyVisionTunnelFormatterTests.cpp
            // execute Bill's canonical ::DolbyVisionTestSender code rather than a shadowed VP-V copy.
            Assert::IsTrue(&Tests::DvSender::SenderCrc == &::DolbyVisionTestSender::SenderCrc,
                L"DvSender::SenderCrc must alias Bill's canonical SenderCrc");
            Assert::IsTrue(&Tests::DvSender::FinishPacket == &::DolbyVisionTestSender::FinishPacket,
                L"DvSender::FinishPacket must alias Bill's canonical FinishPacket");
            Assert::IsTrue(&Tests::DvSender::DmBody == &::DolbyVisionTestSender::DmBody,
                L"DvSender::DmBody must alias Bill's canonical DmBody");
            Assert::IsTrue(&Tests::DvSender::Packetize == &::DolbyVisionTestSender::Packetize,
                L"DvSender::Packetize must alias Bill's canonical Packetize");
            static_assert(std::is_base_of<::DolbyVisionTestSender::SenderPicture, Tests::DvSender::SenderPicture>::value,
                "DvSender::SenderPicture must derive from Bill's canonical SenderPicture");

            // Bit-exact R210 default output parity against Bill's canonical SenderPicture:
            ::DolbyVisionTestSender::SenderPicture billPic(true);
            Tests::DvSender::SenderPicture vpvPic(true);
            Assert::IsTrue(billPic.input == vpvPic.input,
                L"default R210 SenderPicture bytes must match Bill bit-for-bit");
        }
    };
}
