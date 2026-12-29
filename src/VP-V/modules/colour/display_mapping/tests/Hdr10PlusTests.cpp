// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave A T-A6 Independent Red-Team adversarial CPU tests for SMPTE ST 2094-40 (HDR10+):
//   1. T35BitstreamParserDecodesValidSpecVectorAndRejectsMalformed
//   2. FileSideDataBridgeMatchesMappingPolicyPlHdrMetadata
//   3. St209440BezierCurveMonotonicAndTargetAdaptive
//   4. DtmFallbackFastAttackSlowReleaseAndCutSnap
//   5. DvTunnelUnchangedAndOriginalBitIdentical
//
// Pure CPU only (no GPU device, no GPU headers). Every contract invariant pairs an
// independent spec-derived reference with a same-input negative control (Rule 3).

#include "pch.h"
#include "CppUnitTest.h"

#pragma warning(push)
#pragma warning(disable: 4244)
#include <libplacebo/colorspace.h>
#include <libplacebo/tone_mapping.h>
#include <libplacebo/shaders/colorspace.h>
#pragma warning(pop)

#include <VP-V/third_party/lavfilters/IMediaSideData.h>
#include <VP-V/core/lib/DisplayProfile.h>
#include <VP-V/core/lib/Hdr10PlusMetadata.h>
#include <VP-V/core/lib/MappingPolicy.h>
#include <VP-V/core/lib/SceneDescriptor.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusCurve.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusDtmFallback.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusParser.h>
#include <VP-V/modules/input/capture/filesource/FileSideData.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace
	{
		// Independent MSB-first bitstream writer implementing the SMPTE ST 2094-40 Annex A
		// / ITU-T T.35 bit grammar from scratch (zero shared code with Hdr10PlusParser).
		class T35BitWriter
		{
		public:
			void WriteBits(uint32_t value, uint32_t bitCount)
			{
				for (uint32_t i = 0; i < bitCount; ++i)
				{
					const uint32_t shift = bitCount - 1u - i;
					const uint8_t bit = static_cast<uint8_t>((value >> shift) & 1u);
					if ((m_bitPos % 8u) == 0u)
						m_bytes.push_back(0u);
					const uint32_t bitInByte = 7u - static_cast<uint32_t>(m_bitPos % 8u);
					m_bytes.back() |= static_cast<uint8_t>(bit << bitInByte);
					++m_bitPos;
				}
			}

			size_t BitCount() const { return m_bitPos; }
			const std::vector<uint8_t>& Bytes() const { return m_bytes; }

		private:
			std::vector<uint8_t> m_bytes;
			size_t m_bitPos = 0;
		};

		struct T35WindowSpec
		{
			uint32_t maxSclRaw[3] = { 40000u, 30000u, 20000u };
			uint32_t avgMaxRgbRaw = 5000u;
			std::vector<std::pair<uint32_t, uint32_t>> percentiles;
			uint32_t fractionBrightPixelsRaw = 0u;
			bool toneMapping = false;
			uint32_t kneeXRaw = 0u;
			uint32_t kneeYRaw = 0u;
			std::vector<uint32_t> bezierAnchorsRaw;
			bool colorSatMapping = false;
			uint32_t colorSatWeightRaw = 0u;
		};

		struct T35PayloadSpec
		{
			uint32_t countryCode = 0xB5u;
			uint32_t providerCode = 0x003Cu;
			uint32_t providerOrientedCode = 0x0001u;
			uint32_t applicationId = 4u;
			uint32_t applicationVersion = 1u;
			uint32_t numWindows = 1u;
			uint32_t targetMaxLumaNits = 400u;
			bool targetActualPeakFlag = false;
			uint32_t targetActualPeakRows = 2u;
			uint32_t targetActualPeakCols = 2u;
			bool masteringActualPeakFlag = false;
			uint32_t masteringActualPeakRows = 2u;
			uint32_t masteringActualPeakCols = 2u;
			std::vector<T35WindowSpec> windows;
		};

		std::vector<uint8_t> EncodeT35Payload(const T35PayloadSpec& spec, size_t* outBitCount = nullptr)
		{
			T35BitWriter bw;
			bw.WriteBits(spec.countryCode, 8u);
			bw.WriteBits(spec.providerCode, 16u);
			bw.WriteBits(spec.providerOrientedCode, 16u);
			bw.WriteBits(spec.applicationId, 8u);
			bw.WriteBits(spec.applicationVersion, 8u);
			bw.WriteBits(spec.numWindows, 2u);

			// Extra window geometry (w = 1..numWindows-1): 153 bits per ST 2094-40.
			for (uint32_t w = 1u; w < spec.numWindows; ++w)
			{
				bw.WriteBits(100u, 16u); // upper_left_x
				bw.WriteBits(100u, 16u); // upper_left_y
				bw.WriteBits(900u, 16u); // lower_right_x
				bw.WriteBits(500u, 16u); // lower_right_y
				bw.WriteBits(500u, 16u); // center_x
				bw.WriteBits(300u, 16u); // center_y
				bw.WriteBits(0u, 8u);    // rotation_angle
				bw.WriteBits(200u, 16u); // semimajor_internal
				bw.WriteBits(250u, 16u); // semimajor_external
				bw.WriteBits(150u, 16u); // semiminor_external
				bw.WriteBits(0u, 1u);    // overlap_process_option
			}

			bw.WriteBits(spec.targetMaxLumaNits, 27u);
			bw.WriteBits(spec.targetActualPeakFlag ? 1u : 0u, 1u);
			if (spec.targetActualPeakFlag)
			{
				bw.WriteBits(spec.targetActualPeakRows, 5u);
				bw.WriteBits(spec.targetActualPeakCols, 5u);
				const uint32_t entries = spec.targetActualPeakRows * spec.targetActualPeakCols;
				for (uint32_t i = 0u; i < entries; ++i)
					bw.WriteBits((i + 3u) & 0xFu, 4u);
			}

			for (uint32_t w = 0u; w < spec.numWindows; ++w)
			{
				const T35WindowSpec& win = (w < spec.windows.size()) ? spec.windows[w] : T35WindowSpec{};
				for (int c = 0; c < 3; ++c)
					bw.WriteBits(win.maxSclRaw[c], 17u);
				bw.WriteBits(win.avgMaxRgbRaw, 17u);
				bw.WriteBits(static_cast<uint32_t>(win.percentiles.size()), 4u);
				for (const auto& p : win.percentiles)
				{
					bw.WriteBits(p.first, 7u);
					bw.WriteBits(p.second, 17u);
				}
				bw.WriteBits(win.fractionBrightPixelsRaw, 10u);
			}

			bw.WriteBits(spec.masteringActualPeakFlag ? 1u : 0u, 1u);
			if (spec.masteringActualPeakFlag)
			{
				bw.WriteBits(spec.masteringActualPeakRows, 5u);
				bw.WriteBits(spec.masteringActualPeakCols, 5u);
				const uint32_t entries = spec.masteringActualPeakRows * spec.masteringActualPeakCols;
				for (uint32_t i = 0u; i < entries; ++i)
					bw.WriteBits((i + 5u) & 0xFu, 4u);
			}

			for (uint32_t w = 0u; w < spec.numWindows; ++w)
			{
				const T35WindowSpec& win = (w < spec.windows.size()) ? spec.windows[w] : T35WindowSpec{};
				bw.WriteBits(win.toneMapping ? 1u : 0u, 1u);
				if (win.toneMapping)
				{
					bw.WriteBits(win.kneeXRaw, 12u);
					bw.WriteBits(win.kneeYRaw, 12u);
					bw.WriteBits(static_cast<uint32_t>(win.bezierAnchorsRaw.size()), 4u);
					for (uint32_t a : win.bezierAnchorsRaw)
						bw.WriteBits(a, 10u);
				}
				bw.WriteBits(win.colorSatMapping ? 1u : 0u, 1u);
				if (win.colorSatMapping)
					bw.WriteBits(win.colorSatWeightRaw, 6u);
			}

			if (outBitCount)
				*outBitCount = bw.BitCount();
			return bw.Bytes();
		}

		Hdr10PlusMetadata MakeSentinelMetadata()
		{
			Hdr10PlusMetadata m;
			m.valid = true;
			m.hasIdentification = true;
			m.countryCode = 0xB5u;
			m.applicationVersion = 1u;
			m.numWindows = 1u;
			m.maxScl[0] = 0.0777;
			m.maxScl[1] = 0.0555;
			m.maxScl[2] = 0.0333;
			m.averageMaxRgb = 0.0123;
			m.sceneMaxNits[0] = 777.0;
			m.sceneMaxNits[1] = 555.0;
			m.sceneMaxNits[2] = 333.0;
			m.sceneAvgNits = 123.0;
			m.numPercentiles = 2u;
			m.percentilePercentage[0] = 50u;
			m.percentilePercentage[1] = 99u;
			m.percentile[0] = 0.0111;
			m.percentile[1] = 0.0700;
			m.fractionBrightPixels = 0.25;
			m.toneMapping = true;
			m.kneePointX = 0.3125;
			m.kneePointY = 0.4375;
			m.numBezierAnchors = 3u;
			m.bezierAnchors[0] = 0.25;
			m.bezierAnchors[1] = 0.55;
			m.bezierAnchors[2] = 0.85;
			m.colorSaturationMapping = true;
			m.colorSaturationWeight = 1.25;
			m.targetedSystemDisplayMaximumLuminance = 500.0;
			m.targetedSystemDisplayActualPeakLuminanceFlag = true;
			m.masteringDisplayActualPeakLuminanceFlag = false;
			return m;
		}

		void AssertMetadataExactEqual(const Hdr10PlusMetadata& expected, const Hdr10PlusMetadata& actual, const wchar_t* context)
		{
			Assert::AreEqual(expected.valid, actual.valid, context);
			Assert::AreEqual(expected.hasIdentification, actual.hasIdentification, context);
			Assert::AreEqual(expected.countryCode, actual.countryCode, context);
			Assert::AreEqual(expected.applicationVersion, actual.applicationVersion, context);
			Assert::AreEqual(expected.numWindows, actual.numWindows, context);
			for (int c = 0; c < 3; ++c)
			{
				Assert::AreEqual(expected.maxScl[c], actual.maxScl[c], 0.0, context);
				Assert::AreEqual(expected.sceneMaxNits[c], actual.sceneMaxNits[c], 0.0, context);
			}
			Assert::AreEqual(expected.averageMaxRgb, actual.averageMaxRgb, 0.0, context);
			Assert::AreEqual(expected.sceneAvgNits, actual.sceneAvgNits, 0.0, context);
			Assert::AreEqual(expected.numPercentiles, actual.numPercentiles, context);
			for (uint32_t i = 0; i < Hdr10PlusMetadata::kMaxPercentiles; ++i)
			{
				Assert::AreEqual(expected.percentilePercentage[i], actual.percentilePercentage[i], context);
				Assert::AreEqual(expected.percentile[i], actual.percentile[i], 0.0, context);
			}
			Assert::AreEqual(expected.fractionBrightPixels, actual.fractionBrightPixels, 0.0, context);
			Assert::AreEqual(expected.toneMapping, actual.toneMapping, context);
			Assert::AreEqual(expected.kneePointX, actual.kneePointX, 0.0, context);
			Assert::AreEqual(expected.kneePointY, actual.kneePointY, 0.0, context);
			Assert::AreEqual(expected.numBezierAnchors, actual.numBezierAnchors, context);
			for (uint32_t i = 0; i < Hdr10PlusMetadata::kMaxBezierAnchors; ++i)
				Assert::AreEqual(expected.bezierAnchors[i], actual.bezierAnchors[i], 0.0, context);
			Assert::AreEqual(expected.colorSaturationMapping, actual.colorSaturationMapping, context);
			Assert::AreEqual(expected.colorSaturationWeight, actual.colorSaturationWeight, 0.0, context);
			Assert::AreEqual(expected.targetedSystemDisplayMaximumLuminance, actual.targetedSystemDisplayMaximumLuminance, 0.0, context);
			Assert::AreEqual(expected.targetedSystemDisplayActualPeakLuminanceFlag, actual.targetedSystemDisplayActualPeakLuminanceFlag, context);
			Assert::AreEqual(expected.masteringDisplayActualPeakLuminanceFlag, actual.masteringDisplayActualPeakLuminanceFlag, context);
		}

		HDRData Bt2020Master(double maxNits, double minNits, double maxCll, double maxFall)
		{
			HDRData hdr;
			hdr.displayPrimaryRedX = 0.708;
			hdr.displayPrimaryRedY = 0.292;
			hdr.displayPrimaryGreenX = 0.170;
			hdr.displayPrimaryGreenY = 0.797;
			hdr.displayPrimaryBlueX = 0.131;
			hdr.displayPrimaryBlueY = 0.046;
			hdr.whitePointX = 0.3127;
			hdr.whitePointY = 0.3290;
			hdr.masteringDisplayMaxLuminance = maxNits;
			hdr.masteringDisplayMinLuminance = minNits;
			hdr.maxCll = maxCll;
			hdr.maxFall = maxFall;
			return hdr;
		}

		// Independent direct Bernstein polynomial formula B(u) = sum_{k=0}^{N} C(N,k) u^k (1-u)^(N-k) P_k
		// with P_0 = 0, P_1..P_M = anchors[0..M-1], P_{M+1} = 1 (independent of de Casteljau).
		double IndependentBernstein(double u, const double* anchors, uint8_t numAnchors)
		{
			const int n = static_cast<int>(numAnchors) + 1;
			double binom = 1.0;
			double sum = 0.0;
			for (int k = 0; k <= n; ++k)
			{
				if (k > 0)
					binom = binom * static_cast<double>(n - k + 1) / static_cast<double>(k);
				const double pk = (k == 0) ? 0.0 : (k == n ? 1.0 : anchors[k - 1]);
				sum += binom * std::pow(u, k) * std::pow(1.0 - u, n - k) * pk;
			}
			return sum;
		}

		struct HostRegistry
		{
			std::map<std::string, std::string> engaged;
			std::vector<std::string> released;
			DvHostStage::Engage Engage() { return [this](const char* id, const std::string& r) { engaged[id] = r; }; }
			DvHostStage::Release Release() { return [this](const char* id) { engaged.erase(id); released.push_back(id); }; }
			bool Has(const char* id) const { return engaged.count(id) != 0; }
		};

		CustomHookChain::Loader NoShadersLoader()
		{
			return {
				[](const std::string&, std::string&, std::string& reason) { reason = "not found (cpu test)"; return false; },
				[](const std::string&) -> const pl_hook* { return nullptr; },
				[](const pl_hook*& hook) { hook = nullptr; } };
		}

		pl_frame MakeCpuFrame(bool dolbyVision, float minNits, float maxNits)
		{
			pl_frame f{};
			f.repr = pl_color_repr_unknown;
			f.repr.sys = dolbyVision ? PL_COLOR_SYSTEM_DOLBYVISION : PL_COLOR_SYSTEM_BT_2020_NC;
			f.color = pl_color_space_hdr10;
			f.color.primaries = PL_COLOR_PRIM_BT_2020;
			f.color.transfer = PL_COLOR_TRC_PQ;
			f.color.hdr.min_luma = minNits;
			f.color.hdr.max_luma = maxNits;
			return f;
		}

		pl_frame MakeCpuTarget(float minNits, float maxNits)
		{
			pl_frame f{};
			f.repr = pl_color_repr_unknown;
			f.repr.sys = PL_COLOR_SYSTEM_RGB;
			f.color.primaries = PL_COLOR_PRIM_BT_2020;
			f.color.transfer = PL_COLOR_TRC_PQ;
			f.color.hdr.min_luma = minNits;
			f.color.hdr.max_luma = maxNits;
			return f;
		}
	}

	TEST_CLASS(Hdr10PlusTests)
	{
	public:
		// Blueprint 4.5 Contract #1:
		// Hand-constructed MSB-first ITU-T T.35 bitstreams (1-window 9-anchor Bezier, 15-anchor max,
		// multi-window + actual peak grids, truncated buffer, wrong country/provider/oriented/app codes,
		// num_windows == 0, out-of-range values, num_anchors > 15) -> exact decoded fields matching
		// SMPTE ST 2094-40 bit formulas; every malformed payload returns false with exact error code
		// AND leaves pre-populated `out` completely unmutated.
		TEST_METHOD(T35BitstreamParserDecodesValidSpecVectorAndRejectsMalformed)
		{
			// 1A. Valid 1-window, 9-anchor Bezier ST 2094-40 spec vector (application_version = 1).
			T35PayloadSpec spec9;
			spec9.applicationVersion = 1u;
			spec9.numWindows = 1u;
			spec9.targetMaxLumaNits = 400u;
			T35WindowSpec w9;
			w9.maxSclRaw[0] = 38500u; // 3850.0 nits
			w9.maxSclRaw[1] = 29123u; // 2912.3 nits
			w9.maxSclRaw[2] = 14005u; // 1400.5 nits
			w9.avgMaxRgbRaw = 4250u;  // 425.0 nits
			w9.percentiles = {
				{ 1u, 100u }, { 5u, 450u }, { 10u, 900u }, { 25u, 2200u }, { 50u, 5500u },
				{ 75u, 11000u }, { 90u, 21000u }, { 95u, 30000u }, { 99u, 37500u }
			};
			w9.fractionBrightPixelsRaw = 123u;
			w9.toneMapping = true;
			w9.kneeXRaw = 614u;
			w9.kneeYRaw = 819u;
			w9.bezierAnchorsRaw = { 150u, 280u, 400u, 512u, 620u, 720u, 815u, 900u, 975u };
			w9.colorSatMapping = true;
			w9.colorSatWeightRaw = 12u; // 12 / 8.0 = 1.5
			spec9.windows.push_back(w9);

			size_t expectedBits9 = 0;
			const std::vector<uint8_t> bytes9 = EncodeT35Payload(spec9, &expectedBits9);
			Hdr10PlusMetadata decoded9;
			Hdr10PlusParser::ParseStatus st9;
			Assert::IsTrue(Hdr10PlusParser::ParseT35(bytes9.data(), bytes9.size(), decoded9, &st9),
				L"Valid 1-window 9-anchor T.35 bitstream must decode cleanly");
			Assert::IsTrue(st9.Ok(), L"ParseStatus must be Ok on valid 9-anchor payload");
			Assert::AreEqual(expectedBits9, st9.bitsConsumed, L"Exact bit count consumed must match ST 2094-40 grammar");
			Assert::IsTrue(decoded9.valid);
			Assert::IsTrue(decoded9.hasIdentification);
			Assert::AreEqual(0xB5u, decoded9.countryCode);
			Assert::AreEqual(1u, decoded9.applicationVersion);
			Assert::AreEqual(1u, decoded9.numWindows);
			Assert::AreEqual(400.0, decoded9.targetedSystemDisplayMaximumLuminance, 1e-12);
			Assert::IsFalse(decoded9.targetedSystemDisplayActualPeakLuminanceFlag);
			Assert::IsFalse(decoded9.masteringDisplayActualPeakLuminanceFlag);
			for (int c = 0; c < 3; ++c)
			{
				Assert::AreEqual(static_cast<double>(w9.maxSclRaw[c]) / 100000.0, decoded9.maxScl[c], 1e-12);
				Assert::AreEqual(static_cast<double>(w9.maxSclRaw[c]) * 0.1, decoded9.sceneMaxNits[c], 1e-12);
			}
			Assert::AreEqual(4250.0 / 100000.0, decoded9.averageMaxRgb, 1e-12);
			Assert::AreEqual(425.0, decoded9.sceneAvgNits, 1e-12);
			Assert::AreEqual(9u, decoded9.numPercentiles);
			for (size_t i = 0; i < w9.percentiles.size(); ++i)
			{
				Assert::AreEqual(w9.percentiles[i].first, decoded9.percentilePercentage[i]);
				Assert::AreEqual(static_cast<double>(w9.percentiles[i].second) / 100000.0, decoded9.percentile[i], 1e-12);
			}
			Assert::AreEqual(123.0 / 1000.0, decoded9.fractionBrightPixels, 1e-12);
			Assert::IsTrue(decoded9.toneMapping);
			Assert::AreEqual(614.0 / 4095.0, decoded9.kneePointX, 1e-12);
			Assert::AreEqual(819.0 / 4095.0, decoded9.kneePointY, 1e-12);
			Assert::AreEqual(9u, decoded9.numBezierAnchors);
			for (size_t i = 0; i < w9.bezierAnchorsRaw.size(); ++i)
				Assert::AreEqual(static_cast<double>(w9.bezierAnchorsRaw[i]) / 1023.0, decoded9.bezierAnchors[i], 1e-12);
			Assert::IsTrue(decoded9.colorSaturationMapping);
			Assert::AreEqual(12.0 / 8.0, decoded9.colorSaturationWeight, 1e-12);
			Assert::IsTrue(Hdr10PlusParser::ValidateMetadata(decoded9), L"Decoded 9-anchor metadata must pass ValidateMetadata");

			// 1B. Valid 15-anchor max Bezier vector (app_version = 0), 2 windows, + both actual peak luminance grids.
			T35PayloadSpec spec15;
			spec15.applicationVersion = 0u;
			spec15.numWindows = 2u;
			spec15.targetMaxLumaNits = 1000u;
			spec15.targetActualPeakFlag = true;
			spec15.targetActualPeakRows = 2u;
			spec15.targetActualPeakCols = 3u;
			spec15.masteringActualPeakFlag = true;
			spec15.masteringActualPeakRows = 3u;
			spec15.masteringActualPeakCols = 2u;
			T35WindowSpec w0;
			w0.maxSclRaw[0] = 100000u; // exact 10000.0 nit upper bound
			w0.maxSclRaw[1] = 80000u;
			w0.maxSclRaw[2] = 60000u;
			w0.avgMaxRgbRaw = 15000u;
			w0.percentiles = { { 10u, 1000u }, { 99u, 99000u } };
			w0.fractionBrightPixelsRaw = 1000u;
			w0.toneMapping = true;
			w0.kneeXRaw = 409u;
			w0.kneeYRaw = 512u;
			for (uint32_t i = 0u; i < 15u; ++i)
				w0.bezierAnchorsRaw.push_back((i + 1u) * 64u); // 64..960, strictly increasing in [0, 1023]
			w0.colorSatMapping = false;

			// Distinct window 1 values to verify window 0 is NOT clobbered by window 1.
			T35WindowSpec w1;
			w1.maxSclRaw[0] = 5000u;
			w1.maxSclRaw[1] = 4000u;
			w1.maxSclRaw[2] = 3000u;
			w1.avgMaxRgbRaw = 1000u;
			w1.toneMapping = true;
			w1.kneeXRaw = 2000u;
			w1.kneeYRaw = 2500u;
			w1.bezierAnchorsRaw = { 512u };
			w1.colorSatMapping = true;
			w1.colorSatWeightRaw = 24u;
			spec15.windows = { w0, w1 };

			size_t expectedBits15 = 0;
			const std::vector<uint8_t> bytes15 = EncodeT35Payload(spec15, &expectedBits15);
			Hdr10PlusMetadata decoded15;
			Hdr10PlusParser::ParseStatus st15;
			Assert::IsTrue(Hdr10PlusParser::ParseT35(bytes15.data(), bytes15.size(), decoded15, &st15),
				L"Valid 2-window 15-anchor max T.35 bitstream must decode cleanly");
			Assert::AreEqual(expectedBits15, st15.bitsConsumed);
			Assert::AreEqual(0u, decoded15.applicationVersion);
			Assert::AreEqual(2u, decoded15.numWindows);
			Assert::IsTrue(decoded15.targetedSystemDisplayActualPeakLuminanceFlag);
			Assert::IsTrue(decoded15.masteringDisplayActualPeakLuminanceFlag);
			Assert::AreEqual(10000.0, decoded15.sceneMaxNits[0], 1e-12, L"Window 0 maxSCL must not be clobbered by window 1");
			Assert::AreEqual(1500.0, decoded15.sceneAvgNits, 1e-12);
			Assert::AreEqual(15u, decoded15.numBezierAnchors);
			for (uint32_t i = 0u; i < 15u; ++i)
				Assert::AreEqual(static_cast<double>((i + 1u) * 64u) / 1023.0, decoded15.bezierAnchors[i], 1e-12);
			Assert::IsFalse(decoded15.colorSaturationMapping, L"Window 0 saturation flag must not be clobbered by window 1");

			// 1C. Malformed payloads: every failure returns false, reports exact Error code,
			//     and leaves pre-populated `out` completely unmutated!
			const Hdr10PlusMetadata sentinel = MakeSentinelMetadata();
			auto expectReject = [&](const uint8_t* ptr, size_t sz, Hdr10PlusParser::Error expectedErr, const wchar_t* label)
			{
				Hdr10PlusMetadata out = sentinel;
				Hdr10PlusParser::ParseStatus st;
				const bool ok = Hdr10PlusParser::ParseT35(ptr, sz, out, &st);
				Assert::IsFalse(ok, label);
				Assert::IsTrue(st.error == expectedErr,
					(std::wstring(label) + L": unexpected error " +
						std::wstring(Hdr10PlusParser::ErrorName(st.error),
							Hdr10PlusParser::ErrorName(st.error) + std::strlen(Hdr10PlusParser::ErrorName(st.error)))).c_str());
				Assert::IsFalse(st.reason.empty(), label);
				AssertMetadataExactEqual(sentinel, out, label);
			};

			// Null / empty buffer.
			expectReject(nullptr, 0u, Hdr10PlusParser::Error::NullBuffer, L"null buffer");
			expectReject(bytes9.data(), 0u, Hdr10PlusParser::Error::NullBuffer, L"zero-length buffer");

			// Truncated header & truncated valid 15-anchor payload (same valid payload minus trailing bytes -> negative control).
			expectReject(bytes9.data(), 6u, Hdr10PlusParser::Error::Truncated, L"truncated 6-byte header");
			expectReject(bytes15.data(), bytes15.size() - 1u, Hdr10PlusParser::Error::Truncated, L"15-anchor payload truncated by 1 byte");
			expectReject(bytes15.data(), bytes15.size() - 8u, Hdr10PlusParser::Error::Truncated, L"15-anchor payload truncated mid-anchors");

			// Wrong country_code (single-bit negative control on valid payload).
			{
				std::vector<uint8_t> bad = bytes9;
				bad[0] ^= 0x01u; // 0xB5 -> 0xB4
				expectReject(bad.data(), bad.size(), Hdr10PlusParser::Error::InvalidCountryCode, L"wrong country_code");
			}
			// Wrong terminal_provider_code.
			{
				T35PayloadSpec s = spec9;
				s.providerCode = 0x003Du;
				const auto bad = EncodeT35Payload(s);
				expectReject(bad.data(), bad.size(), Hdr10PlusParser::Error::InvalidProviderCode, L"wrong provider_code");
			}
			// Wrong terminal_provider_oriented_code.
			{
				T35PayloadSpec s = spec9;
				s.providerOrientedCode = 0x0002u;
				const auto bad = EncodeT35Payload(s);
				expectReject(bad.data(), bad.size(), Hdr10PlusParser::Error::InvalidProviderOrientedCode, L"wrong provider_oriented_code");
			}
			// Wrong application_identifier.
			{
				T35PayloadSpec s = spec9;
				s.applicationId = 5u;
				const auto bad = EncodeT35Payload(s);
				expectReject(bad.data(), bad.size(), Hdr10PlusParser::Error::InvalidApplicationId, L"wrong application_identifier");
			}
			// Unsupported application_version (> 1).
			{
				T35PayloadSpec s = spec9;
				s.applicationVersion = 2u;
				const auto bad = EncodeT35Payload(s);
				expectReject(bad.data(), bad.size(), Hdr10PlusParser::Error::UnsupportedApplicationVersion, L"unsupported application_version");
			}
			// num_windows == 0.
			{
				T35PayloadSpec s = spec9;
				s.numWindows = 0u;
				const auto bad = EncodeT35Payload(s);
				expectReject(bad.data(), bad.size(), Hdr10PlusParser::Error::InvalidWindowCount, L"num_windows == 0");
			}
			// Out-of-range maxscl (> 100000) in window 0 AND in window 1 (proving non-zero windows are also validated).
			{
				T35PayloadSpec s = spec9;
				s.windows[0].maxSclRaw[1] = 100001u;
				const auto bad = EncodeT35Payload(s);
				expectReject(bad.data(), bad.size(), Hdr10PlusParser::Error::OutOfRangeValue, L"window 0 maxscl > 100000");
			}
			{
				T35PayloadSpec s = spec15;
				s.windows[1].maxSclRaw[2] = 100001u;
				const auto bad = EncodeT35Payload(s);
				expectReject(bad.data(), bad.size(), Hdr10PlusParser::Error::OutOfRangeValue, L"window 1 maxscl > 100000");
			}
			// Out-of-range targeted_system_display_maximum_luminance (> 10000).
			{
				T35PayloadSpec s = spec9;
				s.targetMaxLumaNits = 10001u;
				const auto bad = EncodeT35Payload(s);
				expectReject(bad.data(), bad.size(), Hdr10PlusParser::Error::OutOfRangeValue, L"targetMaxLuma > 10000");
			}
			// Out-of-range actual peak luminance grid dimensions (< 2).
			{
				T35PayloadSpec s = spec15;
				s.targetActualPeakRows = 1u;
				const auto bad = EncodeT35Payload(s);
				expectReject(bad.data(), bad.size(), Hdr10PlusParser::Error::OutOfRangeValue, L"actual peak grid rows < 2");
			}

			// num_anchors > 15: u(4) wire field caps at 15, so verify struct-level validation
			// (ValidateMetadata, SceneDescriptorParsers::FromHdr10Plus, Hdr10PlusCurve::ValidateOotf).
			{
				Hdr10PlusMetadata overAnchors = decoded15;
				overAnchors.numBezierAnchors = 16u;
				Hdr10PlusParser::ParseStatus vs;
				Assert::IsFalse(Hdr10PlusParser::ValidateMetadata(overAnchors, &vs),
					L"ValidateMetadata must reject numBezierAnchors > 15");
				Assert::IsTrue(vs.error == Hdr10PlusParser::Error::InvalidBezierAnchorCount,
					L"numBezierAnchors == 16 must report InvalidBezierAnchorCount");

				const HDRData master = Bt2020Master(4000.0, 0.005, 4000.0, 400.0);
				const SceneDescriptor staticBase = SceneDescriptorParsers::FromStaticHdr(&master);
				const SceneDescriptor rejectedScene = SceneDescriptorParsers::FromHdr10Plus(overAnchors, staticBase);
				Assert::IsFalse(rejectedScene.valid, L"FromHdr10Plus must reject numBezierAnchors > 15");

				SceneHdr10PlusOotf badOotf;
				badOotf.present = true;
				badOotf.targetLuma = 400.0f;
				badOotf.kneeX = 0.2f;
				badOotf.kneeY = 0.25f;
				badOotf.numAnchors = 16u;
				std::string ootfReason;
				Assert::IsFalse(Hdr10PlusCurve::ValidateOotf(badOotf, &ootfReason),
					L"ValidateOotf must reject numAnchors > 15");
				Assert::IsFalse(ootfReason.empty());
			}

			// MED-1: hasIdentification == true with wrong countryCode != 0xB5 or applicationVersion > 1
			// must be rejected by both ValidateMetadata and FromHdr10Plus; negative control with
			// hasIdentification == false (legacy LAV layout) is accepted.
			{
				const HDRData master = Bt2020Master(4000.0, 0.005, 4000.0, 400.0);
				const SceneDescriptor staticBase = SceneDescriptorParsers::FromStaticHdr(&master);

				Hdr10PlusMetadata badCountry = decoded9;
				badCountry.hasIdentification = true;
				badCountry.countryCode = 0xB4u;
				Hdr10PlusParser::ParseStatus vsCountry;
				Assert::IsFalse(Hdr10PlusParser::ValidateMetadata(badCountry, &vsCountry),
					L"ValidateMetadata must reject hasIdentification==true with countryCode != 0xB5");
				Assert::IsTrue(vsCountry.error == Hdr10PlusParser::Error::InvalidCountryCode);
				Assert::IsFalse(SceneDescriptorParsers::FromHdr10Plus(badCountry, staticBase).valid,
					L"FromHdr10Plus must reject hasIdentification==true with countryCode != 0xB5");

				Hdr10PlusMetadata badVer = decoded9;
				badVer.hasIdentification = true;
				badVer.applicationVersion = 2u;
				Hdr10PlusParser::ParseStatus vsVer;
				Assert::IsFalse(Hdr10PlusParser::ValidateMetadata(badVer, &vsVer),
					L"ValidateMetadata must reject hasIdentification==true with applicationVersion > 1");
				Assert::IsTrue(vsVer.error == Hdr10PlusParser::Error::UnsupportedApplicationVersion);
				Assert::IsFalse(SceneDescriptorParsers::FromHdr10Plus(badVer, staticBase).valid,
					L"FromHdr10Plus must reject hasIdentification==true with applicationVersion > 1");

				// Negative control: legacy LAV layout (hasIdentification == false, countryCode == 0) is accepted.
				Hdr10PlusMetadata legacy = decoded9;
				legacy.hasIdentification = false;
				legacy.countryCode = 0u;
				legacy.applicationVersion = 0u;
				Assert::IsTrue(Hdr10PlusParser::ValidateMetadata(legacy),
					L"Negative control: legacy metadata without identification header must pass ValidateMetadata");
				Assert::IsTrue(SceneDescriptorParsers::FromHdr10Plus(legacy, staticBase).valid,
					L"Negative control: legacy metadata without identification header must pass FromHdr10Plus");
			}

			// HIGH-3: Valid 0-anchor Bezier OOTF (num_bezier_curve_anchors == 0) parses cleanly via T.35.
			{
				T35PayloadSpec spec0 = spec9;
				spec0.windows[0].bezierAnchorsRaw.clear();
				const auto bytes0 = EncodeT35Payload(spec0);
				Hdr10PlusMetadata decoded0;
				Hdr10PlusParser::ParseStatus st0;
				Assert::IsTrue(Hdr10PlusParser::ParseT35(bytes0.data(), bytes0.size(), decoded0, &st0),
					L"Valid 0-anchor Bezier ST 2094-40 payload must parse cleanly");
				Assert::IsTrue(decoded0.toneMapping);
				Assert::AreEqual(0u, decoded0.numBezierAnchors);
			}
		}

		// Blueprint 4.5 Contract #2:
		// Real LAV MediaSideDataHDR10Plus -> FileSideData::ParseHdr10Plus -> SceneDescriptorParsers::FromHdr10Plus
		// -> MappingPolicies::ToLibplaceboHdrMetadata -> bit-exact scene_max[0..2], scene_avg, and
		// ootf.{target_luma, knee_x, knee_y, num_anchors, anchors[]}.
		// Negative control: static HDR10 descriptor on identical mastering info leaves scene_max and ootf zero.
		TEST_METHOD(FileSideDataBridgeMatchesMappingPolicyPlHdrMetadata)
		{
			std::unique_ptr<MediaSideDataHDR10Plus> lav(new MediaSideDataHDR10Plus);
			std::memset(lav.get(), 0, sizeof(MediaSideDataHDR10Plus));
			lav->itu_t_t35_country_code = 0xB5u;
			lav->application_version = 1u;
			lav->num_windows = 1u;
			lav->targeted_system_display_maximum_luminance = 400.0;
			lav->windows[0].maxscl[0] = 0.35; // 3500 nits
			lav->windows[0].maxscl[1] = 0.25; // 2500 nits
			lav->windows[0].maxscl[2] = 0.15; // 1500 nits
			lav->windows[0].average_maxrgb = 0.045; // 450 nits
			lav->windows[0].tone_mapping_flag = 1u;
			lav->windows[0].knee_point_x = 0.20;
			lav->windows[0].knee_point_y = 0.25;
			lav->windows[0].num_bezier_curve_anchors = 5u;
			const double expectedAnchors[5] = { 0.30, 0.50, 0.68, 0.82, 0.93 };
			for (int i = 0; i < 5; ++i)
				lav->windows[0].bezier_curve_anchors[i] = expectedAnchors[i];

			FileSideData::Hdr10PlusMetadata fileMeta;
			const FileSideData::ParseResult res = FileSideData::ParseHdr10Plus(
				IID_MediaSideDataHDR10Plus,
				reinterpret_cast<const BYTE*>(lav.get()),
				sizeof(*lav),
				fileMeta);
			Assert::IsTrue(res == FileSideData::ParseResult::Ok, L"FileSideData::ParseHdr10Plus must succeed");
			Assert::IsTrue(fileMeta.valid);

			const HDRData master = Bt2020Master(4000.0, 0.005, 4000.0, 400.0);
			const SceneDescriptor staticBase = SceneDescriptorParsers::FromStaticHdr(&master);
			const SceneDescriptor dynScene = SceneDescriptorParsers::FromHdr10Plus(fileMeta, staticBase);

			Assert::IsTrue(dynScene.source == SceneMetadataSource::Hdr10Plus);
			Assert::IsTrue(dynScene.valid);
			Assert::IsTrue(MappingPolicies::IsTransmittedDynamicSource(dynScene.source),
				L"Hdr10Plus must be recognized as a transmitted dynamic source");

			const DisplayProfile display;
			const MappingPolicy policy = MappingPolicies::Default();
			const pl_hdr_metadata plDyn = MappingPolicies::ToLibplaceboHdrMetadata(dynScene, display, policy);

			// Exact bit checks on every ST 2094-40 libplacebo metadata field.
			Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.scene_max[0], 3500.0f), L"scene_max[0] bit mismatch");
			Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.scene_max[1], 2500.0f), L"scene_max[1] bit mismatch");
			Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.scene_max[2], 1500.0f), L"scene_max[2] bit mismatch");
			Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.scene_avg, 450.0f), L"scene_avg bit mismatch");
			Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.ootf.target_luma, 400.0f), L"ootf.target_luma bit mismatch");
			Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.ootf.knee_x, 0.20f), L"ootf.knee_x bit mismatch");
			Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.ootf.knee_y, 0.25f), L"ootf.knee_y bit mismatch");
			Assert::AreEqual<uint8_t>(5u, plDyn.ootf.num_anchors, L"ootf.num_anchors mismatch");
			for (int i = 0; i < 5; ++i)
				Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.ootf.anchors[i], static_cast<float>(expectedAnchors[i])),
					L"ootf.anchors[i] bit mismatch");
			for (int i = 5; i < 15; ++i)
				Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.ootf.anchors[i], 0.0f),
					L"unused ootf.anchors[i] must be zero");

			// Static mastering metadata preserved & DV L1 fields untouched.
			Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.min_luma, 0.005f));
			Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.max_luma, 4000.0f));
			Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.max_cll, 4000.0f));
			Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.max_fall, 400.0f));
			Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.max_pq_y, 0.0f));
			Assert::IsTrue(MappingPolicies::SameFloatBits(plDyn.avg_pq_y, 0.0f));
			Assert::IsTrue(pl_hdr_metadata_contains(&plDyn, PL_HDR_METADATA_HDR10PLUS),
				L"libplacebo must detect complete PL_HDR_METADATA_HDR10PLUS payload");

			// Non-monotonic Bezier anchors in FileSideData must NOT be forwarded raw into pl_hdr_metadata::ootf.
			{
				FileSideData::Hdr10PlusMetadata badOrder = fileMeta;
				badOrder.bezierAnchors[1] = 0.75;
				badOrder.bezierAnchors[2] = 0.45; // inversion!
				const SceneDescriptor badScene = SceneDescriptorParsers::FromHdr10Plus(badOrder, staticBase);
				Assert::IsTrue(badScene.valid);
				Assert::IsFalse(badScene.hdr10PlusOotf.monotonic, L"non-monotonic anchors must be flagged");
				const pl_hdr_metadata plBad = MappingPolicies::ToLibplaceboHdrMetadata(badScene, display, policy);
				Assert::AreEqual<uint8_t>(0u, plBad.ootf.num_anchors, L"non-monotonic OOTF must not be forwarded to libplacebo");
				Assert::IsTrue(MappingPolicies::SameFloatBits(plBad.ootf.knee_x, 0.0f));
				Assert::IsTrue(MappingPolicies::SameFloatBits(plBad.ootf.knee_y, 0.0f));
				Assert::IsTrue(MappingPolicies::SameFloatBits(plBad.scene_max[0], 3500.0f), L"valid scene_max still preserved");
			}

			// Mandatory in-test negative control: static HDR10 descriptor on IDENTICAL mastering info
			// leaves scene_max and ootf all zero.
			const pl_hdr_metadata plStatic = MappingPolicies::ToLibplaceboHdrMetadata(staticBase, display, policy);
			for (int c = 0; c < 3; ++c)
				Assert::IsTrue(MappingPolicies::SameFloatBits(plStatic.scene_max[c], 0.0f),
					L"Negative control: static HDR10 must leave scene_max zero");
			Assert::IsTrue(MappingPolicies::SameFloatBits(plStatic.scene_avg, 0.0f),
				L"Negative control: static HDR10 must leave scene_avg zero");
			Assert::IsTrue(MappingPolicies::SameFloatBits(plStatic.ootf.target_luma, 0.0f));
			Assert::IsTrue(MappingPolicies::SameFloatBits(plStatic.ootf.knee_x, 0.0f));
			Assert::IsTrue(MappingPolicies::SameFloatBits(plStatic.ootf.knee_y, 0.0f));
			Assert::AreEqual<uint8_t>(0u, plStatic.ootf.num_anchors);
			for (int i = 0; i < 15; ++i)
				Assert::IsTrue(MappingPolicies::SameFloatBits(plStatic.ootf.anchors[i], 0.0f));
			Assert::IsFalse(pl_hdr_metadata_contains(&plStatic, PL_HDR_METADATA_HDR10PLUS),
				L"Negative control: static HDR10 must not satisfy PL_HDR_METADATA_HDR10PLUS");
			Assert::IsFalse(MappingPolicies::SameHdrMetadataBits(plDyn, plStatic),
				L"Dynamic HDR10+ pl_hdr_metadata must differ from static HDR10");

			// Policy switch negative control: disabling useDynamicSceneStats strips HDR10+ back to static bit-for-bit.
			MappingPolicy noDyn = policy;
			noDyn.useDynamicSceneStats = false;
			const pl_hdr_metadata plDynDisabled = MappingPolicies::ToLibplaceboHdrMetadata(dynScene, display, noDyn);
			Assert::IsTrue(MappingPolicies::SameHdrMetadataBits(plStatic, plDynDisabled),
				L"useDynamicSceneStats == false must match static HDR10 bit-for-bit");

			// HIGH-2: maxscl == 0 with populated percentiles -> FromHdr10Plus substitutes hist_max so
			// pl_hdr_metadata_contains(..., PL_HDR_METADATA_HDR10PLUS) is true and Hdr10PlusCurve tone-maps cleanly.
			{
				FileSideData::Hdr10PlusMetadata histOnly = fileMeta;
				histOnly.maxScl[0] = histOnly.maxScl[1] = histOnly.maxScl[2] = 0.0;
				histOnly.sceneMaxNits[0] = histOnly.sceneMaxNits[1] = histOnly.sceneMaxNits[2] = 0.0;
				histOnly.numPercentiles = 3u;
				histOnly.percentilePercentage[0] = 50u;
				histOnly.percentile[0] = 0.01;  // 100 nits
				histOnly.percentilePercentage[1] = 95u;
				histOnly.percentile[1] = 0.12;  // 1200 nits
				histOnly.percentilePercentage[2] = 99u;
				histOnly.percentile[2] = 0.25;  // 2500 nits (hist_max)

				const SceneDescriptor histScene = SceneDescriptorParsers::FromHdr10Plus(histOnly, staticBase);
				Assert::IsTrue(histScene.valid);
				Assert::IsTrue(histScene.hasSceneMaxRgb, L"hist_max must populate sceneMaxRgb when maxscl == 0");
				for (int c = 0; c < 3; ++c)
					Assert::AreEqual(2500.0f, histScene.sceneMaxRgb[c], 1e-3f);
				const pl_hdr_metadata plHist = MappingPolicies::ToLibplaceboHdrMetadata(histScene, display, policy);
				Assert::IsTrue(pl_hdr_metadata_contains(&plHist, PL_HDR_METADATA_HDR10PLUS),
					L"maxscl==0 with populated percentiles must satisfy PL_HDR_METADATA_HDR10PLUS");
				Assert::AreEqual(2500.0f, plHist.scene_max[0], 1e-3f);
				const Hdr10PlusCurve::Curve histCurve = Hdr10PlusCurve::ForScene(histScene, 0.005, 400.0);
				Assert::IsFalse(histCurve.identity, L"hist_max 2500 -> 400 nits must actively tone-map");
				Assert::IsTrue(histCurve.metadataValid);
				Assert::AreEqual(2500.0, histCurve.sceneMaxNits, 1e-3);

				// Negative control: BOTH maxscl == 0 AND percentiles empty/zero -> visible metadataValid == false
				// fallback to static mastering peak (never silent identity clipping!).
				FileSideData::Hdr10PlusMetadata allZeroPeak = histOnly;
				allZeroPeak.numPercentiles = 0u;
				const SceneDescriptor zeroPeakScene = SceneDescriptorParsers::FromHdr10Plus(allZeroPeak, staticBase);
				Assert::IsTrue(zeroPeakScene.valid);
				Assert::IsFalse(zeroPeakScene.hasSceneMaxRgb,
					L"Negative control: all-zero maxscl and percentiles must not invent sceneMaxRgb");
				const pl_hdr_metadata plZeroPeak = MappingPolicies::ToLibplaceboHdrMetadata(zeroPeakScene, display, policy);
				Assert::IsFalse(pl_hdr_metadata_contains(&plZeroPeak, PL_HDR_METADATA_HDR10PLUS));
				const Hdr10PlusCurve::Curve fallbackCurve = Hdr10PlusCurve::ForScene(zeroPeakScene, 0.005, 400.0);
				Assert::IsFalse(fallbackCurve.identity,
					L"All-zero maxscl/percentiles on 4000-nit master -> 400-nit target must NOT silently become identity");
				Assert::IsFalse(fallbackCurve.metadataValid,
					L"All-zero maxscl/percentiles must visibly flag metadataValid == false");
				Assert::IsFalse(fallbackCurve.diagnosticReason.empty());
				Assert::AreEqual(4000.0, fallbackCurve.sceneMaxNits, 1e-3);
			}

			// HIGH-2: average_maxrgb == 0 with positive maxscl (e.g. dark starfield frame) ->
			// ToLibplaceboHdrMetadata floors scene_avg to PL_COLOR_HDR_BLACK so PL_HDR_METADATA_HDR10PLUS passes.
			{
				FileSideData::Hdr10PlusMetadata zeroAvg = fileMeta;
				zeroAvg.averageMaxRgb = 0.0;
				zeroAvg.sceneAvgNits = 0.0;
				const SceneDescriptor zeroAvgScene = SceneDescriptorParsers::FromHdr10Plus(zeroAvg, staticBase);
				Assert::IsTrue(zeroAvgScene.valid);
				const pl_hdr_metadata plZeroAvg = MappingPolicies::ToLibplaceboHdrMetadata(zeroAvgScene, display, policy);
				Assert::IsTrue(MappingPolicies::SameFloatBits(plZeroAvg.scene_avg, PL_COLOR_HDR_BLACK),
					L"average_maxrgb == 0 with maxscl > 0 must floor scene_avg to PL_COLOR_HDR_BLACK");
				Assert::IsTrue(pl_hdr_metadata_contains(&plZeroAvg, PL_HDR_METADATA_HDR10PLUS),
					L"Floored scene_avg must satisfy pl_hdr_metadata_contains(PL_HDR_METADATA_HDR10PLUS)");
			}

			// HIGH-3: Malformed boundary knees (kneeX == 1 && kneeY < 1, kneeX == 0 && kneeY > 0) must be
			// flagged non-monotonic in FromHdr10Plus and suppressed from pl_hdr_metadata::ootf.
			{
				FileSideData::Hdr10PlusMetadata badKnee1 = fileMeta;
				badKnee1.kneePointX = 1.0;
				badKnee1.kneePointY = 0.8;
				const SceneDescriptor s1 = SceneDescriptorParsers::FromHdr10Plus(badKnee1, staticBase);
				Assert::IsFalse(s1.hdr10PlusOotf.monotonic, L"kneeX == 1 && kneeY < 1 must be flagged invalid");
				const pl_hdr_metadata pl1 = MappingPolicies::ToLibplaceboHdrMetadata(s1, display, policy);
				Assert::AreEqual<uint8_t>(0u, pl1.ootf.num_anchors);
				Assert::IsTrue(MappingPolicies::SameFloatBits(pl1.ootf.knee_x, 0.0f));

				FileSideData::Hdr10PlusMetadata badKnee0 = fileMeta;
				badKnee0.kneePointX = 0.0;
				badKnee0.kneePointY = 0.25;
				const SceneDescriptor s0 = SceneDescriptorParsers::FromHdr10Plus(badKnee0, staticBase);
				Assert::IsFalse(s0.hdr10PlusOotf.monotonic, L"kneeX == 0 && kneeY > 0 must be flagged invalid");
				const pl_hdr_metadata pl0 = MappingPolicies::ToLibplaceboHdrMetadata(s0, display, policy);
				Assert::AreEqual<uint8_t>(0u, pl0.ootf.num_anchors);
				Assert::IsTrue(MappingPolicies::SameFloatBits(pl0.ootf.knee_y, 0.0f));
			}
		}

		// Blueprint 4.5 Contract #3:
		// Evaluate Hdr10PlusCurve across 4096 PQ codes for 100-nit projector vs 1000-nit mastering target:
		// strictly monotonic, OOTF(0)==0, OOTF(1)==1, independent Bernstein parity, brighter scene peak
		// lowers gain vs dark scene peak, identity when displayPeak >= sceneMax, BTB/WTW smoothly
		// preserved (never clipped), and non-monotonic Bezier control points visibly rejected.
		// Negative control: static HDR10 ignores dynamic scene_max/Bezier and maps 400-nit dark scene
		// identically to 4000-nit bright scene.
		TEST_METHOD(St209440BezierCurveMonotonicAndTargetAdaptive)
		{
			// Independent linear-luminance Bernstein verification across M = 0, 1, 5, 9, 15 anchors
			// for EvaluateBezier, MapNits, AND Hdr10PlusCurve::Function() (pl_tone_map_generate PL_HDR_NITS).
			{
				const uint8_t anchorCounts[5] = { 0u, 1u, 5u, 9u, 15u };
				for (uint8_t m : anchorCounts)
				{
					double anchors[15] = {};
					SceneHdr10PlusOotf ootf;
					ootf.present = true;
					ootf.targetLuma = 400.0f;
					ootf.kneeX = 0.025f;
					ootf.kneeY = 0.25f;
					ootf.numAnchors = m;
					for (uint8_t i = 0; i < m; ++i)
					{
						const double a = std::pow(static_cast<double>(i + 1u) / static_cast<double>(m + 1u), 0.72);
						anchors[i] = a;
						ootf.anchors[i] = static_cast<float>(a);
					}
					std::string ootfErr;
					Assert::IsTrue(Hdr10PlusCurve::ValidateOotf(ootf, &ootfErr),
						L"Valid M-anchor OOTF (including M==0) must pass ValidateOotf");
					for (int step = 0; step <= 32; ++step)
					{
						const double u = static_cast<double>(step) / 32.0;
						const double expected = IndependentBernstein(u, m > 0 ? anchors : nullptr, m);
						const double actual = Hdr10PlusCurve::EvaluateBezier(u, m > 0 ? anchors : nullptr, m);
						Assert::AreEqual(expected, actual, 1e-12, L"EvaluateBezier must match direct Bernstein polynomial");
					}

					// At D == T = 400 on S = 4000, MapNits must match independent linear-luminance OOTF!
					const Hdr10PlusCurve::Curve linCurve = Hdr10PlusCurve::Build(0.0, 4000.0, &ootf, 0.0, 400.0);
					Assert::IsTrue(linCurve.usedTransmittedOotf);
					Assert::IsTrue(linCurve.metadataValid);
					double fAnchors[15] = {};
					for (uint8_t i = 0; i < m; ++i)
						fAnchors[i] = static_cast<double>(ootf.anchors[i]);
					for (int step = 0; step <= 64; ++step)
					{
						const double x = static_cast<double>(step) / 64.0;
						const double L = x * 4000.0;
						const double expectedY = (x < static_cast<double>(ootf.kneeX))
							? (static_cast<double>(ootf.kneeY) / static_cast<double>(ootf.kneeX)) * x
							: static_cast<double>(ootf.kneeY) + (1.0 - static_cast<double>(ootf.kneeY)) *
								IndependentBernstein(
									(x - static_cast<double>(ootf.kneeX)) / (1.0 - static_cast<double>(ootf.kneeX)),
									m > 0 ? fAnchors : nullptr, m);
						Assert::AreEqual(400.0 * expectedY, linCurve.MapNits(L), 1e-10,
							L"MapNits at D==T must match independent linear-luminance Bernstein OOTF");
					}

					// Verify Hdr10PlusCurve::Function() via pl_tone_map_generate in PL_HDR_NITS matches MapNits.
					pl_tone_map_params tm{};
					tm.function = &Hdr10PlusCurve::Function();
					tm.input_scaling = PL_HDR_NITS;
					tm.output_scaling = PL_HDR_NITS;
					tm.lut_size = 65;
					tm.input_min = 0.0f;
					tm.input_max = 4000.0f;
					tm.output_min = 0.0f;
					tm.output_max = 400.0f;
					tm.hdr.scene_max[0] = tm.hdr.scene_max[1] = tm.hdr.scene_max[2] = 4000.0f;
					tm.hdr.ootf.target_luma = ootf.targetLuma;
					tm.hdr.ootf.knee_x = ootf.kneeX;
					tm.hdr.ootf.knee_y = ootf.kneeY;
					tm.hdr.ootf.num_anchors = ootf.numAnchors;
					for (uint8_t i = 0; i < m; ++i)
						tm.hdr.ootf.anchors[i] = ootf.anchors[i];
					std::vector<float> lut(tm.lut_size, 0.0f);
					pl_tone_map_generate(lut.data(), &tm);
					for (size_t i = 0; i < tm.lut_size; ++i)
					{
						const double L = 4000.0 * static_cast<double>(i) / static_cast<double>(tm.lut_size - 1);
						Assert::AreEqual(linCurve.MapNits(L), static_cast<double>(lut[i]), 1e-3,
							L"Hdr10PlusCurve::Function() PL_HDR_NITS LUT must match linear MapNits");
					}
				}
			}

			// CRIT-1 exact linear-luminance shadow-preservation cases (with PQ-domain negative control!):
			//   1. 1000 -> 400 nit (D == T = 400, knee_x = 0.20, knee_y = 0.50): MapNits(1.15) == 1.15 nits!
			//   2. 4000 -> 400 nit (D == T = 400, knee_x = 0.025, knee_y = 0.25): MapNits(0.036) == 0.036 nits!
			{
				SceneHdr10PlusOotf ootf1000;
				ootf1000.present = true;
				ootf1000.targetLuma = 400.0f;
				ootf1000.kneeX = 0.20f;
				ootf1000.kneeY = 0.50f;
				ootf1000.numAnchors = 5u;
				ootf1000.anchors[0] = 0.62f;
				ootf1000.anchors[1] = 0.74f;
				ootf1000.anchors[2] = 0.84f;
				ootf1000.anchors[3] = 0.92f;
				ootf1000.anchors[4] = 0.97f;
				const Hdr10PlusCurve::Curve c1000 = Hdr10PlusCurve::Build(0.0, 1000.0, &ootf1000, 0.0, 400.0);
				// FP32 kneeX = 0.20f introduces ~1.7e-8 nits quantization rounding (~3e-9 in kneeX); 1e-6 tolerance stays >1e7x below the PQ bug.
				Assert::AreEqual(1.15, c1000.MapNits(1.15), 1e-6,
					L"CRIT-1: 1000->400 (knee 0.20, 0.50) must preserve 1.15 nits in linear luminance");
				Assert::AreEqual(DvMath::PqFromNits(1.15), c1000.MapPq(DvMath::PqFromNits(1.15)), 1e-6);
				// Negative control: applying the exact same knee in PQ domain lifts 1.15 nits to ~16.60 nits!
				const double pqBug1000 = DvMath::NitsFromPq(
					(0.50 / 0.20) * (DvMath::PqFromNits(1.15) / DvMath::PqFromNits(1000.0)) * DvMath::PqFromNits(400.0));
				Assert::IsTrue(pqBug1000 > 15.0 && pqBug1000 < 18.0,
					L"Negative control: broken PQ-domain OOTF lifts 1.15 nits to ~16.6 nits");

				SceneHdr10PlusOotf ootf4000;
				ootf4000.present = true;
				ootf4000.targetLuma = 400.0f;
				ootf4000.kneeX = 0.025f;
				ootf4000.kneeY = 0.25f;
				ootf4000.numAnchors = 5u;
				ootf4000.anchors[0] = 0.45f;
				ootf4000.anchors[1] = 0.65f;
				ootf4000.anchors[2] = 0.80f;
				ootf4000.anchors[3] = 0.90f;
				ootf4000.anchors[4] = 0.96f;
				const Hdr10PlusCurve::Curve c4000 = Hdr10PlusCurve::Build(0.0, 4000.0, &ootf4000, 0.0, 400.0);
				Assert::AreEqual(0.036, c4000.MapNits(0.036), 1e-6,
					L"CRIT-1: 4000->400 (knee 0.025, 0.25) must preserve 0.036 nits in linear luminance");
				const double pqBug4000 = DvMath::NitsFromPq(
					(0.25 / 0.025) * (DvMath::PqFromNits(0.036) / DvMath::PqFromNits(4000.0)) * DvMath::PqFromNits(400.0));
				Assert::IsTrue(pqBug4000 > 1.5,
					L"Negative control: broken PQ-domain OOTF lifts 0.036 nits to ~2.09 nits");

				// HIGH-3: sceneMinNits > 0 && displayMinNits == 0 must NOT crush (0, sceneMinNits) flat to 0.0!
				const Hdr10PlusCurve::Curve infiniteBlack = Hdr10PlusCurve::Build(0.05, 4000.0, &ootf4000, 0.0, 400.0);
				const double n1 = infiniteBlack.MapNits(0.005);
				const double n2 = infiniteBlack.MapNits(0.015);
				const double n3 = infiniteBlack.MapNits(0.035);
				const double n4 = infiniteBlack.MapNits(0.05);
				Assert::IsTrue(n1 > 0.0 && n1 < n2 && n2 < n3 && n3 < n4,
					L"sceneMinNits > 0 with displayMinNits == 0 must preserve strictly increasing shadow detail in (0, sceneMinNits)");

				// HIGH-3: C1-smooth knee adaptation under D < T (4000 -> T=400 adapted down to D=100).
				SceneHdr10PlusOotf c1Ootf;
				c1Ootf.present = true;
				c1Ootf.targetLuma = 400.0f;
				c1Ootf.kneeX = 0.05f;
				c1Ootf.kneeY = 0.20f;
				c1Ootf.numAnchors = 5u;
				// Exact C1 first anchor at D == T: (ky / kx) * (1 - kx) / (degree * (1 - ky)) = 0.791667.
				c1Ootf.anchors[0] = static_cast<float>((0.20 / 0.05) * (1.0 - 0.05) / (6.0 * (1.0 - 0.20)));
				c1Ootf.anchors[1] = 0.85f;
				c1Ootf.anchors[2] = 0.90f;
				c1Ootf.anchors[3] = 0.94f;
				c1Ootf.anchors[4] = 0.98f;
				const Hdr10PlusCurve::Curve adaptedDim = Hdr10PlusCurve::Build(0.0, 4000.0, &c1Ootf, 0.0, 100.0);
				Assert::IsTrue(adaptedDim.kneeX > 0.0 && adaptedDim.kneeX < 1.0);
				const double eps = 1e-6;
				const double fAtKnee = adaptedDim.EvaluateOotf(adaptedDim.kneeX);
				const double leftSlope = (fAtKnee - adaptedDim.EvaluateOotf(adaptedDim.kneeX - eps)) / eps;
				const double rightSlope = (adaptedDim.EvaluateOotf(adaptedDim.kneeX + eps) - fAtKnee) / eps;
				Assert::IsTrue(leftSlope > 0.0 && rightSlope > 0.0, L"Both knee slopes must be strictly positive");
				const double slopeRatio = rightSlope / leftSlope;
				Assert::IsTrue(slopeRatio >= 0.85 && slopeRatio <= 1.15,
					(L"D < T adapted knee must remain C1-smooth (rightSlope/leftSlope=" + std::to_wstring(slopeRatio) + L")").c_str());
			}

			const HDRData master4000 = Bt2020Master(4000.0, 0.005, 4000.0, 400.0);
			const SceneDescriptor staticBase = SceneDescriptorParsers::FromStaticHdr(&master4000);

			// Bright 4000-nit scene with realistic linear-luminance ST 2094-40 OOTF (T=400 nits,
			// 1:1 linear preservation up to 100 nits: knee_x = 0.025, knee_y = 0.25, 9 Bezier anchors).
			Hdr10PlusMetadata brightMeta;
			brightMeta.valid = true;
			brightMeta.numWindows = 1u;
			brightMeta.targetedSystemDisplayMaximumLuminance = 400.0;
			brightMeta.sceneMaxNits[0] = brightMeta.sceneMaxNits[1] = brightMeta.sceneMaxNits[2] = 4000.0;
			brightMeta.maxScl[0] = brightMeta.maxScl[1] = brightMeta.maxScl[2] = 0.4;
			brightMeta.sceneAvgNits = 800.0;
			brightMeta.averageMaxRgb = 0.08;
			brightMeta.toneMapping = true;
			brightMeta.kneePointX = 0.025;
			brightMeta.kneePointY = 0.25;
			brightMeta.numBezierAnchors = 9u;
			const double brightAnchors[9] = { 0.42, 0.56, 0.67, 0.76, 0.83, 0.89, 0.94, 0.97, 0.99 };
			for (int i = 0; i < 9; ++i)
				brightMeta.bezierAnchors[i] = brightAnchors[i];

			// Dark 400-nit scene on the exact same 4000-nit mastering stream (T=100 nits,
			// 1:1 linear preservation up to 50 nits: knee_x = 0.125, knee_y = 0.50, 5 Bezier anchors).
			Hdr10PlusMetadata darkMeta;
			darkMeta.valid = true;
			darkMeta.numWindows = 1u;
			darkMeta.targetedSystemDisplayMaximumLuminance = 100.0;
			darkMeta.sceneMaxNits[0] = darkMeta.sceneMaxNits[1] = darkMeta.sceneMaxNits[2] = 400.0;
			darkMeta.maxScl[0] = darkMeta.maxScl[1] = darkMeta.maxScl[2] = 0.04;
			darkMeta.sceneAvgNits = 50.0;
			darkMeta.averageMaxRgb = 0.005;
			darkMeta.toneMapping = true;
			darkMeta.kneePointX = 0.125;
			darkMeta.kneePointY = 0.50;
			darkMeta.numBezierAnchors = 5u;
			const double darkAnchors[5] = { 0.68, 0.78, 0.86, 0.92, 0.97 };
			for (int i = 0; i < 5; ++i)
				darkMeta.bezierAnchors[i] = darkAnchors[i];

			const SceneDescriptor brightScene = SceneDescriptorParsers::FromHdr10Plus(brightMeta, staticBase);
			const SceneDescriptor darkScene = SceneDescriptorParsers::FromHdr10Plus(darkMeta, staticBase);

			const Hdr10PlusCurve::Curve brightOn100 = Hdr10PlusCurve::ForScene(brightScene, 0.005, 100.0);
			const Hdr10PlusCurve::Curve brightOn400 = Hdr10PlusCurve::ForScene(brightScene, 0.005, 400.0);
			const Hdr10PlusCurve::Curve brightOn1000 = Hdr10PlusCurve::ForScene(brightScene, 0.005, 1000.0);
			const Hdr10PlusCurve::Curve darkOn100 = Hdr10PlusCurve::ForScene(darkScene, 0.005, 100.0);
			const Hdr10PlusCurve::Curve darkOn1000 = Hdr10PlusCurve::ForScene(darkScene, 0.005, 1000.0);
			const Hdr10PlusCurve::Curve darkOn400 = Hdr10PlusCurve::ForScene(darkScene, 0.005, 400.0);

			auto verifyMonotonicAndBoundaries = [](const Hdr10PlusCurve::Curve& c, const wchar_t* label)
			{
				Assert::IsTrue(c.metadataValid, label);
				Assert::IsTrue(c.diagnosticReason.empty(), label);
				Assert::AreEqual(0.0, c.EvaluateOotf(0.0), 0.0, label);
				Assert::AreEqual(1.0, c.EvaluateOotf(1.0), 0.0, label);
				Assert::AreEqual(c.tMin, c.MapPq(c.sMin), 1e-9, label);
				Assert::AreEqual(c.tMax, c.MapPq(c.sMax), 1e-9, label);

				double prevOotf = -1.0;
				double prevPq = -1.0;
				for (int code = 0; code < 4096; ++code)
				{
					const double u = static_cast<double>(code) / 4095.0;
					const double o = c.EvaluateOotf(u);
					Assert::IsTrue(std::isfinite(o), label);
					if (code > 0)
						Assert::IsTrue(o >= prevOotf, label);
					prevOotf = o;

					const double m = c.MapPq(u);
					Assert::IsTrue(std::isfinite(m), label);
					if (code > 0)
						Assert::IsTrue(m >= prevPq, label);
					prevPq = m;
				}
				// Strict growth across the active range (no degenerate flat curve).
				Assert::IsTrue(c.MapPq(0.5 * (c.sMin + c.sMax)) > c.tMin, label);
				Assert::IsTrue(c.MapPq(0.5 * (c.sMin + c.sMax)) < c.tMax, label);
			};

			Assert::IsFalse(brightOn100.identity);
			Assert::IsFalse(brightOn400.identity);
			Assert::IsFalse(brightOn1000.identity);
			Assert::IsFalse(darkOn100.identity);
			Assert::IsTrue(brightOn100.usedTransmittedOotf);
			Assert::IsTrue(brightOn1000.usedTransmittedOotf);
			verifyMonotonicAndBoundaries(brightOn100, L"brightOn100");
			verifyMonotonicAndBoundaries(brightOn400, L"brightOn400");
			verifyMonotonicAndBoundaries(brightOn1000, L"brightOn1000");
			verifyMonotonicAndBoundaries(darkOn100, L"darkOn100");

			// Exact Basis OOTF parity when displayPeak == authoredTarget (400 nits).
			// Match SceneHdr10PlusOotf's float storage precision explicitly.
			const double kx400 = static_cast<double>(static_cast<float>(brightMeta.kneePointX));
			const double ky400 = static_cast<double>(static_cast<float>(brightMeta.kneePointY));
			double a400[9] = {};
			for (int i = 0; i < 9; ++i)
				a400[i] = static_cast<double>(static_cast<float>(brightAnchors[i]));
			for (int step = 0; step <= 64; ++step)
			{
				const double x = static_cast<double>(step) / 64.0;
				const double expected = (x < kx400)
					? (ky400 / kx400) * x
					: ky400 + (1.0 - ky400) *
						IndependentBernstein((x - kx400) / (1.0 - kx400), a400, 9u);
				Assert::AreEqual(expected, brightOn400.EvaluateOotf(x), 1e-12,
					L"At displayPeak == authoredTarget, OOTF must match authored ST 2094-40 Basis OOTF");
			}

			// Target-display adaptivity: 1000-nit mastering display preserves more highlight luminance
			// than 400-nit target, which in turn preserves more than 100-nit projector.
			const double mid50Pq = DvMath::PqFromNits(50.0);
			const double mid100Pq = DvMath::PqFromNits(100.0);
			const double hi300Pq = DvMath::PqFromNits(300.0);
			Assert::IsTrue(brightOn1000.MapPq(hi300Pq) > brightOn400.MapPq(hi300Pq),
				L"1000-nit display must map 300-nit highlight higher than 400-nit target");
			Assert::IsTrue(brightOn400.MapPq(mid100Pq) > brightOn100.MapPq(mid100Pq),
				L"400-nit display must map 100-nit midtone higher than 100-nit projector");
			Assert::IsTrue(brightOn1000.MapNits(300.0) > brightOn400.MapNits(300.0));
			Assert::IsTrue(brightOn400.MapNits(100.0) > brightOn100.MapNits(100.0));

			// Scene-peak adaptivity on 100-nit projector: 4000-nit bright scene lowers gain vs 400-nit dark scene.
			Assert::IsTrue(brightOn100.MapPq(mid50Pq) < darkOn100.MapPq(mid50Pq),
				L"Brighter 4000-nit scene must lower gain on 50-nit midtone vs 400-nit dark scene");
			Assert::IsTrue(brightOn100.MapPq(mid100Pq) < darkOn100.MapPq(mid100Pq),
				L"Brighter 4000-nit scene must lower gain on 100-nit midtone vs 400-nit dark scene");

			// Identity guarantee when displayPeak >= sceneMax (both strictly greater and exact equality).
			Assert::IsTrue(darkOn1000.identity, L"1000-nit display >= 400-nit scene must be exact identity");
			Assert::IsTrue(darkOn400.identity, L"400-nit display == 400-nit scene must be exact identity");
			for (int code = 0; code < 4096; ++code)
			{
				const double pq = static_cast<double>(code) / 4095.0;
				Assert::AreEqual(pq, darkOn1000.MapPq(pq), 0.0, L"Identity curve must leave all 4096 PQ codes bit-exact");
				Assert::AreEqual(pq, darkOn400.MapPq(pq), 0.0, L"Boundary identity curve must leave all 4096 PQ codes bit-exact");
			}

			// BTB (< 0) and WTW (> sMax, > 1.0) smooth preservation without hard clipping.
			for (const Hdr10PlusCurve::Curve* cp : { &brightOn100, &brightOn1000, &darkOn100 })
			{
				const Hdr10PlusCurve::Curve& c = *cp;
				const double btbFar = c.MapPq(-0.10);
				const double btbMid = c.MapPq(-0.05);
				const double btbNear = c.MapPq(-0.01);
				const double atZero = c.MapPq(0.0);
				Assert::IsTrue(std::isfinite(btbFar) && btbFar < btbMid && btbMid < btbNear && btbNear < atZero,
					L"BTB excursions must remain strictly ordered below zero (not clipped)");
				Assert::IsTrue(btbMid < 0.0, L"Negative BTB PQ input must stay negative");
				Assert::IsTrue(c.MapNits(-5.0) < 0.0, L"Negative BTB nits must preserve sign");

				const double atPeak = c.MapPq(c.sMax);
				const double wtw1 = c.MapPq(c.sMax + 0.03);
				const double wtw2 = c.MapPq(c.sMax + 0.08);
				const double wtwAboveOne = c.MapPq(1.06);
				Assert::IsTrue(std::isfinite(wtw1) && std::isfinite(wtw2) && std::isfinite(wtwAboveOne),
					L"WTW excursions must remain finite");
				Assert::IsTrue(atPeak < wtw1 && wtw1 < wtw2,
					L"WTW excursions above sceneMax must remain strictly increasing (not clipped to tMax)");
				Assert::IsTrue(c.MapPq(1.0) < wtwAboveOne,
					L"WTW excursions above 1.0 must remain strictly increasing (not clipped)");
			}

			// Non-monotonic Bezier control points must be rejected visibly (metadataValid == false + reason)
			// while still yielding a monotonic fallback curve.
			{
				SceneHdr10PlusOotf badOotf;
				badOotf.present = true;
				badOotf.monotonic = true; // intentionally lie so Build/ValidateOotf must independently verify order!
				badOotf.targetLuma = 400.0f;
				badOotf.kneeX = 0.20f;
				badOotf.kneeY = 0.25f;
				badOotf.numAnchors = 4u;
				badOotf.anchors[0] = 0.30f;
				badOotf.anchors[1] = 0.70f;
				badOotf.anchors[2] = 0.45f; // non-monotonic drop!
				badOotf.anchors[3] = 0.85f;

				std::string reason;
				Assert::IsFalse(Hdr10PlusCurve::ValidateOotf(badOotf, &reason),
					L"ValidateOotf must reject non-monotonic control points even when monotonic flag was spoofed true");
				Assert::IsFalse(reason.empty());

				const Hdr10PlusCurve::Curve rejected = Hdr10PlusCurve::Build(0.005, 4000.0, &badOotf, 0.005, 100.0);
				Assert::IsFalse(rejected.metadataValid, L"Non-monotonic OOTF must set metadataValid == false");
				Assert::IsFalse(rejected.diagnosticReason.empty(), L"Non-monotonic OOTF must provide diagnostic reason");
				Assert::IsFalse(rejected.usedTransmittedOotf, L"Non-monotonic OOTF must not be applied raw");
				double prev = -1.0;
				for (int code = 0; code < 4096; ++code)
				{
					const double v = rejected.MapPq(static_cast<double>(code) / 4095.0);
					Assert::IsTrue(std::isfinite(v));
					if (code > 0)
						Assert::IsTrue(v >= prev, L"Fallback curve after OOTF rejection must remain monotonic");
					prev = v;
				}

				// Boundary malformed knees (kneeX == 1 && kneeY < 1, kneeX == 0 && kneeY > 0) also rejected visibly.
				SceneHdr10PlusOotf badKneeOne;
				badKneeOne.present = true;
				badKneeOne.targetLuma = 400.0f;
				badKneeOne.kneeX = 1.0f;
				badKneeOne.kneeY = 0.75f;
				Assert::IsFalse(Hdr10PlusCurve::ValidateOotf(badKneeOne, &reason),
					L"ValidateOotf must reject kneeX == 1 && kneeY < 1");
				const Hdr10PlusCurve::Curve rejectedK1 = Hdr10PlusCurve::Build(0.005, 4000.0, &badKneeOne, 0.005, 100.0);
				Assert::IsFalse(rejectedK1.metadataValid);
				Assert::IsFalse(rejectedK1.diagnosticReason.empty());

				SceneHdr10PlusOotf badKneeZero;
				badKneeZero.present = true;
				badKneeZero.targetLuma = 400.0f;
				badKneeZero.kneeX = 0.0f;
				badKneeZero.kneeY = 0.25f;
				Assert::IsFalse(Hdr10PlusCurve::ValidateOotf(badKneeZero, &reason),
					L"ValidateOotf must reject kneeX == 0 && kneeY > 0");
				const Hdr10PlusCurve::Curve rejectedK0 = Hdr10PlusCurve::Build(0.005, 4000.0, &badKneeZero, 0.005, 100.0);
				Assert::IsFalse(rejectedK0.metadataValid);
				Assert::IsFalse(rejectedK0.diagnosticReason.empty());
			}

			// Mandatory in-test negative control: static HDR10 (same 4000-nit mastering info, no dynamic
			// scene_max/Bezier) maps the 400-nit dark scene IDENTICALLY to the 4000-nit bright scene,
			// over-darkening the 400-nit dark scene relative to dynamic HDR10+.
			const Hdr10PlusCurve::Curve staticForDark = Hdr10PlusCurve::ForScene(staticBase, 0.005, 100.0);
			const Hdr10PlusCurve::Curve staticForBright = Hdr10PlusCurve::ForScene(staticBase, 0.005, 100.0);
			double maxStaticDiff = 0.0;
			for (int code = 0; code < 4096; ++code)
			{
				const double pq = static_cast<double>(code) / 4095.0;
				maxStaticDiff = (std::max)(maxStaticDiff, std::fabs(staticForDark.MapPq(pq) - staticForBright.MapPq(pq)));
			}
			Assert::AreEqual(0.0, maxStaticDiff, 0.0,
				L"Negative control: static HDR10 cannot distinguish 400-nit dark scene from 4000-nit bright scene");
			Assert::IsTrue(darkOn100.MapPq(mid100Pq) > staticForDark.MapPq(mid100Pq) + 0.01,
				L"Negative control: static HDR10 over-darkens 400-nit dark scene compared to dynamic HDR10+");
			Assert::IsTrue(darkOn100.MapNits(100.0) > staticForDark.MapNits(100.0) + 10.0,
				L"Negative control: static HDR10 loses > 10 nits on 100-nit midtone of 400-nit dark scene");
		}

		// Blueprint 4.5 Contract #4:
		// Rate-independent fast-attack / slow-release DTM fallback at BOTH 24000/1001 Hz and 60000/1001 Hz:
		//   - Step 200 -> 2000 nits reaches >= 90% within 0.15 s at BOTH rates.
		//   - Decay 2000 -> 200 nits is slow (no pumping on transient dips).
		//   - Immediate 1-frame snap on U7 confirmedCut.
		//   - Non-empty visible fallback status (distinguishing absent vs dropped mid-stream vs cut snap).
		// Negative controls on exact same inputs:
		//   - Without cut snap, post-cut dark scene stays over-dimmed for > 0.5 s.
		//   - Symmetric slow-attack envelope misses bright jump for > 0.5 s.
		TEST_METHOD(DtmFallbackFastAttackSlowReleaseAndCutSnap)
		{
			const double rates[2] = { 24000.0 / 1001.0, 60000.0 / 1001.0 };
			double attackFracAt100Ms[2] = {};

			for (int r = 0; r < 2; ++r)
			{
				const double fps = rates[r];
				Hdr10PlusDtmFallback::Tracker tracker;

				// Seed at 200 nits (avg 40 nits).
				const auto& s0 = tracker.StepFallback(200.0, 40.0, fps, false);
				Assert::IsTrue(s0.active);
				Assert::IsFalse(s0.droppedMidStream);
				Assert::AreEqual(200.0, s0.trackedPeakNits, 1e-12);
				Assert::IsFalse(s0.statusText.empty(), L"Fallback status must never be empty");

				// Step 200 -> 2000 nits: must reach >= 90% (>= 1820 nits) within 0.15 s at BOTH rates!
				const int frames150Ms = static_cast<int>(std::ceil(0.15 * fps));
				const int frames100Ms = static_cast<int>(std::lround(0.10 * fps));
				double peakAt100Ms = 0.0;
				double peakAt150Ms = 0.0;
				for (int f = 1; f <= frames150Ms; ++f)
				{
					const auto& st = tracker.StepFallback(2000.0, 400.0, fps, false);
					Assert::IsTrue(st.active);
					Assert::IsFalse(st.snappedOnCut);
					Assert::IsFalse(st.statusText.empty());
					if (f == frames100Ms)
						peakAt100Ms = st.trackedPeakNits;
					if (f == frames150Ms)
						peakAt150Ms = st.trackedPeakNits;
				}
				const double ninetyPctTarget = 200.0 + 0.90 * (2000.0 - 200.0); // 1820.0 nits
				Assert::IsTrue(peakAt150Ms >= ninetyPctTarget,
					(L"Fast attack must reach >= 90% (1820 nits) within 0.15 s; got " + std::to_wstring(peakAt150Ms)).c_str());

				// Verify rate-independent agreement with exact continuous-time exponential law 1 - exp(-T / tau_attack).
				const double actualElapsed = static_cast<double>(frames100Ms) / fps;
				const double expectedFrac = 1.0 - std::exp(-actualElapsed / tracker.Parameters().tauAttackSeconds);
				const double actualFrac = (peakAt100Ms - 200.0) / (2000.0 - 200.0);
				Assert::AreEqual(expectedFrac, actualFrac, 1e-9,
					L"Fast attack must follow exact continuous-time rate-independent OnePole law");
				attackFracAt100Ms[r] = actualFrac;

				// Settle at 2000 nits, then step down 2000 -> 200 nits (no cut): release must be slow (no pumping).
				tracker.Reset();
				tracker.StepFallback(2000.0, 400.0, fps, false);
				double peakAfter150MsRelease = 2000.0;
				for (int f = 1; f <= frames150Ms; ++f)
					peakAfter150MsRelease = tracker.StepFallback(200.0, 40.0, fps, false).trackedPeakNits;
				const double releaseDropFrac = (2000.0 - peakAfter150MsRelease) / (2000.0 - 200.0);
				Assert::IsTrue(releaseDropFrac < 0.15,
					L"Slow release must drop < 15% over 0.15 s to prevent brightness pumping");

				// Immediate 1-frame snap on U7 confirmedCut (2000 -> 200 nits).
				tracker.Reset();
				tracker.StepFallback(2000.0, 400.0, fps, false);
				const auto& snapped = tracker.StepFallback(200.0, 40.0, fps, true);
				Assert::AreEqual(200.0, snapped.trackedPeakNits, 1e-12, L"U7 confirmedCut must snap peak in 1 frame");
				Assert::AreEqual(40.0, snapped.trackedAvgNits, 1e-12, L"U7 confirmedCut must snap avg in 1 frame");
				Assert::IsTrue(snapped.snappedOnCut, L"snappedOnCut must be latched on the cut frame");
				Assert::AreEqual<uint64_t>(1ull, snapped.cutSnaps);
				Assert::IsTrue(snapped.statusText.find("cut snap") != std::string::npos,
					L"Visible fallback status must report cut snap");
				const auto& postCut = tracker.StepFallback(200.0, 40.0, fps, false);
				Assert::IsFalse(postCut.snappedOnCut, L"snappedOnCut must clear on the frame after the cut");
				Assert::AreEqual<uint64_t>(1ull, postCut.cutSnaps);

				// Mandatory Negative Control A (no cut snap): on the EXACT same 2000 -> 200 post-cut sequence
				// with confirmedCut == false, post-cut dark scene stays severely over-dimmed for > 0.5 s.
				Hdr10PlusDtmFallback::Tracker noCutSnap;
				noCutSnap.StepFallback(2000.0, 400.0, fps, false);
				const int frames550Ms = static_cast<int>(std::ceil(0.55 * fps));
				double noSnapPeakAfterHalfSec = 2000.0;
				for (int f = 1; f <= frames550Ms; ++f)
					noSnapPeakAfterHalfSec = noCutSnap.StepFallback(200.0, 40.0, fps, false).trackedPeakNits;
				Assert::IsTrue(noSnapPeakAfterHalfSec > 1200.0,
					L"Negative control A: without cut snap, post-cut dark scene stays over-dimmed (> 1200 nits) past 0.5 s");

				// Mandatory Negative Control B (symmetric slow-attack envelope): on the EXACT same 200 -> 2000
				// bright jump, tau_attack == tau_release (1.5 s) misses the bright jump for > 0.5 s!
				Hdr10PlusDtmFallback::Params symmetricSlow;
				symmetricSlow.tauAttackSeconds = Hdr10PlusDtmFallback::kDefaultTauReleaseSeconds;
				symmetricSlow.tauReleaseSeconds = Hdr10PlusDtmFallback::kDefaultTauReleaseSeconds;
				Hdr10PlusDtmFallback::Tracker slowAttack(symmetricSlow);
				slowAttack.StepFallback(200.0, 40.0, fps, false);
				double slowPeakAfterHalfSec = 200.0;
				for (int f = 1; f <= frames550Ms; ++f)
					slowPeakAfterHalfSec = slowAttack.StepFallback(2000.0, 400.0, fps, false).trackedPeakNits;
				Assert::IsTrue(slowPeakAfterHalfSec < 900.0,
					L"Negative control B: symmetric slow-attack misses 200->2000 jump (< 900 nits) even after 0.55 s");
			}

			// Cross-rate consistency check: 23.976 Hz and 59.94 Hz responses at ~0.10 s must stay closely matched
			// (difference strictly bounded by half-frame quantization at 23.976 Hz).
			Assert::IsTrue(std::fabs(attackFracAt100Ms[0] - attackFracAt100Ms[1]) < 0.06,
				L"Fast-attack response at 0.10 s must be rate-independent between 23.976 Hz and 59.94 Hz");

			// Mid-stream dynamic metadata drop visibility + ToMeasuredScene bridge + invalid-peak resilience.
			{
				Hdr10PlusDtmFallback::Tracker midDrop;
				midDrop.OnDynamicMetadataPresent(1500.0, 220.0);
				Assert::IsFalse(midDrop.Current().active);
				Assert::IsTrue(midDrop.Current().statusText.empty());

				const auto& dropped = midDrop.StepFallback(1500.0, 220.0, 24000.0 / 1001.0, false);
				Assert::IsTrue(dropped.active);
				Assert::IsTrue(dropped.droppedMidStream, L"Must flag droppedMidStream after prior dynamic metadata");
				Assert::IsTrue(dropped.statusText.find("dropped") != std::string::npos,
					L"Visible status must indicate mid-stream metadata drop");

				const HDRData master = Bt2020Master(4000.0, 0.005, 4000.0, 400.0);
				const SceneDescriptor staticBase = SceneDescriptorParsers::FromStaticHdr(&master);
				const SceneDescriptor measured = midDrop.ToMeasuredScene(staticBase);
				Assert::IsTrue(measured.source == SceneMetadataSource::Measured);
				Assert::IsTrue(measured.valid);
				Assert::AreEqual(1500.0f, measured.sceneMax.nits, 1e-3f);
				Assert::AreEqual(4000.0f, measured.mastering.peak.nits, 1e-3f);

				// HIGH-1: Wire ToMeasuredScene through MappingPolicies::ToLibplaceboHdrMetadata with
				// useMeasuredDtmFallback = true -> populates max_pq_y / avg_pq_y for libplacebo CIE_Y;
				// negative control with legacy useMeasuredDtmFallback = false leaves max_pq_y == 0.0f.
				const DisplayProfile display;
				MappingPolicy dtmPolicy = MappingPolicies::Default();
				dtmPolicy.useMeasuredDtmFallback = true;
				const pl_hdr_metadata plMeasured = MappingPolicies::ToLibplaceboHdrMetadata(measured, display, dtmPolicy);
				Assert::IsTrue(plMeasured.max_pq_y > 0.0f && plMeasured.avg_pq_y > 0.0f,
					L"useMeasuredDtmFallback == true must populate max_pq_y and avg_pq_y");
				Assert::IsTrue(MappingPolicies::SameFloatBits(plMeasured.max_pq_y, measured.sceneMax.pq));
				Assert::IsTrue(MappingPolicies::SameFloatBits(plMeasured.avg_pq_y, measured.sceneAvg.pq));
				Assert::IsTrue(pl_hdr_metadata_contains(&plMeasured, PL_HDR_METADATA_CIE_Y),
					L"Measured DTM fallback metadata must satisfy PL_HDR_METADATA_CIE_Y");

				// Dark measured frame (avg == 0, peak > 0) floors avg_pq_y to PL_COLOR_HDR_BLACK.
				Hdr10PlusDtmFallback::Tracker darkMeasured;
				darkMeasured.StepFallback(600.0, 0.0, 24000.0 / 1001.0, false);
				const pl_hdr_metadata plDarkMeasured = MappingPolicies::ToLibplaceboHdrMetadata(
					darkMeasured.ToMeasuredScene(staticBase), display, dtmPolicy);
				Assert::IsTrue(plDarkMeasured.max_pq_y > 0.0f);
				Assert::IsTrue(MappingPolicies::SameFloatBits(plDarkMeasured.avg_pq_y, PL_COLOR_HDR_BLACK));
				Assert::IsTrue(pl_hdr_metadata_contains(&plDarkMeasured, PL_HDR_METADATA_CIE_Y));

				// Negative control: legacy useMeasuredDtmFallback == false keeps max_pq_y / avg_pq_y zero!
				MappingPolicy legacyPolicy = MappingPolicies::Default();
				legacyPolicy.useMeasuredStats = true;
				legacyPolicy.useMeasuredDtmFallback = false;
				const pl_hdr_metadata plLegacy = MappingPolicies::ToLibplaceboHdrMetadata(measured, display, legacyPolicy);
				Assert::IsTrue(MappingPolicies::SameFloatBits(plLegacy.max_pq_y, 0.0f),
					L"Negative control: legacy useMeasuredDtmFallback == false must leave max_pq_y == 0.0f");
				Assert::IsTrue(MappingPolicies::SameFloatBits(plLegacy.avg_pq_y, 0.0f),
					L"Negative control: legacy useMeasuredDtmFallback == false must leave avg_pq_y == 0.0f");
				Assert::IsFalse(pl_hdr_metadata_contains(&plLegacy, PL_HDR_METADATA_CIE_Y));

				// NaN / invalid peak must hold last valid envelope visibly (never corrupt to NaN or go silent).
				const auto& held = midDrop.StepFallback(std::numeric_limits<double>::quiet_NaN(), 0.0, 24000.0 / 1001.0, false);
				Assert::IsTrue(std::isfinite(held.trackedPeakNits));
				Assert::AreEqual(1500.0, held.trackedPeakNits, 1e-12);
				Assert::IsFalse(held.statusText.empty());
			}
		}

		// Blueprint 4.5 Contract #5:
		//   - SceneMetadataSource::DvTunnelL1 produces bit-identical pl_hdr_metadata (SameHdrMetadataBits).
		//   - DvHostStage with hdr10PlusEnabled == false produces zero HDR10+ tone-map/status/fallback side effects.
		//   - Negative controls: enabling hdr10PlusEnabled == true on the exact same Frame activates ST 2094-40,
		//     while a DV tunnel frame ignores HDR10+ even if hdr10PlusEnabled == true.
		TEST_METHOD(DvTunnelUnchangedAndOriginalBitIdentical)
		{
			// 5A. DV Tunnel L1 -> pl_hdr_metadata bit-exact parity against pre-HDR10+ specification.
			const HDRData master = Bt2020Master(1000.0, 0.005, 1000.0, 400.0);
			const SceneDescriptor staticBase = SceneDescriptorParsers::FromStaticHdr(&master);
			const DisplayProfile display;
			const MappingPolicy policy = MappingPolicies::Default();

			auto buildReferenceDvHdr = [&](const VpvDolbyVisionMetadata& dm) -> pl_hdr_metadata
			{
				pl_hdr_metadata ref{};
				ref.prim.red.x = static_cast<float>(master.displayPrimaryRedX);
				ref.prim.red.y = static_cast<float>(master.displayPrimaryRedY);
				ref.prim.green.x = static_cast<float>(master.displayPrimaryGreenX);
				ref.prim.green.y = static_cast<float>(master.displayPrimaryGreenY);
				ref.prim.blue.x = static_cast<float>(master.displayPrimaryBlueX);
				ref.prim.blue.y = static_cast<float>(master.displayPrimaryBlueY);
				ref.prim.white.x = static_cast<float>(master.whitePointX);
				ref.prim.white.y = static_cast<float>(master.whitePointY);
				ref.min_luma = static_cast<float>(master.masteringDisplayMinLuminance);
				ref.max_luma = static_cast<float>(master.masteringDisplayMaxLuminance);
				if (dm.valid)
				{
					if (dm.sourceMaxPq > dm.sourceMinPq && dm.sourceMaxPq <= 4095u)
					{
						ref.min_luma = pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NITS, static_cast<float>(dm.sourceMinPq) / 4095.0f);
						ref.max_luma = pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NITS, static_cast<float>(dm.sourceMaxPq) / 4095.0f);
					}
					if (dm.hasSceneMetadata && dm.sceneMaxPq <= 4095u && dm.sceneAvgPq <= 4095u)
					{
						ref.max_pq_y = static_cast<float>(dm.sceneMaxPq) / 4095.0f;
						ref.avg_pq_y = static_cast<float>(dm.sceneAvgPq) / 4095.0f;
					}
				}
				// Note: DV tunnel skips L6 MaxCLL/MaxFALL in libplacebo and leaves HDR10+ fields strictly zero.
				return ref;
			};

			VpvDolbyVisionMetadata dvValid;
			dvValid.valid = true;
			dvValid.sourceMinPq = 62u;
			dvValid.sourceMaxPq = 3696u;
			dvValid.hasSceneMetadata = true;
			dvValid.sceneMinPq = 62u;
			dvValid.sceneAvgPq = 1450u;
			dvValid.sceneMaxPq = 2980u;
			dvValid.hasContentLight = true;
			dvValid.maxCll = 1000u;
			dvValid.maxFall = 400u;

			VpvDolbyVisionMetadata dvNoL1 = dvValid;
			dvNoL1.hasSceneMetadata = false;

			VpvDolbyVisionMetadata dvInvalid = dvValid;
			dvInvalid.valid = false;

			for (const VpvDolbyVisionMetadata& dm : { dvValid, dvNoL1, dvInvalid })
			{
				const SceneDescriptor dvScene = SceneDescriptorParsers::FromDolbyVisionTunnel(dm, staticBase);
				const pl_hdr_metadata actual = MappingPolicies::ToLibplaceboHdrMetadata(dvScene, display, policy);
				const pl_hdr_metadata expected = buildReferenceDvHdr(dm);
				Assert::IsTrue(MappingPolicies::SameHdrMetadataBits(actual, expected),
					L"DvTunnelL1 pl_hdr_metadata must remain bit-identical");
				Assert::IsFalse(pl_hdr_metadata_contains(&actual, PL_HDR_METADATA_HDR10PLUS),
					L"DvTunnelL1 must never populate HDR10+ scene_max/ootf fields");
			}

			// 5B. DvHostStage with hdr10PlusEnabled == false produces zero HDR10+ tone-map/status/fallback side effects.
			Hdr10PlusMetadata plusMeta;
			plusMeta.valid = true;
			plusMeta.numWindows = 1u;
			plusMeta.targetedSystemDisplayMaximumLuminance = 400.0;
			plusMeta.sceneMaxNits[0] = plusMeta.sceneMaxNits[1] = plusMeta.sceneMaxNits[2] = 4000.0;
			plusMeta.maxScl[0] = plusMeta.maxScl[1] = plusMeta.maxScl[2] = 0.4;
			plusMeta.sceneAvgNits = 800.0;
			plusMeta.averageMaxRgb = 0.08;
			plusMeta.toneMapping = true;
			plusMeta.kneePointX = 0.15;
			plusMeta.kneePointY = 0.20;
			plusMeta.numBezierAnchors = 3u;
			plusMeta.bezierAnchors[0] = 0.45;
			plusMeta.bezierAnchors[1] = 0.72;
			plusMeta.bezierAnchors[2] = 0.90;
			const SceneDescriptor hdr10PlusScene = SceneDescriptorParsers::FromHdr10Plus(plusMeta, staticBase);

			// Negative control for 5A: verify SameHdrMetadataBits distinguishes HDR10+ from DV/static.
			const pl_hdr_metadata plPlus = MappingPolicies::ToLibplaceboHdrMetadata(hdr10PlusScene, display, policy);
			const pl_hdr_metadata plDv = MappingPolicies::ToLibplaceboHdrMetadata(
				SceneDescriptorParsers::FromDolbyVisionTunnel(dvValid, staticBase), display, policy);
			Assert::IsFalse(MappingPolicies::SameHdrMetadataBits(plPlus, plDv),
				L"Negative control: SameHdrMetadataBits must detect HDR10+ vs DV metadata");

			HostRegistry regOff;
			DvHostStage stageOff(NoShadersLoader(), regOff.Engage(), regOff.Release());

			pl_color_map_params cmapOff = pl_color_map_default_params;
			cmapOff.tone_mapping_function = &pl_tone_map_bt2390;
			cmapOff.lut_size = 256;

			const std::string modeLibplacebo = "libplacebo";
			const std::string curveBt2390 = "bt.2390";
			const std::string noCompare;
			const pl_frame hdrImage = MakeCpuFrame(false, 0.005f, 4000.0f);
			const pl_frame hdrTarget = MakeCpuTarget(0.005f, 200.0f);
			VideoState videoState;
			CustomHookChain::TemplateValues templates;
			bool trimsWanted = false;
			DvHostStage::ParameterList trimsParams;

			DvHostStage::Frame frameOff{
				modeLibplacebo, false, curveBt2390, noCompare, true,
				hdrImage, hdrTarget, nullptr, 2.2, videoState, nullptr, 1ull,
				true, nullptr, nullptr, &hdr10PlusScene, false
			};
			stageOff.PrepareToneAndTrims(frameOff, cmapOff, templates, trimsWanted, trimsParams);

			Assert::IsTrue(cmapOff.tone_mapping_function == &pl_tone_map_bt2390,
				L"hdr10PlusEnabled == false must not alter tone_mapping_function");
			Assert::AreEqual(256, cmapOff.lut_size,
				L"hdr10PlusEnabled == false must not alter lut_size");
			Assert::IsFalse(stageOff.Hdr10PlusToneRunning(),
				L"hdr10PlusEnabled == false must not run HDR10+ tone mapping");
			Assert::AreEqual(std::string("HDR10+: off"), stageOff.Hdr10PlusStatus(),
				L"hdr10PlusEnabled == false must keep HDR10+ status off");
			Assert::IsTrue(stageOff.LastHdr10PlusCurve().identity,
				L"hdr10PlusEnabled == false must leave LastHdr10PlusCurve untouched (identity)");
			Assert::IsTrue(regOff.engaged.empty(),
				L"hdr10PlusEnabled == false must engage zero fallback entries");

			stageOff.PrepareHdr10PlusDtmFallback(false, false, 1800.0, 300.0, 24000.0 / 1001.0, false);
			Assert::IsFalse(stageOff.Hdr10PlusFallbackState().active);
			Assert::AreEqual<uint64_t>(0ull, stageOff.Hdr10PlusFallbackState().fallbackFrames);
			Assert::IsTrue(regOff.engaged.empty());

			// Mandatory in-test negative control: flipping ONLY hdr10PlusEnabled -> true on the exact same
			// Frame/SceneDescriptor/colorMapParams switches to Hdr10PlusCurve::Function() and populates status!
			HostRegistry regOn;
			DvHostStage stageOn(NoShadersLoader(), regOn.Engage(), regOn.Release());
			pl_color_map_params cmapOn = pl_color_map_default_params;
			cmapOn.tone_mapping_function = &pl_tone_map_bt2390;
			cmapOn.lut_size = 256;

			DvHostStage::Frame frameOn{
				modeLibplacebo, false, curveBt2390, noCompare, true,
				hdrImage, hdrTarget, nullptr, 2.2, videoState, nullptr, 1ull,
				true, nullptr, nullptr, &hdr10PlusScene, true
			};
			stageOn.PrepareToneAndTrims(frameOn, cmapOn, templates, trimsWanted, trimsParams);

			Assert::IsTrue(cmapOn.tone_mapping_function == &Hdr10PlusCurve::Function(),
				L"Negative control: hdr10PlusEnabled == true must switch tone_mapping_function to Hdr10PlusCurve::Function()");
			Assert::IsTrue(cmapOn.tone_mapping_function != &pl_tone_map_st2094_40,
				L"T2-01: hdr10PlusEnabled == true must not leave libplacebo's built-in pl_tone_map_st2094_40 active");
			Assert::AreEqual(
				static_cast<int>(Hdr10PlusCurve::ChooseLutSize(stageOn.LastHdr10PlusCurve()).size),
				cmapOn.lut_size,
				L"T2-01: hdr10PlusEnabled == true must apply ChooseLutSize to cmapOn.lut_size");
			Assert::IsTrue(stageOn.Hdr10PlusToneRunning());
			Assert::IsTrue(stageOn.Hdr10PlusStatus().find("ST 2094-40") != std::string::npos);
			Assert::IsFalse(stageOn.LastHdr10PlusCurve().identity);

			// Turning hdr10PlusEnabled back off must cleanly restore the configured libplacebo curve and status.
			DvHostStage::Frame frameRestored{
				modeLibplacebo, false, curveBt2390, noCompare, true,
				hdrImage, hdrTarget, nullptr, 2.2, videoState, nullptr, 2ull,
				true, nullptr, nullptr, &hdr10PlusScene, false
			};
			stageOn.PrepareToneAndTrims(frameRestored, cmapOn, templates, trimsWanted, trimsParams);
			Assert::IsTrue(cmapOn.tone_mapping_function == &pl_tone_map_bt2390,
				L"Turning hdr10PlusEnabled off must restore the original tone_mapping_function");
			Assert::AreEqual(256, cmapOn.lut_size, L"Turning hdr10PlusEnabled off must restore original lut_size");
			Assert::IsFalse(stageOn.Hdr10PlusToneRunning());
			Assert::AreEqual(std::string("HDR10+: off"), stageOn.Hdr10PlusStatus());

			// DV tunnel priority: a DV tunnel frame must NEVER be hijacked by HDR10+ even if hdr10PlusEnabled == true.
			HostRegistry regDv;
			DvHostStage stageDv(NoShadersLoader(), regDv.Engage(), regDv.Release());
			pl_color_map_params cmapDv = pl_color_map_default_params;
			cmapDv.tone_mapping_function = &pl_tone_map_bt2390;
			const pl_frame dvImage = MakeCpuFrame(true, 0.005f, 1000.0f);
			DvHostStage::Frame frameDv{
				modeLibplacebo, false, curveBt2390, noCompare, true,
				dvImage, hdrTarget, &dvValid, 2.2, videoState, nullptr, 3ull,
				true, nullptr, nullptr, &hdr10PlusScene, true
			};
			stageDv.PrepareToneAndTrims(frameDv, cmapDv, templates, trimsWanted, trimsParams);
			Assert::IsFalse(stageDv.Hdr10PlusToneRunning(),
				L"DV tunnel picture must take precedence over HDR10+");
			Assert::IsTrue(cmapDv.tone_mapping_function == &pl_tone_map_bt2390,
				L"DV tunnel picture in libplacebo mode must keep its configured tone curve");

			// HIGH-1 (CR:CO-C17): peakDetectionEnabled == false keeps measured-peak DTM fallback inactive,
			// AND Hdr10Plus -> Hdr10Static / nullptr transitions clear stale m_hdr10PlusStatus!
			{
				HostRegistry regGate;
				DvHostStage stageGate(NoShadersLoader(), regGate.Engage(), regGate.Release());

				// With peakDetectionEnabled == false, PrepareHdr10PlusDtmFallback must stay completely inactive.
				stageGate.PrepareHdr10PlusDtmFallback(true, false, 1800.0, 300.0, 24000.0 / 1001.0, false, false);
				Assert::IsFalse(stageGate.Hdr10PlusFallbackState().active,
					L"CR:CO-C17: peakDetectionEnabled == false must keep DTM fallback inactive");
				Assert::AreEqual<uint64_t>(0ull, stageGate.Hdr10PlusFallbackState().fallbackFrames);
				Assert::IsFalse(regGate.Has("HDR10+ DTM fallback"));
				Assert::IsFalse(stageGate.ActiveHdr10PlusFallbackScene(staticBase).valid);
				Assert::IsTrue(stageGate.Hdr10PlusStatus().find("peak_detection off") != std::string::npos);

				// Negative control: exact same call with peakDetectionEnabled == true activates DTM fallback!
				stageGate.PrepareHdr10PlusDtmFallback(true, false, 1800.0, 300.0, 24000.0 / 1001.0, false, true);
				Assert::IsTrue(stageGate.Hdr10PlusFallbackState().active,
					L"Negative control: peakDetectionEnabled == true must activate DTM fallback");
				Assert::IsTrue(regGate.Has("HDR10+ DTM fallback"));
				const SceneDescriptor activeFallback = stageGate.ActiveHdr10PlusFallbackScene(staticBase);
				Assert::IsTrue(activeFallback.valid && activeFallback.source == SceneMetadataSource::Measured);
				Assert::AreEqual(1800.0f, activeFallback.sceneMax.nits, 1e-3f);

				// Turning peakDetectionEnabled back off releases the engaged fallback and resets tracker.
				stageGate.PrepareHdr10PlusDtmFallback(true, false, 1800.0, 300.0, 24000.0 / 1001.0, false, false);
				Assert::IsFalse(stageGate.Hdr10PlusFallbackState().active);
				Assert::IsFalse(regGate.Has("HDR10+ DTM fallback"));

				// Hdr10Plus -> Hdr10Static -> Hdr10Plus -> None transitions must clear stale ST 2094-40 status.
				pl_color_map_params cmapTrans = pl_color_map_default_params;
				cmapTrans.tone_mapping_function = &pl_tone_map_bt2390;
				cmapTrans.lut_size = 256;

				DvHostStage::Frame fPlus{
					modeLibplacebo, false, curveBt2390, noCompare, true,
					hdrImage, hdrTarget, nullptr, 2.2, videoState, nullptr, 10ull,
					true, nullptr, nullptr, &hdr10PlusScene, true, true
				};
				stageGate.PrepareToneAndTrims(fPlus, cmapTrans, templates, trimsWanted, trimsParams);
				Assert::IsTrue(stageGate.Hdr10PlusToneRunning());
				Assert::IsTrue(stageGate.Hdr10PlusStatus().find("ST 2094-40") != std::string::npos);

				DvHostStage::Frame fStatic{
					modeLibplacebo, false, curveBt2390, noCompare, true,
					hdrImage, hdrTarget, nullptr, 2.2, videoState, nullptr, 11ull,
					true, nullptr, nullptr, &staticBase, true, true
				};
				stageGate.PrepareToneAndTrims(fStatic, cmapTrans, templates, trimsWanted, trimsParams);
				Assert::IsFalse(stageGate.Hdr10PlusToneRunning(),
					L"Hdr10Plus -> Hdr10Static must stop ST 2094-40 tone mapping");
				Assert::IsTrue(cmapTrans.tone_mapping_function == &pl_tone_map_bt2390);
				Assert::IsTrue(stageGate.LastHdr10PlusCurve().identity);
				Assert::IsTrue(stageGate.Hdr10PlusStatus().find("ST 2094-40") == std::string::npos,
					L"Hdr10Plus -> Hdr10Static must clear stale ST 2094-40 status");

				// Re-enter Hdr10Plus, then transition to nullptr (None) -> also clears stale status.
				DvHostStage::Frame fPlus2{
					modeLibplacebo, false, curveBt2390, noCompare, true,
					hdrImage, hdrTarget, nullptr, 2.2, videoState, nullptr, 12ull,
					true, nullptr, nullptr, &hdr10PlusScene, true, true
				};
				stageGate.PrepareToneAndTrims(fPlus2, cmapTrans, templates, trimsWanted, trimsParams);
				Assert::IsTrue(stageGate.Hdr10PlusToneRunning());

				DvHostStage::Frame fNone{
					modeLibplacebo, false, curveBt2390, noCompare, true,
					hdrImage, hdrTarget, nullptr, 2.2, videoState, nullptr, 13ull,
					true, nullptr, nullptr, nullptr, true, true
				};
				stageGate.PrepareToneAndTrims(fNone, cmapTrans, templates, trimsWanted, trimsParams);
				Assert::IsFalse(stageGate.Hdr10PlusToneRunning(),
					L"Hdr10Plus -> nullptr (None) must stop ST 2094-40 tone mapping");
				Assert::IsTrue(cmapTrans.tone_mapping_function == &pl_tone_map_bt2390);
				Assert::IsTrue(stageGate.LastHdr10PlusCurve().identity);
				Assert::IsTrue(stageGate.Hdr10PlusStatus().find("ST 2094-40") == std::string::npos,
					L"Hdr10Plus -> nullptr (None) must clear stale ST 2094-40 status");
			}
		}
	};

	TEST_CLASS(Hdr10PlusZeroTargetLumaValidationTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(ValidateOotfRejectsZeroTargetLumaVisibly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ValidateOotfRejectsZeroTargetLumaVisibly)
		{
			SceneHdr10PlusOotf zeroTarget;
			zeroTarget.present = true;
			zeroTarget.targetLuma = 0.0f;
			zeroTarget.kneeX = 0.2f;
			zeroTarget.kneeY = 0.2f;
			zeroTarget.numAnchors = 1u;
			zeroTarget.anchors[0] = 0.6f;

			std::string reason;
			Assert::IsFalse(Hdr10PlusCurve::ValidateOotf(zeroTarget, &reason),
				L"ST 2094-40 Annex A forbids tone_mapping_flag=1 when targeted_system_display_maximum_luminance == 0");
			Assert::IsFalse(reason.empty());

			// Positive control: positive targetLuma passes ValidateOotf.
			zeroTarget.targetLuma = 400.0f;
			Assert::IsTrue(Hdr10PlusCurve::ValidateOotf(zeroTarget, &reason));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ParseT35AndValidateMetadataRejectZeroTargetLumaWhenToneMappingActive)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ParseT35AndValidateMetadataRejectZeroTargetLumaWhenToneMappingActive)
		{
			// T3-05: SMPTE ST 2094-40 Annex A forbids tone_mapping_flag == 1 when
			// targeted_system_display_maximum_luminance == 0, while allowing targetMaxLuma == 0
			// when tone_mapping_flag == 0 across all windows.
			T35PayloadSpec spec;
			spec.numWindows = 1u;
			spec.targetMaxLumaNits = 0u;
			T35WindowSpec win;
			win.toneMapping = true;
			win.kneeXRaw = 819u;
			win.kneeYRaw = 1024u;
			win.bezierAnchorsRaw = { 300u, 600u, 850u };
			spec.windows = { win };

			const Hdr10PlusMetadata sentinel = MakeSentinelMetadata();
			{
				const std::vector<uint8_t> badBytes = EncodeT35Payload(spec);
				Hdr10PlusMetadata out = sentinel;
				Hdr10PlusParser::ParseStatus st;
				Assert::IsFalse(Hdr10PlusParser::ParseT35(badBytes.data(), badBytes.size(), out, &st),
					L"ParseT35 must reject tone_mapping_flag == 1 when targetMaxLuma == 0");
				Assert::IsTrue(st.error == Hdr10PlusParser::Error::OutOfRangeValue);
				Assert::IsFalse(st.reason.empty());
				AssertMetadataExactEqual(sentinel, out, L"ParseT35 zero targetMaxLuma with tone_mapping_flag == 1 must not mutate out");
			}

			// Multi-window check: window 0 has tone_mapping_flag == 0, window 1 has tone_mapping_flag == 1 -> still rejected.
			{
				T35PayloadSpec multi = spec;
				multi.numWindows = 2u;
				T35WindowSpec w0 = win;
				w0.toneMapping = false;
				w0.bezierAnchorsRaw.clear();
				multi.windows = { w0, win };
				const std::vector<uint8_t> badMultiBytes = EncodeT35Payload(multi);
				Hdr10PlusMetadata out = sentinel;
				Hdr10PlusParser::ParseStatus st;
				Assert::IsFalse(Hdr10PlusParser::ParseT35(badMultiBytes.data(), badMultiBytes.size(), out, &st),
					L"ParseT35 must reject tone_mapping_flag == 1 on secondary window when targetMaxLuma == 0");
				Assert::IsTrue(st.error == Hdr10PlusParser::Error::OutOfRangeValue);
				AssertMetadataExactEqual(sentinel, out, L"ParseT35 multi-window rejection must not mutate out");
			}

			// Struct-level ValidateMetadata check for LAV/side-data path.
			{
				Hdr10PlusMetadata meta = sentinel;
				meta.toneMapping = true;
				meta.targetedSystemDisplayMaximumLuminance = 0.0;
				Hdr10PlusParser::ParseStatus vs;
				Assert::IsFalse(Hdr10PlusParser::ValidateMetadata(meta, &vs),
					L"ValidateMetadata must reject toneMapping == true with targetedSystemDisplayMaximumLuminance == 0");
				Assert::IsTrue(vs.error == Hdr10PlusParser::Error::OutOfRangeValue);
				Assert::IsFalse(vs.reason.empty());
			}

			// Same-input negative/positive controls:
			//   (a) targetMaxLuma == 0 with tone_mapping_flag == 0 (distribution-only payload) is valid.
			//   (b) targetMaxLuma == 400 with tone_mapping_flag == 1 is valid.
			{
				T35PayloadSpec noTmSpec = spec;
				noTmSpec.windows[0].toneMapping = false;
				noTmSpec.windows[0].bezierAnchorsRaw.clear();
				const std::vector<uint8_t> okNoTmBytes = EncodeT35Payload(noTmSpec);
				Hdr10PlusMetadata decodedNoTm;
				Hdr10PlusParser::ParseStatus stNoTm;
				Assert::IsTrue(Hdr10PlusParser::ParseT35(okNoTmBytes.data(), okNoTmBytes.size(), decodedNoTm, &stNoTm),
					L"Control: targetMaxLuma == 0 with tone_mapping_flag == 0 must parse cleanly");
				Assert::IsFalse(decodedNoTm.toneMapping);
				Assert::AreEqual(0.0, decodedNoTm.targetedSystemDisplayMaximumLuminance, 0.0);
				Assert::IsTrue(Hdr10PlusParser::ValidateMetadata(decodedNoTm));

				T35PayloadSpec posTargetSpec = spec;
				posTargetSpec.targetMaxLumaNits = 400u;
				const std::vector<uint8_t> okPosBytes = EncodeT35Payload(posTargetSpec);
				Hdr10PlusMetadata decodedPos;
				Hdr10PlusParser::ParseStatus stPos;
				Assert::IsTrue(Hdr10PlusParser::ParseT35(okPosBytes.data(), okPosBytes.size(), decodedPos, &stPos),
					L"Control: targetMaxLuma == 400 with tone_mapping_flag == 1 must parse cleanly");
				Assert::IsTrue(decodedPos.toneMapping);
				Assert::IsTrue(Hdr10PlusParser::ValidateMetadata(decodedPos));
			}
		}
		BEGIN_TEST_METHOD_ATTRIBUTE(AboveTargetAdaptationPreservesConcavityC1AndLinearKneeOneBoundary)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AboveTargetAdaptationPreservesConcavityC1AndLinearKneeOneBoundary)
		{
			// T3-01A: Concave C1 Basis OOTF (S = 4000, T = 400, 1:1 linear below 100-nit knee:
			// kneeX = 0.025, kneeY = 0.25, M = 15 anchors / degree N = 16, exact C1 P[1] = 13/16 = 0.8125).
			// For every T <= D < S, physical Bernstein span weighting wSpan must:
			//   - never expand highlights above 1:1 linear luminance (MapNits(L) <= L),
			//   - remain monotonically non-decreasing in both L and D,
			//   - preserve C1 slope continuity at kneeX, and
			//   - approach linear identity smoothly as D -> S.
			SceneHdr10PlusOotf concaveC1;
			concaveC1.present = true;
			concaveC1.targetLuma = 400.0f;
			concaveC1.kneeX = 0.025f;
			concaveC1.kneeY = 0.25f;
			concaveC1.numAnchors = 15u;
			const double kxF = static_cast<double>(concaveC1.kneeX);
			const double kyF = static_cast<double>(concaveC1.kneeY);
			const double p1ExactC1 = ((kyF / kxF) * ((1.0 - kxF) / (1.0 - kyF))) / 16.0;
			concaveC1.anchors[0] = static_cast<float>(p1ExactC1);
			for (uint8_t i = 1; i < 15u; ++i)
			{
				const double rem = static_cast<double>(15u - i) / 15.0;
				concaveC1.anchors[i] = static_cast<float>(1.0 - (1.0 - p1ExactC1) * rem * rem);
			}
			Assert::IsTrue(Hdr10PlusCurve::ValidateOotf(concaveC1));

			const double displayPeaks[7] = { 400.0, 600.0, 800.0, 1000.0, 1500.0, 2500.0, 3999.0 };
			Hdr10PlusCurve::Curve curves[7];
			for (int d = 0; d < 7; ++d)
			{
				curves[d] = Hdr10PlusCurve::Build(0.0, 4000.0, &concaveC1, 0.0, displayPeaks[d]);
				Assert::IsTrue(curves[d].metadataValid);
				Assert::IsTrue(curves[d].usedTransmittedOotf);

				const double eps = 1e-7;
				const double fk = curves[d].EvaluateOotf(curves[d].kneeX);
				const double leftSlope = (fk - curves[d].EvaluateOotf(curves[d].kneeX - eps)) / eps;
				const double rightSlope = (curves[d].EvaluateOotf(curves[d].kneeX + eps) - fk) / eps;
				Assert::AreEqual(1.0, rightSlope / leftSlope, 1e-3,
					L"T3-01: D >= T adaptation must preserve C1 slope continuity at the knee");
			}

			for (int step = 1; step <= 200; ++step)
			{
				const double L = 4000.0 * static_cast<double>(step) / 200.0;
				const double Lprev = 4000.0 * static_cast<double>(step - 1) / 200.0;
				for (int d = 0; d < 7; ++d)
				{
					const double outL = curves[d].MapNits(L);
					Assert::IsTrue(outL <= L + 1e-5,
						L"T3-01: Concave Basis OOTF adapted to D > T must never expand luminance above 1:1 input");
					Assert::IsTrue(outL >= curves[d].MapNits(Lprev) - 1e-9,
						L"T3-01: Adapted curve must remain monotonic in L_in");
					if (d > 0)
					{
						Assert::IsTrue(outL >= curves[d - 1].MapNits(L) - 1e-9,
							L"T3-01: Adapted luminance must be monotonically non-decreasing in display peak D");
					}
				}
			}

			// Same-input negative control for T3-01A: mixing normalized Bezier anchors directly with raw
			// w = (S - D) / (S - T) (without physical span ratio wSpan) inflates 300 nits to > 450 nits at D = 1000!
			{
				const double wRaw = (4000.0 - 1000.0) / (4000.0 - 400.0);
				double unscaledAnchors[15] = {};
				for (uint8_t i = 0; i < 15u; ++i)
				{
					const double linA = static_cast<double>(i + 1u) / 16.0;
					unscaledAnchors[i] = linA + (static_cast<double>(concaveC1.anchors[i]) - linA) * wRaw;
				}
				const double x300 = 300.0 / 4000.0;
				const double u300 = (x300 - curves[3].kneeX) / (1.0 - curves[3].kneeX);
				const double rawMixOut300 = 1000.0 * (curves[3].kneeY +
					(1.0 - curves[3].kneeY) * Hdr10PlusCurve::EvaluateBezier(u300, unscaledAnchors, 15u));
				Assert::IsTrue(rawMixOut300 > 450.0,
					L"Negative control: raw-w normalized anchor mix expands 300-nit input above 450 nits");
				Assert::IsTrue(curves[3].MapNits(300.0) <= 300.0,
					L"Patched wSpan adaptation keeps 300-nit input <= 300 nits on 1000-nit display");
			}

			// D -> S convergence to linear identity.
			const Hdr10PlusCurve::Curve nearIdentity = Hdr10PlusCurve::Build(0.0, 4000.0, &concaveC1, 0.0, 3999.99);
			Assert::AreEqual(1200.0, nearIdentity.MapNits(1200.0), 0.05,
				L"T3-01: D -> S must converge smoothly to linear 1:1 identity");

			// T3-01B: Legal (kneeX == 1.0, kneeY == 1.0) linear OOTF at D > T must NOT lower kneeY < 1.0
			// while leaving kneeX == 1.0 (eliminating the +583 cd/m^2 C0 cliff at x = 1).
			SceneHdr10PlusOotf linearKneeOne;
			linearKneeOne.present = true;
			linearKneeOne.targetLuma = 400.0f;
			linearKneeOne.kneeX = 1.0f;
			linearKneeOne.kneeY = 1.0f;
			linearKneeOne.numAnchors = 3u;
			linearKneeOne.anchors[0] = 0.25f;
			linearKneeOne.anchors[1] = 0.50f;
			linearKneeOne.anchors[2] = 0.75f;
			Assert::IsTrue(Hdr10PlusCurve::ValidateOotf(linearKneeOne));

			const Hdr10PlusCurve::Curve cKneeOne = Hdr10PlusCurve::Build(0.0, 4000.0, &linearKneeOne, 0.0, 1000.0);
			Assert::AreEqual(1.0, cKneeOne.kneeX, 0.0);
			Assert::AreEqual(1.0, cKneeOne.kneeY, 0.0);
			const double nearPeakNits = cKneeOne.MapNits(4000.0 * (1.0 - 1e-6));
			const double atPeakNits = cKneeOne.MapNits(4000.0);
			Assert::AreEqual(1000.0, atPeakNits, 1e-9);
			Assert::IsTrue(std::fabs(atPeakNits - nearPeakNits) < 1e-2,
				L"T3-01: Legal (kneeX=1, kneeY=1) OOTF must remain C0-continuous at scene peak under D > T");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(BelowTargetAdaptationMatchesZeroKneeLimitContinuously)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BelowTargetAdaptationMatchesZeroKneeLimitContinuously)
		{
			// T3-02: Pure-Bezier OOTF (kneeX == 0, kneeY == 0) adapted to D < T must match the
			// continuous kx -> 0+ limit (where ky / kx -> degree * P[1]_basis), rather than collapsing
			// BezierIntercept to 1 / degree.
			SceneHdr10PlusOotf zeroKnee;
			zeroKnee.present = true;
			zeroKnee.targetLuma = 400.0f;
			zeroKnee.kneeX = 0.0f;
			zeroKnee.kneeY = 0.0f;
			zeroKnee.numAnchors = 15u;
			zeroKnee.anchors[0] = 0.625f; // initial slope at T=400 on S=4000: (400 / 4000) * 16 * 0.625 = 1.0 (1:1)
			for (uint8_t i = 1; i < 15u; ++i)
			{
				const double rem = static_cast<double>(15u - i) / 15.0;
				zeroKnee.anchors[i] = static_cast<float>(1.0 - (1.0 - 0.625) * rem * rem);
			}

			SceneHdr10PlusOotf limitKnee = zeroKnee;
			limitKnee.kneeX = 1e-5f;
			limitKnee.kneeY = static_cast<float>(16.0 * 0.625 * 1e-5); // C1-matched infinitesimal knee

			Assert::IsTrue(Hdr10PlusCurve::ValidateOotf(zeroKnee));
			Assert::IsTrue(Hdr10PlusCurve::ValidateOotf(limitKnee));

			const Hdr10PlusCurve::Curve cZero = Hdr10PlusCurve::Build(0.0, 4000.0, &zeroKnee, 0.0, 100.0);
			const Hdr10PlusCurve::Curve cLimit = Hdr10PlusCurve::Build(0.0, 4000.0, &limitKnee, 0.0, 100.0);
			Assert::AreEqual(cLimit.anchors[0], cZero.anchors[0], 1e-3,
				L"T3-02: Adapted P[1] at kx == 0 must match the kx -> 0+ limit");
			Assert::AreEqual(cLimit.MapNits(20.0), cZero.MapNits(20.0), 1e-2,
				L"T3-02: MapNits(20) at kx == 0 must match the kx -> 0+ limit smoothly");

			// Negative control: unpatched BezierIntercept(16, 0, 0) = 1/16 collapses P[1] from ~0.9297 to ~0.2031,
			// crushing 20-nit shadow luminance by > 3 nits relative to the kx -> 0+ limit!
			const double u = 100.0 / 400.0;
			double brokenAnchors[15] = {};
			brokenAnchors[0] = (1.0 / 16.0) + (0.625 - (1.0 / 16.0)) * u;
			for (uint8_t i = 1; i < 15u; ++i)
				brokenAnchors[i] = 1.0 + (static_cast<double>(zeroKnee.anchors[i]) - 1.0) * u;
			const double brokenOut20 = 100.0 * Hdr10PlusCurve::EvaluateBezier(20.0 / 4000.0, brokenAnchors, 15u);
			Assert::IsTrue(cLimit.MapNits(20.0) - brokenOut20 > 3.0,
				L"Negative control: collapsing kx==0 intercept to 1/N crushes 20-nit shadow output by > 3 nits");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(BelowTargetAdaptationPreservesC1ContinuityAtGentlerKnees)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BelowTargetAdaptationPreservesC1ContinuityAtGentlerKnees)
		{
			// T2-03: D < T adaptation of C1-matched gentler knees must preserve exact C1 slope continuity at the knee
			// (|rightSlope / leftSlope - 1.0| <= 1e-3), eliminating the -27.64% kink produced by mixing BezierIntercept
			// with unadapted c.anchors[0].
			const struct Case { double kx, ky, T, D; } cases[] = {
				{ 0.10, 0.15, 400.0, 200.0 },
				{ 0.08, 0.12, 400.0, 100.0 },
			};
			for (const auto& tc : cases)
			{
				SceneHdr10PlusOotf ootf;
				ootf.present = true;
				ootf.targetLuma = static_cast<float>(tc.T);
				ootf.kneeX = static_cast<float>(tc.kx);
				ootf.kneeY = static_cast<float>(tc.ky);
				ootf.numAnchors = 5u;
				const int degree = 6;
				const double p1Basis = ((tc.ky / tc.kx) * ((1.0 - tc.kx) / (1.0 - tc.ky))) / static_cast<double>(degree);
				ootf.anchors[0] = static_cast<float>(p1Basis);
				for (uint8_t i = 1; i < 5u; ++i)
					ootf.anchors[i] = static_cast<float>(p1Basis + (1.0 - p1Basis) * (static_cast<double>(i) / 5.0));
				Assert::IsTrue(Hdr10PlusCurve::ValidateOotf(ootf));

				const Hdr10PlusCurve::Curve c = Hdr10PlusCurve::Build(0.0, 4000.0, &ootf, 0.0, tc.D);
				Assert::IsTrue(c.kneeX > 0.0 && c.kneeX < 1.0);
				const double leftSlope = c.kneeY / c.kneeX;
				const double rightSlope = ((1.0 - c.kneeY) / (1.0 - c.kneeX)) * static_cast<double>(degree) * c.anchors[0];
				const double slopeRatio = rightSlope / leftSlope;
				Assert::IsTrue(std::fabs(slopeRatio - 1.0) <= 1e-3,
					(L"T2-03: D < T knee C1 slope ratio drifted from 1.0: " + std::to_wstring(slopeRatio)).c_str());

				// Negative control: pre-fix Mix(p1Target, p1Basis, u) produces a > 20% C1 kink on (0.10, 0.15, 400 -> 200).
				if (tc.D == 200.0)
				{
					const double u = tc.D / tc.T;
					const double p1Broken = c.anchors[0] + (p1Basis - c.anchors[0]) * u;
					const double brokenRatio = (((1.0 - c.kneeY) / (1.0 - c.kneeX)) * static_cast<double>(degree) * p1Broken) / leftSlope;
					Assert::IsTrue(std::fabs(brokenRatio - 1.0) > 0.20,
						L"Negative control: pre-fix Mix(p1Target, c.anchors[0], u) must exhibit > 20% C1 kink");
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DtmFallbackSnapsUnseededAverageAndClampsSt2084Ceiling)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DtmFallbackSnapsUnseededAverageAndClampsSt2084Ceiling)
		{
			const double fps = 60000.0 / 1001.0;
			const HDRData master = Bt2020Master(4000.0, 0.005, 4000.0, 400.0);
			const SceneDescriptor staticBase = SceneDescriptorParsers::FromStaticHdr(&master);

			// T3-07A: 1-arg OnDynamicMetadataPresent(peak) leaves m_avgInitialized == false so the first
			// fallback frame with valid measuredAvgNits snaps trackedAvgNits immediately instead of ramping from 0.
			{
				Hdr10PlusDtmFallback::Tracker t1;
				t1.OnDynamicMetadataPresent(1500.0);
				const auto& st = t1.StepFallback(1500.0, 220.0, fps, false);
				Assert::AreEqual(1500.0, st.trackedPeakNits, 1e-12);
				Assert::AreEqual(220.0, st.trackedAvgNits, 1e-12,
					L"T3-07: Unseeded trackedAvgNits after 1-arg OnDynamicMetadataPresent must snap on first fallback frame");

				// Negative control: one-pole attack from 0.0 at 59.94 Hz reaches < 70 nits on frame 1 (lagging > 150 nits).
				const double laggedAvg = OnePole::AlphaPerFrame(Hdr10PlusDtmFallback::kDefaultTauAttackSeconds, fps) * 220.0;
				Assert::IsTrue(laggedAvg < 70.0);
			}

			// T3-07B: 2-arg OnDynamicMetadataPresent(peak, 0.0) (unseeded zero average) also snaps on first
			// positive measuredAvgNits, and then smooths normally on subsequent frames.
			{
				Hdr10PlusDtmFallback::Tracker t2;
				t2.OnDynamicMetadataPresent(1500.0, 0.0);
				const auto& st1 = t2.StepFallback(1500.0, 220.0, fps, false);
				Assert::AreEqual(220.0, st1.trackedAvgNits, 1e-12,
					L"T3-07: Zero-avg OnDynamicMetadataPresent must snap to first positive measuredAvgNits");
				const auto& st2 = t2.StepFallback(1500.0, 80.0, fps, false);
				Assert::IsTrue(st2.trackedAvgNits > 200.0 && st2.trackedAvgNits < 220.0,
					L"T3-07: Once seeded, subsequent average dips must smooth via slow release");
			}

			// T3-07C: StepFallback initialized with NaN measuredAvgNits snaps when valid measuredAvgNits arrives later.
			{
				Hdr10PlusDtmFallback::Tracker t3;
				t3.StepFallback(1500.0, std::numeric_limits<double>::quiet_NaN(), fps, false);
				const auto& st = t3.StepFallback(1500.0, 220.0, fps, false);
				Assert::AreEqual(220.0, st.trackedAvgNits, 1e-12,
					L"T3-07: First valid measuredAvgNits after NaN initialization must snap in 1 frame");
			}

			// T3-07D: Oversized double inputs (> FLT_MAX / > 10000 nits) clamp to SMPTE ST 2084 10000.0 nits
			// so ToMeasuredScene() never overflows float to +Inf.
			{
				const double hugeNits = 1.0e300;
				Assert::IsFalse(std::isfinite(static_cast<float>(hugeNits)),
					L"Negative control: unclamped static_cast<float>(1e300) overflows to +Inf");

				Hdr10PlusDtmFallback::Tracker tClamp;
				const auto& st = tClamp.StepFallback(hugeNits, hugeNits, fps, false);
				Assert::AreEqual(10000.0, st.trackedPeakNits, 0.0);
				Assert::AreEqual(10000.0, st.trackedAvgNits, 0.0);
				const SceneDescriptor measured = tClamp.ToMeasuredScene(staticBase);
				Assert::IsTrue(measured.valid);
				Assert::IsTrue(std::isfinite(measured.sceneMax.nits) && std::isfinite(measured.sceneAvg.nits));
				Assert::AreEqual(10000.0f, measured.sceneMax.nits, 0.0f);
				Assert::AreEqual(10000.0f, measured.sceneAvg.nits, 0.0f);

				tClamp.OnDynamicMetadataPresent(hugeNits, hugeNits);
				Assert::AreEqual(10000.0, tClamp.Current().trackedPeakNits, 0.0);
				Assert::AreEqual(10000.0, tClamp.Current().trackedAvgNits, 0.0);
			}
		}

		TEST_METHOD(BelowTargetAdaptationIgnoresDeadAnchorsAtUnitBasisKnee)
		{
			SceneHdr10PlusOotf a0, a1;
			a0.present = true; a0.targetLuma = 400.0f; a0.kneeX = a0.kneeY = 1.0f; a0.numAnchors = 3u;
			a1 = a0; a1.anchors[0] = 0.25f; a1.anchors[1] = 0.5f; a1.anchors[2] = 0.75f;
			const auto c0 = Hdr10PlusCurve::Build(0, 4000, &a0, 0, 200), c1 = Hdr10PlusCurve::Build(0, 4000, &a1, 0, 200);
			for (uint8_t i = 0; i < 3u; ++i) Assert::AreEqual(c1.anchors[i], c0.anchors[i], 0.0);
			const double e = 1e-7, fk = c0.EvaluateOotf(c0.kneeX);
			Assert::AreEqual((fk - c0.EvaluateOotf(c0.kneeX - e)) / e, (c0.EvaluateOotf(c0.kneeX + e) - fk) / e, 1e-5);
			for (int k = 1; k < 50; ++k) {
				const double h = (1.0 - c0.kneeX) / 50.0, x = c0.kneeX + k * h;
				Assert::IsTrue(c0.EvaluateOotf(x + h) - 2.0 * c0.EvaluateOotf(x) + c0.EvaluateOotf(x - h) <= 1e-12);
				Assert::AreEqual(c1.MapNits(80.0 * k), c0.MapNits(80.0 * k), 0.0);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(NonFiniteInputsDoNotPropagateNaN)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NonFiniteInputsDoNotPropagateNaN)
		{
			const double qnan = std::numeric_limits<double>::quiet_NaN();
			const double pinf = std::numeric_limits<double>::infinity();
			const double ninf = -std::numeric_limits<double>::infinity();
			const double anchors[2] = { 0.3, 0.7 };
			Assert::AreEqual(0.0, Hdr10PlusCurve::EvaluateBezier(qnan, anchors, 2), 0.0);
			Assert::AreEqual(1.0, Hdr10PlusCurve::EvaluateBezier(pinf, anchors, 2), 0.0);
			Assert::AreEqual(0.0, Hdr10PlusCurve::EvaluateBezier(ninf, anchors, 2), 0.0);
			SceneHdr10PlusOotf ootf;
			ootf.present = true; ootf.targetLuma = 400.0f; ootf.kneeX = 0.2f; ootf.kneeY = 0.3f; ootf.numAnchors = 1u; ootf.anchors[0] = 0.6f;
			const auto c = Hdr10PlusCurve::Build(0, 4000, &ootf, 0, 200);
			Assert::AreEqual(0.0, c.EvaluateOotf(qnan), 0.0);
			Assert::AreEqual(0.0, c.EvaluateOotf(ninf), 0.0);
			Assert::AreEqual(0.0, c.MapNits(qnan), 0.0);
			Assert::AreEqual(0.0, c.MapNits(ninf), 0.0);
			Assert::IsTrue(c.MapNits(pinf) > c.displayPeakNits);
			Assert::IsFalse(std::isnan(c.MapNits(pinf)));
			// Identity curve must also reject NaN / -Inf cleanly.
			const auto identity = Hdr10PlusCurve::Build(0, 4000, nullptr, 0, 200);
			Assert::AreEqual(0.0, identity.MapNits(qnan), 0.0);
			Assert::AreEqual(0.0, identity.MapNits(ninf), 0.0);
			Assert::IsFalse(std::isnan(identity.MapNits(pinf)));
		}
	};

	TEST_CLASS(Hdr10PlusDtmMissingP4Tests)
	{
	private:
		// Derives a Q6 analysis-axis P4 measurement input directly from physical luminance (cd/m^2)
		// using SMPTE ST 2084 (DvMath::PqFromNits), 10-bit max code (1023), Q6 scale (1 << 6 = 64),
		// and ITU-R BT.2100 10-bit studio range [64..940]. Zero arbitrary/magic constants.
		static Hdr10PlusDtmFallback::FallbackMeasurementInput MakeP4Input(
			double peakNits, double avgNits,
			double staticMaxCll, double staticMasteringMaxNits, double staticMaxFall,
			bool haveP4 = true, bool p4InStudioDomain = true)
		{
			constexpr double kAxisMax = 1023.0;                  // (1u << 10) - 1u
			constexpr double kQ6Scale = 64.0;                    // 1u << 6
			constexpr double kStudioLo10 = 64.0;                 // BT.2100 10-bit narrow black code
			constexpr double kStudioSpan10 = 940.0 - 64.0;       // BT.2100 10-bit narrow span

			Hdr10PlusDtmFallback::FallbackMeasurementInput in{};
			in.hasValidDynamic = false;
			in.upstreamMaxPqY = 0.0f;
			in.upstreamAvgPqY = 0.0f;
			in.haveP4 = haveP4;
			in.p4InStudioDomain = p4InStudioDomain;
			in.staticMaxCll = staticMaxCll;
			in.staticMasteringMaxNits = staticMasteringMaxNits;
			in.staticMaxFall = staticMaxFall;

			if (haveP4)
			{
				const auto nitsToCode10 = [kAxisMax, kStudioLo10, kStudioSpan10, p4InStudioDomain](double nits)
				{
					const double pq = DvMath::PqFromNits(nits);
					const double raw = p4InStudioDomain
						? (kStudioLo10 + pq * kStudioSpan10)
						: (pq * kAxisMax);
					return raw < 0.0 ? 0.0 : (raw > kAxisMax ? kAxisMax : raw);
				};
				const double peakCode10 = nitsToCode10(peakNits);
				const double avgCode10 = nitsToCode10(avgNits);
				in.p4MaxCodeQ6 = static_cast<uint32_t>(std::lround(peakCode10 * kQ6Scale));
				in.p4HiBin = static_cast<uint32_t>(std::lround(peakCode10));
				in.p4HasNonZeroHist = true;
				in.p4MeanNorm = avgCode10 / kAxisMax;
			}
			return in;
		}

		static uint64_t DoubleBits(double value)
		{
			uint64_t bits = 0;
			std::memcpy(&bits, &value, sizeof(bits));
			return bits;
		}

		// Mirrors CoreSegments.inl:480-562 production HDR10+ fallback chain for one frame.
		struct ChainResult
		{
			pl_hdr_metadata hdr{};
			pl_color_map_params cmap = pl_color_map_default_params;
			SceneDescriptor fallbackScene{};
			double measuredPeakNits = 0.0;
			double measuredAvgNits = 0.0;
		};

		static ChainResult RunProductionChainFrame(
			DvHostStage& stage,
			const HDRData& master,
			bool hdr10PlusEnabled,
			bool peakDetectionEnabled,
			bool haveP4,
			double p4PeakNits,
			double p4AvgNits,
			const Hdr10PlusMetadata* optionalPacket,
			bool confirmedCut,
			bool cadenceRepeat,
			double sourceRateHz,
			uint64_t frameCounter,
			const pl_frame& target)
		{
			ChainResult out;
			const DisplayProfile display;
			MappingPolicy policy = MappingPolicies::Default();

			const SceneDescriptor staticFrameScene = SceneDescriptorParsers::FromStaticHdr(&master);
			SceneDescriptor frameScene = staticFrameScene;
			pl_hdr_metadata renderHdr = MappingPolicies::ToLibplaceboHdrMetadata(frameScene, display, policy);

			bool hasValidDynamic = false;
			if (hdr10PlusEnabled)
			{
				if (optionalPacket != nullptr)
				{
					frameScene = SceneDescriptorParsers::FromHdr10Plus(*optionalPacket, staticFrameScene);
					hasValidDynamic = frameScene.valid;
					if (hasValidDynamic)
						renderHdr = MappingPolicies::ToLibplaceboHdrMetadata(frameScene, display, policy);
				}

				Hdr10PlusDtmFallback::FallbackMeasurementInput dtmIn = MakeP4Input(
					p4PeakNits, p4AvgNits,
					master.maxCll, master.masteringDisplayMaxLuminance, master.maxFall,
					haveP4, true);
				dtmIn.hasValidDynamic = hasValidDynamic;
				dtmIn.dynamicPeakPresent = frameScene.sceneMax.present;
				dtmIn.dynamicPeakNits = frameScene.sceneMax.present ? static_cast<double>(frameScene.sceneMax.nits) : 0.0;
				dtmIn.dynamicAvgPresent = frameScene.sceneAvg.present;
				dtmIn.dynamicAvgNits = frameScene.sceneAvg.present ? static_cast<double>(frameScene.sceneAvg.nits) : 0.0;
				dtmIn.upstreamMaxPqY = renderHdr.max_pq_y;
				dtmIn.upstreamAvgPqY = renderHdr.avg_pq_y;

				Hdr10PlusDtmFallback::ResolveFallbackMeasurement(dtmIn, out.measuredPeakNits, out.measuredAvgNits);
				stage.PrepareHdr10PlusDtmFallback(
					true, hasValidDynamic, out.measuredPeakNits, out.measuredAvgNits,
					sourceRateHz, confirmedCut, peakDetectionEnabled, cadenceRepeat);

				if (!hasValidDynamic && stage.Hdr10PlusFallbackState().active)
				{
					out.fallbackScene = stage.ActiveHdr10PlusFallbackScene(staticFrameScene);
					if (out.fallbackScene.valid)
					{
						policy.useMeasuredDtmFallback = true;
						renderHdr = MappingPolicies::ToLibplaceboHdrMetadata(out.fallbackScene, display, policy);
						if (optionalPacket == nullptr)
							frameScene = out.fallbackScene;
					}
				}
			}
			else
			{
				stage.PrepareHdr10PlusDtmFallback(false, false, 0.0, 0.0, 0.0, false, peakDetectionEnabled);
			}

			out.hdr = renderHdr;
			pl_frame img = MakeCpuFrame(false,
				static_cast<float>(master.masteringDisplayMinLuminance),
				static_cast<float>(master.masteringDisplayMaxLuminance));
			img.color.hdr = renderHdr;

			out.cmap = pl_color_map_default_params;
			out.cmap.tone_mapping_function = &pl_tone_map_bt2390;
			out.cmap.lut_size = 256;

			const std::string modeLibplacebo = "libplacebo";
			const std::string curveBt2390 = "bt.2390";
			const std::string noCompare;
			VideoState videoState;
			CustomHookChain::TemplateValues templates;
			bool trimsWanted = false;
			DvHostStage::ParameterList trimsParams;

			DvHostStage::Frame frame{
				modeLibplacebo, false, curveBt2390, noCompare, true,
				img, target, nullptr, 2.2, videoState, nullptr, frameCounter,
				true, nullptr, nullptr, &frameScene, hdr10PlusEnabled, peakDetectionEnabled
			};
			stage.PrepareToneAndTrims(frame, out.cmap, templates, trimsWanted, trimsParams);
			return out;
		}

	public:
		// Section 2 Test 1:
		// A single missing P4 on a dark scene (~120 nits) with static MaxCLL = 1000, MaxCLL = 4000,
		// and MaxCLL = 0 / mastering = 4000 outputs exact 0.0 / 0.0 from ResolveFallbackMeasurement,
		// leaves trackedPeakNits / trackedAvgNits bit-exact unchanged, and visibly reports holding.
		// In-test negative control: feeding static MaxCLL (1000 / 4000) into StepFallback jumps the
		// tracked peak by > 50% in a single 24p frame (~56.6% via 1 - exp(-1 / (0.05 * 23.976))).
		BEGIN_TEST_METHOD_ATTRIBUTE(MissingP4OnDarkSceneLeavesTrackedPeakUnchanged)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MissingP4OnDarkSceneLeavesTrackedPeakUnchanged)
		{
			constexpr double kFps24p = 24000.0 / 1001.0;
			constexpr double kDarkPeakNits = 120.0;
			constexpr double kDarkAvgNits = 25.0;
			const double expectedAttackAlpha = 1.0 - std::exp(
				-1.0 / (Hdr10PlusDtmFallback::kDefaultTauAttackSeconds * kFps24p));

			const struct MissingCase
			{
				double staticMaxCll;
				double staticMasteringMax;
				double staticMaxFall;
				bool runAttackNegativeControl;
				const wchar_t* label;
			} cases[] = {
				{ 1000.0, 1000.0, 200.0, true,  L"MaxCLL 1000 / mastering 1000" },
				{ 4000.0, 4000.0, 400.0, true,  L"MaxCLL 4000 / mastering 4000" },
				{ 0.0,    4000.0, 0.0,   false, L"MaxCLL 0 / mastering 4000" },
			};

			for (const MissingCase& tc : cases)
			{
				HostRegistry reg;
				DvHostStage stage(NoShadersLoader(), reg.Engage(), reg.Release());
				const HDRData master = Bt2020Master(tc.staticMasteringMax, 0.005, tc.staticMaxCll, tc.staticMaxFall);
				const SceneDescriptor staticBase = SceneDescriptorParsers::FromStaticHdr(&master);

				// Frame 0: seed dark scene via real P4 Q6 codes.
				const auto seedIn = MakeP4Input(
					kDarkPeakNits, kDarkAvgNits,
					tc.staticMaxCll, tc.staticMasteringMax, tc.staticMaxFall,
					true, true);
				double seedPeak = 0.0;
				double seedAvg = 0.0;
				Hdr10PlusDtmFallback::ResolveFallbackMeasurement(seedIn, seedPeak, seedAvg);
				Assert::IsTrue(seedPeak > 118.0 && seedPeak < 122.0, tc.label);
				Assert::IsTrue(seedAvg > 24.0 && seedAvg < 26.0, tc.label);

				stage.PrepareHdr10PlusDtmFallback(true, false, seedPeak, seedAvg, kFps24p, false, true, false);
				const Hdr10PlusDtmFallback::State seeded = stage.Hdr10PlusFallbackState();
				Assert::IsTrue(seeded.active, tc.label);
				const uint64_t seededPeakBits = DoubleBits(seeded.trackedPeakNits);
				const uint64_t seededAvgBits = DoubleBits(seeded.trackedAvgNits);

				// Frame 1: P4 missing with static InfoFrame peak present.
				const auto missingIn = MakeP4Input(
					0.0, 0.0,
					tc.staticMaxCll, tc.staticMasteringMax, tc.staticMaxFall,
					false, true);
				double measPeak = 999.0; // sentinel to prove ResolveFallbackMeasurement overwrites with exact 0.0
				double measAvg = 999.0;
				Hdr10PlusDtmFallback::ResolveFallbackMeasurement(missingIn, measPeak, measAvg);
				Assert::AreEqual(0.0, measPeak, 0.0, tc.label);
				Assert::AreEqual(0.0, measAvg, 0.0, tc.label);

				stage.PrepareHdr10PlusDtmFallback(true, false, measPeak, measAvg, kFps24p, false, true, false);
				const Hdr10PlusDtmFallback::State& held = stage.Hdr10PlusFallbackState();
				Assert::IsTrue(held.active, tc.label);
				Assert::AreEqual(seededPeakBits, DoubleBits(held.trackedPeakNits), tc.label);
				Assert::AreEqual(seededAvgBits, DoubleBits(held.trackedAvgNits), tc.label);
				Assert::IsFalse(held.statusText.empty(), tc.label);
				Assert::IsTrue(held.statusText.find("holding") != std::string::npos, tc.label);
				Assert::IsTrue(stage.Hdr10PlusStatus().find("holding") != std::string::npos, tc.label);
				Assert::IsTrue(reg.Has("HDR10+ DTM fallback"), tc.label);

				// Active fallback scene must reflect the held dark peak, never static MaxCLL/mastering peak.
				const SceneDescriptor activeScene = stage.ActiveHdr10PlusFallbackScene(staticBase);
				Assert::IsTrue(activeScene.valid, tc.label);
				Assert::AreEqual(static_cast<float>(seeded.trackedPeakNits), activeScene.sceneMax.nits, 0.0f, tc.label);

				// Mandatory in-test negative control: feeding static MaxCLL directly into StepFallback
				// on the exact same dark-seeded state jumps the tracked peak by > 50% in one 24p frame.
				if (tc.runAttackNegativeControl)
				{
					Hdr10PlusDtmFallback::Tracker polluted;
					polluted.StepFallback(seeded.trackedPeakNits, seeded.trackedAvgNits, kFps24p, false);
					const auto& jumped = polluted.StepFallback(tc.staticMaxCll, tc.staticMaxFall, kFps24p, false);
					const double jumpFraction =
						(jumped.trackedPeakNits - seeded.trackedPeakNits) / (tc.staticMaxCll - seeded.trackedPeakNits);
					Assert::AreEqual(expectedAttackAlpha, jumpFraction, 1e-9, tc.label);
					Assert::IsTrue(jumpFraction > 0.50, tc.label);
				}
			}
		}

		// Section 2 Test 2:
		// Missing P4 at stream start with static MaxCLL = 4000 / mastering = 4000 leaves the tracker
		// uninitialized across multiple frames (both confirmedCut = false and true), keeps ordinary
		// static mapping in PrepareToneAndTrims, visibly reports awaiting valid measured peak, and
		// then initializes immediately (cutSnaps == 0) on the first valid P4 measurement (~150 nits).
		BEGIN_TEST_METHOD_ATTRIBUTE(MissingP4AtStartStaysUninitializedAndUsesStaticMapping)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MissingP4AtStartStaysUninitializedAndUsesStaticMapping)
		{
			constexpr double kFps24p = 24000.0 / 1001.0;
			constexpr double kStaticPeak = 4000.0;
			constexpr double kStaticFall = 400.0;
			constexpr double kFirstValidPeak = 150.0;
			constexpr double kFirstValidAvg = 30.0;

			const HDRData master = Bt2020Master(kStaticPeak, 0.005, kStaticPeak, kStaticFall);
			const SceneDescriptor staticBase = SceneDescriptorParsers::FromStaticHdr(&master);
			const pl_frame target100 = MakeCpuTarget(0.005f, 100.0f);
			const DisplayProfile display;
			const pl_hdr_metadata expectedStaticHdr =
				MappingPolicies::ToLibplaceboHdrMetadata(staticBase, display, MappingPolicies::Default());

			HostRegistry reg;
			DvHostStage stage(NoShadersLoader(), reg.Engage(), reg.Release());

			const struct StartFrame { bool confirmedCut; bool cadenceRepeat; } startFrames[] = {
				{ false, false },
				{ false, false },
				{ true,  false },
				{ false, true  },
				{ false, false },
				{ true,  false },
			};

			for (size_t i = 0; i < sizeof(startFrames) / sizeof(startFrames[0]); ++i)
			{
				const ChainResult r = RunProductionChainFrame(
					stage, master, true, true, false, 0.0, 0.0, nullptr,
					startFrames[i].confirmedCut, startFrames[i].cadenceRepeat,
					kFps24p, static_cast<uint64_t>(i + 1u), target100);

				const Hdr10PlusDtmFallback::State& st = stage.Hdr10PlusFallbackState();
				Assert::AreEqual(0.0, r.measuredPeakNits, 0.0);
				Assert::AreEqual(0.0, r.measuredAvgNits, 0.0);
				Assert::IsTrue(st.active);
				Assert::AreEqual(0.0, st.trackedPeakNits, 0.0);
				Assert::AreEqual(0.0, st.trackedAvgNits, 0.0);
				Assert::IsFalse(st.pendingCutSnap);
				Assert::IsFalse(st.snappedOnCut);
				Assert::AreEqual<uint64_t>(0ull, st.cutSnaps);
				Assert::IsFalse(st.statusText.empty());
				Assert::IsTrue(st.statusText.find("awaiting valid measured peak") != std::string::npos);
				Assert::IsTrue(stage.Hdr10PlusStatus().find("awaiting valid measured peak") != std::string::npos);
				Assert::IsTrue(reg.Has("HDR10+ DTM fallback"));
				Assert::IsTrue(reg.engaged.at("HDR10+ DTM fallback").find("awaiting valid measured peak") != std::string::npos);

				Assert::IsFalse(r.fallbackScene.valid);
				Assert::IsFalse(stage.ActiveHdr10PlusFallbackScene(staticBase).valid);
				Assert::IsTrue(MappingPolicies::SameHdrMetadataBits(r.hdr, expectedStaticHdr));
				Assert::IsTrue(r.cmap.tone_mapping_function == &pl_tone_map_bt2390);
				Assert::AreEqual(256, r.cmap.lut_size);
				Assert::IsFalse(stage.Hdr10PlusToneRunning());
				Assert::IsTrue(stage.LastHdr10PlusCurve().identity);
			}

			// First valid P4 measurement arrives (~150 nits) -> immediate initialization, zero cut snaps.
			const auto firstValidIn = MakeP4Input(
				kFirstValidPeak, kFirstValidAvg, kStaticPeak, kStaticPeak, kStaticFall, true, true);
			double firstPeak = 0.0;
			double firstAvg = 0.0;
			Hdr10PlusDtmFallback::ResolveFallbackMeasurement(firstValidIn, firstPeak, firstAvg);
			Assert::IsTrue(firstPeak > 148.0 && firstPeak < 152.0);
			Assert::IsTrue(firstAvg > 28.0 && firstAvg < 32.0);

			stage.PrepareHdr10PlusDtmFallback(true, false, firstPeak, firstAvg, kFps24p, false, true, false);
			const Hdr10PlusDtmFallback::State& initState = stage.Hdr10PlusFallbackState();
			Assert::AreEqual(firstPeak, initState.trackedPeakNits, 0.0);
			Assert::AreEqual(firstAvg, initState.trackedAvgNits, 0.0);
			Assert::AreEqual<uint64_t>(0ull, initState.cutSnaps);
			Assert::IsFalse(initState.snappedOnCut);
			Assert::IsFalse(initState.pendingCutSnap);
			const SceneDescriptor activeAfterFirst = stage.ActiveHdr10PlusFallbackScene(staticBase);
			Assert::IsTrue(activeAfterFirst.valid);
			Assert::IsTrue(activeAfterFirst.source == SceneMetadataSource::Measured);
			Assert::AreEqual(static_cast<float>(firstPeak), activeAfterFirst.sceneMax.nits, 0.0f);
		}

		// Section 2 Test 3:
		// Missing P4 on a confirmed cut from bright (~1500 nits) to dark (~80 nits) holds the bright
		// value (never polluted by static MaxCLL 4000), preserves pendingCutSnap across cadence repeat
		// and subsequent missing-P4 frames, snaps cleanly in 1 frame on the first valid dark peak,
		// handles a second cut before any valid measurement (single snap), and clears pendingCutSnap
		// when dynamic metadata resumes.
		// In-test negative control: without pending cut-snap preservation, the first valid dark frame
		// only decays by alpha_release (~2.7% at 24p) and remains > 1400 nits.
		BEGIN_TEST_METHOD_ATTRIBUTE(MissingP4OnConfirmedCutPreservesPendingSnap)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MissingP4OnConfirmedCutPreservesPendingSnap)
		{
			constexpr double kFps24p = 24000.0 / 1001.0;
			constexpr double kStaticPeak = 4000.0;
			constexpr double kStaticFall = 400.0;
			constexpr double kBrightPeak = 1500.0;
			constexpr double kBrightAvg = 300.0;
			constexpr double kDarkPeak = 80.0;
			constexpr double kDarkAvg = 15.0;

			const auto brightIn = MakeP4Input(kBrightPeak, kBrightAvg, kStaticPeak, kStaticPeak, kStaticFall, true, true);
			double brightPeak = 0.0;
			double brightAvg = 0.0;
			Hdr10PlusDtmFallback::ResolveFallbackMeasurement(brightIn, brightPeak, brightAvg);
			Assert::IsTrue(brightPeak > 1480.0 && brightPeak < 1520.0);

			const auto darkIn = MakeP4Input(kDarkPeak, kDarkAvg, kStaticPeak, kStaticPeak, kStaticFall, true, true);
			double darkPeak = 0.0;
			double darkAvg = 0.0;
			Hdr10PlusDtmFallback::ResolveFallbackMeasurement(darkIn, darkPeak, darkAvg);
			Assert::IsTrue(darkPeak > 78.0 && darkPeak < 82.0);

			const auto missingIn = MakeP4Input(0.0, 0.0, kStaticPeak, kStaticPeak, kStaticFall, false, true);
			double missingPeak = 999.0;
			double missingAvg = 999.0;
			Hdr10PlusDtmFallback::ResolveFallbackMeasurement(missingIn, missingPeak, missingAvg);
			Assert::AreEqual(0.0, missingPeak, 0.0);
			Assert::AreEqual(0.0, missingAvg, 0.0);

			// 3A. Missing P4 on cut -> cadence repeat -> second missing-P4 non-cut -> valid dark peak -> next dark frame.
			{
				HostRegistry reg;
				DvHostStage stage(NoShadersLoader(), reg.Engage(), reg.Release());
				stage.PrepareHdr10PlusDtmFallback(true, false, brightPeak, brightAvg, kFps24p, false, true, false);
				const uint64_t brightPeakBits = DoubleBits(stage.Hdr10PlusFallbackState().trackedPeakNits);
				const uint64_t brightAvgBits = DoubleBits(stage.Hdr10PlusFallbackState().trackedAvgNits);

				// Cut frame with missing P4.
				stage.PrepareHdr10PlusDtmFallback(true, false, missingPeak, missingAvg, kFps24p, true, true, false);
				const Hdr10PlusDtmFallback::State& onCut = stage.Hdr10PlusFallbackState();
				Assert::AreEqual(brightPeakBits, DoubleBits(onCut.trackedPeakNits));
				Assert::AreEqual(brightAvgBits, DoubleBits(onCut.trackedAvgNits));
				Assert::IsTrue(onCut.pendingCutSnap);
				Assert::IsFalse(onCut.snappedOnCut);
				Assert::AreEqual<uint64_t>(0ull, onCut.cutSnaps);
				Assert::IsTrue(onCut.statusText.find("cut snap pending") != std::string::npos);
				Assert::IsTrue(stage.Hdr10PlusStatus().find("cut snap pending") != std::string::npos);

				// Cadence repeat preserves pendingCutSnap and held peak.
				stage.PrepareHdr10PlusDtmFallback(true, false, missingPeak, missingAvg, kFps24p, false, true, true);
				const Hdr10PlusDtmFallback::State& onRepeat = stage.Hdr10PlusFallbackState();
				Assert::AreEqual(brightPeakBits, DoubleBits(onRepeat.trackedPeakNits));
				Assert::IsTrue(onRepeat.pendingCutSnap);
				Assert::IsFalse(onRepeat.snappedOnCut);
				Assert::AreEqual<uint64_t>(0ull, onRepeat.cutSnaps);

				// Second missing-P4 non-cut frame preserves pendingCutSnap and held peak.
				stage.PrepareHdr10PlusDtmFallback(true, false, missingPeak, missingAvg, kFps24p, false, true, false);
				const Hdr10PlusDtmFallback::State& onMiss2 = stage.Hdr10PlusFallbackState();
				Assert::AreEqual(brightPeakBits, DoubleBits(onMiss2.trackedPeakNits));
				Assert::IsTrue(onMiss2.pendingCutSnap);
				Assert::IsFalse(onMiss2.snappedOnCut);
				Assert::AreEqual<uint64_t>(0ull, onMiss2.cutSnaps);
				Assert::IsTrue(onMiss2.statusText.find("cut snap pending") != std::string::npos);

				// First valid dark-shot measurement snaps immediately in 1 frame.
				stage.PrepareHdr10PlusDtmFallback(true, false, darkPeak, darkAvg, kFps24p, false, true, false);
				const Hdr10PlusDtmFallback::State& snapped = stage.Hdr10PlusFallbackState();
				Assert::AreEqual(darkPeak, snapped.trackedPeakNits, 0.0);
				Assert::AreEqual(darkAvg, snapped.trackedAvgNits, 0.0);
				Assert::IsFalse(snapped.pendingCutSnap);
				Assert::IsTrue(snapped.snappedOnCut);
				Assert::AreEqual<uint64_t>(1ull, snapped.cutSnaps);
				Assert::IsTrue(snapped.statusText.find("cut snap") != std::string::npos);
				Assert::IsTrue(snapped.statusText.find("pending") == std::string::npos);

				// Next valid dark frame clears snappedOnCut and preserves cutSnaps == 1.
				stage.PrepareHdr10PlusDtmFallback(true, false, darkPeak, darkAvg, kFps24p, false, true, false);
				const Hdr10PlusDtmFallback::State& postSnap = stage.Hdr10PlusFallbackState();
				Assert::IsFalse(postSnap.snappedOnCut);
				Assert::IsFalse(postSnap.pendingCutSnap);
				Assert::AreEqual<uint64_t>(1ull, postSnap.cutSnaps);
			}

			// 3B. Second cut before any valid measurement snaps cleanly once.
			{
				HostRegistry reg;
				DvHostStage stage(NoShadersLoader(), reg.Engage(), reg.Release());
				stage.PrepareHdr10PlusDtmFallback(true, false, brightPeak, brightAvg, kFps24p, false, true, false);
				stage.PrepareHdr10PlusDtmFallback(true, false, missingPeak, missingAvg, kFps24p, true, true, false);
				Assert::IsTrue(stage.Hdr10PlusFallbackState().pendingCutSnap);
				Assert::AreEqual<uint64_t>(0ull, stage.Hdr10PlusFallbackState().cutSnaps);

				// Second confirmed cut before any valid peak arrives.
				stage.PrepareHdr10PlusDtmFallback(true, false, missingPeak, missingAvg, kFps24p, true, true, false);
				Assert::AreEqual(brightPeak, stage.Hdr10PlusFallbackState().trackedPeakNits, 0.0);
				Assert::IsTrue(stage.Hdr10PlusFallbackState().pendingCutSnap);
				Assert::AreEqual<uint64_t>(0ull, stage.Hdr10PlusFallbackState().cutSnaps);

				// First valid dark measurement snaps exactly once.
				stage.PrepareHdr10PlusDtmFallback(true, false, darkPeak, darkAvg, kFps24p, false, true, false);
				const Hdr10PlusDtmFallback::State& snapped = stage.Hdr10PlusFallbackState();
				Assert::AreEqual(darkPeak, snapped.trackedPeakNits, 0.0);
				Assert::AreEqual(darkAvg, snapped.trackedAvgNits, 0.0);
				Assert::IsFalse(snapped.pendingCutSnap);
				Assert::IsTrue(snapped.snappedOnCut);
				Assert::AreEqual<uint64_t>(1ull, snapped.cutSnaps);
			}

			// 3C. OnDynamicMetadataPresent clears a pending cut snap so it cannot fire spuriously later.
			{
				HostRegistry reg;
				DvHostStage stage(NoShadersLoader(), reg.Engage(), reg.Release());
				stage.PrepareHdr10PlusDtmFallback(true, false, brightPeak, brightAvg, kFps24p, false, true, false);
				stage.PrepareHdr10PlusDtmFallback(true, false, missingPeak, missingAvg, kFps24p, true, true, false);
				Assert::IsTrue(stage.Hdr10PlusFallbackState().pendingCutSnap);

				// Dynamic metadata resumes.
				stage.PrepareHdr10PlusDtmFallback(true, true, brightPeak, brightAvg, kFps24p, false, true, false);
				Assert::IsFalse(stage.Hdr10PlusFallbackState().pendingCutSnap);
				Assert::IsFalse(stage.Hdr10PlusFallbackState().active);

				// Dynamic metadata drops later with a lower non-cut measurement -> must smoothly release, not snap.
				constexpr double kLaterDropNits = 1000.0;
				constexpr double kLaterDropAvg = 200.0;
				stage.PrepareHdr10PlusDtmFallback(true, false, kLaterDropNits, kLaterDropAvg, kFps24p, false, true, false);
				const Hdr10PlusDtmFallback::State& afterResume = stage.Hdr10PlusFallbackState();
				Assert::IsFalse(afterResume.pendingCutSnap);
				Assert::IsFalse(afterResume.snappedOnCut);
				Assert::AreEqual<uint64_t>(0ull, afterResume.cutSnaps);
				Assert::IsTrue(afterResume.trackedPeakNits > 1400.0 && afterResume.trackedPeakNits < brightPeak);
			}

			// 3D. Mandatory in-test negative control: without pending cut-snap preservation,
			// the first valid dark frame after a missing-P4 cut only decays by alpha_release (~2.7%).
			{
				Hdr10PlusDtmFallback::Tracker noPendingSnap;
				noPendingSnap.StepFallback(brightPeak, brightAvg, kFps24p, false);
				const auto& decayed = noPendingSnap.StepFallback(darkPeak, darkAvg, kFps24p, false);
				const double expectedReleaseAlpha = 1.0 - std::exp(
					-1.0 / (Hdr10PlusDtmFallback::kDefaultTauReleaseSeconds * kFps24p));
				const double actualReleaseFrac = (brightPeak - decayed.trackedPeakNits) / (brightPeak - darkPeak);
				Assert::AreEqual(expectedReleaseAlpha, actualReleaseFrac, 1e-9);
				Assert::IsTrue(decayed.trackedPeakNits > 1400.0);
				Assert::IsFalse(decayed.snappedOnCut);
				Assert::AreEqual<uint64_t>(0ull, decayed.cutSnaps);
			}
		}

		// Section 2 Test 4:
		// When P4 is never available across a 50-frame PQ HDR10 sequence (MaxCLL 1000 and 4000,
		// including confirmed cuts, cadence repeats, and invalid HDR10+ packets), the full
		// production chain produces bit-exact identical rendering parameters to ordinary static
		// mapping (hdr10PlusEnabled = false).
		// In-test negative control: on the exact same dark scene with valid P4 present (~150 nits
		// on a 100-nit target), ActiveHdr10PlusFallbackScene is valid, pl_hdr_metadata differs
		// (max_pq_y > 0), Hdr10PlusToneRunning() == true, and LastHdr10PlusCurve().identity == false.
		BEGIN_TEST_METHOD_ATTRIBUTE(MissingP4AlwaysMatchesOrdinaryStaticMapping)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MissingP4AlwaysMatchesOrdinaryStaticMapping)
		{
			constexpr double kFps24p = 24000.0 / 1001.0;
			const pl_frame target100 = MakeCpuTarget(0.005f, 100.0f);
			const HDRData master1000 = Bt2020Master(1000.0, 0.005, 1000.0, 200.0);
			const HDRData master4000 = Bt2020Master(4000.0, 0.005, 4000.0, 400.0);

			// Invalid ST 2094-40 packet (wrong country_code with hasIdentification = true).
			Hdr10PlusMetadata invalidPacket = MakeSentinelMetadata();
			invalidPacket.hasIdentification = true;
			invalidPacket.countryCode = 0xB4u;

			HostRegistry regAuto;
			HostRegistry regStatic;
			DvHostStage stageAuto(NoShadersLoader(), regAuto.Engage(), regAuto.Release());
			DvHostStage stageStatic(NoShadersLoader(), regStatic.Engage(), regStatic.Release());

			for (uint64_t f = 0ull; f < 50ull; ++f)
			{
				const HDRData& master = (f < 25ull) ? master1000 : master4000;
				const bool confirmedCut = (f == 10ull || f == 25ull || f == 35ull);
				const bool cadenceRepeat = (f == 12ull || f == 36ull);
				const Hdr10PlusMetadata* packet = (f == 20ull || f == 40ull) ? &invalidPacket : nullptr;

				const ChainResult autoRes = RunProductionChainFrame(
					stageAuto, master, true, true, false, 0.0, 0.0, packet,
					confirmedCut, cadenceRepeat, kFps24p, f + 1ull, target100);
				const ChainResult staticRes = RunProductionChainFrame(
					stageStatic, master, false, true, false, 0.0, 0.0, nullptr,
					confirmedCut, cadenceRepeat, kFps24p, f + 1ull, target100);

				Assert::IsFalse(autoRes.fallbackScene.valid);
				Assert::IsTrue(MappingPolicies::SameHdrMetadataBits(autoRes.hdr, staticRes.hdr));
				Assert::IsTrue(MappingPolicies::SameFloatBits(autoRes.hdr.max_pq_y, 0.0f));
				Assert::IsTrue(MappingPolicies::SameFloatBits(autoRes.hdr.avg_pq_y, 0.0f));
				Assert::IsTrue(MappingPolicies::SameFloatBits(autoRes.hdr.max_luma, static_cast<float>(master.masteringDisplayMaxLuminance)));
				Assert::IsTrue(MappingPolicies::SameFloatBits(autoRes.hdr.max_cll, static_cast<float>(master.maxCll)));
				Assert::IsTrue(MappingPolicies::SameFloatBits(autoRes.hdr.max_fall, static_cast<float>(master.maxFall)));
				Assert::IsTrue(autoRes.cmap.tone_mapping_function == staticRes.cmap.tone_mapping_function);
				Assert::IsTrue(autoRes.cmap.tone_mapping_function == &pl_tone_map_bt2390);
				Assert::AreEqual(staticRes.cmap.lut_size, autoRes.cmap.lut_size);
				Assert::AreEqual(256, autoRes.cmap.lut_size);
				Assert::IsFalse(stageAuto.Hdr10PlusToneRunning());
				Assert::IsTrue(stageAuto.LastHdr10PlusCurve().identity);
				Assert::IsTrue(stageAuto.Hdr10PlusStatus().find("awaiting valid measured peak") != std::string::npos);
			}

			// Mandatory in-test negative control: valid P4 (~150 nits) on the exact same dark scene
			// and 100-nit target activates measured fallback, alters pl_hdr_metadata, and runs non-identity curve.
			HostRegistry regP4;
			DvHostStage stageP4(NoShadersLoader(), regP4.Engage(), regP4.Release());
			const ChainResult p4Res = RunProductionChainFrame(
				stageP4, master4000, true, true, true, 150.0, 30.0, nullptr,
				false, false, kFps24p, 1ull, target100);
			const ChainResult staticCtrl = RunProductionChainFrame(
				stageStatic, master4000, false, true, false, 0.0, 0.0, nullptr,
				false, false, kFps24p, 51ull, target100);

			Assert::IsTrue(p4Res.fallbackScene.valid);
			Assert::IsFalse(MappingPolicies::SameHdrMetadataBits(p4Res.hdr, staticCtrl.hdr));
			Assert::IsTrue(p4Res.hdr.max_pq_y > 0.0f);
			Assert::IsTrue(p4Res.hdr.avg_pq_y > 0.0f);
			Assert::IsTrue(stageP4.Hdr10PlusToneRunning());
			Assert::IsFalse(stageP4.LastHdr10PlusCurve().identity);
		}
	};
}
