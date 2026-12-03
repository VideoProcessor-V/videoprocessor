/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// W5-2 (S3F-D1) Red-Team adversarial unit tests for Vpv::SceneDetector12:
//   1. 12-bit sub-LSB precision preservation vs 10-bit SceneDetector truncation negative controls
//      across DecodedDolbyVision422, PackedDolbyVision422 (direct SourceTap12 + shared FindSharedViewOf12),
//      and raw 16-bit lane buffers.
//   2. Exact 10-bit SceneDetectorResult::averageLuma (== averageLuma12 >> 2 in [0..1023]) contract
//      across the full [0..4095] 12-bit code sweep + P010 6-LSB padding mask + 8-bit UYVY.
//   3. Exact 4x derived-threshold parity with Bill's 10-bit SceneDetector across hard cuts, broad
//      spatial change at 44 -> 176 (P-06), settling, 1-frame flash rejection, 4-frame pending expiry,
//      dark sample (112 -> 448), near-black (96 -> 384, 9/10 dark-sample share), and 2 s cooldown.
//   4. ApplyResyncMask (VpIndicator::kFull vs slip/timing), generation bumps, stale-generation
//      protection, multi-host state + shared-DV-cache isolation, and null/empty/mismatched/unaligned
//      input safety.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <ColorSpace.h>
#include <SceneDetector.h>
#include <VideoFrameEncoding.h>
#include <VP-V/core/Indicator.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelUnpackReference.h>
#include <VP-V/modules/input/signal/DvTunnelTapLaw.h>
#include <VP-V/modules/input/source_analysis/AnalysisAxis10.h>
#include <VP-V/modules/input/source_analysis/SceneDetector12.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SceneDetector12TestsNs
{
	static_assert(Vpv::SceneDetector12::kScale10To12 == 4u, "10-bit to 12-bit scale must be 4x");
	static_assert(Vpv::SceneDetector12::kImmediateSampleDiffThreshold12 == 128u, "32 * 4 == 128");
	static_assert(Vpv::SceneDetector12::kSettlingSampleDiffThreshold12 == 96u, "24 * 4 == 96");
	static_assert(Vpv::SceneDetector12::kSettlingAverageLumaDiffMax12 == 256u, "64 * 4 == 256");
	static_assert(Vpv::SceneDetector12::kBroadSpatialAverageDiffMin12 == 176u, "44 * 4 == 176 (P-06)");
	static_assert(Vpv::SceneDetector12::kHardCutAverageDiffMin12 == 256u, "64 * 4 == 256");
	static_assert(Vpv::SceneDetector12::kDarkSampleMax12 == 448u, "112 * 4 == 448");
	static_assert(Vpv::SceneDetector12::kNearBlackAverageMax12 == 384u, "96 * 4 == 384");
	static_assert(Vpv::SceneDetector12::kHistogramBinWidth12 == 256u, "4096 / 16 == 256");

	constexpr int kTestWidth = 64;
	constexpr int kTestHeight = 36;
	constexpr uint64_t kFrameDuration24p = 417083ULL;

	struct SharedDvPoolGuard
	{
		SharedDvPoolGuard()
		{
			VpFrameAnalysis::ReleasePlanePool();
			VpFrameAnalysis::ResetDvTapRefusals();
		}
		~SharedDvPoolGuard()
		{
			VpFrameAnalysis::ReleasePlanePool();
			VpFrameAnalysis::ResetDvTapRefusals();
		}
		SharedDvPoolGuard(const SharedDvPoolGuard&) = delete;
		SharedDvPoolGuard& operator=(const SharedDvPoolGuard&) = delete;
	};

	inline void WriteLe16(uint8_t* dst, uint16_t v)
	{
		dst[0] = static_cast<uint8_t>(v & 0xFFu);
		dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
	}

	inline void WriteBe32(uint8_t* dst, uint32_t v)
	{
		dst[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
		dst[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
		dst[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
		dst[3] = static_cast<uint8_t>(v & 0xFFu);
	}

	// 12-bit DecodedDolbyVision422 frame (16-bit LE lanes carrying code12 << 4, plus 4:2:2 neutral chroma plane).
	struct DecodedDv12Frame
	{
		std::vector<uint8_t> bytes;
		VpvAnalysisLumaSource source;

		explicit DecodedDv12Frame(uint16_t uniformCode12 = 0, uint64_t generation = 1, bool fullRange = false)
		{
			const size_t rowBytes = static_cast<size_t>(kTestWidth) * sizeof(uint16_t);
			const size_t lumaBytes = rowBytes * static_cast<size_t>(kTestHeight);
			const size_t chromaBytes = rowBytes * static_cast<size_t>(kTestHeight);
			bytes.assign(lumaBytes + chromaBytes, 0);
			for (size_t i = 0; i < static_cast<size_t>(kTestWidth * kTestHeight); ++i)
				WriteLe16(bytes.data() + lumaBytes + i * sizeof(uint16_t), static_cast<uint16_t>(512u << 6));
			source.data = bytes.data();
			source.dataBytes = bytes.size();
			source.width = kTestWidth;
			source.height = kTestHeight;
			source.rowBytes = rowBytes;
			source.chromaRowBytes = rowBytes;
			source.format = AnalysisLumaFormat::DecodedDolbyVision422;
			source.encoding = VideoFrameEncoding::R210;
			source.colorspace = ColorSpace::BT_2020;
			source.generation = generation;
			source.fullRangeYuv = fullRange;
			source.limitedDomain = true;
			FillUniform(uniformCode12);
		}

		void FillUniform(uint16_t code12)
		{
			const uint16_t lane16 = static_cast<uint16_t>((code12 & 0xFFFu) << 4);
			for (int y = 0; y < kTestHeight; ++y)
				for (int x = 0; x < kTestWidth; ++x)
					WriteLe16(bytes.data() + (static_cast<size_t>(y) * static_cast<size_t>(kTestWidth) + static_cast<size_t>(x)) * sizeof(uint16_t), lane16);
		}
	};

	// 12-bit PackedDolbyVision422 tunnel frame (r210 big-endian, alignment 2: I[11:4] in G[7:0], I[3:0] in B[3:0]).
	struct PackedDv12Frame
	{
		std::vector<uint8_t> bytes;
		VpvAnalysisLumaSource source;

		explicit PackedDv12Frame(uint16_t uniformCode12 = 0, uint64_t generation = 1)
		{
			const size_t rowBytes = static_cast<size_t>(kTestWidth) * 4u;
			bytes.assign(rowBytes * static_cast<size_t>(kTestHeight), 0);
			source.data = bytes.data();
			source.dataBytes = bytes.size();
			source.width = kTestWidth;
			source.height = kTestHeight;
			source.rowBytes = rowBytes;
			source.format = Vpv::AnalysisLuma::kPackedDolbyVision422;
			source.encoding = VideoFrameEncoding::R210;
			source.colorspace = ColorSpace::BT_2020;
			source.generation = generation;
			source.rgbBitAlignment = 2;
			source.fullRangeYuv = false;
			source.limitedDomain = true;
			FillUniform(uniformCode12);
		}

		void FillUniform(uint16_t code12)
		{
			const uint32_t c12 = static_cast<uint32_t>(code12 & 0xFFFu);
			const uint32_t word = ((c12 >> 4) << 10) | (c12 & 0xFu);
			for (size_t i = 0; i < static_cast<size_t>(kTestWidth * kTestHeight); ++i)
				WriteBe32(bytes.data() + i * 4u, word);
		}
	};

	// 10-bit P010 frame (with optional 6-bit LSB padding garbage to verify 0xFFC0 masking in LumaRowReader::RowQ6).
	struct P010TestFrame
	{
		std::vector<uint8_t> bytes;
		VpvAnalysisLumaSource source;

		explicit P010TestFrame(uint16_t uniformCode10 = 0, uint8_t lowSixBits = 0, uint64_t generation = 1)
		{
			const size_t rowBytes = static_cast<size_t>(kTestWidth) * sizeof(uint16_t);
			const size_t lumaBytes = rowBytes * static_cast<size_t>(kTestHeight);
			const size_t chromaBytes = rowBytes * static_cast<size_t>(kTestHeight / 2);
			bytes.assign(lumaBytes + chromaBytes, 0);
			for (size_t i = 0; i < static_cast<size_t>(kTestWidth * (kTestHeight / 2)); ++i)
				WriteLe16(bytes.data() + lumaBytes + i * sizeof(uint16_t), static_cast<uint16_t>(512u << 6));
			source.data = bytes.data();
			source.dataBytes = bytes.size();
			source.width = kTestWidth;
			source.height = kTestHeight;
			source.rowBytes = rowBytes;
			source.chromaRowBytes = rowBytes;
			source.format = AnalysisLumaFormat::P010;
			source.encoding = VideoFrameEncoding::P010;
			source.colorspace = ColorSpace::REC_709;
			source.generation = generation;
			source.limitedDomain = true;
			FillUniform(uniformCode10, lowSixBits);
		}

		P010TestFrame(const P010TestFrame& other)
			: bytes(other.bytes), source(other.source)
		{
			source.data = bytes.data();
		}

		P010TestFrame& operator=(const P010TestFrame& other)
		{
			if (this != &other)
			{
				bytes = other.bytes;
				source = other.source;
				source.data = bytes.data();
			}
			return *this;
		}

		void FillUniform(uint16_t code10, uint8_t lowSixBits = 0)
		{
			const uint16_t word = static_cast<uint16_t>(((code10 & 0x3FFu) << 6) | (lowSixBits & 0x3Fu));
			for (size_t i = 0; i < static_cast<size_t>(kTestWidth * kTestHeight); ++i)
				WriteLe16(bytes.data() + i * sizeof(uint16_t), word);
		}

		// Sets the 32x18 grid sample (col, row) and its surrounding 2x2 cell to a specific 10-bit code.
		void SetGridCell(size_t col, size_t row, uint16_t code10, uint8_t lowSixBits = 0)
		{
			const uint16_t word = static_cast<uint16_t>(((code10 & 0x3FFu) << 6) | (lowSixBits & 0x3Fu));
			const size_t x0 = col * 2u;
			const size_t y0 = row * 2u;
			for (size_t dy = 0; dy < 2u && (y0 + dy) < static_cast<size_t>(kTestHeight); ++dy)
				for (size_t dx = 0; dx < 2u && (x0 + dx) < static_cast<size_t>(kTestWidth); ++dx)
					WriteLe16(bytes.data() + ((y0 + dy) * static_cast<size_t>(kTestWidth) + (x0 + dx)) * sizeof(uint16_t), word);
		}
	};

	// 8-bit UYVY 4:2:2 frame (verifies 8-bit -> 10-bit SampleLumaRow -> Q6 -> 12-bit path).
	struct Uyvy8Frame
	{
		std::vector<uint8_t> bytes;
		VpvAnalysisLumaSource source;

		explicit Uyvy8Frame(uint8_t uniformY8 = 16, uint64_t generation = 1)
		{
			const size_t rowBytes = static_cast<size_t>(kTestWidth) * 2u;
			bytes.assign(rowBytes * static_cast<size_t>(kTestHeight), 128u);
			for (size_t i = 0; i < static_cast<size_t>(kTestWidth * kTestHeight) / 2u; ++i)
			{
				bytes[i * 4u + 0u] = 128u;
				bytes[i * 4u + 1u] = uniformY8;
				bytes[i * 4u + 2u] = 128u;
				bytes[i * 4u + 3u] = uniformY8;
			}
			source.data = bytes.data();
			source.dataBytes = bytes.size();
			source.width = kTestWidth;
			source.height = kTestHeight;
			source.rowBytes = rowBytes;
			source.format = AnalysisLumaFormat::NativeYuv422;
			source.encoding = VideoFrameEncoding::UYVY;
			source.colorspace = ColorSpace::REC_709;
			source.generation = generation;
			source.limitedDomain = true;
		}
	};

	// CPU-unpacked DecodedDolbyVision422 view of a PackedDv12Frame's exact raw tunnel bytes, matching Bill's
	// CPU DV tunnel contract (Bill's untouched AnalysisLumaSource supports DecodedDolbyVision422, not VP-V's packed format).
	struct UnpackedDvForBill
	{
		std::vector<uint16_t> words;
		AnalysisLumaSource source;

		explicit UnpackedDvForBill(const PackedDv12Frame& packed)
		{
			const size_t planePixels = static_cast<size_t>(packed.source.width) * static_cast<size_t>(packed.source.height);
			words.assign(planePixels * 2u, 0u);
			DolbyVisionTunnelUnpackReference::UnpackFrame(
				packed.bytes.data(), packed.source.rowBytes, packed.source.width, packed.source.height,
				packed.source.encoding, packed.source.rgbBitAlignment == 1, words.data());
			const size_t rowBytes = static_cast<size_t>(packed.source.width) * sizeof(uint16_t);
			source.data = reinterpret_cast<const uint8_t*>(words.data());
			source.dataBytes = words.size() * sizeof(uint16_t);
			source.width = packed.source.width;
			source.height = packed.source.height;
			source.rowBytes = rowBytes;
			source.chromaRowBytes = rowBytes;
			source.format = AnalysisLumaFormat::DecodedDolbyVision422;
			source.encoding = packed.source.encoding;
			source.colorspace = packed.source.colorspace;
			source.generation = packed.source.generation;
		}
	};

	inline SceneDetectorInput MakeSourceInput(
		const AnalysisLumaSource& src,
		uint64_t seq,
		uint64_t generation = 1,
		uint64_t frameDuration = kFrameDuration24p,
		bool enabled = true)
	{
		SceneDetectorInput in;
		in.p010Luma = nullptr;
		in.width = static_cast<size_t>(src.width);
		in.height = static_cast<size_t>(src.height);
		in.strideBytes = src.rowBytes;
		in.sourceSequence = seq;
		in.timestamp = static_cast<int64_t>(seq * frameDuration);
		in.generation = generation;
		in.frameDuration = frameDuration;
		in.enabled = enabled;
		in.analysisSource = &src;
		return in;
	}

	inline SceneDetectorInput MakeLaneInput(
		const uint16_t* lane,
		size_t width,
		size_t height,
		size_t strideBytes,
		uint64_t seq,
		uint64_t generation = 1,
		uint64_t frameDuration = kFrameDuration24p,
		bool enabled = true)
	{
		SceneDetectorInput in;
		in.p010Luma = lane;
		in.width = width;
		in.height = height;
		in.strideBytes = strideBytes;
		in.sourceSequence = seq;
		in.timestamp = static_cast<int64_t>(seq * frameDuration);
		in.generation = generation;
		in.frameDuration = frameDuration;
		in.enabled = enabled;
		in.analysisSource = nullptr;
		return in;
	}

	inline void AssertTenBitParity(
		const SceneDetectorResult& bill,
		const Vpv::SceneDetector12Result& vpv12,
		const wchar_t* context)
	{
		const SceneDetectorResult& r12 = vpv12.result;
		Assert::AreEqual<int>(static_cast<int>(bill.status), static_cast<int>(r12.status), context);
		Assert::AreEqual(bill.safeBoundary, r12.safeBoundary, context);
		Assert::AreEqual<uint64_t>(bill.eventId, r12.eventId, context);
		Assert::AreEqual<uint32_t>(static_cast<uint32_t>(bill.eventFramesBack), static_cast<uint32_t>(r12.eventFramesBack), context);
		Assert::AreEqual<uint32_t>(static_cast<uint32_t>(bill.averageLuma), static_cast<uint32_t>(r12.averageLuma), context);
		// Exact integer-division law: floor(4*S / N) / 4 == floor(S / N), preserving the 2 extra 12-bit fractional bits.
		Assert::AreEqual<uint32_t>(static_cast<uint32_t>(bill.averageLuma), static_cast<uint32_t>(vpv12.averageLuma12 / 4u), context);
		Assert::AreEqual<uint64_t>(bill.sourceSequence, r12.sourceSequence, context);
		Assert::AreEqual<uint64_t>(bill.generation, r12.generation, context);
		Assert::AreEqual(bill.nearBlackEntry, r12.nearBlackEntry, context);
		Assert::AreEqual(bill.hardCutCandidate, r12.hardCutCandidate, context);
		Assert::AreEqual(bill.hardCutConfirmed, r12.hardCutConfirmed, context);
		Assert::AreEqual(bill.differenceEvaluated, r12.differenceEvaluated, context);
		Assert::AreEqual<uint32_t>(bill.immediateAverageLumaDifference, vpv12.immediateAverageLumaDifference12 / 4u, context);
		Assert::AreEqual<uint32_t>(bill.changedSampleCount, r12.changedSampleCount, context);
		Assert::AreEqual<uint32_t>(bill.sampleCount, r12.sampleCount, context);
		Assert::AreEqual<uint32_t>(bill.histogramDistance, r12.histogramDistance, context);
	}

	TEST_CLASS(SceneDetector12Tests)
	{
	public:
		// Deliverable 2a: 12-bit precision preservation vs 10-bit truncation negative controls on the exact same inputs.
		TEST_METHOD(TwelveBitSubLsbStepPreservedWhileTenBitTruncatesNegativeControl)
		{
			SharedDvPoolGuard poolGuard;

			// Case 1: DecodedDolbyVision422 + raw 16-bit lane subtle +2/4095 step (1024 -> 1026, i.e. 256.0 -> 256.5 on 10-bit axis).
			DecodedDv12Frame dvA(1024u);
			DecodedDv12Frame dvB(1026u);
			Assert::IsTrue(dvA.source.IsValid());
			Assert::IsTrue(dvB.source.IsValid());

			Vpv::SceneDetector12 det12;
			::SceneDetector billDet;   // Same-input 10-bit truncation negative control

			const Vpv::SceneDetector12Result vpv1 = det12.Analyze12(MakeSourceInput(dvA.source, 1), nullptr, &dvA.source);
			const Vpv::SceneDetector12Result vpv2 = det12.Analyze12(MakeSourceInput(dvB.source, 2), nullptr, &dvB.source);
			const SceneDetectorResult bill1 = billDet.Analyze(MakeSourceInput(dvA.source, 1));
			const SceneDetectorResult bill2 = billDet.Analyze(MakeSourceInput(dvB.source, 2));

			Assert::AreEqual<uint32_t>(1024u, static_cast<uint32_t>(vpv1.averageLuma12), L"frame 1 exact 12-bit luma");
			Assert::AreEqual<uint32_t>(1026u, static_cast<uint32_t>(vpv2.averageLuma12), L"frame 2 preserves +2 sub-10-bit step");
			Assert::AreEqual<uint32_t>(2u, vpv2.immediateAverageLumaDifference12, L"12-bit detector measures exact +2 luma step");
			Assert::AreEqual<uint32_t>(1026u, static_cast<uint32_t>(det12.LastAverageLuma12()));
			Assert::AreEqual<uint32_t>(2u, det12.LastImmediateAverageLumaDifference12());
			Assert::AreEqual<uint32_t>(256u, static_cast<uint32_t>(vpv2.result.averageLuma), L"downstream averageLuma stays 10-bit");

			// Negative control on the exact same DecodedDolbyVision422 buffers: 10-bit >> 6 truncates 1026 >> 2 = 256 (0 diff).
			Assert::AreEqual<uint32_t>(256u, static_cast<uint32_t>(bill1.averageLuma));
			Assert::AreEqual<uint32_t>(256u, static_cast<uint32_t>(bill2.averageLuma));
			Assert::AreEqual<uint32_t>(0u, bill2.immediateAverageLumaDifference,
				L"negative control: 10-bit truncation loses the sub-LSB 12-bit step completely");

			// Same sub-LSB step via raw 16-bit lane (P016 / MSB-aligned uint16_t without AnalysisLumaSource).
			const std::vector<uint16_t> laneA(static_cast<size_t>(kTestWidth * kTestHeight), static_cast<uint16_t>(1024u << 4));
			const std::vector<uint16_t> laneB(static_cast<size_t>(kTestWidth * kTestHeight), static_cast<uint16_t>(1027u << 4));
			Vpv::SceneDetector12 laneDet12;
			::SceneDetector laneBillDet;
			const size_t stride = static_cast<size_t>(kTestWidth) * sizeof(uint16_t);
			(void)laneDet12.Analyze12(MakeLaneInput(laneA.data(), kTestWidth, kTestHeight, stride, 1));
			const Vpv::SceneDetector12Result laneOut = laneDet12.Analyze12(MakeLaneInput(laneB.data(), kTestWidth, kTestHeight, stride, 2));
			(void)laneBillDet.Analyze(MakeLaneInput(laneA.data(), kTestWidth, kTestHeight, stride, 1));
			const SceneDetectorResult laneBill = laneBillDet.Analyze(MakeLaneInput(laneB.data(), kTestWidth, kTestHeight, stride, 2));
			Assert::AreEqual<uint32_t>(1027u, static_cast<uint32_t>(laneOut.averageLuma12));
			Assert::AreEqual<uint32_t>(3u, laneOut.immediateAverageLumaDifference12);
			Assert::AreEqual<uint32_t>(0u, laneBill.immediateAverageLumaDifference,
				L"negative control: >> 6 on raw 16-bit lane zeroes bits 5..4");

			// Case 2: Sub-LSB near-black entry boundary (386 -> 384 in PackedDolbyVision422, direct SourceTap12 AND ShareViewOf12).
			// 386 > 384 (not near-black in 12-bit) -> 384 <= 384 (near-black entry in 12-bit!).
			// Negative control: Bill's 10-bit SampleLuma truncates 386 >> 2 = 96 <= 96 on frame 1, so frame 2 misses nearBlackEntry!
			PackedDv12Frame packedAbove(386u);
			PackedDv12Frame packedEntry(384u);
			Assert::IsTrue(packedAbove.source.IsValid());
			Assert::IsTrue(packedEntry.source.IsValid());
			UnpackedDvForBill billAbove(packedAbove);
			UnpackedDvForBill billEntry(packedEntry);
			Assert::IsTrue(billAbove.source.IsValid());
			Assert::IsTrue(billEntry.source.IsValid());

			for (int sharedMode = 0; sharedMode < 2; ++sharedMode)
			{
				const int hostToken = 10 + sharedMode;
				const void* hostKey = (sharedMode == 1) ? static_cast<const void*>(&hostToken) : nullptr;
				VpSkeleton::SourceFrameView shared1, shared2;
				if (sharedMode == 1)
				{
					Assert::IsTrue(VpFrameAnalysis::ShareViewOf12(1, packedAbove.source, shared1, hostKey));
					Assert::IsTrue(VpFrameAnalysis::ShareViewOf12(2, packedEntry.source, shared2, hostKey));
				}

				Vpv::SceneDetector12 dvDet12;
				::SceneDetector dvBillDet;
				const Vpv::SceneDetector12Result d1 = dvDet12.Analyze12(MakeSourceInput(packedAbove.source, 1), hostKey, &packedAbove.source);
				const Vpv::SceneDetector12Result d2 = dvDet12.Analyze12(MakeSourceInput(packedEntry.source, 2), hostKey, &packedEntry.source);
				const SceneDetectorResult b1 = dvBillDet.Analyze(MakeSourceInput(billAbove.source, 1));
				const SceneDetectorResult b2 = dvBillDet.Analyze(MakeSourceInput(billEntry.source, 2));

				Assert::IsFalse(d1.nearBlack, L"386 > 384 is above 12-bit near-black");
				Assert::IsFalse(d1.result.nearBlackEntry);
				Assert::IsTrue(d2.nearBlack, L"384 <= 384 enters 12-bit near-black");
				Assert::IsTrue(d2.result.nearBlackEntry, L"12-bit detector fires nearBlackEntry on 386 -> 384");
				Assert::IsTrue(d2.result.safeBoundary, L"12-bit detector emits safeBoundary on 386 -> 384");
				Assert::AreEqual<uint32_t>(2u, d2.immediateAverageLumaDifference12);

				// Negative control: 10-bit truncation misclassified frame 1 (386 >> 2 == 96 <= 96) as already near-black!
				Assert::IsTrue(b1.nearBlackEntry, L"negative control: 10-bit truncates 386 -> 96 and fires prematurely on frame 1");
				Assert::IsFalse(b2.nearBlackEntry, L"negative control: 10-bit misses the actual 386 -> 384 entry on frame 2");
				Assert::IsFalse(b2.safeBoundary);
			}

			// Case 3: Sub-LSB immediate sample-diff quantization artifact (403 -> 529: true 12-bit diff = 126 < 128,
			// whereas 10-bit truncated codes 529 >> 2 = 132 vs 403 >> 2 = 100 give 32 >= 32 false changed-sample spike!).
			DecodedDv12Frame subThreshA(403u);
			DecodedDv12Frame subThreshB(529u);
			Vpv::SceneDetector12 diffDet12;
			::SceneDetector diffBillDet;
			(void)diffDet12.Analyze12(MakeSourceInput(subThreshA.source, 1), nullptr, &subThreshA.source);
			const Vpv::SceneDetector12Result diff12 = diffDet12.Analyze12(MakeSourceInput(subThreshB.source, 2), nullptr, &subThreshB.source);
			(void)diffBillDet.Analyze(MakeSourceInput(subThreshA.source, 1));
			const SceneDetectorResult diff10 = diffBillDet.Analyze(MakeSourceInput(subThreshB.source, 2));

			Assert::AreEqual<uint32_t>(126u, diff12.immediateAverageLumaDifference12);
			Assert::AreEqual<uint32_t>(0u, diff12.result.changedSampleCount, L"126 < 128: zero changed samples in true 12-bit");
			Assert::AreEqual<uint32_t>(576u, diff10.changedSampleCount,
				L"negative control: 10-bit boundary quantization inflates 126/4 = 31.5 diff to 32 and marks all 576 samples changed");
		}

		// Deliverable 2b: Exact 10-bit SceneDetectorResult::averageLuma (== averageLuma12 >> 2 in [0..1023]) across full [0..4095].
		TEST_METHOD(TenBitAverageLumaContractHoldsAcrossFullTwelveBitSweep)
		{
			DecodedDv12Frame frame(0u);
			Vpv::SceneDetector12 det12;

			for (uint32_t code12 = 0u; code12 <= 4095u; ++code12)
			{
				frame.FillUniform(static_cast<uint16_t>(code12));
				const uint64_t seq = static_cast<uint64_t>(code12) + 1ULL;
				const Vpv::SceneDetector12Result r = det12.Analyze12(MakeSourceInput(frame.source, seq), nullptr, &frame.source);

				Assert::AreEqual<uint32_t>(code12, static_cast<uint32_t>(r.averageLuma12), L"exact 12-bit averageLuma12");
				Assert::AreEqual<uint32_t>(code12 >> 2u, static_cast<uint32_t>(r.result.averageLuma),
					L"UpdateNlsForFrame contract: averageLuma == averageLuma12 >> 2");
				Assert::IsTrue(r.result.averageLuma <= 1023u, L"averageLuma bounded to 10-bit [0..1023]");
				Assert::AreEqual(code12 <= 384u, r.nearBlack, L"nearBlack cutoff exact at 384 across [0..4095]");
			}

			// Verify drop-in Analyze() wrapper at key anchors (black, near-black, studio black, mid, studio white, peak 4095).
			const uint16_t anchors[] = { 0u, 3u, 256u, 383u, 384u, 385u, 448u, 2048u, 3760u, 4092u, 4095u };
			uint64_t seq = 5000ULL;
			for (size_t i = 0; i < sizeof(anchors) / sizeof(anchors[0]); ++i)
			{
				frame.FillUniform(anchors[i]);
				const SceneDetectorResult dropIn = det12.Analyze(MakeSourceInput(frame.source, ++seq), nullptr, &frame.source);
				Assert::AreEqual<uint32_t>(static_cast<uint32_t>(anchors[i]) >> 2u, static_cast<uint32_t>(dropIn.averageLuma));
				Assert::AreEqual<uint32_t>(static_cast<uint32_t>(anchors[i]), static_cast<uint32_t>(det12.LastAverageLuma12()));
			}

			// Verify P010 6-bit LSB padding garbage (0x3F) is masked off by LumaRowReader::RowQ6 (0xFFC0) and never pollutes 12-bit codes,
			// whereas a genuine DecodedDolbyVision422 plane preserves bits 5..4 (negative control).
			P010TestFrame p010WithPaddingGarbage(200u, 0x3Fu);
			DecodedDv12Frame dvWithFractionBits(static_cast<uint16_t>((200u << 2) | 3u));
			Vpv::SceneDetector12 p010Det, dvDet;
			const Vpv::SceneDetector12Result p010Res = p010Det.Analyze12(MakeSourceInput(p010WithPaddingGarbage.source, 1), nullptr, &p010WithPaddingGarbage.source);
			const Vpv::SceneDetector12Result dvRes = dvDet.Analyze12(MakeSourceInput(dvWithFractionBits.source, 1), nullptr, &dvWithFractionBits.source);
			Assert::AreEqual<uint32_t>(800u, static_cast<uint32_t>(p010Res.averageLuma12),
				L"P010 low 6 padding bits must be masked to 0 (200 * 4 == 800)");
			Assert::AreEqual<uint32_t>(200u, static_cast<uint32_t>(p010Res.result.averageLuma));
			Assert::AreEqual<uint32_t>(803u, static_cast<uint32_t>(dvRes.averageLuma12),
				L"negative control: DecodedDolbyVision422 keeps the 2 fractional bits (803)");

			// Verify 8-bit UYVY (NativeYuv422): Y8 = 128 -> code10 = 512 -> code12 = 2048 -> averageLuma = 512.
			Uyvy8Frame uyvy(128u);
			Assert::IsTrue(uyvy.source.IsValid());
			Vpv::SceneDetector12 uyvyDet;
			const Vpv::SceneDetector12Result uyvyRes = uyvyDet.Analyze12(MakeSourceInput(uyvy.source, 1), nullptr, &uyvy.source);
			Assert::AreEqual<uint32_t>(2048u, static_cast<uint32_t>(uyvyRes.averageLuma12));
			Assert::AreEqual<uint32_t>(512u, static_cast<uint32_t>(uyvyRes.result.averageLuma));
		}

		// Deliverable 2c: Exact 4x threshold parity with Bill's 10-bit SceneDetector across synthetic scene scenarios.
		TEST_METHOD(FourTimesThresholdParityMatchesTenBitSceneDetectorAcrossScenarios)
		{
			// Scenario 1 (Patch P-06): Broad spatial change threshold 44 -> 176.
			// Step 148 -> 191 (diff10 = 43, diff12 = 172 < 176) crosses histogram bin 2 -> 3? 148/64 = 2, 191/64 = 2;
			// use 149 -> 192 (diff10 = 43, diff12 = 172 < 176, 149/64 = 2 -> 192/64 = 3 so histogramDistance = 1000 >= 55 and
			// changedSampleCount = 576 >= 259; ONLY broadSpatialChange avgDiff >= 44 / 176 gates it!).
			{
				P010TestFrame base149(149u);
				P010TestFrame below192(192u);   // diff10 = 43 (< 44), diff12 = 172 (< 176)
				P010TestFrame exact193(193u);   // diff10 = 44 (>= 44), diff12 = 176 (>= 176)

				::SceneDetector billBelow;
				Vpv::SceneDetector12 vpvBelow;
				AssertTenBitParity(
					billBelow.Analyze(MakeSourceInput(base149.source, 1)),
					vpvBelow.Analyze12(MakeSourceInput(base149.source, 1), nullptr, &base149.source),
					L"P-06 warmup");
				const SceneDetectorResult bBelow = billBelow.Analyze(MakeSourceInput(below192.source, 2));
				const Vpv::SceneDetector12Result vBelow = vpvBelow.Analyze12(MakeSourceInput(below192.source, 2), nullptr, &below192.source);
				AssertTenBitParity(bBelow, vBelow, L"P-06 below 44/176 (172 must NOT trigger hardCutCandidate)");
				Assert::AreEqual<uint32_t>(172u, vBelow.immediateAverageLumaDifference12);
				Assert::AreEqual<uint32_t>(576u, vBelow.result.changedSampleCount);
				Assert::AreEqual<uint32_t>(1000u, vBelow.result.histogramDistance);
				Assert::IsFalse(vBelow.result.hardCutCandidate,
					L"P-06 proof: 172 (>= unscaled 44, < scaled 176) must NOT trigger broadSpatialChange");

				// Exact threshold positive companion (diff10 = 44, diff12 = 176): BOTH trigger hardCutCandidate!
				::SceneDetector billAt;
				Vpv::SceneDetector12 vpvAt;
				(void)billAt.Analyze(MakeSourceInput(base149.source, 1));
				(void)vpvAt.Analyze12(MakeSourceInput(base149.source, 1), nullptr, &base149.source);
				const SceneDetectorResult bAt = billAt.Analyze(MakeSourceInput(exact193.source, 2));
				const Vpv::SceneDetector12Result vAt = vpvAt.Analyze12(MakeSourceInput(exact193.source, 2), nullptr, &exact193.source);
				AssertTenBitParity(bAt, vAt, L"P-06 at 44/176");
				Assert::AreEqual<uint32_t>(176u, vAt.immediateAverageLumaDifference12);
				Assert::IsTrue(vAt.result.hardCutCandidate, L"176 >= 176 triggers hardCutCandidate matching Bill's 44 >= 44");
			}

			// Scenario 2: Hard cut + 1-frame settle + delayed 2-frame settle + 1-frame flash rejection + 4-frame expiry.
			{
				::SceneDetector bill;
				Vpv::SceneDetector12 vpv;
				const uint16_t script[] = {
					// Cut 256 -> 768, settle at 768 (confirms on frame 3, eventFramesBack == 1), then advance past 48-frame cooldown
					256u, 768u, 768u,
				};
				uint64_t seq = 0;
				for (size_t i = 0; i < sizeof(script) / sizeof(script[0]); ++i)
				{
					P010TestFrame f(script[i]);
					++seq;
					const SceneDetectorResult b = bill.Analyze(MakeSourceInput(f.source, seq));
					const Vpv::SceneDetector12Result v = vpv.Analyze12(MakeSourceInput(f.source, seq), nullptr, &f.source);
					AssertTenBitParity(b, v, L"hard cut settle parity");
					if (i == 2)
					{
						Assert::IsTrue(v.result.hardCutConfirmed);
						Assert::IsTrue(v.result.safeBoundary);
						Assert::AreEqual<uint32_t>(1u, static_cast<uint32_t>(v.result.eventFramesBack));
					}
				}
				// Advance 50 steady frames so the 48-frame (2 s @ 24p) cooldown expires on both detectors.
				for (int k = 0; k < 50; ++k)
				{
					P010TestFrame f(768u);
					++seq;
					AssertTenBitParity(
						bill.Analyze(MakeSourceInput(f.source, seq)),
						vpv.Analyze12(MakeSourceInput(f.source, seq), nullptr, &f.source),
						L"cooldown drain parity");
				}
				// 1-frame flash (768 -> 200 -> 768 -> 768): neither confirms a boundary.
				const uint16_t flash[] = { 200u, 768u, 768u };
				for (size_t i = 0; i < sizeof(flash) / sizeof(flash[0]); ++i)
				{
					P010TestFrame f(flash[i]);
					++seq;
					const SceneDetectorResult b = bill.Analyze(MakeSourceInput(f.source, seq));
					const Vpv::SceneDetector12Result v = vpv.Analyze12(MakeSourceInput(f.source, seq), nullptr, &f.source);
					AssertTenBitParity(b, v, L"1-frame flash rejection parity");
					Assert::IsFalse(v.result.safeBoundary);
				}
				// Unsettled 4-frame drift expiry (768 -> 300 candidate, then 4 unsettled steps 380, 460, 540, 620 -> expires without confirm).
				const uint16_t drift[] = { 300u, 380u, 460u, 540u, 620u, 620u };
				for (size_t i = 0; i < sizeof(drift) / sizeof(drift[0]); ++i)
				{
					P010TestFrame f(drift[i]);
					++seq;
					const SceneDetectorResult b = bill.Analyze(MakeSourceInput(f.source, seq));
					const Vpv::SceneDetector12Result v = vpv.Analyze12(MakeSourceInput(f.source, seq), nullptr, &f.source);
					AssertTenBitParity(b, v, L"4-frame pending expiry parity");
					Assert::IsFalse(v.result.hardCutConfirmed);
					Assert::IsFalse(v.result.safeBoundary);
				}
			}

			// Scenario 3: Dark sample cutoff (112 -> 448) & near-black (96 -> 384, 518/576 dark-sample share) + cooldown suppression.
			{
				::SceneDetector bill;
				Vpv::SceneDetector12 vpv;
				P010TestFrame bright(220u);
				AssertTenBitParity(
					bill.Analyze(MakeSourceInput(bright.source, 1)),
					vpv.Analyze12(MakeSourceInput(bright.source, 1), nullptr, &bright.source),
					L"dark share warmup");

				// Construct 517 samples at 0 and 59 samples at 113 (452 > 448): averageLuma10 = 11 <= 96 (avg12 = 46 <= 384),
				// but darkSampleCount == 517 < 518 (576 * 9 / 10), so nearBlack MUST be false on both!
				P010TestFrame dark517(0u);
				size_t placed = 0;
				for (size_t r = 0; r < Vpv::SceneDetector12::kRows && placed < 59u; ++r)
					for (size_t c = 0; c < Vpv::SceneDetector12::kColumns && placed < 59u; ++c, ++placed)
						dark517.SetGridCell(c, r, 113u);   // 113 * 4 = 452 > 448 (not dark)

				const SceneDetectorResult b517 = bill.Analyze(MakeSourceInput(dark517.source, 2));
				const Vpv::SceneDetector12Result v517 = vpv.Analyze12(MakeSourceInput(dark517.source, 2), nullptr, &dark517.source);
				AssertTenBitParity(b517, v517, L"517 dark samples (< 518) veto near-black");
				Assert::AreEqual<uint32_t>(46u, static_cast<uint32_t>(v517.averageLuma12), L"exact 12-bit mean floor(59*452/576) == 46");
				Assert::IsFalse(v517.nearBlack);
				Assert::IsFalse(v517.result.nearBlackEntry);

				// Lower just ONE of those 59 cells from 113 (452) to 112 (448 <= 448): darkSampleCount == 518 >= 518 -> nearBlackEntry!
				P010TestFrame dark518 = dark517;
				dark518.SetGridCell(0, 0, 112u);   // 112 * 4 = 448 <= kDarkSampleMax12
				const SceneDetectorResult b518 = bill.Analyze(MakeSourceInput(dark518.source, 3));
				const Vpv::SceneDetector12Result v518 = vpv.Analyze12(MakeSourceInput(dark518.source, 3), nullptr, &dark518.source);
				AssertTenBitParity(b518, v518, L"518 dark samples at 112/448 trigger nearBlackEntry");
				Assert::IsTrue(v518.nearBlack);
				Assert::IsTrue(v518.result.nearBlackEntry);
				Assert::IsTrue(v518.result.safeBoundary);

				// Cooldown suppression: bounce back to bright (frame 4) then re-enter dark518 (frame 5 within 2 s cooldown).
				(void)bill.Analyze(MakeSourceInput(bright.source, 4));
				(void)vpv.Analyze12(MakeSourceInput(bright.source, 4), nullptr, &bright.source);
				const SceneDetectorResult bSuppressed = bill.Analyze(MakeSourceInput(dark518.source, 5));
				const Vpv::SceneDetector12Result vSuppressed = vpv.Analyze12(MakeSourceInput(dark518.source, 5), nullptr, &dark518.source);
				AssertTenBitParity(bSuppressed, vSuppressed, L"cooldown suppresses safeBoundary while keeping nearBlackEntry");
				Assert::IsFalse(vSuppressed.result.safeBoundary);
				Assert::IsTrue(vSuppressed.result.nearBlackEntry);
				Assert::AreEqual<uint64_t>(0ULL, vSuppressed.result.eventId);
			}
		}

		// Deliverable 2d (Part 1): ApplyResyncMask (kFull vs non-kFull), generation bump, and stale-generation protection.
		TEST_METHOD(ApplyResyncMaskAndGenerationTransitionsIsolateHistory)
		{
			DecodedDv12Frame sceneA(1024u, 5ULL);
			DecodedDv12Frame sceneB(3072u, 5ULL);
			DecodedDv12Frame dark(128u, 5ULL);

			// Negative control first: non-kFull indicator bits (0, kContinuity, kTiming) MUST NOT reset a pending hard cut.
			Vpv::SceneDetector12 controlDet;
			(void)controlDet.Analyze12(MakeSourceInput(sceneA.source, 1, 5ULL), nullptr, &sceneA.source);
			Assert::IsTrue(controlDet.Analyze12(MakeSourceInput(sceneB.source, 2, 5ULL), nullptr, &sceneB.source).result.hardCutCandidate);
			Assert::IsFalse(controlDet.ApplyResyncMask(0u, 5ULL));
			const uint32_t nonFullMask = VpIndicator::Bit(VpIndicator::kContinuity) |
				VpIndicator::Bit(VpIndicator::kTiming) |
				VpIndicator::Bit(VpIndicator::kSettingsMotion);
			Assert::IsFalse(controlDet.ApplyResyncMask(nonFullMask, 5ULL),
				L"slip/timing/settings bits without kFull must leave SceneDetector12 history intact");
			const Vpv::SceneDetector12Result controlConfirm = controlDet.Analyze12(MakeSourceInput(sceneB.source, 3, 5ULL), nullptr, &sceneB.source);
			Assert::IsTrue(controlConfirm.result.hardCutConfirmed,
				L"negative control: without kFull reset, pending cut confirms on frame 3");
			Assert::AreEqual<uint64_t>(1ULL, controlConfirm.result.eventId);

			// Positive test: ApplyResyncMask with kFull clears cooldown, pending hard cut, and Last* telemetry, while keeping monotonic eventId.
			Vpv::SceneDetector12 det;
			(void)det.Analyze12(MakeSourceInput(sceneA.source, 1, 5ULL), nullptr, &sceneA.source);
			const Vpv::SceneDetector12Result firstEvent = det.Analyze12(MakeSourceInput(dark.source, 2, 5ULL), nullptr, &dark.source);
			Assert::IsTrue(firstEvent.result.safeBoundary, L"initial near-black boundary arms cooldown");
			Assert::AreEqual<uint64_t>(1ULL, firstEvent.result.eventId);

			// Arm a pending hard cut while inside cooldown, then fire kFull resync at the same generation (DR-R3-scene).
			(void)det.Analyze12(MakeSourceInput(sceneB.source, 3, 5ULL), nullptr, &sceneB.source);
			Assert::IsTrue(det.LastAverageLuma12() > 0u);
			Assert::IsTrue(det.ApplyResyncMask(VpIndicator::Bit(VpIndicator::kFull), 5ULL));
			Assert::AreEqual<uint64_t>(5ULL, det.Generation());
			Assert::AreEqual<uint32_t>(0u, static_cast<uint32_t>(det.LastAverageLuma12()));
			Assert::AreEqual<uint32_t>(0u, det.LastImmediateAverageLumaDifference12());
			Assert::IsFalse(det.LastNearBlack());

			// Next frame at generation 5 starts fresh in Warming (no inherited pending cut, AND prior cooldown was cleared!).
			const Vpv::SceneDetector12Result postResyncWarm = det.Analyze12(MakeSourceInput(sceneB.source, 4, 5ULL), nullptr, &sceneB.source);
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Warming), static_cast<int>(postResyncWarm.result.status));
			Assert::IsFalse(postResyncWarm.result.hardCutCandidate);
			Assert::IsFalse(postResyncWarm.result.hardCutConfirmed);
			Assert::IsFalse(postResyncWarm.result.differenceEvaluated);

			// Entering near-black immediately after kFull fires a fresh boundary (proving cooldown was cleared) with monotonic eventId == 2!
			const Vpv::SceneDetector12Result secondEvent = det.Analyze12(MakeSourceInput(dark.source, 5, 5ULL), nullptr, &dark.source);
			Assert::IsTrue(secondEvent.result.safeBoundary);
			Assert::AreEqual<uint64_t>(2ULL, secondEvent.result.eventId, L"m_nextEventId stays strictly monotonic across Reset");

			// Generation bump (5 -> 6) and stale-generation ApplyResyncMask protection:
			// Arm pending cut at gen 6, then verify stale gen 2 cannot survive when Analyze12 runs with current gen 7.
			(void)det.Analyze12(MakeSourceInput(sceneA.source, 6, 6ULL), nullptr, &sceneA.source);
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Warming),
				static_cast<int>(det.Analyze12(MakeSourceInput(sceneB.source, 7, 7ULL), nullptr, &sceneB.source).result.status),
				L"generation bump 6 -> 7 resets to Warming");
			(void)det.Analyze12(MakeSourceInput(sceneA.source, 8, 7ULL), nullptr, &sceneA.source);   // pending hard cut armed at gen 7
			Assert::IsFalse(det.ApplyResyncMask(0u, 2ULL), L"non-kFull stale generation is ignored");
			Assert::AreEqual<uint64_t>(7ULL, det.Generation(), L"generation 7 preserved when non-kFull stale mask is ignored");
			// Even if kFull is called with stale generation 2, an Analyze12 call at generation 7 immediately re-syncs to 7 in Warming.
			Assert::IsTrue(det.ApplyResyncMask(VpIndicator::Bit(VpIndicator::kFull), 2ULL));
			const Vpv::SceneDetector12Result resyncedGen7 = det.Analyze12(MakeSourceInput(sceneA.source, 9, 7ULL), nullptr, &sceneA.source);
			Assert::AreEqual<uint64_t>(7ULL, det.Generation());
			Assert::AreEqual<uint64_t>(7ULL, resyncedGen7.result.generation);
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Warming), static_cast<int>(resyncedGen7.result.status));
			Assert::IsFalse(resyncedGen7.result.hardCutConfirmed);
		}

		// Deliverable 2d (Part 2): Multi-host instance isolation + per-host FindSharedViewOf12 cache isolation.
		TEST_METHOD(MultiHostInstancesAndSharedDvCacheNeverCrossContaminate)
		{
			SharedDvPoolGuard poolGuard;

			Vpv::SceneDetector12 hostADet;
			Vpv::SceneDetector12 hostBDet;
			const void* hostA = &hostADet;
			const void* hostB = &hostBDet;

			PackedDv12Frame aFrame1(600u, 1ULL);
			PackedDv12Frame aFrame2(2800u, 1ULL);
			PackedDv12Frame bSteady(1500u, 1ULL);

			VpSkeleton::SourceFrameView viewA1, viewA2, viewB1, viewB2;
			Assert::IsTrue(VpFrameAnalysis::ShareViewOf12(10ULL, aFrame1.source, viewA1, hostA));
			Assert::IsTrue(VpFrameAnalysis::ShareViewOf12(10ULL, bSteady.source, viewB1, hostB));

			// Warm both hosts on sequence 10 with distinct cached 12-bit DV planes at the SAME sequence number.
			const Vpv::SceneDetector12Result a1 = hostADet.Analyze12(MakeSourceInput(aFrame1.source, 10ULL, 1ULL), hostA, &aFrame1.source);
			const Vpv::SceneDetector12Result b1 = hostBDet.Analyze12(MakeSourceInput(bSteady.source, 10ULL, 1ULL), hostB, &bSteady.source);
			Assert::AreEqual<uint32_t>(600u, static_cast<uint32_t>(a1.averageLuma12));
			Assert::AreEqual<uint32_t>(1500u, static_cast<uint32_t>(b1.averageLuma12));

			// Advance sequence 11: hostA sees a hard-cut candidate (600 -> 2800), while hostB stays steady (1500 -> 1500).
			Assert::IsTrue(VpFrameAnalysis::ShareViewOf12(11ULL, aFrame2.source, viewA2, hostA));
			Assert::IsTrue(VpFrameAnalysis::ShareViewOf12(11ULL, bSteady.source, viewB2, hostB));
			const Vpv::SceneDetector12Result a2 = hostADet.Analyze12(MakeSourceInput(aFrame2.source, 11ULL, 1ULL), hostA, &aFrame2.source);
			const Vpv::SceneDetector12Result b2 = hostBDet.Analyze12(MakeSourceInput(bSteady.source, 11ULL, 1ULL), hostB, &bSteady.source);
			Assert::IsTrue(a2.result.hardCutCandidate);
			Assert::IsFalse(b2.result.hardCutCandidate);
			Assert::AreEqual<uint32_t>(0u, b2.immediateAverageLumaDifference12);

			// Reset hostB via kFull and release ONLY hostB's shared plane pool: hostA MUST still confirm its pending cut on sequence 12!
			Assert::IsTrue(hostBDet.ApplyResyncMask(VpIndicator::Bit(VpIndicator::kFull), 1ULL));
			VpFrameAnalysis::ReleasePlanePool(hostB);

			VpSkeleton::SourceFrameView stillHeldA;
			Assert::IsTrue(VpFrameAnalysis::FindSharedViewOf12(11ULL, aFrame2.source, stillHeldA, hostA),
				L"releasing hostB pool must not evict hostA's shared 12-bit DV view");

			const Vpv::SceneDetector12Result a3 = hostADet.Analyze12(MakeSourceInput(aFrame2.source, 12ULL, 1ULL), hostA, &aFrame2.source);
			const Vpv::SceneDetector12Result b3 = hostBDet.Analyze12(MakeSourceInput(bSteady.source, 12ULL, 1ULL), hostB, &bSteady.source);
			Assert::IsTrue(a3.result.hardCutConfirmed, L"hostA confirms its hard cut unaffected by hostB reset");
			Assert::IsTrue(a3.result.safeBoundary);
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Warming), static_cast<int>(b3.result.status),
				L"hostB restarted in Warming independently of hostA");
		}

		// Deliverable 2d (Part 3): Disabled, null, empty, mismatched, 1x1 minimal, odd-stride unaligned lane, and zero-duration safety.
		TEST_METHOD(DisabledNullEmptyAndMismatchedInputsFailVisiblyAndCleanly)
		{
			Vpv::SceneDetector12 det;
			DecodedDv12Frame validFrame(2000u);

			// Warm detector with a valid frame first.
			const Vpv::SceneDetector12Result warm = det.Analyze12(MakeSourceInput(validFrame.source, 1), nullptr, &validFrame.source);
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Warming), static_cast<int>(warm.result.status));
			Assert::AreEqual<uint32_t>(2000u, static_cast<uint32_t>(det.LastAverageLuma12()));

			// 1. Disabled input returns Disabled and clears Last* telemetry without corrupting retained history.
			const Vpv::SceneDetector12Result disabled = det.Analyze12(MakeSourceInput(validFrame.source, 2, 1, kFrameDuration24p, false), nullptr, &validFrame.source);
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Disabled), static_cast<int>(disabled.result.status));
			Assert::AreEqual<uint32_t>(0u, static_cast<uint32_t>(det.LastAverageLuma12()));
			const Vpv::SceneDetector12Result activeAfterDisabled = det.Analyze12(MakeSourceInput(validFrame.source, 3), nullptr, &validFrame.source);
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Active), static_cast<int>(activeAfterDisabled.result.status));

			// 2. Null p010Luma, zero width/height, or undersized strideBytes -> explicit SceneDetectorStatus::Failed (Rule 4).
			const std::vector<uint16_t> tiny(16u, static_cast<uint16_t>(1000u << 4));
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Failed),
				static_cast<int>(det.Analyze12(MakeLaneInput(nullptr, 4, 4, 8, 4)).result.status));
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Failed),
				static_cast<int>(det.Analyze12(MakeLaneInput(tiny.data(), 0, 4, 8, 5)).result.status));
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Failed),
				static_cast<int>(det.Analyze12(MakeLaneInput(tiny.data(), 4, 0, 8, 6)).result.status));
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Failed),
				static_cast<int>(det.Analyze12(MakeLaneInput(tiny.data(), 4, 4, 6, 7)).result.status),
				L"strideBytes < width * sizeof(uint16_t) must fail visibly");
			Assert::AreEqual<uint32_t>(0u, static_cast<uint32_t>(det.LastAverageLuma12()));

			// 3. Invalid VpvAnalysisLumaSource (null data, truncated dataBytes, or mismatched input.width/height) -> Failed.
			VpvAnalysisLumaSource emptySource;
			SceneDetectorInput badSrcInput = MakeSourceInput(validFrame.source, 8);
			badSrcInput.analysisSource = &emptySource;
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Failed),
				static_cast<int>(det.Analyze12(badSrcInput, nullptr, &emptySource).result.status));

			SceneDetectorInput mismatchW = MakeSourceInput(validFrame.source, 9);
			mismatchW.width = static_cast<size_t>(kTestWidth + 2);
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Failed),
				static_cast<int>(det.Analyze12(mismatchW, nullptr, &validFrame.source).result.status));

			SceneDetectorInput mismatchH = MakeSourceInput(validFrame.source, 10);
			mismatchH.height = static_cast<size_t>(kTestHeight + 2);
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Failed),
				static_cast<int>(det.Analyze12(mismatchH, nullptr, &validFrame.source).result.status));

			// 4. Minimal 1x1 raw lane + frameDuration == 0 (divide-by-zero guard -> clamped 300-frame cooldown) + odd byte stride.
			Vpv::SceneDetector12 tinyDet;
			const uint16_t bright1x1 = static_cast<uint16_t>(3000u << 4);
			const uint16_t black1x1 = static_cast<uint16_t>(100u << 4);
			Assert::AreEqual<int>(static_cast<int>(SceneDetectorStatus::Warming),
				static_cast<int>(tinyDet.Analyze12(MakeLaneInput(&bright1x1, 1, 1, sizeof(uint16_t), 1, 1, 0ULL)).result.status));
			const Vpv::SceneDetector12Result zeroDurBoundary =
				tinyDet.Analyze12(MakeLaneInput(&black1x1, 1, 1, sizeof(uint16_t), 2, 1, 0ULL));
			Assert::IsTrue(zeroDurBoundary.result.safeBoundary, L"frameDuration == 0 clamps safely to 1 without divide-by-zero");

			// Odd strideBytes (131 bytes/row = 64 uint16_t + 3 odd pad bytes) via std::memcpy matches tight stride bit-for-bit.
			constexpr size_t oddStride = static_cast<size_t>(kTestWidth) * sizeof(uint16_t) + 3u;
			std::vector<uint8_t> oddBuffer(oddStride * static_cast<size_t>(kTestHeight), 0xFFu);
			std::vector<uint16_t> tightBuffer(static_cast<size_t>(kTestWidth * kTestHeight), 0u);
			for (int y = 0; y < kTestHeight; ++y)
				for (int x = 0; x < kTestWidth; ++x)
				{
					const uint16_t code12 = static_cast<uint16_t>((x * 53 + y * 97) & 0xFFFu);
					const uint16_t lane16 = static_cast<uint16_t>(code12 << 4);
					tightBuffer[static_cast<size_t>(y * kTestWidth + x)] = lane16;
					WriteLe16(oddBuffer.data() + static_cast<size_t>(y) * oddStride + static_cast<size_t>(x) * sizeof(uint16_t), lane16);
				}

			Vpv::SceneDetector12 tightDet, oddDet;
			const Vpv::SceneDetector12Result tRes = tightDet.Analyze12(
				MakeLaneInput(tightBuffer.data(), kTestWidth, kTestHeight, static_cast<size_t>(kTestWidth) * sizeof(uint16_t), 1));
			const Vpv::SceneDetector12Result oRes = oddDet.Analyze12(
				MakeLaneInput(reinterpret_cast<const uint16_t*>(oddBuffer.data()), kTestWidth, kTestHeight, oddStride, 1));
			Assert::AreEqual<uint32_t>(static_cast<uint32_t>(tRes.averageLuma12), static_cast<uint32_t>(oRes.averageLuma12),
				L"odd byte stride via std::memcpy matches tight stride bit-for-bit");
			Assert::AreEqual<uint32_t>(static_cast<uint32_t>(tRes.result.averageLuma), static_cast<uint32_t>(oRes.result.averageLuma));
		}
	};
}
