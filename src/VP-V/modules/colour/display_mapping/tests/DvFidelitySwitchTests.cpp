// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// R2-FIX-DVFID H1 / M2 / M3 (opus audit 2026-11-28): the DV metadata fidelity switches (owner rule 115 COLOUR 23: each
// display-mapping behaviour behind its own switch, off until judged). Production paths: the settings reader and the
// Original overlay (VpvRendererSettings), and DvHostFidelity fed by the real tunnel formatter's DM and DV-FID sidecar
// (ETSI packets from the independent dv_loopback packer). The renderer-level proof (the shipped DLL, CoreSegments)
// is RendererCaptureHarnessTests::DvFidelityDefaultsRenderTheBaseTunnelPicture.
#include "pch.h"
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <RendererProfileConfig.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/modules/colour/display_mapping/DmCurve.h>
#include <VP-V/modules/colour/display_mapping/DvHostFidelity.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/colour/display_mapping/DvTrimSelection.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/input/signal/DvFidelityMetadata.h>
#include <VP-V/modules/input/signal/DvTunnelMetadataExtension.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionTunnelFormatter.h>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>
#include <VP-V/modules/input/signal/dv_loopback/DvLoopbackHarness.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <Windows.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace DvFidelitySwitchSupport
	{
		constexpr uint32_t kW = 640, kH = 120;
		inline uint16_t Pq12(double nits) { return static_cast<uint16_t>(std::lround(DvMath::PqFromNits(nits) * 4095.0)); }

		struct Decoded
		{
			VpvDolbyVisionMetadata dm;
			DvFidelity::FrameExtension ext;
		};

		// A real tunnel picture with L1, L3, L5, L9 index 0 and scene_refresh_flag 1, decoded by the production formatter.
		inline Decoded DecodeRichDm()
		{
			DvLoopback::DmFields dm = DvLoopback::DmFields::Ipt();
			dm.sceneRefresh = 1;
			dm.ext.push_back(DvLoopback::Ext::L1(62, Pq12(600.0), Pq12(80.0)));
			dm.ext.push_back(DvLoopback::Ext::Raw(3, { 0x08, 0x00, 0x08, 0x60, 0x08, 0x10 }));
			dm.ext.push_back(DvLoopback::Ext::L5(0, 0, 12, 12));
			dm.ext.push_back(DvLoopback::Ext::Raw(9, { 0 }));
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
			VpvDolbyVisionTunnelFormatter formatter;
			formatter.SetMetadataExtension(std::make_shared<DvTunnelMetadataExtension>());
			formatter.SetBugHuntFixes(true);
			VideoStateComPtr state = new VideoState();
			state->valid = true;
			state->displayMode = std::make_shared<DisplayMode>(kW, kH, false, 24000, 1001);
			state->videoFrameEncoding = VideoFrameEncoding::R210;
			state->dolbyVisionTunnel = true;
			formatter.OnVideoState(state);
			Assert::IsTrue(formatter.AnalyzeFrame(VideoFrame(r210.data(), 1, 0, nullptr)) == VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
			Decoded d;
			d.dm = formatter.GetVpvDolbyVisionMetadata();
			d.ext = formatter.GetDolbyVisionFidelityMetadata();
			Assert::IsTrue(d.dm.valid && d.dm.hasSceneMetadata && d.dm.hasL9 && d.dm.hasActiveArea, L"the DM carries L1, L9 and L5");
			Assert::IsTrue(d.ext.hasL3 && d.ext.sceneRefreshFlag, L"the sidecar carries L3 and the scene refresh");
			return d;
		}

		inline pl_frame DvPicture()
		{
			pl_frame f = {};
			f.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			f.color.primaries = PL_COLOR_PRIM_BT_2020;
			f.color.transfer = PL_COLOR_TRC_PQ;
			f.color.hdr.max_luma = 1000.0f;
			f.color.hdr.min_luma = 0.005f;
			f.color.hdr.max_pq_y = 0.75f;
			f.color.hdr.avg_pq_y = 0.25f;
			return f;
		}

		inline DvHostFidelity::FrameInputs Inputs(const Decoded& d, const DvFidelity::Switches& sw, uint64_t sequence = 1)
		{
			DvHostFidelity::FrameInputs in;
			in.dm = &d.dm;
			in.ext = &d.ext;
			in.switches = sw;
			in.dolbyStyleWanted = true;
			in.isFreshFrame = true;
			in.sourceSequence = sequence;
			return in;
		}
	}

	TEST_CLASS(DvFidelitySwitchTests)
	{
	public:
		// Each switch is its own key: default off, read on, forced off by the Original pathway (also listed there).
		TEST_METHOD(EverySwitchIsItsOwnKeyDefaultOffAndOffOnTheOriginalPathway)
		{
			const VpvRenderer::Fields defaults{};
			Assert::IsFalse(defaults.dvFidelity.Any(), L"every DV metadata switch defaults off");
			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			const std::string path = std::string(dir) + "vpv_dvfid_switches_" + std::to_string(GetCurrentProcessId()) + ".cfg";
			{
				std::ofstream out(path, std::ios::trunc | std::ios::binary);
				out << "[vprenderer.Default]\n";
				const DvFidelity::SwitchKey* keys = DvFidelity::SwitchKeys();
				for (size_t i = 0; i < DvFidelity::SwitchCount(); ++i)
					out << keys[i].key << ": on\n";
			}
			ConfigFile cfg;
			Assert::IsTrue(cfg.Load(path, ConfigFile::ReadPolicy::Fresh));
			std::string err;
			const bool valid = Vpv::SidecarConfig::ValidateVpvConfig(cfg, err);
			VpvRenderer::Fields on{};
			VpvRendererSettings::ReadProfile(cfg, "vprenderer.Default", "Default", false, on);
			std::remove(path.c_str());
			Assert::IsTrue(valid, (L"the VP-V sidecar schema accepts the switches: " + std::wstring(err.begin(), err.end())).c_str());
			const DvFidelity::SwitchKey* keys = DvFidelity::SwitchKeys();
			Assert::IsTrue(DvFidelity::SwitchCount() > 0, L"at least one DV fidelity switch exists");
			Assert::IsFalse(RendererProfileConfig::ValidateBaseSetting(keys[0].key, "on"),
				L"Bill purity negative control: Bill's base validator must not accept VP-V DV fidelity switches");
			for (size_t i = 0; i < DvFidelity::SwitchCount(); ++i)
			{
				const std::string key = keys[i].key;
				Assert::IsTrue(on.dvFidelity.*(keys[i].member), (L"read on: " + std::wstring(key.begin(), key.end())).c_str());
				bool listed = false;
				for (const auto& o : OriginalPathway::Overrides())
					listed = listed || (key == o.key && std::string(o.value) == "off");
				Assert::IsTrue(listed, (L"OriginalPathway.h lists off: " + std::wstring(key.begin(), key.end())).c_str());
			}
			VpvRenderer::Fields original = on;
			original.pipelineOriginalPathway = true;
			VpvRendererSettings::PostLoad(original, false, nullptr);
			Assert::IsFalse(original.dvFidelity.Any(), L"the Original pathway forces every switch off");
		}

		// H1: with every switch off the production helper leaves the picture byte-identical (the base), with a real DM.
		TEST_METHOD(SwitchesOffLeaveThePictureAndColourMapUntouched)
		{
			using namespace DvFidelitySwitchSupport;
			const Decoded d = DecodeRichDm();
			DvHostFidelity::FrameState st;
			pl_frame image = DvPicture();
			const pl_frame before = image;
			DvHostFidelity::PrepareDvFidelityFrame(st, image, Inputs(d, DvFidelity::Switches()));
			Assert::AreEqual(0, std::memcmp(&before.color, &image.color, sizeof(image.color)), L"hdr / primaries untouched");
			Assert::IsFalse(st.authoritativeDvL1);
			Assert::IsFalse(st.lastFrameSceneRefresh);
			DvHostFidelity::ColorMapSwitchState cm;
			pl_color_map_params params = pl_color_map_default_params;
			const pl_color_map_params paramsBefore = params;
			DvHostFidelity::ApplyColorMapSwitch(cm, params, false, false);
			Assert::AreEqual(0, std::memcmp(&paramsBefore, &params, sizeof(params)), L"colour map untouched");
			Assert::IsTrue(DvHostFidelity::StatusText(DvFidelity::Switches(), st, cm).empty(), L"no status line: the base's");
			// The trims selection with the switches off is the plain Select (base) whatever extension / gamut is handed in.
			const DvTrimSelection::Selection a = DvTrimSelection::Select(d.dm, 600.0);
			const DvFidelity::Switches off;
			const DvTrimSelection::Selection b = DvTrimSelection::Select(d.dm, 600.0, DvFidelity::GamutClass::DciP3, &d.ext, &off);
			Assert::IsTrue(a.level == b.level && a.apply == b.apply && a.lowerIndex == b.lowerIndex && a.upperIndex == b.upperIndex);
		}

		// Each switch acts alone (positive controls for the off test above).
		TEST_METHOD(EachSwitchActsOnlyOnItsOwnBehaviour)
		{
			using namespace DvFidelitySwitchSupport;
			const Decoded d = DecodeRichDm();
			{
				DvFidelity::Switches sw; sw.l9Primaries = true;
				DvHostFidelity::FrameState st;
				pl_frame image = DvPicture();
				DvHostFidelity::PrepareDvFidelityFrame(st, image, Inputs(d, sw));
				Assert::AreEqual(0.68f, image.color.hdr.prim.red.x, 1e-6f, L"L9 index 0 = P3-D65 in hdr.prim");
				Assert::AreEqual(0.75f, image.color.hdr.max_pq_y, L"L1 untouched without dv_l1_authority");
				Assert::IsFalse(st.authoritativeDvL1);
			}
			{
				DvFidelity::Switches sw; sw.l1Authority = true;
				DvHostFidelity::FrameState st;
				pl_frame image = DvPicture();
				DvHostFidelity::PrepareDvFidelityFrame(st, image, Inputs(d, sw));
				Assert::IsTrue(st.authoritativeDvL1);
				Assert::AreEqual(static_cast<float>(Pq12(600.0)) / 4095.0f, image.color.hdr.max_pq_y, 1e-6f, L"L1 max (no L3 without its switch)");
				Assert::AreEqual(0.0f, image.color.hdr.prim.red.x, L"no L9 without its switch");
				Assert::AreEqual(0.005f, image.color.hdr.min_luma, L"no per-scene black without dv_l3_scene_min");
			}
			{
				DvFidelity::Switches sw; sw.l1Authority = true; sw.l3SceneMin = true;
				DvHostFidelity::FrameState st;
				pl_frame image = DvPicture();
				DvHostFidelity::PrepareDvFidelityFrame(st, image, Inputs(d, sw));
				Assert::AreEqual(static_cast<float>(Pq12(600.0) + 96) / 4095.0f, image.color.hdr.max_pq_y, 1e-6f, L"L1 + L3 offset");
				Assert::AreNotEqual(0.005f, image.color.hdr.min_luma, L"per-scene black written");
			}
			// C1-AUDIT-FIX HIGH-2: dv_l3_scene_min ON ALONE (l1Authority off, dolby_style) must apply L3 max/avg offsets
			// and bounded min_luma without setting authoritativeDvL1 or overwriting scene_max / scene_avg.
			{
				DvFidelity::Switches sw; sw.l3SceneMin = true;
				DvHostFidelity::FrameState st;
				pl_frame image = DvPicture();
				DvHostFidelity::PrepareDvFidelityFrame(st, image, Inputs(d, sw));
				Assert::IsFalse(st.authoritativeDvL1, L"l3SceneMin alone must not suppress peak detection");
				Assert::AreEqual(static_cast<float>(Pq12(600.0) + 96) / 4095.0f, image.color.hdr.max_pq_y, 1e-6f,
					L"HIGH-2: l3SceneMin alone applies L3 max offset to hdr.max_pq_y");
				Assert::AreEqual(static_cast<float>(Pq12(80.0) + 16) / 4095.0f, image.color.hdr.avg_pq_y, 1e-6f,
					L"HIGH-2: l3SceneMin alone applies L3 avg offset to hdr.avg_pq_y");
				Assert::AreNotEqual(0.005f, image.color.hdr.min_luma, L"HIGH-2: l3SceneMin alone writes bounded per-scene black");
				Assert::AreEqual(0.0f, image.color.hdr.scene_avg, 0.0f, L"HIGH-2: scene_avg untouched without dv_l1_authority");
				Assert::AreEqual(0.0f, image.color.hdr.scene_max[0], 0.0f, L"HIGH-2: scene_max untouched without dv_l1_authority");
				Assert::AreEqual(0.0f, image.color.hdr.prim.red.x, L"no L9 without its switch");

				// Negative control: under libplacebo (dolbyStyleWanted = false), dv_l3_scene_min leaves picture untouched.
				DvHostFidelity::FrameState stLib;
				pl_frame imageLib = DvPicture();
				DvHostFidelity::FrameInputs inLib = Inputs(d, sw);
				inLib.dolbyStyleWanted = false;
				DvHostFidelity::PrepareDvFidelityFrame(stLib, imageLib, inLib);
				Assert::AreEqual(0.75f, imageLib.color.hdr.max_pq_y, L"l3SceneMin inactive under libplacebo");
				Assert::AreEqual(0.25f, imageLib.color.hdr.avg_pq_y, L"l3SceneMin inactive under libplacebo");
				Assert::AreEqual(0.005f, imageLib.color.hdr.min_luma, L"l3SceneMin min_luma inactive under libplacebo");
			}
			{
				DvFidelity::Switches sw; sw.l8Targets = true;
				VpvDolbyVisionMetadata dm;
				dm.valid = true;
				dm.sourceMinPq = 62;
				dm.sourceMaxPq = Pq12(4000.0);
				VpvDolbyVisionMetadata::Trim l2; l2.level = 2; l2.targetMaxPq = Pq12(1000.0); l2.slope = 2300;
				l2.offset = l2.power = l2.chromaWeight = l2.saturationGain = 2048;
				VpvDolbyVisionMetadata::Trim l8 = l2; l8.level = 8; l8.targetMaxPq = 0; l8.targetDisplayIndex = 48; l8.slope = 1800;
				dm.trims[0] = l2; dm.trims[1] = l8; dm.trimCount = 2;
				Assert::IsTrue(DvTrimSelection::Select(dm, 1000.0).level == DvTrimSelection::Level::L2, L"off: base");
				Assert::IsTrue(DvTrimSelection::Select(dm, 1000.0, DvFidelity::GamutClass::Unknown, nullptr, &sw).level == DvTrimSelection::Level::L8,
					L"dv_l8_targets on: preset 48 (1000 nits) resolves");
			}
		}

		// M3 (Gemini T1 M1): with Bill's temporal renderer mixing, every metadata switch holds off (no mixed state) and says so.
		TEST_METHOD(TemporalRendererHoldsEverySwitchVisibly)
		{
			using namespace DvFidelitySwitchSupport;
			const Decoded d = DecodeRichDm();
			DvHostFidelity::FrameState st;
			pl_frame image = DvPicture();
			const pl_frame before = image;
			DvHostFidelity::FrameInputs in = Inputs(d, DvFidelity::AllSwitchesOn());
			in.temporalActive = true;
			DvHostFidelity::PrepareDvFidelityFrame(st, image, in);
			Assert::AreEqual(0, std::memcmp(&before.color, &image.color, sizeof(image.color)), L"nothing written into a frame the history ignores");
			Assert::IsFalse(st.authoritativeDvL1, L"peak detection is not removed");
			Assert::IsTrue(st.heldByTemporal);
			const std::string status = DvHostFidelity::StatusText(in.switches, st, DvHostFidelity::ColorMapSwitchState());
			Assert::IsTrue(status.find("held off") != std::string::npos, L"visible: held off");
		}

		// Review M-3: the temporal hold names exactly the switches it holds (the ones that write the picture's metadata or the
		// colour map: dv_l1_authority, dv_l1_cie_y, dv_l3_scene_min, dv_l9_primaries, dv_scene_refresh_reset); the others
		// keep acting under smooth motion / deinterlace and must not be reported as held.
		TEST_METHOD(TemporalHoldNamesOnlyTheHeldSwitches)
		{
			using namespace DvFidelitySwitchSupport;
			const Decoded d = DecodeRichDm();
			auto heldClause = [&](const DvFidelity::Switches& sw)
			{
				DvHostFidelity::FrameState st;
				pl_frame image = DvPicture();
				DvHostFidelity::FrameInputs in = Inputs(d, sw);
				in.temporalActive = true;
				DvHostFidelity::PrepareDvFidelityFrame(st, image, in);
				const std::string status = DvHostFidelity::StatusText(sw, st, DvHostFidelity::ColorMapSwitchState());
				const size_t at = status.find("held off");
				return at == std::string::npos ? std::string() : status.substr(at, status.find(';', at) - at);
			};
			DvFidelity::Switches l5Only; l5Only.l5Bounds = true;
			Assert::IsTrue(heldClause(l5Only).empty(), L"dv_l5_bounds keeps acting: nothing is held");
			const std::string held = heldClause(DvFidelity::AllSwitchesOn());
			for (const char* k : { "dv_l1_authority", "dv_l1_cie_y", "dv_l3_scene_min", "dv_l9_primaries", "dv_scene_refresh_reset" })
				Assert::IsTrue(held.find(k) != std::string::npos, (L"named as held: " + std::wstring(k, k + std::strlen(k))).c_str());
			for (const char* k : { "dv_l5_bounds", "dv_ms_weight", "dv_l8_targets", "dv_l8_gamut_match", "dv_l254_trim_level",
				"dv_trims_ictcp_hue", "dv_trims_tone_chroma", "dv_l11_whitepoint", "dv_resync_relatch" })
				Assert::IsTrue(held.find(k) == std::string::npos, (L"not held: " + std::wstring(k, k + std::strlen(k))).c_str());
		}

		// M2: a source that sets scene_refresh_flag on every picture triggers at most one reset per guard interval; with
		// dv_l1_authority (peak detection unused) the reset never flushes (no renderer needed here: none is passed).
		TEST_METHOD(SceneRefreshResetIsRateGuardedAndCounted)
		{
			using namespace DvFidelitySwitchSupport;
			const Decoded d = DecodeRichDm();
			DvFidelity::Switches sw; sw.sceneRefreshReset = true;
			DvHostFidelity::FrameState st;
			int resetsSeen = 0;
			for (uint64_t seq = 1; seq <= 6; ++seq)
			{
				pl_frame image = DvPicture();
				DvHostFidelity::PrepareDvFidelityFrame(st, image, Inputs(d, sw, seq));
				resetsSeen += st.lastFrameSceneRefresh ? 1 : 0;
			}
			Assert::AreEqual(1, resetsSeen, L"one reset inside the guard interval (CAM16 cut too)");
			Assert::AreEqual<uint64_t>(1, st.resets);
			Assert::AreEqual<uint64_t>(5, st.resetsSuppressed);
			const std::string status = DvHostFidelity::StatusText(sw, st, DvHostFidelity::ColorMapSwitchState());
			Assert::IsTrue(status.find("5 suppressed") != std::string::npos, L"the suppressed resets are shown");
		}
		// L1 (audit): the shader's DV_ICTCP_PHI literal is pinned to the CPU derivation (DvFidelity::IctcpPrimaryAnglesDeg),
		// so the GPU path of dv_trims_ictcp_hue cannot drift from the CPU reference. Read from the repository's shader.
		// R2-FIX-DVFID-W6 (colour-output-drive.md MEDIUM-3): the H1 restore order (5dd07ece3) pinned THROUGH DvHostStage.
		// PrepareToneAndTrims must set the P4 contrast recovery (m_mapSwitch) BEFORE DvHostFidelity::ApplyColorMapSwitch
		// reads it for the beta film_strength rule (recovery > 0 keeps the configured film_strength, 0 zeroes it). Swapping the
		// two makes frame 2 see frame 1's recovery and frame 3 see frame 2's: both beta assertions below then fail.
		// With every switch off the stage must leave film_strength / dynamic_target / metadata as configured and give the W6
		// P14 recovery (RecoveryFromNeed without ms_weight). film_strength exists only in libplacebo-388: the order assertions
		// run in VideoProcessor-TestBeta.dll (VPTestLibplacebo=beta); the standard DLL checks the recovery sequence only.
		TEST_METHOD(DvHostStageKeepsTheH1RestoreOrder)
		{
			using Trim = VpvDolbyVisionMetadata::Trim;
			struct Registry
			{
				std::map<std::string, std::string> engaged;
				DvHostStage::Engage Engage() { return [this](const char* id, const std::string& r) { engaged[id] = r; }; }
				DvHostStage::Release Release() { return [this](const char* id) { engaged.erase(id); }; }
			};
			const CustomHookChain::Loader noShaders{
				[](const std::string&, std::string&, std::string& reason) { reason = "not loaded"; return false; },
				[](const std::string&) -> const pl_hook* { return nullptr; },
				[](const pl_hook*& h) { h = nullptr; } };
			auto l8 = [](int16_t ms) { Trim t; t.level = 8; t.targetDisplayIndex = 1; t.slope = t.offset = t.power = 2048; t.chromaWeight = t.saturationGain = 2048; t.msWeight = ms; return t; };
			SourceIdentity::ClassicalQuality snap{};
			snap.reading = true;
			snap.bitrateQuality = 0.20;   // a source that needs contrast recovery (P14)
			const SourceIdentity::QualityView noisy = SourceIdentity::View(nullptr, snap, false, 0);
			const float configured = 0.30f;
			const double w6Recovery = DmCurve::RecoveryFromNeed(noisy, configured).value;
			Assert::IsTrue(w6Recovery > 0.0, L"fixture: the P14 need asks for recovery");

			VpvDolbyVisionMetadata dm{};
			dm.valid = true;
			dm.sourceMinPq = 62;
			dm.sourceMaxPq = DvFidelitySwitchSupport::Pq12(4000.0);
			dm.hasSceneMetadata = true;
			dm.sceneMinPq = 62;
			dm.sceneAvgPq = DvFidelitySwitchSupport::Pq12(100.0);
			dm.sceneMaxPq = DvFidelitySwitchSupport::Pq12(3000.0);
			DvFidelity::FrameExtension msNeutral{}, msZero{};
			msNeutral.l8Trims[msNeutral.l8TrimCount++] = l8(2048);   // 1.0x: recovery stays the P14 need
			msZero.l8Trims[msZero.l8TrimCount++] = l8(0);           // 0x: recovery 0
			pl_frame image{};
			image.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			image.color = pl_color_space_hdr10;
			pl_frame target{};
			target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
			target.color.transfer = PL_COLOR_TRC_PQ;
			target.color.hdr.max_luma = 100.0f;
			CustomHookChain::TemplateValues tmpl;
			bool trimsWanted = false;
			DvHostStage::ParameterList trimsParams;
			VideoState vstate;
			const std::string dolby = "dolby_style", curve = "spline", folder;

			auto run = [&](DvHostStage& stage, pl_color_map_params& cmp, const DvFidelity::Switches& sw, const DvFidelity::FrameExtension* ext, uint64_t seq)
			{
				DvHostFidelity::FrameInputs in;
				in.dm = &dm; in.ext = ext; in.switches = sw; in.dolbyStyleWanted = true; in.isFreshFrame = true; in.sourceSequence = seq;
				stage.PrepareDvFidelityFrame(image, in);
				stage.PrepareToneAndTrims({ dolby, false, curve, folder, true, image, target, &dm, 2.4, vstate, nullptr, seq, true, &noisy, ext },
					cmp, tmpl, trimsWanted, trimsParams);
			};
			auto configuredParams = [&]() {
				pl_color_map_params cmp = pl_color_map_default_params;
				cmp.metadata = PL_HDR_METADATA_HDR10;
				cmp.contrast_recovery = configured;
#if defined(VP_LIBPLACEBO_BETA)
				cmp.dynamic_target = true;
				cmp.film_strength = 0.38f;
#endif
				return cmp;
			};

			// 1. Switches on (dv_ms_weight + dv_l1_authority): recovery > 0 -> 0 -> > 0; film_strength must follow THIS frame's recovery.
			{
				Registry reg;
				DvHostStage stage(noShaders, reg.Engage(), reg.Release());
				pl_color_map_params cmp = configuredParams();
				const DvFidelity::Switches on = DvFidelity::AllSwitchesOn();
				run(stage, cmp, on, &msNeutral, 1);
				Assert::AreEqual(w6Recovery, static_cast<double>(cmp.contrast_recovery), 1e-6, L"frame 1: ms_weight 1.0x keeps the P14 recovery");
				Assert::IsTrue(cmp.metadata == PL_HDR_METADATA_CIE_Y, L"frame 1: dv_l1_cie_y applied by the stage");
#if defined(VP_LIBPLACEBO_BETA)
				Assert::IsFalse(cmp.dynamic_target, L"frame 1: dynamic_target off under dolby_style + dv_l1_authority");
				Assert::AreEqual(0.38f, cmp.film_strength, 1e-6f, L"frame 1: recovery > 0 keeps the configured film_strength");
#endif
				run(stage, cmp, on, &msZero, 2);
				Assert::AreEqual(0.0f, cmp.contrast_recovery, 0.0f, L"frame 2: ms_weight 0 lowers the recovery to 0");
#if defined(VP_LIBPLACEBO_BETA)
				Assert::AreEqual(0.0f, cmp.film_strength, 0.0f, L"frame 2 (H1 order): the film_strength rule saw THIS frame's recovery 0 (not frame 1's)");
#endif
				run(stage, cmp, on, &msNeutral, 3);
				Assert::AreEqual(w6Recovery, static_cast<double>(cmp.contrast_recovery), 1e-6, L"frame 3: recovery back");
#if defined(VP_LIBPLACEBO_BETA)
				Assert::AreEqual(0.38f, cmp.film_strength, 1e-6f, L"frame 3 (H1 order): film_strength restored from THIS frame's recovery (not frame 2's 0)");
#endif
			}
			// 2. Switches off: W6's behaviour (P14 recovery, no ms_weight; libplacebo's metadata / dynamic_target / film_strength untouched).
			{
				Registry reg;
				DvHostStage stage(noShaders, reg.Engage(), reg.Release());
				pl_color_map_params cmp = configuredParams();
				const DvFidelity::FrameExtension* exts[3] = { &msNeutral, &msZero, &msNeutral };
				for (uint64_t k = 0; k < 3; ++k)
				{
					run(stage, cmp, DvFidelity::Switches(), exts[k], 10 + k);
					Assert::AreEqual(w6Recovery, static_cast<double>(cmp.contrast_recovery), 1e-6, L"switches off: the W6 P14 recovery (ms_weight ignored)");
					Assert::IsTrue(cmp.metadata == PL_HDR_METADATA_HDR10, L"switches off: metadata as configured");
#if defined(VP_LIBPLACEBO_BETA)
					Assert::IsTrue(cmp.dynamic_target, L"switches off: dynamic_target as configured");
					Assert::AreEqual(0.38f, cmp.film_strength, 0.0f, L"switches off: film_strength as configured");
#endif
				}
			}
#if !defined(VP_LIBPLACEBO_BETA)
			Logger::WriteMessage("DvHostStageKeepsTheH1RestoreOrder: film_strength order assertions run in VideoProcessor-TestBeta.dll only (libplacebo-388)");
#endif
		}

		TEST_METHOD(ShaderIctcpAnglesArePinnedToTheCpuDerivation)
		{
			std::string path = __FILE__;
			for (int level = 0; level < 7; ++level)
				path.resize(path.find_last_of("\\/"));
			path += "\\shaders\\DV trims.glsl";
			std::ifstream in(path, std::ios::binary);
			const std::string text{ std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
			const size_t at = text.find("DV_ICTCP_PHI[6] = float[6](");
			Assert::IsTrue(at != std::string::npos, L"DV_ICTCP_PHI literal found in shaders\\DV trims.glsl");
			double cpu[6];
			DvFidelity::IctcpPrimaryAnglesDeg(cpu);
			const char* p = text.c_str() + at + std::strlen("DV_ICTCP_PHI[6] = float[6](");
			for (int k = 0; k < 6; ++k)
			{
				char* end = nullptr;
				const double gpu = std::strtod(p, &end);
				Assert::IsTrue(end != p, L"an angle parses");
				Assert::AreEqual(cpu[k], gpu, 1e-3, (L"angle " + std::to_wstring(k)).c_str());
				p = end + 1;   // past the comma / closing parenthesis
			}
		}

		// C1-AUDIT-FIX: BLOCKER-4 (Rule 4 visible status for dv_trims_ictcp_hue under libplacebo),
		// MEDIUM-2 (SetDvRelatchWired immediate status refresh), LOW-1 (ApplyL5PeakDetectCrop bool return),
		// and LOW-2 (malformed first L9 block does not lock out a subsequent valid 17-byte L9 block).
		TEST_METHOD(AuditFixRegressionsIctcpStatusL5BoolL9RetryAndRelatchRefresh)
		{
			using namespace DvFidelitySwitchSupport;
			const Decoded d = DecodeRichDm();

			// 1. BLOCKER-4 (Rule 4): dv_trims_ictcp_hue under dv_tone_mapping: libplacebo surfaces visible status.
			{
				std::map<std::string, std::string> engaged;
				const CustomHookChain::Loader noShaders{
					[](const std::string&, std::string&, std::string& reason) { reason = "not loaded"; return false; },
					[](const std::string&) -> const pl_hook* { return nullptr; },
					[](const pl_hook*& h) { h = nullptr; } };
				DvHostStage stage(noShaders,
					[&](const char* id, const std::string& r) { engaged[id] = r; },
					[&](const char* id) { engaged.erase(id); });
				DvFidelity::Switches sw;
				sw.ictcpHue = true;
				pl_frame image = DvPicture();
				pl_frame target{};
				target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
				target.color.transfer = PL_COLOR_TRC_PQ;
				target.color.hdr.max_luma = 100.0f;
				pl_color_map_params cmp = pl_color_map_default_params;
				CustomHookChain::TemplateValues tmpl;
				bool trimsWanted = false;
				DvHostStage::ParameterList trimsParams;
				VideoState vstate;
				const std::string libMode = "libplacebo", dolbyMode = "dolby_style", curve = "spline", folder;

				DvHostFidelity::FrameInputs in = Inputs(d, sw, 1);
				in.dolbyStyleWanted = false;
				stage.PrepareDvFidelityFrame(image, in);
				stage.PrepareToneAndTrims({ libMode, true, curve, folder, true, image, target, &d.dm, 2.4, vstate, nullptr, 1, true, nullptr, &d.ext },
					cmp, tmpl, trimsWanted, trimsParams);
				const std::string libStatus = stage.IngressSuffix(d.dm);
				Assert::IsTrue(libStatus.find("dv_trims_ictcp_hue inactive") != std::string::npos,
					L"BLOCKER-4 Rule 4: dv_trims_ictcp_hue under libplacebo must visibly state it requires dolby_style");

				in.dolbyStyleWanted = true;
				in.sourceSequence = 2;
				stage.PrepareDvFidelityFrame(image, in);
				stage.PrepareToneAndTrims({ dolbyMode, true, curve, folder, true, image, target, &d.dm, 2.4, vstate, nullptr, 2, true, nullptr, &d.ext },
					cmp, tmpl, trimsWanted, trimsParams);
				const std::string dolbyStatus = stage.IngressSuffix(d.dm);
				Assert::IsTrue(dolbyStatus.find("dv_trims_ictcp_hue inactive") == std::string::npos,
					L"dv_trims_ictcp_hue under dolby_style must not report inactive");
			}

			// 2. LOW-1: ApplyL5PeakDetectCrop returns true only when L5 actually seeded cold-start bounds.
			{
				pl_peak_detect_params basePeak = pl_peak_detect_default_params;
				pl_peak_detect_params scratch{};
				VpvDolbyVisionMetadata dmGood{};
				dmGood.valid = true;
				dmGood.hasActiveArea = true;
				dmGood.activeAreaTop = 132;
				dmGood.activeAreaBottom = 132;

				pl_render_params fpGood = pl_render_default_params;
				fpGood.peak_detect_params = &basePeak;
				Assert::IsTrue(DvHostFidelity::ApplyL5PeakDetectCrop(false, 0, 0, 0, 0, &dmGood, 1920, 1080, scratch, fpGood, nullptr),
					L"LOW-1: valid cold-start L5 must return true");

				pl_render_params fpTrusted = pl_render_default_params;
				fpTrusted.peak_detect_params = &basePeak;
				Assert::IsFalse(DvHostFidelity::ApplyL5PeakDetectCrop(true, 0, 132, 1920, 948, &dmGood, 1920, 1080, scratch, fpTrusted, nullptr),
					L"LOW-1: settled trusted bounds must not report L5 used");

				VpvDolbyVisionMetadata dmDeg = dmGood;
				dmDeg.activeAreaTop = 600;
				dmDeg.activeAreaBottom = 600;
				pl_render_params fpDeg = pl_render_default_params;
				fpDeg.peak_detect_params = &basePeak;
				Assert::IsFalse(DvHostFidelity::ApplyL5PeakDetectCrop(false, 0, 0, 0, 0, &dmDeg, 1920, 1080, scratch, fpDeg, nullptr),
					L"LOW-1: degenerate L5 (top+bottom >= height) must return false");
			}

			// 3. LOW-2: a malformed first L9 block (length 5) must not lock out a subsequent valid 17-byte L9 block.
			{
				DvLoopback::DmFields dm = DvLoopback::DmFields::Ipt();
				dm.ext.push_back(DvLoopback::Ext::L1(62, Pq12(600.0), Pq12(80.0)));
				dm.ext.push_back(DvLoopback::Ext::Raw(9, { 0xFF, 0x01, 0x02, 0x03, 0x04 }));   // malformed 5-byte L9
				// Valid 17-byte custom L9 (P3-D65 Q0.15 coordinates: R=0.68,0.32 G=0.265,0.69 B=0.15,0.06 W=0.3127,0.3290)
				auto q15 = [](double v) -> uint16_t { return static_cast<uint16_t>(std::lround(v * 32767.0)); };
				std::vector<uint8_t> customL9(17, 0);
				customL9[0] = 255;
				const uint16_t coords[8] = {
					q15(0.68), q15(0.32), q15(0.265), q15(0.69), q15(0.15), q15(0.06), q15(0.3127), q15(0.3290)
				};
				for (int i = 0; i < 8; ++i)
				{
					customL9[1 + i * 2] = static_cast<uint8_t>((coords[i] >> 8) & 0xFF);
					customL9[2 + i * 2] = static_cast<uint8_t>(coords[i] & 0xFF);
				}
				dm.ext.push_back(DvLoopback::Ext::Raw(9, customL9));
				DvLoopback::IptPicture pic;
				pic.Resize(kW, kH);
				for (size_t p = 0; p < pic.Pixels(); ++p)
					pic.i[p] = static_cast<uint16_t>(400 + p % 2000);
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
				VpvDolbyVisionTunnelFormatter formatter;
				formatter.SetMetadataExtension(std::make_shared<DvTunnelMetadataExtension>());
				formatter.SetBugHuntFixes(true);
				VideoStateComPtr state = new VideoState();
				state->valid = true;
				state->displayMode = std::make_shared<DisplayMode>(kW, kH, false, 24000, 1001);
				state->videoFrameEncoding = VideoFrameEncoding::R210;
				state->dolbyVisionTunnel = true;
				formatter.OnVideoState(state);
				Assert::IsTrue(formatter.AnalyzeFrame(VideoFrame(r210.data(), 1, 0, nullptr)) == VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
				const DvFidelity::FrameExtension ext = formatter.GetDolbyVisionFidelityMetadata();
				Assert::IsTrue(ext.hasL9CustomPrimaries, L"LOW-2: valid second 17-byte L9 block must still parse after malformed first L9");
				Assert::AreEqual(0.68, ext.l9CustomPrimaries.rx, 1e-3, L"LOW-2: custom red.x parsed");
			}

			// 4. MEDIUM-2: SetDvRelatchWired immediately refreshes driveStatus without waiting 32 frames.
			{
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

				RendererExtension::IngressContext ic{};
				ic.host = &host;
				ic.seq = 1;
				ic.queueGeneration = 1;
				ic.stateKey = 0x2000;
				ic.formatKey = 9;
				ic.frameCounter = 1;
				ic.timestamp = 1001;
				ic.ticksPerSecond = 24000;
				ic.measuredRateHz = 23.976;
				resyncExt.OnIngress(ic);

				RendererExtension::FrameContext fc{};
				fc.host = &host;
				fc.phase = RendererExtension::FramePhase::Begin;
				fc.seq = 1;
				Assert::IsFalse(resyncExt.OnFrame(fc));

				auto hasNotWired = [&]()
				{
					std::vector<std::string> lines;
					RendererExtension::Context ctx{};
					ctx.host = &host;
					resyncExt.OnStatus(ctx, RendererExtension::StatusKind::Lines, lines, nullptr, nullptr);
					for (const std::string& l : lines)
						if (l.find("relatch not wired in this build") != std::string::npos)
							return true;
					return false;
				};
				Assert::IsTrue(hasNotWired(), L"MEDIUM-2 baseline: frame 1 before SetDvRelatchWired(true) shows not wired");
				Vpv::Resync::ResyncExtension::SetDvRelatchWired(&host, true);
				Assert::IsFalse(hasNotWired(), L"MEDIUM-2: SetDvRelatchWired(true) must refresh driveStatus immediately on frame 1");
				Vpv::Resync::ResyncExtension::SetDvRelatchWired(&host, false);
				Assert::IsTrue(hasNotWired(), L"MEDIUM-2: SetDvRelatchWired(false) must refresh driveStatus immediately");
			}
		}
	};
}
