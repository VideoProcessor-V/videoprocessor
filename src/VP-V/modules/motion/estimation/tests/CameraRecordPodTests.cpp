// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// The P7 slot byte form is CameraLink::EncodeRecordPod / DecodeRecordPod (global_model/link/CameraRecordPool.h, magic CRD1),
// the codec the producer writes (CameraFitWorker / CameraFitProducer). These tests pin what a P9 / FixedLagSmoother consumer
// reads through it (L-B4 audit MUST 1: coverage of the removed duplicate P7SlotCodec moved here):
//   1. round-trip: every field the codec carries survives (P-CAMERA-ACQUIRE Addendum 2: CRD4 also carries `blocks` and the on-time
//      block, pinned by the Crd4 tests below);
//   2. refusal: a short output buffer encodes nothing, a short input or a bad magic decodes nothing (the target is untouched);
//   3. smoother parity: a FixedLagSmoother fed decoded records smooths exactly like one fed the originals.
// CPU only.
#include "pch.h"
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelTemporal.h>
#include <VP-V/core/Products.h>
#include "CppUnitTest.h"
#include "CameraLinkTestSupport.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		using namespace CameraModel;

		CameraMotion PodRec(uint64_t seq)
		{
			CameraMotion m;
			m.seq = seq; m.pairFrom = seq - 1; m.pairTo = seq; m.pairSeconds = 1.0 / 24.0;
			m.resyncGeneration = 3; m.rebaseGeneration = 5; m.valid = true;
			m.params.type = ModelType::Similarity;
			m.params.h[0] = 1.001; m.params.h[2] = 1.5 * static_cast<double>(seq); m.params.h[5] = -0.25 * static_cast<double>(seq);
			m.smoothedParams.type = ModelType::Translation;
			m.smoothedParams.h[2] = 0.75 * static_cast<double>(seq); m.smoothedParams.h[5] = 0.125;
			m.rates.tx = 36.0 * static_cast<double>(seq); m.rates.ty = -6.0 * static_cast<double>(seq);
			m.rates.logScale = 0.01; m.rates.angle = -0.002;
			m.confidence = 0.875; m.reason = Reason::PostCutSeeded;
			m.signals.inlierShare = 0.9; m.signals.precision = 0.8; m.signals.coverage = 0.7; m.signals.temporal = 0.6;
			m.signals.conditioning = 0.5; m.signals.engineAgreement = 0.4; m.signals.inverse = 0.3; m.signals.ambiguity = 0.2;
			m.signals.logit = -1.25; m.signals.haveBackward = true; m.signals.haveEngine = false;
			m.seededFromNext = true; m.bridged = false; m.inFade = true; m.smoothed = false; m.labelsOnGpu = true;
			m.fadeGain = 0.5; m.fadeOffset = 0.125;
			m.samples = 1296; m.hypotheses = 64; m.costMicros = 321;
			m.picture.left = 0; m.picture.top = 140; m.picture.right = 3840; m.picture.bottom = 2020;
			return m;
		}

		// P-CAMERA-ACQUIRE (pinned contract): CameraMotion::blockGridW / blockGridH, carried by the CRD3 slot record. Detected, so this file
		// compiles on the base too (there SetGrid returns false and the CRD3 test fails at run time, as a red test must).
		template <class M>
		auto SetGrid(M& m, int w, int h, int) -> decltype(m.blockGridW = w, m.blockGridH = h, bool())
		{
			m.blockGridW = w;
			m.blockGridH = h;
			return true;
		}
		template <class M>
		bool SetGrid(M&, int, int, long) { return false; }
		template <class M>
		auto GridOf(const M& m, int) -> decltype(static_cast<int64_t>(m.blockGridW), std::pair<int64_t, int64_t>())
		{
			return std::make_pair(static_cast<int64_t>(m.blockGridW), static_cast<int64_t>(m.blockGridH));
		}
		template <class M>
		std::pair<int64_t, int64_t> GridOf(const M&, long) { return std::make_pair(int64_t(-1), int64_t(-1)); }

		// P-CAMERA-ACQUIRE Addendum 2: a CRD4 record carries its block section, so the encode buffer is no longer the 1 KB fixed part.
		// 1 MiB holds every record these tests encode (the largest is a 240 x 135 grid with all eight arrays: 32400 x 20 B + the fixed part).
		constexpr size_t kPodTestBuffer = size_t(1) << 20;

		size_t PodEncode(const CameraMotion& m, std::vector<uint8_t>& buf)
		{
			buf.assign(kPodTestBuffer, 0);
			return CameraLink::EncodeRecordPod(m, buf.data(), buf.size());
		}

		// ---- P-CAMERA-ACQUIRE Addendum 2 (pinned contract), detected so this file compiles on the base ------------------------------
		// CameraLink::kRecordPodMagic == 0x43524434 ("CRD4"); CRD3 = 0x43524433 still decodes (kRecordPodMagicV3: a namespace-scope constant
		// cannot be detected without breaking the base build, so the tests use its pinned VALUE).
		constexpr uint32_t kCrd4Magic = 0x43524434u;
		constexpr uint32_t kCrd3Magic = 0x43524433u;
		constexpr uint32_t kCrd2Magic = 0x43524432u;
		// The array mask, LSB first: label, resX, resY, modelX, modelY, objectId, tinyMover, excluded; bytes per cell of each array.
		constexpr uint8_t kMaskAll = 0xFF;
		constexpr uint8_t kMaskExcluded = 0x80;
		constexpr size_t kArrayCellBytes[8] = { 1, 4, 4, 4, 4, 1, 1, 1 };
		// The CRD4 parts after CRD3 (design 1a / 1b): the on-time block (uint8 onTimeFlags + uint64 p2Epoch) and the block section header
		// (int32 gridW, int32 gridH, double blockSize, float absThresholdPx, float relThreshold, uint8 arrayMask).
		constexpr size_t kOnTimeBlockBytes = 1 + 8;
		constexpr size_t kBlockSectionHeaderBytes = 4 + 4 + 8 + 4 + 4 + 1;
		constexpr size_t kCrd3BytesPinned = 611;

		namespace Crd4Probe
		{
			using namespace ::CameraLink;
			// CONTRACT: size_t CameraLink::RecordPodBytesFor(int gridW, int gridH, uint8_t arrayMask, size_t objects). The call is dependent
			// (its first argument's type is a template parameter), so the name is looked up when the template is used: absent at the base,
			// where the fallback answers 0.
			template <class W>
			auto BytesFor(W gridW, int gridH, uint8_t mask, size_t objects, int) -> decltype(size_t(RecordPodBytesFor(gridW, gridH, mask, objects)))
			{
				return RecordPodBytesFor(gridW, gridH, mask, objects);
			}
			template <class W>
			size_t BytesFor(W, int, uint8_t, size_t, long) { return 0; }
		}
		size_t PodBytesFor(int gridW, int gridH, uint8_t mask, size_t objects) { return Crd4Probe::BytesFor(gridW, gridH, mask, objects, 0); }

		// A grid of `w` x `h` blocks of 16 px. allArrays: the eight per-block arrays (Upload mode: CPU labels); else `excluded` only (a
		// labelsOnGpu record: the GPU label pass computes the rest, CameraMotion.h). Every value differs from its neighbours, signs and -0
		// included, so a swapped, shifted or rounded array cannot compare equal.
		std::shared_ptr<BlockData> TestBlocks(int w, int h, bool allArrays)
		{
			auto b = std::make_shared<BlockData>();
			b->gridW = w;
			b->gridH = h;
			b->blockSize = 16.0;
			b->absThresholdPx = 0.8125f;
			b->relThreshold = 0.0625f;
			const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
			b->excluded.resize(n);
			for (size_t i = 0; i < n; ++i)
				b->excluded[i] = uint8_t(i % 3 == 0 ? 1 : 0);
			if (!allArrays)
				return b;
			b->label.resize(n);
			b->resX.resize(n);
			b->resY.resize(n);
			b->modelX.resize(n);
			b->modelY.resize(n);
			b->objectId.resize(n);
			b->tinyMover.resize(n);
			for (size_t i = 0; i < n; ++i)
			{
				const float f = static_cast<float>(i);
				b->label[i] = uint8_t(i % 4);
				b->resX[i] = i == 0 ? -0.0f : 0.125f * f - 1.5f;
				b->resY[i] = -0.375f * f + 0.0009765625f;
				b->modelX[i] = 12.25f + 1.0e-3f * f;
				b->modelY[i] = -3.5f - 2.5e5f * f;
				b->objectId[i] = uint8_t((i * 7u) % 251u);
				b->tinyMover[i] = uint8_t(i % 2);
			}
			return b;
		}

		template <class T>
		bool SameBytes(const std::vector<T>& a, const std::vector<T>& b)
		{
			return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(T)) == 0);
		}

		uint32_t MagicOf(const std::vector<uint8_t>& buf)
		{
			uint32_t m = 0;
			std::memcpy(&m, buf.data(), sizeof(m));
			return m;
		}
	}

	TEST_CLASS(CameraRecordPodTests)
	{
	public:
		TEST_METHOD(RoundTripKeepsEveryCarriedField)
		{
			const CameraMotion a = PodRec(42);
			std::vector<uint8_t> buf;
			const size_t n = PodEncode(a, buf);
			Assert::IsTrue(n > 0 && n <= CameraLink::kRecordPodMaxBytes, L"fits the declared 1 KB P7 slot");
			CameraMotion b;
			Assert::IsTrue(CameraLink::DecodeRecordPod(buf.data(), n, b));
			Assert::AreEqual(a.seq, b.seq); Assert::AreEqual(a.pairFrom, b.pairFrom); Assert::AreEqual(a.pairTo, b.pairTo);
			Assert::AreEqual(a.pairSeconds, b.pairSeconds);
			Assert::AreEqual(a.resyncGeneration, b.resyncGeneration); Assert::AreEqual(a.rebaseGeneration, b.rebaseGeneration);
			Assert::AreEqual(a.valid, b.valid);
			Assert::IsTrue(a.params.type == b.params.type); Assert::IsTrue(a.reason == b.reason);
			for (int i = 0; i < 9; ++i) Assert::AreEqual(a.params.h[i], b.params.h[i]);
			Assert::IsTrue(a.smoothedParams.type == b.smoothedParams.type);
			for (int i = 0; i < 9; ++i) Assert::AreEqual(a.smoothedParams.h[i], b.smoothedParams.h[i]);
			Assert::AreEqual(a.rates.tx, b.rates.tx); Assert::AreEqual(a.rates.ty, b.rates.ty);
			Assert::AreEqual(a.rates.logScale, b.rates.logScale); Assert::AreEqual(a.rates.angle, b.rates.angle);
			Assert::AreEqual(a.confidence, b.confidence);
			Assert::AreEqual(a.signals.inlierShare, b.signals.inlierShare); Assert::AreEqual(a.signals.precision, b.signals.precision);
			Assert::AreEqual(a.signals.coverage, b.signals.coverage); Assert::AreEqual(a.signals.temporal, b.signals.temporal);
			Assert::AreEqual(a.signals.conditioning, b.signals.conditioning);
			Assert::AreEqual(a.signals.engineAgreement, b.signals.engineAgreement);
			Assert::AreEqual(a.signals.inverse, b.signals.inverse); Assert::AreEqual(a.signals.ambiguity, b.signals.ambiguity);
			Assert::AreEqual(a.signals.logit, b.signals.logit);
			Assert::AreEqual(a.signals.haveBackward, b.signals.haveBackward); Assert::AreEqual(a.signals.haveEngine, b.signals.haveEngine);
			Assert::AreEqual(a.fadeGain, b.fadeGain); Assert::AreEqual(a.fadeOffset, b.fadeOffset);
			Assert::AreEqual(a.seededFromNext, b.seededFromNext); Assert::AreEqual(a.inFade, b.inFade);
			Assert::AreEqual(a.bridged, b.bridged); Assert::AreEqual(a.smoothed, b.smoothed); Assert::AreEqual(a.labelsOnGpu, b.labelsOnGpu);
			Assert::AreEqual(a.samples, b.samples); Assert::AreEqual(a.hypotheses, b.hypotheses); Assert::AreEqual(a.costMicros, b.costMicros);
			Assert::AreEqual(a.picture.left, b.picture.left); Assert::AreEqual(a.picture.top, b.picture.top);
			Assert::AreEqual(a.picture.right, b.picture.right); Assert::AreEqual(a.picture.bottom, b.picture.bottom);
			Assert::IsTrue(b.objects.empty(), L"the record has no objects");
		}

		TEST_METHOD(ShortBufferAndBadMagicAreRefused)
		{
			const CameraMotion a = PodRec(7);
			std::vector<uint8_t> buf;
			const size_t n = PodEncode(a, buf);
			Assert::IsTrue(n > 4);
			std::vector<uint8_t> tiny(n - 1, 0);
			Assert::AreEqual(size_t(0), CameraLink::EncodeRecordPod(a, tiny.data(), tiny.size()), L"one byte short encodes nothing");
			CameraMotion b;
			b.seq = 999;
			Assert::IsFalse(CameraLink::DecodeRecordPod(buf.data(), n - 1, b), L"short input");
			Assert::AreEqual<uint64_t>(999u, b.seq, L"a refused decode leaves the target untouched");
			std::vector<uint8_t> bad = buf;
			bad[0] ^= 0xFF;
			Assert::IsFalse(CameraLink::DecodeRecordPod(bad.data(), n, b), L"bad magic");
			Assert::AreEqual<uint64_t>(999u, b.seq);
			Assert::IsTrue(CameraLink::DecodeRecordPod(buf.data(), n, b));
			Assert::AreEqual<uint64_t>(7u, b.seq);
		}

		TEST_METHOD(SmootherOnDecodedRecordsEqualsSmootherOnOriginals)
		{
			FixedLagSmoother direct(VpSkeleton::kMaxCameraLead), viaSlot(VpSkeleton::kMaxCameraLead);
			for (uint64_t s = 10; s < 20; ++s)
			{
				CameraMotion m = PodRec(s);
				m.params.h[2] += static_cast<double>(s % 3) * 0.37;
				direct.Push(m);
				std::vector<uint8_t> buf;
				const size_t n = PodEncode(m, buf);
				Assert::IsTrue(n > 0);
				CameraMotion d;
				Assert::IsTrue(CameraLink::DecodeRecordPod(buf.data(), n, d));
				viaSlot.Push(d);
			}
			int smoothed = 0;
			for (uint64_t s = 10; s < 18; ++s)
			{
				Params x, y;
				const bool a = direct.Smoothed(s, x), b = viaSlot.Smoothed(s, y);
				Assert::AreEqual(a, b);
				if (a)
				{
					++smoothed;
					Assert::IsTrue(x.type == y.type);
					for (int i = 0; i < 9; ++i) Assert::AreEqual(x.h[i], y.h[i]);
				}
			}
			Assert::IsTrue(smoothed > 0, L"the window produced smoothed parameters (not a vacuous comparison)");
		}

		// Gate condition on WAIVER-B4-P7CODEC: a ModelType / Reason byte outside its enum is refused and the target untouched;
		// the last enumerator of each is still accepted. Byte offsets follow EncodeRecordPod's order: magic 4, seq / pairFrom /
		// pairTo / pairSeconds / resyncGeneration / rebaseGeneration 6 x 8 = 52, valid @52, params.type @53, reason @54,
		// flags @55, params.h 9 x 8 @56, smoothedParams.type @128.
		TEST_METHOD(OutOfRangeModelTypeOrReasonIsRefused)
		{
			const CameraMotion a = PodRec(21);
			std::vector<uint8_t> buf;
			const size_t n = PodEncode(a, buf);
			Assert::IsTrue(n > 129);
			Assert::AreEqual<uint8_t>(uint8_t(a.params.type), buf[53], L"offset of params.type");
			Assert::AreEqual<uint8_t>(uint8_t(a.reason), buf[54], L"offset of reason");
			Assert::AreEqual<uint8_t>(uint8_t(a.smoothedParams.type), buf[128], L"offset of smoothedParams.type");
			const size_t offsets[] = { 53, 54, 128 };
			const uint8_t lasts[] = { uint8_t(ModelType::Homography), uint8_t(Reason::Disabled), uint8_t(ModelType::Homography) };
			for (int k = 0; k < 3; ++k)
			{
				std::vector<uint8_t> bad = buf;
				bad[offsets[k]] = uint8_t(lasts[k] + 1);
				CameraMotion b;
				b.seq = 999;
				Assert::IsFalse(CameraLink::DecodeRecordPod(bad.data(), n, b), L"one past the last enumerator");
				Assert::AreEqual<uint64_t>(999u, b.seq, L"a refused decode leaves the target untouched");
				bad[offsets[k]] = 0xFF;
				Assert::IsFalse(CameraLink::DecodeRecordPod(bad.data(), n, b), L"0xFF");
				Assert::AreEqual<uint64_t>(999u, b.seq);
				bad[offsets[k]] = lasts[k];
				Assert::IsTrue(CameraLink::DecodeRecordPod(bad.data(), n, b), L"the last enumerator is accepted");
				Assert::AreEqual<uint64_t>(21u, b.seq);
			}
		}

		// GEM-137 (AB1#1) + CE-WATER / C4 + POD1-H2: CRD2 carries verdictFlags, layerFlags, finalRefineCells, dyn/water/static/two-layer
		// signals, layerRisk, haveObjectLayer, objectLayer, the 6 CE-WATER/C4 signal doubles, plus POD1-H2 absThresholdPx (603 B)
		// while still decoding legacy 366-byte CRD1 payloads and refusing corrupt magic, truncated CRD2 tails, or out-of-range
		// objectLayer.type without touching target.
		// P-CAMERA-ACQUIRE (B2, pinned contract): CRD3 = CRD2 + blockGridW / blockGridH (611 B; P8 reads its label grid from the P7 slot
		// instead of the camera pool). kRecordPodMagicV2 names CRD2, which still decodes (control below).
		// P-CAMERA-ACQUIRE Addendum 2 (pinned contract): the encoder now writes CRD4 = CRD3 + the on-time block + the block section; its
		// length is RecordPodBytesFor(grid, array mask, objects). The record below is a labelsOnGpu record, so it carries `excluded` only.
		// CRD3 (611 B) still decodes, with blocks == nullptr (control below), like CRD2 and CRD1.
		TEST_METHOD(Crd2PreservesVerdictFlagsSignalsAndDecodesLegacyCrd1)
		{
			constexpr size_t kCrd1Bytes = 366;
			constexpr size_t kCrd2Bytes = 603;
			constexpr size_t kCrd3Bytes = kCrd3BytesPinned;   // CRD2 + two 4-byte grid sizes
			constexpr size_t kObjectLayerTypeOffset = 454;

			CameraMotion a = PodRec(108);
			a.absThresholdPx = 1.375;
			a.reason = Reason::Ambiguous;
			a.verdictFlags = static_cast<uint8_t>(kVerdictDynamicTexture | kVerdictStaticCamera);
			a.layerFlags = 0x57u;
			a.finalRefineCells = 14400u;
			a.signals.dynShare = 0.625;
			a.signals.dynTemporal = 0.7125;
			a.signals.dynSpatial = 0.8375;
			a.signals.dynField = 0.4375;
			a.signals.dynCurvature = 0.5625;
			a.signals.dynRhoTemp = -0.375;
			a.signals.waterExcludedShare = 0.3125;
			a.signals.rawShare = 0.8125;
			a.signals.shearEnergy = 1.625;
			a.signals.dipoleTB = 0.9375;
			a.signals.dipoleLR = 0.28125;
			a.signals.staticRing = 0.775;
			a.signals.staticFit = 0.225;
			a.signals.border = 0.825;
			a.signals.continuity = 0.9125;
			a.layerRisk = 0.6875;
			a.haveObjectLayer = true;
			a.objectLayer.id = 7u;
			a.objectLayer.type = ModelType::Affine;
			const double objH[9] = { 1.02, -0.015, 18.5, 0.012, 0.985, -9.25, 0.0, 0.0, 1.0 };
			for (int i = 0; i < 9; ++i) a.objectLayer.h[i] = objH[i];
			a.objectLayer.blocks = 312u;
			a.objectLayer.cx = -142.5;
			a.objectLayer.cy = 88.25;
			Assert::IsTrue(SetGrid(a, 240, 135, 0), L"CONTRACT: CameraMotion::blockGridW / blockGridH exist");
			std::shared_ptr<BlockData> aBlocks = TestBlocks(240, 135, false);
			aBlocks->absThresholdPx = static_cast<float>(a.absThresholdPx);   // the CRD2 tail writes the blocks' threshold when it is set
			a.blocks = aBlocks;
			const size_t kCrd4Bytes = PodBytesFor(240, 135, kMaskExcluded, 0);
			Assert::IsTrue(kCrd4Bytes > 0, L"CONTRACT: CameraLink::RecordPodBytesFor exists");

			std::vector<uint8_t> buf;
			const size_t n = PodEncode(a, buf);
			Assert::AreEqual(kCrd4Bytes, n, L"CRD4 encoded byte length = RecordPodBytesFor(240, 135, excluded only, no objects)");
			Assert::IsTrue(PodBytesFor(0, 0, 0, 0) <= CameraLink::kRecordPodMaxBytes,
				L"the CRD4 fixed part still fits the declared 1 KB (the block section is the P7 SizeRule's per-cell term)");
			uint32_t magic = 0;
			std::memcpy(&magic, buf.data(), sizeof(magic));
			Assert::AreEqual<uint32_t>(CameraLink::kRecordPodMagic, magic, L"EncodeRecordPod writes CRD4 magic");
			Assert::AreEqual<uint32_t>(kCrd4Magic, magic, L"CRD4 magic value");

			// Encode must refuse buffers shorter than CRD4 (including exact CRD3 / CRD2 / CRD1 size: never silently downgrade).
			std::vector<uint8_t> shortOut(kCrd4Bytes - 1, 0);
			Assert::AreEqual(size_t(0), CameraLink::EncodeRecordPod(a, shortOut.data(), shortOut.size()), L"1 byte short of CRD4 encodes nothing");
			Assert::AreEqual(size_t(0), CameraLink::EncodeRecordPod(a, shortOut.data(), kCrd3Bytes), L"CRD3-sized buffer must not silently truncate CRD4");
			Assert::AreEqual(size_t(0), CameraLink::EncodeRecordPod(a, shortOut.data(), kCrd2Bytes), L"CRD2-sized buffer must not silently truncate CRD4");
			Assert::AreEqual(size_t(0), CameraLink::EncodeRecordPod(a, shortOut.data(), kCrd1Bytes), L"CRD1-sized buffer must not silently truncate CRD2");

			// (a) Full CRD2 round-trip into a pre-dirtied target preserves every v2 field and v1 prefix.
			CameraMotion b;
			b.seq = 55555u;
			b.verdictFlags = 0u;
			b.signals.border = 0.1;
			b.signals.dynCurvature = 0.99;
			b.signals.dynRhoTemp = 0.99;
			b.signals.rawShare = 0.01;
			b.signals.shearEnergy = 9.0;
			b.signals.dipoleTB = 9.0;
			b.signals.dipoleLR = 9.0;
			b.haveObjectLayer = false;
			b.absThresholdPx = 99.0;
			SetGrid(b, 1, 1, 0);
			Assert::IsTrue(CameraLink::DecodeRecordPod(buf.data(), n, b), L"CRD4 decode succeeds");
			Assert::IsTrue(GridOf(a, 0) == GridOf(b, 0), L"CRD4: the CRD3 block grid round-trips");
			Assert::IsTrue(b.blocks != nullptr && SameBytes(a.blocks->excluded, b.blocks->excluded), L"CRD4: the excluded mask round-trips");
			Assert::AreEqual(a.seq, b.seq);
			Assert::AreEqual(a.absThresholdPx, b.absThresholdPx, 0.0, L"POD1-H2: absThresholdPx round-trips in CRD2");
			Assert::IsTrue(a.reason == b.reason);
			Assert::AreEqual(a.confidence, b.confidence);
			Assert::AreEqual(a.verdictFlags, b.verdictFlags);
			Assert::AreEqual(a.layerFlags, b.layerFlags);
			Assert::AreEqual(a.finalRefineCells, b.finalRefineCells);
			Assert::AreEqual(a.signals.dynShare, b.signals.dynShare);
			Assert::AreEqual(a.signals.dynTemporal, b.signals.dynTemporal);
			Assert::AreEqual(a.signals.dynSpatial, b.signals.dynSpatial);
			Assert::AreEqual(a.signals.dynField, b.signals.dynField);
			Assert::AreEqual(a.signals.dynCurvature, b.signals.dynCurvature);
			Assert::AreEqual(a.signals.dynRhoTemp, b.signals.dynRhoTemp);
			Assert::AreEqual(a.signals.waterExcludedShare, b.signals.waterExcludedShare);
			Assert::AreEqual(a.signals.rawShare, b.signals.rawShare);
			Assert::AreEqual(a.signals.shearEnergy, b.signals.shearEnergy);
			Assert::AreEqual(a.signals.dipoleTB, b.signals.dipoleTB);
			Assert::AreEqual(a.signals.dipoleLR, b.signals.dipoleLR);
			Assert::AreEqual(a.signals.staticRing, b.signals.staticRing);
			Assert::AreEqual(a.signals.staticFit, b.signals.staticFit);
			Assert::AreEqual(a.signals.border, b.signals.border);
			Assert::AreEqual(a.signals.continuity, b.signals.continuity);
			Assert::AreEqual(a.layerRisk, b.layerRisk);
			Assert::AreEqual(a.haveObjectLayer, b.haveObjectLayer);
			Assert::AreEqual(a.objectLayer.id, b.objectLayer.id);
			Assert::IsTrue(a.objectLayer.type == b.objectLayer.type);
			for (int i = 0; i < 9; ++i)
				Assert::AreEqual(a.objectLayer.h[i], b.objectLayer.h[i]);
			Assert::AreEqual(a.objectLayer.blocks, b.objectLayer.blocks);
			Assert::AreEqual(a.objectLayer.cx, b.objectLayer.cx);
			Assert::AreEqual(a.objectLayer.cy, b.objectLayer.cy);

			// (a2) Backward compatibility: a CRD2 payload (the first 603 B with the CRD2 magic) still decodes with every CRD2 field
			// intact and the block grid at its CameraMotion default (control: CRD2 carries no grid, CRD3 does).
			{
				std::vector<uint8_t> crd2Buf(buf.begin(), buf.begin() + kCrd2Bytes);
				const uint32_t crd2Magic = kCrd2Magic;
				std::memcpy(crd2Buf.data(), &crd2Magic, sizeof(crd2Magic));
				CameraMotion c2 = a;   // pre-dirty the grid to ensure CRD2 resets it to the default
				Assert::IsTrue(CameraLink::DecodeRecordPod(crd2Buf.data(), crd2Buf.size(), c2), L"CRD2 payload still decodes");
				Assert::AreEqual(a.seq, c2.seq);
				Assert::AreEqual(a.absThresholdPx, c2.absThresholdPx, 0.0, L"CRD2 keeps absThresholdPx");
				Assert::AreEqual(a.verdictFlags, c2.verdictFlags);
				Assert::AreEqual(a.signals.dipoleLR, c2.signals.dipoleLR);
				Assert::IsTrue(a.objectLayer.type == c2.objectLayer.type);
				const CameraMotion gridDefaults;
				Assert::IsTrue(GridOf(c2, 0) == GridOf(gridDefaults, 0), L"CRD2 carries no block grid");
				Assert::IsFalse(GridOf(a, 0) == GridOf(c2, 0), L"control: CRD3 preserves the grid CRD2 drops");
				Assert::IsTrue(c2.blocks == nullptr, L"CRD2 carries no block section");
			}

			// (a3) Backward compatibility: a CRD3 payload (the first 611 B with the CRD3 magic) still decodes with the CRD3 grid and no block
			// section (blocks == nullptr: a consumer of the blocks fails closed and counts the miss).
			{
				std::vector<uint8_t> crd3Buf(buf.begin(), buf.begin() + kCrd3Bytes);
				const uint32_t crd3Magic = kCrd3Magic;
				std::memcpy(crd3Buf.data(), &crd3Magic, sizeof(crd3Magic));
				CameraMotion c3 = a;   // pre-dirty the blocks to ensure CRD3 resets them
				Assert::IsTrue(CameraLink::DecodeRecordPod(crd3Buf.data(), crd3Buf.size(), c3), L"CRD3 payload still decodes");
				Assert::AreEqual(a.seq, c3.seq);
				Assert::AreEqual(a.verdictFlags, c3.verdictFlags);
				Assert::IsTrue(GridOf(a, 0) == GridOf(c3, 0), L"CRD3 keeps its grid");
				Assert::IsTrue(c3.blocks == nullptr, L"CRD3 carries no block section");
			}

			// (b) Backward compatibility: legacy 366-byte CRD1 payload decodes cleanly with v1 fields intact
			// and v2 fields reset to CameraMotion defaults (even when decoding into a target pre-populated with v2 data).
			std::vector<uint8_t> legacyBuf(buf.begin(), buf.begin() + kCrd1Bytes);
			const uint32_t crd1Magic = CameraLink::kRecordPodMagicV1;
			Assert::AreEqual<uint32_t>(0x43524431u, crd1Magic, L"CRD1 magic value");
			std::memcpy(legacyBuf.data(), &crd1Magic, sizeof(crd1Magic));

			CameraMotion legacy = a;   // pre-dirty every v2 field to ensure CRD1 resets them to defaults
			Assert::IsTrue(CameraLink::DecodeRecordPod(legacyBuf.data(), legacyBuf.size(), legacy), L"legacy CRD1 payload decodes cleanly");
			Assert::IsTrue(legacy.blocks == nullptr, L"CRD1 carries no block section");
			Assert::AreEqual(a.seq, legacy.seq);
			Assert::AreEqual(a.pairFrom, legacy.pairFrom);
			Assert::AreEqual(a.pairTo, legacy.pairTo);
			Assert::AreEqual(a.pairSeconds, legacy.pairSeconds);
			Assert::AreEqual(a.resyncGeneration, legacy.resyncGeneration);
			Assert::AreEqual(a.rebaseGeneration, legacy.rebaseGeneration);
			Assert::AreEqual(a.valid, legacy.valid);
			Assert::IsTrue(a.params.type == legacy.params.type);
			Assert::IsTrue(a.reason == legacy.reason);
			for (int i = 0; i < 9; ++i) Assert::AreEqual(a.params.h[i], legacy.params.h[i]);
			Assert::IsTrue(a.smoothedParams.type == legacy.smoothedParams.type);
			for (int i = 0; i < 9; ++i) Assert::AreEqual(a.smoothedParams.h[i], legacy.smoothedParams.h[i]);
			Assert::AreEqual(a.confidence, legacy.confidence);
			Assert::AreEqual(a.signals.inlierShare, legacy.signals.inlierShare);
			Assert::AreEqual(a.signals.logit, legacy.signals.logit);
			Assert::AreEqual(a.samples, legacy.samples);
			Assert::AreEqual(a.costMicros, legacy.costMicros);
			Assert::AreEqual(a.picture.bottom, legacy.picture.bottom);

			const CameraMotion defaults;
			Assert::AreEqual(defaults.verdictFlags, legacy.verdictFlags);
			Assert::AreEqual(defaults.layerFlags, legacy.layerFlags);
			Assert::AreEqual(defaults.finalRefineCells, legacy.finalRefineCells);
			Assert::AreEqual(defaults.signals.dynShare, legacy.signals.dynShare);
			Assert::AreEqual(defaults.signals.dynTemporal, legacy.signals.dynTemporal);
			Assert::AreEqual(defaults.signals.dynSpatial, legacy.signals.dynSpatial);
			Assert::AreEqual(defaults.signals.dynField, legacy.signals.dynField);
			Assert::AreEqual(defaults.signals.dynCurvature, legacy.signals.dynCurvature);
			Assert::AreEqual(defaults.signals.dynRhoTemp, legacy.signals.dynRhoTemp);
			Assert::AreEqual(defaults.signals.waterExcludedShare, legacy.signals.waterExcludedShare);
			Assert::AreEqual(defaults.signals.rawShare, legacy.signals.rawShare);
			Assert::AreEqual(defaults.signals.shearEnergy, legacy.signals.shearEnergy);
			Assert::AreEqual(defaults.signals.dipoleTB, legacy.signals.dipoleTB);
			Assert::AreEqual(defaults.signals.dipoleLR, legacy.signals.dipoleLR);
			Assert::AreEqual(defaults.signals.staticRing, legacy.signals.staticRing);
			Assert::AreEqual(defaults.signals.staticFit, legacy.signals.staticFit);
			Assert::AreEqual(defaults.signals.border, legacy.signals.border);
			Assert::AreEqual(defaults.signals.continuity, legacy.signals.continuity);
			Assert::AreEqual(defaults.layerRisk, legacy.layerRisk);
			Assert::AreEqual(defaults.haveObjectLayer, legacy.haveObjectLayer);
			Assert::AreEqual(defaults.objectLayer.id, legacy.objectLayer.id);
			Assert::IsTrue(defaults.objectLayer.type == legacy.objectLayer.type);
			for (int i = 0; i < 9; ++i)
				Assert::AreEqual(defaults.objectLayer.h[i], legacy.objectLayer.h[i]);
			Assert::AreEqual(defaults.objectLayer.blocks, legacy.objectLayer.blocks);
			Assert::AreEqual(defaults.objectLayer.cx, legacy.objectLayer.cx);
			Assert::AreEqual(defaults.objectLayer.cy, legacy.objectLayer.cy);
			Assert::AreEqual(defaults.absThresholdPx, legacy.absThresholdPx);

			// Same-input negative control (Rule 3): prove legacy CRD1 loses v2 state that CRD2 preserves.
			Assert::AreNotEqual(a.verdictFlags, legacy.verdictFlags, L"CRD1 drops verdictFlags");
			Assert::AreNotEqual(a.signals.waterExcludedShare, legacy.signals.waterExcludedShare, L"CRD1 drops waterExcludedShare");
			Assert::AreNotEqual(a.signals.dynCurvature, legacy.signals.dynCurvature, L"CRD1 drops dynCurvature");
			Assert::AreNotEqual(a.signals.shearEnergy, legacy.signals.shearEnergy, L"CRD1 drops shearEnergy");
			Assert::AreNotEqual(a.haveObjectLayer, legacy.haveObjectLayer, L"CRD1 drops objectLayer");
			Assert::AreNotEqual(a.absThresholdPx, legacy.absThresholdPx, L"CRD1 drops absThresholdPx");

			// (c) Negative controls: corrupt magic, truncated CRD2/CRD1 payloads, and out-of-range objectLayer.type
			// must all return false and leave the target CameraMotion completely untouched.
			auto makeSentinel = []() {
				CameraMotion s;
				s.seq = 77777u;
				s.confidence = 0.125;
				s.verdictFlags = kVerdictStaticCamera;
				s.layerFlags = 0xAAu;
				s.finalRefineCells = 999u;
				s.signals.waterExcludedShare = 0.99;
				s.signals.dynCurvature = 0.44;
				s.signals.shearEnergy = 2.25;
				s.signals.border = 0.125;
				s.layerRisk = 0.77;
				s.haveObjectLayer = true;
				s.objectLayer.id = 42u;
				s.objectLayer.type = ModelType::Similarity;
				s.objectLayer.blocks = 88u;
				return s;
			};
			auto assertSentinelUntouched = [](const CameraMotion& m) {
				Assert::AreEqual<uint64_t>(77777u, m.seq, L"sentinel seq untouched");
				Assert::AreEqual(0.125, m.confidence, L"sentinel confidence untouched");
				Assert::AreEqual<uint8_t>(kVerdictStaticCamera, m.verdictFlags, L"sentinel verdictFlags untouched");
				Assert::AreEqual<uint8_t>(0xAAu, m.layerFlags, L"sentinel layerFlags untouched");
				Assert::AreEqual<uint32_t>(999u, m.finalRefineCells, L"sentinel finalRefineCells untouched");
				Assert::AreEqual(0.99, m.signals.waterExcludedShare, L"sentinel waterExcludedShare untouched");
				Assert::AreEqual(0.44, m.signals.dynCurvature, L"sentinel dynCurvature untouched");
				Assert::AreEqual(2.25, m.signals.shearEnergy, L"sentinel shearEnergy untouched");
				Assert::AreEqual(0.125, m.signals.border, L"sentinel border untouched");
				Assert::AreEqual(0.77, m.layerRisk, L"sentinel layerRisk untouched");
				Assert::IsTrue(m.haveObjectLayer, L"sentinel haveObjectLayer untouched");
				Assert::AreEqual<uint8_t>(42u, m.objectLayer.id, L"sentinel objectLayer.id untouched");
				Assert::IsTrue(m.objectLayer.type == ModelType::Similarity, L"sentinel objectLayer.type untouched");
				Assert::AreEqual<uint32_t>(88u, m.objectLayer.blocks, L"sentinel objectLayer.blocks untouched");
			};

			// Corrupt magic ("CRD5" and "CRD0"; CRD4 is the current magic since P-CAMERA-ACQUIRE Addendum 2)
			for (uint32_t badMagic : { 0x43524435u, 0x43524430u })
			{
				std::vector<uint8_t> bad = buf;
				std::memcpy(bad.data(), &badMagic, sizeof(badMagic));
				CameraMotion target = makeSentinel();
				Assert::IsFalse(CameraLink::DecodeRecordPod(bad.data(), n, target), L"corrupt magic refused");
				assertSentinelUntouched(target);
			}

			// Truncated CRD4: 1 byte short, exact CRD3 length (611 B), exact CRD2 length (603 B), pre-CE-WATER CRD2 length (547 B), AND
			// exact CRD1 length (366 B) with CRD4 magic
			for (size_t truncLen : { kCrd4Bytes - 1, kCrd3Bytes, kCrd2Bytes, size_t(547), kCrd1Bytes })
			{
				CameraMotion target = makeSentinel();
				Assert::IsFalse(CameraLink::DecodeRecordPod(buf.data(), truncLen, target), L"truncated CRD4 refused");
				assertSentinelUntouched(target);
			}

			// Truncated legacy CRD1: 1 byte short (365 B)
			{
				CameraMotion target = makeSentinel();
				Assert::IsFalse(CameraLink::DecodeRecordPod(legacyBuf.data(), kCrd1Bytes - 1, target), L"truncated CRD1 refused");
				assertSentinelUntouched(target);
			}

			// Out-of-range objectLayer.type in CRD2 tail (byte offset 454)
			Assert::AreEqual<uint8_t>(uint8_t(a.objectLayer.type), buf[kObjectLayerTypeOffset], L"offset of objectLayer.type");
			for (uint8_t badType : { uint8_t(uint8_t(ModelType::Homography) + 1), uint8_t(0xFFu) })
			{
				std::vector<uint8_t> bad = buf;
				bad[kObjectLayerTypeOffset] = badType;
				CameraMotion target = makeSentinel();
				Assert::IsFalse(CameraLink::DecodeRecordPod(bad.data(), n, target), L"out-of-range objectLayer.type refused");
				assertSentinelUntouched(target);
			}

			// Boundary positive control: last valid ModelType enumerator is accepted for objectLayer.type
			{
				std::vector<uint8_t> edge = buf;
				edge[kObjectLayerTypeOffset] = uint8_t(ModelType::Homography);
				CameraMotion target = makeSentinel();
				Assert::IsTrue(CameraLink::DecodeRecordPod(edge.data(), n, target), L"last valid ModelType accepted for objectLayer.type");
				Assert::AreEqual(a.seq, target.seq);
				Assert::IsTrue(target.objectLayer.type == ModelType::Homography);
			}
		}

		// ---- P-CAMERA-ACQUIRE Addendum 2 (red at 27856214d + 064d540c4: the slot record is CRD3, without blocks or the on-time block) ----

		// CRD4 carries every block array bit-exactly (all eight arrays: Upload mode; `excluded` only: a labelsOnGpu record) and the on-time
		// block, and its length is RecordPodBytesFor. The sizes are derived from the pinned layout, never from running the encoder:
		// per cell 1 + 4 + 4 + 4 + 4 + 1 + 1 + 1 = 20 B with all arrays, 1 B for `excluded`; the fixed part and the section header do
		// not depend on the grid; the fixed part is at least CRD3 + the on-time block + the section header.
		TEST_METHOD(Crd4RoundTripsEveryBlockArrayAndTheOnTimeBlock)
		{
			const int w = 7, h = 5;
			const size_t cells = static_cast<size_t>(w) * static_cast<size_t>(h);
			const size_t none = PodBytesFor(w, h, 0, 0);
			Assert::IsTrue(none > 0, L"CONTRACT: CameraLink::RecordPodBytesFor exists");
			Assert::AreEqual<uint32_t>(kCrd4Magic, CameraLink::kRecordPodMagic, L"kRecordPodMagic is CRD4");
			Assert::IsTrue(PodBytesFor(0, 0, 0, 0) >= kCrd3BytesPinned + kOnTimeBlockBytes + kBlockSectionHeaderBytes,
				L"the CRD4 fixed part holds CRD3, the on-time block and the block section header");
			Assert::AreEqual(none, PodBytesFor(0, 0, 0, 0), L"no array: the grid adds nothing");
			size_t perCell = 0;
			for (int bit = 0; bit < 8; ++bit)
			{
				perCell += kArrayCellBytes[bit];
				Assert::AreEqual(kArrayCellBytes[bit] * cells, PodBytesFor(w, h, uint8_t(1u << bit), 0) - none, L"one array: its bytes per cell");
			}
			Assert::AreEqual(size_t(20), perCell);
			Assert::AreEqual(perCell * cells, PodBytesFor(w, h, kMaskAll, 0) - none, L"all eight arrays: 20 B per cell");
			Assert::AreEqual(perCell * cells, PodBytesFor(2 * w, h, kMaskAll, 0) - PodBytesFor(w, h, kMaskAll, 0), L"linear in the cells");

			const uint64_t epoch = 0x0123456789ABCDEFull;
			for (const bool gpu : { false, true })
			{
				CameraMotion a = PodRec(300);
				a.labelsOnGpu = gpu;
				a.blocks = TestBlocks(w, h, !gpu);
				Assert::IsTrue(CameraLinkTest::SetOnTimeBlock(a, CameraLinkTest::kOnTimeAhead, epoch, 0),
					L"CONTRACT: CameraMotion::onTimeFlags / p2Epoch exist");
				const uint8_t mask = gpu ? kMaskExcluded : kMaskAll;
				std::vector<uint8_t> buf;
				const size_t n = PodEncode(a, buf);
				const wchar_t* lengthNote = gpu ? L"excluded only: RecordPodBytesFor(w, h, excluded)" : L"all arrays: RecordPodBytesFor(w, h, all)";
				Assert::AreEqual(PodBytesFor(w, h, mask, 0), n, lengthNote);
				Assert::AreEqual<uint32_t>(kCrd4Magic, MagicOf(buf));
				CameraMotion b;
				CameraLinkTest::SetOnTimeBlock(b, 0, 0, 0);
				Assert::IsTrue(CameraLink::DecodeRecordPod(buf.data(), n, b), L"CRD4 decodes");
				Assert::AreEqual(a.seq, b.seq);
				Assert::AreEqual(a.params.h[2], b.params.h[2]);
				Assert::AreEqual(a.labelsOnGpu, b.labelsOnGpu);
				Assert::IsTrue(b.blocks != nullptr, L"CRD4 rebuilds the blocks");
				const BlockData& x = *a.blocks;
				const BlockData& y = *b.blocks;
				Assert::AreEqual(x.gridW, y.gridW);
				Assert::AreEqual(x.gridH, y.gridH);
				Assert::IsTrue(std::memcmp(&x.blockSize, &y.blockSize, sizeof(double)) == 0, L"blockSize bit-exact");
				Assert::IsTrue(std::memcmp(&x.absThresholdPx, &y.absThresholdPx, sizeof(float)) == 0, L"absThresholdPx bit-exact");
				Assert::IsTrue(std::memcmp(&x.relThreshold, &y.relThreshold, sizeof(float)) == 0, L"relThreshold bit-exact");
				Assert::IsTrue(SameBytes(x.label, y.label), L"label");
				Assert::IsTrue(SameBytes(x.resX, y.resX), L"resX (bit-exact, -0 included)");
				Assert::IsTrue(SameBytes(x.resY, y.resY), L"resY");
				Assert::IsTrue(SameBytes(x.modelX, y.modelX), L"modelX");
				Assert::IsTrue(SameBytes(x.modelY, y.modelY), L"modelY");
				Assert::IsTrue(SameBytes(x.objectId, y.objectId), L"objectId");
				Assert::IsTrue(SameBytes(x.tinyMover, y.tinyMover), L"tinyMover");
				Assert::IsTrue(SameBytes(x.excluded, y.excluded), L"excluded");
				const CameraLinkTest::OnTimeBlock ot = CameraLinkTest::OnTimeBlockOf(b, 0);
				Assert::IsTrue(ot.present, L"CONTRACT: the on-time block exists");
				Assert::AreEqual(uint64_t(CameraLinkTest::kOnTimeAhead), ot.flags, L"onTimeFlags round-trip");
				Assert::AreEqual(epoch, ot.p2Epoch, L"p2Epoch round-trips");
			}
			// Negative control: the comparison sees a one-ULP change in one cell of one array.
			const std::shared_ptr<BlockData> p = TestBlocks(w, h, true), q = TestBlocks(w, h, true);
			uint32_t bits = 0;
			std::memcpy(&bits, &q->modelY[cells - 1], sizeof(bits));
			++bits;
			std::memcpy(&q->modelY[cells - 1], &bits, sizeof(bits));
			Assert::IsTrue(SameBytes(p->modelX, q->modelX) && !SameBytes(p->modelY, q->modelY), L"control: SameBytes is bit-exact");
		}

		// Control (Addendum 2 design 1: the decoder accepts CRD4, CRD3, CRD2 and CRD1): an older record decodes with blocks == nullptr and the
		// on-time block at 0, so a consumer fails closed (and counts the miss) instead of reading a block section that is not there. The
		// older payloads are the CRD4 prefix with the older magic (CRD4 = CRD3 + appended parts, CRD3 = CRD2 + grid, CRD2 = CRD1 + tail).
		TEST_METHOD(Crd3Crd2AndCrd1StillDecodeWithoutBlocks)
		{
			CameraMotion a = PodRec(77);
			a.labelsOnGpu = false;
			a.blocks = TestBlocks(6, 4, true);
			Assert::IsTrue(CameraLinkTest::SetOnTimeBlock(a, CameraLinkTest::kOnTimeAhead, 41, 0), L"CONTRACT: CameraMotion::onTimeFlags / p2Epoch exist");
			std::vector<uint8_t> buf;
			const size_t n = PodEncode(a, buf);
			Assert::AreEqual(PodBytesFor(6, 4, kMaskAll, 0), n, L"premise: a CRD4 record with all arrays");
			CameraMotion whole;
			Assert::IsTrue(CameraLink::DecodeRecordPod(buf.data(), n, whole) && whole.blocks != nullptr, L"premise: CRD4 carries the blocks");
			const struct { uint32_t magic; size_t bytes; const wchar_t* name; } olders[] = {
				{ kCrd3Magic, kCrd3BytesPinned, L"CRD3" }, { kCrd2Magic, 603, L"CRD2" }, { CameraLink::kRecordPodMagicV1, 366, L"CRD1" } };
			for (const auto& o : olders)
			{
				std::vector<uint8_t> old(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(o.bytes));
				std::memcpy(old.data(), &o.magic, sizeof(o.magic));
				CameraMotion b = whole;   // pre-dirtied: blocks and the on-time block set
				Assert::IsTrue(CameraLink::DecodeRecordPod(old.data(), old.size(), b), (std::wstring(o.name) + L" still decodes").c_str());
				Assert::AreEqual(a.seq, b.seq);
				Assert::IsTrue(b.blocks == nullptr, (std::wstring(o.name) + L": blocks == nullptr").c_str());
				const CameraLinkTest::OnTimeBlock ot = CameraLinkTest::OnTimeBlockOf(b, 0);
				Assert::IsTrue(ot.flags == 0 && ot.p2Epoch == 0, (std::wstring(o.name) + L": the on-time block is 0").c_str());
			}
		}

		// RecordPodBytesFor is what an encode needs: one byte less is refused (nothing truncated), exactly that many is accepted.
		TEST_METHOD(AnEncodeOneByteShortOfRecordPodBytesForIsRefused)
		{
			for (const bool gpu : { false, true })
			{
				CameraMotion a = PodRec(12);
				a.labelsOnGpu = gpu;
				a.blocks = TestBlocks(9, 3, !gpu);
				const size_t need = PodBytesFor(9, 3, gpu ? kMaskExcluded : kMaskAll, 0);
				Assert::IsTrue(need > 0, L"CONTRACT: CameraLink::RecordPodBytesFor exists");
				std::vector<uint8_t> shortBuf(need - 1, 0), exact(need, 0);
				Assert::AreEqual(size_t(0), CameraLink::EncodeRecordPod(a, shortBuf.data(), shortBuf.size()), L"one byte short: refused");
				Assert::AreEqual(need, CameraLink::EncodeRecordPod(a, exact.data(), exact.size()), L"exactly RecordPodBytesFor: encoded");
				CameraMotion b;
				Assert::IsTrue(CameraLink::DecodeRecordPod(exact.data(), need, b) && b.blocks != nullptr && SameBytes(a.blocks->excluded, b.blocks->excluded));
			}
		}
	};
}
