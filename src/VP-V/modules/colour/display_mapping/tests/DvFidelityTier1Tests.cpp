// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Tier 1 Dolby Vision Metadata Fidelity adversarial Red-Team & formal ITU-R BT.2124 DeltaE_ITP
// measurement suite (T1.1-T1.5). Exercises real HDMI tunnel packet CRC + 2-of-3 voting unpack
// (VpvDolbyVisionTunnelFormatter / VpvDvTunnelSession), DvHostStage, DmCurve, DvDolbyStyle,
// DvTrimSelection, and headless WARP GPU rendering (pl_render_image + bundled DV trims.glsl)
// with same-input naive/pre-Tier-1 negative controls on every invariant.
#include "pch.h"
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <VP-V/core/OriginalPathway.h>
#include <VP-V/modules/colour/display_mapping/DmCurve.h>
#include <VP-V/modules/colour/display_mapping/DvDolbyStyle.h>
#include <VP-V/modules/colour/display_mapping/DvHostFidelity.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/colour/display_mapping/DvTrimSelection.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/drive/led_measure/LedMeasurementHook.h>
#include <VP-V/modules/input/signal/DvFidelityMetadata.h>
#include <VP-V/modules/input/signal/DvMetadataHold.h>
#include <VP-V/modules/input/signal/DvSignalLevels.h>
#include <VP-V/modules/input/signal/DvTunnelMetadataExtension.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionTunnelFormatter.h>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutStage.h>
#include <VP-V/segments/OutputSegments.h>
#include <VideoProcessor-Lib/vprenderer/DolbyVisionLuminancePolicy.h>
#include <VP-V/modules/colour/display_mapping/DvSceneMinPolicy.h>   // W6-7A-4: ApplyWithSceneMin moved here
#include <VP-V/modules/input/signal/dv_loopback/DvLoopbackHarness.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <vector>

// R2-FIX-DVFID (WAIVER-DVFID-SWITCHES): every DV-FID behaviour is now behind its own switch, default off (owner rule
// 115 COLOUR 23). These suites test the behaviours themselves, so they drive the production entry points with every
// switch ON for a DV frame with DM (as the host does once the owner turns them on), and OFF for a frame without DM
// (the host's Original pathway / dv_display_mapping=original). Before: PrepareDvFidelityFrame(img, dm, ext, dolby,
// fresh, seq, renderer) with the behaviours unconditional. After: the same arguments through FrameInputs + switches.
namespace DvFidLegacy
{
	inline DvHostFidelity::FrameInputs Inputs(const VpvDolbyVisionMetadata* dm, const DvFidelity::FrameExtension* ext,
		bool dolbyStyleWanted, bool isFreshFrame, uint64_t sourceSequence, pl_renderer renderer)
	{
		DvHostFidelity::FrameInputs in;
		in.dm = dm;
		in.ext = ext;
		in.switches = dm ? DvFidelity::AllSwitchesOn() : DvFidelity::Switches();
		in.dolbyStyleWanted = dolbyStyleWanted;
		in.isFreshFrame = isFreshFrame;
		in.sourceSequence = sourceSequence;
		in.processingRenderer = renderer;
		return in;
	}
	inline void Frame(DvHostStage& stage, pl_frame& image, const VpvDolbyVisionMetadata* dm, const DvFidelity::FrameExtension* ext,
		bool dolbyStyleWanted, bool isFreshFrame = true, uint64_t sourceSequence = 0, pl_renderer renderer = nullptr)
	{
		stage.PrepareDvFidelityFrame(image, Inputs(dm, ext, dolbyStyleWanted, isFreshFrame, sourceSequence, renderer));
	}
	inline void Host(DvHostFidelity::FrameState& st, pl_frame& image, const VpvDolbyVisionMetadata* dm, const DvFidelity::FrameExtension* ext,
		bool dolbyStyleWanted, bool isFreshFrame, uint64_t sourceSequence, pl_renderer renderer)
	{
		DvHostFidelity::PrepareDvFidelityFrame(st, image, Inputs(dm, ext, dolbyStyleWanted, isFreshFrame, sourceSequence, renderer));
	}
	inline const DvFidelity::Switches* On() { static const DvFidelity::Switches on = DvFidelity::AllSwitchesOn(); return &on; }
}


namespace Tests
{
	namespace DvFidelityTier1Support
	{
		using Trim = VpvDolbyVisionMetadata::Trim;

		constexpr uint32_t kTunnelW = 640;
		constexpr uint32_t kTunnelH = 120;

		inline uint16_t Pq12(double nits)
		{
			return static_cast<uint16_t>(std::lround(DvMath::PqFromNits(nits) * 4095.0));
		}

		// ITU-R BT.2124-0 Section 2 objective HDR colour difference DeltaE_ITP (1.0 == 1 JND).
		// Inputs are absolute linear RGB tristimulus values in cd/m^2 (nits) in `primaries` space.
		inline void LinearRgbNitsToBt2020Nits(const double rgbNits[3], const DvFidelity::RawPrimaries& prim, double outBt2020Nits[3])
		{
			const double rSrc[2] = { prim.rx, prim.ry }, gSrc[2] = { prim.gx, prim.gy };
			const double bSrc[2] = { prim.bx, prim.by }, wSrc[2] = { prim.wx, prim.wy };
			const double r2020[2] = { 0.708, 0.292 }, g2020[2] = { 0.170, 0.797 };
			const double b2020[2] = { 0.131, 0.046 }, w65[2] = { 0.3127, 0.3290 };
			double srcToXyz[3][3] = {}, bt2020ToXyz[3][3] = {}, xyzTo2020[3][3] = {};
			Assert::IsTrue(DvMath::RgbToXyz(rSrc, gSrc, bSrc, wSrc, srcToXyz));
			Assert::IsTrue(DvMath::RgbToXyz(r2020, g2020, b2020, w65, bt2020ToXyz));
			Assert::IsTrue(DvMath::Invert(bt2020ToXyz, xyzTo2020));
			double xyz[3] = {};
			DvMath::Mul(srcToXyz, rgbNits, xyz);
			DvMath::Mul(xyzTo2020, xyz, outBt2020Nits);
		}

		inline void Bt2020NitsToItp(const double bt2020Nits[3], double itp[3])
		{
			const double norm[3] = {
				(bt2020Nits[0] > 0.0 ? bt2020Nits[0] : 0.0) / 10000.0,
				(bt2020Nits[1] > 0.0 ? bt2020Nits[1] : 0.0) / 10000.0,
				(bt2020Nits[2] > 0.0 ? bt2020Nits[2] : 0.0) / 10000.0,
			};
			double lms[3] = {};
			DvMath::Mul(DvMath::kRgb2020ToLms, norm, lms);
			const double lmsPq[3] = {
				DvMath::PqFromNits(lms[0] * 10000.0),
				DvMath::PqFromNits(lms[1] * 10000.0),
				DvMath::PqFromNits(lms[2] * 10000.0),
			};
			double ictcp[3] = {};
			DvMath::Mul(DvMath::kLmsToIctcp, lmsPq, ictcp);
			// ITU-R BT.2124-0 Eq. (5): I = I, T = 0.5 * Ct, P = Cp.
			itp[0] = ictcp[0];
			itp[1] = 0.5 * ictcp[1];
			itp[2] = ictcp[2];
		}

		// ITU-R BT.2124-0 Section 3: scalar 720 normalizes 1 Just Noticeable Difference (JND) to 1.0 DeltaE_ITP
		// (above libplacebo's ~0.35 DeltaE_ITP GLSL rational PQ polynomial residual).
		constexpr double kOneJndDeltaEItp = 1.0;

		inline double DeltaEItpBt2020(const double aBt2020Nits[3], const double bBt2020Nits[3])
		{
			double itpA[3] = {}, itpB[3] = {};
			Bt2020NitsToItp(aBt2020Nits, itpA);
			Bt2020NitsToItp(bBt2020Nits, itpB);
			const double dI = itpA[0] - itpB[0];
			const double dT = itpA[1] - itpB[1];
			const double dP = itpA[2] - itpB[2];
			// ITU-R BT.2124-0 Eq. (6): normative scalar 720 maps 1 JND -> 1.0.
			return 720.0 * std::sqrt(dI * dI + dT * dT + dP * dP);
		}

		inline double DeltaEItpInPrimaries(const double aNits[3], const double bNits[3], const DvFidelity::RawPrimaries& prim)
		{
			double a2020[3] = {}, b2020[3] = {};
			LinearRgbNitsToBt2020Nits(aNits, prim, a2020);
			LinearRgbNitsToBt2020Nits(bNits, prim, b2020);
			return DeltaEItpBt2020(a2020, b2020);
		}

		inline DvFidelity::RawPrimaries PrimariesP3D65()
		{
			DvFidelity::RawPrimaries p;
			Assert::IsTrue(DvFidelity::PredefinedSourcePrimaries(0, p));
			return p;
		}

		inline DvFidelity::RawPrimaries PrimariesBt2020()
		{
			DvFidelity::RawPrimaries p;
			Assert::IsTrue(DvFidelity::PredefinedSourcePrimaries(2, p));
			return p;
		}

		struct FallbackRegistry
		{
			std::map<std::string, std::string> engaged;
			DvHostStage::Engage Engage() { return [this](const char* id, const std::string& r) { engaged[id] = r; }; }
			DvHostStage::Release Release() { return [this](const char* id) { engaged.erase(id); }; }
			bool Has(const char* id) const { return engaged.count(id) != 0; }
		};

		inline CustomHookChain::Loader NoShaderLoader()
		{
			return {
				[](const std::string&, std::string&, std::string& reason) { reason = "not loaded"; return false; },
				[](const std::string&) -> const pl_hook* { return nullptr; },
				[](const pl_hook*& h) { h = nullptr; }
			};
		}

		inline VideoStateComPtr MakeTunnelState()
		{
			VideoStateComPtr state = new VideoState();
			state->valid = true;
			state->displayMode = std::make_shared<DisplayMode>(kTunnelW, kTunnelH, false, 24000, 1001);
			state->videoFrameEncoding = VideoFrameEncoding::R210;
			state->dolbyVisionTunnel = true;
			return state;
		}

		inline std::vector<uint8_t> PackTunnelR210(const DvLoopback::DmFields& dm, const DvLoopback::PacketHeader& hdr)
		{
			DvLoopback::IptPicture pic;
			pic.Resize(kTunnelW, kTunnelH);
			for (uint32_t y = 0; y < kTunnelH; ++y)
			{
				for (uint32_t x = 0; x < kTunnelW; ++x)
				{
					const size_t p = static_cast<size_t>(y) * kTunnelW + x;
					pic.i[p] = static_cast<uint16_t>(320 + (x * 11 + y * 5) % 2800);
					pic.Chroma(p) = static_cast<uint16_t>(1600 + (x + 3 * y) % 900);
				}
			}
			std::vector<uint8_t> rgb;
			Assert::IsTrue(DvLoopback::BuildTunnelRgb8(pic, dm, hdr, rgb, nullptr));
			DvLoopback::ContainerOptions opts;
			opts.encoding = VideoFrameEncoding::R210;
			opts.high8 = false;
			opts.rowBytes = ((kTunnelW + 63) / 64) * 256;
			std::vector<uint8_t> r210;
			DvLoopback::WrapRgb8(rgb, kTunnelW, kTunnelH, opts, r210);
			return r210;
		}

		// Bit-writer helper for RPU bit-packed payloads (MSB-first).
		struct BitPacker
		{
			std::vector<uint8_t> bytes;
			size_t bitPos = 0;

			void PutBits(uint32_t val, unsigned width)
			{
				for (int b = static_cast<int>(width) - 1; b >= 0; --b)
				{
					if ((bitPos & 7U) == 0)
						bytes.push_back(0);
					if ((val >> b) & 1U)
						bytes.back() |= static_cast<uint8_t>(1U << (7U - (bitPos & 7U)));
					++bitPos;
				}
			}

			void PadZeroToByte()
			{
				while ((bitPos & 7U) != 0)
					PutBits(0, 1);
			}
		};

		inline Trim MakeL2(uint16_t targetPq, uint16_t slope = 2048, uint16_t offset = 2048, uint16_t power = 2048,
			uint16_t cw = 2048, uint16_t sg = 2048, int16_t ms = -1)
		{
			Trim t;
			t.level = 2;
			t.targetMaxPq = targetPq;
			t.slope = slope;
			t.offset = offset;
			t.power = power;
			t.chromaWeight = cw;
			t.saturationGain = sg;
			t.msWeight = ms;
			return t;
		}

		inline Trim MakeL8(uint8_t id, uint16_t slope = 2048, uint16_t offset = 2048, uint16_t power = 2048,
			uint16_t cw = 2048, uint16_t sg = 2048, int16_t ms = 2048)
		{
			Trim t = MakeL2(0, slope, offset, power, cw, sg, ms);
			t.level = 8;
			t.targetDisplayIndex = id;
			return t;
		}
	}

	// =========================================================================
	// CPU + End-to-End HDMI Tunnel Red-Team Suite (T1.1 - T1.5 + Invariance)
	// =========================================================================
	TEST_CLASS(DvFidelityTier1Tests)
	{
	public:
		// T1.1: End-to-end tunnel dm[1] scene_refresh_flag parsing, deferred affected_id != current_id
		// activation, no_md continuation non-repeat, held/static suppression, AppearanceStage cut
		// propagation, and ColorMapSwitchState restoration across non-DV and Original frames.
		TEST_METHOD(Tier1SceneRefreshPropagatesOnceAndRestoresNonDvAndOriginal)
		{
			using namespace DvFidelityTier1Support;
			VpvDolbyVisionTunnelFormatter formatter;
			formatter.SetMetadataExtension(std::make_shared<DvTunnelMetadataExtension>());
			formatter.SetBugHuntFixes(true);
			VideoStateComPtr state = MakeTunnelState();
			formatter.OnVideoState(state);

			DvLoopback::DmFields shotA = DvLoopback::DmFields::Ipt();
			shotA.sceneRefresh = 1;
			shotA.sourceMinPq = 62;
			shotA.sourceMaxPq = Pq12(4000.0);
			shotA.ext.push_back(DvLoopback::Ext::L1(62, Pq12(4000.0), Pq12(300.0)));

			DvLoopback::DmFields shotACont = shotA;
			shotACont.sceneRefresh = 0;

			DvLoopback::DmFields shotBCut = DvLoopback::DmFields::Ipt();
			shotBCut.sceneRefresh = 1;
			shotBCut.sourceMinPq = 10;
			shotBCut.sourceMaxPq = Pq12(4000.0);
			shotBCut.ext.push_back(DvLoopback::Ext::L1(10, Pq12(150.0), Pq12(15.0)));

			// Frame 1: shot A cut (dm[1] = 1, affectedId == currentId == 1) -> sceneRefreshFlag == true.
			DvLoopback::PacketHeader hdr1{};
			hdr1.affectedId = hdr1.currentId = 1;
			const std::vector<uint8_t> bytes1 = PackTunnelR210(shotA, hdr1);
			Assert::IsTrue(formatter.AnalyzeFrame(VideoFrame(bytes1.data(), 1, 0, nullptr)) ==
				VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
			Assert::IsTrue(formatter.GetDolbyVisionFidelityMetadata().sceneRefreshFlag,
				L"frame 1 with dm[1]=1 must report sceneRefreshFlag == true");

			// Frame 2: no_md=1 continuation on active ID 1 -> must NOT re-fire sceneRefreshFlag!
			DvLoopback::PacketHeader hdrNoMd{};
			hdrNoMd.affectedId = hdrNoMd.currentId = 1;
			hdrNoMd.noMetadata = true;
			const std::vector<uint8_t> bytesNoMd = PackTunnelR210(shotA, hdrNoMd);
			Assert::IsTrue(formatter.AnalyzeFrame(VideoFrame(bytesNoMd.data(), 2, 0, nullptr)) ==
				VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
			Assert::IsFalse(formatter.GetDolbyVisionFidelityMetadata().sceneRefreshFlag,
				L"subsequent no_md frame must not repeat sceneRefreshFlag");

			// Frame 3: normal mid-shot DM (dm[1] = 0) -> sceneRefreshFlag == false.
			const std::vector<uint8_t> bytesCont = PackTunnelR210(shotACont, hdr1);
			Assert::IsTrue(formatter.AnalyzeFrame(VideoFrame(bytesCont.data(), 3, 0, nullptr)) ==
				VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
			Assert::IsFalse(formatter.GetDolbyVisionFidelityMetadata().sceneRefreshFlag,
				L"dm[1]=0 frame must report sceneRefreshFlag == false");

			// Frame 4: deferred pending DM (affectedId = 2, currentId = 1, dm[1] = 1):
			// must NOT fire on frame 4 (still showing ID 1), and MUST fire on frame 5 when ID 2 activates!
			DvLoopback::PacketHeader hdrPending{};
			hdrPending.currentId = 1;
			hdrPending.affectedId = 2;
			const std::vector<uint8_t> bytesPending = PackTunnelR210(shotBCut, hdrPending);
			Assert::IsTrue(formatter.AnalyzeFrame(VideoFrame(bytesPending.data(), 4, 0, nullptr)) ==
				VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
			Assert::IsFalse(formatter.GetDolbyVisionFidelityMetadata().sceneRefreshFlag,
				L"deferred affectedId != currentId cut must wait until target picture");
			Assert::AreEqual(Pq12(4000.0), formatter.GetVpvDolbyVisionMetadata().sceneMaxPq);

			DvLoopback::PacketHeader hdrActivate{};
			hdrActivate.currentId = hdrActivate.affectedId = 2;
			hdrActivate.noMetadata = true;
			const std::vector<uint8_t> bytesActivate = PackTunnelR210(shotBCut, hdrActivate);
			Assert::IsTrue(formatter.AnalyzeFrame(VideoFrame(bytesActivate.data(), 5, 0, nullptr)) ==
				VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
			Assert::IsTrue(formatter.GetDolbyVisionFidelityMetadata().sceneRefreshFlag,
				L"deferred cut must fire sceneRefreshFlag on exact picture where affectedId becomes active");
			Assert::AreEqual(Pq12(150.0), formatter.GetVpvDolbyVisionMetadata().sceneMaxPq);

			// Frame 6: damaged continuation packet -> held DM (reusedPreviousDm == true) must suppress sceneRefreshFlag!
			DvLoopback::DmFields bigCut = shotBCut;
			for (uint8_t k = 0; k < 4; ++k)
				bigCut.ext.push_back(DvLoopback::Ext::L8(1, 2200, 2048, 2048, 2048, 2048, 2048));
			DvLoopback::PacketHeader hdr3{};
			hdr3.currentId = 2;
			hdr3.affectedId = 3;
			std::vector<uint8_t> damaged = PackTunnelR210(bigCut, hdr3);
			const size_t rowBytes = ((kTunnelW + 63) / 64) * 256;
			auto pixelOffset = [&](size_t px) { return (px / kTunnelW) * rowBytes + (px % kTunnelW) * 4; };
			for (size_t p = 3072; p < 2 * 3072; ++p)
				std::copy(damaged.begin() + pixelOffset(p + 60 * kTunnelW),
					damaged.begin() + pixelOffset(p + 60 * kTunnelW) + 4,
					damaged.begin() + pixelOffset(p));
			Assert::IsTrue(formatter.AnalyzeFrame(VideoFrame(damaged.data(), 6, 0, nullptr)) ==
				VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
			Assert::IsTrue(formatter.GetVpvDolbyVisionMetadata().reusedPreviousDm);
			Assert::IsFalse(formatter.GetDolbyVisionFidelityMetadata().sceneRefreshFlag,
				L"held/reused DM on damaged frame must never re-fire sceneRefreshFlag");

			// Host stage switch + AppearanceStage cut propagation + non-DV / Original restore proof:
			FallbackRegistry reg;
			DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());
			pl_color_map_params cmp = pl_color_map_default_params;
			cmp.metadata = PL_HDR_METADATA_HDR10;
#if defined(VP_LIBPLACEBO_BETA)
			cmp.dynamic_target = true;
			cmp.film_strength = 0.35f;
#endif
			pl_frame dvImg{};
			dvImg.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			dvImg.color = pl_color_space_hdr10;
			pl_frame target{};
			target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
			target.color.transfer = PL_COLOR_TRC_PQ;
			target.color.hdr.max_luma = 150.0f;

			VpvDolbyVisionMetadata dmCut{};
			dmCut.valid = true;
			dmCut.sourceMinPq = 10;
			dmCut.sourceMaxPq = Pq12(4000.0);
			dmCut.hasSceneMetadata = true;
			dmCut.sceneMinPq = 10;
			dmCut.sceneAvgPq = Pq12(15.0);
			dmCut.sceneMaxPq = Pq12(150.0);
			DvFidelity::FrameExtension extCut{};
			extCut.sceneRefreshFlag = true;

			// Negative control: before PrepareDvFidelityFrame, scene_avg and scene_max are 0 (vulnerable to peak_detect PL_DEF!).
			Assert::AreEqual(0.0f, dvImg.color.hdr.scene_avg);
			Assert::AreEqual(0.0f, dvImg.color.hdr.scene_max[0]);

			DvFidLegacy::Frame(stage, dvImg, &dmCut, &extCut, true, true, 100, nullptr);
			Assert::IsTrue(stage.HasAuthoritativeDvL1());
			Assert::IsTrue(stage.LastFrameSceneRefresh());
			Assert::AreEqual(static_cast<float>(dmCut.sceneMaxPq) / 4095.0f, dvImg.color.hdr.max_pq_y, 1e-6f);
			Assert::AreEqual(static_cast<float>(dmCut.sceneAvgPq) / 4095.0f, dvImg.color.hdr.avg_pq_y, 1e-6f);
			Assert::IsTrue(dvImg.color.hdr.scene_avg > 14.0f && dvImg.color.hdr.scene_avg < 16.0f);
			Assert::IsTrue(dvImg.color.hdr.scene_max[0] > 149.0f && dvImg.color.hdr.scene_max[0] < 151.0f);

			CustomHookChain::TemplateValues tmpl;
			bool trimsWanted = false;
			DvHostStage::ParameterList trimsParams;
			VideoState vstate;
			const std::string dolbyMode = "dolby_style", curveName = "spline", emptyFolder;
			stage.PrepareToneAndTrims({ dolbyMode, false, curveName, emptyFolder, true, dvImg, target,
				&dmCut, 2.4, vstate, nullptr, 100, true, nullptr, &extCut }, cmp, tmpl, trimsWanted, trimsParams);
			Assert::IsTrue(cmp.metadata == PL_HDR_METADATA_CIE_Y);
#if defined(VP_LIBPLACEBO_BETA)
			Assert::IsFalse(cmp.dynamic_target);
			Assert::AreEqual(0.0f, cmp.film_strength, 0.0f);
#endif
			// Cadence repeat of sequence 100 must NOT report a second fresh scene refresh:
			DvFidLegacy::Frame(stage, dvImg, &dmCut, &extCut, true, false, 100, nullptr);
			Assert::IsFalse(stage.LastFrameSceneRefresh(), L"cadence repeat must not re-fire LastFrameSceneRefresh");

			// Non-DV HDR10 frame restores baseline cleanly:
			pl_frame hdr10Img = dvImg;
			hdr10Img.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
			DvFidLegacy::Frame(stage, hdr10Img, nullptr, nullptr, false, true, 101, nullptr);
			Assert::IsFalse(stage.HasAuthoritativeDvL1());
			stage.PrepareToneAndTrims({ dolbyMode, false, curveName, emptyFolder, true, hdr10Img, target,
				nullptr, 2.4, vstate, nullptr, 101, true, nullptr, nullptr }, cmp, tmpl, trimsWanted, trimsParams);
			Assert::IsTrue(cmp.metadata == PL_HDR_METADATA_HDR10);
#if defined(VP_LIBPLACEBO_BETA)
			Assert::IsTrue(cmp.dynamic_target);
			Assert::AreEqual(0.35f, cmp.film_strength, 0.0f);
#endif

			// Original pathway frame (colourStageRuns = false, toneMappingMode = "libplacebo", dm = nullptr in PrepareDvFidelityFrame)
			// must also leave all baseline fields untouched:
			DvFidLegacy::Frame(stage, dvImg, &dmCut, &extCut, true, true, 102, nullptr);
			stage.PrepareToneAndTrims({ dolbyMode, false, curveName, emptyFolder, true, dvImg, target,
				&dmCut, 2.4, vstate, nullptr, 102, true, nullptr, &extCut }, cmp, tmpl, trimsWanted, trimsParams);
			const std::string origMode = "libplacebo";
			DvFidLegacy::Frame(stage, dvImg, nullptr, nullptr, false, true, 103, nullptr);
			stage.PrepareToneAndTrims({ origMode, false, curveName, emptyFolder, false, dvImg, target,
				&dmCut, 2.4, vstate, nullptr, 103, false, nullptr, nullptr }, cmp, tmpl, trimsWanted, trimsParams);
			Assert::IsFalse(stage.HasAuthoritativeDvL1(), L"Original pathway must clear authoritativeDvL1");
			Assert::IsTrue(cmp.metadata == PL_HDR_METADATA_HDR10, L"Original pathway must restore configured metadata");
#if defined(VP_LIBPLACEBO_BETA)
			Assert::IsTrue(cmp.dynamic_target, L"Original pathway must restore dynamic_target");
			Assert::AreEqual(0.35f, cmp.film_strength, 0.0f, L"Original pathway must restore film_strength");
#endif
		}

		// T1.2: Standard L9 indices 0..4 + 17-byte custom Q0.15 CIE xy decoding through tunnel CRC,
		// pl_primaries_valid check, and rejection of collinear / out-of-range / malformed primaries.
		TEST_METHOD(Tier1L9StandardAndCustomPrimariesDecodeAndRejectDegenerate)
		{
			using namespace DvFidelityTier1Support;
			// All 5 standard CMv4.0 L9 indices (0..4) resolve to valid invertible primaries.
			// WAIVER-DVFID-H2-L9TABLE: before (9062e1560, pinned the wrong table): rx { 0.680, 0.640, 0.708, 0.680, 0.680 },
			// wx { 0.3127, 0.3127, 0.3127, 0.32168, 0.314 } (3 = P3-D60, 4 = P3-DCI). After: the public dovi_tool table
			// (primaries.rs PREDEFINED_COLORSPACE_PRIMARIES, commit 614c816b): 3 = BT.601 NTSC / SMPTE-C, 4 = BT.601 PAL.
			const double expectedRx[5] = { 0.68, 0.64, 0.708, 0.63, 0.64 };
			const double expectedWx[5] = { 0.3127, 0.3127, 0.3127, 0.3127, 0.3127 };
			for (uint8_t idx = 0; idx <= 4; ++idx)
			{
				VpvDolbyVisionMetadata md{};
				md.valid = true;
				DvFidelity::FrameExtension ext{};
				Assert::IsTrue(DvSignalLevels::ParseL9(&idx, 1, md, &ext));
				DvFidelity::RawPrimaries prim{};
				Assert::IsTrue(DvSignalLevels::ResolveL9Primaries(md, &ext, prim));
				Assert::AreEqual(expectedRx[idx], prim.rx, 1e-6);
				Assert::AreEqual(expectedWx[idx], prim.wx, 1e-6);

				pl_frame img{};
				img.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
				img.color = pl_color_space_hdr10;
				DvHostFidelity::FrameState st{};
				DvFidLegacy::Host(st, img, &md, &ext, false, true, idx + 1, nullptr);
				Assert::IsTrue(pl_primaries_valid(&img.color.hdr.prim));
				Assert::AreEqual(static_cast<float>(expectedRx[idx]), img.color.hdr.prim.red.x, 1e-5f);
			}

			// End-to-end 17-byte custom Q0.15 CIE xy (index = 255, custom wide cinema gamut inside BT.2020) via HDMI tunnel:
			auto q15 = [](double v) -> uint16_t { return static_cast<uint16_t>(std::lround(v * 32767.0)); };
			std::vector<uint8_t> customL9 = { 255 };
			const double customCoords[8] = { 0.692, 0.305, 0.210, 0.750, 0.140, 0.052, 0.3127, 0.3290 };
			for (double c : customCoords)
				DvLoopback::PutBe16(customL9, q15(c));
			Assert::AreEqual<size_t>(17, customL9.size());

			DvLoopback::DmFields dm = DvLoopback::DmFields::Ipt();
			dm.ext.push_back(DvLoopback::Ext::L1(0, Pq12(1000.0), Pq12(120.0)));
			dm.ext.push_back(DvLoopback::Ext::Raw(9, customL9));
			VideoStateComPtr state = MakeTunnelState();
			VpvDvTunnelSession session; session.ApplyFidelity(true);   // R2-FIX-DVFID L2: the sidecar is built only while a switch is on
			std::mutex mtx;
			DvLoopback::PacketHeader hdr{};
			const std::vector<uint8_t> wire = PackTunnelR210(dm, hdr);
			const auto out = session.AnalyzeFrame(mtx, state, VideoFrame(wire.data(), 1, 0, nullptr));
			Assert::IsTrue(out.dolby.hasL9 && out.dolby.l9SourcePrimaryIndex == 255);
			Assert::IsTrue(out.dolbyFidelity.hasL9CustomPrimaries);

			pl_frame dvImg{};
			dvImg.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			dvImg.color = pl_color_space_hdr10;
			DvHostFidelity::FrameState st{};
			DvFidLegacy::Host(st, dvImg, &out.dolby, &out.dolbyFidelity, false, true, 1, nullptr);
			Assert::IsTrue(pl_primaries_valid(&dvImg.color.hdr.prim));
			Assert::AreEqual(static_cast<float>(q15(0.692) / 32767.0), dvImg.color.hdr.prim.red.x, 1e-6f);
			Assert::AreEqual(static_cast<float>(q15(0.750) / 32767.0), dvImg.color.hdr.prim.green.y, 1e-6f);

			// StripDynamicToStatic preserves title-level L9 custom primaries during static metadata hold:
			DvFidelity::FrameExtension heldStatic = out.dolbyFidelity;
			DvFidelity::StripDynamicToStatic(heldStatic);
			Assert::IsTrue(heldStatic.hasL9CustomPrimaries, L"static hold keeps title-level L9 custom primaries");

			// Zero-filled 16-byte tail with valid predefined index 0 falls back cleanly to P3-D65:
			{
				std::vector<uint8_t> zeroTail(17, 0);
				zeroTail[0] = 0; // P3-D65
				VpvDolbyVisionMetadata md{};
				md.valid = true;
				DvFidelity::FrameExtension ext{};
				Assert::IsTrue(DvSignalLevels::ParseL9(zeroTail.data(), zeroTail.size(), md, &ext));
				Assert::IsFalse(ext.hasL9CustomPrimaries);
				DvFidelity::RawPrimaries resolved{};
				Assert::IsTrue(DvSignalLevels::ResolveL9Primaries(md, &ext, resolved));
				Assert::AreEqual(0.680, resolved.rx, 1e-9);
			}

			// Negative controls: malformed / degenerate / overflow custom primaries MUST be rejected!
			// (a) Q0.15 overflow (> 32767):
			{
				std::vector<uint8_t> overflow = customL9;
				overflow[1] = 0x80; overflow[2] = 0x00; // 32768 > 32767
				VpvDolbyVisionMetadata md{};
				DvFidelity::FrameExtension ext{};
				Assert::IsFalse(DvSignalLevels::ParseL9(overflow.data(), overflow.size(), md, &ext));
				Assert::IsFalse(md.hasL9);
			}
			// (b) Collinear primaries (R, G, B all on y = x -> singular XYZ matrix):
			{
				std::vector<uint8_t> collinear = { 255 };
				const double col[8] = { 0.30, 0.30, 0.40, 0.40, 0.20, 0.20, 0.3127, 0.3290 };
				for (double c : col) DvLoopback::PutBe16(collinear, q15(c));
				VpvDolbyVisionMetadata md{};
				DvFidelity::FrameExtension ext{};
				Assert::IsFalse(DvSignalLevels::ParseL9(collinear.data(), collinear.size(), md, &ext));
				pl_raw_primaries badPl = { { 0.30f, 0.30f }, { 0.40f, 0.40f }, { 0.20f, 0.20f }, { 0.3127f, 0.3290f } };
				Assert::IsFalse(pl_primaries_valid(&badPl), L"negative control: collinear primaries fail pl_primaries_valid");
			}
			// (c) Negative CIE z (x + y > 1.0):
			{
				std::vector<uint8_t> negZ = { 255 };
				const double nz[8] = { 0.75, 0.40, 0.265, 0.690, 0.150, 0.060, 0.3127, 0.3290 };
				for (double c : nz) DvLoopback::PutBe16(negZ, q15(c));
				VpvDolbyVisionMetadata md{};
				DvFidelity::FrameExtension ext{};
				Assert::IsFalse(DvSignalLevels::ParseL9(negZ.data(), negZ.size(), md, &ext));
			}
			// (d) 1-byte index 255 without 16-byte custom payload leaves hdr.prim untouched ({0}):
			{
				const uint8_t idx255 = 255;
				VpvDolbyVisionMetadata md{};
				md.valid = true;
				DvFidelity::FrameExtension ext{};
				Assert::IsTrue(DvSignalLevels::ParseL9(&idx255, 1, md, &ext));
				pl_frame img{};
				img.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
				DvHostFidelity::FrameState st2{};
				DvFidLegacy::Host(st2, img, &md, &ext, false, true, 9, nullptr);
				Assert::AreEqual(0.0f, img.color.hdr.prim.red.x, 0.0f);
			}
		}

		// T1.3: Full CMv4.0 target display table (ST 2084 exactness), 48-nit cinema projector bracketing,
		// zero l2First truncation (4 L2 + 8 L8 through HDMI tunnel), P3 vs BT.2020 gamut-match ranking
		// at 600/1000/2000 nits vs naive averaging negative control, and 15/10/12/13/19/25-byte L8 + 11-byte L2 wire parsing.
		TEST_METHOD(Tier1L8TargetTableZeroTruncationGamutMatchAndWireFormats)
		{
			using namespace DvFidelityTier1Support;
			using DvFidelity::GamutClass;

			// 1. Exhaustive ST 2084 PQ exactness & gamut check across all 12 standard CMv4.0 target display IDs:
			struct TargetSpec { uint8_t id; double nits; int pq; GamutClass gamut; };
			const TargetSpec table[] = {
				{  1,  100.0, 2081, GamutClass::Bt709  },
				{ 16,   48.0, 1787, GamutClass::DciP3  },
				{ 18,   48.0, 1787, GamutClass::DciP3  },
				{ 21,   48.0, 1787, GamutClass::DciP3  },
				{ 42,  108.0, 2112, GamutClass::DciP3  },
				{ 27,  600.0, 2851, GamutClass::DciP3  },
				{ 28,  600.0, 2851, GamutClass::Bt2020 },
				{ 24,  300.0, Pq12(300.0), GamutClass::Unknown },   // WAIVER-DVFID-M4: before: { 20, 1000 nits, P3 } (not a preset);
				{ 25,  300.0, Pq12(300.0), GamutClass::Unknown },   // after: dovi_tool level8.rs 24 | 25 => 300 nits (gamut unpublished)
				{ 48, 1000.0, 3079, GamutClass::DciP3  },
				{ 49, 1000.0, 3079, GamutClass::Bt2020 },
				{ 37, 2000.0, 3388, GamutClass::DciP3  },
				{ 38, 2000.0, 3388, GamutClass::Bt2020 },
			};
			for (const auto& row : table)
			{
				Assert::AreEqual(static_cast<int>(Pq12(row.nits)), row.pq);
				Assert::AreEqual(row.pq, DvTrimSelection::PredefinedTargetMaxPq(row.id, true));
				Assert::IsTrue(DvTrimSelection::PredefinedTargetPrimaries(row.id) == row.gamut);
			}
			for (uint8_t undef : { uint8_t(0), uint8_t(2), uint8_t(15), uint8_t(20), uint8_t(77), uint8_t(255) })
			{
				Assert::AreEqual(-1, DvTrimSelection::PredefinedTargetMaxPq(undef, true));
				Assert::IsTrue(DvTrimSelection::PredefinedTargetPrimaries(undef) == GamutClass::Unknown);
			}

			// 2. 70-nit dark-room P3 projector brackets between ID 21 (48-nit) and ID 1 (100-nit):
			{
				VpvDolbyVisionMetadata dm{};
				dm.valid = true;
				dm.sourceMinPq = 62;
				dm.sourceMaxPq = Pq12(4000.0);
				dm.trims[dm.trimCount++] = MakeL8(21, 2048 + 600); // 48-nit cinema: slope = 1.1465
				dm.trims[dm.trimCount++] = MakeL8(1, 2048 + 100);  // 100-nit SDR:   slope = 1.0244
				const auto sel = DvTrimSelection::Select(dm, 70.0, GamutClass::DciP3, nullptr, DvFidLegacy::On());
				Assert::IsTrue(sel.level == DvTrimSelection::Level::L8 && sel.apply);
				Assert::IsTrue(sel.lowerIndex == 0 && sel.upperIndex == 1 && sel.weight > 0.25 && sel.weight < 0.75);

				// Pre-T1 negative control (dropping ID 21 leaves only ID 1 = 100 nits, clamping 70 nits to 100-nit slope!):
				VpvDolbyVisionMetadata dmPre{};
				dmPre.valid = true;
				dmPre.sourceMinPq = 62;
				dmPre.sourceMaxPq = Pq12(4000.0);
				dmPre.trims[dmPre.trimCount++] = MakeL8(1, 2048 + 100);
				const auto preSel = DvTrimSelection::Select(dmPre, 70.0, GamutClass::DciP3, nullptr, DvFidLegacy::On());
				Assert::IsTrue(sel.params.base.slope - preSel.params.base.slope > 0.05,
					L"negative control: dropping 48-nit ID 21 loses >0.05 slope lift on a 70-nit projector");
			}

			// 3. Zero-truncation end-to-end tunnel proof: 4 L2 trims + 8 L8 trims (12 > kMaxTrims = 8):
			{
				DvLoopback::DmFields dmWire = DvLoopback::DmFields::Ipt();
				dmWire.sourceMinPq = 62;
				dmWire.sourceMaxPq = Pq12(4000.0);
				for (uint16_t pq : { Pq12(100.0), Pq12(300.0), Pq12(600.0), Pq12(1000.0) })
					dmWire.ext.push_back(DvLoopback::Ext::L2(pq, 2048 - 300, 2048, 2048, 2048, 2048, -1));
				const uint8_t l8Ids[8] = { 21, 1, 42, 27, 28, 48, 49, 37 };
				for (int i = 0; i < 8; ++i)
					dmWire.ext.push_back(DvLoopback::Ext::L8(l8Ids[i], static_cast<uint16_t>(2100 + i * 50),
						2048, 2048, 2048, static_cast<uint16_t>(2048 + (i + 1) * 40), 2048));

				VideoStateComPtr state = MakeTunnelState();
				VpvDvTunnelSession session; session.ApplyFidelity(true);   // R2-FIX-DVFID L2: the sidecar is built only while a switch is on
				std::mutex mtx;
				DvLoopback::PacketHeader hdr{};
				const std::vector<uint8_t> r210 = PackTunnelR210(dmWire, hdr);
				const auto out = session.AnalyzeFrame(mtx, state, VideoFrame(r210.data(), 1, 0, nullptr));

				// Legacy dm.trims[8] overflowed after 4 L2 + 4 L8 (dropping IDs 28, 48, 49, 37!):
				Assert::IsTrue(out.dolby.trimOverflow, L"legacy 8-slot array overflows at 12 total trims");
				Assert::AreEqual<uint8_t>(8, out.dolbyFidelity.l8TrimCount, L"dedicated l8Trims[16] keeps all 8 L8 trims");
				Assert::IsFalse(out.dolbyFidelity.l8TrimOverflow);

				// Negative control: selecting without ext at 1500 nits misses truncated IDs 48/37 (unbracketed vs L2 or wrong bracket):
				const auto truncatedSel = DvTrimSelection::Select(out.dolby, 1500.0, GamutClass::DciP3, nullptr, DvFidLegacy::On());
				const auto fullSel = DvTrimSelection::Select(out.dolby, 1500.0, GamutClass::DciP3, &out.dolbyFidelity, DvFidLegacy::On());
				Assert::IsTrue(fullSel.level == DvTrimSelection::Level::L8 && fullSel.l8FromExtension);
				Assert::IsTrue(fullSel.lowerIndex == 5 && fullSel.upperIndex == 7,
					L"full L8 array brackets 1500 nits cleanly between ID 48 (1000n) and ID 37 (2000n)");
				Assert::IsTrue(std::fabs(fullSel.params.base.slope - truncatedSel.params.base.slope) > 0.03,
					L"negative control: l2First 8-slot truncation alters selected 1500-nit trim slope by >0.03");
			}

			// 4. Gamut-match ranking at 600, 1000, and 2000 nits (P3 vs BT.2020) vs naive equal-PQ averaging negative control:
			struct DualCase { double nits; uint8_t p3Id; uint8_t bt2020Id; };
			const DualCase dualCases[] = {
				{  600.0, 27, 28 },
				{ 1000.0, 48, 49 },
				{ 2000.0, 37, 38 },
			};
			for (const auto& dc : dualCases)
			{
				Trim p3Trim = MakeL8(dc.p3Id, 2048 + 200, 2048, 2048, 2048, 2048 + 512, 2048); // satGain = 1.125
				p3Trim.hasSaturationVector = true;
				p3Trim.hasHueVector = true;
				for (int k = 0; k < 6; ++k) { p3Trim.saturationVector[k] = 176; p3Trim.hueVector[k] = 160; }

				Trim bt2020Trim = MakeL8(dc.bt2020Id, 2048 - 200, 2048, 2048, 2048, 2048 - 512, 2048); // satGain = 0.875
				bt2020Trim.hasSaturationVector = true;
				bt2020Trim.hasHueVector = true;
				for (int k = 0; k < 6; ++k) { bt2020Trim.saturationVector[k] = 80; bt2020Trim.hueVector[k] = 96; }

				VpvDolbyVisionMetadata dm{};
				dm.valid = true;
				dm.sourceMinPq = 62;
				dm.sourceMaxPq = Pq12(4000.0);
				DvFidelity::FrameExtension ext{};
				ext.l8Trims[ext.l8TrimCount++] = p3Trim;
				ext.l8Trims[ext.l8TrimCount++] = bt2020Trim;

				const double exactNits = DvMath::NitsFromPq(DvTrimSelection::PredefinedTargetMaxPq(dc.p3Id, true) / 4095.0);
				const auto selP3 = DvTrimSelection::Select(dm, exactNits, GamutClass::DciP3, &ext, DvFidLegacy::On());
				const auto sel2020 = DvTrimSelection::Select(dm, exactNits, GamutClass::Bt2020, &ext, DvFidLegacy::On());
				const auto sel709 = DvTrimSelection::Select(dm, exactNits, GamutClass::Bt709, &ext, DvFidLegacy::On());

				const auto wantP3 = DvTrimSelection::DecodeL8(p3Trim);
				const auto want2020 = DvTrimSelection::DecodeL8(bt2020Trim);
				const auto naiveAvg = DvTrimSelection::Lerp(wantP3, want2020, 0.5);

				Assert::AreEqual(wantP3.base.saturationGain, selP3.params.base.saturationGain, 1e-12);
				Assert::AreEqual(wantP3.saturation[0], selP3.params.saturation[0], 1e-12);
				Assert::AreEqual(want2020.base.saturationGain, sel2020.params.base.saturationGain, 1e-12);
				Assert::AreEqual(want2020.saturation[0], sel2020.params.saturation[0], 1e-12);
				Assert::AreEqual(wantP3.saturation[0], sel709.params.saturation[0], 1e-12,
					L"BT.709 display prefers nearer P3 target gamut over BT.2020");

				// Same-input naive averaging negative control: averaging P3 & BT.2020 dilutes saturation & hue vectors!
				Assert::IsTrue(std::fabs(selP3.params.saturation[0] - naiveAvg.saturation[0]) > 0.15 &&
					std::fabs(selP3.params.hueDegrees[0] - naiveAvg.hueDegrees[0]) > 7.0,
					L"negative control: naive 50/50 averaging dilutes gamut-specific saturation & hue vectors");
			}

			// 5. Wire-format edge cases: 15-byte container L8, 10/12/13/19/25-byte RPU-packed L8, 13-byte disambiguation, 11-byte RPU L2:
			// (a) 15-byte container L8 (mid_contrast = 2560, clip_trim omitted -> defaults to neutral 2048 -> 0.0):
			{
				std::vector<uint8_t> c15 = { 27 };
				for (uint16_t v : { uint16_t(2200), uint16_t(2048), uint16_t(2048), uint16_t(2048), uint16_t(2048), uint16_t(2048), uint16_t(2560) })
					DvLoopback::PutBe16(c15, v);
				Assert::AreEqual<size_t>(15, c15.size());
				Trim t{};
				Assert::IsTrue(DvFidelity::ParseTrimPayload(c15.data(), c15.size(), 8, t));
				Assert::IsTrue(t.hasMidContrastAndClip && t.midContrast == 2560 && t.clipTrim == 2048);
				const auto dec = DvTrimSelection::DecodeL8(t);
				Assert::AreEqual(0.0, dec.clipTrim, 0.0, L"15-byte L8 omitted clip_trim must decode to neutral 0.0");
				// Naive zero-fill negative control (clipTrim = 0 -> -0.5 highlight crush!):
				Trim zeroClip = t;
				zeroClip.clipTrim = 0;
				Assert::AreEqual(-0.5, DvTrimSelection::DecodeL8(zeroClip).clipTrim, 0.0,
					L"negative control: zero-filled clip_trim crushes highlights by -0.5");
			}
			// (b) 10, 12, 13, 19, 25-byte RPU bit-packed L8 + 13-byte container disambiguation:
			{
				auto packRpuL8 = [](size_t targetLen)
				{
					BitPacker bp;
					bp.PutBits(48, 8);    // target_display_index = 48 (1000-nit P3)
					bp.PutBits(2300, 12); // slope (>= 256 -> disambiguates 13B RPU from 13B BE16!)
					bp.PutBits(1950, 12); // offset
					bp.PutBits(2100, 12); // power
					bp.PutBits(2048, 12); // chromaWeight
					bp.PutBits(2400, 12); // saturationGain
					bp.PutBits(3072, 12); // msWeight
					if (targetLen >= 12)
						bp.PutBits(2500, 12); // midContrast
					if (targetLen == 12)
						bp.PadZeroToByte();   // +4 pad bits -> 12 bytes
					if (targetLen >= 13)
						bp.PutBits(1800, 12); // clipTrim -> exact 104 bits = 13 bytes
					if (targetLen >= 19)
						for (int k = 0; k < 6; ++k) bp.PutBits(static_cast<uint32_t>(140 + k), 8);
					if (targetLen >= 25)
						for (int k = 0; k < 6; ++k) bp.PutBits(static_cast<uint32_t>(110 + k), 8);
					return bp.bytes;
				};
				for (size_t len : { size_t(10), size_t(12), size_t(13), size_t(19), size_t(25) })
				{
					const std::vector<uint8_t> raw = packRpuL8(len);
					Assert::AreEqual(len, raw.size());
					Trim t{};
					Assert::IsTrue(DvFidelity::ParseTrimPayload(raw.data(), raw.size(), 8, t));
					Assert::AreEqual<uint8_t>(48, t.targetDisplayIndex);
					Assert::AreEqual<uint16_t>(2300, t.slope);
					Assert::AreEqual<uint16_t>(1950, t.offset);
					Assert::AreEqual<uint16_t>(2100, t.power);
					Assert::AreEqual<uint16_t>(2400, t.saturationGain);
					Assert::AreEqual<int16_t>(3072, t.msWeight);
					if (len == 10)
						Assert::IsFalse(t.hasMidContrastAndClip);
					if (len == 12)
						Assert::IsTrue(t.hasMidContrastAndClip && t.midContrast == 2500 && t.clipTrim == 2048);
					if (len >= 13)
						Assert::IsTrue(t.hasMidContrastAndClip && t.midContrast == 2500 && t.clipTrim == 1800);
					if (len >= 19)
						Assert::IsTrue(t.hasSaturationVector && t.saturationVector[0] == 140 && t.saturationVector[5] == 145);
					if (len == 25)
						Assert::IsTrue(t.hasHueVector && t.hueVector[0] == 110 && t.hueVector[5] == 115);
				}

				// 13-byte 16-bit BE container (with msWeight = -1 = 0xFFFF) disambiguates cleanly as BE container:
				const DvLoopback::DmExtBlock be13 = DvLoopback::Ext::L8(27, 2250, 1980, 2048, 2048, 2320, -1);
				Assert::AreEqual<size_t>(13, be13.payload.size());
				Trim tBe{};
				Assert::IsTrue(DvFidelity::ParseTrimPayload(be13.payload.data(), be13.payload.size(), 8, tBe));
				Assert::IsTrue(tBe.targetDisplayIndex == 27 && tBe.slope == 2250 && tBe.offset == 1980 &&
					tBe.saturationGain == 2320 && tBe.msWeight == -1 && !tBe.hasMidContrastAndClip);
			}
			// (c) 11-byte RPU bit-packed L2 (with both sentinel -1 = 0x1FFF and active 3500 ms_weight):
			for (int16_t wantMs : { int16_t(-1), int16_t(0), int16_t(2048), int16_t(3500), int16_t(4095) })
			{
				BitPacker bp;
				bp.PutBits(2851, 12);
				bp.PutBits(2200, 12);
				bp.PutBits(2000, 12);
				bp.PutBits(2100, 12);
				bp.PutBits(2048, 12);
				bp.PutBits(2300, 12);
				const uint32_t rawMs13 = wantMs < 0 ? static_cast<uint32_t>(wantMs + 8192) : static_cast<uint32_t>(wantMs);
				bp.PutBits(rawMs13, 13);
				bp.PadZeroToByte();
				Assert::AreEqual<size_t>(11, bp.bytes.size());
				Trim t2{};
				Assert::IsTrue(DvFidelity::ParseTrimPayload(bp.bytes.data(), bp.bytes.size(), 2, t2));
				Assert::IsTrue(t2.level == 2 && t2.targetMaxPq == 2851 && t2.slope == 2200 &&
					t2.offset == 2000 && t2.power == 2100 && t2.saturationGain == 2300 && t2.msWeight == wantMs);
			}
		}

		// T1.4: 6-byte container & 5-byte RPU-packed L3 offsets, L1_eff monotonicity clamping, and
		// ITU-R BT.2035 0.05-nit fog-safe min_pq ceiling vs unbounded black-crush negative control.
		TEST_METHOD(Tier1L3OffsetsMonotonicityAndFogSafeMinPqFloor)
		{
			using namespace DvFidelityTier1Support;

			// 1. 6-byte container and 5-byte RPU-packed L3 decode identically across boundary codes:
			const uint16_t codes[3][3] = {
				{ 0, 4095, 2048 },      // -2048, +2047, 0
				{ 2048 - 50, 2048 + 300, 2048 - 120 },
				{ 2048, 2048, 2048 },
			};
			for (const auto& c : codes)
			{
				std::vector<uint8_t> b6;
				DvLoopback::PutBe16(b6, c[0]);
				DvLoopback::PutBe16(b6, c[1]);
				DvLoopback::PutBe16(b6, c[2]);

				BitPacker bp;
				bp.PutBits(c[0], 12);
				bp.PutBits(c[1], 12);
				bp.PutBits(c[2], 12);
				bp.PadZeroToByte();
				Assert::AreEqual<size_t>(5, bp.bytes.size());

				DvFidelity::FrameExtension e6{}, e5{};
				Assert::IsTrue(DvSignalLevels::ParseL3(b6.data(), b6.size(), e6));
				Assert::IsTrue(DvSignalLevels::ParseL3(bp.bytes.data(), bp.bytes.size(), e5));
				Assert::IsTrue(e6.hasL3 && e5.hasL3);
				Assert::AreEqual(static_cast<int16_t>(static_cast<int>(c[0]) - 2048), e6.l3MinPqOffset);
				Assert::AreEqual(static_cast<int16_t>(static_cast<int>(c[1]) - 2048), e6.l3MaxPqOffset);
				Assert::AreEqual(static_cast<int16_t>(static_cast<int>(c[2]) - 2048), e6.l3AvgPqOffset);
				Assert::AreEqual(e6.l3MinPqOffset, e5.l3MinPqOffset);
				Assert::AreEqual(e6.l3MaxPqOffset, e5.l3MaxPqOffset);
				Assert::AreEqual(e6.l3AvgPqOffset, e5.l3AvgPqOffset);
			}
			// Out-of-range container code (> 4095) & wrong length rejected:
			{
				std::vector<uint8_t> bad6;
				DvLoopback::PutBe16(bad6, 4096);
				DvLoopback::PutBe16(bad6, 2048);
				DvLoopback::PutBe16(bad6, 2048);
				DvFidelity::FrameExtension ext{};
				Assert::IsFalse(DvSignalLevels::ParseL3(bad6.data(), bad6.size(), ext));
				Assert::IsFalse(DvSignalLevels::ParseL3(bad6.data(), 4, ext));
			}

			// 2. Monotonic clamping of L1_eff = clamp(L1 + L3, 0, 4095) with min <= avg <= max:
			VpvDolbyVisionMetadata dm{};
			dm.valid = true;
			dm.sourceMinPq = 62;
			dm.sourceMaxPq = Pq12(4000.0);
			dm.hasSceneMetadata = true;
			dm.sceneMinPq = 400;
			dm.sceneAvgPq = 800;
			dm.sceneMaxPq = 1200;

			const int16_t sweep[][3] = {
				{ -900, +3500, +3800 }, // min < 0, max > 4095, avg > max
				{ +1500, -500, -600 },  // min > max, avg < min (while avg > 0)
				{ +100, +200, -450 },   // avg pushed below min (800 - 450 = 350 < 500) -> clamps avg up to min!
			};
			for (const auto& off : sweep)
			{
				DvFidelity::FrameExtension ext{};
				ext.hasL3 = true;
				ext.l3MinPqOffset = off[0];
				ext.l3MaxPqOffset = off[1];
				ext.l3AvgPqOffset = off[2];
				const DvFidelity::EffectiveL1 eff = DvSignalLevels::ComputeEffectiveL1(dm, &ext);
				Assert::IsTrue(eff.valid);
				Assert::IsTrue(eff.maxPq <= 4095 && eff.minPq <= eff.maxPq);
				Assert::IsTrue(eff.avgPq >= eff.minPq && eff.avgPq <= eff.maxPq,
					L"L1_eff must maintain minPq <= avgPq <= maxPq monotonicity");

				const DvDolbyStyle::Curve c = DvDolbyStyle::ForDm(dm, 0.005, 100.0, &ext, true);
				double prev = -1.0;
				for (int i = 0; i <= 512; ++i)
				{
					const double y = c.Map(i / 512.0);
					Assert::IsTrue(std::isfinite(y) && y >= prev - 1e-12, L"ForDm curve with extreme L3 stays monotonic");
					prev = y;
				}
			}

			// 3. ITU-R BT.2035 0.05-nit dark-room veil floor proof + unbounded negative control:
			// Foggy shot: L1 min = 0.50 nits (intentional optical veil), avg = 25 nits, max = 1000 nits -> 100-nit target (0.005-nit black).
			VpvDolbyVisionMetadata fogDm{};
			fogDm.valid = true;
			fogDm.sourceMinPq = Pq12(0.005); // 62
			fogDm.sourceMaxPq = Pq12(4000.0);
			fogDm.hasSceneMetadata = true;
			fogDm.sceneMinPq = Pq12(0.50);
			fogDm.sceneAvgPq = Pq12(25.0);
			fogDm.sceneMaxPq = Pq12(1000.0);

			const double boundedMin = DvDolbyStyle::BoundedSceneMinPq(fogDm, nullptr);
			Assert::AreEqual(DvMath::PqFromNits(0.05), boundedMin, 1e-12,
				L"0.50-nit scene min must be capped at ITU-R BT.2035 0.05-nit ceiling");

			const DvDolbyStyle::Curve safeCurve = DvDolbyStyle::ForDm(fogDm, 0.005, 100.0, nullptr, true);
			const DvDolbyStyle::Curve unboundedNaive = DvDolbyStyle::Build(
				fogDm.sceneMinPq / 4095.0, fogDm.sceneAvgPq / 4095.0, fogDm.sceneMaxPq / 4095.0,
				DvMath::PqFromNits(0.005), DvMath::PqFromNits(100.0));

			const double fogInputPq = fogDm.sceneMinPq / 4095.0; // ~0.50 nits
			const double safeOutNits = DvMath::NitsFromPq(safeCurve.Map(fogInputPq));
			const double crushedOutNits = DvMath::NitsFromPq(unboundedNaive.Map(fogInputPq));
			Assert::IsTrue(safeOutNits > 0.35, L"bounded min_pq preserves intentional 0.50-nit optical fog well above black");
			Assert::AreEqual(0.005, crushedOutNits, 1e-4,
				L"negative control: unbounded per-scene min_pq crushes 0.50-nit fog all the way to 0.005-nit display black");

			// True-black shot (L1 min = 0) survives pl_color_space_infer via PL_COLOR_HDR_BLACK:
			fogDm.sceneMinPq = 0;
			pl_frame dvImg{};
			dvImg.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			dvImg.color = pl_color_space_hdr10;
			DvHostFidelity::FrameState st{};
			DvFidLegacy::Host(st, dvImg, &fogDm, nullptr, true, true, 1, nullptr);
			Assert::AreEqual(PL_COLOR_HDR_BLACK, dvImg.color.hdr.min_luma, 0.0f);
			pl_color_space inferred = dvImg.color;
			pl_color_space_infer(&inferred);
			Assert::AreEqual(PL_COLOR_HDR_BLACK, inferred.hdr.min_luma, 0.0f,
				L"PL_COLOR_HDR_BLACK prevents pl_color_space_infer from replacing 0-nit black with nominal SDR contrast black");
		}

		// T1.5: ms_weight proportional contrast_recovery scaling (0 -> 0.0, 2048 -> 1.0x, 4095 -> 4095/2048x,
		// -1 / HDR10 untouched), interpolation, fade, and clean-UHD non-zeroing proof.
		TEST_METHOD(Tier1MsWeightInterpolationFadeAndCleanUhdContrastRecovery)
		{
			using namespace DvFidelityTier1Support;
			SourceIdentity::ClassicalQuality cleanSnap{};
			cleanSnap.reading = true;
			cleanSnap.bitrateQuality = 1.0;
			const SourceIdentity::QualityView cleanUhd = SourceIdentity::View(nullptr, cleanSnap, false, 0);
			Assert::IsFalse(SourceIdentity::ContrastRecoveryActive(cleanUhd),
				L"precondition: clean high-bitrate UHD view disables artifact-based contrast_recovery");

			SourceIdentity::ClassicalQuality noisySnap{};
			noisySnap.reading = true;
			noisySnap.bitrateQuality = 0.20;
			const SourceIdentity::QualityView noisyStream = SourceIdentity::View(nullptr, noisySnap, false, 0);
			Assert::IsTrue(SourceIdentity::ContrastRecoveryActive(noisyStream));

			const double configured = 0.30;
			// Same-input pre-T1 negative control (sentinel -1 / ignored ms_weight zeroes recovery on clean UHD!):
			const auto preT1Clean = DmCurve::RecoveryFromNeed(cleanUhd, configured, DmCurve::kMsWeightUnspecified);
			Assert::AreEqual(0.0, preT1Clean.value, 0.0,
				L"negative control: without ms_weight, clean UHD source zeroes contrast_recovery to 0.0");

			// WAIVER-DVFID-H5: before (9062e1560): a valid ms_weight overrode the P14 need - clean UHD got
			// configured x ms/2048 (1024 -> 0.15, 2048 -> 0.30, 4095 -> 0.60) and ms 0 reported needed == false. After (CF-1 P4
			// kept, grain rule): the P14 need decides; ms_weight (dv_ms_weight on) may only LOWER the value on a source that
			// needs recovery, capped at 1.0x; on a clean source every ms_weight leaves recovery off.
			const auto ms0 = DmCurve::RecoveryFromNeed(noisyStream, configured, 0);
			Assert::IsTrue(ms0.needed && ms0.value == 0.0, L"ms_weight == 0 lowers the noisy source's recovery to 0 (the need stays P14's)");
			for (int ms : { 1024, 2048, 4095 })
				Assert::AreEqual(0.0, DmCurve::RecoveryFromNeed(cleanUhd, configured, ms).value, 0.0, L"clean UHD: P14 says not needed, whatever ms_weight");
			Assert::AreEqual(0.15, DmCurve::RecoveryFromNeed(noisyStream, configured, 1024).value, 1e-12);
			Assert::AreEqual(configured, DmCurve::RecoveryFromNeed(noisyStream, configured, 2048).value, 1e-12, L"ms_weight == 2048 -> 1.0x configured");
			Assert::AreEqual(configured, DmCurve::RecoveryFromNeed(noisyStream, configured, 4095).value, 1e-12, L"ms_weight == 4095: capped at 1.0x (never raised)");
			const auto msNoisyFallback = DmCurve::RecoveryFromNeed(noisyStream, configured, -1);
			Assert::AreEqual(configured, msNoisyFallback.value, 1e-12, L"sentinel -1 preserves P14 QualityView behavior");

			// Interpolation & fade across targets + DvHostStage integration & HDR10 restoration:
			VpvDolbyVisionMetadata dm{};
			dm.valid = true;
			dm.sourceMinPq = 62;
			dm.sourceMaxPq = Pq12(4000.0);
			dm.hasSceneMetadata = true;
			dm.sceneMinPq = 62;
			dm.sceneAvgPq = Pq12(80.0);
			dm.sceneMaxPq = Pq12(2000.0);
			DvFidelity::FrameExtension ext{};
			ext.l8Trims[ext.l8TrimCount++] = MakeL8(1, 2200, 2048, 2048, 2048, 2048, 4095);  // 100n: max ms_weight 4095
			ext.l8Trims[ext.l8TrimCount++] = MakeL8(27, 2100, 2048, 2048, 2048, 2048, 2048); // 600n: neutral 2048

			const auto selMid = DvTrimSelection::Select(dm, 300.0, DvFidelity::GamutClass::DciP3, &ext, DvFidLegacy::On());
			Assert::IsTrue(selMid.msWeight > 2048 && selMid.msWeight < 4095, L"ms_weight interpolates smoothly between 100n and 600n");
			const auto selFade = DvTrimSelection::Select(dm, 1500.0, DvFidelity::GamutClass::DciP3, &ext, DvFidLegacy::On());
			Assert::IsTrue(selFade.msWeight > 0 && selFade.msWeight < 2048, L"ms_weight fades smoothly toward 0 above highest trim");

			FallbackRegistry reg;
			DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());
			pl_color_map_params cmp = pl_color_map_default_params;
			cmp.contrast_recovery = 0.30f;
			pl_frame dvImg{};
			dvImg.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			dvImg.color = pl_color_space_hdr10;
			pl_frame target{};
			target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
			target.color.transfer = PL_COLOR_TRC_PQ;
			target.color.hdr.max_luma = 100.0f;

			DvFidLegacy::Frame(stage, dvImg, &dm, &ext, true, true, 1, nullptr);
			CustomHookChain::TemplateValues tmpl;
			bool trimsWanted = false;
			DvHostStage::ParameterList trimsParams;
			VideoState vstate;
			const std::string dolbyMode = "dolby_style", libplaceboMode = "libplacebo", curve = "spline", folder;
			stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, dvImg, target,
				&dm, 2.4, vstate, nullptr, 1, true, &noisyStream, &ext }, cmp, tmpl, trimsWanted, trimsParams);
			// WAIVER-DVFID-H5: before: clean UHD view -> 0.30 x 4095/2048. After: a noisy view (P14 needs recovery) and the
			// trim's ms_weight (interpolated above 2048) capped at 1.0x -> the configured 0.30.
			Assert::AreEqual(0.30f, cmp.contrast_recovery, 1e-5f,
				L"DvHostStage: ms_weight never raises the P14 contrast_recovery under dolby_style");

			// HDR10 non-DV frame restores exact configured 0.30f:
			pl_frame hdr10Img = dvImg;
			hdr10Img.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
			DvFidLegacy::Frame(stage, hdr10Img, nullptr, nullptr, false, true, 2, nullptr);
			stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, hdr10Img, target,
				nullptr, 2.4, vstate, nullptr, 2, true, &cleanUhd, nullptr }, cmp, tmpl, trimsWanted, trimsParams);
			Assert::AreEqual(0.30f, cmp.contrast_recovery, 0.0f, L"HDR10 frame leaves configured contrast_recovery untouched");

			// Default dv_tone_mapping = "libplacebo" leaves contrast_recovery untouched on DV too:
			DvFidLegacy::Frame(stage, dvImg, &dm, &ext, false, true, 3, nullptr);
			stage.PrepareToneAndTrims({ libplaceboMode, false, curve, folder, true, dvImg, target,
				&dm, 2.4, vstate, nullptr, 3, true, nullptr, &ext }, cmp, tmpl, trimsWanted, trimsParams);
			Assert::AreEqual(0.30f, cmp.contrast_recovery, 0.0f);
		}

		// Default-OFF & Original == Bill structural invariance proof:
		TEST_METHOD(Tier1DefaultOffAndOriginalPathwayInvariance)
		{
			using namespace DvFidelityTier1Support;
			// 1. Default dv_tone_mapping must remain "libplacebo":
			VpvRenderer::Fields defaults{};
			Assert::AreEqual(std::string("libplacebo"), defaults.dvToneMapping);
			(void)VpvRendererSettings::PostLoad(defaults, false);
			Assert::AreEqual(std::string("libplacebo"), defaults.dvToneMapping);

			// 2. Original pathway overrides force dv_display_mapping = "original", dv_tone_mapping = "libplacebo", dv_trims = false:
			VpvRenderer::Fields customized{};
			customized.dvToneMapping = "dolby_style";
			customized.dvTrims = true;
			customized.pipelineOriginalPathway = true;
			(void)VpvRendererSettings::PostLoad(customized, false);
			Assert::AreEqual(std::string("original"), customized.dvDisplayMapping);
			Assert::AreEqual(std::string("libplacebo"), customized.dvToneMapping);
			Assert::IsFalse(customized.dvTrims);
			const auto slotsPlan = OutputSegments::BuildPipelineSlotsPlan(customized);
			Assert::IsFalse(slotsPlan.next.Runs(PipelineSlots::Id::ColourDmCurve));
			Assert::IsFalse(slotsPlan.next.Runs(PipelineSlots::Id::ColourDmTrims));

			// 3. Running Original pathway arguments through DvHostStage mutates zero bytes of pl_frame or pl_color_map_params:
			VpvDolbyVisionMetadata dm{};
			dm.valid = true;
			dm.sourceMinPq = 62;
			dm.sourceMaxPq = Pq12(4000.0);
			dm.hasSceneMetadata = true;
			dm.sceneMinPq = Pq12(0.02);
			dm.sceneAvgPq = Pq12(150.0);
			dm.sceneMaxPq = Pq12(4000.0);
			dm.hasL9 = true;
			dm.l9SourcePrimaryIndex = 0;
			DvFidelity::FrameExtension ext{};
			ext.sceneRefreshFlag = true;
			ext.hasL3 = true;
			ext.l3MaxPqOffset = -300;
			ext.l8Trims[ext.l8TrimCount++] = MakeL8(27, 2400, 1900, 2200, 2048, 2500, 4095);

			pl_frame dvImg{};
			dvImg.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			dvImg.color = pl_color_space_hdr10;
			(void)DolbyVisionLuminancePolicy::ApplyWithSceneMin(dm, dvImg.color.hdr);
			const pl_frame untouchedImg = dvImg;

			pl_color_map_params cmp = pl_color_map_default_params;
			const pl_color_map_params untouchedCmp = cmp;

			pl_frame target{};
			target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
			target.color.transfer = PL_COLOR_TRC_PQ;
			target.color.hdr.max_luma = 600.0f;

			FallbackRegistry reg;
			DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());
			const bool dvVpMapping = stage.SyncContainer(true, "", customized.dvDisplayMapping);
			Assert::IsFalse(dvVpMapping, L"dv_display_mapping == original disables dvVpMapping");

			// Mirror CoreSegments.inl gating (!OriginalPathway() && dvVpMapping):
			DvFidLegacy::Frame(stage, dvImg, nullptr, nullptr, false, true, 1, nullptr);
			CustomHookChain::TemplateValues tmpl;
			bool trimsWanted = false;
			DvHostStage::ParameterList trimsParams;
			VideoState vstate;
			const std::string origTone = "libplacebo", curve = "spline", folder;
			stage.PrepareToneAndTrims({ origTone, false, curve, folder, false, dvImg, target,
				&dm, 2.4, vstate, nullptr, 1, false, nullptr, nullptr }, cmp, tmpl, trimsWanted, trimsParams);
			stage.FinishTrims(0);

			Assert::IsFalse(stage.HasAuthoritativeDvL1());
			Assert::IsFalse(stage.LastFrameSceneRefresh());
			Assert::IsFalse(trimsWanted);
			Assert::IsTrue(trimsParams.empty());
			Assert::IsTrue(reg.engaged.empty());
			Assert::AreEqual(0, std::memcmp(&untouchedImg.color.hdr, &dvImg.color.hdr, sizeof(pl_hdr_metadata)),
				L"Original pathway must leave pl_hdr_metadata byte-for-byte identical to Bill's ApplyWithSceneMin");
			Assert::IsTrue(cmp.tone_mapping_function == untouchedCmp.tone_mapping_function);
			Assert::IsTrue(cmp.metadata == untouchedCmp.metadata);
			Assert::AreEqual(untouchedCmp.lut_size, cmp.lut_size);
			Assert::AreEqual(untouchedCmp.contrast_recovery, cmp.contrast_recovery, 0.0f);
#if defined(VP_LIBPLACEBO_BETA)
			Assert::AreEqual(untouchedCmp.dynamic_target, cmp.dynamic_target);
			Assert::AreEqual(untouchedCmp.film_strength, cmp.film_strength, 0.0f);
#endif
		}
	};

	// =========================================================================
	// Headless WARP GPU Formal ITU-R BT.2124 DeltaE_ITP & Peak-Reset Suite
	// =========================================================================
	TEST_CLASS(DvFidelityTier1GpuTests)
	{
	private:
		struct TrimsShaderHook
		{
			CustomHookChain::Chain chain;
			const pl_hook* hook = nullptr;

			explicit TrimsShaderHook(TargetLutGpuFixture& fixture)
				: chain({
					[](const std::string& name, std::string& source, std::string& reason)
					{
						source = LoadBundledShader(name.c_str());
						reason = "bundled shader not found";
						return !source.empty();
					},
					[&fixture](const std::string& source) -> const pl_hook*
					{
						return pl_mpv_user_shader_parse(fixture.Gpu(), source.data(), source.size());
					},
					[](const pl_hook*& h) { pl_mpv_user_shader_destroy(&h); } })
			{
				ConfiguredShaderRule rule;
				rule.name = "dv_trims";
				rule.filename = "DV trims.glsl";
				chain.Configure({ rule });
				CustomHookChain::TemplateValues tv;
				tv.outputWidth = tv.outputHeight = 64;
				chain.Ensure(tv);
				std::vector<const pl_hook*> hooks;
				chain.Collect(false, hooks);
				Assert::AreEqual<size_t>(1, hooks.size(), L"failed to compile bundled DV trims.glsl");
				hook = hooks[0];
			}
		};

		// Calibrates the exact inverse of libplacebo's PL_COLOR_SYSTEM_DOLBYVISION decode + linear stage on `dovi`
		// so arbitrary linear BT.2020 nits stimuli encode losslessly into DV opponent texels.
		struct DoviStimulusEncoder
		{
			pl_dovi_metadata dovi{};
			double rgb2020ToDoviLin[3][3] = {};
			double pqLmsToInput[3][3] = {};
			double decodeOffset[3] = {};

			std::array<float, 3> EncodePqLms(const double lmsPq[3]) const
			{
				const double shifted[3] = {
					lmsPq[0] - decodeOffset[0],
					lmsPq[1] - decodeOffset[1],
					lmsPq[2] - decodeOffset[2],
				};
				double tex[3] = {};
				DvMath::Mul(pqLmsToInput, shifted, tex);
				return { {
					static_cast<float>(tex[0]),
					static_cast<float>(tex[1]),
					static_cast<float>(tex[2]),
				} };
			}

			DoviStimulusEncoder(TargetLutGpuFixture& fixture, const DvLoopback::DmFields&)
			{
				// Construct clean-room ITU-R BT.2100 ICtCp opponent dovi metadata with +0.5 chroma offset
				// (matching LibplaceboVideoRenderer.cpp's HDMI DM convention) and identity dovi.linear (0% crosstalk HPE LMS).
				double ictcpToLms[3][3] = {};
				Assert::IsTrue(DvMath::Invert(DvMath::kLmsToIctcp, ictcpToLms));
				dovi.nonlinear_offset[0] = 0.0f;
				dovi.nonlinear_offset[1] = 0.5f;
				dovi.nonlinear_offset[2] = 0.5f;
				dovi.linear = pl_matrix3x3_identity;
				for (int r = 0; r < 3; ++r)
					for (int c = 0; c < 3; ++c)
						dovi.nonlinear.m[r][c] = static_cast<float>(ictcpToLms[r][c]);

				pl_color_repr reprCopy{};
				reprCopy.sys = PL_COLOR_SYSTEM_DOLBYVISION;
				reprCopy.levels = PL_COLOR_LEVELS_FULL;
				reprCopy.dovi = &dovi;
				const pl_transform3x3 decodeTr = pl_color_repr_decode(&reprCopy, nullptr);
				double nonlin[3][3] = {};
				for (int r = 0; r < 3; ++r)
				{
					decodeOffset[r] = decodeTr.c[r];
					for (int c = 0; c < 3; ++c)
						nonlin[r][c] = decodeTr.mat.m[r][c];
				}
				Assert::IsTrue(DvMath::Invert(nonlin, pqLmsToInput));

				// Measure exact linear LMS -> linear BT.2020 RGB Jacobian of libplacebo's dovi decoder via 4 strictly
				// in-gamut neutral-biased cone vectors in direct FP32 (disable_fbos = true, 100 nits + 20 nits step).
				const double baseNits = 100.0, stepNits = 20.0;
				std::vector<std::array<float, 3>> probeTexels(4);
				{
					const double p0 = DvMath::PqFromNits(baseNits);
					const double lmsPq0[3] = { p0, p0, p0 };
					probeTexels[0] = EncodePqLms(lmsPq0);
					for (int axis = 0; axis < 3; ++axis)
					{
						double lmsPq[3] = { p0, p0, p0 };
						lmsPq[axis] = DvMath::PqFromNits(baseNits + stepNits);
						probeTexels[static_cast<size_t>(axis + 1)] = EncodePqLms(lmsPq);
					}
				}

				pl_frame src{};
				src.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
				src.repr.levels = PL_COLOR_LEVELS_FULL;
				src.repr.dovi = &dovi;
				src.color.primaries = PL_COLOR_PRIM_BT_2020;
				src.color.transfer = PL_COLOR_TRC_PQ;
				src.color.hdr.min_luma = PL_COLOR_HDR_BLACK;
				src.color.hdr.max_luma = 10000.0f;

				pl_frame dst{};
				dst.repr.sys = PL_COLOR_SYSTEM_RGB;
				dst.repr.levels = PL_COLOR_LEVELS_FULL;
				dst.color.primaries = PL_COLOR_PRIM_BT_2020;
				dst.color.transfer = PL_COLOR_TRC_PQ;
				dst.color.hdr.min_luma = PL_COLOR_HDR_BLACK;
				dst.color.hdr.max_luma = 10000.0f;

				pl_render_params rp = pl_render_fast_params;
				pl_color_map_params cmp = pl_color_map_default_params;
				cmp.tone_mapping_function = &pl_tone_map_clip;
				cmp.gamut_mapping = &pl_gamut_map_clip;
#if defined(VP_LIBPLACEBO_BETA)
				cmp.dynamic_target = false;
				cmp.film_strength = 0.0f;
				cmp.mastering_clip = 0.0f;
#endif
				rp.color_map_params = &cmp;
				rp.peak_detect_params = nullptr;
				rp.dither_params = nullptr;
				rp.disable_fbos = true;

				double nits0[3] = {};
				const auto got0 = RenderGrid(fixture, src, dst, rp, { probeTexels[0], probeTexels[0], probeTexels[0], probeTexels[0] }, 2, 2);
				for (int row = 0; row < 3; ++row)
					nits0[row] = DvMath::NitsFromPq(got0[0][static_cast<size_t>(row)]);

				double doviLinToRgb2020[3][3] = {};
				for (int col = 0; col < 3; ++col)
				{
					const auto& pt = probeTexels[static_cast<size_t>(col + 1)];
					const auto gotAxis = RenderGrid(fixture, src, dst, rp, { pt, pt, pt, pt }, 2, 2);
					for (int row = 0; row < 3; ++row)
					{
						const double nitsAxis = DvMath::NitsFromPq(gotAxis[0][static_cast<size_t>(row)]);
						doviLinToRgb2020[row][col] = (nitsAxis - nits0[row]) / stepNits;
					}
				}
				Assert::IsTrue(DvMath::Invert(doviLinToRgb2020, rgb2020ToDoviLin));
			}

			std::array<float, 3> EncodeBt2020Nits(const double bt2020Nits[3]) const
			{
				double lmsNits[3] = {};
				DvMath::Mul(rgb2020ToDoviLin, bt2020Nits, lmsNits);
				const double lmsPq[3] = {
					DvMath::PqFromNits(lmsNits[0] > 0.0 ? lmsNits[0] : 0.0),
					DvMath::PqFromNits(lmsNits[1] > 0.0 ? lmsNits[1] : 0.0),
					DvMath::PqFromNits(lmsNits[2] > 0.0 ? lmsNits[2] : 0.0),
				};
				return EncodePqLms(lmsPq);
			}
		};

		static std::vector<std::array<float, 3>> RenderGrid(
			TargetLutGpuFixture& fixture,
			const pl_frame& srcTemplate,
			const pl_frame& dstTemplate,
			const pl_render_params& renderParams,
			const std::vector<std::array<float, 3>>& texels,
			int width,
			int height)
		{
			Assert::AreEqual(static_cast<size_t>(width * height), texels.size());
			std::vector<float> rgba(texels.size() * 4, 1.0f);
			for (size_t i = 0; i < texels.size(); ++i)
			{
				rgba[i * 4 + 0] = texels[i][0];
				rgba[i * 4 + 1] = texels[i][1];
				rgba[i * 4 + 2] = texels[i][2];
				rgba[i * 4 + 3] = 1.0f;
			}
			pl_gpu gpu = fixture.Gpu();
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt, L"RGBA32F format unavailable");

			pl_tex_params sp{};
			sp.w = width;
			sp.h = height;
			sp.format = fmt;
			sp.sampleable = true;
			sp.initial_data = rgba.data();
			pl_tex srcTex = pl_tex_create(gpu, &sp);
			Assert::IsNotNull(srcTex);

			pl_tex_params dp{};
			dp.w = width;
			dp.h = height;
			dp.format = fmt;
			dp.renderable = true;
			dp.host_readable = true;
			pl_tex dstTex = pl_tex_create(gpu, &dp);
			Assert::IsNotNull(dstTex);

			pl_frame src = srcTemplate;
			src.num_planes = 1;
			src.planes[0].texture = srcTex;
			src.planes[0].components = 4;
			for (int c = 0; c < 4; ++c) src.planes[0].component_mapping[c] = c;

			pl_frame dst = dstTemplate;
			dst.num_planes = 1;
			dst.planes[0].texture = dstTex;
			dst.planes[0].components = 4;
			for (int c = 0; c < 4; ++c) dst.planes[0].component_mapping[c] = c;

			Assert::IsTrue(pl_render_image(fixture.Renderer(), &src, &dst, &renderParams), L"pl_render_image failed");
			pl_gpu_finish(gpu);

			std::vector<float> outRgba(rgba.size(), 0.0f);
			pl_tex_transfer_params dl{};
			dl.tex = dstTex;
			dl.ptr = outRgba.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl));

			pl_tex_destroy(gpu, &dstTex);
			pl_tex_destroy(gpu, &srcTex);

			std::vector<std::array<float, 3>> out(texels.size());
			for (size_t i = 0; i < texels.size(); ++i)
				out[i] = { { outRgba[i * 4 + 0], outRgba[i * 4 + 1], outRgba[i * 4 + 2] } };
			return out;
		}

	public:
		// SW-COLOUR S05 N7 (comments only; no bar changed): where the negative-control multipliers come from.
		// - Unit: kOneJndDeltaEItp = 1 (ITU-R BT.2124: Delta E_ITP = 720 sqrt(dI^2 + dT^2 + dP^2), 1 ~ one JND). Every
		//   post-T1 leg passes below 1 JND, so a negative control (the pre-T1 mutant of the fix) DISCRIMINATES as soon
		//   as it exceeds 1 JND; a multiplier above 1 is a magnitude claim and is derived per leg below from the
		//   scenario's anchors (for greys I ~ PQ(Y), so dE ~ 720 dI). Where no geometric derivation or owner
		//   specification exists the leg says so (flagged to the integrator, not silently kept).
		// - Lanes: the VideoProcessor-Test project builds only with VPTestLibplacebo = beta (VP_LIBPLACEBO_BETA is always
		//   defined; ValidateVpTestLibplacebo errors otherwise), so every "#else ... standard" leg below is not compiled
		//   in any current lane (dead until a standard-libplacebo test build returns).
		BEGIN_TEST_METHOD_ATTRIBUTE(FormalDeltaEItpGpuSuiteMeasuresPreVsPostTier1AcrossScenarios)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FormalDeltaEItpGpuSuiteMeasuresPreVsPostTier1AcrossScenarios)
		{
			using namespace DvFidelityTier1Support;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"TargetLutGpuFixture::Create failed");
			TrimsShaderHook trimsShader(fixture);

			const DvLoopback::DmFields dmWire = DvLoopback::DmFields::Ipt();
			DoviStimulusEncoder encoder(fixture, dmWire);
			const DvFidelity::RawPrimaries p3Prim = PrimariesP3D65();
			const DvFidelity::RawPrimaries bt2020Prim = PrimariesBt2020();

			auto pqPixelToNits = [](const std::array<float, 3>& pqRgb, double outNits[3])
			{
				for (int c = 0; c < 3; ++c)
					outNits[c] = DvMath::NitsFromPq(pqRgb[static_cast<size_t>(c)]);
			};

			// Sanity-verify our DV opponent stimulus encoder round-trips a 120-nit P3 patch to < 0.05 DeltaE_ITP:
			{
				const double p3TestNits[3] = { 90.0, 45.0, 20.0 };
				double bt2020In[3] = {};
				LinearRgbNitsToBt2020Nits(p3TestNits, p3Prim, bt2020In);
				const auto texel = encoder.EncodeBt2020Nits(bt2020In);
				pl_frame src{}, dst{};
				src.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
				src.repr.levels = PL_COLOR_LEVELS_FULL;
				src.repr.dovi = &encoder.dovi;
				src.color.primaries = PL_COLOR_PRIM_BT_2020;
				src.color.transfer = PL_COLOR_TRC_PQ;
				src.color.hdr.min_luma = PL_COLOR_HDR_BLACK;
				src.color.hdr.max_luma = 1000.0f;

				dst.repr.sys = PL_COLOR_SYSTEM_RGB;
				dst.repr.levels = PL_COLOR_LEVELS_FULL;
				dst.color.primaries = PL_COLOR_PRIM_BT_2020;
				dst.color.transfer = PL_COLOR_TRC_PQ;
				dst.color.hdr.min_luma = PL_COLOR_HDR_BLACK;
				dst.color.hdr.max_luma = 1000.0f;

				pl_render_params rp = pl_render_fast_params;
				pl_color_map_params cmp = pl_color_map_default_params;
				cmp.tone_mapping_function = &pl_tone_map_clip;
				cmp.gamut_mapping = &pl_gamut_map_clip;
#if defined(VP_LIBPLACEBO_BETA)
				cmp.dynamic_target = false;
				cmp.film_strength = 0.0f;
				cmp.mastering_clip = 0.0f;
#endif
				rp.color_map_params = &cmp;
				rp.peak_detect_params = nullptr;
				rp.dither_params = nullptr;
				rp.disable_fbos = true;
				const auto got = RenderGrid(fixture, src, dst, rp, { texel, texel, texel, texel }, 2, 2);
				double outBt2020[3] = {};
				pqPixelToNits(got[0], outBt2020);
				const double rtDe = DeltaEItpBt2020(bt2020In, outBt2020);
				wchar_t rtMsg[320];
				swprintf_s(rtMsg, L"DV encoder round-trip dE=%.4f (tex=[%.4f,%.4f,%.4f] in=[%.2f,%.2f,%.2f] out=[%.2f,%.2f,%.2f] tr.c=[%.3f,%.3f,%.3f])",
					rtDe, texel[0], texel[1], texel[2], bt2020In[0], bt2020In[1], bt2020In[2],
					outBt2020[0], outBt2020[1], outBt2020[2],
					encoder.decodeOffset[0], encoder.decodeOffset[1], encoder.decodeOffset[2]);
				Assert::IsTrue(rtDe < kOneJndDeltaEItp, rtMsg);
			}

			// -----------------------------------------------------------------
			// Scenario A (T1.1): Bright (4000-nit) -> Dark (150-nit) scene cut on a 150-nit P3 PQ target
			// -----------------------------------------------------------------
			double cutPreMaxDe = 0.0, cutPostMaxDe = 0.0, cutPreMeanDe = 0.0, cutPostMeanDe = 0.0;
			{
				const double brightBt2020[3] = { 3800.0, 3800.0, 3800.0 };
				const auto brightTex = encoder.EncodeBt2020Nits(brightBt2020);
				const std::vector<std::array<float, 3>> brightGrid(64, brightTex);

				const double darkP3Patches[4][3] = {
					{  15.0,  15.0,  15.0 },
					{  60.0,  45.0,  35.0 },
					{ 110.0,  80.0,  30.0 },
					{ 135.0,  10.0,  10.0 },
				};
				std::vector<std::array<float, 3>> darkGrid(64);
				for (size_t i = 0; i < 64; ++i)
				{
					double b2020[3] = {};
					LinearRgbNitsToBt2020Nits(darkP3Patches[i % 4], p3Prim, b2020);
					darkGrid[i] = encoder.EncodeBt2020Nits(b2020);
				}

				VpvDolbyVisionMetadata dmBright{}, dmDark{};
				dmBright.valid = dmDark.valid = true;
				dmBright.sourceMinPq = dmDark.sourceMinPq = Pq12(0.005);
				dmBright.sourceMaxPq = dmDark.sourceMaxPq = Pq12(4000.0);
				dmBright.hasSceneMetadata = dmDark.hasSceneMetadata = true;
				dmBright.sceneMinPq = dmDark.sceneMinPq = Pq12(0.005);
				dmBright.sceneAvgPq = Pq12(300.0);
				dmBright.sceneMaxPq = Pq12(4000.0);
				dmDark.sceneAvgPq = Pq12(15.0);
				dmDark.sceneMaxPq = Pq12(150.0);
				dmBright.hasL9 = dmDark.hasL9 = true;
				dmBright.l9SourcePrimaryIndex = dmDark.l9SourcePrimaryIndex = 0;

				DvFidelity::FrameExtension extBright{}, extDark{};
				extBright.sceneRefreshFlag = false;
				extDark.sceneRefreshFlag = true; // dm[1] = 1 hard cut!

				pl_frame target{};
				target.repr.sys = PL_COLOR_SYSTEM_RGB;
				target.repr.levels = PL_COLOR_LEVELS_FULL;
				target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
				target.color.transfer = PL_COLOR_TRC_PQ;
				target.color.hdr.min_luma = 0.005f;
				target.color.hdr.max_luma = 150.0f;

				pl_peak_detect_params peakParams = pl_peak_detect_default_params;
				peakParams.smoothing_period = 20.0f;
				// Disable heuristic cut reset so we isolate authoritative dm[1] scene_refresh_flag + peak_detect bypass:
				peakParams.scene_threshold_low = 0.0f;
				peakParams.scene_threshold_high = 0.0f;
				peakParams.allow_delayed = false;

				// Pre-T1 baseline run: 10 frames of 4000-nit shot, then frame 0 of 150-nit dark cut WITHOUT Tier 1:
				pl_renderer_flush_cache(fixture.Renderer());
				for (int f = 0; f < 10; ++f)
				{
					pl_frame src{};
					src.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
					src.repr.levels = PL_COLOR_LEVELS_FULL;
					src.repr.dovi = &encoder.dovi;
					src.color.primaries = PL_COLOR_PRIM_BT_2020;
					src.color.transfer = PL_COLOR_TRC_PQ;
					(void)DolbyVisionLuminancePolicy::ApplyWithSceneMin(dmBright, src.color.hdr);

					pl_color_map_params cmp = pl_color_map_default_params;
					cmp.tone_mapping_function = &DvDolbyStyle::Function();
					pl_render_params rp = pl_render_fast_params;
					rp.color_map_params = &cmp;
					rp.peak_detect_params = &peakParams;
					rp.dither_params = nullptr;
					(void)RenderGrid(fixture, src, target, rp, brightGrid, 8, 8);
				}
				pl_hdr_metadata detectedBeforeCut{};
				const bool hadPeakState = fixture.DetectedHdrMetadata(detectedBeforeCut);

				std::vector<std::array<float, 3>> preCutOut;
				{
					pl_frame src{};
					src.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
					src.repr.levels = PL_COLOR_LEVELS_FULL;
					src.repr.dovi = &encoder.dovi;
					src.color.primaries = PL_COLOR_PRIM_BT_2020;
					src.color.transfer = PL_COLOR_TRC_PQ;
					(void)DolbyVisionLuminancePolicy::ApplyWithSceneMin(dmDark, src.color.hdr);

					pl_color_map_params cmp = pl_color_map_default_params;
					cmp.tone_mapping_function = &DvDolbyStyle::Function();
					pl_render_params rp = pl_render_fast_params;
					rp.color_map_params = &cmp;
					rp.peak_detect_params = &peakParams;
					rp.dither_params = nullptr;
					preCutOut = RenderGrid(fixture, src, target, rp, darkGrid, 8, 8);
				}

				// Post-T1 run on warmed renderer state (including missing-L1 warmup on standard libplacebo so tone_map_state is populated):
				pl_renderer_flush_cache(fixture.Renderer());
				for (int f = 0; f < 10; ++f)
				{
					pl_frame src{};
					src.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
					src.repr.levels = PL_COLOR_LEVELS_FULL;
					src.repr.dovi = &encoder.dovi;
					src.color.primaries = PL_COLOR_PRIM_BT_2020;
					src.color.transfer = PL_COLOR_TRC_PQ;
					(void)DolbyVisionLuminancePolicy::ApplyWithSceneMin(dmBright, src.color.hdr);
#if !defined(VP_LIBPLACEBO_BETA)
					src.color.hdr.max_pq_y = 0.0f;
					src.color.hdr.avg_pq_y = 0.0f;
#endif
					pl_color_map_params cmp = pl_color_map_default_params;
					cmp.tone_mapping_function = &DvDolbyStyle::Function();
					pl_render_params rp = pl_render_fast_params;
					rp.color_map_params = &cmp;
					rp.peak_detect_params = &peakParams;
					rp.dither_params = nullptr;
					(void)RenderGrid(fixture, src, target, rp, brightGrid, 8, 8);
				}
				pl_hdr_metadata warmedBeforeFlush{};
				Assert::IsTrue(fixture.DetectedHdrMetadata(warmedBeforeFlush),
					L"renderer must hold active 4000-nit peak_detect state prior to sceneRefreshFlag flush");

				FallbackRegistry reg;
				DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());
				pl_frame srcPost{};
				srcPost.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
				srcPost.repr.levels = PL_COLOR_LEVELS_FULL;
				srcPost.repr.dovi = &encoder.dovi;
				srcPost.color.primaries = PL_COLOR_PRIM_BT_2020;
				srcPost.color.transfer = PL_COLOR_TRC_PQ;
				(void)DolbyVisionLuminancePolicy::ApplyWithSceneMin(dmDark, srcPost.color.hdr);

				// M2: scene_refresh_flag flushes libplacebo's peak-detection cache while peak_detect is active
				// (dv_l1_authority off). Verify the flush with sceneRefreshReset alone first, then apply AllSwitchesOn()
				// for the post-T1 authoritative L1 + L9 + L3 render below.
				{
					DvHostStage flushStage(NoShaderLoader(), reg.Engage(), reg.Release());
					DvFidelity::Switches swReset;
					swReset.sceneRefreshReset = true;
					DvHostFidelity::FrameInputs flushIn;
					flushIn.dm = &dmDark;
					flushIn.ext = &extDark;
					flushIn.switches = swReset;
					flushIn.dolbyStyleWanted = true;
					flushIn.isFreshFrame = true;
					flushIn.sourceSequence = 11;
					flushIn.processingRenderer = fixture.Renderer();
					flushStage.PrepareDvFidelityFrame(srcPost, flushIn);
					Assert::IsFalse(flushStage.HasAuthoritativeDvL1(),
						L"M2: sceneRefreshReset alone keeps peak_detect active so cache flush executes");
					Assert::IsTrue(flushStage.LastFrameSceneRefresh(),
						L"M2: sceneRefreshFlag == 1 must latch LastFrameSceneRefresh");
					pl_hdr_metadata afterFlush{};
					Assert::IsFalse(fixture.DetectedHdrMetadata(afterFlush),
						L"sceneRefreshFlag == 1 must flush stale 4000-nit detected peak immediately on frame 0");
				}

				DvFidLegacy::Frame(stage, srcPost, &dmDark, &extDark, true, true, 11, fixture.Renderer());

				pl_color_map_params cmpPost = pl_color_map_default_params;
				CustomHookChain::TemplateValues tv;
				bool trimsWanted = false;
				DvHostStage::ParameterList trimsParams;
				VideoState vstate;
				const std::string dolbyMode = "dolby_style", curve = "spline", folder;
				stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, srcPost, target,
					&dmDark, 2.4, vstate, nullptr, 11, false, nullptr, &extDark }, cmpPost, tv, trimsWanted, trimsParams);

				pl_render_params rpPost = pl_render_fast_params;
				rpPost.color_map_params = &cmpPost;
				rpPost.peak_detect_params = stage.HasAuthoritativeDvL1() ? nullptr : &peakParams;
				rpPost.dither_params = nullptr;
				const auto postCutOut = RenderGrid(fixture, srcPost, target, rpPost, darkGrid, 8, 8);

				for (int p = 0; p < 4; ++p)
				{
					double preNits[3] = {}, postNits[3] = {};
					pqPixelToNits(preCutOut[static_cast<size_t>(p)], preNits);
					pqPixelToNits(postCutOut[static_cast<size_t>(p)], postNits);
					const double dePre = DeltaEItpInPrimaries(preNits, darkP3Patches[p], p3Prim);
					const double dePost = DeltaEItpInPrimaries(postNits, darkP3Patches[p], p3Prim);
					cutPreMaxDe = (std::max)(cutPreMaxDe, dePre);
					cutPostMaxDe = (std::max)(cutPostMaxDe, dePost);
					cutPreMeanDe += dePre * 0.25;
					cutPostMeanDe += dePost * 0.25;
				}
				// S05 N7 derivation (cut, beta): the mutant keeps the stale 4000-nit detected peak, so the 150-nit scene is
				// mapped as if it peaked at 4000 nits onto the 150-nit target. Geometric estimate: compressing [0, PQ(4000) =
				// 0.903] onto [0, PQ(150) = 0.555] maps the 135-nit patch (PQ 0.530) to ~0.326 (~15 nits): dI ~ 0.20,
				// ~145 JND, while the fix renders it ~identity (< 1 JND). 50 JND (dI > 0.069: the patch rendered below
				// ~60 nits) is ~1/3 of that estimate, leaving room for the rational curve's shape above a linear
				// compression.
				// The standard (#else) leg (3 JND) is dead in the current test build (see the test's header comment).
#if defined(VP_LIBPLACEBO_BETA)
				Assert::IsTrue(hadPeakState,
					L"libplacebo-beta runs peak_detect on DV frames when HDR10+ scene_max is unpopulated");
				Assert::IsTrue(cutPreMaxDe > 50.0 * kOneJndDeltaEItp,
					L"negative control (beta): pre-T1 stale peak_detect + film_strength + missing L9 diverges by >50 JND on frame 0");
#else
				(void)hadPeakState;
				Assert::IsTrue(cutPreMaxDe > 3.0 * kOneJndDeltaEItp,
					L"negative control (standard): pre-T1 cut frame without Tier 1 L9 gamut authority diverges by >3 JND on frame 0");
#endif
				Assert::IsTrue(cutPostMaxDe < kOneJndDeltaEItp,
					L"post-T1 renders 150-nit shot on 150-nit P3 target within <1 JND (<1.0 DeltaE_ITP) on frame 0");
			}

			// -----------------------------------------------------------------
			// Scenario B (T1.2): Saturated P3-in-BT.2020 primary & secondary ramp -> P3-D65 1000-nit target
			// -----------------------------------------------------------------
			double l9PreMaxDe = 0.0, l9PostMaxDe = 0.0, l9PreMeanDe = 0.0, l9PostMeanDe = 0.0;
			{
				const double p3Stimuli[][3] = {
					{ 450.0,  25.0,  25.0 }, // 90% saturated P3 Red
					{  25.0, 450.0,  25.0 }, // 90% saturated P3 Green
					{  25.0,  25.0, 450.0 }, // 90% saturated P3 Blue
					{ 400.0, 350.0,  20.0 }, // Saturated P3 Yellow
					{  20.0, 380.0, 380.0 }, // Saturated P3 Cyan
					{ 380.0,  20.0, 360.0 }, // Saturated P3 Magenta
					{ 220.0,  35.0,  35.0 }, // 75% P3 Red
					{  35.0, 220.0,  35.0 }, // 75% P3 Green
				};
				constexpr size_t kN = sizeof(p3Stimuli) / sizeof(p3Stimuli[0]);
				std::vector<std::array<float, 3>> texels(kN * 2);
				for (size_t i = 0; i < kN; ++i)
				{
					double b2020[3] = {};
					LinearRgbNitsToBt2020Nits(p3Stimuli[i], p3Prim, b2020);
					texels[i] = texels[i + kN] = encoder.EncodeBt2020Nits(b2020);
				}

				VpvDolbyVisionMetadata dmL9{};
				dmL9.valid = true;
				dmL9.sourceMinPq = Pq12(0.005);
				dmL9.sourceMaxPq = Pq12(1000.0);
				dmL9.hasSceneMetadata = true;
				dmL9.sceneMinPq = Pq12(0.005);
				dmL9.sceneAvgPq = Pq12(100.0);
				dmL9.sceneMaxPq = Pq12(1000.0);
				dmL9.hasL9 = true;
				dmL9.l9SourcePrimaryIndex = 0; // P3-D65 mastering gamut!

				pl_frame target{};
				target.repr.sys = PL_COLOR_SYSTEM_RGB;
				target.repr.levels = PL_COLOR_LEVELS_FULL;
				target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
				target.color.transfer = PL_COLOR_TRC_PQ;
				target.color.hdr.min_luma = 0.005f;
				target.color.hdr.max_luma = 1000.0f;

				pl_color_map_params cmp = pl_color_map_default_params;
				cmp.tone_mapping_function = &DvDolbyStyle::Function();
				cmp.gamut_mapping = &pl_gamut_map_perceptual;
#if defined(VP_LIBPLACEBO_BETA)
				cmp.dynamic_target = false;
				cmp.film_strength = 0.0f;
#endif
				pl_render_params rp = pl_render_fast_params;
				rp.color_map_params = &cmp;
				rp.peak_detect_params = nullptr;
				rp.dither_params = nullptr;
				rp.disable_fbos = true;

				// Pre-T1 (hdr.prim stays {0} -> libplacebo assumes BT.2020 mastering space and compresses P3!):
				pl_frame srcPre{};
				srcPre.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
				srcPre.repr.levels = PL_COLOR_LEVELS_FULL;
				srcPre.repr.dovi = &encoder.dovi;
				srcPre.color.primaries = PL_COLOR_PRIM_BT_2020;
				srcPre.color.transfer = PL_COLOR_TRC_PQ;
				(void)DolbyVisionLuminancePolicy::ApplyWithSceneMin(dmL9, srcPre.color.hdr);
				const auto outPre = RenderGrid(fixture, srcPre, target, rp, texels, static_cast<int>(kN), 2);

				// Post-T1 (PrepareDvFidelityFrame populates hdr.prim = P3-D65 from L9):
				pl_frame srcPost = srcPre;
				DvHostFidelity::FrameState st{};
				DvFidLegacy::Host(st, srcPost, &dmL9, nullptr, true, true, 1, nullptr);
				const auto outPost = RenderGrid(fixture, srcPost, target, rp, texels, static_cast<int>(kN), 2);

				for (size_t i = 0; i < kN; ++i)
				{
					double preNits[3] = {}, postNits[3] = {};
					pqPixelToNits(outPre[i], preNits);
					pqPixelToNits(outPost[i], postNits);
					const double dePre = DeltaEItpInPrimaries(preNits, p3Stimuli[i], p3Prim);
					const double dePost = DeltaEItpInPrimaries(postNits, p3Stimuli[i], p3Prim);
					l9PreMaxDe = (std::max)(l9PreMaxDe, dePre);
					l9PostMaxDe = (std::max)(l9PostMaxDe, dePost);
					l9PreMeanDe += dePre / static_cast<double>(kN);
					l9PostMeanDe += dePost / static_cast<double>(kN);
				}
				// S05 N7 (L9): not derived; owner/spec citation pending. The mutant's error is libplacebo's perceptual soft-knee compression
				// of in-gamut P3 colours when the mastering gamut is taken as BT.2020; its constants (deadzone / strength)
				// are not modelled in this test and no owner specification names a size. Discrimination needs > 1 JND;
				// the 3x factor is an unsupported magnitude claim, flagged to the integrator (keep, lower to the derived
				// 1 JND, or model the knee).
				Assert::IsTrue(l9PreMaxDe > 3.0 * kOneJndDeltaEItp,
					L"negative control: dropping L9 P3 mastering gamut causes >3.0 JND soft-knee desaturation on P3 display");
				Assert::IsTrue(l9PostMaxDe < kOneJndDeltaEItp,
					L"post-T1 L9 -> hdr.prim preserves in-gamut P3 colours within <1.0 JND DeltaE_ITP");
			}

			// -----------------------------------------------------------------
			// Scenario C (T1.3): 600 / 1000 / 2000-nit P3 vs BT.2020 dual-target L8 on GPU DV trims.glsl
			// -----------------------------------------------------------------
			double l8PreL2MaxDe = 0.0, l8NaiveAvgMaxDe = 0.0, l8PostMaxDe = 0.0;
			{
				VpvDolbyVisionMetadata dmDual{};
				dmDual.valid = true;
				dmDual.sourceMinPq = Pq12(0.005);
				dmDual.sourceMaxPq = Pq12(4000.0);
				dmDual.hasSceneMetadata = true;
				dmDual.sceneMinPq = Pq12(0.005);
				dmDual.sceneAvgPq = Pq12(120.0);
				dmDual.sceneMaxPq = Pq12(4000.0);
				dmDual.hasL9 = true;
				dmDual.l9SourcePrimaryIndex = 2; // BT.2020

				// Legacy L2 trims (coarse luma-only fallback):
				dmDual.trims[dmDual.trimCount++] = MakeL2(Pq12(100.0), 2048 - 200);
				dmDual.trims[dmDual.trimCount++] = MakeL2(Pq12(600.0), 2048 - 250);
				dmDual.trims[dmDual.trimCount++] = MakeL2(Pq12(1000.0), 2048 - 250);
				dmDual.trims[dmDual.trimCount++] = MakeL2(Pq12(2000.0), 2048 - 200);

				// Modern CMv4.0 L8 trims for 100n + paired P3 / BT.2020 at 600, 1000, 2000 nits:
				DvFidelity::FrameExtension extDual{};
				extDual.l8Trims[extDual.l8TrimCount++] = MakeL8(1, 2048 + 100);
				const uint8_t p3Ids[3] = { 27, 48, 37 };
				const uint8_t bt2020Ids[3] = { 28, 49, 38 };
				for (int tier = 0; tier < 3; ++tier)
				{
					Trim tP3 = MakeL8(p3Ids[tier], 2048 + 260, 2048 + 40, 2048 - 120, 2048, 2048 + 500, 2048);
					tP3.hasMidContrastAndClip = true;
					tP3.midContrast = 2048 + 420;
					tP3.clipTrim = 2048;
					tP3.hasSaturationVector = true;
					for (int k = 0; k < 6; ++k) tP3.saturationVector[k] = 180;

					Trim t2020 = MakeL8(bt2020Ids[tier], 2048 - 140, 2048 - 30, 2048 + 100, 2048, 2048 - 420, 2048);
					t2020.hasMidContrastAndClip = true;
					t2020.midContrast = 2048 - 360;
					t2020.clipTrim = 2048;
					t2020.hasSaturationVector = true;
					for (int k = 0; k < 6; ++k) t2020.saturationVector[k] = 84;

					extDual.l8Trims[extDual.l8TrimCount++] = tP3;
					extDual.l8Trims[extDual.l8TrimCount++] = t2020;
				}
				// Also populate first 4 L8 trims into dmDual.trims[4..7] to simulate pre-T1 DM state:
				for (int i = 0; i < 4; ++i)
					dmDual.trims[dmDual.trimCount++] = extDual.l8Trims[i];

				const double peaks[3] = { 600.0, 1000.0, 2000.0 };
				for (int tier = 0; tier < 3; ++tier)
				{
					for (int is2020 = 0; is2020 < 2; ++is2020)
					{
						const double peak = peaks[tier];
						const enum pl_color_primaries plPrim = is2020 ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_DISPLAY_P3;
						const DvFidelity::RawPrimaries& rawPrim = is2020 ? bt2020Prim : p3Prim;
						const auto gamutClass = is2020 ? DvFidelity::GamutClass::Bt2020 : DvFidelity::GamutClass::DciP3;

						const double patchNits[3] = { peak * 0.45, peak * 0.22, peak * 0.10 };
						const std::array<float, 3> pqTex = { {
							static_cast<float>(DvMath::PqFromNits(patchNits[0])),
							static_cast<float>(DvMath::PqFromNits(patchNits[1])),
							static_cast<float>(DvMath::PqFromNits(patchNits[2])),
						} };

						auto renderWithParams = [&](const DvTrimSelection::ExtParams& p)
						{
							DvHostStage::ParameterList list;
							DvTrimSelection::AppendShaderParameters(p, list);
							const pl_raw_primaries* rpPrim = pl_raw_primaries_get(plPrim);
							const auto ictcpParams = DvDolbyStyle::ShaderParameters(true, rpPrim);
							list.insert(list.end(), ictcpParams.begin(), ictcpParams.end());
							double kr = 0.0, kg = 0.0, kb = 0.0;
							const double r[2] = { rawPrim.rx, rawPrim.ry }, g[2] = { rawPrim.gx, rawPrim.gy };
							const double b[2] = { rawPrim.bx, rawPrim.by }, w[2] = { rawPrim.wx, rawPrim.wy };
							DolbyVisionTrims::LuminanceWeights(r, g, b, w, kr, kg, kb);
							list.push_back({ "dv_signal_pq", 1.0 });
							list.push_back({ "dv_gamma", 2.4 });
							list.push_back({ "dv_trc_kind", 0.0 });
							list.push_back({ "dv_trc_param", 0.0 });
							list.push_back({ "dv_peak_nits", peak });
							list.push_back({ "dv_peak_pq", DvMath::PqFromNits(peak) });
							list.push_back({ "dv_near_black_nits", DvMath::NitsFromPq(DolbyVisionTrims::kNearBlackPq) });
							list.push_back({ "dv_kr", kr });
							list.push_back({ "dv_kb", kb });
							list.push_back({ "dv_hue_ictcp", 1.0 });
							for (const auto& kv : list)
								Assert::IsTrue(CustomHookChain::SetHookParameter(trimsShader.hook, kv.first, kv.second));

							pl_frame f{};
							f.repr.sys = PL_COLOR_SYSTEM_RGB;
							f.repr.levels = PL_COLOR_LEVELS_FULL;
							f.color.primaries = plPrim;
							f.color.transfer = PL_COLOR_TRC_PQ;
							f.color.hdr.min_luma = 0.005f;
							f.color.hdr.max_luma = static_cast<float>(peak);
							pl_render_params rp = pl_render_fast_params;
							rp.dither_params = nullptr;
							rp.peak_detect_params = nullptr;
							rp.hooks = &trimsShader.hook;
							rp.num_hooks = 1;
							const auto out = RenderGrid(fixture, f, f, rp, { pqTex, pqTex, pqTex, pqTex }, 2, 2);
							double outNits[3] = {};
							pqPixelToNits(out[0], outNits);
							return std::array<double, 3>{ { outNits[0], outNits[1], outNits[2] } };
						};

						// CPU reference of exact authored L8 target for this (peak, gamut):
						const Trim& authoredTrim = extDual.l8Trims[1 + tier * 2 + is2020];
						double cpuPx[3] = { pqTex[0], pqTex[1], pqTex[2] };
						DolbyVisionTrims::Signal sig{};
						sig.pq = true;
						sig.peakNits = peak;
						const double r[2] = { rawPrim.rx, rawPrim.ry }, g[2] = { rawPrim.gx, rawPrim.gy };
						const double b[2] = { rawPrim.bx, rawPrim.by }, w[2] = { rawPrim.wx, rawPrim.wy };
						DolbyVisionTrims::LuminanceWeights(r, g, b, w, sig.kr, sig.kg, sig.kb);
						const auto ictcpSig = DvDolbyStyle::MakeSignal(sig, r, g, b, w);
						DvDolbyStyle::ApplyPixelIctcp(cpuPx, DvTrimSelection::DecodeL8(authoredTrim), ictcpSig, nullptr, true);
						const double refNits[3] = {
							DvMath::NitsFromPq(cpuPx[0]), DvMath::NitsFromPq(cpuPx[1]), DvMath::NitsFromPq(cpuPx[2])
						};

						// Post-T1 selection rendered on GPU:
						const auto postSel = DvTrimSelection::Select(dmDual, peak, gamutClass, &extDual, DvFidLegacy::On());
						Assert::IsTrue(postSel.level == DvTrimSelection::Level::L8);
						const auto gpuPost = renderWithParams(postSel.params);

						// Pre-T1 L2 fallback (AUDIT-3-8-A §5 granted: remove all L8 from the "before" fixture so L2 is truly chosen):
						VpvDolbyVisionMetadata dmPreOnly1 = dmDual;
						dmPreOnly1.trimCount = 4; // 4 L2 trims only (no L8)
						const auto preL2Sel = DvTrimSelection::Select(dmPreOnly1, peak, gamutClass, nullptr, DvFidLegacy::On());
						Assert::IsTrue(preL2Sel.level == DvTrimSelection::Level::L2);
						const auto gpuPreL2 = renderWithParams(preL2Sel.params);

						// Naive equal-PQ averaging negative control (50/50 blend of P3 & BT.2020 L8 trims):
						const auto avgParams = DvTrimSelection::Lerp(
							DvTrimSelection::DecodeL8(extDual.l8Trims[1 + tier * 2]),
							DvTrimSelection::DecodeL8(extDual.l8Trims[1 + tier * 2 + 1]), 0.5);
						const auto gpuNaiveAvg = renderWithParams(avgParams);

						l8PostMaxDe = (std::max)(l8PostMaxDe, DeltaEItpInPrimaries(gpuPost.data(), refNits, rawPrim));
						l8PreL2MaxDe = (std::max)(l8PreL2MaxDe, DeltaEItpInPrimaries(gpuPreL2.data(), refNits, rawPrim));
						l8NaiveAvgMaxDe = (std::max)(l8NaiveAvgMaxDe, DeltaEItpInPrimaries(gpuNaiveAvg.data(), refNits, rawPrim));
					}
				}
				// S05 N7 derivation (L8): decoded trims (code / 4096 + 0.5, saturation vector 1 + (byte - 128) / 256).
				// - L2 fallback vs the authored P3 L8 reference: slope 0.939 vs 1.064 on t ~ 0.83 (the patch's Y ~ 0.27 x
				//   peak; PQ ratio at 600 nits) gives dv ~ 0.10, dI ~ 0.10 x PQ(peak) ~ 0.07, ~50 JND before the L8 mid
				//   contrast, power and chroma terms (L2 has no saturation: 1.0 vs 1.122 x 1.203 = 1.35 on the patch's
				//   chroma). 8 JND is ~1/6 of the luminance term alone.
				// - Naive 50/50 P3 / BT.2020 average vs the P3 reference: slope 1.015 vs 1.064 (dI ~ 0.028 x 0.83 ~ 0.023,
				//   ~17 JND at 600 nits, scaling with PQ(peak)) and chroma gain 1.026 vs 1.35 (-24%). 5 JND is <= 1/3 of
				//   the luminance term at the lowest tier.
				Assert::IsTrue(l8PreL2MaxDe > 8.0 * kOneJndDeltaEItp,
					L"negative control: pre-T1 fallback to L2 on 600-2000n targets diverges by >8.0 JND DeltaE_ITP");
				Assert::IsTrue(l8NaiveAvgMaxDe > 5.0 * kOneJndDeltaEItp,
					L"negative control: naive equal-PQ averaging of P3 & BT.2020 L8 targets diverges by >5.0 JND DeltaE_ITP");
				Assert::IsTrue(l8PostMaxDe < kOneJndDeltaEItp,
					L"post-T1 gamut-matched L8 GPU output matches reference ICtCp trim within <1.0 JND DeltaE_ITP");
			}

			// -----------------------------------------------------------------
			// Scenario D (T1.4 + T1.5): Fog-safe L3/min_pq GPU render + ms_weight clean-UHD detail recovery
			// -----------------------------------------------------------------
			double fogUnboundedDe = 0.0, l3BlindDe = 0.0, fogPostDe = 0.0, msWeightDetailDe = 0.0;
			{
				// D1: Foggy shot (L1 min = 0.50 nits, avg = 20 nits, max = 1200 nits) + L3 offset (-400 maxPq -> ~650 nits)
				VpvDolbyVisionMetadata dmFog{};
				dmFog.valid = true;
				dmFog.sourceMinPq = Pq12(0.005);
				dmFog.sourceMaxPq = Pq12(4000.0);
				dmFog.hasSceneMetadata = true;
				dmFog.sceneMinPq = Pq12(0.50);
				dmFog.sceneAvgPq = Pq12(20.0);
				dmFog.sceneMaxPq = Pq12(1200.0);
				dmFog.hasL9 = true;
				dmFog.l9SourcePrimaryIndex = 0;

				DvFidelity::FrameExtension extFog{};
				extFog.hasL3 = true;
				extFog.l3MinPqOffset = 0;
				extFog.l3AvgPqOffset = 180;
				extFog.l3MaxPqOffset = -350;

				const double veilPatchP3[3] = { 0.52, 0.52, 0.52 };
				const double midPatchP3[3] = { 45.0, 38.0, 30.0 };
				double veil2020[3] = {}, mid2020[3] = {};
				LinearRgbNitsToBt2020Nits(veilPatchP3, p3Prim, veil2020);
				LinearRgbNitsToBt2020Nits(midPatchP3, p3Prim, mid2020);
				const std::vector<std::array<float, 3>> fogGrid = {
					encoder.EncodeBt2020Nits(veil2020), encoder.EncodeBt2020Nits(mid2020),
					encoder.EncodeBt2020Nits(veil2020), encoder.EncodeBt2020Nits(mid2020)
				};

				pl_frame target{};
				target.repr.sys = PL_COLOR_SYSTEM_RGB;
				target.repr.levels = PL_COLOR_LEVELS_FULL;
				target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
				target.color.transfer = PL_COLOR_TRC_PQ;
				target.color.hdr.min_luma = 0.005f;
				target.color.hdr.max_luma = 100.0f;

				pl_color_map_params cmp = pl_color_map_default_params;
				cmp.tone_mapping_function = &DvDolbyStyle::Function();
				cmp.gamut_mapping = &pl_gamut_map_clip; // isolate 1D 1024-sample tone LUT from 48-step 3DLUT trilinear chord
				cmp.lut_size = 1024;
#if defined(VP_LIBPLACEBO_BETA)
				cmp.dynamic_target = false;
				cmp.film_strength = 0.0f;
#endif
				pl_render_params rp = pl_render_fast_params;
				rp.color_map_params = &cmp;
				rp.peak_detect_params = nullptr;
				rp.dither_params = nullptr;
				rp.disable_fbos = true;

				// Post-T1 (L1 + L3 + 0.05-nit bounded min_pq):
				pl_frame srcPost{};
				srcPost.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
				srcPost.repr.levels = PL_COLOR_LEVELS_FULL;
				srcPost.repr.dovi = &encoder.dovi;
				srcPost.color.primaries = PL_COLOR_PRIM_BT_2020;
				srcPost.color.transfer = PL_COLOR_TRC_PQ;
				(void)DolbyVisionLuminancePolicy::ApplyWithSceneMin(dmFog, srcPost.color.hdr);
				DvHostFidelity::FrameState st{};
				DvFidLegacy::Host(st, srcPost, &dmFog, &extFog, true, true, 1, nullptr);
				cmp.metadata = PL_HDR_METADATA_CIE_Y;
				const auto outPost = RenderGrid(fixture, srcPost, target, rp, fogGrid, 2, 2);

				// Unbounded min_pq negative control (feeding raw 0.50-nit min_luma crushes veil to 0.005 nits!):
				pl_frame srcUnbounded = srcPost;
				srcUnbounded.color.hdr.min_luma = 0.50f;
				const auto outUnbounded = RenderGrid(fixture, srcUnbounded, target, rp, fogGrid, 2, 2);

				// Pre-T1 L3-blind negative control (ignoring extFog L3 offsets):
				pl_frame srcNoL3 = srcPost;
				DvFidLegacy::Host(st, srcNoL3, &dmFog, nullptr, true, true, 2, nullptr);
				const auto outNoL3 = RenderGrid(fixture, srcNoL3, target, rp, fogGrid, 2, 2);

				// Uncrushed physical reference: same L1 + L3 scene max/avg with static master black (0.005 nits):
				VpvDolbyVisionMetadata dmStaticBlack = dmFog;
				dmStaticBlack.sceneMinPq = dmFog.sourceMinPq;
				pl_frame srcIdeal = srcPost;
				DvFidLegacy::Host(st, srcIdeal, &dmStaticBlack, &extFog, true, true, 3, nullptr);
				const auto outIdeal = RenderGrid(fixture, srcIdeal, target, rp, fogGrid, 2, 2);

				double idealVeil[3] = {}, postVeil[3] = {}, unbVeil[3] = {}, postMid[3] = {}, noL3Mid[3] = {};
				pqPixelToNits(outIdeal[0], idealVeil);
				pqPixelToNits(outPost[0], postVeil);
				pqPixelToNits(outUnbounded[0], unbVeil);
				pqPixelToNits(outPost[1], postMid);
				pqPixelToNits(outNoL3[1], noL3Mid);

				l3BlindDe = DeltaEItpInPrimaries(noL3Mid, postMid, p3Prim);
				// S05 N7 derivation (L3-blind): the L3 offsets move the curve's source anchors by avg +180 / 4095 = +0.044
				// PQ and max -350 / 4095 = -0.085 PQ. The mid patch (Y ~ 39 nits, PQ ~ 0.41) sits just above the 20-nit
				// average anchor (PQ ~ 0.33), where the curve's output moves by roughly its local slope (~0.3..0.8 on a
				// 1200 -> 100-nit map) times the anchor shift: dI ~ 0.013..0.035, ~10..25 JND. 3 JND is below the low end
				// of that estimate.
				Assert::IsTrue(l3BlindDe > 3.0 * kOneJndDeltaEItp,
					L"negative control: ignoring L3 scene offsets shifts rendered midtones by >3.0 JND DeltaE_ITP");

				// S05 N7 derivation (fog): the unbounded mutant maps the 0.50-nit scene minimum (PQ 0.116) onto the target
				// black (0.005 nits, PQ 0.015); the 0.52-nit veil (PQ 0.1174) is only 0.0014 PQ above that minimum, so it
				// lands within a few thousandths of PQ 0.015 (~0.005-0.01 nits) for any bottom slope below ~10, while the
				// ideal (static 0.005-nit black) keeps it near its source level. Estimate dI ~ 0.09..0.10: ~65..73 JND.
				// - > 12 JND (dI > 0.0167: the veil rendered below ~0.34 nits) is ~1/6 of that estimate.
				// - postVeil > 3 x unbVeil: the 0.05-nit floor (PQ 0.045) leaves the veil ~0.07 PQ above the mapped
				//   minimum instead of 0.0014, i.e. tens of times brighter at a bottom slope near 1; 3x is far inside.
				// - fogPostDe < 0.25 x fogUnboundedDe ("removes >= 75% of the crush"): not derived; owner/spec citation pending. Linear bottom
				//   segment estimates post ~19 JND vs unbounded ~65 JND (ratio ~0.3), so the bar relies on the rational
				//   curve's convex bottom; no owner specification states 75%. Flagged to the integrator; the derived
				//   discriminating requirement is fogPostDe + 1 JND < fogUnboundedDe.
				// - The standard (#else) GPU fog leg is NON-DISCRIMINATING (PQ min_luma pinned): libplacebo-360 pins the PQ
				//   shader min_luma to PL_COLOR_HDR_BLACK, so the bounded and the unbounded renders are the same on the
				//   GPU there and only the CPU ForDm legs test the fix; it is also dead in the current beta-only test build.
#if defined(VP_LIBPLACEBO_BETA)
				fogPostDe = DeltaEItpInPrimaries(postVeil, idealVeil, p3Prim);
				fogUnboundedDe = DeltaEItpInPrimaries(unbVeil, idealVeil, p3Prim);
				Assert::IsTrue(fogUnboundedDe > 12.0 * kOneJndDeltaEItp,
					L"negative control (beta): unbounded min_pq crushes 0.52-nit optical fog by >12 JND DeltaE_ITP on GPU");
				Assert::IsTrue(fogPostDe < 0.25 * fogUnboundedDe && postVeil[0] > 3.0 * unbVeil[0],
					L"post-T1 0.05-nit floor eliminates >=75% of unbounded min_pq fog crush on GPU");
#else
				// libplacebo-360 pins PQ shader min_luma to PL_COLOR_HDR_BLACK (zero GPU veil crush), while DvDolbyStyle::ForDm
				// applies BoundedSceneMinPq directly to the Dolby-style curve:
				Assert::IsTrue(DeltaEItpInPrimaries(postVeil, idealVeil, p3Prim) < kOneJndDeltaEItp,
					L"standard libplacebo-360 preserves 0.52-nit veil without black-point crush on GPU");
				const auto effFog = DvSignalLevels::ComputeEffectiveL1(dmFog, &extFog);
				const auto curveIdeal = DvDolbyStyle::ForDm(dmStaticBlack, 0.005, 100.0, &extFog, true);
				const auto curvePost = DvDolbyStyle::ForDm(dmFog, 0.005, 100.0, &extFog, true);
				const auto curveUnbounded = DvDolbyStyle::Build(
					effFog.minPq / 4095.0, effFog.avgPq / 4095.0, effFog.maxPq / 4095.0,
					DolbyVisionTrims::PqFromNits(0.005), DolbyVisionTrims::PqFromNits(100.0));
				const double veilPq = DvMath::PqFromNits(veilPatchP3[0]);
				const double cIdealNits = DvMath::NitsFromPq(curveIdeal.Map(veilPq));
				const double cPostNits = DvMath::NitsFromPq(curvePost.Map(veilPq));
				const double cUnbNits = DvMath::NitsFromPq(curveUnbounded.Map(veilPq));
				const double cIdealRgb[3] = { cIdealNits, cIdealNits, cIdealNits };
				const double cPostRgb[3] = { cPostNits, cPostNits, cPostNits };
				const double cUnbRgb[3] = { cUnbNits, cUnbNits, cUnbNits };
				fogPostDe = DeltaEItpInPrimaries(cPostRgb, cIdealRgb, p3Prim);
				fogUnboundedDe = DeltaEItpInPrimaries(cUnbRgb, cIdealRgb, p3Prim);
				Assert::IsTrue(fogUnboundedDe > 12.0 * kOneJndDeltaEItp,
					L"negative control (standard): unbounded sceneMinPq crushes 0.52-nit fog by >12 JND DeltaE_ITP on ForDm curve");
				Assert::IsTrue(fogPostDe < 0.25 * fogUnboundedDe && cPostNits > 3.0 * cUnbNits,
					L"post-T1 0.05-nit floor eliminates >=75% of unbounded sceneMinPq fog crush on ForDm curve");
#endif

				// D2 (T1.5): High-frequency 4000 -> 100 nit shoulder detail on clean UHD source (ms_weight = 4095 vs pre-T1 0.0).
				// 512x512 with contrast_smoothness=8.0 keeps resolution-normalized blur sigma (~3.8 px) well above 2x2 glints.
				const int cw = 512, ch = 512;
				std::vector<std::array<float, 3>> detailGrid(static_cast<size_t>(cw * ch));
				for (int y = 0; y < ch; ++y)
				{
					for (int x = 0; x < cw; ++x)
					{
						const bool hi = ((x / 2) + (y / 2)) % 2 == 0;
						const double nits = hi ? 3000.0 : 500.0;
						const double b2020[3] = { nits, nits, nits };
						detailGrid[static_cast<size_t>(y * cw + x)] = encoder.EncodeBt2020Nits(b2020);
					}
				}
				VpvDolbyVisionMetadata dmDetail = dmFog;
				dmDetail.sceneMinPq = Pq12(0.005);
				dmDetail.sceneAvgPq = Pq12(10.0);
				dmDetail.sceneMaxPq = Pq12(4000.0);
				DvFidelity::FrameExtension extDetailMax{};
				extDetailMax.l8Trims[extDetailMax.l8TrimCount++] = MakeL8(1, 2048, 2048, 2048, 2048, 2048, 4095);
				DvFidelity::FrameExtension extDetailNeutral{};
				extDetailNeutral.l8Trims[extDetailNeutral.l8TrimCount++] = MakeL8(1, 2048, 2048, 2048, 2048, 2048, 2048);
				DvFidelity::FrameExtension extDetailZero{};
				extDetailZero.l8Trims[extDetailZero.l8TrimCount++] = MakeL8(1, 2048, 2048, 2048, 2048, 2048, 0);

				SourceIdentity::ClassicalQuality cleanSnap{};
				cleanSnap.reading = true;
				cleanSnap.bitrateQuality = 1.0;
				const SourceIdentity::QualityView cleanUhd = SourceIdentity::View(nullptr, cleanSnap, false, 0);

				SourceIdentity::ClassicalQuality noisySnap{};
				noisySnap.reading = true;
				noisySnap.bitrateQuality = 0.20;
				const SourceIdentity::QualityView noisySource = SourceIdentity::View(nullptr, noisySnap, false, 0);

				pl_frame srcDetail{};
				srcDetail.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
				srcDetail.repr.levels = PL_COLOR_LEVELS_FULL;
				srcDetail.repr.dovi = &encoder.dovi;
				srcDetail.color.primaries = PL_COLOR_PRIM_BT_2020;
				srcDetail.color.transfer = PL_COLOR_TRC_PQ;
				(void)DolbyVisionLuminancePolicy::ApplyWithSceneMin(dmDetail, srcDetail.color.hdr);

				FallbackRegistry reg;
				DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());
				CustomHookChain::TemplateValues tv;
				bool tw = false;
				DvHostStage::ParameterList tp;
				VideoState vstate;
				const std::string dolbyMode = "dolby_style", curve = "spline", folder;

				// H5 negative control: P14 stays authoritative on clean UHD (ms_weight=4095 must not force recovery ON).
				{
					DvFidLegacy::Frame(stage, srcDetail, &dmDetail, &extDetailMax, true, true, 1, nullptr);
					pl_color_map_params cmpClean = pl_color_map_default_params;
					cmpClean.contrast_recovery = 0.35f;
					cmpClean.contrast_smoothness = 8.0f;
					stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, srcDetail, target,
						&dmDetail, 2.4, vstate, nullptr, 1, false, &cleanUhd, &extDetailMax }, cmpClean, tv, tw, tp);
					Assert::AreEqual(0.0f, cmpClean.contrast_recovery, 1e-6f,
						L"H5: P14 stays authoritative on clean UHD (ms_weight=4095 must not turn contrast_recovery on)");
				}

				// H5 positive path: on noisy/low-bitrate P14 source, ms_weight=2048 (1.0x) preserves configured recovery.
				DvFidLegacy::Frame(stage, srcDetail, &dmDetail, &extDetailNeutral, true, true, 2, nullptr);
				pl_color_map_params cmpMs = pl_color_map_default_params;
				cmpMs.contrast_recovery = 0.35f;
				cmpMs.contrast_smoothness = 8.0f;
				stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, srcDetail, target,
					&dmDetail, 2.4, vstate, nullptr, 2, false, &noisySource, &extDetailNeutral }, cmpMs, tv, tw, tp);
				Assert::AreEqual(0.35f, cmpMs.contrast_recovery, 1e-4f,
					L"H5: ms_weight=2048 keeps P14 contrast_recovery at 1.0x (0.35)");

				// pl_render_default_params keeps FBOs enabled so libplacebo's contrast_recovery feature pyramid executes:
				pl_render_params rpMs = pl_render_default_params;
				rpMs.color_map_params = &cmpMs;
				rpMs.peak_detect_params = nullptr;
				rpMs.dither_params = nullptr;
				const auto outWithMs = RenderGrid(fixture, srcDetail, target, rpMs, detailGrid, cw, ch);

				// H5 suppression control: ms_weight=0 lowers P14 contrast_recovery to 0.0f through production PrepareToneAndTrims.
				DvFidLegacy::Frame(stage, srcDetail, &dmDetail, &extDetailZero, true, true, 3, nullptr);
				pl_color_map_params cmpZero = pl_color_map_default_params;
				cmpZero.contrast_recovery = 0.35f;
				cmpZero.contrast_smoothness = 8.0f;
				stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, srcDetail, target,
					&dmDetail, 2.4, vstate, nullptr, 3, false, &noisySource, &extDetailZero }, cmpZero, tv, tw, tp);
				Assert::AreEqual(0.0f, cmpZero.contrast_recovery, 1e-6f,
					L"H5: ms_weight=0 suppresses P14 contrast_recovery to 0.0");
				rpMs.color_map_params = &cmpZero;
				const auto outZeroMs = RenderGrid(fixture, srcDetail, target, rpMs, detailGrid, cw, ch);

				for (size_t i = 0; i < outWithMs.size(); ++i)
				{
					double aNits[3] = {}, bNits[3] = {};
					pqPixelToNits(outWithMs[i], aNits);
					pqPixelToNits(outZeroMs[i], bNits);
					msWeightDetailDe = (std::max)(msWeightDetailDe, DeltaEItpInPrimaries(aNits, bNits, p3Prim));
				}
			}

			char report[768];
			std::snprintf(report, sizeof(report),
				"[DV-FID-T1 Formal ITU-R BT.2124 DeltaE_ITP Summary]\n"
				"  T1.1 Bright->Dark Cut (frame 0): pre-T1 max=%.2f (mean=%.2f) -> post-T1 max=%.4f (mean=%.4f)\n"
				"  T1.2 L9 P3-in-BT.2020 Gamut:     pre-T1 max=%.2f (mean=%.2f) -> post-T1 max=%.4f (mean=%.4f)\n"
				"  T1.3 Dual CMv4.0 L8 (600-2000n): pre-T1 L2-fallback max=%.2f, naive-avg max=%.2f -> post-T1 max=%.4f\n"
				"  T1.4 L3 + 0.05n Fog Floor:       unbounded-min crush=%.2f, L3-blind=%.2f -> post-T1=%.4f\n"
				"  T1.5 ms_weight=2048 vs 0 (P14):  specular detail recovery DeltaE_ITP=%.4f\n",
				cutPreMaxDe, cutPreMeanDe, cutPostMaxDe, cutPostMeanDe,
				l9PreMaxDe, l9PreMeanDe, l9PostMaxDe, l9PostMeanDe,
				l8PreL2MaxDe, l8NaiveAvgMaxDe, l8PostMaxDe,
				fogUnboundedDe, l3BlindDe, fogPostDe,
				msWeightDetailDe);
			Logger::WriteMessage(report);

			wchar_t msMsg[192];
			swprintf_s(msMsg, L"H5 ms_weight=2048 vs 0 (noisy P14) local highlight detail dE=%.4f (expected > %.2f JND)",
				msWeightDetailDe, kOneJndDeltaEItp);
			Assert::IsTrue(msWeightDetailDe > kOneJndDeltaEItp, msMsg);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OriginalPathwayRendersBitIdenticallyToUntouchedLibplaceboOnGpu)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OriginalPathwayRendersBitIdenticallyToUntouchedLibplaceboOnGpu)
		{
			using namespace DvFidelityTier1Support;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());

			const DvLoopback::DmFields dmWire = DvLoopback::DmFields::Ipt();
			DoviStimulusEncoder encoder(fixture, dmWire);

			std::vector<std::array<float, 3>> stimulus(16);
			for (size_t i = 0; i < stimulus.size(); ++i)
			{
				const double nits[3] = { 10.0 + 180.0 * i, 5.0 + 120.0 * i, 2.0 + 60.0 * i };
				stimulus[i] = encoder.EncodeBt2020Nits(nits);
			}

			VpvDolbyVisionMetadata dm{};
			dm.valid = true;
			dm.sourceMinPq = 62;
			dm.sourceMaxPq = Pq12(4000.0);
			dm.hasSceneMetadata = true;
			dm.sceneMinPq = Pq12(0.02);
			dm.sceneAvgPq = Pq12(120.0);
			dm.sceneMaxPq = Pq12(2500.0);
			dm.hasL9 = true;
			dm.l9SourcePrimaryIndex = 0;

			DvFidelity::FrameExtension ext{};
			ext.sceneRefreshFlag = true;
			ext.hasL3 = true;
			ext.l3MaxPqOffset = -250;
			ext.l8Trims[ext.l8TrimCount++] = MakeL8(27, 2400, 1900, 2200, 2048, 2500, 4095);

			pl_frame target{};
			target.repr.sys = PL_COLOR_SYSTEM_RGB;
			target.repr.levels = PL_COLOR_LEVELS_FULL;
			target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
			target.color.transfer = PL_COLOR_TRC_PQ;
			target.color.hdr.min_luma = 0.005f;
			target.color.hdr.max_luma = 600.0f;

			// 1. Raw untouched Bill baseline:
			pl_renderer_flush_cache(fixture.Renderer());
			pl_frame billImg{};
			billImg.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			billImg.repr.levels = PL_COLOR_LEVELS_FULL;
			billImg.repr.dovi = &encoder.dovi;
			billImg.color.primaries = PL_COLOR_PRIM_BT_2020;
			billImg.color.transfer = PL_COLOR_TRC_PQ;
			(void)DolbyVisionLuminancePolicy::ApplyWithSceneMin(dm, billImg.color.hdr);

			pl_color_map_params billCmp = pl_color_map_default_params;
			pl_render_params billRp = pl_render_fast_params;
			billRp.color_map_params = &billCmp;
			billRp.peak_detect_params = nullptr;
			billRp.dither_params = nullptr;
			const auto billOut = RenderGrid(fixture, billImg, target, billRp, stimulus, 4, 4);

			// 2. Original pathway through DvHostStage + OutputColourSegment:
			pl_renderer_flush_cache(fixture.Renderer());
			pl_frame origImg = billImg;
			pl_color_map_params origCmp = pl_color_map_default_params;
			FallbackRegistry reg;
			DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());
			const bool dvVpMapping = stage.SyncContainer(true, "", "original");
			Assert::IsFalse(dvVpMapping);
			DvFidLegacy::Frame(stage, origImg, nullptr, nullptr, false, true, 1, fixture.Renderer());

			CustomHookChain::TemplateValues tv;
			OutputSegments::ColourFrame cf;
			std::vector<const pl_hook*> userHooks, frameHooks;
			cf.userPreOutput = &userHooks;
			VideoState vstate;
			const std::string origMode = "libplacebo", curve = "spline", folder;
			stage.PrepareToneAndTrims({ origMode, false, curve, folder, false, origImg, target,
				&dm, 2.4, vstate, nullptr, 1, false, nullptr, nullptr }, origCmp, tv, cf.dvTrims, cf.dv);

			CustomHookChain::Chain toneChain(NoShaderLoader()), compChain(NoShaderLoader());
			LedDrive::MeasurementHook measureHook;
			CalibrationLutStage::Hook lutHook;
			OutputSegments::OutputColourSegment s2(toneChain, stage.TrimsHook(), measureHook, compChain, lutHook);
			PipelineSlots::Registry slots;
			slots.ApplyOriginalPathway();
			const auto counts = s2.Collect(cf, slots, frameHooks, [](size_t, PipelineSlots::Id) {});
			stage.FinishTrims(counts.dvTrims);
			Assert::IsTrue(frameHooks.empty());

			pl_render_params origRp = pl_render_fast_params;
			origRp.color_map_params = &origCmp;
			origRp.peak_detect_params = nullptr;
			origRp.dither_params = nullptr;
			const auto origOut = RenderGrid(fixture, origImg, target, origRp, stimulus, 4, 4);

			Assert::AreEqual<size_t>(billOut.size(), origOut.size());
			Assert::AreEqual(0, std::memcmp(billOut.data(), origOut.data(), billOut.size() * sizeof(billOut[0])),
				L"Original pathway must produce bit-exact RGBA32F GPU output identical to untouched Bill baseline");

			// Same-input VP-V active negative control (proving the stimulus + metadata genuinely diverges when VP-V Tier 1 runs):
			pl_renderer_flush_cache(fixture.Renderer());
			pl_frame vpvImg = billImg;
			pl_color_map_params vpvCmp = pl_color_map_default_params;
			DvFidLegacy::Frame(stage, vpvImg, &dm, &ext, true, true, 2, fixture.Renderer());
			const std::string dolbyMode = "dolby_style";
			stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, vpvImg, target,
				&dm, 2.4, vstate, nullptr, 2, true, nullptr, &ext }, vpvCmp, tv, cf.dvTrims, cf.dv);
			pl_render_params vpvRp = pl_render_fast_params;
			vpvRp.color_map_params = &vpvCmp;
			vpvRp.peak_detect_params = nullptr;
			vpvRp.dither_params = nullptr;
			const auto vpvOut = RenderGrid(fixture, vpvImg, target, vpvRp, stimulus, 4, 4);
			Assert::IsTrue(std::memcmp(billOut.data(), vpvOut.data(), billOut.size() * sizeof(billOut[0])) != 0,
				L"negative control: active VP-V Tier 1 path produces distinct output on the exact same DV input");
		}
	};

	TEST_CLASS(DvFidelityHardeningCpuTests)
	{
	public:
		// T1-04: 0/0/0 L1 must NOT claim authoritativeDvL1 or override metadata to CIE_Y (leaving peak_detect / fallback
		// visible), whereas positive L1 peak with zero avg floors avg_pq_y to PqFromNits(PL_COLOR_HDR_BLACK) > 0.0f so
		// libplacebo's PL_HDR_METADATA_CIE_Y completeness check does not discard the valid L1 peak.
		TEST_METHOD(ZeroL1DoesNotClaimAuthorityWhilePositivePeakZeroAvgFloorsToHdrBlack)
		{
			using namespace DvFidelityTier1Support;
			VpvDolbyVisionMetadata dmZero{};
			dmZero.valid = true;
			dmZero.sourceMinPq = 62;
			dmZero.sourceMaxPq = Pq12(4000.0);
			dmZero.hasSceneMetadata = true;
			dmZero.sceneMinPq = 0;
			dmZero.sceneAvgPq = 0;
			dmZero.sceneMaxPq = 0;

			pl_frame imgZero{};
			imgZero.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			imgZero.color = pl_color_space_hdr10;
			imgZero.color.hdr.max_pq_y = 0.0f;
			imgZero.color.hdr.avg_pq_y = 0.0f;

			FallbackRegistry reg;
			DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());
			DvHostFidelity::FrameInputs in{};
			in.dm = &dmZero;
			in.switches = DvFidelity::AllSwitchesOn();
			in.dolbyStyleWanted = true;
			stage.PrepareDvFidelityFrame(imgZero, in);
			Assert::IsFalse(stage.HasAuthoritativeDvL1(), L"0/0/0 L1 must not suppress peak detection via authoritativeDvL1");

			pl_frame target{};
			target.color.primaries = PL_COLOR_PRIM_BT_2020;
			target.color.transfer = PL_COLOR_TRC_PQ;
			target.color.hdr.max_luma = 100.0f;
			pl_color_map_params cmp = pl_color_map_default_params;
			cmp.metadata = PL_HDR_METADATA_HDR10;
			CustomHookChain::TemplateValues tv;
			bool tw = false;
			DvHostStage::ParameterList tp;
			VideoState vstate;
			const std::string dolbyMode = "dolby_style", curve = "spline", folder;
			stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, imgZero, target,
				&dmZero, 2.4, vstate, nullptr, 1, true }, cmp, tv, tw, tp);
			Assert::IsTrue(cmp.metadata == PL_HDR_METADATA_HDR10, L"0/0/0 L1 must not force PL_HDR_METADATA_CIE_Y");
			Assert::IsTrue(reg.Has("DV tone mapping scene values"), L"0/0/0 L1 must still list missing scene values fallback");

			// Positive peak + zero average under dv_l1_authority: floors avg_pq_y to PqFromNits(PL_COLOR_HDR_BLACK) > 0.
			VpvDolbyVisionMetadata dmPosPeak = dmZero;
			dmPosPeak.sceneMaxPq = Pq12(1000.0);
			dmPosPeak.sceneAvgPq = 0;
			pl_frame imgPos = imgZero;
			in.dm = &dmPosPeak;
			stage.PrepareDvFidelityFrame(imgPos, in);
			Assert::IsTrue(stage.HasAuthoritativeDvL1());
			Assert::IsTrue(imgPos.color.hdr.max_pq_y > 0.0f && imgPos.color.hdr.avg_pq_y > 0.0f,
				L"positive L1 peak with avgPq==0 must floor avg_pq_y above 0 so CIE_Y remains complete");
			Assert::AreEqual(static_cast<float>(DvMath::PqFromNits(PL_COLOR_HDR_BLACK)), imgPos.color.hdr.avg_pq_y, 1e-7f);
			Assert::AreEqual(static_cast<float>(PL_COLOR_HDR_BLACK), imgPos.color.hdr.scene_avg, 1e-7f);
			stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, imgPos, target,
				&dmPosPeak, 2.4, vstate, nullptr, 2, true }, cmp, tv, tw, tp);
			Assert::IsTrue(cmp.metadata == PL_HDR_METADATA_CIE_Y);
			Assert::IsFalse(reg.Has("DV tone mapping scene values"));
		}

		// T2-05 / T2-01 / T4-03: ComputeEffectiveL1 negative L3 avg offset clamp, ICtCp hue non-finite/negative guards,
		// and ValidPrimaries zero-Z / out-of-triangle white rejection while keeping L9 indices 0..5 valid.
		TEST_METHOD(NegativeL3AvgOffsetClampsToMinPqAndIctcpHueAndPrimariesGuardsHold)
		{
			using namespace DvFidelityTier1Support;
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = std::numeric_limits<double>::infinity();

			// T2-05: large negative L3 avg offset that clamps raw avg to 0 must still respect out.avgPq >= out.minPq.
			VpvDolbyVisionMetadata dm{};
			dm.valid = true;
			dm.hasSceneMetadata = true;
			dm.sceneMinPq = 120;
			dm.sceneAvgPq = 200;
			dm.sceneMaxPq = 3000;
			DvFidelity::FrameExtension ext{};
			ext.hasL3 = true;
			ext.l3AvgPqOffset = -500; // 200 - 500 = -300 -> ClampPq12 = 0 < minPq (120)
			const DvFidelity::EffectiveL1 eff = DvFidelity::ComputeEffectiveL1(dm, &ext);
			Assert::IsTrue(eff.valid);
			Assert::AreEqual<uint16_t>(120, eff.minPq);
			Assert::AreEqual<uint16_t>(120, eff.avgPq, L"avgPq must clamp to minPq even when L3 offset pushed raw avg to 0");

			// T2-01: IctcpPrimaryCoordFromCtCp, IctcpAngleFromPrimaryCoord, and IctcpHueEval handle NaN/Inf/negative safely.
			bool valid = true;
			Assert::AreEqual(0.0, DvFidelity::IctcpPrimaryCoordFromCtCp(nan, 0.1, valid), 0.0);
			Assert::IsFalse(valid);
			Assert::IsTrue(std::isfinite(DvFidelity::IctcpAngleFromPrimaryCoord(nan)));
			Assert::IsTrue(std::isfinite(DvFidelity::IctcpAngleFromPrimaryCoord(-2.5)));
			Assert::AreEqual(DvFidelity::IctcpAngleFromPrimaryCoord(3.5), DvFidelity::IctcpAngleFromPrimaryCoord(-2.5), 1e-12);
			const double sat[6] = { 1.1, 1.2, 0.9, 1.0, 1.15, 0.85 }, hue[6] = { 2.0, -3.0, 4.0, -2.0, 1.0, 5.0 };
			double outSat = 1.0, outRad = 0.0;
			DvFidelity::IctcpHueEval(nan, inf, sat, hue, true, true, outSat, outRad);
			Assert::AreEqual(1.0, outSat, 0.0);
			Assert::AreEqual(0.0, outRad, 0.0);

			// T4-03: L9 predefined indices 0..5 stay valid (incl. DCI-P3 0.68+0.32==1.0 and BT.2020 0.708+0.292==1.0),
			// while indices 6..8, zero-Z white (wx + wy == 1.0), and out-of-triangle white are rejected.
			DvFidelity::RawPrimaries p{};
			for (uint8_t idx = 0; idx <= 5; ++idx)
			{
				Assert::IsTrue(DvFidelity::PredefinedSourcePrimaries(idx, p));
				Assert::IsTrue(DvFidelity::ValidPrimaries(p));
			}
			for (uint8_t idx = 6; idx <= 8; ++idx)
			{
				Assert::IsTrue(DvFidelity::PredefinedSourcePrimaries(idx, p));
				Assert::IsFalse(DvFidelity::ValidPrimaries(p));
			}

			Assert::IsTrue(DvFidelity::PredefinedSourcePrimaries(1, p)); // BT.709
			DvFidelity::RawPrimaries zeroZWhite = p;
			zeroZWhite.wx = 0.5;
			zeroZWhite.wy = 0.5; // wx + wy == 1.0 -> Z_w == 0
			Assert::IsFalse(DvFidelity::ValidPrimaries(zeroZWhite));

			DvFidelity::RawPrimaries outOfTriangleWhite = p;
			outOfTriangleWhite.wx = 0.75;
			outOfTriangleWhite.wy = 0.20;
			Assert::IsFalse(DvFidelity::ValidPrimaries(outOfTriangleWhite));
		}
	};
}
