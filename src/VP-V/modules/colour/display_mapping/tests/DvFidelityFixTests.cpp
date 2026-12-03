// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// R2-FIX-DVFID (opus audit 2026-11-28, H2 / H5 / M1 / M4 / M6 / H1-signal): red-green regression tests for the DV
// metadata fidelity fixes. Every test here uses only functions that exist both at gemini/dv-fidelity 9062e1560 and
// after the fix, so the same file runs against both: each test FAILS on 9062e1560 and passes on the fix (the commit
// message records both runs). Production functions only (the tunnel formatter is fed real ETSI packets from the
// independent dv_loopback packer); the public reference for the tables is quietvoid/dovi_tool at commit
// 614c816b6446dcd1dbaf433403d499a6026fbb5a (primaries.rs PREDEFINED_COLORSPACE_PRIMARIES, level8.rs trim_target_nits).
#include "pch.h"
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include "CppUnitTest.h"

#include <VP-V/modules/colour/display_mapping/DmCurve.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/colour/display_mapping/DvTrimSelection.h>
#include <VP-V/modules/input/signal/DvFidelityMetadata.h>
#include <VP-V/modules/input/signal/DvTunnelMetadataExtension.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionTunnelFormatter.h>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>
#include <VP-V/modules/input/signal/dv_loopback/DvLoopbackHarness.h>

#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace DvFidelityFixSupport
	{
		using Trim = VpvDolbyVisionMetadata::Trim;
		constexpr uint32_t kW = 640, kH = 120;

		inline int Pq12(double nits) { return static_cast<int>(std::lround(DvMath::PqFromNits(nits) * 4095.0)); }

		inline VideoStateComPtr TunnelState()
		{
			VideoStateComPtr state = new VideoState();
			state->valid = true;
			state->displayMode = std::make_shared<DisplayMode>(kW, kH, false, 24000, 1001);
			state->videoFrameEncoding = VideoFrameEncoding::R210;
			state->dolbyVisionTunnel = true;
			return state;
		}

		// One r210 tunnel picture carrying `dm` (the independent dv_loopback ETSI packer).
		inline std::vector<uint8_t> Picture(const DvLoopback::DmFields& dm)
		{
			DvLoopback::IptPicture pic;
			pic.Resize(kW, kH);
			for (size_t p = 0; p < pic.Pixels(); ++p)
				pic.i[p] = static_cast<uint16_t>(400 + p % 2400);
			DvLoopback::PacketHeader hdr{};
			hdr.affectedId = hdr.currentId = 1;
			std::vector<uint8_t> rgb;
			Assert::IsTrue(DvLoopback::BuildTunnelRgb8(pic, dm, hdr, rgb, nullptr));
			DvLoopback::ContainerOptions opts;
			opts.encoding = VideoFrameEncoding::R210;
			opts.high8 = false;
			opts.rowBytes = ((kW + 63) / 64) * 256;
			std::vector<uint8_t> r210;
			DvLoopback::WrapRgb8(rgb, kW, kH, opts, r210);
			return r210;
		}

		// The DM the formatter decodes from one picture (`extension` = the renderer's DvTunnelMetadataExtension or none).
		inline VpvDolbyVisionMetadata Decode(const DvLoopback::DmFields& dm, bool extension)
		{
			VpvDolbyVisionTunnelFormatter formatter;
			if (extension)
				formatter.SetMetadataExtension(std::make_shared<DvTunnelMetadataExtension>());
			formatter.SetBugHuntFixes(true);
			VideoStateComPtr state = TunnelState();
			formatter.OnVideoState(state);
			const std::vector<uint8_t> bytes = Picture(dm);
			Assert::IsTrue(formatter.AnalyzeFrame(VideoFrame(bytes.data(), 1, 0, nullptr)) ==
				VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE, L"the tunnel picture decodes");
			return formatter.GetVpvDolbyVisionMetadata();
		}

		inline DvLoopback::DmFields BaseDm()
		{
			DvLoopback::DmFields dm = DvLoopback::DmFields::Ipt();
			dm.ext.push_back(DvLoopback::Ext::L1(62, static_cast<uint16_t>(Pq12(1000.0)), static_cast<uint16_t>(Pq12(100.0))));
			return dm;
		}

		inline Trim L2(int targetPq, uint16_t slope)
		{
			Trim t;
			t.level = 2;
			t.targetMaxPq = static_cast<uint16_t>(targetPq);
			t.slope = slope;
			t.offset = t.power = t.chromaWeight = t.saturationGain = 2048;
			t.msWeight = 2048;
			return t;
		}

		inline Trim L8(uint8_t id, uint16_t slope)
		{
			Trim t = L2(0, slope);
			t.level = 8;
			t.targetDisplayIndex = id;
			return t;
		}
	}

	TEST_CLASS(DvFidelityFixTests)
	{
	public:
		// H2: the L9 / L10 predefined primaries are the public dovi_tool table (9062e1560 had 3 = P3-D60, 4 = P3-DCI and no 5-8).
		TEST_METHOD(L9PredefinedPrimariesAreTheDoviToolTable)
		{
			static const double kDoviTool[9][8] = {
				{ 0.68, 0.32, 0.265, 0.69, 0.15, 0.06, 0.3127, 0.329 },
				{ 0.64, 0.33, 0.30, 0.60, 0.15, 0.06, 0.3127, 0.329 },
				{ 0.708, 0.292, 0.170, 0.797, 0.131, 0.046, 0.3127, 0.329 },
				{ 0.63, 0.34, 0.31, 0.595, 0.155, 0.07, 0.3127, 0.329 },
				{ 0.64, 0.33, 0.29, 0.60, 0.15, 0.06, 0.3127, 0.329 },
				{ 0.68, 0.32, 0.265, 0.69, 0.15, 0.06, 0.314, 0.351 },
				{ 0.7347, 0.2653, 0.0, 1.0, 0.0001, -0.077, 0.32168, 0.33767 },
				{ 0.73, 0.28, 0.14, 0.855, 0.10, -0.05, 0.3127, 0.329 },
				{ 0.766, 0.275, 0.225, 0.80, 0.089, -0.087, 0.3127, 0.329 },
			};
			for (uint8_t index = 0; index < 9; ++index)
			{
				DvFidelity::RawPrimaries p;
				Assert::IsTrue(DvFidelity::PredefinedSourcePrimaries(index, p), (L"index " + std::to_wstring(index) + L" is published").c_str());
				const double got[8] = { p.rx, p.ry, p.gx, p.gy, p.bx, p.by, p.wx, p.wy };
				for (int k = 0; k < 8; ++k)
					Assert::AreEqual(kDoviTool[index][k], got[k], 1e-9, (L"index " + std::to_wstring(index) + L" value " + std::to_wstring(k)).c_str());
			}
			DvFidelity::RawPrimaries none;
			Assert::IsFalse(DvFidelity::PredefinedSourcePrimaries(9, none), L"index 9+ is not published");
			// Imaginary primaries (ACES, S-Gamut) never reach hdr.prim.
			for (uint8_t index : { 6, 7, 8 })
			{
				DvFidelity::RawPrimaries p;
				DvFidelity::PredefinedSourcePrimaries(index, p);
				Assert::IsFalse(DvFidelity::ValidPrimaries(p), (L"index " + std::to_wstring(index) + L" is rejected as picture primaries").c_str());
			}
		}

		// H2: the L10 target_primary_index classes follow the same table (5 = DCI-P3; 3 / 4 are BT.709-sized, not P3).
		TEST_METHOD(L10PrimaryIndexClassesFollowThePublicTable)
		{
			Assert::IsTrue(DvFidelity::GamutFromL10PrimaryIndex(0) == DvFidelity::GamutClass::DciP3);
			Assert::IsTrue(DvFidelity::GamutFromL10PrimaryIndex(1) == DvFidelity::GamutClass::Bt709);
			Assert::IsTrue(DvFidelity::GamutFromL10PrimaryIndex(2) == DvFidelity::GamutClass::Bt2020);
			Assert::IsTrue(DvFidelity::GamutFromL10PrimaryIndex(3) == DvFidelity::GamutClass::Bt709, L"3 = SMPTE-C");
			Assert::IsTrue(DvFidelity::GamutFromL10PrimaryIndex(4) == DvFidelity::GamutClass::Bt709, L"4 = BT.601 PAL");
			Assert::IsTrue(DvFidelity::GamutFromL10PrimaryIndex(5) == DvFidelity::GamutClass::DciP3, L"5 = DCI-P3");
			Assert::IsTrue(DvFidelity::GamutFromL10PrimaryIndex(6) == DvFidelity::GamutClass::Unknown, L"6 = ACES");
		}

		// M4: the CM v4.0 L8 presets are dovi_tool level8.rs's (24/25 = 300 nits added; 20 is no preset: the public
		// fixture unordered_l8_blocks.bin defines it through L10 at ~400 nits).
		TEST_METHOD(L8PresetTargetsAreTheDoviToolLevel8Table)
		{
			using namespace DvFidelityFixSupport;
			Assert::AreEqual(-1, DvFidelity::PredefinedTargetMaxPq(20), L"20 is not a preset");
			Assert::AreEqual(Pq12(300.0), DvFidelity::PredefinedTargetMaxPq(24));
			Assert::AreEqual(Pq12(300.0), DvFidelity::PredefinedTargetMaxPq(25));
			for (uint8_t id : { 16, 18, 21 }) Assert::AreEqual(Pq12(48.0), DvFidelity::PredefinedTargetMaxPq(id));
			Assert::AreEqual(Pq12(108.0), DvFidelity::PredefinedTargetMaxPq(42));
			for (uint8_t id : { 27, 28 }) Assert::AreEqual(Pq12(600.0), DvFidelity::PredefinedTargetMaxPq(id));
			for (uint8_t id : { 48, 49 }) Assert::AreEqual(Pq12(1000.0), DvFidelity::PredefinedTargetMaxPq(id));
			for (uint8_t id : { 37, 38 }) Assert::AreEqual(Pq12(2000.0), DvFidelity::PredefinedTargetMaxPq(id));
			Assert::AreEqual(Pq12(100.0), DvFidelity::PredefinedTargetMaxPq(1));
		}

		// H1 (trims, the default-on dv_trims path): with the defaults the trim selection is the base's - the L8 target table
		// is index 1 only, so a title whose only L8 trim names preset 48 keeps the grader's L2 trims (9062e1560 chose L8).
		TEST_METHOD(DefaultTrimSelectionIsTheBaseSelection)
		{
			using namespace DvFidelityFixSupport;
			Assert::AreEqual(2081, DvTrimSelection::PredefinedTargetMaxPq(1));
			Assert::AreEqual(-1, DvTrimSelection::PredefinedTargetMaxPq(48), L"default table: index 1 only (base)");
			VpvDolbyVisionMetadata dm;
			dm.valid = true;
			dm.sourceMinPq = 62;
			dm.sourceMaxPq = static_cast<uint16_t>(Pq12(4000.0));
			dm.trims[0] = L2(Pq12(1000.0), 2300);
			dm.trims[1] = L8(48, 1800);
			dm.trimCount = 2;
			const DvTrimSelection::Selection s = DvTrimSelection::Select(dm, 1000.0);
			Assert::IsTrue(s.level == DvTrimSelection::Level::L2, L"base: the unresolved L8 preset leaves L2 in charge");
			Assert::AreEqual(1, s.l8Unresolved);
		}

		// H5: ms_weight never raises the contrast recovery (9062e1560: 4095 -> configured x 2.0).
		TEST_METHOD(MsWeightNeverRaisesContrastRecovery)
		{
			bool needed = false;
			double value = 0.0;
			Assert::IsTrue(DvFidelity::ScaleContrastRecovery(4095, 0.5, needed, value));
			Assert::IsTrue(value <= 0.5, L"capped at 1.0x");
			Assert::IsTrue(DvFidelity::ScaleContrastRecovery(1024, 0.5, needed, value));
			Assert::AreEqual(0.25, value, 1e-12, L"a lower weight still lowers it");
		}

		// H5: the P14 need stays authoritative - a clean source gets no recovery even when the trim carries ms_weight 2048
		// (dovi_tool's default; 803 of 828 L8 blocks in the public fixtures). 9062e1560 gave it the configured value.
		TEST_METHOD(P14NeedStaysAuthoritativeOverMsWeight)
		{
			SourceIdentity::ClassicalQuality clean;
			clean.reading = true;
			clean.bitrateQuality = 0.99;
			const SourceIdentity::QualityView view = SourceIdentity::View(nullptr, clean, false, 0);
			const DmCurve::Recovery r = DmCurve::RecoveryFromNeed(view, 0.35, 2048);
			Assert::IsFalse(r.needed, L"the need product says not needed");
			Assert::AreEqual(0.0, r.value);
			SourceIdentity::ClassicalQuality poor = clean;
			poor.bitrateQuality = 0.2;
			const DmCurve::Recovery rp = DmCurve::RecoveryFromNeed(SourceIdentity::View(nullptr, poor, false, 0), 0.35, 4095);
			Assert::IsTrue(rp.needed);
			Assert::IsTrue(rp.value <= 0.35, L"never above the P14 decision");
		}

		// M1: L5 seeds the bounds only at cold start; once the trusted (optical) bounds exist they alone decide.
		TEST_METHOD(L5BoundsOnlyUntilTrustedBoundsSettle)
		{
			VpvDolbyVisionMetadata dm;
			dm.valid = true;
			dm.hasActiveArea = true;
			dm.activeAreaLeft = 0;
			dm.activeAreaRight = 0;
			dm.activeAreaTop = 276;      // a wrong / stale L5 (2.39:1 letterbox) on a 16:9 picture
			dm.activeAreaBottom = 276;
			int l = 0, t = 0, r = 0, b = 0;
			Assert::IsTrue(DvFidelity::ResolveActivePictureBounds(true, 0, 0, 1920, 1080, &dm, 1920, 1080, l, t, r, b));
			Assert::AreEqual(0, t, L"trusted bounds settled: L5 no longer shrinks them");
			Assert::AreEqual(1080, b);
			Assert::IsTrue(DvFidelity::ResolveActivePictureBounds(false, 0, 0, 0, 0, &dm, 1920, 1080, l, t, r, b));
			Assert::AreEqual(276, t, L"cold start: L5 seeds the bounds");
			Assert::AreEqual(1080 - 276, b);
		}

		// M6: the tunnel carries 16-bit containers: a 15-byte L8 block is the 13-byte container plus two unknown bytes
		// (base: no mid_contrast), an 11-byte L2 block is too short and skipped (9062e1560 decoded both as RPU layouts).
		TEST_METHOD(TunnelTrimsAreParsedAsTheBaseContainerOnly)
		{
			using namespace DvFidelityFixSupport;
			DvLoopback::DmFields dm = BaseDm();
			DvLoopback::DmExtBlock l8 = DvLoopback::Ext::L8(1, 2300, 2048, 2048, 2048, 2048, 2048);
			Assert::AreEqual<size_t>(13, l8.payload.size());
			l8.payload.push_back(0x09);
			l8.payload.push_back(0x00);
			dm.ext.push_back(l8);
			dm.ext.push_back(DvLoopback::Ext::Raw(2, { 0x0C, 0x02, 0x08, 0x00, 0x80, 0x08, 0x00, 0x80, 0x08, 0x00, 0x40 }));
			const VpvDolbyVisionMetadata md = Decode(dm, true);
			int l2 = 0, l8n = 0;
			for (int k = 0; k < md.trimCount; ++k)
			{
				if (md.trims[k].level == 2) ++l2;
				if (md.trims[k].level == 8)
				{
					++l8n;
					Assert::IsFalse(md.trims[k].hasMidContrastAndClip, L"15 bytes: no mid_contrast in the 16-bit container");
					Assert::AreEqual<int>(2300, md.trims[k].slope);
				}
			}
			Assert::AreEqual(1, l8n);
			Assert::AreEqual(0, l2, L"an 11-byte L2 block is too short for the container: skipped");
		}

		// H1 (signal): the decoded DM is the base's - L9 comes only from the metadata extension (dv_tunnel_fixes), and an
		// L9 block with custom-primaries index 255 is kept as the index even when its primaries do not parse.
		TEST_METHOD(TunnelDmL9IsTheBaseDecode)
		{
			using namespace DvFidelityFixSupport;
			DvLoopback::DmFields dm = BaseDm();
			dm.ext.push_back(DvLoopback::Ext::Raw(9, { 0 }));
			Assert::IsFalse(Decode(dm, false).hasL9, L"no metadata extension: L9 is not decoded (base)");
			Assert::IsTrue(Decode(dm, true).hasL9);
			DvLoopback::DmFields custom = BaseDm();
			custom.ext.push_back(DvLoopback::Ext::Raw(9, std::vector<uint8_t>(17, 0)));
			custom.ext.back().payload[0] = 255;
			const VpvDolbyVisionMetadata md = Decode(custom, true);
			Assert::IsTrue(md.hasL9, L"a 17-byte L9 block is kept (base) even when its custom primaries are degenerate");
			Assert::AreEqual<int>(255, md.l9SourcePrimaryIndex);
		}
	};
}
