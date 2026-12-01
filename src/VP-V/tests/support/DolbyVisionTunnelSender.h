#pragma once
/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Origin attribution: Core tunnel sender primitives (Packet, SenderCrc, Put16, Put32,
 * FinishPacket, DmBody, Packetize, SenderPicture) originate from Bill's
 * src/VideoProcessor-Test/DolbyVisionTunnelTestSender.h (::DolbyVisionTestSender)
 * and are re-exported directly below so Bill's unmodified DolbyVisionTunnelFormatterTests.cpp
 * never binds to a shadowed VP-V copy. Only VP-V-additive extensions (L5/L6/L11 helpers,
 * Put32LittleEndian, R10b/R10l/range packing, FillSdrRamp, SetFlat) live here.
 */
// Include Bill's canonical sender header directly (guarded by #pragma once).
#include "../../../VideoProcessor-Test/DolbyVisionTunnelTestSender.h"
#include <cstdint>

namespace Tests
{
    namespace DvSender
    {
        using Microsoft::VisualStudio::CppUnitTestFramework::Assert;

        // Direct re-exports of Bill's canonical sender symbols (eliminates DvSender hijack of Bill's 18 tests):
        using ::DolbyVisionTestSender::Packet;
        using ::DolbyVisionTestSender::SenderCrc;
        using ::DolbyVisionTestSender::Put16;
        using ::DolbyVisionTestSender::Put32;
        using ::DolbyVisionTestSender::FinishPacket;
        using ::DolbyVisionTestSender::DmBody;
        using ::DolbyVisionTestSender::Packetize;

        // Content intent (2026-10-17): extension blocks after the existing ones,
        // written from libdovi's public field layout (dolby_vision/src/rpu/
        // extension/level5.rs, level6.rs, level11.rs), independently of the parser.
        inline void AppendExtension(std::vector<uint8_t>& dm, uint8_t level,
            const std::vector<uint8_t>& payload, uint32_t declaredLength = 0xFFFFFFFFU)
        {
            const size_t at = dm.size();
            dm.resize(at + 5 + payload.size(), 0);
            Put32(dm.data() + at, declaredLength == 0xFFFFFFFFU ?
                static_cast<uint32_t>(payload.size()) : declaredLength);
            dm[at + 4] = level;
            std::copy(payload.begin(), payload.end(), dm.begin() + at + 5);
            ++dm[70];
        }

        inline void Append16(std::vector<uint8_t>& bytes, uint16_t value)
        {
            bytes.push_back(static_cast<uint8_t>(value >> 8));
            bytes.push_back(static_cast<uint8_t>(value));
        }

        // L5 in the tunnel's 16-bit containers (8 bytes, like the tunnel's L1).
        inline std::vector<uint8_t> L5Payload(uint16_t left, uint16_t right,
            uint16_t top, uint16_t bottom)
        {
            std::vector<uint8_t> p;
            for (const uint16_t v : { left, right, top, bottom })
                Append16(p, v);
            return p;
        }

        // L5 as the RPU packs it: four 13-bit fields, MSB first, in 7 bytes.
        inline std::vector<uint8_t> L5PackedPayload(uint16_t left, uint16_t right,
            uint16_t top, uint16_t bottom)
        {
            uint64_t bits = 0;
            for (const uint16_t v : { left, right, top, bottom })
                bits = (bits << 13) | (v & 0x1FFFU);
            bits <<= 4; // 52 bits of fields + 4 zero bits = 56
            std::vector<uint8_t> p(7);
            for (int i = 6; i >= 0; --i, bits >>= 8)
                p[static_cast<size_t>(i)] = static_cast<uint8_t>(bits & 0xFFU);
            return p;
        }

        inline std::vector<uint8_t> L6Payload(uint16_t maxMastering, uint16_t minMastering,
            uint16_t maxCll, uint16_t maxFall)
        {
            std::vector<uint8_t> p;
            for (const uint16_t v : { maxMastering, minMastering, maxCll, maxFall })
                Append16(p, v);
            return p;
        }

        // L11: content_type, whitepoint | reference_mode_flag << 4, and the two
        // hint bytes (sharpness, NR, MPEG NR, FRC; brightness, colour; 2 bits each).
        inline std::vector<uint8_t> L11Payload(uint8_t contentType, uint8_t whitepoint,
            bool referenceMode, uint8_t hints2 = 0, uint8_t hints3 = 0)
        {
            return { contentType, static_cast<uint8_t>((whitepoint & 0x0FU) | (referenceMode ? 0x10U : 0U)),
                hints2, hints3 };
        }

        inline void Put32LittleEndian(uint8_t* bytes, uint32_t value)
        {
            for (unsigned byte = 0; byte < 4; ++byte)
                bytes[byte] = static_cast<uint8_t>(value >> (byte * 8));
        }

        // Inherits Bill's canonical ::DolbyVisionTestSender::SenderPicture so all Bill R210/ARGB/BGRA
        // tests execute Bill's exact base implementation, while adding VP-V R10b/R10l/rangeConverted/
        // SetFlat/FillSdrRamp extensions.
        struct SenderPicture : ::DolbyVisionTestSender::SenderPicture
        {
            VideoFrameEncoding encoding = VideoFrameEncoding::R210;
            unsigned padding = 0;         // R10 bottom two bits, must be ignored
            bool rangeConverted = false;  // card rescales 8-bit RGB to 64-940

            bool IsBillNative() const
            {
                return (encoding == VideoFrameEncoding::R210 ||
                    encoding == VideoFrameEncoding::ARGB_8BIT ||
                    encoding == VideoFrameEncoding::BGRA_8BIT) &&
                    padding == 0 && !rangeConverted;
            }

            SenderPicture(bool high, uint32_t width = 130, uint32_t height = 128,
                VideoFrameEncoding container = VideoFrameEncoding::R210,
                unsigned timeScale = 24000, unsigned frameDuration = 1001,
                bool interlaced = false, unsigned r10Padding = 0,
                bool convertRange = false)
                : ::DolbyVisionTestSender::SenderPicture(high, width, height,
                    (container == VideoFrameEncoding::R210 ||
                        container == VideoFrameEncoding::ARGB_8BIT ||
                        container == VideoFrameEncoding::BGRA_8BIT)
                    ? container : VideoFrameEncoding::R210)
                , encoding(container), padding(r10Padding), rangeConverted(convertRange)
            {
                if (!IsBillNative() || timeScale != 24000 || frameDuration != 1001 || interlaced)
                {
                    state->displayMode = std::make_shared<DisplayMode>(
                        width, height, interlaced, timeScale, frameDuration);
                    state->videoFrameEncoding = container;
                    input.assign(state->BytesPerFrame(), 0xAD);
                    for (size_t i = 0; i < intensity.size(); ++i)
                        Pack(i);
                }
            }

            void WriteRgb8(size_t pixel, unsigned r8, unsigned g8, unsigned b8)
            {
                const unsigned rgb8[] = { r8, g8, b8 };
                uint32_t field[3];
                for (size_t i = 0; i < 3; ++i)
                {
                    field[i] = rangeConverted ?
                        64U + (rgb8[i] * 876U + 127U) / 255U :
                        rgb8[i] * (high8 ? 4U : 1U);
                }
                const uint32_t r210 = (field[0] << 20) | (field[1] << 10) | field[2];
                const size_t width = state->displayMode->FrameWidth();
                uint8_t* at = input.data() + (pixel / width) * state->BytesPerRow() +
                    (pixel % width) * 4;
                if (encoding == VideoFrameEncoding::R210)
                    Put32(at, r210);
                else if (encoding == VideoFrameEncoding::R10b)
                    Put32(at, (r210 << 2) | (padding & 3U));
                else
                    Put32LittleEndian(at, (r210 << 2) | (padding & 3U));
            }

            void Pack(size_t pixel)
            {
                if (IsBillNative())
                {
                    ::DolbyVisionTestSender::SenderPicture::Pack(pixel);
                    return;
                }
                const unsigned y = intensity[pixel], c = chroma[pixel];
                WriteRgb8(pixel, c / 16, y / 16, (c % 16) * 16 + y % 16);
            }

            // Ordinary SDR RGB: a horizontal grey ramp (no tunnel structure).
            void FillSdrRamp()
            {
                const size_t width = state->displayMode->FrameWidth();
                for (size_t pixel = 0; pixel < intensity.size(); ++pixel)
                {
                    const unsigned v = static_cast<unsigned>(
                        (pixel % width) * 255 / (width - 1));
                    WriteRgb8(pixel, v, v, v);
                }
            }

            void SetFlat(uint16_t i, uint16_t c)
            {
                std::fill(intensity.begin(), intensity.end(), i);
                std::fill(chroma.begin(), chroma.end(), c);
                for (size_t pixel = 0; pixel < intensity.size(); ++pixel)
                    Pack(pixel);
            }

            void Embed(const std::vector<Packet>& packets)
            {
                if (IsBillNative())
                {
                    ::DolbyVisionTestSender::SenderPicture::Embed(packets);
                    return;
                }
                Assert::IsTrue(packets.size() * 3072 <= intensity.size());
                for (size_t p = 0; p < packets.size(); ++p)
                {
                    for (size_t copy = 0; copy < 3; ++copy)
                    {
                        for (size_t bit = 0; bit < 1024; ++bit)
                        {
                            const size_t pixel = p * 3072 + copy * 1024 + bit;
                            const unsigned metadataBit =
                                (packets[p][bit / 8] >> (7 - bit % 8)) & 1U;
                            unsigned parity = 0;
                            for (unsigned b = 0; b < 12; ++b)
                            {
                                parity ^= (intensity[pixel] >> b) & 1U;
                                if (b != 0)
                                    parity ^= (chroma[pixel] >> b) & 1U;
                            }
                            chroma[pixel] = static_cast<uint16_t>(
                                (chroma[pixel] / 2) * 2 + (metadataBit ^ parity));
                            Pack(pixel);
                        }
                    }
                }
            }

            void CorruptCopy(size_t packet, size_t copy, size_t bit = 17)
            {
                if (IsBillNative() && bit == 17)
                {
                    ::DolbyVisionTestSender::SenderPicture::CorruptCopy(packet, copy);
                    return;
                }
                const size_t pixel = packet * 3072 + copy * 1024 + bit;
                chroma[pixel] ^= 1;
                Pack(pixel);
            }

            void CorruptAllCopies(size_t packet = 0)
            {
                if (IsBillNative())
                {
                    ::DolbyVisionTestSender::SenderPicture::CorruptAllCopies(packet);
                    return;
                }
                for (size_t copy = 0; copy < 3; ++copy)
                    CorruptCopy(packet, copy);
            }
        };
    }
}
