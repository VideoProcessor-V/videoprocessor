// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// R2-FIX-DVFID H1 / M2 / M3 (opus audit 2026-11-28): the DV metadata fidelity switches (owner rule 115 COLOUR 23: each
// display-mapping behaviour behind its own switch, off until judged). Production paths: the settings reader and the
// Original overlay (VpvRendererSettings), and DvHostFidelity fed by the real tunnel formatter's DM and DV-FID sidecar
// (ETSI packets from the independent dv_loopback packer). The renderer-level proof (the shipped DLL, CoreSegments)
// is RendererCaptureHarnessTests::DvFidelityDefaultsRenderTheBaseTunnelPicture.
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/modules/colour/display_mapping/DvHostFidelity.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/colour/display_mapping/DvTrimSelection.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/input/signal/DvFidelityMetadata.h>
#include <VP-V/modules/input/signal/DvTunnelMetadataExtension.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionTunnelFormatter.h>
#include <dv_loopback/DvLoopbackHarness.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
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
			DolbyVisionTunnelFrameMetadata dm;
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
			d.dm = formatter.GetDolbyVisionTunnelMetadata();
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
				out << "[general]\nrenderer: VideoProcessor Renderer (Alpha)\n[vprenderer.Default]\n";
				const DvFidelity::SwitchKey* keys = DvFidelity::SwitchKeys();
				for (size_t i = 0; i < DvFidelity::SwitchCount(); ++i)
					out << keys[i].key << ": on\n";
			}
			ConfigFile cfg;
			Assert::IsTrue(cfg.Load(path, ConfigFile::ReadPolicy::Fresh));
			std::string err;
			const bool valid = MainConfigSchema::Validate(cfg, err);
			VpvRenderer::Fields on{};
			VpvRendererSettings::ReadProfile(cfg, "vprenderer.Default", "Default", false, on);
			std::remove(path.c_str());
			Assert::IsTrue(valid, (L"the schema accepts the switches: " + std::wstring(err.begin(), err.end())).c_str());
			const DvFidelity::SwitchKey* keys = DvFidelity::SwitchKeys();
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
			{
				DvFidelity::Switches sw; sw.l8Targets = true;
				DolbyVisionTunnelFrameMetadata dm;
				dm.valid = true;
				dm.sourceMinPq = 62;
				dm.sourceMaxPq = Pq12(4000.0);
				DolbyVisionTunnelFrameMetadata::Trim l2; l2.level = 2; l2.targetMaxPq = Pq12(1000.0); l2.slope = 2300;
				l2.offset = l2.power = l2.chromaWeight = l2.saturationGain = 2048;
				DolbyVisionTunnelFrameMetadata::Trim l8 = l2; l8.level = 8; l8.targetMaxPq = 0; l8.targetDisplayIndex = 48; l8.slope = 1800;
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
	};
}
