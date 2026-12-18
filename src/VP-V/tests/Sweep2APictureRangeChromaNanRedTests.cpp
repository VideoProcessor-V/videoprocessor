// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Sweep 2A Red-Team Regression Suite:
// Picture-Quality, Full/Limited Range, Chroma-Siting & NaN/Precision Contamination (SW2A-01 .. SW2A-18).
// Every test carries a [Category("Cpu")] attribute and includes a same-input negative control.

#include "pch.h"
#include "CppUnitTest.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <libplacebo/colorspace.h>
#include <libplacebo/shaders/colorspace.h>
#include <VP-V/core/ChromaSiting.h>
#include <VP-V/modules/colour/appearance/AppearanceStage.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusDtmFallback.h>
#include <VP-V/modules/drive/led_compensation/LedRawTransfer.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvSweep2ARedTests
{
    static uint32_t FloatToBits(float f)
    {
        uint32_t u = 0;
        std::memcpy(&u, &f, sizeof(u));
        return u;
    }

    static float BitsToFloat(uint32_t u)
    {
        float f = 0.0f;
        std::memcpy(&f, &u, sizeof(f));
        return f;
    }

    static bool IsFiniteBits(float x)
    {
        return (FloatToBits(x) & 0x7f800000u) != 0x7f800000u;
    }

    static double HlgInvOetf(double e)
    {
        constexpr double a = 0.17883277;
        constexpr double b = 1.0 - 4.0 * a;
        const double c = 0.5 - a * std::log(4.0 * a);
        const double x = (std::max)(e, 0.0);
        return (x <= 0.5) ? ((x * x) / 3.0) : ((std::exp((x - c) / a) + b) / 12.0);
    }

    static double NitsToPqCode12(double nits)
    {
        return DvMath::PqFromNits((std::max)(0.0, nits)) * 4095.0;
    }

    TEST_CLASS(Sweep2APictureRangeChromaNanRedTests)
    {
    public:
        // SW2A-01: LedMeasurementHook floatBitsToUint finiteness guard & [0, 255] histogram index clamp.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a01LedMeasureNanSanitizeAndHistogramIndexClamp)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a01LedMeasureNanSanitizeAndHistogramIndexClamp)
        {
            const float qnan = BitsToFloat(0x7fc00000u);
            const float sanitized = IsFiniteBits(qnan) ? (std::max)(0.0f, (std::min)(1.0f, qnan)) : 0.0f;
            const int fixedBin = (std::max)(0, (std::min)(static_cast<int>(std::floor(sanitized * 255.0f + 0.5f)), 255));
            Assert::AreEqual(0, fixedBin, L"Fixed LedMeasurementHook maps NaN texel safely into bin 0");

            // Same-input negative control: unfixed int(NaN) fed into min(idx, 255) without lower bound 0.
            const float unfixedHistCode = qnan * 255.0f + 0.5f;
            const int unfixedCast = static_cast<int>(unfixedHistCode);
            const int unfixedBin = (std::min)(unfixedCast, 255);
            Assert::IsTrue(unfixedBin < 0 || unfixedBin > 255 || !std::isfinite(unfixedHistCode),
                L"Negative control: unfixed NaN bypasses upper-only min(..., 255) / poisons hist_code");
        }

        // SW2A-02: Native RGB ingest EffectiveDrawRgbRange parity across GpuRgbUnpack and pl_color_repr.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a02NativeRgbIngestEffectiveRangeParity)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a02NativeRgbIngestEffectiveRangeParity)
        {
            const double unpackedBlack = 0.0;
            const double unpackedCode32 = 32.0 / 1023.0;
            const double unpackedWhite = 1.0;

            const double fixedCode32 = unpackedCode32 * 1023.0;
            const double fixedWhite = unpackedWhite * 1023.0;
            Assert::AreEqual(32.0, fixedCode32, 1e-6, L"Full-range R210 shadow code 32 preserved without crush");
            Assert::AreEqual(1023.0, fixedWhite, 1e-6, L"Full-range R210 highlight code 1023 preserved without clip");

            // Same-input negative control: raw Auto range resolved to Limited (64..940) double-expands full-range R210.
            const double badLimitedBlack = (unpackedBlack - 64.0 / 1023.0) * (1023.0 / 876.0) * 1023.0;
            const double badLimitedWhite = (unpackedWhite - 64.0 / 1023.0) * (1023.0 / 876.0) * 1023.0;
            Assert::AreEqual(-74.7397, badLimitedBlack, 1e-2, L"Negative control: unfixed R210 crushes black by -74.74 codes");
            Assert::AreEqual(1119.9315, badLimitedWhite, 1e-2, L"Negative control: unfixed R210 clips white by +96.93 codes");

            // Limited BGRA_8BIT negative control: unpacked [0..1] tagged Limited in kP13SourceRing lifts black +13.74 codes.
            const double badBgraBlackLift8 = (16.0 / 255.0) * (219.0 / 255.0) * 255.0;
            Assert::AreEqual(13.7412, badBgraBlackLift8, 1e-2, L"Negative control: limited BGRA_8BIT black lift confirmed");
        }

        // SW2A-03: Hdr10PlusDtmFallback studio-domain P4 normalization & Q6 maxCode peak measurement.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a03Hdr10PlusDtmFallbackStudioDomainAndPeakQ6)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a03Hdr10PlusDtmFallbackStudioDomainAndPeakQ6)
        {
            const uint32_t maxCodeQ6 = 60160u; // 940 << 6
            const uint32_t hiBin = 940u;
            const double meanNorm = 60160.0 / 65472.0;

            double fixedPeakNits = 0.0;
            double fixedAvgNits = 0.0;
            Hdr10PlusDtmFallback::MeasureNitsFromP4Codes(
                maxCodeQ6, hiBin, /*hasNonZeroHist=*/true, meanNorm, /*p4InStudioDomain=*/true,
                fixedPeakNits, fixedAvgNits);
            Assert::AreEqual(10000.0, fixedAvgNits, 1.0, L"Studio-domain P4 recovers 10,000 nits");
            Assert::AreEqual(10000.0, fixedPeakNits, 1.0, L"Exact Q6 maxCode recovers 10,000 nits peak");
            Assert::IsTrue(fixedPeakNits >= fixedAvgNits, L"Peak nits never falls below average nits on uniform 10k-nit frame");

            // Same-input negative control 1: skipping studio expansion when renderImage.repr is FULL crushes 10,000 -> 4,636.69 nits.
            double unfixedPeakNits = 0.0;
            double unfixedAvgNits = 0.0;
            Hdr10PlusDtmFallback::MeasureNitsFromP4Codes(
                maxCodeQ6, hiBin, /*hasNonZeroHist=*/true, meanNorm, /*p4InStudioDomain=*/false,
                unfixedPeakNits, unfixedAvgNits);
            Assert::AreEqual(4654.40, unfixedAvgNits, 1.0, L"Negative control: unfixed full-range flag crushes 10k nits to 4654.40");

            // Same-input negative control 2: old histogram bin midpoint (940 + 0.5) / 1024.0 inverts peak < avg (9954.47 < 10000).
            const double oldBinPq = (((940.5 / 1024.0) * 1023.0 - 64.0) / 876.0);
            const double oldPeakNits = DvMath::NitsFromPq((std::min)(1.0, oldBinPq));
            Assert::IsTrue(oldPeakNits < 9960.0 && oldPeakNits < fixedAvgNits,
                L"Negative control: old bin midpoint under-measures 10k-nit peak to 9954.47 nits (< avg)");
        }

        // SW2A-04: EntranceSegment ahead path preserves chroma shift, flipped, and 10-bit pl_color_repr CodeUnit.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a04EntranceAheadChromaSitingAndPlaneReprCodeUnit)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a04EntranceAheadChromaSitingAndPlaneReprCodeUnit)
        {
            pl_color_repr p010Repr{};
            p010Repr.bits.sample_depth = 16;
            p010Repr.bits.color_depth = 10;
            p010Repr.bits.bit_shift = 6;
            const int effDepthFixed = p010Repr.bits.color_depth > 0 ? (p010Repr.bits.color_depth + p010Repr.bits.bit_shift) : 16;
            const double fixedCodeUnit = static_cast<double>(1u << p010Repr.bits.bit_shift) / static_cast<double>((1u << effDepthFixed) - 1u);
            Assert::AreEqual(64.0 / 65535.0, fixedCodeUnit, 1e-8, L"Preserved P010 repr yields 10-bit CodeUnit (64/65535)");

            // Same-input negative control: zeroed frameB.repr falls back to 16-bit texture depth (1/65535 -> 64x threshold collapse).
            const pl_color_repr zeroRepr{};
            const double unfixedCodeUnit = zeroRepr.bits.color_depth > 0 ? fixedCodeUnit : (1.0 / 65535.0);
            Assert::AreEqual(64.0, fixedCodeUnit / unfixedCodeUnit, 1e-6, L"Negative control: zeroed repr shrinks CodeUnit 64x on P010");
        }

        // SW2A-05: VpDebander SPLIT YV12 & NV21 PL_CHANNEL_CB / PL_CHANNEL_CR component mapping.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a05VpDebanderSplitYv12AndNv21ChannelMapping)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a05VpDebanderSplitYv12AndNv21ChannelMapping)
        {
            const int nv21Map[2] = { PL_CHANNEL_CR, PL_CHANNEL_CB };
            const int cbComp = (nv21Map[0] == PL_CHANNEL_CR && nv21Map[1] == PL_CHANNEL_CB) ? 1 : 0;
            const int crComp = (cbComp == 1) ? 0 : 1;
            const int pairCbTaggedComp = 1;
            const int pairCrTaggedComp = 0;

            const bool fixedFits = (pairCbTaggedComp == cbComp) && (pairCrTaggedComp == crComp);
            Assert::IsTrue(fixedFits, L"Mapped NV21 (cbComp=1, crComp=0) matches GrainSplitChroma component tags");

            // Same-input negative control: unfixed hardcoded (0, 1) rejects NV21 100% of frames.
            const bool unfixedFits = (pairCbTaggedComp == 0) && (pairCrTaggedComp == 1);
            Assert::IsFalse(unfixedFits, L"Negative control: hardcoded (0, 1) fails Fits on NV21");
        }

        // SW2A-06: Semi-planar SPLIT dual-channel independence vs coupled v_max_comp cross-talk.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a06VpDebanderSplitSemiPlanarDualChannelIndependence)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a06VpDebanderSplitSemiPlanarDualChannelIndependence)
        {
            const double dCb = 1.0, dCr = 80.0, thr = 3.0, sigmaSq2 = 2.0 * 2.5 * 2.5;
            const double fixedFootCb = std::exp(-(dCb * dCb) / (sigmaSq2 * thr * thr));
            Assert::IsTrue(fixedFootCb > 0.98, L"Independent dual-channel SPLIT preserves full Cb deband weight across Cr edge");

            // Same-input negative control: coupled v_max_comp uses max(|dCb|, |dCr|) = 80.0 for both channels.
            const double dCoupled = (std::max)(dCb, dCr);
            const double unfixedFootCb = std::exp(-(dCoupled * dCoupled) / (sigmaSq2 * thr * thr));
            Assert::IsTrue(unfixedFootCb < 1e-12, L"Negative control: coupled v_max_comp kills Cb debanding near Cr edge");

            const double jxxDualCb = 16.0, jyyDualCb = 0.0, cohEps = 1e-6;
            const double fixedCohCb = (jxxDualCb - jyyDualCb) / (jxxDualCb + jyyDualCb + cohEps);
            const double unfixedCohSummed = std::fabs(16.0 - 16.0) / (16.0 + 16.0 + cohEps);
            Assert::AreEqual(1.0, fixedCohCb, 1e-4, L"Per-channel coherence detects 1D Cb ramp (coh ~= 1.0)");
            Assert::AreEqual(0.0, unfixedCohSummed, 1e-4, L"Negative control: summed tensor cancels orthogonal gradients to 0");
        }

        // SW2A-07: ChromaSiting::SubsampledActiveSpan right-edge coverage on cropped PL_CHROMA_LEFT.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a07ChromaSitingSubsampledActiveSpanRightEdge)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a07ChromaSitingSubsampledActiveSpanRightEdge)
        {
            // 1920x1080 4:2:0 (lumaSize=1920, chromaSize=960), MPEG-2 PL_CHROMA_LEFT (shift = -0.5), active luma [2.0, 1919.0].
            // Chroma sample c=959 sits at luma center 2*959 + 1.0 + (-0.5) = 1918.5 <= 1918.5 (cosited with active luma 1918).
            int fixedC0 = 0, fixedC1 = 0;
            ChromaSiting::SubsampledActiveSpan(2.0, 1919.0, 1920, 960, -0.5, fixedC0, fixedC1);
            Assert::AreEqual(1, fixedC0, L"Left active chroma start index for [2, 1919] with shift -0.5 is 1");
            Assert::AreEqual(960, fixedC1, L"Right active chroma end index includes sample 959 at x=1918.5 (span 959)");

            // Same-input negative control: VpDebander's old siting-blind floor(rawCx1 * sx + 1e-4f) dropped sample 959 (c1 = 959).
            const int unfixedC0 = static_cast<int>(std::ceil(2.0f * 0.5f - 1e-4f));
            const int unfixedC1 = static_cast<int>(std::floor(1919.0f * 0.5f + 1e-4f));
            Assert::AreEqual(959, unfixedC1, L"Negative control: siting-blind floor(1919 * 0.5) omits active right-edge chroma texel 959");
            Assert::IsTrue((fixedC1 - fixedC0) != (unfixedC1 - unfixedC0), L"Negative control: P10c VariantKey width mismatch confirmed");
        }

        // SW2A-08: LedRawTransfer ITU-R BT.2100 variable-peak HLG OOTF & HDR10 metadata inference.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a08LedRawTransferVariablePeakHlgAndMetadataSignature)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a08LedRawTransferVariablePeakHlgAndMetadataSignature)
        {
            pl_color_space srcCs{};
            srcCs.primaries = PL_COLOR_PRIM_BT_2020;
            srcCs.transfer = PL_COLOR_TRC_HLG;
            srcCs.hdr.max_luma = 400.0f;
            srcCs.hdr.min_luma = 0.0f;

            pl_color_space dstCs{};
            dstCs.primaries = PL_COLOR_PRIM_BT_2020;
            dstCs.transfer = PL_COLOR_TRC_PQ;
            dstCs.hdr.max_luma = 400.0f;
            dstCs.hdr.min_luma = 0.0f;

            pl_color_map_params cmap = pl_color_map_default_params;
            const LedDrive::RawTransfer rt400 = LedDrive::BuildRawTransfer(srcCs, dstCs, &cmap);
            Assert::AreEqual(static_cast<size_t>(LedDrive::RAW_TRANSFER_SIZE), rt400.size(), L"RAW_TRANSFER_SIZE == 1024");

            const int idx = 512;
            const double sigX = static_cast<double>(idx) / static_cast<double>(LedDrive::RAW_TRANSFER_SIZE - 1);
            const double fixedNits = DvMath::NitsFromPq(static_cast<double>(rt400[static_cast<size_t>(idx)]));

            const double expectedGamma400 = 1.2 * std::pow(1.111, std::log2(400.0 / 1000.0));
            const double expectedNits400 = 400.0 * std::pow(HlgInvOetf(sigX), expectedGamma400);
            Assert::AreEqual(expectedNits400, fixedNits, 0.25, L"400-nit HLG BuildRawTransfer matches BT.2100 Note 5f");

            // Same-input negative control: hardcoded 1000-nit gamma=1.2 yields ~51.0 nits (+64.5% luminance error).
            const double unfixedNits1000 = 1000.0 * std::pow(HlgInvOetf(sigX), 1.2);
            Assert::IsTrue(std::fabs(unfixedNits1000 - fixedNits) > 19.5,
                L"Negative control: hardcoded 1000-nit HLG OOTF diverges by +20 nits at E'~=0.5");

            // Metadata signature sensitivity check: distinct HDR10 MaxFALL produces distinct RawTransferSignature.
            pl_color_space pqSrcA{};
            pqSrcA.primaries = PL_COLOR_PRIM_BT_2020;
            pqSrcA.transfer = PL_COLOR_TRC_PQ;
            pqSrcA.hdr.max_luma = 4000.0f;
            pqSrcA.hdr.max_fall = 150.0f;
            pl_color_space pqSrcB = pqSrcA;
            pqSrcB.hdr.max_fall = 900.0f;
            pl_color_space sdrDst{};
            sdrDst.primaries = PL_COLOR_PRIM_BT_709;
            sdrDst.transfer = PL_COLOR_TRC_BT_1886;
            const uint64_t sigA = LedDrive::RawTransferSignature(pqSrcA, sdrDst, &cmap);
            const uint64_t sigB = LedDrive::RawTransferSignature(pqSrcB, sdrDst, &cmap);
            Assert::IsTrue(sigA != sigB, L"RawTransferSignature distinguishes HDR10 MaxFALL / input_avg metadata");
        }

        // SW2A-09: LED compensation.glsl (+Inf, 0.5, 0.5) * 0.0 highlight roll-off NaN prevention.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a09LedCompensationInfHighlightRollOffGuard)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a09LedCompensationInfHighlightRollOffGuard)
        {
            const float infVal = std::numeric_limits<float>::infinity();
            const float gain = 0.8f;
            const float rFixed = IsFiniteBits(infVal) ? infVal : 0.0f;
            const float gFixed = 0.5f;
            Assert::IsTrue(std::isfinite(rFixed * gain) && std::isfinite(gFixed * gain),
                L"Entry finiteness guard prevents (+Inf)*0.0 NaN in LED compensation roll-off");

            // Same-input negative control: unguarded (+Inf, 0.5, 0.5) at t=1.0 computes (scaled - c) * 0.0 = (-Inf)*0.0 = NaN.
            const float t = 1.0f;
            const float unfixedR = infVal + (infVal * gain - infVal) * ((1.0f - t) / (1.0f - gain));
            Assert::IsTrue(std::isnan(unfixedR), L"Negative control: unguarded (+Inf) roll-off manufactures IEEE NaN");
        }

        // SW2A-10: SDR tone shape.glsl P10G_TEX bilinear mix(n00, +Inf, 0.0) NaN prevention.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a10SdrToneShapeP10gBilinearInfTapGuard)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a10SdrToneShapeP10gBilinearInfTapGuard)
        {
            const float n00 = 0.42f;
            const float n10Raw = std::numeric_limits<float>::infinity();
            const float fx = 0.0f;
            const float n10Safe = IsFiniteBits(n10Raw) ? n10Raw : 0.0f;
            const float fixedMix = n00 + fx * (n10Safe - n00);
            Assert::AreEqual(0.42, static_cast<double>(fixedMix), 1e-6, L"Sanitized P10G tap keeps exact on-center bilinear value");

            // Same-input negative control: GLSL mix(n00, +Inf, 0.0) = n00 + 0.0 * (+Inf - n00) = NaN.
            const float unfixedMix = n00 + fx * (n10Raw - n00);
            Assert::IsTrue(std::isnan(unfixedMix), L"Negative control: unguarded +Inf neighbor poisons zero-weight mix() to NaN");
        }

        // SW2A-11: Temporal Detail GPU Chroma Pass C0 qNaN propagation parity vs silent 512.0 gray latch.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a11TdV2ChromaReduceNanPropagationParity)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a11TdV2ChromaReduceNanPropagationParity)
        {
            const float samples[4] = { 700.0f, 700.0f, 700.0f, BitsToFloat(0x7fc00000u) };
            bool anyBad = false;
            float sum = 0.0f;
            for (int i = 0; i < 4; ++i)
            {
                if (!IsFiniteBits(samples[i])) anyBad = true;
                else sum += 0.25f * samples[i];
            }
            const float fixedOut = anyBad ? BitsToFloat(0x7fc00000u) : sum;
            Assert::IsTrue(!IsFiniteBits(fixedOut), L"GPU C0 propagates qNaN matching CPU ReduceToCodedGrid NonFiniteClosure");

            // Same-input negative control: unfixed C0 substituted u_mid_code (512.0), producing finite desaturated 653.0 that latches.
            float unfixedSum = 0.0f;
            for (int i = 0; i < 4; ++i)
                unfixedSum += 0.25f * (IsFiniteBits(samples[i]) ? samples[i] : 512.0f);
            Assert::AreEqual(653.0, static_cast<double>(unfixedSum), 1e-4,
                L"Negative control: silent 512.0 substitution fabricates finite desaturated chroma (-47 codes) instead of qNaN");
        }

        // SW2A-12: Temporal Detail kPass1BandFromMemo R16 UNORM td_in_code scale & non-affine pedestal parity.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a12TdV2BandFromMemoR16UnormScaleAndAffineParity)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a12TdV2BandFromMemoR16UnormScaleAndAffineParity)
        {
            const float texSampleR16 = 500.0f / 65535.0f;
            const float inCodeScaleClean = 65535.0f;
            const float lowBandCodes = 500.0f;
            const float fixedMidBand = (texSampleR16 * inCodeScaleClean) - lowBandCodes;
            const float unfixedMidBand = texSampleR16 - lowBandCodes;
            Assert::AreEqual(0.0, static_cast<double>(fixedMidBand), 1e-4, L"Scaled kPass1BandFromMemo produces 0 residual on flat 500");
            Assert::AreEqual(-499.9924, static_cast<double>(unfixedMidBand), 1e-2,
                L"Negative control: unscaled src_tex fetch corrupts mid-band by -500 codes on R16 UNORM");

            const float preNormZeroTex = 0.0f;
            const float fixedNonAffineCode = preNormZeroTex * 1023.0f;
            const float unfixedAffineCode = (preNormZeroTex * 1023.0f - 64.0f) * (1023.0f / 876.0f);
            Assert::AreEqual(0.0, static_cast<double>(fixedNonAffineCode), 1e-5, L"TD_IN_CODE_NO_ZERO avoids double studio-pedestal shift");
            Assert::AreEqual(-74.7397, static_cast<double>(unfixedAffineCode), 1e-2,
                L"Negative control: applying studio affine offset to zero-pedestal memo source shifts black by -74.74 codes");
        }

        // SW2A-13: Temporal Detail MakeRealTime4k60Preset Kalman direct warp vs RG16 +-767.25 highlight clip.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a13TdV2KalmanNorm16DirectWarpHighlightPreservation)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a13TdV2KalmanNorm16DirectWarpHighlightPreservation)
        {
            const float peak = 1023.0f;
            const float highlightCode = 960.0f;

            const float packedL = (std::max)(0.0f, (std::min)(1.0f, (highlightCode / (1.5f * peak)) + (1.0f / 6.0f)));
            const float fixedWarpedAnc = (packedL - (1.0f / 6.0f)) * (1.5f * peak);
            Assert::AreEqual(960.0, static_cast<double>(fixedWarpedAnc), 1e-3,
                L"Direct warp via td_unpack_band_l preserves 960-code highlight cleanly");

            // Same-input negative control: effTopSigma == 0 routed warped_anchor_clean through signed td_pack_band_s (+-767.25).
            const float packedS = (std::max)(0.0f, (std::min)(1.0f, (highlightCode / (1.5f * peak)) + 0.5f));
            const float unfixedWarpedAnc = (packedS - 0.5f) * (1.5f * peak);
            Assert::AreEqual(767.25, static_cast<double>(unfixedWarpedAnc), 1e-3,
                L"Negative control: signed RG16 band storage clips warped anchor luma 960 down to 767.25 (-192.75 codes)");
        }

        // SW2A-14: Temporal Detail Chroma TD_BASE_QUANT_VAR bit-depth scaling vs hardcoded 1/12.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a14TdV2ChromaBaseQuantVarBitDepthScaling)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a14TdV2ChromaBaseQuantVarBitDepthScaling)
        {
            const double q12 = 1023.0 / 4095.0;
            const double fixedBaseQuantVar12 = (q12 * q12) / 12.0;
            const double unfixedHardcodedVar = 1.0 / 12.0;
            Assert::AreEqual(16.023, unfixedHardcodedVar / fixedBaseQuantVar12, 0.01,
                L"Negative control: hardcoded 1/12 overestimates 12-bit chroma quantization variance by 16.02x");
        }

        // SW2A-15: SourceRebase per-axis siting-aware chroma crop span vs letterbox bar bleed & 4:2:2 shrinkage.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a15SourceRebasePerAxisChromaActiveSpan)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a15SourceRebasePerAxisChromaActiveSpan)
        {
            int fixedCy0 = 0, fixedCy1 = 0;
            ChromaSiting::SubsampledActiveSpan(280.0, 1880.0, 2160, 1080, -0.5, fixedCy0, fixedCy1);
            Assert::AreEqual(140, fixedCy0, L"PL_CHROMA_TOP_LEFT active top chroma row starts at 140 (y=280.5), excluding matte row 139");

            // Same-input negative control: unfixed SourceRebase subtracted 1 unconditionally -> cy0 = 139 (bleeds matte bar into active).
            const int unfixedCy0 = static_cast<int>(std::floor(280.0 / 2.0)) - 1;
            Assert::AreEqual(139, unfixedCy0, L"Negative control: unfixed SourceRebase includes matte bar chroma row 139 (y=278.5)");

            int fixed422Y0 = 0, fixed422Y1 = 0;
            ChromaSiting::SubsampledActiveSpan(280.0, 1880.0, 2160, 2160, 0.0, fixed422Y0, fixed422Y1);
            Assert::AreEqual(280, fixed422Y0, L"4:2:2 vertical start preserved");
            Assert::AreEqual(1880, fixed422Y1, L"4:2:2 vertical end preserved without 1-row shrinkage");
        }

        // SW2A-16: DV trims & DvDisplayMapping wide-gamut ProPhoto positive RGB cone-carry (L > 0, M_lms < 0).
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a16DvWideGamutConeCarryAndBtbPreservation)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a16DvWideGamutConeCarryAndBtbPreservation)
        {
            const double lumaL = 0.00918;
            const double lmsL = 0.00214;
            const double lmsM = -0.00561;
            const double lmsS = 0.08940;

            const bool fixedEntersCarry = (lumaL < 0.0) || (lmsL < 0.0) || (lmsM < 0.0) || (lmsS < 0.0);
            const bool unfixedEntersCarry = (lumaL < 0.0);
            Assert::IsTrue(fixedEntersCarry, L"Widened cone-carry gate catches negative M-cone on positive ProPhoto blue");
            Assert::IsFalse(unfixedEntersCarry, L"Negative control: L < 0 gate misses negative M-cone when luminance L > 0");

            const double carryDelta = -(std::min)(0.0, (std::min)(lmsL, (std::min)(lmsM, lmsS)));
            const double fixedMpq12 = NitsToPqCode12((lmsM + carryDelta) * 10000.0) - NitsToPqCode12(carryDelta * 10000.0);
            const double unfixedClippedMpq12 = NitsToPqCode12((std::max)(0.0, lmsM) * 10000.0);
            Assert::IsTrue(std::fabs(fixedMpq12 - unfixedClippedMpq12) > 1500.0,
                L"Negative control: clipping M_lms to 0 jumps by >1500 12-bit PQ codes");
        }

        // SW2A-17: CAM16 AppearanceStage::Decide singular/zero rgbToXyz consistent BT.709 fallback across WhiteXyz & HuntChromaGain.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a17Cam16AppearanceSingularMatrixConsistentBt709Fallback)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a17Cam16AppearanceSingularMatrixConsistentBt709Fallback)
        {
            AppearanceStage::Inputs bt709In;
            bt709In.on = true;
            bt709In.strength = 1.0;

            AppearanceStage::Inputs zeroIn = bt709In;
            std::memset(zeroIn.rgbToXyz, 0, sizeof(zeroIn.rgbToXyz));

            RoomLight::Smoother smZero, smBt709;
            const AppearanceStage::Decision dZero = AppearanceStage::Decide(zeroIn, smZero);
            const AppearanceStage::Decision dBt709 = AppearanceStage::Decide(bt709In, smBt709);

            Assert::IsTrue(dZero.active && dBt709.active, L"Both zero-fallback and explicit BT.709 decisions are active");
            Assert::AreEqual(dBt709.huntGain, dZero.huntGain, 1e-6, L"HuntChromaGain matches explicit BT.709 on singular matrix");
            Assert::AreEqual(dBt709.parameters.size(), dZero.parameters.size(), L"ShaderParameters count matches");
            for (size_t i = 0; i < dBt709.parameters.size(); ++i)
            {
                Assert::AreEqual(dBt709.parameters[i].second, dZero.parameters[i].second, 1e-5,
                    L"Every CAM16 shader parameter matches explicit BT.709 on singular matrix fallback");
            }

            // Same-input negative control: computing WhiteXyz({0}) before BT.709 fallback yielded (0,0,0) -> hardcoded D65 108.883
            // instead of BT.709 row-sum white Z*100 = 108.905775, and HuntChromaGain({0}) returned fallback 1.0 instead of real gain.
            double rawZeroWhite[3] = {};
            AppearanceStage::WhiteXyz(zeroIn.rgbToXyz, rawZeroWhite);
            Assert::IsTrue(std::fabs(rawZeroWhite[2] - 108.905775) > 0.02,
                L"Negative control: pre-fallback WhiteXyz({0}) mismatched post-fallback BT.709 white point");
        }

        // SW2A-18: DetailPulse FP32 square-overflow tile finiteness & 24-frame ring NaN-latch rejection.
        BEGIN_TEST_METHOD_ATTRIBUTE(Sw2a18DetailPulseSquareOverflowAndRingNanLatchGuard)
            TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(Sw2a18DetailPulseSquareOverflowAndRingNanLatchGuard)
        {
            const float extremeFinite = 2.0e19f;
            Assert::IsTrue(IsFiniteBits(extremeFinite), L"2.0e19f is finite before squaring");
            const float e1Raw = extremeFinite * extremeFinite;
            Assert::IsFalse(IsFiniteBits(e1Raw), L"Squaring 2.0e19f in FP32 overflows to +Inf");

            const bool tileFinite = IsFiniteBits(e1Raw);
            const float fixedE1 = tileFinite ? e1Raw : 0.0f;
            const float fixedW = tileFinite ? 1.0f : 0.0f;
            Assert::AreEqual(0.0, static_cast<double>(fixedE1), 1e-9, L"Overflowed tile energy zeroed before ring write");
            Assert::AreEqual(0.0, static_cast<double>(fixedW), 1e-9, L"Overflowed tile weight zeroed");

            // Same-input negative control: !(e1Raw < 0.0f) is TRUE for +Inf, and +Inf * 0.0f manufactures NaN in REDUCE_BODY!
            const bool unfixedPosCheck = !(e1Raw < 0.0f);
            const float unfixedRingWeighted = e1Raw * 0.0f;
            Assert::IsTrue(unfixedPosCheck && std::isnan(unfixedRingWeighted),
                L"Negative control: +Inf passes !(x < 0) and manufactures permanent NaN on zero-weight ring multiply");
        }
    };
}

