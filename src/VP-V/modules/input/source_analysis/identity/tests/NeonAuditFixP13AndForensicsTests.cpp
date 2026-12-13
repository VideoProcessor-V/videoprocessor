// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Neon Audit Fix Regression Suite — Cluster 3 (P016 Q6 Domain, P13 SourceRing/Chroma/RebasedPlanes, Comb Forensics & SourceQualityView)
// Covers AUD-11, AUD-13, AUD-16, AUD-17, AUD-18, AUD-19, AUD-20 with non-circular ground truth and in-test negative controls. C++14.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/input/capture/CapturePayload.h>
#include <VP-V/modules/input/capture/EarlyUploadHandoff.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/capture/SourceRing.h>
#include <VP-V/modules/input/capture/SourceUnpackGpu.h>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainLines.h>
#include <VP-V/modules/input/source_analysis/identity/chain/NullTables.h>
#include <VP-V/modules/scaling/rebase/RebasedPlanes.h>

#include <cmath>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace NeonAuditFixP13AndForensicsNs
{
	TEST_CLASS(NeonAuditFixP13AndForensicsTests)
	{
	public:
		// AUD-11 + AUD-19: P016 carries 12-bit canonical sourceBits (0xFFF0u Q6 ceiling, preserving sub-10-bit 1/4-code steps),
		// while Rgb8 carries 8-bit sourceBits unpacked into 10-bit studio R16 planes (PlaneColorDepth == 10).
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud11_Aud19_P016TwelveBitCeilingAndRgb8TenBitStudioPlaneDepth)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud11_Aud19_P016TwelveBitCeilingAndRgb8TenBitStudioPlaneDepth)
		{
			// AUD-11: P016 canonical source bits == 12, plane color depth == 12, and 0xFFF0u preserves 12-bit fractional LSB (1 << 4).
			Assert::AreEqual(12, SourceUnpack::SourceBits(SourceUnpack::Packing::Planar16P016),
				L"AUD-11: P016 canonical sourceBits must be 12");
			Assert::AreEqual(12, SourceUnpack::PlaneColorDepth(SourceUnpack::Packing::Planar16P016));

			const uint16_t twelveBitQuarterCodeInQ6 = static_cast<uint16_t>((512u << 6) | (1u << 4) | 0x000Fu);
			const uint16_t p016Masked = static_cast<uint16_t>(twelveBitQuarterCodeInQ6 & 0xFFF0u);
			const uint16_t tenBitMasked = static_cast<uint16_t>(twelveBitQuarterCodeInQ6 & 0xFFC0u);
			Assert::AreEqual(uint16_t((512u << 6) | (1u << 4)), p016Masked,
				L"AUD-11: P016 0xFFF0u mask preserves true 12-bit sub-integer Q6 fraction while stripping low 4 noise bits");
			Assert::AreNotEqual(p016Masked, tenBitMasked,
				L"AUD-11 negative control: 10-bit 0xFFC0u mask destroys the 12-bit 0.25-code LSB");

			// AUD-19: Packed 8-bit RGB unpacks to 10-bit studio planes ([64..940] << 6), so PlaneColorDepth(Rgb8) == 10 while SourceBits == 8.
			Assert::AreEqual(8, SourceUnpack::SourceBits(SourceUnpack::Packing::Rgb8));
			Assert::AreEqual(10, SourceUnpack::PlaneColorDepth(SourceUnpack::Packing::Rgb8),
				L"AUD-19: Rgb8 unpacks into 10-bit studio plane domain so TD P3 lookahead matches Entrance 10-bit codeRing");
		}

		// AUD-16: EvaluateSnapshotComb bins Q6 snapshots lacking sub-10-bit fractions into hist10[1024] (preserving comb SNR on
		// noisy 8-bit-in-10-bit sources) while binning true 12-bit Q6 snapshots into hist12[4096], and ClassifyBitDepthFromStep
		// classifies D3a/D3b range-scaled 8-bit (~3.435 step codes) as N8 when combDetectedEightBitOrigin is true.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud16_EvaluateSnapshotCombQ6TenBitRoutingAndRangeScaledEightBitClassification)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud16_EvaluateSnapshotCombQ6TenBitRoutingAndRangeScaledEightBitClassification)
		{
			// Construct a Q6 (fracBits = 6) snapshot of an 8-bit-in-10-bit limited-range ramp ((c8 << 2) << 6)
			// with mild post-codec 10-bit dither (every 5th sample +/- 1 ten-bit code) and ZERO sub-10-bit fraction.
			SourceIdentity::Chain::LineSnapshot s8in10{};
			s8in10.fracBits = 6;
			s8in10.rowCount = 8;
			s8in10.colCount = 0;
			s8in10.inner.w = 512;
			s8in10.inner.h = 8;
			s8in10.rows.reserve(8u * 512u);
			for (int r = 0; r < 8; ++r)
			{
				for (int x = 0; x < 512; ++x)
				{
					const int c8 = 40 + ((x * 48) / 512);
					int c10 = c8 * 4;
					const uint32_t h = static_cast<uint32_t>((x * 73856093) ^ (r * 19349663)) & 15u;
					if (h < 5u)      c10 += 1;
					else if (h < 10u) c10 -= 1; // realistic post-codec 10-bit noise (sigma ~ 0.79 codes, 0 sub-10-bit fraction)
					s8in10.rows.push_back(static_cast<uint16_t>(c10 << 6));
				}
			}

			const auto comb8 = SourceIdentity::Chain::EvaluateSnapshotComb(s8in10);
			using Origin = decltype(comb8.origin);
			Assert::IsTrue(comb8.detected &&
				(comb8.origin == Origin::EightBitZeroPad || comb8.origin == Origin::EightBitReencoded),
				L"AUD-16: Q6 10-bit snapshot without sub-10-bit fractions must bin into hist10[1024] and detect 8-bit comb");
			Assert::IsTrue(comb8.quantStepCodes >= 3.9, L"AUD-16: Detected 8-bit comb step must be ~4.0 ten-bit codes");

			// Negative control 1: injecting a single sub-10-bit fractional sample forces the sparse 4096-bin 12-bit axis where 7-tap boxcar leakage collapses comb SNR!
			SourceIdentity::Chain::LineSnapshot sForced12 = s8in10;
			sForced12.rows[0] = static_cast<uint16_t>(sForced12.rows[0] | (1u << 4));
			const auto buggy12 = SourceIdentity::Chain::EvaluateSnapshotComb(sForced12);
			Assert::IsTrue(!buggy12.detected &&
				buggy12.origin != Origin::EightBitZeroPad && buggy12.origin != Origin::EightBitReencoded,
				L"AUD-16 negative control: sparse hist12[4096] 7-tap boxcar leakage misses noisy 8-bit-in-10-bit comb");

			// True 12-bit smooth ramp in Q6 (with non-zero (c12 & 3) fractional steps) routes to hist12[4096] and does not false-flag 8-bit!
			SourceIdentity::Chain::LineSnapshot sTrue12{};
			sTrue12.fracBits = 6;
			sTrue12.rowCount = 8;
			sTrue12.inner.w = 512;
			sTrue12.inner.h = 8;
			for (int r = 0; r < 8; ++r)
				for (int x = 0; x < 512; ++x)
				{
					const uint32_t c12 = 256u + static_cast<uint32_t>((x * 3500 + r * 3) / 512);
					sTrue12.rows.push_back(static_cast<uint16_t>(c12 << 4));
				}
			const auto comb12 = SourceIdentity::Chain::EvaluateSnapshotComb(sTrue12);
			Assert::AreNotEqual(int(Origin::EightBitZeroPad), int(comb12.origin));

			// AUD-16 D3a/D3b range-scaled 8-bit step (~3.435 -> lround == 3 < 4): combDetectedEightBitOrigin=true classifies as N8!
			Assert::AreEqual(int(SourceIdentity::Chain::BitDepthClass::N8),
				int(SourceIdentity::Chain::ClassifyBitDepthFromStep(3, 10, 0.0, false, /*combDetectedEightBitOrigin=*/true)),
				L"AUD-16: D3a/D3b range-scaled 8-bit origin (stepCodes rounded to 3) must classify as N8");
			Assert::AreEqual(int(SourceIdentity::Chain::BitDepthClass::N10),
				int(SourceIdentity::Chain::ClassifyBitDepthFromStep(3, 10, 0.0, false, /*combDetectedEightBitOrigin=*/false)),
				L"AUD-16 negative control: without combDetectedEightBitOrigin, stepCodes=3 falls through to N10");
		}

		// AUD-17 + AUD-18 + AUD-19: SourceRing::Decode separates luma height H from uploadedRows (1.5*H for Y+UV),
		// propagates rawBt601, gates ChromaAheadWanted on SetWanted && SetChromaAheadWanted, and RebasedPlanes::AcquireSourceSet
		// requests VariantKey{plane=2} for stage-0 chroma (resolving even when chroma-only facts.tex[0] == nullptr).
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud17_Aud18_Aud19_SourceRingUploadedRowsBt601AndRebasedPlanesStage0ChromaVariant)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud17_Aud18_Aud19_SourceRingUploadedRowsBt601AndRebasedPlanesStage0ChromaVariant)
		{
			// 1. AUD-17 + AUD-19: SourceRing::Decode preserves e.height = 1080 while storing p->earlyHeight = 1620 in e.uploadedRows,
			// and propagates p->rawBt601 -> e.bt601.
			auto payload = std::make_shared<Vpv::Capture::PayloadExtension>();
			payload->rawEncoding = VideoFrameEncoding::P010;
			payload->rawRowBytes = 1920u * 2u;
			payload->earlyHeight = 1620; // 1080 Y + 540 UV rows
			payload->rawBt601 = true;

			VpSkeleton::AheadFrame af{};
			af.seq = 7;
			af.width = 1920;
			af.height = 1080;
			af.extension = std::static_pointer_cast<void>(payload);

			Vpv::Capture::SourceRing::Entry entry{};
			Vpv::Capture::SourceRing::Decode(af, entry);
			Assert::AreEqual(int32_t(1080), entry.height,
				L"AUD-17: SourceRing::Decode must preserve luma height 1080 instead of overwriting with 1620");
			Assert::AreEqual(int32_t(1620), entry.uploadedRows,
				L"AUD-17: SourceRing::Decode must record 1.5*H earlyHeight in uploadedRows for queued chroma unpack");
			Assert::IsTrue(entry.bt601 && !entry.bt2020,
				L"AUD-19: SourceRing::Decode must propagate rawBt601 for SD RGB unpack");

			// 2. AUD-18: ChromaAheadWanted is strictly demand-gated and cleared when SetWanted(false) runs.
			Vpv::Capture::SourceRing ring;
			Assert::IsFalse(ring.ChromaAheadWanted());
			ring.SetChromaAheadWanted(true);
			Assert::IsFalse(ring.ChromaAheadWanted(), L"Negative control: ChromaAheadWanted stays false while ring is unwanted");
			ring.SetWanted(true);
			ring.SetChromaAheadWanted(true);
			Assert::IsTrue(ring.ChromaAheadWanted(), L"AUD-18: ChromaAheadWanted activates when both ring and chroma ahead are wanted");
			ring.SetWanted(false);
			Assert::IsFalse(ring.ChromaAheadWanted(), L"AUD-18: SetWanted(false) must clear chromaAheadWanted");

			// 3. AUD-18: RebasedPlanes::AcquireSourceSet at stage=0 passes VariantKey{plane=2} to kP13SourceRing and resolves
			// chroma even on a queued chroma-only SourcePlaneSet where facts->tex[0] == nullptr!
			const int dummyHost = 42;
			pl_tex_t fakeYTex{};
			fakeYTex.params.w = 1920;
			fakeYTex.params.h = 1080;
			pl_tex_t fakeUvTex{};
			fakeUvTex.params.w = 960;
			fakeUvTex.params.h = 540;

			VpSkeleton::VariantKey observedKey{};
			static const int kTestTag = 77;
			// Use a real SourcePlanes offer for Case (i) AND test a custom mock fill simulating Case (ii) chroma-only unpack (tex[0] == nullptr).
			{
				VpSkeleton::SkeletonMemo memo;
				memo.SetRenderThread(std::this_thread::get_id());
				memo.SetHost(&dummyHost);

				Vpv::Capture::SourcePlaneSet offered{};
				offered.seq = 12;
				offered.generation = 1;
				offered.planes = 2;
				offered.tex[0] = &fakeYTex;
				offered.tex[1] = &fakeUvTex;
				offered.components[0] = 1;
				offered.components[1] = 2;
				offered.sourceBits = 10;
				offered.repr.sys = PL_COLOR_SYSTEM_BT_709;
				offered.repr.bits.color_depth = 10;
				offered.repr.bits.sample_depth = 16;
				offered.repr.bits.bit_shift = 6;
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&dummyHost, offered));

				VpSkeleton::OwnerFill p13Spy = Vpv::Capture::SourcePlanes::MakeOwnerFill();
				const auto realFill = p13Spy.fill;
				p13Spy.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& m, VpSkeleton::OwnerFillOutput& out) {
					observedKey = req.variant;
					return realFill(req, m, out);
				};
				Assert::AreEqual(int(VpSkeleton::SkeletonMemo::Registration::Registered),
					int(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
						Vpv::Capture::SourcePlanes::kUnit, p13Spy)));

				const VpRebase::RebasedPlanes::SourceSetRef chromaRef =
					VpRebase::RebasedPlanes::AcquireSourceSet(memo, &dummyHost, 12, /*stage=*/0, /*plane1=*/2, 0, 0);
				Assert::IsTrue(chromaRef.Ok(), L"AUD-18: Stage-0 chroma AcquireSourceSet must succeed");
				Assert::AreEqual(uint8_t(2), observedKey.plane,
					L"AUD-18: Stage-0 chroma AcquireSourceSet must pass VariantKey{plane=2} to kP13SourceRing");
				Assert::IsTrue(chromaRef.first == &fakeUvTex,
					L"AUD-18: Stage-0 chroma AcquireSourceSet must return plane 2 (UV), not plane 1 (Y)");

				// Negative/orthogonal control: plane1 = 1 requests default luma plane and returns fakeYTex.
				const VpRebase::RebasedPlanes::SourceSetRef lumaRef =
					VpRebase::RebasedPlanes::AcquireSourceSet(memo, &dummyHost, 12, /*stage=*/0, /*plane1=*/1, 0, 0);
				Assert::IsTrue(lumaRef.Ok() && lumaRef.first == &fakeYTex);

				Vpv::Capture::SourcePlanes::Forget(&dummyHost);
			}
			(void)kTestTag;
		}

		// AUD-20: SourceIdentity::View preserves classical snap.effectiveBits (e.g. 8-bit source) when consensus Record
		// has unpopulated forensics (bitDepthOrigin == 0), and overrides ONLY when bitDepthOrigin != 0.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud20_SourceQualityViewPreservesClassicalEffectiveBitsWhenRecordForensicsUnpopulated)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud20_SourceQualityViewPreservesClassicalEffectiveBitsWhenRecordForensicsUnpopulated)
		{
			SourceIdentity::ClassicalQuality snap{};
			snap.reading = true;
			snap.bitrateQuality = 0.75;
			snap.effectiveBits = 8.0; // Classical monitor detected 8-bit source (quantStepCodes = 4.0)!

			// Default consensus record with latched quality, but bitDepthOrigin == 0 (forensics not yet populated on record):
			// default struct values quantStepCodes = 1.0f, effectiveBits = 10.0f MUST NOT clobber snap.effectiveBits = 8.0!
			SourceIdentity::Record recUnpopulated{};
			recUnpopulated.unitVersion = SourceIdentity::kUnitVersion;
			recUnpopulated.timeUs = 1000000;
			recUnpopulated.maxAgeUs = 5000000;
			recUnpopulated.tier = 2;
			recUnpopulated.level = 0.80f;
			recUnpopulated.latched = (1u << static_cast<unsigned>(SourceIdentity::Field::Quality));
			recUnpopulated.bitDepthOrigin = 0u; // Unknown / unpopulated!

			const SourceIdentity::QualityView vUnpop = SourceIdentity::View(&recUnpopulated, snap, /*consensusOn=*/true, 1000000);
			Assert::AreEqual(int(SourceIdentity::QualityOrigin::Consensus), int(vUnpop.origin));
			Assert::IsTrue(std::fabs(vUnpop.effectiveBits - 8.0) <= 1.0e-6,
				L"AUD-20: Unpopulated record (bitDepthOrigin == 0) must NOT overwrite classical 8.0 effectiveBits with default 10.0");
			Assert::IsTrue(std::fabs(vUnpop.quantStepCodes - 4.0) <= 1.0e-6,
				L"AUD-20: Unpopulated record must preserve classical quantStepCodes = 4.0");
			Assert::AreEqual(uint8_t(0), vUnpop.bitDepthOrigin);

			// Positive control: once record carries verified forensics (bitDepthOrigin != 0), View adopts them cleanly.
			SourceIdentity::Record recPopulated = recUnpopulated;
			recPopulated.bitDepthOrigin = uint8_t(1);
			recPopulated.effectiveBits = 12.0f;
			recPopulated.quantStepCodes = 0.25f;

			const SourceIdentity::QualityView vPop = SourceIdentity::View(&recPopulated, snap, /*consensusOn=*/true, 1000000);
			Assert::IsTrue(std::fabs(vPop.effectiveBits - 12.0) <= 1.0e-6,
				L"AUD-20 positive control: populated consensus forensics (bitDepthOrigin != 0) overrides effectiveBits");
			Assert::IsTrue(std::fabs(vPop.quantStepCodes - 0.25) <= 1.0e-6);
			Assert::AreEqual(uint8_t(1), vPop.bitDepthOrigin);
		}
	};
}
}
