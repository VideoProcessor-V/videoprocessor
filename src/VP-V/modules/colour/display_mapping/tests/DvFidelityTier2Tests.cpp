// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Tier 2 Dolby Vision Metadata Fidelity adversarial Red-Team & formal ITU-R BT.2124 DeltaE_ITP
// measurement suite (H1 + T2.1-T2.4). Exercises VpvDolbyVisionTunnelFormatter / VpvDvTunnelSession,
// DvHostStage, DvDolbyStyle, DvTrimSelection, AppearanceStage, DynamicDriveFrame, ResyncExtension,
// and bundled shaders/DV trims.glsl + shaders/vp_cam16_appearance.glsl + LedDrive::MeasurementHook
// on headless WARP and hardware GPU with mandatory same-input negative controls on every invariant.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <VP-V/core/OriginalPathway.h>
#include <VP-V/modules/colour/appearance/AppearanceStage.h>
#include <VP-V/modules/colour/appearance/Cam16.h>
#include <VP-V/modules/colour/appearance/Cam16Uniforms.h>
#include <VP-V/modules/colour/display_mapping/DmCurve.h>
#include <VP-V/modules/colour/display_mapping/DvDolbyStyle.h>
#include <VP-V/modules/colour/display_mapping/DvHostFidelity.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/colour/display_mapping/DvTrimSelection.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveFrame.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>
#include <VP-V/modules/drive/led_measure/LedMeasurementHook.h>
#include <VP-V/modules/input/signal/DvFidelityMetadata.h>
#include <VP-V/modules/input/signal/DvMetadataHold.h>
#include <VP-V/modules/input/signal/DvSignalLevels.h>
#include <VP-V/modules/input/signal/DvTunnelMetadataExtension.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionTunnelFormatter.h>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>
#include <VideoProcessor-Lib/vprenderer/DolbyVisionLuminancePolicy.h>
#include <dv_loopback/DvLoopbackHarness.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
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
	inline DvHostFidelity::FrameInputs Inputs(const DolbyVisionTunnelFrameMetadata* dm, const DvFidelity::FrameExtension* ext,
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
	inline void Frame(DvHostStage& stage, pl_frame& image, const DolbyVisionTunnelFrameMetadata* dm, const DvFidelity::FrameExtension* ext,
		bool dolbyStyleWanted, bool isFreshFrame = true, uint64_t sourceSequence = 0, pl_renderer renderer = nullptr)
	{
		stage.PrepareDvFidelityFrame(image, Inputs(dm, ext, dolbyStyleWanted, isFreshFrame, sourceSequence, renderer));
	}
	inline void Host(DvHostFidelity::FrameState& st, pl_frame& image, const DolbyVisionTunnelFrameMetadata* dm, const DvFidelity::FrameExtension* ext,
		bool dolbyStyleWanted, bool isFreshFrame, uint64_t sourceSequence, pl_renderer renderer)
	{
		DvHostFidelity::PrepareDvFidelityFrame(st, image, Inputs(dm, ext, dolbyStyleWanted, isFreshFrame, sourceSequence, renderer));
	}
	inline const DvFidelity::Switches* On() { static const DvFidelity::Switches on = DvFidelity::AllSwitchesOn(); return &on; }
}


namespace Tests
{
	namespace DvFidelityTier2Support
	{
		using Trim = DolbyVisionTunnelFrameMetadata::Trim;

		constexpr uint32_t kTunnelW = 640;
		constexpr uint32_t kTunnelH = 120;
		constexpr double kPi = 3.14159265358979323846;
		constexpr double kOneJndDeltaEItp = 1.0;

		inline uint16_t Pq12(double nits)
		{
			return static_cast<uint16_t>(std::lround(DvMath::PqFromNits(nits) * 4095.0));
		}

		inline double Wrap360(double deg)
		{
			double r = std::fmod(deg, 360.0);
			return r < 0.0 ? r + 360.0 : r;
		}

		inline double SignedAngleDiffDeg(double aDeg, double bDeg)
		{
			double d = std::fmod(aDeg - bDeg + 540.0, 360.0);
			if (d < 0.0)
				d += 360.0;
			return d - 180.0;
		}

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

		inline void Bt2020NitsToRgbNits(const double bt2020Nits[3], const DvFidelity::RawPrimaries& dstPrim, double outRgbNits[3])
		{
			const double rDst[2] = { dstPrim.rx, dstPrim.ry }, gDst[2] = { dstPrim.gx, dstPrim.gy };
			const double bDst[2] = { dstPrim.bx, dstPrim.by }, wDst[2] = { dstPrim.wx, dstPrim.wy };
			const double r2020[2] = { 0.708, 0.292 }, g2020[2] = { 0.170, 0.797 };
			const double b2020[2] = { 0.131, 0.046 }, w65[2] = { 0.3127, 0.3290 };
			double dstToXyz[3][3] = {}, xyzToDst[3][3] = {}, bt2020ToXyz[3][3] = {};
			Assert::IsTrue(DvMath::RgbToXyz(rDst, gDst, bDst, wDst, dstToXyz));
			Assert::IsTrue(DvMath::Invert(dstToXyz, xyzToDst));
			Assert::IsTrue(DvMath::RgbToXyz(r2020, g2020, b2020, w65, bt2020ToXyz));
			double xyz[3] = {};
			DvMath::Mul(bt2020ToXyz, bt2020Nits, xyz);
			DvMath::Mul(xyzToDst, xyz, outRgbNits);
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
			itp[0] = ictcp[0];
			itp[1] = 0.5 * ictcp[1];
			itp[2] = ictcp[2];
		}

		inline double DeltaEItpBt2020(const double aBt2020Nits[3], const double bBt2020Nits[3])
		{
			double itpA[3] = {}, itpB[3] = {};
			Bt2020NitsToItp(aBt2020Nits, itpA);
			Bt2020NitsToItp(bBt2020Nits, itpB);
			const double dI = itpA[0] - itpB[0];
			const double dT = itpA[1] - itpB[1];
			const double dP = itpA[2] - itpB[2];
			return 720.0 * std::sqrt(dI * dI + dT * dT + dP * dP);
		}

		inline double DeltaEItpInPrimaries(const double aNits[3], const double bNits[3], const DvFidelity::RawPrimaries& prim)
		{
			double a2020[3] = {}, b2020[3] = {};
			LinearRgbNitsToBt2020Nits(aNits, prim, a2020);
			LinearRgbNitsToBt2020Nits(bNits, prim, b2020);
			return DeltaEItpBt2020(a2020, b2020);
		}

		inline DvFidelity::RawPrimaries PrimariesBt709()
		{
			DvFidelity::RawPrimaries p;
			Assert::IsTrue(DvFidelity::PredefinedSourcePrimaries(1, p));
			return p;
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

		inline DvDolbyStyle::IctcpSignal MakePqIctcpSignal(double peakNits, const DvFidelity::RawPrimaries& prim)
		{
			DolbyVisionTrims::Signal sig{};
			sig.pq = true;
			sig.peakNits = peakNits;
			const double r[2] = { prim.rx, prim.ry }, g[2] = { prim.gx, prim.gy };
			const double b[2] = { prim.bx, prim.by }, w[2] = { prim.wx, prim.wy };
			DolbyVisionTrims::LuminanceWeights(r, g, b, w, sig.kr, sig.kg, sig.kb);
			return DvDolbyStyle::MakeSignal(sig, r, g, b, w);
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
	// CPU + End-to-End HDMI Tunnel + Resync Red-Team Suite (H1 + T2.1 - T2.4)
	// =========================================================================
	TEST_CLASS(DvFidelityTier2Tests)
	{
	public:
		// H1 (5dd07ece3): ApplyColorMapSwitch runs AFTER DmCurve::MapSwitch::Apply so Beta preserves
		// film_strength when ms_weight contrast_recovery > 0, zeroes film_strength when contrast_recovery == 0,
		// and cleanly restores configured dynamic_target / film_strength / contrast_recovery on non-DV & Original.
		TEST_METHOD(Tier2H1BetaFilmStrengthPreservesMsWeightAndRestoresBaseline)
		{
			using namespace DvFidelityTier2Support;
			SourceIdentity::ClassicalQuality cleanSnap{};
			cleanSnap.reading = true;
			cleanSnap.bitrateQuality = 1.0;
			const SourceIdentity::QualityView cleanUhd = SourceIdentity::View(nullptr, cleanSnap, false, 0);
			Assert::IsFalse(SourceIdentity::ContrastRecoveryActive(cleanUhd));
			// WAIVER-DVFID-H5: before (9062e1560) the clean view got 0.30 x 3584/2048 = 0.525 from ms_weight alone. After: the
			// P14 need decides (a clean source gets none), so the dolby_style frames use a source that needs recovery, and
			// ms_weight 3584 is capped at 1.0x: 0.30 (still > 0, so the beta film_strength rule under test is unchanged).
			SourceIdentity::ClassicalQuality noisySnap = cleanSnap;
			noisySnap.bitrateQuality = 0.20;
			const SourceIdentity::QualityView noisyView = SourceIdentity::View(nullptr, noisySnap, false, 0);

			DolbyVisionTunnelFrameMetadata dm{};
			dm.valid = true;
			dm.sourceMinPq = 62;
			dm.sourceMaxPq = Pq12(4000.0);
			dm.hasSceneMetadata = true;
			dm.sceneMinPq = 62;
			dm.sceneAvgPq = Pq12(100.0);
			dm.sceneMaxPq = Pq12(3000.0);

			DvFidelity::FrameExtension extMsHigh{};
			extMsHigh.l8Trims[extMsHigh.l8TrimCount++] = MakeL8(1, 2048, 2048, 2048, 2048, 2048, 3584); // 1.75x

			DvFidelity::FrameExtension extMsZero{};
			extMsZero.l8Trims[extMsZero.l8TrimCount++] = MakeL8(1, 2048, 2048, 2048, 2048, 2048, 0);    // 0.0x

			FallbackRegistry reg;
			DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());
			pl_color_map_params cmp = pl_color_map_default_params;
			cmp.metadata = PL_HDR_METADATA_HDR10;
			cmp.contrast_recovery = 0.30f;
#if defined(VP_LIBPLACEBO_BETA)
			cmp.dynamic_target = true;
			cmp.film_strength = 0.38f;
#endif
			pl_frame dvImg{};
			dvImg.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			dvImg.color = pl_color_space_hdr10;
			pl_frame target{};
			target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
			target.color.transfer = PL_COLOR_TRC_PQ;
			target.color.hdr.max_luma = 100.0f;

			CustomHookChain::TemplateValues tmpl;
			bool trimsWanted = false;
			DvHostStage::ParameterList trimsParams;
			VideoState vstate;
			const std::string dolbyMode = "dolby_style", origMode = "libplacebo", curve = "spline", folder;

			// 1. Frame 1: ms_weight = 3584 (> 0) -> contrast_recovery = 0.525f > 0 -> Beta keeps film_strength = 0.38f!
			DvFidLegacy::Frame(stage, dvImg, &dm, &extMsHigh, true, true, 1, nullptr);
			stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, dvImg, target,
				&dm, 2.4, vstate, nullptr, 1, true, &noisyView, &extMsHigh }, cmp, tmpl, trimsWanted, trimsParams);
			Assert::AreEqual(0.30f, cmp.contrast_recovery, 1e-5f, L"ms_weight 3584 capped at 1.0x (H5)");
			Assert::IsTrue(cmp.metadata == PL_HDR_METADATA_CIE_Y);
#if defined(VP_LIBPLACEBO_BETA)
			Assert::IsFalse(cmp.dynamic_target);
			Assert::AreEqual(0.38f, cmp.film_strength, 1e-6f,
				L"H1: positive contrast_recovery must preserve configured film_strength so libplacebo-388 tm_o is active");

			// Same-input pre-H1 ordering negative control (running ApplyColorMapSwitch while contrast_recovery == 0):
			pl_color_map_params brokenOrder = pl_color_map_default_params;
			brokenOrder.contrast_recovery = 0.0f;
			brokenOrder.film_strength = 0.38f;
			DvHostFidelity::ColorMapSwitchState brokenSw{};
			DvHostFidelity::ApplyColorMapSwitch(brokenSw, brokenOrder, true, true);
			Assert::AreEqual(0.0f, brokenOrder.film_strength, 0.0f,
				L"negative control: pre-H1 ordering saw contrast_recovery == 0 and zeroed film_strength");
#endif

			// 2. Frame 2: intra-stream shot with ms_weight = 0 -> contrast_recovery == 0 -> Beta zeroes film_strength without losing 0.38f!
			DvFidLegacy::Frame(stage, dvImg, &dm, &extMsZero, true, true, 2, nullptr);
			stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, dvImg, target,
				&dm, 2.4, vstate, nullptr, 2, true, &noisyView, &extMsZero }, cmp, tmpl, trimsWanted, trimsParams);
			Assert::AreEqual(0.0f, cmp.contrast_recovery, 0.0f);
#if defined(VP_LIBPLACEBO_BETA)
			Assert::AreEqual(0.0f, cmp.film_strength, 0.0f, L"H1: contrast_recovery == 0 zeroes film_strength under dolby_style");
#endif

			// 3. Frame 3: shot returns to ms_weight = 3584 -> film_strength returns to 0.38f!
			DvFidLegacy::Frame(stage, dvImg, &dm, &extMsHigh, true, true, 3, nullptr);
			stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, dvImg, target,
				&dm, 2.4, vstate, nullptr, 3, true, &noisyView, &extMsHigh }, cmp, tmpl, trimsWanted, trimsParams);
#if defined(VP_LIBPLACEBO_BETA)
			Assert::AreEqual(0.38f, cmp.film_strength, 1e-6f);
#endif

			// 4. Non-DV HDR10 frame & Original pathway frame restore exact configured baseline:
			pl_frame hdr10Img = dvImg;
			hdr10Img.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
			DvFidLegacy::Frame(stage, hdr10Img, nullptr, nullptr, false, true, 4, nullptr);
			stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, hdr10Img, target,
				nullptr, 2.4, vstate, nullptr, 4, true, &noisyView, nullptr }, cmp, tmpl, trimsWanted, trimsParams);
			Assert::IsTrue(cmp.metadata == PL_HDR_METADATA_HDR10);
			Assert::AreEqual(0.30f, cmp.contrast_recovery, 0.0f);
#if defined(VP_LIBPLACEBO_BETA)
			Assert::IsTrue(cmp.dynamic_target);
			Assert::AreEqual(0.38f, cmp.film_strength, 0.0f);
#endif
			DvFidLegacy::Frame(stage, dvImg, &dm, &extMsHigh, true, true, 5, nullptr);
			stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, dvImg, target,
				&dm, 2.4, vstate, nullptr, 5, true, &noisyView, &extMsHigh }, cmp, tmpl, trimsWanted, trimsParams);
			DvFidLegacy::Frame(stage, dvImg, nullptr, nullptr, false, true, 6, nullptr);
			stage.PrepareToneAndTrims({ origMode, false, curve, folder, false, dvImg, target,
				&dm, 2.4, vstate, nullptr, 6, false, nullptr, nullptr }, cmp, tmpl, trimsWanted, trimsParams);
			Assert::IsTrue(cmp.metadata == PL_HDR_METADATA_HDR10, L"Original pathway restores metadata");
			Assert::AreEqual(0.30f, cmp.contrast_recovery, 0.0f, L"Original pathway restores contrast_recovery");
#if defined(VP_LIBPLACEBO_BETA)
			Assert::IsTrue(cmp.dynamic_target, L"Original pathway restores dynamic_target");
			Assert::AreEqual(0.38f, cmp.film_strength, 0.0f, L"Original pathway restores film_strength");
#endif
		}

		// T2.1: Exact analytic Mobius inverse across toe / rational core / WTW branches, genuine
		// neutral-luma chroma_weight saturation adjustment vs pre-T2 1.0^cw == 1.0 no-op negative control,
		// and unclamped BTB / WTW carry on CPU.
		TEST_METHOD(Tier2InLoopChromaWeightMobiusInverseAndBtbWtwCarry)
		{
			using namespace DvFidelityTier2Support;
			// 1. Exact analytic round-trip InverseMap(Map(x)) == x across all 3 branches (toe, rational core, WTW):
			const double sceneConfigs[][5] = {
				{ DvMath::PqFromNits(0.02), DvMath::PqFromNits(80.0), DvMath::PqFromNits(4000.0), DvMath::PqFromNits(0.005), DvMath::PqFromNits(100.0) },
				{ 0.0,                      DvMath::PqFromNits(50.0), DvMath::PqFromNits(1000.0), DvMath::PqFromNits(0.01),  DvMath::PqFromNits(200.0) },
				{ DvMath::PqFromNits(0.05), DvMath::PqFromNits(150.0), DvMath::PqFromNits(2000.0), DvMath::PqFromNits(0.001), DvMath::PqFromNits(600.0) },
			};
			for (const auto& cfg : sceneConfigs)
			{
				const DvDolbyStyle::Curve c = DvDolbyStyle::Build(cfg[0], cfg[1], cfg[2], cfg[3], cfg[4]);
				Assert::IsFalse(c.identity);
				for (int i = 0; i <= 600; ++i)
				{
					const double x = 1.15 * static_cast<double>(i) / 600.0; // covers [0, sMin), [sMin, sMax], and (sMax, 1.15] WTW
					if (cfg[0] == 0.0 && x == 0.0) continue;
					const double y = c.Map(x);
					const double xRec = c.InverseMap(y);
					Assert::AreEqual(x, xRec, 1e-11, L"Mobius InverseMap must invert Map across toe, core, and WTW");
				}
			}

			// 2. Neutral-luma (slope=1, offset=0, power=1) + chromaWeight != 0 on compressed 4000 -> 100 nit highlight:
			const DvDolbyStyle::Curve dmCurve = DvDolbyStyle::Build(
				DvMath::PqFromNits(0.005), DvMath::PqFromNits(80.0), DvMath::PqFromNits(4000.0),
				DvMath::PqFromNits(0.005), DvMath::PqFromNits(100.0));
			const DvFidelity::RawPrimaries p3 = PrimariesP3D65();
			const DvDolbyStyle::IctcpSignal sig = MakePqIctcpSignal(100.0, p3);

			// Post-tonemap compressed bright highlight (~92 nits on 100-nit target, corresponding to ~1250-nit source):
			const double highlightPq[3] = {
				DvMath::PqFromNits(96.0),
				DvMath::PqFromNits(90.0),
				DvMath::PqFromNits(24.0),
			};
			auto ictcpNorm = [&](const double pqRgb[3], double& outI, double& outChroma)
			{
				const double nits[3] = {
					DolbyVisionTrims::ToNits(pqRgb[0], sig.signal),
					DolbyVisionTrims::ToNits(pqRgb[1], sig.signal),
					DolbyVisionTrims::ToNits(pqRgb[2], sig.signal),
				};
				double ic[3] = {};
				DvDolbyStyle::ToIctcp(nits, sig.toLms, ic);
				outI = ic[0];
				outChroma = std::hypot(ic[1], ic[2]);
			};

			double baseI = 0.0, baseChroma = 0.0;
			ictcpNorm(highlightPq, baseI, baseChroma);
			const double iSrc = dmCurve.InverseMap(baseI);
			Assert::IsTrue(iSrc > baseI * 1.4, L"compressed highlight must invert to much higher source PQ intensity");

			DvTrimSelection::ExtParams cwPos, cwNeg;
			cwPos.base.chromaWeight = +0.35; // attenuates highlight chroma: (I_out / I_src)^+0.35 < 1
			cwNeg.base.chromaWeight = -0.35; // boosts highlight chroma:     (I_out / I_src)^-0.35 > 1

			// Mandatory same-input pre-T2 negative control (toneCurve == nullptr -> I2 / I1 == 1.0 -> 1.0^cw == 1.0 no-op!):
			double prePos[3] = { highlightPq[0], highlightPq[1], highlightPq[2] };
			double preNeg[3] = { highlightPq[0], highlightPq[1], highlightPq[2] };
			double neutral[3] = { highlightPq[0], highlightPq[1], highlightPq[2] };
			DvDolbyStyle::ApplyPixelIctcp(neutral, DvTrimSelection::ExtParams(), sig, &dmCurve, true);
			DvDolbyStyle::ApplyPixelIctcp(prePos, cwPos, sig, nullptr, true);
			DvDolbyStyle::ApplyPixelIctcp(preNeg, cwNeg, sig, nullptr, true);
			for (int c = 0; c < 3; ++c)
			{
				Assert::AreEqual(neutral[c], prePos[c], 1e-12,
					L"negative control: pre-T2 I2/I1 == 1.0 produces 0.0 change for positive chroma_weight on neutral luma");
				Assert::AreEqual(neutral[c], preNeg[c], 1e-12,
					L"negative control: pre-T2 I2/I1 == 1.0 produces 0.0 change for negative chroma_weight on neutral luma");
			}

			// Post-T2 with active toneCurve: genuine monotonic saturation adjustment matching analytical (I_out / I_src)^cw!
			double postPos[3] = { highlightPq[0], highlightPq[1], highlightPq[2] };
			double postNeg[3] = { highlightPq[0], highlightPq[1], highlightPq[2] };
			DvDolbyStyle::ApplyPixelIctcp(postPos, cwPos, sig, &dmCurve, true);
			DvDolbyStyle::ApplyPixelIctcp(postNeg, cwNeg, sig, &dmCurve, true);

			double posI = 0.0, posChroma = 0.0, negI = 0.0, negChroma = 0.0;
			ictcpNorm(postPos, posI, posChroma);
			ictcpNorm(postNeg, negI, negChroma);
			const double expectedRatio = baseI / iSrc;
			Assert::AreEqual(baseI, posI, 1e-6, L"neutral-luma chroma_weight preserves intensity I");
			Assert::AreEqual(baseI, negI, 1e-6, L"neutral-luma chroma_weight preserves intensity I");
			Assert::AreEqual(baseChroma * std::pow(expectedRatio, +0.35), posChroma, 1e-5);
			Assert::AreEqual(baseChroma * std::pow(expectedRatio, -0.35), negChroma, 1e-5);
			Assert::IsTrue(posChroma < baseChroma * 0.90 && negChroma > baseChroma * 1.10);

			// 3. Unclamped BTB (< 0) and WTW (> peak) preservation under active T2.1 curve + chroma_weight:
			double btbAllNeg[3] = { -0.025, -0.015, -0.005 };
			DvDolbyStyle::ApplyPixelIctcp(btbAllNeg, cwPos, sig, &dmCurve, true);
			Assert::AreEqual(-0.025, btbAllNeg[0], 1e-9, L"all-BTB negative excursion must pass unchanged");
			double btbMixed[3] = { DvMath::PqFromNits(40.0), DvMath::PqFromNits(40.0), -0.035 }; // grey + negative BTB channel
			DvDolbyStyle::ApplyPixelIctcp(btbMixed, cwPos, sig, &dmCurve, true);
			Assert::IsTrue(btbMixed[2] < -0.030, L"mixed-channel BTB negative excursion must remain unclamped below black");

			double wtwPx[3] = { DvMath::PqFromNits(145.0), DvMath::PqFromNits(120.0), DvMath::PqFromNits(110.0) };
			DvDolbyStyle::ApplyPixelIctcp(wtwPx, cwPos, sig, &dmCurve, true);
			Assert::IsTrue(DolbyVisionTrims::ToNits(wtwPx[0], sig.signal) > 135.0,
				L"WTW super-white excursion above 100-nit target peak must remain unclamped above 100 nits");
		}

		// T2.2: Exact ITU-R BT.2100 6-primary (Ct, Cp) sector angles, exact 1.0 / 0.0 sector isolation,
		// display-gamut invariance across BT.709 / P3-D65 / BT.2020 vs naive RGB HSV/hexagon negative control
		// (>10 deg mis-sector error), and HDMI tunnel L254 CMv2.9 vs CMv4.0 trim-level selection.
		TEST_METHOD(Tier2CalibratedIctcpSixPrimaryAnglesGamutInvarianceAndL254)
		{
			using namespace DvFidelityTier2Support;
			// 1. Independent derivation of BT.2020 R/Y/G/C/B/M angles in ITU-R BT.2100 Table 7 ICtCp at 100 nits:
			const double primaryRgb100[6][3] = {
				{ 100.0,   0.0,   0.0 }, // R
				{ 100.0, 100.0,   0.0 }, // Y
				{   0.0, 100.0,   0.0 }, // G
				{   0.0, 100.0, 100.0 }, // C
				{   0.0,   0.0, 100.0 }, // B
				{ 100.0,   0.0, 100.0 }, // M
			};
			const float shaderPhi[6] = { 106.822105f, 171.416288f, 195.670072f, 259.476971f, 319.335197f, 36.153827f };
			double prodAngles[6] = {};
			DvFidelity::IctcpPrimaryAnglesDeg(prodAngles);

			for (int k = 0; k < 6; ++k)
			{
				const double lin[3] = { primaryRgb100[k][0] / 10000.0, primaryRgb100[k][1] / 10000.0, primaryRgb100[k][2] / 10000.0 };
				double lms[3] = {}, pq[3] = {}, ic[3] = {};
				DvMath::Mul(DvMath::kRgb2020ToLms, lin, lms);
				for (int c = 0; c < 3; ++c) pq[c] = DvMath::PqFromNits(lms[c] * 10000.0);
				DvMath::Mul(DvMath::kLmsToIctcp, pq, ic);
				const double derivedDeg = Wrap360(std::atan2(ic[2], ic[1]) * 180.0 / kPi);

				Assert::AreEqual(derivedDeg, prodAngles[k], 1e-12, L"CPU IctcpPrimaryAnglesDeg matches BT.2100 Table 7");
				Assert::AreEqual(derivedDeg, static_cast<double>(shaderPhi[k]), 1e-3, L"Shader DV_ICTCP_PHI matches BT.2100 Table 7");

				bool valid = false;
				const double u = DvFidelity::IctcpPrimaryCoordFromCtCp(ic[1], ic[2], valid);
				Assert::IsTrue(valid);
				Assert::AreEqual(static_cast<double>(k), std::fmod(u + 6.0, 6.0), 1e-11,
					L"Pure BT.2020 primary must map to exact integer sector coordinate k");

				// Exact 1.0 weight on sector k and 0.0 weight on all 5 other sectors (including adjacent & non-adjacent):
				for (int j = 0; j < 6; ++j)
				{
					double satVec[6] = { 1.0, 1.0, 1.0, 1.0, 1.0, 1.0 };
					double hueVec[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
					satVec[j] = 0.70;
					hueVec[j] = 14.0;
					double outSat = 1.0, outRad = 0.0;
					DvFidelity::IctcpHueEval(ic[1], ic[2], satVec, hueVec, true, true, outSat, outRad);
					Assert::AreEqual(j == k ? 0.70 : 1.0, outSat, 1e-11,
						L"Pure BT.2020 primary activates 1.0 weight on its own sector and 0.0 on all others");
					Assert::AreEqual(j == k ? (14.0 * kPi / 180.0) : 0.0, outRad, 1e-11);
				}

				// Interior midpoint u = k + 0.5 activates 0.5 on k and k+1, and exact 0.0 on all 4 non-adjacent sectors:
				const double midAngleRad = DvFidelity::IctcpAngleFromPrimaryCoord(static_cast<double>(k) + 0.5) * kPi / 180.0;
				const double ctMid = 0.1 * std::cos(midAngleRad), cpMid = 0.1 * std::sin(midAngleRad);
				for (int j = 0; j < 6; ++j)
				{
					if (j == k || j == ((k + 1) % 6)) continue;
					double satVec[6] = { 1.0, 1.0, 1.0, 1.0, 1.0, 1.0 };
					satVec[j] = 1.45;
					double outSat = 1.0, outRad = 0.0;
					DvFidelity::IctcpHueEval(ctMid, cpMid, satVec, satVec, true, false, outSat, outRad);
					Assert::AreEqual(1.0, outSat, 1e-12, L"non-adjacent sector weight must be identically 0.0");
				}
			}

			// 2. Display-gamut invariance across BT.709, P3-D65, and BT.2020 vs naive RGB HSV/hexagon negative control:
			const DvFidelity::RawPrimaries gamuts[3] = { PrimariesBt709(), PrimariesP3D65(), PrimariesBt2020() };
			const DvDolbyStyle::IctcpSignal sigs[3] = {
				MakePqIctcpSignal(200.0, gamuts[0]),
				MakePqIctcpSignal(200.0, gamuts[1]),
				MakePqIctcpSignal(200.0, gamuts[2]),
			};
			double worstNaiveMisSectorDeg = 0.0;
			double worstNaiveCrossGamutDeg = 0.0;
			for (int k = 0; k < 6; ++k)
			{
				// Construct an in-gamut stimulus at exact BT.2100 primary angle prodAngles[k] (I = 0.46, chroma = 0.032):
				const double rad = prodAngles[k] * kPi / 180.0;
				const double targetIc[3] = { 0.46, 0.032 * std::cos(rad), 0.032 * std::sin(rad) };
				double bt2020Nits[3] = {};
				DvDolbyStyle::FromIctcp(targetIc, sigs[2].fromLms, bt2020Nits);

				DvTrimSelection::ExtParams singleHueTrim;
				singleHueTrim.saturation[k] = 1.35;
				singleHueTrim.hueDegrees[k] = 11.0;

				double refBt2020Out[3] = {};
				double naiveAnglesDeg[3] = {};
				for (int g = 0; g < 3; ++g)
				{
					double rgbNits[3] = {};
					Bt2020NitsToRgbNits(bt2020Nits, gamuts[g], rgbNits);
					Assert::IsTrue(rgbNits[0] > 1.0 && rgbNits[1] > 1.0 && rgbNits[2] > 1.0,
						L"stimulus must be strictly inside BT.709, P3-D65, and BT.2020 gamuts");

					// Pre-T2 naive RGB hexagon hue angle in display gamut `g`:
					const double Y = sigs[g].signal.kr * rgbNits[0] + sigs[g].signal.kg * rgbNits[1] + sigs[g].signal.kb * rgbNits[2];
					const double C[3] = { rgbNits[0] - Y, rgbNits[1] - Y, rgbNits[2] - Y };
					double hx = 0.0, hy = 0.0, hdeg = 0.0;
					Assert::IsTrue(DvTrimSelection::HueOf(C, hx, hy, hdeg));
					naiveAnglesDeg[g] = hdeg;
					worstNaiveMisSectorDeg = (std::max)(worstNaiveMisSectorDeg, std::fabs(SignedAngleDiffDeg(hdeg, k * 60.0)));

					// Post-T2 calibrated ApplyPixelIctcp in display gamut `g`:
					double px[3] = {
						DvMath::PqFromNits(rgbNits[0]),
						DvMath::PqFromNits(rgbNits[1]),
						DvMath::PqFromNits(rgbNits[2]),
					};
					DvDolbyStyle::ApplyPixelIctcp(px, singleHueTrim, sigs[g], nullptr, true);
					const double outRgbNits[3] = {
						DvMath::NitsFromPq(px[0]), DvMath::NitsFromPq(px[1]), DvMath::NitsFromPq(px[2])
					};
					double outBt2020[3] = {};
					LinearRgbNitsToBt2020Nits(outRgbNits, gamuts[g], outBt2020);
					if (g == 0)
					{
						for (int c = 0; c < 3; ++c) refBt2020Out[c] = outBt2020[c];
					}
					else
					{
						const double crossGamutDe = DeltaEItpBt2020(refBt2020Out, outBt2020);
						Assert::AreEqual(0.0, crossGamutDe, 1e-8,
							L"T2.2 ICtCp primary weights must be 100% invariant to BT.709 vs P3 vs BT.2020 output gamut");
					}
				}
				worstNaiveCrossGamutDeg = (std::max)(worstNaiveCrossGamutDeg,
					std::fabs(SignedAngleDiffDeg(naiveAnglesDeg[0], naiveAnglesDeg[2])));
			}
			Assert::IsTrue(worstNaiveMisSectorDeg > 15.0,
				L"negative control: naive RGB HSV/hexagon angle has >10 deg mis-sector error on ICtCp primary rays");
			Assert::IsTrue(worstNaiveCrossGamutDeg > 5.0,
				L"negative control: naive display-RGB hue angle shifts across BT.709 vs BT.2020 for identical XYZ light");

			// Also verify saturated P3 Green {0, 100, 0} shifts >10 deg in naive RGB angle between P3 and BT.2020 containers:
			{
				const double p3Green[3] = { 0.0, 100.0, 0.0 };
				double bt2020Green[3] = {};
				LinearRgbNitsToBt2020Nits(p3Green, gamuts[1], bt2020Green);
				double hx = 0.0, hy = 0.0, degP3 = 0.0, deg2020 = 0.0;
				const double yP3 = sigs[1].signal.kg * 100.0;
				const double cP3[3] = { -yP3, 100.0 - yP3, -yP3 };
				Assert::IsTrue(DvTrimSelection::HueOf(cP3, hx, hy, degP3));
				const double y20 = sigs[2].signal.kr * bt2020Green[0] + sigs[2].signal.kg * bt2020Green[1] + sigs[2].signal.kb * bt2020Green[2];
				const double c20[3] = { bt2020Green[0] - y20, bt2020Green[1] - y20, bt2020Green[2] - y20 };
				Assert::IsTrue(DvTrimSelection::HueOf(c20, hx, hy, deg2020));
				Assert::IsTrue(std::fabs(SignedAngleDiffDeg(degP3, deg2020)) > 10.0,
					L"negative control: P3 Green shifts >10 deg in naive display-RGB hexagon angle between P3 and BT.2020");
			}

			// 3. End-to-end HDMI tunnel L254 parsing & CMv2.9 (dm_version_index < 2) vs CMv4.0 (>= 2) preference:
			auto analyzeWithL254 = [](uint8_t dmMode, uint8_t dmVersionIndex)
			{
				DvLoopback::DmFields dm = DvLoopback::DmFields::Ipt();
				dm.sourceMinPq = 62;
				dm.sourceMaxPq = Pq12(4000.0);
				dm.ext.push_back(DvLoopback::Ext::L1(62, Pq12(1000.0), Pq12(100.0)));
				dm.ext.push_back(DvLoopback::Ext::L2(Pq12(100.0), 2048 - 320, 2048, 2048, 2048, 2048 - 256, -1));
				dm.ext.push_back(DvLoopback::Ext::L2(Pq12(600.0), 2048 - 200, 2048, 2048, 2048, 2048 - 128, -1));
				dm.ext.push_back(DvLoopback::Ext::L8(1, 2048 + 280, 2048, 2048, 2048, 2048 + 384, 2048));
				dm.ext.push_back(DvLoopback::Ext::L8(27, 2048 + 180, 2048, 2048, 2048, 2048 + 256, 2048));
				dm.ext.push_back(DvLoopback::Ext::Raw(254, { dmMode, dmVersionIndex }));

				VideoStateComPtr state = MakeTunnelState();
				VpvDvTunnelSession session; session.ApplyFidelity(true);   // R2-FIX-DVFID L2: the sidecar is built only while a switch is on
				std::mutex mtx;
				DvLoopback::PacketHeader hdr{};
				const std::vector<uint8_t> r210 = PackTunnelR210(dm, hdr);
				return session.AnalyzeFrame(mtx, state, VideoFrame(r210.data(), 1, 0, nullptr));
			};

			const auto cm29 = analyzeWithL254(0, 1); // CMv2.9 explicit chain
			Assert::IsTrue(cm29.dolbyFidelity.hasL254);
			Assert::AreEqual<uint8_t>(0, cm29.dolbyFidelity.l254DmMode);
			Assert::AreEqual<uint8_t>(1, cm29.dolbyFidelity.l254DmVersionIndex);

			const auto selCm29 = DvTrimSelection::Select(cm29.dolby, 300.0, DvFidelity::GamutClass::DciP3, &cm29.dolbyFidelity, DvFidLegacy::On());
			Assert::IsTrue(selCm29.level == DvTrimSelection::Level::L2, L"L254 dm_version_index=1 (CMv2.9) must prefer L2 over L8");
			Assert::IsFalse(selCm29.l8CoveredWorse, L"explicit L254 CMv2.9 preference is not an L8 coverage fallback");

			// Same-input negative control (ignoring L254 picks L8 on the exact same DM):
			const auto selNoL254 = DvTrimSelection::Select(cm29.dolby, 300.0, DvFidelity::GamutClass::DciP3, nullptr, DvFidLegacy::On());
			Assert::IsTrue(selNoL254.level == DvTrimSelection::Level::L8,
				L"negative control: ignoring L254 selects L8 instead of CMv2.9 L2");
			Assert::IsTrue(std::fabs(selCm29.params.base.slope - selNoL254.params.base.slope) > 0.10);

			// CMv4.0 explicit chain (dm_version_index = 2) honors L8:
			const auto cm40 = analyzeWithL254(0, 2);
			Assert::IsTrue(cm40.dolbyFidelity.hasL254 && cm40.dolbyFidelity.l254DmVersionIndex == 2);
			const auto selCm40 = DvTrimSelection::Select(cm40.dolby, 300.0, DvFidelity::GamutClass::DciP3, &cm40.dolbyFidelity, DvFidLegacy::On());
			Assert::IsTrue(selCm40.level == DvTrimSelection::Level::L8, L"L254 dm_version_index=2 (CMv4.0) must select L8");

			// Title-level L254 survives static hold strip; malformed length != 2 is rejected:
			DvFidelity::FrameExtension held = cm29.dolbyFidelity;
			DvFidelity::StripDynamicToStatic(held);
			Assert::IsTrue(held.hasL254 && held.l254DmVersionIndex == 1);
			DvFidelity::FrameExtension badExt{};
			const uint8_t shortPayload[1] = { 0 };
			Assert::IsFalse(DvFidelity::ParseL254Block(shortPayload, 1, badExt));
		}

		// T2.3: Letterboxed 2.39:1 Frame 0 cold-start L5 active-area exclusion in LED APL & peak_detect
		// analysis_crop (vs bar-polluted negative control without L5), member peakDetectScratch lifetime safety,
		// and Original pathway nullptr invariance.
		TEST_METHOD(Tier2L5ColdStartBoundsExcludeLetterboxBarsAndKeepOriginalNull)
		{
			using namespace DvFidelityTier2Support;
			constexpr int kW = 1920, kH = 1080, kBar = 140; // 1920x800 (2.40:1) active image

			DolbyVisionTunnelFrameMetadata dmL5{};
			dmL5.valid = true;
			dmL5.sourceMinPq = 62;
			dmL5.sourceMaxPq = Pq12(4000.0);
			dmL5.hasActiveArea = true;
			dmL5.activeAreaLeft = 0;
			dmL5.activeAreaRight = 0;
			dmL5.activeAreaTop = kBar;
			dmL5.activeAreaBottom = kBar;

			// Frame 0 cold-start: automatic_crop / hdrTrustedPicture has NOT settled yet!
			HdrPeakAnalysisCrop::TrustedPicture coldTrusted{};
			coldTrusted.available = false;

			// 1. ResolveActivePictureBounds + LedDrive::ActivePictureRect on Frame 0 vs bar-polluted negative control:
			int actL = 0, actT = 0, actR = 0, actB = 0;
			const bool hasL5Bounds = DvFidelity::ResolveActivePictureBounds(
				coldTrusted.available, coldTrusted.left, coldTrusted.top, coldTrusted.right, coldTrusted.bottom,
				&dmL5, kW, kH, actL, actT, actR, actB);
			Assert::IsTrue(hasL5Bounds);
			Assert::AreEqual(0, actL);
			Assert::AreEqual(kBar, actT);
			Assert::AreEqual(kW, actR);
			Assert::AreEqual(kH - kBar, actB);

			const LedDrive::MeasurementRect rectWithL5 = LedDrive::ActivePictureRect(
				hasL5Bounds, actL, actT, actR, actB, 0.0, 0.0, kW, kH);
			Assert::AreEqual(0.0, rectWithL5.x0, 1e-9);
			Assert::AreEqual(static_cast<double>(kBar) / kH, rectWithL5.y0, 1e-9);
			Assert::AreEqual(1.0, rectWithL5.x1, 1e-9);
			Assert::AreEqual(static_cast<double>(kH - kBar) / kH, rectWithL5.y1, 1e-9);

			// Same-input bar-polluted negative control (without L5 / Original nullptr):
			int pollL = 0, pollT = 0, pollR = 0, pollB = 0;
			const bool hasNoL5 = DvFidelity::ResolveActivePictureBounds(
				coldTrusted.available, coldTrusted.left, coldTrusted.top, coldTrusted.right, coldTrusted.bottom,
				nullptr, kW, kH, pollL, pollT, pollR, pollB);
			Assert::IsFalse(hasNoL5, L"Original / nullptr dvMetadata must leave untrusted cold-start bounds false");
			const LedDrive::MeasurementRect rectNoL5 = LedDrive::ActivePictureRect(
				hasNoL5, pollL, pollT, pollR, pollB, 0.0, 0.0, kW, kH);
			Assert::AreEqual(0.0, rectNoL5.y0, 0.0);
			Assert::AreEqual(1.0, rectNoL5.y1, 0.0);

			// Integrate APL over a uniform 0.50-level 2.39:1 picture with 0.00 black bars:
			auto integrateMeanApl = [&](const LedDrive::MeasurementRect& r)
			{
				const int yStart = static_cast<int>(std::lround(r.y0 * kH));
				const int yEnd = static_cast<int>(std::lround(r.y1 * kH));
				double sum = 0.0;
				int rows = 0;
				for (int y = yStart; y < yEnd; ++y)
				{
					const bool inActive = y >= kBar && y < (kH - kBar);
					sum += inActive ? 0.50 : 0.0;
					++rows;
				}
				return rows > 0 ? sum / rows : 0.0;
			};
			const double aplWithL5 = integrateMeanApl(rectWithL5);
			const double aplNoL5 = integrateMeanApl(rectNoL5);
			Assert::AreEqual(0.50, aplWithL5, 1e-12, L"L5 cold-start bounds measure exact active-picture APL on Frame 0");
			Assert::IsTrue(aplNoL5 < 0.38, L"negative control: without L5, 2.39:1 bars dilute Frame-0 APL by >25%");

			// 2. DvHostStage::ApplyL5PeakDetectCrop & member peakDetectScratch lifetime safety (zero stack dangling):
			FallbackRegistry reg;
			DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());
			pl_peak_detect_params basePeak = pl_peak_detect_default_params;
			basePeak.smoothing_period = 12.0f;
			basePeak.analysis_crop = {};

			pl_render_params frameParams = pl_render_default_params;
			frameParams.peak_detect_params = &basePeak;

			// Call inside a nested helper scope so any stack-allocated scratch inside ApplyL5PeakDetectCrop would dangle:
			auto applyInInnerScope = [&]()
			{
				stage.ApplyL5PeakDetectCrop(false, 0, 0, 0, 0, &dmL5, kW, kH, frameParams);
			};
			applyInInnerScope();

			Assert::IsNotNull(frameParams.peak_detect_params);
			Assert::IsTrue(frameParams.peak_detect_params != &basePeak,
				L"ApplyL5PeakDetectCrop must point frameParams at member peakDetectScratch without mutating shared basePeak");
			Assert::AreEqual(0.0f, basePeak.analysis_crop.y1, 0.0f, L"shared basePeak remains untouched for next frame");
			Assert::AreEqual(12.0f, frameParams.peak_detect_params->smoothing_period, 0.0f);
			Assert::AreEqual(0.0f, frameParams.peak_detect_params->analysis_crop.x0, 1e-6f);
			Assert::AreEqual(static_cast<float>(kBar) / kH, frameParams.peak_detect_params->analysis_crop.y0, 1e-6f);
			Assert::AreEqual(1.0f, frameParams.peak_detect_params->analysis_crop.x1, 1e-6f);
			Assert::AreEqual(static_cast<float>(kH - kBar) / kH, frameParams.peak_detect_params->analysis_crop.y1, 1e-6f);

			// WAIVER-DVFID-M1: before (9062e1560): with trusted bounds available (16:9 full raster) L5 still tightened the crop
			// (y0 = kBar / kH) on every frame. After: L5 seeds the crop only at cold start; once the trusted (optical) bounds
			// exist they alone decide, so a wrong or stale L5 cannot shrink the peak region for the rest of the title.
			pl_render_params imaxParams = pl_render_default_params;
			imaxParams.peak_detect_params = &basePeak;
			stage.ApplyL5PeakDetectCrop(true, 0, 0, kW, kH, &dmL5, kW, kH, imaxParams);
			Assert::IsTrue(imaxParams.peak_detect_params == &basePeak, L"trusted bounds settled: L5 leaves the peak-detect crop alone");

			// Degenerate L5 (bars >= height) is safely ignored:
			DolbyVisionTunnelFrameMetadata dmDegenerate = dmL5;
			dmDegenerate.activeAreaTop = 600;
			dmDegenerate.activeAreaBottom = 600;
			pl_render_params degParams = pl_render_default_params;
			degParams.peak_detect_params = &basePeak;
			stage.ApplyL5PeakDetectCrop(false, 0, 0, 0, 0, &dmDegenerate, kW, kH, degParams);
			Assert::IsTrue(degParams.peak_detect_params == &basePeak, L"degenerate L5 must not override peak_detect_params");

			// 3. Original pathway invariance: dvMetadata == nullptr leaves peak_detect_params & DynamicDriveFrame untouched:
			pl_render_params origParams = pl_render_default_params;
			origParams.peak_detect_params = &basePeak;
			const DolbyVisionTunnelFrameMetadata* origDmPtr = nullptr; // CoreSegments.inl: (!OriginalPathway() && convertedPayload)
			stage.ApplyL5PeakDetectCrop(false, 0, 0, 0, 0, origDmPtr, kW, kH, origParams);
			Assert::IsTrue(origParams.peak_detect_params == &basePeak);
			Assert::AreEqual(0.0f, origParams.peak_detect_params->analysis_crop.y1, 0.0f);
		}

		// T2.4: L11 whitepoint CCT (6504 + wp*375 K) & CIE 15:2004 daylight locus -> Cam16 referenceWhiteXyz +
		// status line (vs wp == 0 D65 control), AND ResyncExtension::TakeDvPending render-thread relatch on FULL
		// (resets tunnel + stage) vs kSettingsOutput (relatches stage without dropping tunnel lock) vs kContinuity (hold).
		TEST_METHOD(Tier2L11WhitepointDaylightLocusAndVpDvResyncRelatch)
		{
			using namespace DvFidelityTier2Support;
			// 1. L11 whitepoint CCT & CIE 15:2004 daylight locus across codes 0..15 + out-of-range:
			Assert::AreEqual(0, DvFidelity::L11WhitepointCct(0));
			Assert::AreEqual(0, DvFidelity::L11WhitepointCct(16));
			Assert::AreEqual(0, DvFidelity::L11WhitepointCct(255));
			double dummyXyz[3] = {};
			Assert::IsFalse(DvFidelity::L11WhitepointXyz(0, dummyXyz));
			Assert::IsFalse(DvFidelity::L11WhitepointXyz(16, dummyXyz));

			double prevZ = 108.883; // D65 Z at Y=100
			for (uint8_t wp = 1; wp <= 15; ++wp)
			{
				const int cct = DvFidelity::L11WhitepointCct(wp);
				Assert::AreEqual(6504 + static_cast<int>(wp) * 375, cct);
				double xyz[3] = {};
				Assert::IsTrue(DvFidelity::L11WhitepointXyz(wp, xyz));
				Assert::AreEqual(100.0, xyz[1], 1e-12);
				Assert::IsTrue(xyz[2] > prevZ, L"cooler daylight CCT along CIE 15:2004 locus must increase Z monotonically");
				prevZ = xyz[2];
			}

			// End-to-end HDMI tunnel L11 whitepoint=4 (8004 K) -> AppearanceStage::Decide vs wp=0 D65 control:
			DvLoopback::DmFields dmWire = DvLoopback::DmFields::Ipt();
			dmWire.ext.push_back(DvLoopback::Ext::L1(62, Pq12(1000.0), Pq12(100.0)));
			dmWire.ext.push_back(DvLoopback::Ext::Raw(11, { 0x01, 0x14, 0x00, 0x00 })); // content_type=1, reference_mode=1, wp=4
			VideoStateComPtr state = MakeTunnelState();
			VpvDvTunnelSession tunnel;
			tunnel.ApplyFidelity(true);   // R2-FIX-DVFID L2: the sidecar is built only while a switch is on
			tunnel.ApplyResyncRelatch(true);
			std::mutex mtx;
			DvLoopback::PacketHeader hdr{};
			const std::vector<uint8_t> r210 = PackTunnelR210(dmWire, hdr);
			const auto analyzed = tunnel.AnalyzeFrame(mtx, state, VideoFrame(r210.data(), 1, 0, nullptr), nullptr, 1);
			Assert::IsTrue(analyzed.dolby.valid && analyzed.dolby.hasL11 && analyzed.dolby.l11ReferenceMode);
			Assert::AreEqual<uint8_t>(4, analyzed.dolby.l11Whitepoint);

			FallbackRegistry reg;
			DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());
			CustomHookChain::TemplateValues tmpl;
			AppearanceStage::Inputs appD65;
			appD65.on = true;
			appD65.strength = 1.0;
			appD65.screenWhiteNits = 100.0;
			appD65.screenWhiteMeasured = true;
			appD65.honourL11 = true;
			appD65.l11ReferenceMode = true;
			appD65.l11Whitepoint = 0; // D65 control

			AppearanceStage::Inputs app8004 = appD65;
			app8004.l11Whitepoint = analyzed.dolby.l11Whitepoint; // 4 -> 8004 K

			const AppearanceStage::Decision decD65 = stage.PrepareAppearance(appD65, tmpl, 0, nullptr, false);
			const AppearanceStage::Decision dec8004 = stage.PrepareAppearance(app8004, tmpl, 0, nullptr, false);
			Assert::IsTrue(decD65.active && dec8004.active);
			Assert::IsTrue(decD65.status.find("L11 whitepoint") == std::string::npos,
				L"wp == 0 D65 control must not report custom L11 whitepoint");
			Assert::IsTrue(dec8004.status.find("(L11 whitepoint 8004K)") != std::string::npos,
				L"wp == 4 must surface (L11 whitepoint 8004K) on the Appearance status line");
			Assert::IsTrue(std::fabs(dec8004.uniforms.reference.dc[2] - decD65.uniforms.reference.dc[2]) > 0.05f,
				L"8004K L11 reference whitepoint must shift CAT16 blue-channel adaptation gain apr_dc_b");

			// Negative control: honourL11 == false ignores l11Whitepoint == 4 and matches D65 CAT16 reference white:
			AppearanceStage::Inputs appIgnored = app8004;
			appIgnored.honourL11 = false;
			appIgnored.l11ReferenceMode = false;
			AppearanceStage::Inputs appBaseNoL11 = appD65;
			appBaseNoL11.honourL11 = false;
			appBaseNoL11.l11ReferenceMode = false;
			const auto decIgnored = stage.PrepareAppearance(appIgnored, tmpl, 0, nullptr, false);
			const auto decBaseNoL11 = stage.PrepareAppearance(appBaseNoL11, tmpl, 0, nullptr, false);
			Assert::AreEqual(decBaseNoL11.uniforms.reference.dc[2], decIgnored.uniforms.reference.dc[2], 1e-6f,
				L"negative control: appearance_honour_l11 = false must ignore L11 whitepoint");

			// 2. ResyncExtension::TakeDvPending render-thread relatch: FULL vs kSettingsOutput vs kContinuity:
			struct FakeHost
			{
				VpResync::Shadow resync;
				VpResync::Drive resyncDrive;
				Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
			};
			Vpv::Resync::ResyncExtension resyncExt;
			FakeHost host;

			auto applyMode = [&](const char* mode, bool original = false)
			{
				RendererExtension::LifecycleFacts lf{};
				lf.host = &host;
				lf.kind = RendererExtension::Lifecycle::SettingsApplied;
				lf.subject = mode;
				lf.code = original ? 1 : 0;
				resyncExt.OnLifecycle(lf);
			};
			auto enqueueAndSeal = [&](int64_t seq, int64_t gen = 1)
			{
				RendererExtension::IngressContext ic{};
				ic.host = &host;
				ic.seq = seq;
				ic.queueGeneration = gen;
				ic.stateKey = 0x2000;
				ic.formatKey = 9;
				ic.frameCounter = seq;
				ic.timestamp = seq * 1001;
				ic.ticksPerSecond = 24000;
				ic.measuredRateHz = 23.976;
				resyncExt.OnIngress(ic);

				RendererExtension::FrameContext fc{};
				fc.host = &host;
				fc.phase = RendererExtension::FramePhase::Begin;
				fc.seq = seq;
				Assert::IsFalse(resyncExt.OnFrame(fc));
			};

			applyMode("on", false);
			// WAIVER-DVFID-L4: before (9062e1560) the relatch was always wired; after, only with dv_resync_relatch on (the host
			// calls SetDvRelatchWired per frame; off = the base's "(relatch not wired in this build)").
			Vpv::Resync::ResyncExtension::SetDvRelatchWired(&host, true);
			enqueueAndSeal(1, 1);

			// Verify status text no longer carries "(relatch not wired in this build)":
			{
				std::vector<std::string> lines;
				RendererExtension::Context ctx{};
				ctx.host = &host;
				resyncExt.OnStatus(ctx, RendererExtension::StatusKind::Lines, lines, nullptr, nullptr);
				bool foundEvents = false;
				for (const std::string& l : lines)
				{
					Assert::IsTrue(l.find("relatch not wired in this build") == std::string::npos,
						L"status line must not say relatch not wired in this build");
					if (l.find("dv-metadata reader:") != std::string::npos)
						foundEvents = true;
				}
				Assert::IsTrue(foundEvents, L"resync_events line must include dv-metadata reader status");
			}
			const auto initGenPending = Vpv::Resync::ResyncExtension::TakeDvPending(&host);
			Assert::IsTrue(initGenPending.relatch, L"initial queueGeneration=1 frame stamps start-of-stream FULL");
			enqueueAndSeal(2, 1);
			const auto steadyPending = Vpv::Resync::ResyncExtension::TakeDvPending(&host);
			Assert::IsFalse(steadyPending.relatch || steadyPending.hold, L"steady-state frame must not trigger spurious relatch");

			// Helper mirroring CoreSegments.inl render-thread consumer (render thread relatches DvHostStage only;
			// conversion-thread VpvDvTunnelSession resets DM on queueGeneration changes without mid-prefill wipes):
			int stageRelatchCalls = 0;
			int fullRelatchCalls = 0;
			auto runHostDvPendingStep = [&](DvHostStage& stg)
			{
				const VpDvResync::Reader::Pending p = Vpv::Resync::ResyncExtension::TakeDvPending(&host);
				if (p.relatch)
				{
					const bool fullRelatch = (p.counters & VpIndicator::Bit(VpIndicator::kFull)) != 0;
					if (fullRelatch)
						++fullRelatchCalls;
					++stageRelatchCalls;
					stg.OnDvResyncRelatch(nullptr);
				}
				return p;
			};

			// Warm up DvHostStage state (authoritative L1 + overridden ColorMapSwitch):
			pl_frame dvImg{};
			dvImg.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			dvImg.color = pl_color_space_hdr10;
			pl_frame target{};
			target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
			target.color.transfer = PL_COLOR_TRC_PQ;
			target.color.hdr.max_luma = 100.0f;
			pl_color_map_params cmp = pl_color_map_default_params;
			cmp.metadata = PL_HDR_METADATA_HDR10;
			DvFidelity::FrameExtension cutExt{};
			cutExt.sceneRefreshFlag = true;
			DvFidLegacy::Frame(stage, dvImg, &analyzed.dolby, &cutExt, true, true, 2, nullptr);
			bool tw = false;
			DvHostStage::ParameterList tp;
			VideoState vstate;
			const std::string dolbyMode = "dolby_style", curve = "spline", folder;
			stage.PrepareToneAndTrims({ dolbyMode, false, curve, folder, true, dvImg, target,
				&analyzed.dolby, 2.4, vstate, nullptr, 2, true, nullptr, &cutExt }, cmp, tmpl, tw, tp);
			Assert::IsTrue(stage.HasAuthoritativeDvL1() && stage.LastFrameSceneRefresh());

			// (a) Continuity-only minor event -> Hold (neither tunnel lock nor DvHostStage is reset!):
			Assert::IsNotNull(host.resync.GetIndicator().get());
			host.resync.GetIndicator()->Advance(VpIndicator::kContinuity, VpResync::Cause::GapOther, 3);
			enqueueAndSeal(3, 1);
			const auto pHold = runHostDvPendingStep(stage);
			Assert::IsTrue(!pHold.relatch && pHold.hold && pHold.holds == 1);
			Assert::AreEqual(0, stageRelatchCalls, L"continuity-only slip must hold without relatching stage");
			Assert::AreEqual(0, fullRelatchCalls, L"continuity-only slip must not trigger FULL relatch");
			Assert::IsTrue(stage.HasAuthoritativeDvL1(), L"continuity-only slip must keep DvHostStage latched");

			// Verify tunnel still holds its active DM across a no_md continuation frame in generation 1:
			DvLoopback::PacketHeader hdrNoMd{};
			hdrNoMd.noMetadata = true;
			const std::vector<uint8_t> noMdBytes = PackTunnelR210(dmWire, hdrNoMd);
			Assert::IsTrue(tunnel.AnalyzeFrame(mtx, state, VideoFrame(noMdBytes.data(), 2, 0, nullptr), nullptr, 1).dolby.valid,
				L"tunnel lock remains intact across continuity hold");

			// (b) kSettingsOutput -> Relatch stage curve/switches WITHOUT dropping tunnel lock!
			host.resync.GetIndicator()->Advance(VpIndicator::kSettingsOutput, VpResync::Cause::None, 4);
			enqueueAndSeal(4, 1);
			const auto pSettings = runHostDvPendingStep(stage);
			Assert::IsTrue(pSettings.relatch && (pSettings.counters & VpIndicator::Bit(VpIndicator::kSettingsOutput)) != 0);
			Assert::IsTrue((pSettings.counters & VpIndicator::Bit(VpIndicator::kFull)) == 0);
			Assert::AreEqual(1, stageRelatchCalls, L"kSettingsOutput must relatch DvHostStage");
			Assert::AreEqual(0, fullRelatchCalls, L"kSettingsOutput must relatch curve without FULL tunnel reset");
			Assert::IsFalse(stage.HasAuthoritativeDvL1(), L"OnDvResyncRelatch clears stale authoritativeDvL1");
			Assert::IsFalse(stage.LastFrameSceneRefresh(), L"OnDvResyncRelatch clears stale lastFrameSceneRefresh");
			Assert::IsTrue(tunnel.AnalyzeFrame(mtx, state, VideoFrame(noMdBytes.data(), 3, 0, nullptr), nullptr, 1).dolby.valid,
				L"tunnel session retains active DM across kSettingsOutput relatch");

			// (c) FULL resync (QueueEvent::Flush generation 2) -> relatches DvHostStage on render thread AND
			// resets tunnel DM on conversion thread at generation boundary 1 -> 2!
			DvFidLegacy::Frame(stage, dvImg, &analyzed.dolby, &cutExt, true, true, 4, nullptr);
			Assert::IsTrue(stage.HasAuthoritativeDvL1());
			RendererExtension::QueueFacts qf{};
			qf.host = &host;
			qf.kind = RendererExtension::QueueEvent::Flush;
			qf.generation = 2;
			qf.frames = 32;
			qf.text = "hdmi mode change";
			resyncExt.OnQueue(qf);
			enqueueAndSeal(5, 2);
			const auto pFull = runHostDvPendingStep(stage);
			Assert::IsTrue(pFull.relatch && (pFull.counters & VpIndicator::Bit(VpIndicator::kFull)) != 0);
			Assert::AreEqual(1, fullRelatchCalls, L"FULL resync must report kFull relatch on render thread");
			Assert::IsFalse(stage.HasAuthoritativeDvL1(), L"FULL resync must relatch DvHostStage");
			Assert::IsFalse(tunnel.AnalyzeFrame(mtx, state, VideoFrame(noMdBytes.data(), 4, 0, nullptr), nullptr, 2).dolby.valid,
				L"after generation 1 -> 2 conversion-thread DM reset, a no_md packet without fresh DM has no retained metadata");

			// (d) Negative control: Shadow / Original modes never emit TakeDvPending actions:
			applyMode("shadow", false);
			host.resync.GetIndicator()->Advance(VpIndicator::kFull, VpResync::Cause::QueueGenerationOther, 6);
			enqueueAndSeal(6, 2);
			const auto pShadow = Vpv::Resync::ResyncExtension::TakeDvPending(&host);
			Assert::IsFalse(pShadow.relatch || pShadow.hold, L"negative control: shadow mode never drives TakeDvPending");
		}

		// Seg-01 NEW-01 regression + negative controls:
		// Conversion thread prefills frames 1..5 (frame 1 full DM, frames 2..6 noMetadata=true) BEFORE frame 1
		// seals on the render thread (stamping start-of-stream Cause::Start kFull). Render thread must NOT wipe
		// VpvDvTunnelSession mid-prefill; frame 6 must retain valid DM, frames 2..5 must succeed in UnpackPicture
		// (even after a later generation-2 DM/state transition), and an unprotected session calling Reset() at
		// frame-1 seal must fail both checks on the exact same inputs.
		TEST_METHOD(PrefillAheadOfRenderSealKeepsTunnelDmAndCpuUnpackAlive)
		{
			using namespace DvFidelityTier2Support;
			DvLoopback::DmFields dmWire = DvLoopback::DmFields::Ipt();
			dmWire.ext.push_back(DvLoopback::Ext::L1(62, Pq12(1000.0), Pq12(100.0)));
			dmWire.ext.push_back(DvLoopback::Ext::Raw(11, { 0x01, 0x14, 0x00, 0x00 }));
			VideoStateComPtr state = MakeTunnelState();
			DvLoopback::PacketHeader hdrFull{};
			const std::vector<uint8_t> frame1Bytes = PackTunnelR210(dmWire, hdrFull);
			DvLoopback::PacketHeader hdrNoMd{};
			hdrNoMd.noMetadata = true;
			const std::vector<uint8_t> noMdBytes = PackTunnelR210(dmWire, hdrNoMd);

			std::mutex mtx;
			VpvDvTunnelSession refSession;
			std::vector<BYTE> expectedPixels;
			// Prime refSession with frame 1's full DM so frame 2's noMetadata packet unpacks as PICTURE (not BLACK):
			Assert::IsTrue(refSession.AnalyzeFrame(mtx, state, VideoFrame(frame1Bytes.data(), 1, 0, nullptr), nullptr, 1).dolby.valid);
			const auto refFmt = refSession.FormatFrame(mtx, state, VideoFrame(noMdBytes.data(), 2, 0, nullptr), expectedPixels, nullptr, 1);
			Assert::IsTrue(refFmt.contract.IsValid() && refFmt.dolby.valid);
			Assert::IsFalse(expectedPixels.empty());

			// Set up real ResyncExtension host with resync_event=on + dv_resync_relatch=on:
			struct FakeHost
			{
				VpResync::Shadow resync;
				VpResync::Drive resyncDrive;
				Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
			};
			Vpv::Resync::ResyncExtension resyncExt;
			FakeHost host;
			RendererExtension::LifecycleFacts lf{};
			lf.host = &host;
			lf.kind = RendererExtension::Lifecycle::SettingsApplied;
			lf.subject = "on";
			lf.code = 0;
			resyncExt.OnLifecycle(lf);
			Vpv::Resync::ResyncExtension::SetDvRelatchWired(&host, true);

			FallbackRegistry reg;
			DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());
			VpvDvTunnelSession tunnel;
			tunnel.ApplyFidelity(true);
			tunnel.ApplyResyncRelatch(true);

			// Conversion thread prefills frames 1..5 in generation 1 BEFORE frame 1 seals on render thread:
			std::vector<bool> prefillHighAligned(5, false);
			for (int64_t seq = 1; seq <= 5; ++seq)
			{
				RendererExtension::IngressContext ic{};
				ic.host = &host;
				ic.seq = seq;
				ic.queueGeneration = 1;
				ic.stateKey = 0x2000;
				ic.formatKey = 9;
				ic.frameCounter = seq;
				ic.timestamp = seq * 1001;
				ic.ticksPerSecond = 24000;
				ic.measuredRateHz = 23.976;
				resyncExt.OnIngress(ic);

				const std::vector<uint8_t>& bytes = (seq == 1) ? frame1Bytes : noMdBytes;
				const auto out = tunnel.AnalyzeFrame(mtx, state, VideoFrame(bytes.data(), static_cast<uint64_t>(seq), 0, nullptr), nullptr, 1);
				Assert::IsTrue(out.result == VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
				Assert::IsTrue(out.dolby.valid && out.dolby.hasL11 && out.dolby.l11Whitepoint == 4,
					L"prefill frames 1..5 must latch and retain valid DM");
				prefillHighAligned[static_cast<size_t>(seq - 1)] = out.highAligned;
			}

			// Render thread now seals frame 1 (Cause::Start kFull) and runs fixed CoreSegments.inl logic
			// (relatches DvHostStage only; does NOT wipe conversion-thread VpvDvTunnelSession):
			RendererExtension::FrameContext fc{};
			fc.host = &host;
			fc.phase = RendererExtension::FramePhase::Begin;
			fc.seq = 1;
			Assert::IsFalse(resyncExt.OnFrame(fc));
			const auto startPending = Vpv::Resync::ResyncExtension::TakeDvPending(&host);
			Assert::IsTrue(startPending.relatch && (startPending.counters & VpIndicator::Bit(VpIndicator::kFull)) != 0,
				L"premise: frame 1 seal fires Cause::Start kFull");
			stage.OnDvResyncRelatch(nullptr);

			// Frame 6 (noMetadata=true, still generation 1) analyzed AFTER frame 1 sealed must retain valid DM:
			const auto frame6 = tunnel.AnalyzeFrame(mtx, state, VideoFrame(noMdBytes.data(), 6, 0, nullptr), nullptr, 1);
			Assert::IsTrue(frame6.result == VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
			Assert::IsTrue(frame6.dolby.valid && frame6.dolby.hasL11 && frame6.dolby.l11Whitepoint == 4,
				L"NEW-01: frame 6 noMetadata continuation after frame-1 Start kFull seal must retain valid DM");

			// Already-queued frames 2..5 taking CPU fallback UnpackPicture must all succeed and match FormatFrame bit-for-bit:
			for (size_t idx = 1; idx < 5; ++idx)
			{
				std::vector<BYTE> unpacked;
				Assert::IsTrue(tunnel.UnpackPicture(mtx, noMdBytes.data(), VideoFrameEncoding::R210,
					static_cast<size_t>(state->BytesPerRow()), static_cast<int>(kTunnelW), static_cast<int>(kTunnelH),
					prefillHighAligned[idx], unpacked),
					L"NEW-01: prefilled dvTunnelRaw frames 2..5 must succeed in UnpackPicture after frame-1 seal");
				Assert::IsTrue(unpacked == expectedPixels, L"UnpackPicture output must match FormatFrame bit-for-bit");
			}

			// Generation 2 arrives on conversion thread with the SAME VideoState: generationChanged alone must
			// wipe stale gen-1 DM so a gen-2 noMetadata packet without fresh DM has !dolby.valid:
			const auto gen2Out = tunnel.AnalyzeFrame(mtx, state, VideoFrame(noMdBytes.data(), 7, 0, nullptr), nullptr, 2);
			Assert::IsFalse(gen2Out.dolby.valid,
				L"NEW-01: generation 2 transition on conversion thread must wipe stale gen-1 DM even with unchanged VideoState");

			// Generation 3 changes VideoState raster (320x100, DisplayMode requires >= 100x100): already-queued
			// gen-1 640x120 dvTunnelRaw frames STILL unpack cleanly via explicit geometry without depending on m_state->videoState!
			VideoStateComPtr stateGen3 = new VideoState();
			stateGen3->valid = true;
			stateGen3->displayMode = std::make_shared<DisplayMode>(320, 100, false, 24000, 1001);
			stateGen3->videoFrameEncoding = VideoFrameEncoding::R210;
			stateGen3->dolbyVisionTunnel = true;
			std::vector<uint8_t> blankGen3(static_cast<size_t>(stateGen3->BytesPerRow()) * 100u, 0u);
			const auto gen3Out = tunnel.AnalyzeFrame(mtx, stateGen3, VideoFrame(blankGen3.data(), 8, 0, nullptr), nullptr, 3);
			Assert::IsFalse(gen3Out.dolby.valid);
			std::vector<BYTE> postGen3Unpack;
			Assert::IsTrue(tunnel.UnpackPicture(mtx, noMdBytes.data(), VideoFrameEncoding::R210,
				static_cast<size_t>(state->BytesPerRow()), static_cast<int>(kTunnelW), static_cast<int>(kTunnelH),
				prefillHighAligned[1], postGen3Unpack),
				L"NEW-01: already-queued gen-1 dvTunnelRaw frame must still unpack after gen-2/3 DM and state transitions");
			Assert::IsTrue(postGen3Unpack == expectedPixels);

			// In-test negative control: calling the old render-thread Reset(mtx) at frame-1 seal breaks BOTH
			// frame 6 DM continuity AND in-flight frame 2..5 UnpackPicture on the exact same prefill inputs:
			VpvDvTunnelSession oldBuggyTunnel;
			oldBuggyTunnel.ApplyFidelity(true);
			oldBuggyTunnel.ApplyResyncRelatch(true);
			for (int64_t seq = 1; seq <= 5; ++seq)
			{
				const std::vector<uint8_t>& bytes = (seq == 1) ? frame1Bytes : noMdBytes;
				const auto out = oldBuggyTunnel.AnalyzeFrame(mtx, state, VideoFrame(bytes.data(), static_cast<uint64_t>(seq), 0, nullptr), nullptr, 1);
				Assert::IsTrue(out.dolby.valid);
			}
			oldBuggyTunnel.Reset(mtx);   // old buggy CoreSegments.inl render-thread call at frame-1 Start kFull
			std::vector<BYTE> failedUnpack;
			Assert::IsFalse(oldBuggyTunnel.UnpackPicture(mtx, noMdBytes.data(), VideoFrameEncoding::R210,
				static_cast<size_t>(state->BytesPerRow()), static_cast<int>(kTunnelW), static_cast<int>(kTunnelH),
				prefillHighAligned[1], failedUnpack),
				L"negative control: old render-thread Reset() breaks in-flight UnpackPicture");
			const auto brokenFrame6 = oldBuggyTunnel.AnalyzeFrame(mtx, state, VideoFrame(noMdBytes.data(), 6, 0, nullptr), nullptr, 1);
			Assert::IsFalse(brokenFrame6.dolby.valid,
				L"negative control: old render-thread Reset() wipes DM so frame 6 noMetadata fails with !dolby.valid");
		}

		// Seg-01 NEW-02 regression + negative controls:
		// 1. Enabling dv_resync_relatch (SetDvRelatchWired false -> true) mid-stream must NOT fire an ancient
		//    unconsumed seq=1 Start kFull.
		// 2. Switching resync_event on -> shadow -> on must NOT resurrect an unconsumed DV pending mask from
		//    before leaving Driving().
		TEST_METHOD(DvPendingClearedOnModeSwitchAndMidStreamRelatchEnable)
		{
			struct FakeHost
			{
				VpResync::Shadow resync;
				VpResync::Drive resyncDrive;
				Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
			};
			Vpv::Resync::ResyncExtension resyncExt;
			FakeHost host;
			auto applyMode = [&](const char* mode)
			{
				RendererExtension::LifecycleFacts lf{};
				lf.host = &host;
				lf.kind = RendererExtension::Lifecycle::SettingsApplied;
				lf.subject = mode;
				lf.code = 0;
				resyncExt.OnLifecycle(lf);
			};
			auto enqueueAndSeal = [&](int64_t seq, int64_t gen)
			{
				RendererExtension::IngressContext ic{};
				ic.host = &host;
				ic.seq = seq;
				ic.queueGeneration = gen;
				ic.stateKey = 0x2000;
				ic.formatKey = 9;
				ic.frameCounter = seq;
				ic.timestamp = seq * 1001;
				ic.ticksPerSecond = 24000;
				ic.measuredRateHz = 23.976;
				resyncExt.OnIngress(ic);
				RendererExtension::FrameContext fc{};
				fc.host = &host;
				fc.phase = RendererExtension::FramePhase::Begin;
				fc.seq = seq;
				Assert::IsFalse(resyncExt.OnFrame(fc));
			};

			// 1. resync_event=on while dv_resync_relatch=off (default): seq=1 Start FULL seals without TakeDvPending.
			applyMode("on");
			enqueueAndSeal(1, 1);
			enqueueAndSeal(2, 1);
			enqueueAndSeal(3, 1);
			// Live mid-stream enable of dv_resync_relatch (false -> true) must discard the stale seq=1 Start FULL:
			Vpv::Resync::ResyncExtension::SetDvRelatchWired(&host, true);
			const auto afterLiveEnable = Vpv::Resync::ResyncExtension::TakeDvPending(&host);
			Assert::IsFalse(afterLiveEnable.relatch || afterLiveEnable.hold,
				L"NEW-02: mid-stream SetDvRelatchWired(true) must not fire ancient seq=1 Start kFull");

			// Negative control 1: a fresh FULL resync AFTER enabling dv_resync_relatch MUST fire normally.
			RendererExtension::QueueFacts qf2{};
			qf2.host = &host;
			qf2.kind = RendererExtension::QueueEvent::Flush;
			qf2.generation = 2;
			qf2.frames = 32;
			qf2.text = "live flush";
			resyncExt.OnQueue(qf2);
			enqueueAndSeal(4, 2);
			const auto postEnableFull = Vpv::Resync::ResyncExtension::TakeDvPending(&host);
			Assert::IsTrue(postEnableFull.relatch && (postEnableFull.counters & VpIndicator::Bit(VpIndicator::kFull)) != 0,
				L"negative control: post-enable FULL resync must still be delivered");
			Assert::AreEqual<uint64_t>(4u, postEnableFull.seq);

			// 2. Latch an unconsumed FULL while Driving(), leave to shadow, return to on: stale pending must be gone.
			RendererExtension::QueueFacts qf3{};
			qf3.host = &host;
			qf3.kind = RendererExtension::QueueEvent::Flush;
			qf3.generation = 3;
			qf3.frames = 32;
			qf3.text = "pre-shadow flush";
			resyncExt.OnQueue(qf3);
			enqueueAndSeal(5, 3);
			// Intentionally do NOT take pending before leaving Driving().
			applyMode("shadow");
			applyMode("on");
			const auto afterModeBounce = Vpv::Resync::ResyncExtension::TakeDvPending(&host);
			Assert::IsFalse(afterModeBounce.relatch || afterModeBounce.hold,
				L"NEW-02: on -> shadow -> on must clear unconsumed DV pending mask");

			// Negative control 2: a fresh FULL sealed after returning to `on` MUST fire normally.
			RendererExtension::QueueFacts qf4{};
			qf4.host = &host;
			qf4.kind = RendererExtension::QueueEvent::Flush;
			qf4.generation = 4;
			qf4.frames = 32;
			qf4.text = "post-return flush";
			resyncExt.OnQueue(qf4);
			enqueueAndSeal(6, 4);
			const auto postReturnFull = Vpv::Resync::ResyncExtension::TakeDvPending(&host);
			Assert::IsTrue(postReturnFull.relatch && (postReturnFull.counters & VpIndicator::Bit(VpIndicator::kFull)) != 0,
				L"negative control: fresh FULL after returning to on must still be delivered");
			Assert::AreEqual<uint64_t>(6u, postReturnFull.seq);

			// 3. Audit #671 MEDIUM-01: same-frame transitions (R12B -> R210 kFull, dv_display_mapping original -> vp
			//    kSettingsOutput) seal frame N BEFORE CoreSegments.inl calls SetDvRelatchWired(true) + TakeDvPending();
			//    SetDvRelatchWired(false -> true) must preserve same-frame (seq == lastSealedSeq) events while still
			//    discarding stale events from earlier frames (seq < lastSealedSeq).
			// (3a) Same-frame R12B -> R210 format-switch kFull on frame 7:
			Vpv::Resync::ResyncExtension::SetDvRelatchWired(&host, false);
			(void)Vpv::Resync::ResyncExtension::TakeDvPending(&host);
			RendererExtension::QueueFacts qf5{};
			qf5.host = &host;
			qf5.kind = RendererExtension::QueueEvent::Flush;
			qf5.generation = 5;
			qf5.frames = 32;
			qf5.text = "r12b to r210 switch";
			resyncExt.OnQueue(qf5);
			enqueueAndSeal(7, 5);
			Vpv::Resync::ResyncExtension::SetDvRelatchWired(&host, true);
			const auto sameFrameFull = Vpv::Resync::ResyncExtension::TakeDvPending(&host);
			Assert::IsTrue(sameFrameFull.relatch && (sameFrameFull.counters & VpIndicator::Bit(VpIndicator::kFull)) != 0,
				L"MEDIUM-01: same-frame R12B -> R210 kFull must NOT be swallowed by SetDvRelatchWired(true)");
			Assert::AreEqual<uint64_t>(7u, sameFrameFull.seq);

			// (3b) Same-frame dv_display_mapping original -> vp kSettingsOutput on frame 9:
			Vpv::Resync::ResyncExtension::SetDvRelatchWired(&host, false);
			enqueueAndSeal(8, 5);
			(void)Vpv::Resync::ResyncExtension::TakeDvPending(&host);
			Assert::IsNotNull(host.resync.GetIndicator().get());
			host.resync.GetIndicator()->Advance(VpIndicator::kSettingsOutput, VpResync::Cause::None, 9);
			enqueueAndSeal(9, 5);
			Vpv::Resync::ResyncExtension::SetDvRelatchWired(&host, true);
			const auto sameFrameSettings = Vpv::Resync::ResyncExtension::TakeDvPending(&host);
			Assert::IsTrue(sameFrameSettings.relatch && (sameFrameSettings.counters & VpIndicator::Bit(VpIndicator::kSettingsOutput)) != 0,
				L"MEDIUM-01: same-frame original -> vp kSettingsOutput must NOT be swallowed by SetDvRelatchWired(true)");
			Assert::AreEqual<uint64_t>(9u, sameFrameSettings.seq);

			// (3c) Negative control: an older unconsumed event (seq=10) followed by steady frame 11 (seq < lastSealedSeq)
			//      IS still discarded when SetDvRelatchWired transitions false -> true on frame 11:
			Vpv::Resync::ResyncExtension::SetDvRelatchWired(&host, false);
			host.resync.GetIndicator()->Advance(VpIndicator::kSettingsOutput, VpResync::Cause::None, 10);
			enqueueAndSeal(10, 5);   // intentionally not drained
			enqueueAndSeal(11, 5);
			Vpv::Resync::ResyncExtension::SetDvRelatchWired(&host, true);
			const auto staleEarlierFrame = Vpv::Resync::ResyncExtension::TakeDvPending(&host);
			Assert::IsFalse(staleEarlierFrame.relatch || staleEarlierFrame.hold,
				L"negative control: stale earlier-frame pending (seq 10 < lastSealedSeq 11) must still be discarded");
		}
	};

	// =========================================================================
	// Headless WARP + Live Hardware GPU Parity, DeltaE_ITP & 4K Timing Suite
	// =========================================================================
	TEST_CLASS(DvFidelityTier2GpuTests)
	{
	private:
		struct BundledShaderHook
		{
			CustomHookChain::Chain chain;
			const pl_hook* hook = nullptr;

			BundledShaderHook(TargetLutGpuFixture& fixture, const char* ruleName, const char* filename)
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
				rule.name = ruleName;
				rule.filename = filename;
				chain.Configure({ rule });
				CustomHookChain::TemplateValues tv;
				tv.outputWidth = tv.outputHeight = 64;
				chain.Ensure(tv);
				std::vector<const pl_hook*> hooks;
				chain.Collect(false, hooks);
				Assert::AreEqual<size_t>(1, hooks.size(), L"failed to compile bundled shader");
				hook = hooks[0];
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

		static void ConfigureTrimsShader(
			const pl_hook* hook,
			const DvTrimSelection::ExtParams& extParams,
			enum pl_color_primaries plPrim,
			const DvFidelity::RawPrimaries& rawPrim,
			bool pqSignal,
			double peakNits,
			double gamma,
			const DvFidelity::ToneCurveParams& tc,
			bool ictcpHue)
		{
			(void)plPrim;
			DvHostStage::ParameterList list;
			DvTrimSelection::AppendShaderParameters(extParams, list);
			pl_raw_primaries rpLocal{};
			rpLocal.red = { static_cast<float>(rawPrim.rx), static_cast<float>(rawPrim.ry) };
			rpLocal.green = { static_cast<float>(rawPrim.gx), static_cast<float>(rawPrim.gy) };
			rpLocal.blue = { static_cast<float>(rawPrim.bx), static_cast<float>(rawPrim.by) };
			rpLocal.white = { static_cast<float>(rawPrim.wx), static_cast<float>(rawPrim.wy) };
			const auto ictcpParams = DvDolbyStyle::ShaderParameters(true, &rpLocal);
			list.insert(list.end(), ictcpParams.begin(), ictcpParams.end());
			double kr = 0.0, kg = 0.0, kb = 0.0;
			const double r[2] = { rawPrim.rx, rawPrim.ry }, g[2] = { rawPrim.gx, rawPrim.gy };
			const double b[2] = { rawPrim.bx, rawPrim.by }, w[2] = { rawPrim.wx, rawPrim.wy };
			DolbyVisionTrims::LuminanceWeights(r, g, b, w, kr, kg, kb);
			list.push_back({ "dv_signal_pq", pqSignal ? 1.0 : 0.0 });
			list.push_back({ "dv_gamma", gamma });
			list.push_back({ "dv_trc_kind", 0.0 });
			list.push_back({ "dv_trc_param", 0.0 });
			list.push_back({ "dv_peak_nits", peakNits });
			list.push_back({ "dv_peak_pq", DvMath::PqFromNits(peakNits) });
			list.push_back({ "dv_near_black_nits", DvMath::NitsFromPq(DolbyVisionTrims::kNearBlackPq) });
			list.push_back({ "dv_kr", kr });
			list.push_back({ "dv_kb", kb });
			DvHostFidelity::AppendToneCurveParams(tc, list);
			list.push_back({ "dv_hue_ictcp", ictcpHue ? 1.0 : 0.0 });
			for (const auto& kv : list)
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, kv.first, kv.second));
		}

		// IEEE-754 binary16 (rgba16f) helpers: libplacebo 7.360 (Standard, without output_fbo_float32 / fbo_float32)
		// renders PREOUTPUT into a D3D11 R16G16B16A16_FLOAT FBO (D3D11 §3.2.3.2 specifies RTZ truncation <= 1 binary16 ULP
		// = 2^(e-11)), whereas Beta (388) renders into rgba32f (< 0.05 10-bit code).
		static double RoundToFp16(double x)
		{
			if (x == 0.0)
				return 0.0;
			int e = 0;
			const double m = std::frexp(x, &e);
			return std::ldexp(std::round(m * 2048.0) / 2048.0, e);
		}

		static double TruncToFp16(double x)
		{
			if (x == 0.0)
				return 0.0;
			int e = 0;
			const double m = std::frexp(x, &e);
			return std::ldexp(std::trunc(m * 2048.0) / 2048.0, e);
		}

		static double Fp16Ulp(double x)
		{
			const double ax = std::fabs(x);
			if (ax == 0.0)
				return std::ldexp(1.0, -24);
			int e = 0;
			(void)std::frexp(ax, &e);
			return std::ldexp(1.0, e - 11);
		}

		static double PreOutputHookInput(double x)
		{
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
			return x;
#else
			return TruncToFp16(x);
#endif
		}

		static double ExpectedPreOutputFbo(double cpuVal)
		{
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
			return cpuVal;
#else
			return TruncToFp16(cpuVal);
#endif
		}

		static void AssertCpuGpuParity10Bit(double gpuVal, double cpuVal, const wchar_t* label)
		{
			const double errCodes = std::fabs(gpuVal - cpuVal) * 1023.0;
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
			Assert::IsTrue(errCodes < 0.05,
				(std::wstring(label) + L" [err10b=" + std::to_wstring(errCodes) +
					L", gpu=" + std::to_wstring(gpuVal) + L", cpu=" + std::to_wstring(cpuVal) + L"]").c_str());
#else
			const double fullUlpCodes = Fp16Ulp(cpuVal) * 1023.0;
			Assert::IsTrue(errCodes < fullUlpCodes + 0.05,
				(std::wstring(label) + L" [err10b=" + std::to_wstring(errCodes) +
					L", ulp10b=" + std::to_wstring(fullUlpCodes) +
					L", gpu=" + std::to_wstring(gpuVal) + L", cpu=" + std::to_wstring(cpuVal) + L"]").c_str());
#endif
		}

#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
		static constexpr double kMaxShaderFboDeJnd = 0.05;
#else
		static constexpr double kMaxShaderFboDeJnd = 0.65; // D3D11 R16G16B16A16_FLOAT RTZ <= 1 binary16 ULP (~0.50 10-bit PQ code)
#endif

	public:
		// T2.1 GPU Parity + Formal DeltaE_ITP: neutral-luma chroma_weight (I_out / I_source) matches
		// CPU ApplyPixelIctcp within <0.05 10-bit code, pre-T2 neutral-luma I2/I1==1.0 negative control
		// is a 0.0-change no-op, and BTB/WTW pass unclamped through GPU DV trims.glsl!
		BEGIN_TEST_METHOD_ATTRIBUTE(Tier2GpuInLoopChromaWeightParityAndBtbWtwPassthrough)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Tier2GpuInLoopChromaWeightParityAndBtbWtwPassthrough)
		{
			using namespace DvFidelityTier2Support;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"TargetLutGpuFixture::Create failed");
			BundledShaderHook trimsShader(fixture, "dv_trims", "DV trims.glsl");

			const DvFidelity::RawPrimaries p3 = PrimariesP3D65();
			const double peakNits = 100.0;
			const DvDolbyStyle::Curve dmCurve = DvDolbyStyle::Build(
				DvMath::PqFromNits(0.005), DvMath::PqFromNits(80.0), DvMath::PqFromNits(4000.0),
				DvMath::PqFromNits(0.005), DvMath::PqFromNits(peakNits));
			const DvDolbyStyle::IctcpSignal cpuSig = MakePqIctcpSignal(peakNits, p3);

			// 4 compressed bright chromatic highlights (mapped into 100-nit P3 target range):
			const double patchesNits[4][3] = {
				{ 88.0, 44.0, 20.0 }, // bright warm amber highlight (~2200-nit source)
				{ 30.0, 86.0, 42.0 }, // bright emerald highlight (~2000-nit source)
				{ 36.0, 46.0, 90.0 }, // bright sky/cobalt highlight (~2500-nit source)
				{ 84.0, 32.0, 78.0 }, // bright magenta neon highlight (~1900-nit source)
			};
			std::vector<std::array<float, 3>> grid(4);
			for (int i = 0; i < 4; ++i)
			{
				grid[static_cast<size_t>(i)] = { {
					static_cast<float>(RoundToFp16(DvMath::PqFromNits(patchesNits[i][0]))),
					static_cast<float>(RoundToFp16(DvMath::PqFromNits(patchesNits[i][1]))),
					static_cast<float>(RoundToFp16(DvMath::PqFromNits(patchesNits[i][2]))),
				} };
			}

			pl_frame f{};
			f.repr.sys = PL_COLOR_SYSTEM_RGB;
			f.repr.levels = PL_COLOR_LEVELS_FULL;
			f.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
			f.color.transfer = PL_COLOR_TRC_PQ;

			pl_render_params rp = pl_render_fast_params;
			rp.dither_params = nullptr;
			rp.error_diffusion = nullptr;
			rp.peak_detect_params = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
			rp.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
			rp.output_fbo_float32 = true;
#endif
			rp.hooks = &trimsShader.hook;
			rp.num_hooks = 1;

			// Neutral baseline (cw = 0):
			ConfigureTrimsShader(trimsShader.hook, DvTrimSelection::ExtParams(), PL_COLOR_PRIM_DISPLAY_P3, p3,
				true, peakNits, 2.4, dmCurve.ToToneCurveParams(), true);
			const auto gpuNeutral = RenderGrid(fixture, f, f, rp, grid, 2, 2);

			const double cwSweep[4] = { -0.45, -0.25, +0.25, +0.45 };
			double worstCpuGpu10BitCodes = 0.0;
			double worstCpuGpuDe = 0.0;
			double preT2NoOpErrorDe = 0.0;
			double preT2MaxChangeCodes = 0.0;

			for (double cw : cwSweep)
			{
				DvTrimSelection::ExtParams p;
				p.base.chromaWeight = cw; // slope=1, offset=0, power=1 (neutral luma!)

				// 1. Pre-T2 negative control (dv_tm_active = 0.0 -> ratio = I2 / I1 == 1.0 -> 0.0 change!):
				ConfigureTrimsShader(trimsShader.hook, p, PL_COLOR_PRIM_DISPLAY_P3, p3,
					true, peakNits, 2.4, DvFidelity::ToneCurveParams(), false);
				const auto gpuPreT2 = RenderGrid(fixture, f, f, rp, grid, 2, 2);

				// 2. Post-T2 active Mobius inverse (dv_tm_active = 1.0 -> ratio = I2 / I_source):
				ConfigureTrimsShader(trimsShader.hook, p, PL_COLOR_PRIM_DISPLAY_P3, p3,
					true, peakNits, 2.4, dmCurve.ToToneCurveParams(), true);
				const auto gpuPostT2 = RenderGrid(fixture, f, f, rp, grid, 2, 2);

				for (int i = 0; i < 4; ++i)
				{
					double cpuPx[3] = { grid[i][0], grid[i][1], grid[i][2] };
					DvDolbyStyle::ApplyPixelIctcp(cpuPx, p, cpuSig, &dmCurve, true);

					for (int c = 0; c < 3; ++c)
					{
						AssertCpuGpuParity10Bit(static_cast<double>(gpuPostT2[i][c]), cpuPx[c],
							L"T2.1 GPU DV trims.glsl must match CPU ApplyPixelIctcp within <0.05 10-bit code");
						const double diffPost10Bit = std::fabs(static_cast<double>(gpuPostT2[i][c]) - ExpectedPreOutputFbo(cpuPx[c])) * 1023.0;
						worstCpuGpu10BitCodes = (std::max)(worstCpuGpu10BitCodes, diffPost10Bit);
						const double preDiff10Bit = std::fabs(static_cast<double>(gpuPreT2[i][c]) - static_cast<double>(gpuNeutral[i][c])) * 1023.0;
						preT2MaxChangeCodes = (std::max)(preT2MaxChangeCodes, preDiff10Bit);
					}

					const double cpuNits[3] = { DvMath::NitsFromPq(cpuPx[0]), DvMath::NitsFromPq(cpuPx[1]), DvMath::NitsFromPq(cpuPx[2]) };
					const double expFboNits[3] = {
						DvMath::NitsFromPq(ExpectedPreOutputFbo(cpuPx[0])),
						DvMath::NitsFromPq(ExpectedPreOutputFbo(cpuPx[1])),
						DvMath::NitsFromPq(ExpectedPreOutputFbo(cpuPx[2])),
					};
					const double gpuPostNits[3] = { DvMath::NitsFromPq(gpuPostT2[i][0]), DvMath::NitsFromPq(gpuPostT2[i][1]), DvMath::NitsFromPq(gpuPostT2[i][2]) };
					const double gpuPreNits[3] = { DvMath::NitsFromPq(gpuPreT2[i][0]), DvMath::NitsFromPq(gpuPreT2[i][1]), DvMath::NitsFromPq(gpuPreT2[i][2]) };

					worstCpuGpuDe = (std::max)(worstCpuGpuDe, DeltaEItpInPrimaries(gpuPostNits, expFboNits, p3));
					preT2NoOpErrorDe = (std::max)(preT2NoOpErrorDe, DeltaEItpInPrimaries(gpuPreNits, cpuNits, p3));
				}
			}

			Assert::IsTrue(preT2MaxChangeCodes < 1e-3,
				L"negative control: pre-T2 neutral-luma chroma_weight (I2/I1 == 1.0) is a complete 0.0-code no-op on GPU");
			Assert::IsTrue(preT2NoOpErrorDe > 6.0 * kOneJndDeltaEItp,
				L"negative control: pre-T2 chroma_weight no-op diverges from true I_out/I_source trim by >6 JND DeltaE_ITP");
			Assert::IsTrue(worstCpuGpuDe < kMaxShaderFboDeJnd * kOneJndDeltaEItp,
				L"T2.1 GPU DV trims.glsl must match CPU ApplyPixelIctcp within shader FBO precision");

			// 3. Unclamped BTB (< 0) and WTW (> 1.0) passthrough on GPU gamma 2.4 output:
			DolbyVisionTrims::Signal gamSig{};
			gamSig.pq = false;
			gamSig.gamma = 2.4;
			gamSig.peakNits = 100.0;
			const double r[2] = { p3.rx, p3.ry }, g[2] = { p3.gx, p3.gy }, b[2] = { p3.bx, p3.by }, w[2] = { p3.wx, p3.wy };
			DolbyVisionTrims::LuminanceWeights(r, g, b, w, gamSig.kr, gamSig.kg, gamSig.kb);
			const DvDolbyStyle::IctcpSignal cpuGamSig = DvDolbyStyle::MakeSignal(gamSig, r, g, b, w);

			DvTrimSelection::ExtParams cwTrim;
			cwTrim.base.saturationGain = 1.0;
			cwTrim.base.chromaWeight = +0.25;
			ConfigureTrimsShader(trimsShader.hook, cwTrim, PL_COLOR_PRIM_DISPLAY_P3, p3,
				false, 100.0, 2.4, dmCurve.ToToneCurveParams(), true);

			pl_frame fGam = f;
			fGam.color.transfer = PL_COLOR_TRC_GAMMA24; // non-linear pass-through (src == dst, hdr = {}) preserves BTB < 0 and WTW > 1.0
			const std::vector<std::array<float, 3>> extGrid = {
				{ { -1.2500f,  0.8750f,  0.75000f } }, // mixed BTB negative red channel (-170.9 nits) with inward chroma (in-gamut, no bisection quantum)
				{ { -0.0625f, -0.03125f, -0.015625f } }, // all-below-black BTB pixel
				{ {  1.2500f,  1.1250f,  1.09375f } }, // WTW super-white highlight (> 1.0 and above tMax = Pq(100))
				{ {  0.6250f,  0.5000f,  0.37500f } }, // normal in-range control
			};
			const auto gpuExt = RenderGrid(fixture, fGam, fGam, rp, extGrid, 2, 2);
			Assert::IsTrue(gpuExt[0][0] < -1.15f, L"GPU DV trims.glsl must preserve BTB negative excursion unclamped");
			Assert::AreEqual(-0.0625f, gpuExt[1][0], 1e-6f, L"all-BTB pixel passes unchanged");
			Assert::IsTrue(gpuExt[2][0] > 1.20f && gpuExt[2][2] > 1.05f, L"GPU DV trims.glsl must preserve WTW super-white excursion > 1.0");
			for (size_t i = 0; i < extGrid.size(); ++i)
			{
				double cpuExt[3] = { extGrid[i][0], extGrid[i][1], extGrid[i][2] };
				DvDolbyStyle::ApplyPixelIctcp(cpuExt, cwTrim, cpuGamSig, &dmCurve, true);
				for (int c = 0; c < 3; ++c)
					AssertCpuGpuParity10Bit(static_cast<double>(gpuExt[i][c]), cpuExt[c],
						L"GPU BTB/WTW output matches CPU ApplyPixelIctcp within <0.05 10-bit code");
			}
			// Negative control: naive [0, 1] clamping on BTB/WTW destroys sub-black (-0.33 -> 0.0, >330 codes) and WTW (>1.23 -> 1.0, >230 codes):
			const double naiveClampedBtbErrCodes = std::fabs(0.0 - static_cast<double>(gpuExt[0][0])) * 1023.0;
			const double naiveClampedWtwErrCodes = std::fabs(1.0 - static_cast<double>(gpuExt[2][0])) * 1023.0;
			Assert::IsTrue(naiveClampedBtbErrCodes > 280.0 && naiveClampedWtwErrCodes > 200.0,
				L"negative control: naive [0, 1] clamping clips >280 BTB codes and >200 WTW codes");

			char msg[320];
			std::snprintf(msg, sizeof(msg),
				"[DV-FID-T2.1 GPU Summary] pre-T2 chroma_weight no-op max_dE=%.2f -> post-T2 CPU-vs-GPU max_dE=%.4f (max_10b_code_err=%.5f)\n",
				preT2NoOpErrorDe, worstCpuGpuDe, worstCpuGpu10BitCodes);
			Logger::WriteMessage(msg);
		}

		// T2.2 + T2.3 + T2.4 GPU Suite:
		//   - T2.2: 6-primary ICtCp sector isolation & gamut invariance on GPU DV trims.glsl (vs naive RGB angle >4 JND error),
		//   - T2.3: Frame-0 L5 active-area bar & bar-subtitle exclusion in GPU LedDrive::MeasurementHook & pl_shader_detect_peak,
		//   - T2.4: L11 whitepoint chromatic adaptation on GPU vp_cam16_appearance.glsl vs CPU Cam16 (<0.05 10-bit code).
		BEGIN_TEST_METHOD_ATTRIBUTE(Tier2GpuCalibratedIctcpPrimarySectorsL5MeasurementAndL11Cam16)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Tier2GpuCalibratedIctcpPrimarySectorsL5MeasurementAndL11Cam16)
		{
			using namespace DvFidelityTier2Support;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"TargetLutGpuFixture::Create failed");
			BundledShaderHook trimsShader(fixture, "dv_trims", "DV trims.glsl");
			BundledShaderHook cam16Shader(fixture, "vp_cam16_appearance", "vp_cam16_appearance.glsl");

			const DvFidelity::RawPrimaries bt709 = PrimariesBt709();
			const DvFidelity::RawPrimaries p3 = PrimariesP3D65();
			const DvFidelity::RawPrimaries bt2020 = PrimariesBt2020();

			// -----------------------------------------------------------------
			// Subtest A (T2.2): GPU 6-Primary ICtCp Sector Isolation & Cross-Gamut Invariance
			// -----------------------------------------------------------------
			double t22NaiveMisSectorDe = 0.0, t22CrossGamutPostDe = 0.0, t22CpuGpu10BitCodes = 0.0;
			{
				// 1. Pure 100-nit BT.2020 primaries R/Y/G/C/B/M on a 600-nit BT.2020 PQ target:
				const double pure100[6][3] = {
					{ 100.0,   0.0,   0.0 },
					{ 100.0, 100.0,   0.0 },
					{   0.0, 100.0,   0.0 },
					{   0.0, 100.0, 100.0 },
					{   0.0,   0.0, 100.0 },
					{ 100.0,   0.0, 100.0 },
				};
				std::vector<std::array<float, 3>> pureGrid(6);
				for (int k = 0; k < 6; ++k)
				{
					pureGrid[static_cast<size_t>(k)] = { {
						static_cast<float>(DvMath::PqFromNits(pure100[k][0])),
						static_cast<float>(DvMath::PqFromNits(pure100[k][1])),
						static_cast<float>(DvMath::PqFromNits(pure100[k][2])),
					} };
				}
				pl_frame f2020{};
				f2020.repr.sys = PL_COLOR_SYSTEM_RGB;
				f2020.repr.levels = PL_COLOR_LEVELS_FULL;
				f2020.color.primaries = PL_COLOR_PRIM_BT_2020;
				f2020.color.transfer = PL_COLOR_TRC_PQ;

				pl_render_params rp = pl_render_fast_params;
				rp.dither_params = nullptr;
				rp.error_diffusion = nullptr;
				rp.peak_detect_params = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
				rp.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				rp.output_fbo_float32 = true;
#endif
				rp.hooks = &trimsShader.hook;
				rp.num_hooks = 1;

				const DvDolbyStyle::IctcpSignal cpuSig2020 = MakePqIctcpSignal(600.0, bt2020);
				ConfigureTrimsShader(trimsShader.hook, DvTrimSelection::ExtParams(), PL_COLOR_PRIM_BT_2020, bt2020,
					true, 600.0, 2.4, DvFidelity::ToneCurveParams(), true);
				const auto gpuPureNeutral = RenderGrid(fixture, f2020, f2020, rp, pureGrid, 3, 2);

				for (int sector = 0; sector < 6; ++sector)
				{
					DvTrimSelection::ExtParams p;
					p.saturation[sector] = 0.70; // inward chroma trim: 100% in-gamut on all 6 pure primaries
					ConfigureTrimsShader(trimsShader.hook, p, PL_COLOR_PRIM_BT_2020, bt2020,
						true, 600.0, 2.4, DvFidelity::ToneCurveParams(), true);
					const auto gpuSector = RenderGrid(fixture, f2020, f2020, rp, pureGrid, 3, 2);

					for (int k = 0; k < 6; ++k)
					{
						double cpuPx[3] = {
							PreOutputHookInput(pureGrid[k][0]),
							PreOutputHookInput(pureGrid[k][1]),
							PreOutputHookInput(pureGrid[k][2]),
						};
						DvDolbyStyle::ApplyPixelIctcp(cpuPx, p, cpuSig2020, nullptr, true);
						const double nitsNeutral[3] = { DvMath::NitsFromPq(gpuPureNeutral[k][0]), DvMath::NitsFromPq(gpuPureNeutral[k][1]), DvMath::NitsFromPq(gpuPureNeutral[k][2]) };
						const double nitsSector[3] = { DvMath::NitsFromPq(gpuSector[k][0]), DvMath::NitsFromPq(gpuSector[k][1]), DvMath::NitsFromPq(gpuSector[k][2]) };
						for (int c = 0; c < 3; ++c)
						{
							if (pure100[k][c] > 0.0)
							{
								AssertCpuGpuParity10Bit(static_cast<double>(gpuSector[k][c]), cpuPx[c],
									L"T2.2 GPU matches CPU within <0.05 10-bit code");
								t22CpuGpu10BitCodes = (std::max)(t22CpuGpu10BitCodes,
									std::fabs(static_cast<double>(gpuSector[k][c]) - ExpectedPreOutputFbo(cpuPx[c])) * 1023.0);
							}
							if (k != sector)
							{
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
								Assert::AreEqual(nitsNeutral[c], nitsSector[c], 0.05,
									L"GPU DV trims.glsl: pure BT.2020 primary must have 0.0 nit response to other 5 sectors");
#else
								// Standard 7.360 rgba16f FBO: 1 binary16 ULP (1/2048 PQ) at 100 nits is 0.484 nits:
								Assert::AreEqual(nitsNeutral[c], nitsSector[c], 0.55,
									L"GPU DV trims.glsl: pure BT.2020 primary must stay within <=1 rgba16f ULP on other 5 sectors");
#endif
							}
						}
						if (k != sector)
						{
							Assert::IsTrue(DeltaEItpBt2020(nitsNeutral, nitsSector) < kMaxShaderFboDeJnd * kOneJndDeltaEItp,
								L"GPU DV trims.glsl: pure BT.2020 primary must have 0.0 DeltaE_ITP response to other 5 sectors");
						}
						if (k == sector)
						{
							Assert::IsTrue(DeltaEItpBt2020(nitsNeutral, nitsSector) > 10.0 * kOneJndDeltaEItp,
								L"pure BT.2020 primary must respond strongly to its own sector weight 1.0");
						}
					}
				}

				// 2. Display-gamut invariance on GPU (BT.709 vs P3-D65 vs BT.2020) vs pre-T2 naive RGB-angle negative control:
				double primaryAngles[6] = {};
				DvFidelity::IctcpPrimaryAnglesDeg(primaryAngles);
				const enum pl_color_primaries plPrims[3] = { PL_COLOR_PRIM_BT_709, PL_COLOR_PRIM_DISPLAY_P3, PL_COLOR_PRIM_BT_2020 };
				const DvFidelity::RawPrimaries rawPrims[3] = { bt709, p3, bt2020 };

				for (int k = 0; k < 6; ++k)
				{
					const double rad = primaryAngles[k] * kPi / 180.0;
					const double ic[3] = { 0.46, 0.032 * std::cos(rad), 0.032 * std::sin(rad) };
					double srcBt2020Nits[3] = {};
					DvDolbyStyle::FromIctcp(ic, cpuSig2020.fromLms, srcBt2020Nits);

					DvTrimSelection::ExtParams trimK;
					trimK.saturation[k] = 1.45;
					trimK.hueDegrees[k] = 14.0;

					double refGpuBt2020[3] = {};
					for (int g = 0; g < 3; ++g)
					{
						double rgbNits[3] = {};
						Bt2020NitsToRgbNits(srcBt2020Nits, rawPrims[g], rgbNits);
						const std::array<float, 3> px = { {
							static_cast<float>(DvMath::PqFromNits(rgbNits[0])),
							static_cast<float>(DvMath::PqFromNits(rgbNits[1])),
							static_cast<float>(DvMath::PqFromNits(rgbNits[2])),
						} };
						ConfigureTrimsShader(trimsShader.hook, trimK, plPrims[g], rawPrims[g],
							true, 200.0, 2.4, DvFidelity::ToneCurveParams(), true);
						pl_frame fg = f2020;
						fg.color.primaries = plPrims[g];
						const auto out = RenderGrid(fixture, fg, fg, rp, { px, px, px, px }, 2, 2);
						const double outNits[3] = { DvMath::NitsFromPq(out[0][0]), DvMath::NitsFromPq(out[0][1]), DvMath::NitsFromPq(out[0][2]) };
						double outBt2020[3] = {};
						LinearRgbNitsToBt2020Nits(outNits, rawPrims[g], outBt2020);
						if (g == 0)
						{
							for (int c = 0; c < 3; ++c) refGpuBt2020[c] = outBt2020[c];
						}
						else
						{
							t22CrossGamutPostDe = (std::max)(t22CrossGamutPostDe, DeltaEItpBt2020(refGpuBt2020, outBt2020));
						}

						// Pre-T2 GPU negative control (dv_hue_ictcp = 0.0 -> RGB hexagon path) on the exact same pixel:
						ConfigureTrimsShader(trimsShader.hook, trimK, plPrims[g], rawPrims[g],
							true, 200.0, 2.4, DvFidelity::ToneCurveParams(), false);
						const auto outHex = RenderGrid(fixture, fg, fg, rp, { px, px, px, px }, 2, 2);
						const double hexNits[3] = { DvMath::NitsFromPq(outHex[0][0]), DvMath::NitsFromPq(outHex[0][1]), DvMath::NitsFromPq(outHex[0][2]) };
						double hexBt2020[3] = {};
						LinearRgbNitsToBt2020Nits(hexNits, rawPrims[g], hexBt2020);
						t22NaiveMisSectorDe = (std::max)(t22NaiveMisSectorDe, DeltaEItpBt2020(refGpuBt2020, hexBt2020));

						// Verify GPU dv_hue_ictcp = 0.0 matches CPU RGB-hexagon ApplyPixelIctcp(..., false):
						const auto sigG = MakePqIctcpSignal(200.0, rawPrims[g]);
						double cpuHexPx[3] = { PreOutputHookInput(px[0]), PreOutputHookInput(px[1]), PreOutputHookInput(px[2]) };
						DvDolbyStyle::ApplyPixelIctcp(cpuHexPx, trimK, sigG, nullptr, false);
						for (int c = 0; c < 3; ++c)
							AssertCpuGpuParity10Bit(static_cast<double>(outHex[0][c]), cpuHexPx[c],
								L"GPU dv_hue_ictcp=0.0 must match CPU RGB-hexagon ApplyPixelIctcp(..., false)");
					}
				}
				Assert::IsTrue(t22CrossGamutPostDe < kMaxShaderFboDeJnd * kOneJndDeltaEItp,
					L"T2.2 GPU output is invariant across BT.709, P3-D65, and BT.2020 display gamuts");
				Assert::IsTrue(t22NaiveMisSectorDe > 3.0 * kOneJndDeltaEItp,
					L"negative control: naive RGB hexagon angle mis-weights ICtCp primary sectors by >3 JND DeltaE_ITP");
			}

			// -----------------------------------------------------------------
			// Subtest B (T2.3): GPU LedDrive::MeasurementHook APL + peak_detect analysis_crop on Frame 0 Scope Cut
			// -----------------------------------------------------------------
			double t23BarSubtitlePollutedDe = 0.0, t23PostL5De = 0.0, t23AplNoL5 = 0.0, t23AplWithL5 = 0.0;
			{
				constexpr int kW = 192, kH = 108, kBar = 18; // 2.40:1 letterbox bars top=18, bottom=18
				DolbyVisionTunnelFrameMetadata dmScope{};
				dmScope.valid = true;
				dmScope.sourceMinPq = 62;
				dmScope.sourceMaxPq = Pq12(4000.0);
				dmScope.hasActiveArea = true;
				dmScope.activeAreaLeft = 0;
				dmScope.activeAreaRight = 0;
				dmScope.activeAreaTop = kBar;
				dmScope.activeAreaBottom = kBar;

				// 1. GPU LedDrive::MeasurementHook on Frame 0 (trustedAvailable == false):
				auto scopeCode = [=](int, int x, int y) -> int
				{
					if (y < kBar || y >= (kH - kBar))
					{
						// Player-rendered white subtitle inside bottom black bar + black bars elsewhere:
						if (y >= (kH - 12) && y < (kH - 4) && x >= 56 && x < 136)
							return 235;
						return 0;
					}
					return 140; // uniform active picture
				};
				const double weights[3] = { 0.2627, 0.6780, 0.0593 };
				auto measureGpuApl = [&](const DolbyVisionTunnelFrameMetadata* dmPtr)
				{
					int l = 0, t = 0, r = 0, b = 0;
					const bool avail = DvFidelity::ResolveActivePictureBounds(false, 0, 0, 0, 0, dmPtr, kW, kH, l, t, r, b);
					const LedDrive::MeasurementRect rect = LedDrive::ActivePictureRect(avail, l, t, r, b, 0.0, 0.0, kW, kH);
					LedDrive::MeasurementHook hook;
					hook.SetFrame(rect, weights);
					fixture.RenderSequence(std::vector<const pl_hook*>{ hook.Hook() }, kW, kH, 1, scopeCode);
					std::vector<LedDrive::RawMeasurement> measured;
					Assert::AreEqual(1, hook.Collect(measured, 5000));
					hook.Release();
					return measured.front();
				};

				const auto rawWithL5 = measureGpuApl(&dmScope);
				const auto rawNoL5 = measureGpuApl(nullptr); // bar-polluted negative control!
				t23AplWithL5 = (rawWithL5.sum / static_cast<double>(rawWithL5.blocks)) / static_cast<double>(LedDrive::SUM_SCALE);
				t23AplNoL5 = (rawNoL5.sum / static_cast<double>(rawNoL5.blocks)) / static_cast<double>(LedDrive::SUM_SCALE);
				const double expectedLimitedCode = 16.0 + 219.0 * (140.0 / 255.0); // ~136.24
				Assert::AreEqual(expectedLimitedCode, t23AplWithL5, 1.0,
					L"T2.3 L5 cold-start bounds measure exact active-picture GPU APL excluding bars & bar subtitles");
				Assert::IsTrue(expectedLimitedCode - t23AplNoL5 > 20.0,
					L"negative control: without L5, letterbox black bars pollute Frame-0 GPU APL by >20 limited codes");

				// 2. GPU pl_shader_detect_peak analysis_crop on missing-L1 DV scope frame with bright bar subtitle:
				const double activePictureNits[3] = { 80.0, 65.0, 50.0 };
				const std::array<float, 3> activePq = { {
					static_cast<float>(DvMath::PqFromNits(activePictureNits[0])),
					static_cast<float>(DvMath::PqFromNits(activePictureNits[1])),
					static_cast<float>(DvMath::PqFromNits(activePictureNits[2])),
				} };
				const std::array<float, 3> blackPq = { { 0.0f, 0.0f, 0.0f } };
				const std::array<float, 3> barSubPq = { {
					static_cast<float>(DvMath::PqFromNits(3500.0)),
					static_cast<float>(DvMath::PqFromNits(3500.0)),
					static_cast<float>(DvMath::PqFromNits(3500.0)),
				} };
				std::vector<std::array<float, 3>> hdrScopeGrid(static_cast<size_t>(kW * kH), blackPq);
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						if (y >= kBar && y < (kH - kBar))
							hdrScopeGrid[static_cast<size_t>(y * kW + x)] = activePq;
						else if (y >= (kH - 12) && y < (kH - 4) && x >= 48 && x < 144)
							hdrScopeGrid[static_cast<size_t>(y * kW + x)] = barSubPq;
					}
				}

				pl_frame srcHdr{}, dstHdr{};
				srcHdr.repr.sys = PL_COLOR_SYSTEM_RGB;
				srcHdr.repr.levels = PL_COLOR_LEVELS_FULL;
				srcHdr.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
				srcHdr.color.transfer = PL_COLOR_TRC_PQ;
				srcHdr.color.hdr.min_luma = 0.005f;
				srcHdr.color.hdr.max_luma = 4000.0f;

				dstHdr = srcHdr;
				dstHdr.color.hdr.max_luma = 100.0f;

				pl_color_map_params cmp = pl_color_map_default_params;
				cmp.tone_mapping_function = &DvDolbyStyle::Function();
				cmp.gamut_mapping = &pl_gamut_map_clip;
#if defined(VP_LIBPLACEBO_BETA)
				cmp.dynamic_target = false;
				cmp.film_strength = 0.0f;
#endif
				pl_peak_detect_params basePeak = pl_peak_detect_default_params;
				basePeak.smoothing_period = 0.0f;
				basePeak.percentile = 100.0f;
				basePeak.allow_delayed = false;
				basePeak.analysis_crop = {};

				// Negative control (without L5 analysis_crop): 3500-nit bar subtitle pumps detected peak, dimming 80-nit picture!
				pl_renderer_flush_cache(fixture.Renderer());
				pl_render_params rpUnprotected = pl_render_default_params;
				rpUnprotected.color_map_params = &cmp;
				rpUnprotected.peak_detect_params = &basePeak;
				rpUnprotected.dither_params = nullptr;
				const auto outUnprotected = RenderGrid(fixture, srcHdr, dstHdr, rpUnprotected, hdrScopeGrid, kW, kH);

				// Post-T2.3 (ApplyL5PeakDetectCrop restricts peak_detect to active 2.39:1 picture on Frame 0):
				pl_renderer_flush_cache(fixture.Renderer());
				FallbackRegistry reg;
				DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());
				pl_render_params rpProtected = rpUnprotected;
				stage.ApplyL5PeakDetectCrop(false, 0, 0, 0, 0, &dmScope, kW, kH, rpProtected);
				const auto outProtected = RenderGrid(fixture, srcHdr, dstHdr, rpProtected, hdrScopeGrid, kW, kH);

				const size_t centerIdx = static_cast<size_t>((kH / 2) * kW + (kW / 2));
				const double unprotNits[3] = {
					DvMath::NitsFromPq(outUnprotected[centerIdx][0]),
					DvMath::NitsFromPq(outUnprotected[centerIdx][1]),
					DvMath::NitsFromPq(outUnprotected[centerIdx][2]),
				};
				const double protNits[3] = {
					DvMath::NitsFromPq(outProtected[centerIdx][0]),
					DvMath::NitsFromPq(outProtected[centerIdx][1]),
					DvMath::NitsFromPq(outProtected[centerIdx][2]),
				};
				t23BarSubtitlePollutedDe = DeltaEItpInPrimaries(unprotNits, activePictureNits, p3);
				t23PostL5De = DeltaEItpInPrimaries(protNits, activePictureNits, p3);
				Assert::IsTrue(t23BarSubtitlePollutedDe > 12.0 * kOneJndDeltaEItp,
					L"negative control: without L5 analysis_crop, 3500-nit letterbox subtitle dims 80-nit active picture by >12 JND");
				Assert::IsTrue(t23PostL5De < kOneJndDeltaEItp,
					L"T2.3 L5 analysis_crop excludes letterbox-bar subtitle on Frame 0 (<1.0 JND DeltaE_ITP)");
			}

			// -----------------------------------------------------------------
			// Subtest C (T2.4): GPU vp_cam16_appearance.glsl L11 Whitepoint Chromatic Shift & CPU Parity
			// -----------------------------------------------------------------
			double t24D65BlindDe = 0.0, t24CpuGpuDe = 0.0, t24CpuGpu10BitCodes = 0.0;
			{
				FallbackRegistry reg;
				DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());
				CustomHookChain::TemplateValues tv;

				AppearanceStage::Inputs in8004;
				in8004.on = true;
				in8004.strength = 1.0;
				in8004.screenWhiteNits = 100.0;
				in8004.screenWhiteMeasured = true;
				in8004.signalPq = true;
				in8004.honourL11 = true;
				in8004.l11ReferenceMode = true;
				in8004.l11Whitepoint = 4; // 8004 K
				const double r[2] = { p3.rx, p3.ry }, g[2] = { p3.gx, p3.gy }, b[2] = { p3.bx, p3.by }, w[2] = { p3.wx, p3.wy };
				Assert::IsTrue(DvMath::RgbToXyz(r, g, b, w, in8004.rgbToXyz));

				AppearanceStage::Inputs inD65 = in8004;
				inD65.l11Whitepoint = 0; // D65 control

				const auto dec8004 = stage.PrepareAppearance(in8004, tv, 0, nullptr, false);
				const auto decD65 = stage.PrepareAppearance(inD65, tv, 0, nullptr, false);

				const double midPq16 = RoundToFp16(DvMath::PqFromNits(48.0));
				const double midPatchNits[3] = { DvMath::NitsFromPq(midPq16), DvMath::NitsFromPq(midPq16), DvMath::NitsFromPq(midPq16) };
				const std::array<float, 3> midPq = { {
					static_cast<float>(midPq16),
					static_cast<float>(midPq16),
					static_cast<float>(midPq16),
				} };
				pl_frame f{};
				f.repr.sys = PL_COLOR_SYSTEM_RGB;
				f.repr.levels = PL_COLOR_LEVELS_FULL;
				f.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
				f.color.transfer = PL_COLOR_TRC_PQ;

				pl_render_params rp = pl_render_fast_params;
				rp.dither_params = nullptr;
				rp.error_diffusion = nullptr;
				rp.peak_detect_params = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
				rp.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				rp.output_fbo_float32 = true;
#endif
				rp.hooks = &cam16Shader.hook;
				rp.num_hooks = 1;

				for (const auto& kv : dec8004.parameters)
					Assert::IsTrue(CustomHookChain::SetHookParameter(cam16Shader.hook, kv.first, kv.second));
				const auto gpu8004 = RenderGrid(fixture, f, f, rp, { midPq, midPq, midPq, midPq }, 2, 2);

				for (const auto& kv : decD65.parameters)
					Assert::IsTrue(CustomHookChain::SetHookParameter(cam16Shader.hook, kv.first, kv.second));
				const auto gpuD65 = RenderGrid(fixture, f, f, rp, { midPq, midPq, midPq, midPq }, 2, 2);

				// Independent CPU CAM16 reference for L11 8004K -> D65 screen:
				Cam16::UniformInputs ui{};
				ui.referenceWhiteNits = dec8004.referenceWhiteNits;
				ui.screenWhiteNits = 100.0;
				ui.referenceSurround = Cam16::kSurroundDim;
				ui.screenSurround = Cam16::kSurroundDim;
				AppearanceStage::WhiteXyz(in8004.rgbToXyz, ui.whiteXyz);
				ui.hasReferenceWhiteXyz = DvFidelity::L11WhitepointXyz(4, ui.referenceWhiteXyz);
				Assert::IsTrue(ui.hasReferenceWhiteXyz);

				const double relIn[3] = {
					midPatchNits[0] / dec8004.referenceWhiteNits,
					midPatchNits[1] / dec8004.referenceWhiteNits,
					midPatchNits[2] / dec8004.referenceWhiteNits,
				};
				Cam16::Vec3 inXyz = { { 0.0, 0.0, 0.0 } };
				for (int row = 0; row < 3; ++row)
					inXyz[row] = 100.0 * (in8004.rgbToXyz[row * 3 + 0] * relIn[0] +
						in8004.rgbToXyz[row * 3 + 1] * relIn[1] + in8004.rgbToXyz[row * 3 + 2] * relIn[2]);
				const Cam16::Appearance jmh = Cam16::Forward(Cam16::Prepare(Cam16::ReferenceConditions(ui)), inXyz);
				const Cam16::Vec3 outXyz = Cam16::Inverse(Cam16::Prepare(Cam16::ScreenConditions(ui)),
					jmh.J, jmh.M * dec8004.huntScale, jmh.h);
				double fromXyz[9] = {};
				Assert::IsTrue(DvMath::Invert(in8004.rgbToXyz, fromXyz));
				double cpuNits[3] = {}, cpuPq[3] = {}, expFboNits[3] = {};
				for (int row = 0; row < 3; ++row)
				{
					const double relOut = 0.01 * (fromXyz[row * 3 + 0] * outXyz[0] +
						fromXyz[row * 3 + 1] * outXyz[1] + fromXyz[row * 3 + 2] * outXyz[2]);
					cpuNits[row] = (relOut > 0.0 ? relOut : 0.0) * dec8004.referenceWhiteNits;
					cpuPq[row] = DvMath::PqFromNits(cpuNits[row]);
					expFboNits[row] = DvMath::NitsFromPq(ExpectedPreOutputFbo(cpuPq[row]));
					AssertCpuGpuParity10Bit(static_cast<double>(gpu8004[0][row]), cpuPq[row],
						L"T2.4 GPU vp_cam16_appearance.glsl matches CPU Cam16 L11 whitepoint within <0.05 10-bit code");
					t24CpuGpu10BitCodes = (std::max)(t24CpuGpu10BitCodes,
						std::fabs(static_cast<double>(gpu8004[0][row]) - ExpectedPreOutputFbo(cpuPq[row])) * 1023.0);
				}

				const double gpu8004Nits[3] = { DvMath::NitsFromPq(gpu8004[0][0]), DvMath::NitsFromPq(gpu8004[0][1]), DvMath::NitsFromPq(gpu8004[0][2]) };
				const double gpuD65Nits[3] = { DvMath::NitsFromPq(gpuD65[0][0]), DvMath::NitsFromPq(gpuD65[0][1]), DvMath::NitsFromPq(gpuD65[0][2]) };
				t24CpuGpuDe = DeltaEItpInPrimaries(gpu8004Nits, expFboNits, p3);
				t24D65BlindDe = DeltaEItpInPrimaries(gpuD65Nits, cpuNits, p3);

				Assert::IsTrue(t24D65BlindDe > 4.0 * kOneJndDeltaEItp,
					L"negative control: ignoring L11 wp=4 (8004K) diverges by >4 JND DeltaE_ITP on CAM16 GPU output");
				Assert::IsTrue(t24CpuGpuDe < kMaxShaderFboDeJnd * kOneJndDeltaEItp,
					L"T2.4 GPU vp_cam16_appearance.glsl matches CPU Cam16 L11 whitepoint within shader FBO precision");
			}

			char summary[640];
			std::snprintf(summary, sizeof(summary),
				"[DV-FID-T2 GPU Formal Summary]\n"
				"  T2.2 6-Primary ICtCp Angles: naive-RGB mis-sector dE=%.2f -> post-T2 cross-gamut dE=%.4f (CPU-GPU 10b=%.5f)\n"
				"  T2.3 L5 Cold-Start Bounds:   bar-polluted APL=%.2f -> L5 APL=%.2f; bar-sub peak dE=%.2f -> L5 dE=%.4f\n"
				"  T2.4 L11 8004K Whitepoint:   D65-blind dE=%.2f -> post-T2 CPU-GPU dE=%.4f (10b_code_err=%.5f)\n",
				t22NaiveMisSectorDe, t22CrossGamutPostDe, t22CpuGpu10BitCodes,
				t23AplNoL5, t23AplWithL5, t23BarSubtitlePollutedDe, t23PostL5De,
				t24D65BlindDe, t24CpuGpuDe, t24CpuGpu10BitCodes);
			Logger::WriteMessage(summary);
		}

		// Live Hardware GPU 3840x2160 4K Pass-Cost Delta Benchmark (Category: Bench):
		// Measures 40-frame 4K pass cost of DV trims.glsl with T2.1 dv_tm_active=0 vs dv_tm_active=1
		// and T2.2 L8 6-primary ICtCp lookup + rotation on NVIDIA hardware GPU.
		BEGIN_TEST_METHOD_ATTRIBUTE(DvFidelityTier2Hardware4kGpuTiming)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvFidelityTier2Hardware4kGpuTiming)
		{
			using namespace DvFidelityTier2Support;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench,
				"DvFidelityTier2Hardware4kGpuTiming",
				HardwarePrerequisites::BenchOptedIn() && ExtendedRangeGpuProbe::OnHardwareGpu(),
				"VP_TEST_BENCH=1 and VP_TEST_GPU=hardware are required for 4K DV Tier 2 GPU timing"))
				return;

			constexpr int kW = 3840, kH = 2160, kFrames = 40;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create hardware D3D11 libplacebo device");
			BundledShaderHook trimsShader(fixture, "dv_trims", "DV trims.glsl");
			const pl_hook* hook = trimsShader.hook;

			pl_gpu gpu = fixture.Gpu();
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE));
			if (!fmt)
				fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, static_cast<enum pl_fmt_caps>(
					PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE));
			Assert::IsNotNull(fmt);

			std::vector<RgbaPixel> init8;
			std::vector<uint16_t> init16;
			pl_tex_params sp{};
			sp.w = kW;
			sp.h = kH;
			sp.format = fmt;
			sp.sampleable = true;
			if (fmt->component_depth[0] == 16)
			{
				init16.resize(static_cast<size_t>(kW) * kH * 4);
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * kW + x) * 4;
						init16[idx + 0] = static_cast<uint16_t>(8192 + (x * 48000) / kW);
						init16[idx + 1] = static_cast<uint16_t>(8192 + (y * 44000) / kH);
						init16[idx + 2] = static_cast<uint16_t>(6000 + (((x + y) * 19) & 32767));
						init16[idx + 3] = 65535;
					}
				}
				sp.initial_data = init16.data();
			}
			else
			{
				init8.resize(static_cast<size_t>(kW) * kH);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
						init8[static_cast<size_t>(y) * kW + x] = {
							static_cast<uint8_t>(x * 255 / (kW - 1)),
							static_cast<uint8_t>(y * 255 / (kH - 1)),
							static_cast<uint8_t>(((x >> 3) + (y >> 3)) & 255), 255 };
				sp.initial_data = init8.data();
			}
			pl_tex srcTex = pl_tex_create(gpu, &sp);
			Assert::IsNotNull(srcTex);

			pl_tex_params dp{};
			dp.w = kW;
			dp.h = kH;
			dp.format = fmt;
			dp.renderable = true;
			pl_tex dstTex = pl_tex_create(gpu, &dp);
			Assert::IsNotNull(dstTex);

			pl_frame src{}, dst{};
			src.num_planes = 1;
			src.planes[0].texture = srcTex;
			src.planes[0].components = 4;
			for (int c = 0; c < 4; ++c) src.planes[0].component_mapping[c] = c;
			src.repr.sys = PL_COLOR_SYSTEM_RGB;
			src.repr.levels = PL_COLOR_LEVELS_FULL;
			src.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
			src.color.transfer = PL_COLOR_TRC_PQ;
			dst = src;
			dst.planes[0].texture = dstTex;

			auto measureMedianMs = [&](bool withHook)
			{
				pl_render_params rp = pl_render_fast_params;
				rp.dither_params = nullptr;
				rp.peak_detect_params = nullptr;
				if (withHook)
				{
					rp.hooks = &hook;
					rp.num_hooks = 1;
				}
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &src, &dst, &rp));
				pl_gpu_finish(gpu);
				std::vector<double> samples;
				samples.reserve(kFrames);
				for (int i = 0; i < kFrames; ++i)
				{
					pl_gpu_finish(gpu);
					const auto t0 = std::chrono::steady_clock::now();
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &src, &dst, &rp));
					pl_gpu_finish(gpu);
					samples.push_back(std::chrono::duration<double, std::milli>(
						std::chrono::steady_clock::now() - t0).count());
				}
				std::sort(samples.begin(), samples.end());
				return samples[samples.size() / 2];
			};

			const DvFidelity::RawPrimaries p3 = PrimariesP3D65();
			const DvDolbyStyle::Curve dmCurve = DvDolbyStyle::Build(
				DvMath::PqFromNits(0.005), DvMath::PqFromNits(100.0), DvMath::PqFromNits(4000.0),
				DvMath::PqFromNits(0.005), DvMath::PqFromNits(600.0));

			const double noHookMs = measureMedianMs(false);

			DvTrimSelection::ExtParams baseTrim;
			baseTrim.base.slope = 1.05;
			baseTrim.base.chromaWeight = +0.25;
			baseTrim.base.saturationGain = 1.08;

			// 1. Pre-T2.1 mode (dv_tm_active = 0, dv_hue_ictcp = 0):
			ConfigureTrimsShader(hook, baseTrim, PL_COLOR_PRIM_DISPLAY_P3, p3, true, 600.0, 2.4, DvFidelity::ToneCurveParams(), false);
			const double preT2PassMs = measureMedianMs(true) - noHookMs;

			// 2. Post-T2.1 mode (dv_tm_active = 1, Mobius inverse active, dv_hue_ictcp = 0):
			ConfigureTrimsShader(hook, baseTrim, PL_COLOR_PRIM_DISPLAY_P3, p3, true, 600.0, 2.4, dmCurve.ToToneCurveParams(), false);
			const double postT2MobiusPassMs = measureMedianMs(true) - noHookMs;

			// 3. Full T2.1 + T2.2 L8 6-primary ICtCp sector lookup + rotation active (dv_hue_ictcp = 1):
			DvTrimSelection::ExtParams fullL8 = baseTrim;
			fullL8.midContrast = 0.12;
			fullL8.clipTrim = -0.08;
			const double s6[6] = { 1.15, 0.95, 1.10, 1.00, 1.12, 0.96 };
			const double h6[6] = { 4.0, -3.0, 5.0, 0.0, -4.0, 3.0 };
			for (int k = 0; k < 6; ++k) { fullL8.saturation[k] = s6[k]; fullL8.hueDegrees[k] = h6[k]; }
			ConfigureTrimsShader(hook, fullL8, PL_COLOR_PRIM_DISPLAY_P3, p3, true, 600.0, 2.4, dmCurve.ToToneCurveParams(), true);
			const double postT2FullL8PassMs = measureMedianMs(true) - noHookMs;

			pl_tex_destroy(gpu, &dstTex);
			pl_tex_destroy(gpu, &srcTex);

			char report[512];
			std::snprintf(report, sizeof(report),
				"[DV-FID-T2 4K Hardware GPU Timing (%dx%d, %d frames)]\n"
				"  Baseline (no hook):                     %.3f ms\n"
				"  DV trims ICtCp (dv_tm_active=0):        pass=%.3f ms\n"
				"  DV trims ICtCp + T2.1 Mobius inverse:   pass=%.3f ms (delta=%+.3f ms)\n"
				"  DV trims ICtCp + T2.1 + T2.2 L8 6-axis: pass=%.3f ms (delta=%+.3f ms vs base ICtCp)\n",
				kW, kH, kFrames, noHookMs, preT2PassMs,
				postT2MobiusPassMs, postT2MobiusPassMs - preT2PassMs,
				postT2FullL8PassMs, postT2FullL8PassMs - preT2PassMs);
			Logger::WriteMessage(report);
			constexpr double kFrameBudget60HzMs = 1000.0 / 60.0;
			Assert::IsTrue(postT2MobiusPassMs < kFrameBudget60HzMs && postT2FullL8PassMs < kFrameBudget60HzMs,
				L"4K DV trims pass cost must remain inside real-time 4K60 (16.67 ms) frame budget");
		}

		// Carbon M1 regression test:
		// (a) ApplyL5PeakDetectCrop normalizes L5 relative to active renderImage.crop (no double-crop after
		//     automatic_crop settles) AND intersects with any pre-existing tighter analysis_crop (preserving
		//     hdrPeakAnalysisPictureOnly top-band subtitle guards) rather than blindly overwriting it;
		// (b) EffectiveDvMetadataForStage gates both LED APL L5 bounds (CoreSegments.inl:275) and peak_detect
		//     L5 analysis_crop (CoreSegments.inl:569) on !OriginalPathway() && dvVpMapping so
		//     dv_display_mapping="original" (and R12B/R12L non-VP containers) stays 100% untouched.
		BEGIN_TEST_METHOD_ATTRIBUTE(Tier2M1L5PeakDetectCropBasisSubtitleIntersectionAndDvVpMappingGate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Tier2M1L5PeakDetectCropBasisSubtitleIntersectionAndDvVpMappingGate)
		{
			using namespace DvFidelityTier2Support;
			constexpr int kW = 3840, kH = 2160, kBar = 280;
			DolbyVisionTunnelFrameMetadata dmL5;
			dmL5.valid = true;
			dmL5.hasActiveArea = true;
			dmL5.activeAreaLeft = 0;
			dmL5.activeAreaRight = 0;
			dmL5.activeAreaTop = kBar;
			dmL5.activeAreaBottom = kBar;

			FallbackRegistry reg;
			DvHostStage stage(NoShaderLoader(), reg.Engage(), reg.Release());

			// Mandatory in-test negative control: naive full-raster normalization blindly writes
			// [0, 280/2160, 1, 1880/2160], double-cropping settled 2.39:1 picture by ~25.9% AND
			// widening a 0.75 top-band subtitle guard out to 0.87037:
			const float naiveY0 = static_cast<float>(kBar) / static_cast<float>(kH);
			const float naiveY1 = static_cast<float>(kH - kBar) / static_cast<float>(kH);
			Assert::IsTrue(naiveY0 > 0.12f && naiveY1 > 0.87f,
				L"negative control: naive full-raster overwrite double-crops settled picture and widens subtitle guard");

			// (a1) Post-settle automatic_crop matching L5 (renderImage.crop = [0, 280, 3840, 1880]), no prior crop:
			// Must leave peak_detect_params untouched (ZERO double-crop).
			const pl_rect2df settledCrop = { 0.0f, static_cast<float>(kBar), static_cast<float>(kW), static_cast<float>(kH - kBar) };
			pl_peak_detect_params baseEmpty = pl_peak_detect_default_params;
			baseEmpty.analysis_crop = {};
			pl_render_params fpSettled = pl_render_default_params;
			fpSettled.peak_detect_params = &baseEmpty;
			stage.ApplyL5PeakDetectCrop(false, 0, 0, 0, 0, &dmL5, kW, kH, fpSettled, &settledCrop);
			Assert::IsTrue(fpSettled.peak_detect_params == &baseEmpty,
				L"M1: settled automatic_crop matching L5 must not double-crop peak_detect analysis_crop");
			Assert::AreEqual(0.0f, fpSettled.peak_detect_params->analysis_crop.y0, 0.0f);
			Assert::AreEqual(0.0f, fpSettled.peak_detect_params->analysis_crop.y1, 0.0f);

			// (a2) Post-settle automatic_crop + tighter hdrPeakAnalysisPictureOnly top-band subtitle guard [0, 0, 1, 0.75]:
			// Must preserve exact [0, 0, 1, 0.75] untouched (must NOT widen y1 to naiveY1=0.87037).
			pl_peak_detect_params baseSubGuard = pl_peak_detect_default_params;
			baseSubGuard.analysis_crop = { 0.0f, 0.0f, 1.0f, 0.75f };
			pl_render_params fpSettledSub = pl_render_default_params;
			fpSettledSub.peak_detect_params = &baseSubGuard;
			stage.ApplyL5PeakDetectCrop(false, 0, 0, 0, 0, &dmL5, kW, kH, fpSettledSub, &settledCrop);
			Assert::IsTrue(fpSettledSub.peak_detect_params == &baseSubGuard,
				L"M1: settled crop + tighter subtitle guard must stay untouched");
			Assert::AreEqual(0.0f, fpSettledSub.peak_detect_params->analysis_crop.y0, 0.0f);
			Assert::AreEqual(0.75f, fpSettledSub.peak_detect_params->analysis_crop.y1, 0.0f);

			// Full raster (pre-settle) + tighter top-band subtitle guard [0, 0, 1, 0.75]:
			// Must cut top bar (y0 = 280/2160) AND intersect to preserve tighter bottom subtitle guard (y1 = 0.75).
			const pl_rect2df fullCrop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };
			pl_render_params fpFullSub = pl_render_default_params;
			fpFullSub.peak_detect_params = &baseSubGuard;
			stage.ApplyL5PeakDetectCrop(false, 0, 0, 0, 0, &dmL5, kW, kH, fpFullSub, &fullCrop);
			Assert::IsTrue(fpFullSub.peak_detect_params != &baseSubGuard);
			Assert::AreEqual(0.0f, fpFullSub.peak_detect_params->analysis_crop.x0, 1e-6f);
			Assert::AreEqual(naiveY0, fpFullSub.peak_detect_params->analysis_crop.y0, 1e-6f);
			Assert::AreEqual(1.0f, fpFullSub.peak_detect_params->analysis_crop.x1, 1e-6f);
			Assert::AreEqual(0.75f, fpFullSub.peak_detect_params->analysis_crop.y1, 1e-6f,
				L"M1: intersection must preserve tighter bottom subtitle guard 0.75 vs naive 0.87037");
			Assert::AreEqual(0.0f, baseSubGuard.analysis_crop.y0, 0.0f, L"shared baseSubGuard remains unmodified");

			// (a3) Partially narrowed automatic_crop (renderImage.crop = [0, 140, 3840, 2020]) + L5=280 + subtitle guard 0.75:
			// Normalized L5 inside partialCrop (height 1880): y0 = 140/1880, y1 = 1740/1880 (~0.9255).
			// Intersected with [0, 0, 1, 0.75] => exact [0, 140/1880, 1, 0.75].
			const pl_rect2df partialCrop = { 0.0f, 140.0f, static_cast<float>(kW), static_cast<float>(kH - 140) };
			pl_render_params fpPartialSub = pl_render_default_params;
			fpPartialSub.peak_detect_params = &baseSubGuard;
			stage.ApplyL5PeakDetectCrop(false, 0, 0, 0, 0, &dmL5, kW, kH, fpPartialSub, &partialCrop);
			Assert::IsTrue(fpPartialSub.peak_detect_params != &baseSubGuard);
			Assert::AreEqual(0.0f, fpPartialSub.peak_detect_params->analysis_crop.x0, 1e-6f);
			Assert::AreEqual(140.0f / 1880.0f, fpPartialSub.peak_detect_params->analysis_crop.y0, 1e-6f);
			Assert::AreEqual(1.0f, fpPartialSub.peak_detect_params->analysis_crop.x1, 1e-6f);
			Assert::AreEqual(0.75f, fpPartialSub.peak_detect_params->analysis_crop.y1, 1e-6f);

			// (a4) Disjoint pre-existing analysis_crop (strictly inside top black bar y in [0, 0.08]) vs L5 (y0 = 0.1296):
			// Empty intersection must leave peak_detect_params untouched (never pass empty/inverted rect to libplacebo).
			pl_peak_detect_params baseDisjoint = pl_peak_detect_default_params;
			baseDisjoint.analysis_crop = { 0.0f, 0.0f, 1.0f, 0.08f };
			pl_render_params fpDisjoint = pl_render_default_params;
			fpDisjoint.peak_detect_params = &baseDisjoint;
			stage.ApplyL5PeakDetectCrop(false, 0, 0, 0, 0, &dmL5, kW, kH, fpDisjoint, &fullCrop);
			Assert::IsTrue(fpDisjoint.peak_detect_params == &baseDisjoint,
				L"M1: disjoint existing analysis_crop vs L5 must leave peak_detect_params untouched");

			// (b) dvVpMapping gate (CoreSegments.inl:188, 275, 569):
			// When dv_display_mapping="original" (or non-VP R12B container) with VP-V slots active (!OriginalPathway),
			// dvVpMapping == false -> EffectiveDvMetadataForStage returns nullptr -> both LED APL L5 bounds
			// and ApplyL5PeakDetectCrop are skipped cleanly.
			const bool dvVpMappingOriginal = stage.SyncContainer(true, "", "original");
			const bool dvVpMappingR12B = stage.SyncContainer(true, "R12B", "vp");
			const bool dvVpMappingActive = stage.SyncContainer(true, "", "vp");
			Assert::IsFalse(dvVpMappingOriginal);
			Assert::IsFalse(dvVpMappingR12B);
			Assert::IsTrue(dvVpMappingActive);

			const DolbyVisionTunnelFrameMetadata* dmWhenOrigMapping =
				DvHostFidelity::EffectiveDvMetadataForStage(false, dvVpMappingOriginal, &dmL5);
			const DolbyVisionTunnelFrameMetadata* dmWhenR12B =
				DvHostFidelity::EffectiveDvMetadataForStage(false, dvVpMappingR12B, &dmL5);
			const DolbyVisionTunnelFrameMetadata* dmWhenOriginalPathway =
				DvHostFidelity::EffectiveDvMetadataForStage(true, dvVpMappingActive, &dmL5);
			const DolbyVisionTunnelFrameMetadata* dmWhenActive =
				DvHostFidelity::EffectiveDvMetadataForStage(false, dvVpMappingActive, &dmL5);

			Assert::IsNull(dmWhenOrigMapping, L"M1: dv_display_mapping=original must suppress L5 host-stage metadata");
			Assert::IsNull(dmWhenR12B, L"M1: R12B non-VP container must suppress L5 host-stage metadata");
			Assert::IsNull(dmWhenOriginalPathway, L"OriginalPathway must suppress L5 host-stage metadata");
			Assert::IsTrue(dmWhenActive == &dmL5, L"positive control: active VP DV mapping forwards L5 metadata");

			// Confirm both downstream consumers (LED APL ResolveActivePictureBounds + ApplyL5PeakDetectCrop)
			// stay 100% untouched when gated off by dvVpMapping == false:
			int l = 0, t = 0, r = kW, b = kH;
			Assert::IsFalse(DvFidelity::ResolveActivePictureBounds(false, 0, 0, 0, 0, dmWhenOrigMapping, kW, kH, l, t, r, b),
				L"M1: LED APL bounds must ignore L5 when dv_display_mapping=original");
			pl_render_params fpOrigMapping = pl_render_default_params;
			fpOrigMapping.peak_detect_params = &baseEmpty;
			stage.ApplyL5PeakDetectCrop(false, 0, 0, 0, 0, dmWhenOrigMapping, kW, kH, fpOrigMapping, &fullCrop);
			Assert::IsTrue(fpOrigMapping.peak_detect_params == &baseEmpty,
				L"M1: ApplyL5PeakDetectCrop must stay untouched when dv_display_mapping=original");

			// Positive control: with dmWhenActive (&dmL5) on full raster, both consumers engage:
			Assert::IsTrue(DvFidelity::ResolveActivePictureBounds(false, 0, 0, 0, 0, dmWhenActive, kW, kH, l, t, r, b));
			Assert::AreEqual(kBar, t);
			Assert::AreEqual(kH - kBar, b);
			pl_render_params fpActive = pl_render_default_params;
			fpActive.peak_detect_params = &baseEmpty;
			stage.ApplyL5PeakDetectCrop(false, 0, 0, 0, 0, dmWhenActive, kW, kH, fpActive, &fullCrop);
			Assert::IsTrue(fpActive.peak_detect_params != &baseEmpty);
			Assert::AreEqual(naiveY0, fpActive.peak_detect_params->analysis_crop.y0, 1e-6f);
			Assert::AreEqual(naiveY1, fpActive.peak_detect_params->analysis_crop.y1, 1e-6f);
		}
	};
}
