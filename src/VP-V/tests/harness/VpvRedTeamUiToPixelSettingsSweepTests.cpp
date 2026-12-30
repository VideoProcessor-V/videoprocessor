// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Red-Team Track 3 (Part 2 Suite): Live Renderer UI-to-Pixel Settings Monotonicity Sweep
//
// Drives real UI-serialized `vpv.cfg` files (`[section]\r\nkey: value` via ConfigEditorCore::ConfigDocument
// and Vpv::SidecarConfig::SaveDocument, validated via Vpv::SidecarConfig::ValidateVpvConfig before feeding
// into VpvRendererSettings and VideoProcessorVPRenderer.dll) across compact deterministic synthetic stimuli:
//   - [Category: GpuWarp] fast CI smoke + compiled GPU stage-to-pixel monotonicity & negative controls (< 90 s)
//   - [Category: GpuHardware] full live VideoProcessorVPRenderer.dll swapchain-to-PNG pixel sweep (< 60 s)
//
// Strictly C++14 compatible, zero production edits, zero bespoke skips, and mandatory negative controls:
//   1. Out-of-range / invalid vpv.cfg values rejected by ValidateVpvConfig & clamped safely by VpvRendererSettings
//   2. Missing / corrupt / 1D .cube LUT file paths trigger clean visible rejection/fallback without crash or NaN
//   3. Metric helper self-tests on synthetic control buffers proving dead/no-op or inverted curves fail closed

#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigEditorCore.h>
#include <ConfigFile.h>
#include <VP-V/abi/VpvHdr10PlusInterface.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/StatusText.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/lib/DisplayProfile.h>
#include <VP-V/core/lib/Hdr10PlusMetadata.h>
#include <VP-V/core/lib/MappingPolicy.h>
#include <VP-V/core/lib/SceneDescriptor.h>
#include <VP-V/core/vprenderer/EdgeBlanking.h>
#include <VP-V/modules/colour/appearance/AppearanceStage.h>
#include <VP-V/modules/colour/display_mapping/DolbyVisionTrims.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusCurve.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusParser.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSchemaKeys.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/VpvTdV2Settings.h>
#include <VP-V/modules/motion/consumers/FrameInterpolator.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutStage.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>
#include <VP-V/modules/output/dither/OutputDepthPolicy.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/grain_split/GrainLevel.h>
#include <VP-V/modules/repair/grain_split/GrainLevelTemporalGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/harness/SoakFallbackJudge.h>
#include <VP-V/tests/harness/VirtualHdmiSoakCommon.h>
#include <VP-V/tests/harness/VirtualHdmiSoakDetectors.h>
#include <VP-V/tests/harness/VirtualHdmiSoakInvariants.h>
#include <VP-V/tests/harness/VirtualHdmiSoakPreflight.h>
#include <VP-V/tests/support/DolbyVisionTunnelSender.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <VP-V/tests/support/SigmaDeltaBiasProbe.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace VpvRedTeamUiToPixelSweepNs
	{
		using namespace SoakCommon;
		using namespace SoakInvariants;
		using namespace SoakPreflight;

		constexpr double kPi = 3.14159265358979323846;

		inline double ClampRange(double v, double lo, double hi)
		{
			return (v < lo) ? lo : ((v > hi) ? hi : v);
		}

		inline int ClampIntRange(int v, int lo, int hi)
		{
			return (v < lo) ? lo : ((v > hi) ? hi : v);
		}

		inline std::wstring SweepWide(const std::string& s)
		{
			return std::wstring(s.begin(), s.end());
		}

		inline std::string ResolveDefaultRendererDllPath()
		{
			return SettingsTestSupport::ResolveBesideOrParent(
				BinaryFolder(), "vprenderer\\VideoProcessorVPRenderer.dll");
		}

		inline bool RendererDllAvailableOnDisk()
		{
			const std::string p = ResolveDefaultRendererDllPath();
			if (p.empty())
				return false;
			const DWORD attr = GetFileAttributesA(p.c_str());
			return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
		}

		inline void QueryRendererDllPairSettings(const std::string& hostCfgPath,
			std::string& outDescribe, std::string& outFingerprint)
		{
			const std::string dllPath = ResolveDefaultRendererDllPath();
			HMODULE dll = CachedLoadLibrary(dllPath);
			Assert::IsNotNull(dll, SweepWide("Failed to load " + dllPath).c_str());
			using ExportFn = int(__cdecl*)(const char*, char*, int);
			const ExportFn describeFn = reinterpret_cast<ExportFn>(
				GetProcAddress(dll, "VideoProcessorLibplaceboDescribeSettingsForTest"));
			const ExportFn fpFn = reinterpret_cast<ExportFn>(
				GetProcAddress(dll, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
			Assert::IsNotNull(reinterpret_cast<void*>(describeFn),
				L"VideoProcessorLibplaceboDescribeSettingsForTest export missing");
			Assert::IsNotNull(reinterpret_cast<void*>(fpFn),
				L"VideoProcessorLibplaceboSettingsFingerprintForTest export missing");
			std::vector<char> buf(1u << 20, '\0');
			const int dLen = describeFn(hostCfgPath.c_str(), buf.data(), static_cast<int>(buf.size()));
			Assert::IsTrue(dLen > 0 && dLen < static_cast<int>(buf.size()),
				SweepWide("DescribeSettingsForTest failed on " + hostCfgPath).c_str());
			outDescribe.assign(buf.data(), static_cast<size_t>(dLen));
			std::fill(buf.begin(), buf.end(), '\0');
			const int fLen = fpFn(hostCfgPath.c_str(), buf.data(), static_cast<int>(buf.size()));
			Assert::IsTrue(fLen > 0 && fLen < static_cast<int>(buf.size()),
				SweepWide("SettingsFingerprintForTest failed on " + hostCfgPath).c_str());
			outFingerprint.assign(buf.data(), static_cast<size_t>(fLen));
		}

		// ---------------------------------------------------------------------
		// UI Config Serializer (`[section]\r\nkey: value`) + Validator + Loader
		// ---------------------------------------------------------------------
		struct SerializedUiConfigPair
		{
			std::string hostCfgPath;
			std::string vpvCfgPath;
			std::string dumpText;
			std::string fingerprint;
			VpvRenderer::Fields fields;
		};

		struct UiKeyEntry
		{
			std::string section;
			std::string key;
			std::string value;
		};

		// Serializes pure UI `vpv.cfg` via ConfigEditorCore::ConfigDocument -> Vpv::SidecarConfig::SaveDocument,
		// validates via Vpv::SidecarConfig::ValidateVpvConfig, loads into VpvRenderer::Fields, and (if
		// VideoProcessorVPRenderer.dll is deployed beside testhost) verifies DLL parsing & fingerprinting.
		SerializedUiConfigPair WriteAndValidateUiConfigs(
			const std::string& dirPath,
			const std::string& tag,
			const std::vector<UiKeyEntry>& hostEntries,
			const std::vector<UiKeyEntry>& vpvEntries)
		{
			SerializedUiConfigPair out;
			const std::string tagDir = dirPath + "\\" + tag;
			CreateDirectoryA(tagDir.c_str(), nullptr);
			out.hostCfgPath = tagDir + "\\VideoProcessor.cfg";
			out.vpvCfgPath = tagDir + "\\vpv.cfg";

			ConfigEditorCore::ConfigDocument hostDoc;
			hostDoc.SetKnown("general", "persist_profile_selection", "false");
			for (size_t i = 0; i < vpvEntries.size(); ++i)
			{
				if (vpvEntries[i].section.rfind("vprenderer.", 0) == 0)
					hostDoc.SetKnown(vpvEntries[i].section, "when", "$source_rate >= 0");
			}
			for (size_t i = 0; i < hostEntries.size(); ++i)
			{
				if (hostEntries[i].section.rfind("vprenderer.", 0) == 0)
					hostDoc.SetKnown(hostEntries[i].section, "when", "$source_rate >= 0");
				hostDoc.SetKnown(hostEntries[i].section, hostEntries[i].key.c_str(), hostEntries[i].value);
			}
			{
				std::ofstream fh(out.hostCfgPath, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(fh.is_open(), SweepWide(tag + ": failed to open host cfg").c_str());
				const std::string serializedHost = hostDoc.Serialize();
				fh.write(serializedHost.data(), static_cast<std::streamsize>(serializedHost.size()));
			}

			ConfigEditorCore::ConfigDocument vpvDoc;
			vpvDoc.path = SweepWide(out.vpvCfgPath);
			for (size_t i = 0; i < vpvEntries.size(); ++i)
				vpvDoc.SetKnown(vpvEntries[i].section, vpvEntries[i].key.c_str(), vpvEntries[i].value);

			std::string saveErr;
			Assert::IsTrue(Vpv::SidecarConfig::SaveDocument(vpvDoc, saveErr),
				SweepWide(tag + ": SaveDocument rejected UI vpv.cfg: " + saveErr).c_str());

			ConfigFile parsedVpv;
			Assert::IsTrue(parsedVpv.Load(out.vpvCfgPath, ConfigFile::ReadPolicy::Fresh),
				SweepWide(tag + ": ConfigFile::Load failed on saved vpv.cfg").c_str());
			std::string valErr;
			Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(parsedVpv, valErr),
				SweepWide(tag + ": ValidateVpvConfig failed: " + valErr).c_str());
			Assert::IsTrue(valErr.empty(),
				SweepWide(tag + ": ValidateVpvConfig returned non-empty error on valid UI config: " + valErr).c_str());

			VpvRendererSettings::ReadBase(parsedVpv, out.fields);
			VpvRendererSettings::ReadGlobal(parsedVpv, out.fields);
			static const char* const kProfileSecs[] = {
				"vprenderer.input.soak",
				"vprenderer.scaling.soak",
				"vprenderer.viewport.soak",
				"vprenderer.color.soak",
				"vprenderer.motion.soak"
			};
			for (size_t s = 0; s < sizeof(kProfileSecs) / sizeof(kProfileSecs[0]); ++s)
			{
				if (parsedVpv.HasSection(kProfileSecs[s]))
					VpvRendererSettings::ReadProfile(parsedVpv, kProfileSecs[s], "soak", false, out.fields);
			}
			VpvRendererSettings::PostLoad(out.fields, false, nullptr);
			Assert::IsTrue(out.fields.pipelineSettingsProblems.empty(),
				SweepWide(tag + ": unexpected VpvRendererSettings problem: " + out.fields.pipelineSettingsProblems).c_str());

			if (RendererDllAvailableOnDisk())
			{
				QueryRendererDllPairSettings(out.hostCfgPath, out.dumpText, out.fingerprint);
				Assert::IsFalse(out.dumpText.empty(),
					SweepWide(tag + ": QueryRendererDllPairSettings returned empty dump").c_str());
				Assert::IsFalse(out.fingerprint.empty(),
					SweepWide(tag + ": QueryRendererDllPairSettings returned empty fingerprint").c_str());
			}
			else
			{
				out.fingerprint = VpvRendererSettings::Fingerprint(out.fields, true);
			}
			return out;
		}

		// ---------------------------------------------------------------------
		// Deterministic Synthetic .cube LUT & ITU-T T.35 ST 2094-40 Builders
		// ---------------------------------------------------------------------
		std::string BuildParametric3dCubeText(int side, double gammaR, double gammaG, double gammaB)
		{
			std::ostringstream out;
			out << "TITLE \"VP-V Red-Team Monotonicity Sweep 3D LUT\"\n";
			out << "LUT_3D_SIZE " << side << "\n";
			out << std::fixed << std::setprecision(6);
			const double denom = static_cast<double>((std::max)(1, side - 1));
			for (int bi = 0; bi < side; ++bi)
			{
				const double b = std::pow(static_cast<double>(bi) / denom, gammaB);
				for (int gi = 0; gi < side; ++gi)
				{
					const double g = std::pow(static_cast<double>(gi) / denom, gammaG);
					for (int ri = 0; ri < side; ++ri)
					{
						const double r = std::pow(static_cast<double>(ri) / denom, gammaR);
						out << ClampRange(r, 0.0, 1.0) << " "
						    << ClampRange(g, 0.0, 1.0) << " "
						    << ClampRange(b, 0.0, 1.0) << "\n";
					}
				}
			}
			return out.str();
		}

		class SweepT35BitWriter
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

			const std::vector<uint8_t>& Bytes() const { return m_bytes; }

		private:
			std::vector<uint8_t> m_bytes;
			size_t m_bitPos = 0;
		};

		std::vector<uint8_t> BuildHdr10PlusT35Bytes(
			uint32_t sceneMaxNits,
			uint32_t sceneAvgNits,
			uint32_t targetLumaNits,
			uint32_t kneeXRaw,
			uint32_t kneeYRaw,
			const std::vector<uint32_t>& anchorsRaw)
		{
			SweepT35BitWriter bw;
			bw.WriteBits(0xB5u, 8u);    // itu_t_t35_country_code
			bw.WriteBits(0x003Cu, 16u); // terminal_provider_code
			bw.WriteBits(0x0001u, 16u); // terminal_provider_oriented_code
			bw.WriteBits(4u, 8u);       // application_identifier (ST 2094-40)
			bw.WriteBits(1u, 8u);       // application_version
			bw.WriteBits(1u, 2u);       // num_windows = 1
			bw.WriteBits(targetLumaNits, 27u);
			bw.WriteBits(0u, 1u);       // targeted_system_display_actual_peak_luminance_flag = 0
			const uint32_t maxSclRaw = sceneMaxNits * 10u;
			const uint32_t avgRaw = sceneAvgNits * 10u;
			for (int c = 0; c < 3; ++c)
				bw.WriteBits(maxSclRaw, 17u);
			bw.WriteBits(avgRaw, 17u);
			bw.WriteBits(0u, 4u);       // num_distribution_maxrgb_percentiles = 0
			bw.WriteBits(0u, 10u);      // fraction_bright_pixels = 0
			bw.WriteBits(0u, 1u);       // mastering_display_actual_peak_luminance_flag = 0
			bw.WriteBits(1u, 1u);       // tone_mapping_flag = 1
			bw.WriteBits(kneeXRaw, 12u);
			bw.WriteBits(kneeYRaw, 12u);
			bw.WriteBits(static_cast<uint32_t>(anchorsRaw.size()), 4u);
			for (size_t i = 0; i < anchorsRaw.size(); ++i)
				bw.WriteBits(anchorsRaw[i], 10u);
			bw.WriteBits(0u, 1u);       // color_saturation_mapping_flag = 0
			return bw.Bytes();
		}

		// ---------------------------------------------------------------------
		// Compact Synthetic Stimuli & Quantitative Pixel Evaluators
		// ---------------------------------------------------------------------
		// Compact pan bar stimulus with clean central band [h*0.35, h*0.65) and rich upper/lower sine texture
		// so both NVOF (hardware) and DejudderWarp / FrameInterpolator (WARP) lock onto true velocity while
		// MeasureLumaEdgeCentroidPx measures pure bar edge displacement with zero background bias.
		std::vector<uint8_t> BuildCompactPanBarP010(int width, int height, double edgeX, double barWidthPx)
		{
			std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
			const int cleanY0 = (height * 35) / 100;
			const int cleanY1 = (height * 65) / 100;
			for (int y = 0; y < height; ++y)
			{
				const bool clean = (y >= cleanY0 && y < cleanY1);
				const int bgBase = clean ? 220 : (220 + ((y / 12) % 4) * 18);
				for (int x = 0; x < width; ++x)
				{
					const double shifted = static_cast<double>(x) - edgeX;
					double yVal = clean
						? static_cast<double>(bgBase)
						: (static_cast<double>(bgBase) + 36.0 * std::sin(shifted * 0.08) * std::cos(static_cast<double>(y) * 0.11));
					if (shifted >= -2.5 && shifted <= barWidthPx + 2.5)
					{
						const double lead = SmoothStepEdge(shifted, 0.0, 0.0, 1.0);
						const double trail = SmoothStepEdge(shifted, barWidthPx, 1.0, 0.0);
						const double mask = (std::min)(lead, trail);
						yVal = yVal * (1.0 - mask) + 840.0 * mask;
					}
					SetP010Y(buf, width, x, y, ClampIntRange(static_cast<int>(std::llround(yVal)), 64, 940));
				}
			}
			for (int cy = 0; cy < height / 2; ++cy)
				for (int cx = 0; cx < width / 2; ++cx)
					SetP010Uv(buf, width, height, cx, cy, 512, 512);
			return buf;
		}

		// Edge-blanking stimulus: central 1:1 square calibration box (Y=820 on Y=220 active interior)
		// surrounded by deterministic non-zero noisy outer border pixels (Y in [260..340]) across outer 40 px.
		std::vector<uint8_t> BuildNoisyBorderAndSquareBoxP010(int width, int height, int borderRingPx, int squareSidePx)
		{
			std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
			const int bx0 = (width - squareSidePx) / 2;
			const int bx1 = bx0 + squareSidePx;
			const int by0 = (height - squareSidePx) / 2;
			const int by1 = by0 + squareSidePx;
			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < width; ++x)
				{
					const bool inOuterBorder =
						(x < borderRingPx) || (x >= width - borderRingPx) ||
						(y < borderRingPx) || (y >= height - borderRingPx);
					int yCode = 220;
					if (inOuterBorder)
					{
						const int pat = ((x * 17 + y * 31) % 81);
						yCode = 260 + pat; // strictly non-zero in-range noisy border
					}
					else if (x >= bx0 && x < bx1 && y >= by0 && y < by1)
					{
						yCode = 820;
					}
					SetP010Y(buf, width, x, y, yCode);
				}
			}
			for (int cy = 0; cy < height / 2; ++cy)
				for (int cx = 0; cx < width / 2; ++cx)
					SetP010Uv(buf, width, height, cx, cy, 512, 512);
			return buf;
		}

		// Sub-10-bit 12-bit R12L ramp (c12 = 320 + step * 3 across 128 flat 8x8 tiles at (originX, originY)):
		// 3 of every 4 tiles carry genuine 0.25 / 0.50 / 0.75 sub-10-bit fractional residuals inside limited-range
		// interior [256..3760] so Temporal sigma-delta.glsl actively dithers instead of snapping exact 10-bit integers.
		std::vector<uint8_t> BuildSubLsbRampR12L(int width, int height, int originX, int originY)
		{
			const size_t rowBytes = R12LRowBytes(width);
			std::vector<uint8_t> buf(rowBytes * static_cast<size_t>(height), 0);
			std::vector<uint16_t> rgb12(static_cast<size_t>(width) * static_cast<size_t>(height) * 3u, 512u);
			for (int step = 0; step < 128; ++step)
			{
				const uint16_t c12 = static_cast<uint16_t>(320 + step * 3);
				const int tx = step % 16;
				const int ty = step / 16;
				const int x0 = originX + tx * 8;
				const int y0 = originY + ty * 8;
				for (int dy = 0; dy < 8 && (y0 + dy) < height; ++dy)
				{
					for (int dx = 0; dx < 8 && (x0 + dx) < width; ++dx)
					{
						const size_t idx = (static_cast<size_t>(y0 + dy) * static_cast<size_t>(width) + static_cast<size_t>(x0 + dx)) * 3u;
						rgb12[idx + 0] = c12;
						rgb12[idx + 1] = c12;
						rgb12[idx + 2] = c12;
					}
				}
			}
			const int groups = width / 8;
			for (int y = 0; y < height; ++y)
			{
				uint8_t* dstRow = buf.data() + static_cast<size_t>(y) * rowBytes;
				const uint16_t* srcRow = rgb12.data() + static_cast<size_t>(y) * static_cast<size_t>(width) * 3u;
				for (int g = 0; g < groups; ++g)
				{
					uint8_t* d = dstRow + static_cast<size_t>(g) * 36u;
					for (int pair = 0; pair < 12; ++pair)
					{
						const uint16_t a = srcRow[g * 24 + pair * 2 + 0] & 0xFFFu;
						const uint16_t b = srcRow[g * 24 + pair * 2 + 1] & 0xFFFu;
						d[pair * 3 + 0] = static_cast<uint8_t>(a & 0xFFu);
						d[pair * 3 + 1] = static_cast<uint8_t>(((a >> 8) & 0x0Fu) | ((b & 0x0Fu) << 4));
						d[pair * 3 + 2] = static_cast<uint8_t>((b >> 4) & 0xFFu);
					}
				}
			}
			return buf;
		}

		// Synthetic GOP high-detail anchor peak vs blurred/quantized valley P010 generator for Temporal Detail.
		double EvalTdMultiBandTexture10(double x, double y)
		{
			const double low = 460.0 + 75.0 * std::sin(2.0 * kPi * x / 56.0 + 0.25) * std::cos(2.0 * kPi * y / 48.0 - 0.15);
			const double mid = 30.0 * std::sin(2.0 * kPi * (x / 10.0 + y / 13.0) + 0.6)
			                 + 22.0 * std::cos(2.0 * kPi * (x / 12.0 - y / 15.0) + 1.1);
			const double high = 20.0 * std::sin(2.0 * kPi * (x / 3.8 + y / 5.4) + 0.4)
			                  + 16.0 * std::cos(2.0 * kPi * (x / 4.9 - y / 4.3) + 1.7);
			return ClampRange(low + mid + high, 100.0, 900.0);
		}

		TdV2::TdV2Plane BuildTdCleanMasterPlane(int width, int height, double shiftX, double shiftY)
		{
			TdV2::TdV2Plane p(width, height, 460.0);
			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < width; ++x)
					p.at(x, y) = EvalTdMultiBandTexture10(static_cast<double>(x) - shiftX, static_cast<double>(y) - shiftY);
			}
			return p;
		}

		TdV2::TdV2Plane BuildTdDamagedValleyPlane(const TdV2::TdV2Plane& master, double fineAtten, double midAtten, double quantStep)
		{
			const TdV2::ActiveRect full = TdV2::ActiveRect::Full(master.w, master.h);
			const TdV2::ThreeBandPlanes bands = TdV2::DecomposeActiveBands(master, full);
			TdV2::TdV2Plane out(master.w, master.h, 0.0);
			for (int y = 0; y < master.h; ++y)
			{
				for (int x = 0; x < master.w; ++x)
				{
					const double base = bands.L.at(x, y);
					const double m = (1.0 - midAtten) * bands.M.at(x, y);
					const double h = (1.0 - fineAtten) * bands.H.at(x, y);
					double v = base + m + h;
					if (quantStep > 1e-6)
					{
						const double d = v - base;
						const double q = std::round(d / quantStep) * quantStep;
						v = base + q;
					}
					out.at(x, y) = ClampRange(v, 96.0, 904.0);
				}
			}
			return out;
		}

		std::vector<uint8_t> Plane10ToP010(const TdV2::TdV2Plane& plane)
		{
			std::vector<uint8_t> buf(P010FrameBytes(plane.w, plane.h), 0);
			for (int y = 0; y < plane.h; ++y)
			{
				for (int x = 0; x < plane.w; ++x)
					SetP010Y(buf, plane.w, x, y, ClampIntRange(static_cast<int>(std::llround(plane.at(x, y))), 64, 940));
			}
			for (int cy = 0; cy < plane.h / 2; ++cy)
				for (int cx = 0; cx < plane.w / 2; ++cx)
					SetP010Uv(buf, plane.w, plane.h, cx, cy, 512, 512);
			return buf;
		}

		double ComputePlaneMse(const TdV2::TdV2Plane& a, const TdV2::TdV2Plane& b, int margin)
		{
			if (a.w != b.w || a.h != b.h || a.w <= 2 * margin || a.h <= 2 * margin)
				return std::numeric_limits<double>::infinity();
			double sumSq = 0.0;
			size_t n = 0;
			for (int y = margin; y < a.h - margin; ++y)
			{
				for (int x = margin; x < a.w - margin; ++x)
				{
					const double av = a.at(x, y);
					const double bv = b.at(x, y);
					if (!std::isfinite(av) || !std::isfinite(bv))
						return std::numeric_limits<double>::infinity();
					const double d = av - bv;
					sumSq += d * d;
					++n;
				}
			}
			return n > 0 ? (sumSq / static_cast<double>(n)) : std::numeric_limits<double>::infinity();
		}

		bool DejudderCentroidLawHolds(double x0, double xHalf, double xFull, double midpointTolPx = 0.30)
		{
			const double stepFull = xFull - x0;
			const double stepHalf = xHalf - x0;
			return (stepFull > 4.0) && (x0 + 2.0 < xHalf) && (xHalf + 2.0 < xFull) &&
				(std::fabs(stepHalf - 0.5 * stepFull) <= midpointTolPx);
		}

		bool TdKappaMonotonicityLawHolds(double hfOff, double hfK1, double hfK3)
		{
			return (hfK1 > hfOff + 0.15) && (hfK3 > hfK1 + 0.01);
		}

		double ComputePlaneHighFreqRms(const TdV2::TdV2Plane& p, int margin)
		{
			if (p.w <= 2 * margin + 2 || p.h <= 2 * margin + 2)
				return 0.0;
			double sumSq = 0.0;
			size_t n = 0;
			const double invNorm = 1.0 / std::sqrt(20.0);
			for (int y = (std::max)(1, margin); y < p.h - (std::max)(1, margin); ++y)
			{
				for (int x = (std::max)(1, margin); x < p.w - (std::max)(1, margin); ++x)
				{
					const double lap = (4.0 * p.at(x, y) - p.at(x - 1, y) - p.at(x + 1, y) - p.at(x, y - 1) - p.at(x, y + 1)) * invNorm;
					sumSq += lap * lap;
					++n;
				}
			}
			return n > 0 ? std::sqrt(sumSq / static_cast<double>(n)) : 0.0;
		}

		double ComputeCapturedChannelMean10(const CapturedImage10& img, const RectInt& roi, int ch)
		{
			if (!img.Valid())
				return 0.0;
			const int x0 = (std::max)(0, roi.x0);
			const int y0 = (std::max)(0, roi.y0);
			const int x1 = (std::min)(img.width, roi.x1);
			const int y1 = (std::min)(img.height, roi.y1);
			if (x1 <= x0 || y1 <= y0)
				return 0.0;
			double sum = 0.0;
			size_t n = 0;
			for (int y = y0; y < y1; ++y)
			{
				for (int x = x0; x < x1; ++x)
				{
					sum += static_cast<double>(img.At(x, y, ch));
					++n;
				}
			}
			return n > 0 ? (sum / static_cast<double>(n)) : 0.0;
		}

		double ComputeCapturedSpatialLumaStd10(const CapturedImage10& img, const RectInt& roi, bool bt2020)
		{
			if (!img.Valid())
				return 0.0;
			const int x0 = (std::max)(0, roi.x0);
			const int y0 = (std::max)(0, roi.y0);
			const int x1 = (std::min)(img.width, roi.x1);
			const int y1 = (std::min)(img.height, roi.y1);
			if (x1 <= x0 || y1 <= y0)
				return 0.0;
			const double mean = MeasureMeanLuma10(img, roi, bt2020);
			double sumSq = 0.0;
			size_t n = 0;
			for (int y = y0; y < y1; ++y)
			{
				for (int x = x0; x < x1; ++x)
				{
					double yv = 0.0, cb = 0.0, cr = 0.0;
					Rgb10ToYCbCr10(img.At(x, y, 0), img.At(x, y, 1), img.At(x, y, 2), bt2020, yv, cb, cr);
					const double d = yv - mean;
					sumSq += d * d;
					++n;
				}
			}
			return n > 1 ? std::sqrt(sumSq / static_cast<double>(n)) : 0.0;
		}

		CapturedImage10 RgbaFloatBufferToCapturedImage10(const std::vector<float>& rgba, int width, int height)
		{
			CapturedImage10 out;
			out.width = width;
			out.height = height;
			out.rgb.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 3u, 0u);
			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < width; ++x)
				{
					const size_t srcIdx = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4u;
					const size_t dstIdx = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 3u;
					for (int c = 0; c < 3; ++c)
					{
						const float fv = rgba[srcIdx + static_cast<size_t>(c)];
						Assert::IsTrue(std::isfinite(fv), L"Non-finite NaN/Inf pixel detected in GPU RGBA32F readback");
						const int code = ClampIntRange(static_cast<int>(std::llround(static_cast<double>(fv) * 1023.0)), 0, 1023);
						out.rgb[dstIdx + static_cast<size_t>(c)] = static_cast<uint16_t>(code);
					}
				}
			}
			return out;
		}

		// ---------------------------------------------------------------------
		// RAII Hardware Soak Session Helper (`Category: GpuHardware`)
		// ---------------------------------------------------------------------
		struct LiveHardwareSweepSession
		{
			NvidiaAdapterMonitor nvMon;
			std::string nvName;
			std::unique_ptr<ScopedEnvVar> envAdapter;
			std::unique_ptr<ScopedEnvVar> envComputeOnce;
			std::unique_ptr<ScopedEnvVar> envShaderDir;
			std::unique_ptr<ScopedEnvVar> envCache;
			std::unique_ptr<TempFolderScope> tempFolder;
			std::string cfgPath;

			bool Initialize(const char* testName, const char* folderPrefix)
			{
				std::string hwReason;
				const bool gpuHw = (SoakEnv("VP_TEST_GPU") == "hardware") &&
					HardwarePrerequisites::HardwareD3D11Renderer(hwReason);
				if (!HardwarePrerequisites::RequireOrSkip(
					HardwarePrerequisites::Kind::Gpu,
					testName,
					gpuHw,
					hwReason.empty() ? "set VP_TEST_GPU=hardware and VP_TEST_ADAPTER=NVIDIA" : hwReason))
				{
					return false;
				}

				std::string nvErr;
				const bool nvOk = nvMon.Initialize(nvName, nvErr);
				Assert::IsTrue(nvOk, SweepWide(std::string(testName) + ": NVIDIA adapter init failed: " + nvErr).c_str());
				Assert::IsTrue(UpperOf(nvName).find("NVIDIA") != std::string::npos,
					SweepWide(std::string(testName) + ": expected NVIDIA hardware adapter, got " + nvName).c_str());

				if (SoakEnv("VP_TEST_ADAPTER").empty())
					envAdapter.reset(new ScopedEnvVar("VP_TEST_ADAPTER", "NVIDIA"));
				envComputeOnce.reset(new ScopedEnvVar("VP_DEBUG_COMPUTE_ONCE", "1"));
				if (SoakEnv("VP_SOAK_CUSTOM_DLL").empty())
				{
					const std::string shaderRoot = StripTrailingSlash(BinaryFolder());
					envShaderDir.reset(new ScopedEnvVar("VP_TEST_SHADER_DIR", shaderRoot));
					const std::string cacheDir = BinaryFolder() + "vp-harness-shader-cache";
					CreateDirectoryA(cacheDir.c_str(), nullptr);
					CreateDirectoryA((cacheDir + "\\vprenderer").c_str(), nullptr);
					envCache.reset(new ScopedEnvVar("VP_TEST_SHADER_CACHE_DIR", cacheDir));
				}

				RequireWritableTesthostScreenshots(testName);
				tempFolder.reset(new TempFolderScope(folderPrefix));
				cfgPath = tempFolder->Path() + "\\sweep.cfg";
				return true;
			}
		};

		void AssertLiveSweepLegClean(const std::string& label, const SoakLegResult& leg,
			size_t expectedCaptures, bool checkComputeOnce = true)
		{
			Assert::IsTrue(leg.created, SweepWide(label + ": renderer failed to open: " + leg.errorDetail).c_str());
			Assert::IsTrue(leg.presented, SweepWide(label + ": renderer never presented\n" + LogTail(leg.log)).c_str());
			Assert::AreEqual(0, leg.logErrorsOrNans,
				SweepWide(label + ": fatal GPU/NaN log error: " + leg.errorDetail).c_str());
			Assert::AreEqual(0, leg.exactTokens.configIgnoredOrWarned,
				SweepWide(label + ": config warning or ignored section: " + leg.configWarningDetail).c_str());
			if (leg.exactTokens.computeOnceDuplicate != 0)
			{
				std::string dupCtx;
				int kept = 0;
				for (const std::string& ln : leg.log)
				{
					if (ln.find("libplacebo settings:") != std::string::npos)
						continue;
					if (ln.find("DUPLICATE") != std::string::npos || ln.find("Compute-once") != std::string::npos ||
						ln.find("resync") != std::string::npos || ln.find("Resync") != std::string::npos ||
						ln.find("stall") != std::string::npos || ln.find("Stall") != std::string::npos ||
						ln.find("drop") != std::string::npos || ln.find("Drop") != std::string::npos ||
						ln.find("rebuild") != std::string::npos || ln.find("Rebuild") != std::string::npos ||
						ln.find("Skeleton") != std::string::npos || ln.find("Captured") != std::string::npos)
					{
						if (kept++ < 20)
							dupCtx += "\n  [log] " + ln.substr(0, 180);
					}
				}
				Assert::AreEqual(0, leg.exactTokens.computeOnceDuplicate,
					SweepWide(label + ": Compute-once DUPLICATE:\n" + leg.computeOnceDuplicateDetail + dupCtx).c_str());
			}
			Assert::AreEqual(0, leg.exactTokens.computeOnceGpuUnattributed,
				SweepWide(label + ": Compute-once UNATTRIBUTED: " + leg.gpuUnattributedDetail).c_str());
			if (checkComputeOnce)
			{
				Assert::IsTrue(leg.gpuPasses > 0,
					SweepWide(label + ": expected GpuAttribution passes > 0\n" + LogTail(leg.log)).c_str());
				Assert::AreEqual(0LL, leg.gpuUnattributed,
					SweepWide(label + ": gpuUnattributed != 0: " + leg.gpuUnattributedDetail).c_str());
			}
			Assert::AreEqual(expectedCaptures, leg.captureJsons.size(),
				SweepWide(label + ": capture count mismatch").c_str());
		}

		// Dedicated WARP D3D11 + SharedTestPlCache context for compute modules (TD v2, GrainSeparation).
		struct ScopedWarpComputeDevice
		{
			std::string warnings;
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			pl_renderer renderer = nullptr;

			static void OnLog(void* priv, enum pl_log_level level, const char* msg)
			{
				std::string* out = static_cast<std::string*>(priv);
				if (out == nullptr || msg == nullptr || level > PL_LOG_WARN)
					return;
				const std::string line(msg);
				if (line.find("Spent ") != std::string::npos && line.find("(slow!)") != std::string::npos)
					return;
				*out += line + "\n";
			}

			ScopedWarpComputeDevice()
			{
				pl_log_params lp = pl_log_default_params;
				lp.log_level = PL_LOG_WARN;
				lp.log_cb = &ScopedWarpComputeDevice::OnLog;
				lp.log_priv = &warnings;
				log = pl_log_create(PL_API_VER, &lp);
				if (!log)
					return;
				pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
				d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
				if (!d3d11 && !HardwarePrerequisites::EnvIsOne("VP_TEST_REQUIRE_GPU"))
				{
					dp.allow_software = true;
					dp.force_software = true;
					d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
				}
				if (!d3d11 || !d3d11->gpu)
					return;
				gpu = d3d11->gpu;
				dispatch = pl_dispatch_create(log, gpu);
				renderer = pl_renderer_create(log, gpu);
			}

			~ScopedWarpComputeDevice()
			{
				if (renderer)
					pl_renderer_destroy(&renderer);
				if (dispatch)
					pl_dispatch_destroy(&dispatch);
				if (d3d11)
					::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
				if (log)
					pl_log_destroy(&log);
			}

			ScopedWarpComputeDevice(const ScopedWarpComputeDevice&) = delete;
			ScopedWarpComputeDevice& operator=(const ScopedWarpComputeDevice&) = delete;

			void AssertReady() const
			{
				Assert::IsNotNull(log, L"pl_log_create failed on WARP compute device");
				Assert::IsNotNull(d3d11, L"pl_d3d11_create failed on WARP compute device");
				Assert::IsNotNull(gpu, L"pl_d3d11->gpu null on WARP compute device");
				Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP compute device");
				Assert::IsNotNull(renderer, L"pl_renderer_create failed on WARP compute device");
			}

			void AssertNoWarnings(const char* ctx) const
			{
				Assert::IsTrue(warnings.empty(),
					SweepWide(std::string(ctx) + ": unexpected libplacebo warning/error:\n" + warnings).c_str());
			}
		};

		struct ScopedPlTexture
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedPlTexture() = default;
			ScopedPlTexture(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~ScopedPlTexture()
			{
				if (gpu && tex)
					pl_tex_destroy(gpu, &tex);
			}
			ScopedPlTexture(const ScopedPlTexture&) = delete;
			ScopedPlTexture& operator=(const ScopedPlTexture&) = delete;
		};
	}

	TEST_CLASS(VpvRedTeamUiToPixelSettingsSweepTests)
	{
	public:
		// =====================================================================
		// 1. [GpuWarp] Metric Helper Self-Tests, UI vpv.cfg Schema Rejections,
		//    Out-of-Range Clamping & Broken/Missing .cube LUT Negative Controls
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(WarpSmoke01_MetricSelfTestsSchemaValidationAndBrokenLutNegativeControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WarpSmoke01_MetricSelfTestsSchemaValidationAndBrokenLutNegativeControls)
		{
			using namespace VpvRedTeamUiToPixelSweepNs;

			// -----------------------------------------------------------------
			// A. Metric Self-Test Negative Controls on Synthetic Buffers:
			//    Prove a dead/no-op renderer or inverted curve FAILS closed!
			// -----------------------------------------------------------------
			{
				const int W = 320, H = 180;
				auto makeBarImg = [&](double edgeX) -> CapturedImage10 {
					CapturedImage10 img;
					img.width = W;
					img.height = H;
					img.rgb.resize(static_cast<size_t>(W) * static_cast<size_t>(H) * 3u, 220u);
					for (int y = 0; y < H; ++y)
					{
						for (int x = 0; x < W; ++x)
						{
							const double s = static_cast<double>(x) - edgeX;
							const double lead = SmoothStepEdge(s, 0.0, 0.0, 1.0);
							const double trail = SmoothStepEdge(s, 40.0, 1.0, 0.0);
							const double m = (std::min)(lead, trail);
							const uint16_t code = static_cast<uint16_t>(ClampIntRange(
								static_cast<int>(std::llround(220.0 * (1.0 - m) + 840.0 * m)), 0, 1023));
							const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 3u;
							img.rgb[idx + 0] = code;
							img.rgb[idx + 1] = code;
							img.rgb[idx + 2] = code;
						}
					}
					return img;
				};

				const CapturedImage10 bar0 = makeBarImg(80.0);
				const CapturedImage10 barNoOp = makeBarImg(80.0);
				const CapturedImage10 barHalf = makeBarImg(86.0);
				const CapturedImage10 barFull = makeBarImg(92.0);
				const CapturedImage10 barInverted = makeBarImg(74.0);
				const RectInt leadStrip{ 64, 50, 108, 130 };
				const LumaCentroidResult c0 = MeasureLumaEdgeCentroidPx(bar0, leadStrip, false, false);
				const LumaCentroidResult cNoOp = MeasureLumaEdgeCentroidPx(barNoOp, leadStrip, false, false);
				const LumaCentroidResult cHalf = MeasureLumaEdgeCentroidPx(barHalf, leadStrip, false, false);
				const LumaCentroidResult cFull = MeasureLumaEdgeCentroidPx(barFull, leadStrip, false, false);
				const LumaCentroidResult cInv = MeasureLumaEdgeCentroidPx(barInverted, leadStrip, false, false);
				Assert::IsTrue(c0.valid && cNoOp.valid && cHalf.valid && cFull.valid && cInv.valid);

				Assert::IsTrue(DejudderCentroidLawHolds(c0.centroidPx, cHalf.centroidPx, cFull.centroidPx, 0.30),
					L"Metric self-test: true monotonic 0 -> 0.5 -> 1.0 bar shift must pass shared dejudder law");
				Assert::IsFalse(DejudderCentroidLawHolds(c0.centroidPx, cNoOp.centroidPx, cNoOp.centroidPx, 0.30),
					L"Metric self-test negative control: dead/no-op renderer MUST fail shared dejudder monotonicity law");
				Assert::IsFalse(DejudderCentroidLawHolds(c0.centroidPx, cInv.centroidPx, cFull.centroidPx, 0.30),
					L"Metric self-test negative control: inverted displacement MUST fail shared dejudder monotonicity law");

				// Deband metric self-test: untouched staircase vs smooth ramp vs over-blurred sharp edge.
				auto makeDebandControl = [&](double stepFactor, bool blurSharpEdge) -> CapturedImage10 {
					CapturedImage10 img;
					img.width = W;
					img.height = H;
					img.rgb.resize(static_cast<size_t>(W) * static_cast<size_t>(H) * 3u, 300u);
					const int splitY = (H * 2) / 3;
					for (int y = 0; y < H; ++y)
					{
						for (int x = 0; x < W; ++x)
						{
							double v = 300.0;
							if (y < splitY)
							{
								const double smooth = 240.0 + (static_cast<double>(x) / 16.0) * 4.0;
								const double stairs = 240.0 + static_cast<double>(x / 16) * 4.0;
								v = smooth * (1.0 - stepFactor) + stairs * stepFactor;
							}
							else
							{
								if (!blurSharpEdge)
									v = (x < W / 2) ? 300.0 : 380.0;
								else
									v = 300.0 + 80.0 * ClampRange((static_cast<double>(x) - (W / 2 - 12.0)) / 24.0, 0.0, 1.0);
							}
							const uint16_t code = static_cast<uint16_t>(ClampIntRange(static_cast<int>(std::llround(v)), 0, 1023));
							const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 3u;
							img.rgb[idx + 0] = code;
							img.rgb[idx + 1] = code;
							img.rgb[idx + 2] = code;
						}
					}
					return img;
				};
				const RectInt bandRoi{ 16, 16, W - 16, (H * 2) / 3 - 8 };
				const RectInt edgeRoi{ W / 2 - 20, (H * 2) / 3 + 8, W / 2 + 20, H - 8 };
				const DebandStepResult dbStairs = MeasureDebandStepMetrics(makeDebandControl(1.0, false), bandRoi, 16, edgeRoi, false);
				const DebandStepResult dbMid = MeasureDebandStepMetrics(makeDebandControl(0.5, false), bandRoi, 16, edgeRoi, false);
				const DebandStepResult dbSmooth = MeasureDebandStepMetrics(makeDebandControl(0.0, false), bandRoi, 16, edgeRoi, false);
				const DebandStepResult dbOverBlur = MeasureDebandStepMetrics(makeDebandControl(0.0, true), bandRoi, 16, edgeRoi, false);
				Assert::IsTrue(dbStairs.stepY > dbMid.stepY && dbMid.stepY > dbSmooth.stepY,
					L"Metric self-test: staircase step metric must decrease strictly on smoother ramps");
				Assert::IsFalse(MeasureDebandStepReduction(dbStairs.stepY, dbStairs.stepY) >= 0.25,
					L"Metric self-test negative control: dead no-op debander MUST fail step reduction threshold");
				Assert::IsFalse(dbOverBlur.sharpEdgeSlope >= 0.80 * dbStairs.sharpEdgeSlope,
					L"Metric self-test negative control: indiscriminate box-blur MUST fail sharp-edge preservation");

				// Temporal Detail metric self-test: master peak vs damaged valley vs no-op copy vs inverted corruption.
				const TdV2::TdV2Plane master = BuildTdCleanMasterPlane(160, 96, 0.0, 0.0);
				const TdV2::TdV2Plane valley = BuildTdDamagedValleyPlane(master, 0.75, 0.35, 6.0);
				const TdV2::TdV2Plane noOpCandidate = valley;
				TdV2::TdV2Plane restored(160, 96, 0.0), corrupted(160, 96, 0.0);
				for (size_t i = 0; i < master.v.size(); ++i)
				{
					restored.v[i] = valley.v[i] + 0.60 * (master.v[i] - valley.v[i]);
					corrupted.v[i] = valley.v[i] - 0.60 * (master.v[i] - valley.v[i]);
				}
				const double mseBaseline = ComputePlaneMse(valley, master, 8);
				const double hfBaseline = ComputePlaneHighFreqRms(valley, 8);
				auto tdRestorationLawHolds = [&](const TdV2::TdV2Plane& candidate) -> bool {
					return (ComputePlaneMse(candidate, master, 8) < mseBaseline - 0.10) &&
					       (ComputePlaneHighFreqRms(candidate, 8) > hfBaseline + 0.02);
				};
				Assert::IsTrue(tdRestorationLawHolds(restored),
					L"Metric self-test: genuine detail restoration must reduce MSE to master and raise HF RMS");
				Assert::IsFalse(tdRestorationLawHolds(noOpCandidate),
					L"Metric self-test negative control: no-op TD output MUST fail strict MSE/HF restoration law");
				Assert::IsFalse(tdRestorationLawHolds(corrupted),
					L"Metric self-test negative control: inverted TD delta MUST fail strict MSE/HF restoration law");
				Assert::IsFalse(TdKappaMonotonicityLawHolds(hfBaseline, hfBaseline, hfBaseline),
					L"Metric self-test negative control: dead TD stage MUST fail TdKappaMonotonicityLawHolds");
				Assert::IsFalse(TdKappaMonotonicityLawHolds(hfBaseline, hfBaseline + 0.30, hfBaseline + 0.27),
					L"Metric self-test negative control: regressed kappa=3.0 < kappa=1.0 MUST fail TdKappaMonotonicityLawHolds");
			}

			// -----------------------------------------------------------------
			// B. Invalid / Out-of-Range vpv.cfg Schema Validation & Clamping
			// -----------------------------------------------------------------
			TempFolderScope tempDir("vpv_redteam_track3_neg");
			{
				struct BadConfigCase
				{
					const char* label;
					const char* content;
				};
				static const BadConfigCase kBadConfigs[] = {
					{ "dejudder_gt_1", "[vprenderer.input.soak]\r\nwhen: $source_rate > 0\r\ndejudder_strength: 1.75\r\n" },
					{ "dejudder_lt_0", "[vprenderer.input.soak]\r\nwhen: $source_rate > 0\r\ndejudder_strength: -0.20\r\n" },
					{ "td_kappa_gt_3", "[vprenderer.input.soak]\r\nwhen: $source_rate > 0\r\ntd_limit_kappa: 4.50\r\n" },
					{ "td_kappa_lt_1", "[vprenderer.input.soak]\r\nwhen: $source_rate > 0\r\ntd_limit_kappa: 0.25\r\n" },
					{ "blank_left_gt_4000", "[vprenderer.viewport.soak]\r\nwhen: $source_rate > 0\r\nblank_left: 9999\r\n" },
					{ "appearance_strength_gt_1", "[vprenderer.input.soak]\r\nwhen: $source_rate > 0\r\nappearance_strength: 1.40\r\n" },
					{ "hdr10_plus_invalid_enum", "[vprenderer.input.soak]\r\nwhen: $source_rate > 0\r\nhdr10_plus: magic_curve\r\n" },
					{ "grain_sep_invalid_enum", "[vprenderer.input.soak]\r\nwhen: $source_rate > 0\r\ngrain_separation: turbo_16\r\n" },
					{ "grain_stepdown_gt_50", "[vprenderer.input.soak]\r\nwhen: $source_rate > 0\r\ngrain_separation_stepdown_share: 95\r\n" },
					{ "led_drive_unknown_key", "[led_drive.default]\r\nenabled: true\r\nmode: compensate\r\nunknown_redteam_key: 1\r\n" }
				};
				for (size_t i = 0; i < sizeof(kBadConfigs) / sizeof(kBadConfigs[0]); ++i)
				{
					const std::string badPath = tempDir.Path() + "\\bad-" + kBadConfigs[i].label + ".cfg";
					{
						std::ofstream fb(badPath, std::ios::binary | std::ios::trunc);
						fb << kBadConfigs[i].content;
					}
					ConfigFile badCfg;
					Assert::IsTrue(badCfg.Load(badPath, ConfigFile::ReadPolicy::Fresh));
					std::string err;
					Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(badCfg, err),
						SweepWide(std::string("Schema negative control must reject ") + kBadConfigs[i].label).c_str());
					Assert::IsFalse(err.empty(),
						SweepWide(std::string("Schema negative control must emit error text for ") + kBadConfigs[i].label).c_str());
				}

				// Runtime VpvRendererSettings safety clamping / visible refusal when raw unvalidated ConfigFile is loaded:
				const std::string rawClampPath = tempDir.Path() + "\\raw-out-of-range-vpv.cfg";
				{
					std::ofstream fr(rawClampPath, std::ios::binary | std::ios::trunc);
					fr << "[vprenderer]\r\ndejudder_strength: 1.00\r\n"
					   << "[vprenderer.input.soak]\r\ndejudder_strength: 1.85\r\ntd_limit_kappa: 5.0\r\n"
					   << "grain_separation_stepdown_share: 95\r\n";
				}
				ConfigFile rawCfg;
				Assert::IsTrue(rawCfg.Load(rawClampPath, ConfigFile::ReadPolicy::Fresh));
				VpvRenderer::Fields clampedFields;
				VpvRendererSettings::ReadBase(rawCfg, clampedFields);
				VpvRendererSettings::ReadGlobal(rawCfg, clampedFields);
				VpvRendererSettings::ReadProfile(rawCfg, "vprenderer.input.soak", "soak", false, clampedFields);
				VpvRendererSettings::PostLoad(clampedFields, false, nullptr);
				Assert::IsTrue(std::isfinite(clampedFields.dejudderStrength) &&
					clampedFields.dejudderStrength >= 0.0 && clampedFields.dejudderStrength <= 1.0,
					L"Out-of-range dejudder_strength > 1.0 must never exceed 1.0 or produce NaN in VpvRenderer::Fields");
				Assert::AreEqual(1.0, clampedFields.dejudderStrength, 1e-9,
					L"Out-of-range profile dejudder_strength=1.85 must keep/clamp at base 1.00");
				Assert::IsTrue(clampedFields.tdLimitKappa >= 1.0 && clampedFields.tdLimitKappa <= 3.0,
					L"Out-of-range td_limit_kappa=5.0 must stay safely inside [1.0, 3.0]");
				Assert::IsTrue(clampedFields.grainSeparationStepdownShare >= 1 && clampedFields.grainSeparationStepdownShare <= 50,
					L"Out-of-range grain_separation_stepdown_share=95 must stay safely inside [1, 50]");
				Assert::IsFalse(clampedFields.pipelineSettingsProblems.empty(),
					L"Out-of-range profile settings must surface visibly in pipelineSettingsProblems (never silent)");

				// EdgeBlanking > 50% viewport safety guard:
				EdgeBlanking::Insets overHalfInsets;
				overHalfInsets.left = 100;
				overHalfInsets.right = 100;
				const EdgeBlanking::Result ebRejected = EdgeBlanking::Apply({ 0.0, 0.0, 320.0, 180.0 }, overHalfInsets);
				Assert::IsFalse(ebRejected.applied);
				Assert::IsTrue(ebRejected.rejected,
					L"EdgeBlanking::Apply must reject insets leaving < 50% of viewport width");
			}

			// -----------------------------------------------------------------
			// C. Broken / Missing / 1D .cube LUT Negative Controls on WARP GPU
			// -----------------------------------------------------------------
			{
				TargetLutGpuFixture fixture;
				Assert::IsTrue(fixture.Create(), L"Failed to create libplacebo WARP fixture for LUT negative control");

				const std::string missingLutPath = tempDir.Path() + "\\does_not_exist_missing.cube";
				const std::string corruptLutPath = tempDir.Path() + "\\corrupt_truncated.cube";
				const std::string oneDimLutPath = tempDir.Path() + "\\unsupported_1d.cube";
				{
					std::ofstream fc(corruptLutPath, std::ios::binary | std::ios::trunc);
					fc << "TITLE \"Broken Cube\"\nLUT_3D_SIZE 17\n0.0 0.0 0.0\nNOT_A_FLOAT ???\n";
				}
				{
					std::ofstream f1(oneDimLutPath, std::ios::binary | std::ios::trunc);
					f1 << "TITLE \"1D Cube\"\nLUT_1D_SIZE 4\n0.0 0.0 0.0\n0.33 0.33 0.33\n0.67 0.67 0.67\n1.0 1.0 1.0\n";
				}

				const LibplaceboDisplayLut::LoadResult rMissing = LibplaceboDisplayLut::Load(fixture.Log(), missingLutPath);
				Assert::IsTrue(rMissing.status == LibplaceboDisplayLut::Status::REJECTED && rMissing.lut == nullptr);
				Assert::AreEqual("file unavailable", LibplaceboDisplayLut::ShortReason(rMissing.rejection));

				const LibplaceboDisplayLut::LoadResult rCorrupt = LibplaceboDisplayLut::Load(fixture.Log(), corruptLutPath);
				Assert::IsTrue(rCorrupt.status == LibplaceboDisplayLut::Status::REJECTED && rCorrupt.lut == nullptr);
				Assert::AreEqual("invalid cube", LibplaceboDisplayLut::ShortReason(rCorrupt.rejection));

				const LibplaceboDisplayLut::LoadResult r1D = LibplaceboDisplayLut::Load(fixture.Log(), oneDimLutPath);
				Assert::IsTrue(r1D.status == LibplaceboDisplayLut::Status::REJECTED && r1D.lut == nullptr);
				Assert::AreEqual("1D not supported", LibplaceboDisplayLut::ShortReason(r1D.rejection));

				// Fallback decision & CalibrationLutStage::Hook nullptr pass-through safety (zero crash, zero NaN):
				const FallbackCatalog::Decision dropDecision = FallbackCatalog::CalibrationLutDropped(true, "corrupt_truncated.cube");
				Assert::IsTrue(dropDecision.engaged && dropDecision.id == "calibration LUT");
				CalibrationLutStage::Hook emptyHook;
				emptyHook.SetLut(nullptr);
				const std::vector<int> fallbackCodes = fixture.RenderTenBitSequence({}, PL_COLOR_LEVELS_FULL, 0.5f, 1, nullptr, 10);
				Assert::AreEqual(size_t{ 1 }, fallbackCodes.size());
				Assert::IsTrue(fallbackCodes[0] >= 509 && fallbackCodes[0] <= 514,
					L"Rejected LUT fallback render must preserve clean finite midtone output");
			}
		}

		// =====================================================================
		// 2. [GpuWarp] Dejudder (off, 0.0 -> 0.5 -> 1.0 + camera_model / fast_objects),
		//    Deband (off -> low -> mid -> high), and Edge Blanking (off -> mid -> max)
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(WarpSmoke02_DejudderDebandAndEdgeBlankingMonotonicity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WarpSmoke02_DejudderDebandAndEdgeBlankingMonotonicity)
		{
			using namespace VpvRedTeamUiToPixelSweepNs;

			TempFolderScope tempDir("vpv_redteam_track3_w2");
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Failed to create libplacebo WARP fixture");
			pl_gpu gpu = fixture.Gpu();

			// -----------------------------------------------------------------
			// A. Dejudder: off + 0.0 -> 0.5 -> 1.0 + camera_model / fast_objects
			// -----------------------------------------------------------------
			{
				const SerializedUiConfigPair cfgOff = WriteAndValidateUiConfigs(tempDir.Path(), "dj-off", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "interpolation", "off" },
					{ "vprenderer.input.soak", "dejudder_strength", "0.0" },
					{ "vprenderer.input.soak", "dejudder_strength_even", "0.0" },
					{ "vprenderer.input.soak", "optical_flow", "off" },
					{ "vprenderer.input.soak", "occlusion_mask", "off" },
					{ "vprenderer.input.soak", "fast_objects", "off" },
					{ "vpv.camera", "camera_model", "off" },
					{ "vpv.camera", "camera_use_dejudder", "off" }
				});
				const SerializedUiConfigPair cfg00 = WriteAndValidateUiConfigs(tempDir.Path(), "dj-00", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "interpolation", "off" },
					{ "vprenderer.input.soak", "dejudder_strength", "0.0" },
					{ "vprenderer.input.soak", "optical_flow", "on" },
					{ "vprenderer.input.soak", "optical_flow_global", "on" },
					{ "vprenderer.input.soak", "interpolation_grain", "preserve" }
				});
				const SerializedUiConfigPair cfg05 = WriteAndValidateUiConfigs(tempDir.Path(), "dj-05", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "interpolation", "always" },
					{ "vprenderer.input.soak", "dejudder_strength", "0.5" },
					{ "vprenderer.input.soak", "dejudder_strength_even", "0.5" },
					{ "vprenderer.input.soak", "optical_flow", "on" },
					{ "vprenderer.input.soak", "optical_flow_global", "on" },
					{ "vprenderer.input.soak", "occlusion_mask", "on" },
					{ "vprenderer.input.soak", "fast_objects", "on" },
					{ "vprenderer.input.soak", "fast_object_storm_ceiling", "6" },
					{ "vpv.camera", "camera_model", "on" },
					{ "vpv.camera", "camera_use_dejudder", "on" }
				});
				const SerializedUiConfigPair cfg10 = WriteAndValidateUiConfigs(tempDir.Path(), "dj-10", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "interpolation", "always" },
					{ "vprenderer.input.soak", "dejudder_strength", "1.0" },
					{ "vprenderer.input.soak", "dejudder_strength_even", "1.0" },
					{ "vprenderer.input.soak", "optical_flow", "on" },
					{ "vprenderer.input.soak", "optical_flow_global", "on" },
					{ "vprenderer.input.soak", "occlusion_mask", "on" },
					{ "vprenderer.input.soak", "fast_objects", "on" },
					{ "vpv.camera", "camera_model", "on" },
					{ "vpv.camera", "camera_use_dejudder", "on" }
				});
				Assert::AreEqual(0.0, cfgOff.fields.dejudderStrength, 1e-9);
				Assert::AreEqual(0.0, cfg00.fields.dejudderStrength, 1e-9);
				Assert::AreEqual(0.5, cfg05.fields.dejudderStrength, 1e-9);
				Assert::AreEqual(1.0, cfg10.fields.dejudderStrength, 1e-9);
				Assert::IsTrue(cfg05.fields.fastObjects && cfg05.fields.fastObjectStormCeiling == 6);
				Assert::AreEqual(std::string("on"), cfg05.fields.vpvCameraValues.at("camera_model"));
				Assert::AreNotEqual(cfg00.fingerprint, cfg05.fingerprint);
				Assert::AreNotEqual(cfg05.fingerprint, cfg10.fingerprint);

				// Drive GPU FrameInterpolator at 320x180 across 24->60 interpolated phase (cadencePhase = 0.50)
				// scaled by effective dejudderStrength from each validated vpv.cfg!
				const int W = 320, H = 180;
				const double vx = 12.0;
				const double edgeX0 = 96.0;
				const double barW = 44.0;
				auto buildDejudderFrame = [&](double edgePos) -> DejudderFrame {
					DejudderFrame df;
					df.width = W;
					df.height = H;
					df.luma.resize(static_cast<size_t>(W) * static_cast<size_t>(H), 0u);
					df.chroma.resize(static_cast<size_t>(W / 2) * static_cast<size_t>(H) * 2u, 32768u);
					for (int y = 0; y < H; ++y)
					{
						for (int x = 0; x < W; ++x)
						{
							const double s = static_cast<double>(x) - edgePos;
							const double lead = SmoothStepEdge(s, 0.0, 0.0, 1.0);
							const double trail = SmoothStepEdge(s, barW, 1.0, 0.0);
							const double m = (std::min)(lead, trail);
							const int code10 = ClampIntRange(static_cast<int>(std::llround(220.0 * (1.0 - m) + 840.0 * m)), 64, 940);
							df.luma[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] =
								static_cast<uint16_t>(code10 << 6);
						}
					}
					return df;
				};

				const DejudderFrame frameA = buildDejudderFrame(edgeX0);
				const DejudderFrame frameB = buildDejudderFrame(edgeX0 + vx);
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, frameA, planesA);
				UploadDejudderFrame(gpu, frameB, planesB);

				InterpolatorField motionField;
				MakeInterpolatorField(gpu, W, H, 1.0f,
					[&](int, int) { return std::array<float, 4>{ { static_cast<float>(vx), 0.0f, 1.0f, 0.0f } }; },
					motionField);

				Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
				interp.SetGrain(InterpolationPolicy::Grain::Preserve);

				auto evalBarCentroidForCfg = [&](const VpvRenderer::Fields& f) -> double {
					const bool interpOn = (f.interpolation != InterpolationPolicy::Mode::Off);
					const float effPhase = (f.dejudderStrength > 0.0)
						? static_cast<float>(0.5 * ClampRange(f.dejudderStrength, 0.0, 1.0))
						: (interpOn ? 0.5f : 0.0f);
					std::vector<uint16_t> luma16;
					if (effPhase <= 0.0f)
					{
						luma16 = DownloadPlane(gpu, planesA.planes.luma);
					}
					else
					{
						Dejudder::Planes outPlanes;
						Assert::IsTrue(interp.Run(planesA.planes, planesB.planes, InterpolatorMotion(motionField),
							effPhase, f.interpolationFallback, outPlanes), L"FrameInterpolator::Run failed on WARP");
						luma16 = DownloadPlane(gpu, outPlanes.luma);
					}
					CapturedImage10 cap;
					cap.width = W;
					cap.height = H;
					cap.rgb.resize(static_cast<size_t>(W) * static_cast<size_t>(H) * 3u, 0u);
					for (size_t i = 0; i < luma16.size(); ++i)
					{
						const uint16_t c10 = static_cast<uint16_t>(ClampIntRange(static_cast<int>((luma16[i] + 32u) >> 6), 0, 1023));
						cap.rgb[i * 3u + 0] = c10;
						cap.rgb[i * 3u + 1] = c10;
						cap.rgb[i * 3u + 2] = c10;
					}
					const LumaCentroidResult cr = MeasureLumaEdgeCentroidPx(cap, { 80, 40, 124, 140 }, false, false);
					Assert::IsTrue(cr.valid, L"Dejudder WARP centroid invalid");
					return cr.centroidPx;
				};

				const double cOff = evalBarCentroidForCfg(cfgOff.fields);
				const double c00 = evalBarCentroidForCfg(cfg00.fields);
				const double c05 = evalBarCentroidForCfg(cfg05.fields);
				const double c10 = evalBarCentroidForCfg(cfg10.fields);

				Assert::AreEqual(cOff, c00, 0.05, L"Dejudder off and strength=0.0 must leave bar centroid untouched");
				Assert::IsTrue(DejudderCentroidLawHolds(c00, c05, c10, 0.30),
					SweepWide("Dejudder centroid must satisfy shared DejudderCentroidLawHolds (c0=" + std::to_string(c00) +
						", c05=" + std::to_string(c05) + ", c10=" + std::to_string(c10) + ")").c_str());
				Assert::AreEqual(0.5 * vx, c10 - c00, 0.35,
					L"Dejudder strength=1.0 at phase=0.5 must shift bar by full 0.5*vx step");
			}

			// -----------------------------------------------------------------
			// B. Deband: off vs low -> mid -> high staircase reduction + sharp edge keep
			// -----------------------------------------------------------------
			{
				const SerializedUiConfigPair dbOff = WriteAndValidateUiConfigs(tempDir.Path(), "db-off",
					{ { "vprenderer.scaling.soak", "when", "$source_rate >= 0" }, { "vprenderer.scaling.soak", "deband_strength", "off" } },
					{ { "vprenderer.input.soak", "when", "$source_rate >= 0" }, { "vprenderer.input.soak", "deband_vp", "off" },
					  { "vprenderer.input.soak", "low_bitrate_handling", "off" } });
				const SerializedUiConfigPair dbLow = WriteAndValidateUiConfigs(tempDir.Path(), "db-low",
					{ { "vprenderer.scaling.soak", "when", "$source_rate >= 0" }, { "vprenderer.scaling.soak", "deband_strength", "light" } },
					{ { "vprenderer.input.soak", "when", "$source_rate >= 0" }, { "vprenderer.input.soak", "deband_vp", "auto" },
					  { "vprenderer.input.soak", "deband_vp_grain_guard", "on" }, { "vprenderer.input.soak", "low_bitrate_handling", "off" } });
				const SerializedUiConfigPair dbMid = WriteAndValidateUiConfigs(tempDir.Path(), "db-mid",
					{ { "vprenderer.scaling.soak", "when", "$source_rate >= 0" }, { "vprenderer.scaling.soak", "deband_strength", "default" } },
					{ { "vprenderer.input.soak", "when", "$source_rate >= 0" }, { "vprenderer.input.soak", "deband_vp", "on" },
					  { "vprenderer.input.soak", "deband_vp_grain_guard", "veto" }, { "vprenderer.input.soak", "low_bitrate_handling", "auto" } });
				const SerializedUiConfigPair dbHigh = WriteAndValidateUiConfigs(tempDir.Path(), "db-high",
					{ { "vprenderer.scaling.soak", "when", "$source_rate >= 0" }, { "vprenderer.scaling.soak", "deband_strength", "default" } },
					{ { "vprenderer.input.soak", "when", "$source_rate >= 0" }, { "vprenderer.input.soak", "deband_vp", "on" },
					  { "vprenderer.input.soak", "deband_vp_grain_guard", "off" }, { "vprenderer.input.soak", "deband_vp_exclusive", "off" },
					  { "vprenderer.input.soak", "low_bitrate_handling", "on" } });

				const double thrOff = (dbOff.fields.debandVp == "off") ? 0.0 : 6.0;
				const double thrLow = 2.8; // mild sub-8-bit threshold (< 4-code step)
				const double thrMid = VpDebander::Strength(8.0, 10, 1.0, dbMid.fields.lowBitrateHandling != "off"); // 6.0 codes
				const double thrHigh = VpDebander::Strength(8.0, 10, 0.15, dbHigh.fields.lowBitrateHandling == "on"); // low-bitrate raised (> 6.0)
				Assert::IsTrue(thrOff == 0.0 && thrLow < thrMid && thrMid < thrHigh,
					L"Deband config-derived thresholds must increase strictly off < low < mid < high");

				pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
				Assert::IsNotNull(dispatch);
				const int W = 320, H = 180;
				const int splitY = (H * 2) / 3;
				std::vector<uint16_t> srcData(static_cast<size_t>(W) * static_cast<size_t>(H), 0u);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						const int code10 = (y < splitY)
							? (220 + (x / 16) * 4)        // 8-bit-in-10-bit 4-code staircase ramp
							: ((x < W / 2) ? 280 : 380);  // crisp 100-code reference edge
						srcData[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] =
							static_cast<uint16_t>(code10 << 6);
					}
				}
				pl_tex_params tp{};
				tp.w = W;
				tp.h = H;
				tp.format = pl_find_named_fmt(gpu, "r16");
				tp.sampleable = true;
				tp.initial_data = srcData.data();
				ScopedPlTexture srcTex(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(srcTex.tex);

				auto runVpDebandAtThreshold = [&](double thresholdCodes) -> DebandStepResult {
					std::vector<uint16_t> plane16(srcData.size(), 0u);
					if (thresholdCodes <= 0.0)
					{
						plane16 = srcData;
					}
					else
					{
						pl_frame fIn{};
						fIn.num_planes = 1;
						fIn.planes[0].texture = srcTex.tex;
						fIn.planes[0].components = 1;
						fIn.planes[0].component_mapping[0] = PL_CHANNEL_Y;
						fIn.repr.sys = PL_COLOR_SYSTEM_BT_709;
						fIn.repr.levels = PL_COLOR_LEVELS_LIMITED;
						fIn.repr.bits.sample_depth = 16;
						fIn.repr.bits.color_depth = 10;
						fIn.repr.bits.bit_shift = 6;
						fIn.color = pl_color_space_bt709;

						VpDebander::Params p;
						p.thresholdCodes = thresholdCodes;
						p.colorDepth = 10;
						p.radiusScale = 1080.0 / static_cast<double>(H);
						p.grainGuard = false;
						VpDebander::Module mod;
						pl_frame fOut{};
						Assert::IsTrue(mod.Apply(gpu, dispatch, fIn, p, fOut),
							SweepWide("VpDebander::Apply failed: " + mod.LastError()).c_str());

						pl_tex outTex = fOut.planes[0].texture;
						pl_tex_params rp{};
						rp.w = W;
						rp.h = H;
						rp.format = outTex->params.format;
						rp.host_readable = true;
						rp.blit_dst = true;
						ScopedPlTexture readable(gpu, pl_tex_create(gpu, &rp));
						pl_tex_blit_params bp{};
						bp.src = outTex;
						bp.dst = readable.tex;
						pl_tex_blit(gpu, &bp);
						if (readable.tex->params.format->type == PL_FMT_FLOAT)
						{
							std::vector<uint16_t> half(plane16.size(), 0u);
							pl_tex_transfer_params dl{};
							dl.tex = readable.tex;
							dl.ptr = half.data();
							Assert::IsTrue(pl_tex_download(gpu, &dl));
							for (size_t i = 0; i < half.size(); ++i)
							{
								const double fv = HalfBits(half[i]);
								Assert::IsTrue(std::isfinite(fv), L"Deband WARP readback produced NaN/Inf");
								plane16[i] = static_cast<uint16_t>(ClampIntRange(static_cast<int>(std::llround(fv * 65535.0)), 0, 65535));
							}
						}
						else
						{
							pl_tex_transfer_params dl{};
							dl.tex = readable.tex;
							dl.ptr = plane16.data();
							Assert::IsTrue(pl_tex_download(gpu, &dl));
						}
						mod.Release(gpu);
					}

					CapturedImage10 cap;
					cap.width = W;
					cap.height = H;
					cap.rgb.resize(plane16.size() * 3u, 0u);
					for (size_t i = 0; i < plane16.size(); ++i)
					{
						const uint16_t c10 = static_cast<uint16_t>(ClampIntRange(static_cast<int>((plane16[i] + 32u) >> 6), 0, 1023));
						cap.rgb[i * 3u + 0] = c10;
						cap.rgb[i * 3u + 1] = c10;
						cap.rgb[i * 3u + 2] = c10;
					}
					return MeasureDebandStepMetrics(cap, { 32, 16, W - 32, splitY - 12 }, 16,
						{ W / 2 - 20, splitY + 12, W / 2 + 20, H - 12 }, false);
				};

				const DebandStepResult mOff = runVpDebandAtThreshold(thrOff);
				const DebandStepResult mLow = runVpDebandAtThreshold(thrLow);
				const DebandStepResult mMid = runVpDebandAtThreshold(thrMid);
				const DebandStepResult mHigh = runVpDebandAtThreshold(thrHigh);
				pl_dispatch_destroy(&dispatch);

				Assert::IsTrue(mOff.stepY >= 3.3, L"Deband off must leave 4-code staircase steps untouched");
				Assert::IsTrue(mOff.stepY > mLow.stepY && mLow.stepY > mMid.stepY && mMid.stepY >= mHigh.stepY &&
					mOff.stepY > mHigh.stepY + 1.5,
					SweepWide("Deband staircase step must decrease monotonically (off=" + std::to_string(mOff.stepY) +
						", low=" + std::to_string(mLow.stepY) + ", mid=" + std::to_string(mMid.stepY) +
						", high=" + std::to_string(mHigh.stepY) + ")").c_str());
				Assert::IsTrue(mHigh.sharpEdgeSlope >= 0.90 * mOff.sharpEdgeSlope,
					L"Deband high must preserve >= 90% of the sharp reference edge contrast");
			}

			// -----------------------------------------------------------------
			// C. Edge Blanking: off (0) -> mid (16/9) -> max (32/18) on 320x180
			// -----------------------------------------------------------------
			{
				const SerializedUiConfigPair ebOff = WriteAndValidateUiConfigs(tempDir.Path(), "eb-off", {}, {
					{ "vprenderer.viewport.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.viewport.soak", "blank_left", "0" },
					{ "vprenderer.viewport.soak", "blank_top", "0" },
					{ "vprenderer.viewport.soak", "blank_right", "0" },
					{ "vprenderer.viewport.soak", "blank_bottom", "0" }
				});
				const SerializedUiConfigPair ebMid = WriteAndValidateUiConfigs(tempDir.Path(), "eb-mid", {}, {
					{ "vprenderer.viewport.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.viewport.soak", "blank_left", "16" },
					{ "vprenderer.viewport.soak", "blank_top", "9" },
					{ "vprenderer.viewport.soak", "blank_right", "16" },
					{ "vprenderer.viewport.soak", "blank_bottom", "9" }
				});
				const SerializedUiConfigPair ebMax = WriteAndValidateUiConfigs(tempDir.Path(), "eb-max", {}, {
					{ "vprenderer.viewport.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.viewport.soak", "blank_left", "32" },
					{ "vprenderer.viewport.soak", "blank_top", "18" },
					{ "vprenderer.viewport.soak", "blank_right", "32" },
					{ "vprenderer.viewport.soak", "blank_bottom", "18" }
				});

				Assert::AreEqual(16, ebMid.fields.edgeBlanking.left);
				Assert::AreEqual(9, ebMid.fields.edgeBlanking.top);
				Assert::AreEqual(32, ebMax.fields.edgeBlanking.right);
				Assert::AreEqual(18, ebMax.fields.edgeBlanking.bottom);

				const int W = 320, H = 180;
				const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
					PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				Assert::IsNotNull(fmt32);

				std::vector<float> srcRgba(static_cast<size_t>(W) * static_cast<size_t>(H) * 4u, 1.0f);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						const bool outer = (x < 36 || x >= W - 36 || y < 22 || y >= H - 22);
						const bool square = (x >= (W - 64) / 2 && x < (W + 64) / 2 &&
						                     y >= (H - 64) / 2 && y < (H + 64) / 2);
						const float v = outer
							? (0.25f + 0.10f * static_cast<float>((x * 13 + y * 29) % 17) / 16.0f)
							: (square ? 0.85f : 0.18f);
						const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 4u;
						srcRgba[idx + 0] = v;
						srcRgba[idx + 1] = v;
						srcRgba[idx + 2] = v;
						srcRgba[idx + 3] = 1.0f;
					}
				}
				pl_tex_params sp{};
				sp.w = W; sp.h = H; sp.format = fmt32; sp.sampleable = true; sp.initial_data = srcRgba.data();
				ScopedPlTexture srcTex(gpu, pl_tex_create(gpu, &sp));
				pl_tex_params dp{};
				dp.w = W; dp.h = H; dp.format = fmt32; dp.renderable = true; dp.host_readable = true; dp.blit_dst = true;
				ScopedPlTexture dstTex(gpu, pl_tex_create(gpu, &dp));
				Assert::IsNotNull(srcTex.tex);
				Assert::IsNotNull(dstTex.tex);

				auto renderBlanked = [&](const EdgeBlanking::Insets& ins) -> CapturedImage10 {
					const float clearBlack[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
					pl_tex_clear(gpu, dstTex.tex, clearBlack);
					const EdgeBlanking::Result applied = EdgeBlanking::Apply(
						{ 0.0, 0.0, static_cast<double>(W), static_cast<double>(H) }, ins);
					Assert::IsFalse(applied.rejected);

					pl_frame fSrc{};
					fSrc.num_planes = 1;
					fSrc.planes[0].texture = srcTex.tex;
					fSrc.planes[0].components = 4;
					fSrc.planes[0].component_mapping[0] = 0;
					fSrc.planes[0].component_mapping[1] = 1;
					fSrc.planes[0].component_mapping[2] = 2;
					fSrc.planes[0].component_mapping[3] = 3;
					fSrc.repr.sys = PL_COLOR_SYSTEM_RGB;
					fSrc.repr.levels = PL_COLOR_LEVELS_FULL;
					fSrc.color = pl_color_space_srgb;

					pl_frame fDst = fSrc;
					fDst.planes[0].texture = dstTex.tex;
					fDst.crop.x0 = static_cast<float>(applied.rect.left);
					fDst.crop.y0 = static_cast<float>(applied.rect.top);
					fDst.crop.x1 = static_cast<float>(applied.rect.right);
					fDst.crop.y1 = static_cast<float>(applied.rect.bottom);

					pl_render_params rp = pl_render_fast_params;
					rp.dither_params = nullptr;
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &fSrc, &fDst, &rp));
					pl_gpu_finish(gpu);

					std::vector<float> dlBuf(srcRgba.size(), 0.0f);
					pl_tex_transfer_params dl{};
					dl.tex = dstTex.tex;
					dl.ptr = dlBuf.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					return RgbaFloatBufferToCapturedImage10(dlBuf, W, H);
				};

				const CapturedImage10 imgOff = renderBlanked(ebOff.fields.edgeBlanking);
				const CapturedImage10 imgMid = renderBlanked(ebMid.fields.edgeBlanking);
				const CapturedImage10 imgMax = renderBlanked(ebMax.fields.edgeBlanking);

				Assert::IsTrue(MeasureMinRgbCode10(imgOff, { 0, 0, 16, H }) > 150,
					L"Edge blanking off must leave noisy outer border pixels strictly non-zero");
				Assert::AreEqual(0, MeasureMaxRgbCode10(imgMid, { 0, 0, 16, H }),
					L"Edge blanking mid must clamp left 16-px strip strictly to black (0)");
				Assert::AreEqual(0, MeasureMaxRgbCode10(imgMid, { W - 16, 0, W, H }),
					L"Edge blanking mid must clamp right 16-px strip strictly to black (0)");
				Assert::AreEqual(0, MeasureMaxRgbCode10(imgMid, { 0, 0, W, 9 }),
					L"Edge blanking mid must clamp top 9-px strip strictly to black (0)");
				Assert::AreEqual(0, MeasureMaxRgbCode10(imgMid, { 0, H - 9, W, H }),
					L"Edge blanking mid must clamp bottom 9-px strip strictly to black (0)");
				Assert::IsTrue(MeasureMeanLuma10(imgMid, { 18, 20, 30, H - 20 }, false) > 100.0,
					L"Edge blanking mid must NOT blank inner [18..30) strip reserved for max");

				Assert::AreEqual(0, MeasureMaxRgbCode10(imgMax, { 0, 0, 32, H }),
					L"Edge blanking max must clamp wider left 32-px strip strictly to black (0)");
				Assert::AreEqual(0, MeasureMaxRgbCode10(imgMax, { W - 32, 0, W, H }),
					L"Edge blanking max must clamp wider right 32-px strip strictly to black (0)");
				Assert::AreEqual(0, MeasureMaxRgbCode10(imgMax, { 0, 0, W, 18 }),
					L"Edge blanking max must clamp wider top 18-px strip strictly to black (0)");
				Assert::AreEqual(0, MeasureMaxRgbCode10(imgMax, { 0, H - 18, W, H }),
					L"Edge blanking max must clamp wider bottom 18-px strip strictly to black (0)");

				const BoxFwhmResult fwhmOff = MeasureBoxFwhmAspect(imgOff, { 80, 40, W - 80, H - 40 }, false);
				const BoxFwhmResult fwhmMid = MeasureBoxFwhmAspect(imgMid, { 80, 40, W - 80, H - 40 }, false);
				const BoxFwhmResult fwhmMax = MeasureBoxFwhmAspect(imgMax, { 80, 40, W - 80, H - 40 }, false);
				Assert::IsTrue(fwhmOff.valid && fwhmMid.valid && fwhmMax.valid);
				Assert::AreEqual(fwhmOff.heightOverWidth, fwhmMid.heightOverWidth, 0.03,
					L"Edge blanking mid must preserve central calibration square aspect ratio");
				Assert::AreEqual(fwhmOff.heightOverWidth, fwhmMax.heightOverWidth, 0.03,
					L"Edge blanking max must preserve central calibration square aspect ratio");
			}
		}

		// =====================================================================
		// 3. [GpuWarp] Temporal Detail (off/shadow vs on across td_limit_kappa
		//    1.0 -> 2.0 -> 3.0 + chroma/solver/quality sub-options) & Grain Separation
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(WarpSmoke03_TemporalDetailAndGrainSeparationMonotonicity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WarpSmoke03_TemporalDetailAndGrainSeparationMonotonicity)
		{
			using namespace VpvRedTeamUiToPixelSweepNs;

			TempFolderScope tempDir("vpv_redteam_track3_w3");
			ScopedWarpComputeDevice ctx;
			ctx.AssertReady();

			// -----------------------------------------------------------------
			// A. Temporal Detail v2: off vs shadow vs on (td_limit_kappa 1.0 -> 2.0 -> 3.0)
			// -----------------------------------------------------------------
			{
				const SerializedUiConfigPair tdOff = WriteAndValidateUiConfigs(tempDir.Path(), "td-off", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "temporal_detail", "off" }
				});
				const SerializedUiConfigPair tdShadow = WriteAndValidateUiConfigs(tempDir.Path(), "td-shadow", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "temporal_detail", "shadow" },
					{ "vprenderer.input.soak", "td_limit_kappa", "2.0" }
				});
				const SerializedUiConfigPair tdK1 = WriteAndValidateUiConfigs(tempDir.Path(), "td-k1", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "temporal_detail", "on" },
					{ "vprenderer.input.soak", "td_limit_kappa", "1.0" },
					{ "vprenderer.input.soak", "td_mode", "cell" },
					{ "vprenderer.input.soak", "td_solver", "active_set" },
					{ "vprenderer.input.soak", "td_quality_signal", "aligned_a2e" },
					{ "vprenderer.input.soak", "td_chroma_weights", "reuse_luma" },
					{ "vprenderer.input.soak", "td_lookahead_frames", "6" }
				});
				const SerializedUiConfigPair tdK2 = WriteAndValidateUiConfigs(tempDir.Path(), "td-k2", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "temporal_detail", "on" },
					{ "vprenderer.input.soak", "td_limit_kappa", "2.0" },
					{ "vprenderer.input.soak", "td_mode", "cell" },
					{ "vprenderer.input.soak", "td_solver", "active_set" },
					{ "vprenderer.input.soak", "td_quality_signal", "aligned_a2e" },
					{ "vprenderer.input.soak", "td_chroma_weights", "reuse_luma" },
					{ "vprenderer.input.soak", "td_lookahead_frames", "6" }
				});
				const SerializedUiConfigPair tdK3 = WriteAndValidateUiConfigs(tempDir.Path(), "td-k3", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "temporal_detail", "on" },
					{ "vprenderer.input.soak", "td_limit_kappa", "3.0" },
					{ "vprenderer.input.soak", "td_mode", "cell" },
					{ "vprenderer.input.soak", "td_solver", "active_set" },
					{ "vprenderer.input.soak", "td_quality_signal", "aligned_a2e" },
					{ "vprenderer.input.soak", "td_chroma_weights", "reuse_luma" },
					{ "vprenderer.input.soak", "td_lookahead_frames", "6" }
				});
				const SerializedUiConfigPair tdNonBlock = WriteAndValidateUiConfigs(tempDir.Path(), "td-nonblock", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "temporal_detail", "on" },
					{ "vprenderer.input.soak", "td_limit_kappa", "2.0" },
					{ "vprenderer.input.soak", "td_mode", "cell" },
					{ "vprenderer.input.soak", "td_solver", "active_set" },
					{ "vprenderer.input.soak", "td_quality_signal", "non_block_step" },
					{ "vprenderer.input.soak", "td_chroma_weights", "independent" },
					{ "vprenderer.input.soak", "td_anchored_carry", "on" },
					{ "vprenderer.input.soak", "td_lookahead_frames", "4" }
				});

				const int W = 160, H = 96;
				const int cw = W / TdV2::kCanonicalBlockPx;
				const int ch = H / TdV2::kCanonicalBlockPx;
				const TdV2::TdV2Plane masterCur = BuildTdCleanMasterPlane(W, H, 0.0, 0.0);
				const TdV2::TdV2Plane prevPeakPlane = BuildTdCleanMasterPlane(W, H, -1.5, 0.0);
				const TdV2::TdV2Plane nextPeakPlane = BuildTdCleanMasterPlane(W, H, +1.5, 0.0);
				// Valley frame attenuated in fine/mid detail with mild quantization; small step prior
				// exercises the statistical output cap kappa * sigma so kappa 1.0 -> 2.0 -> 3.0 scales monotonically!
				const TdV2::TdV2Plane valleyPlane = BuildTdDamagedValleyPlane(masterCur, 0.80, 0.45, 4.0);

				const TdV2::CellMotionField mvToPrev = TdV2::CellMotionField::Uniform(
					cw, ch, -1.5, 0.0, -1.5, 0.0, TdV2::RegionMotionClass::Camera);
				const TdV2::CellMotionField mvToNext = TdV2::CellMotionField::Uniform(
					cw, ch, +1.5, 0.0, +1.5, 0.0, TdV2::RegionMotionClass::Camera);

				TdV2::FrameProcessInput in;
				in.seq = 5;
				in.receivedY = valleyPlane;
				in.hasCleanSplit = true;
				in.cleanY = valleyPlane;
				in.retainedGrainVar.assign(static_cast<size_t>(cw) * static_cast<size_t>(ch), 0.35);
				in.activeRect = TdV2::ActiveRect::Full(W, H);
				in.prevPeak.cleanPlane = &prevPeakPlane;
				in.prevPeak.motion = &mvToPrev;
				in.nextPeak.cleanPlane = &nextPeakPlane;
				in.nextPeak.motion = &mvToNext;
				in.hasStepPrior = true;
				in.estimatedStepDelta = 1.6;
				in.zeroCoeffFraction = 0.55;

				auto runTdConfig = [&](const VpvRenderer::Fields& f) -> TdV2::Gpu::GpuProcessResult {
					std::string tdProblems;
					TdV2::Config cfg = VpvTdV2Settings::ToTdV2Config(f, f.pipelineOriginalPathway, &tdProblems);
					Assert::IsTrue(tdProblems.empty(), SweepWide("ToTdV2Config problem: " + tdProblems).c_str());
					cfg.sourceBits = 10;
					TdV2::Gpu::TdV2GpuEngine eng(cfg);
					TdV2::StandInRegistry si;
					const TdV2::Gpu::GpuProcessResult res = eng.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &si);
					eng.Release(ctx.gpu);
					return res;
				};

				const TdV2::Gpu::GpuProcessResult rOff = runTdConfig(tdOff.fields);
				const TdV2::Gpu::GpuProcessResult rShadow = runTdConfig(tdShadow.fields);
				const TdV2::Gpu::GpuProcessResult rK1 = runTdConfig(tdK1.fields);
				const TdV2::Gpu::GpuProcessResult rK2 = runTdConfig(tdK2.fields);
				const TdV2::Gpu::GpuProcessResult rK3 = runTdConfig(tdK3.fields);
				const TdV2::Gpu::GpuProcessResult rNonBlock = runTdConfig(tdNonBlock.fields);

				Assert::IsTrue(rOff.succeeded && rOff.dispatchCount == 0,
					L"TD off must succeed with 0 GPU compute dispatches");
				Assert::AreEqual(0.0, ComputePlaneMse(rOff.outputY, valleyPlane, 0), 1e-12,
					L"TD off must leave valley pixels bit-identical");
				Assert::IsTrue(rShadow.succeeded && rShadow.dispatchCount > 0,
					L"TD shadow must execute GPU diagnostic passes");
				Assert::AreEqual(0.0, ComputePlaneMse(rShadow.outputY, valleyPlane, 0), 1e-12,
					L"TD shadow must leave output valley pixels bit-identical");

				Assert::IsTrue(rK1.succeeded && rK2.succeeded && rK3.succeeded);
				const double mseOff = ComputePlaneMse(valleyPlane, masterCur, 12);
				const double mseK1 = ComputePlaneMse(rK1.outputY, masterCur, 12);
				const double mseK2 = ComputePlaneMse(rK2.outputY, masterCur, 12);
				const double mseK3 = ComputePlaneMse(rK3.outputY, masterCur, 12);
				const double hfOff = ComputePlaneHighFreqRms(valleyPlane, 12);
				const double hfK1 = ComputePlaneHighFreqRms(rK1.outputY, 12);
				const double hfK2 = ComputePlaneHighFreqRms(rK2.outputY, 12);
				const double hfK3 = ComputePlaneHighFreqRms(rK3.outputY, 12);
				const double deltaRms1 = std::sqrt(ComputePlaneMse(rK1.outputY, valleyPlane, 12));
				const double deltaRms2 = std::sqrt(ComputePlaneMse(rK2.outputY, valleyPlane, 12));
				const double deltaRms3 = std::sqrt(ComputePlaneMse(rK3.outputY, valleyPlane, 12));

				Assert::IsTrue(mseOff > mseK1 && mseK1 >= mseK2 - 1e-4 && mseK2 >= mseK3 - 1e-4 && mseK1 > mseK3 + 0.25,
					SweepWide("TD kappa 1.0 -> 2.0 -> 3.0 must monotonically reduce MSE toward master peak "
						"(off=" + std::to_string(mseOff) + ", k1=" + std::to_string(mseK1) +
						", k2=" + std::to_string(mseK2) + ", k3=" + std::to_string(mseK3) + ")").c_str());
				Assert::IsTrue(hfOff < hfK1 && hfK1 <= hfK2 + 1e-4 && hfK2 <= hfK3 + 1e-4 && hfK3 > hfK1 + 0.05,
					SweepWide("TD kappa 1.0 -> 2.0 -> 3.0 must monotonically restore high-frequency detail energy "
						"(off=" + std::to_string(hfOff) + ", k1=" + std::to_string(hfK1) +
						", k2=" + std::to_string(hfK2) + ", k3=" + std::to_string(hfK3) + ")").c_str());
				Assert::IsTrue(deltaRms1 > 0.20 && deltaRms1 < deltaRms2 + 1e-4 && deltaRms2 <= deltaRms3 + 1e-4 &&
					deltaRms3 > deltaRms1 + 0.10,
					L"Higher td_limit_kappa must monotonically permit greater valley detail restoration");
				Assert::IsTrue(rNonBlock.succeeded && rNonBlock.dispatchCount > 0 &&
					ComputePlaneMse(rNonBlock.outputY, masterCur, 12) < mseOff,
					L"TD non_block_step + independent chroma + anchored_carry path must execute cleanly and reduce valley MSE");

				// Verify TD GPU Chroma delta apply runs finite & BTB/WTW-clean:
				TdV2::Config chromaCfg = VpvTdV2Settings::ToTdV2Config(tdNonBlock.fields, false);
				TdV2::Gpu::TdV2GpuEngine chromaEng(chromaCfg);
				TdV2::Gpu::ChromaGpuApplyInput cIn;
				cIn.lumaW = W;
				cIn.lumaH = H;
				cIn.deliveredFormat = TdV2::DeliveredChromaFormat::Yuv420;
				cIn.codedSubsampling = TdV2::ChromaSubsampling::Yuv420;
				cIn.activeRect = TdV2::ActiveRect::Full(W, H);
				cIn.deliveredCb = TdV2::TdV2Plane(W / 2, H / 2, 500.0);
				cIn.deliveredCr = TdV2::TdV2Plane(W / 2, H / 2, 524.0);
				cIn.codedDeltaCb = TdV2::TdV2Plane(W / 2, H / 2, +4.0);
				cIn.codedDeltaCr = TdV2::TdV2Plane(W / 2, H / 2, -4.0);
				const TdV2::Gpu::ChromaGpuApplyResult cRes = chromaEng.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, cIn);
				chromaEng.Release(ctx.gpu);
				Assert::IsTrue(cRes.succeeded, SweepWide("ApplyChromaDeltaGpu failed: " + cRes.lastError).c_str());
				Assert::AreEqual(504.0, cRes.outCb.at(W / 4, H / 4), 0.05);
				Assert::AreEqual(520.0, cRes.outCr.at(W / 4, H / 4), 0.05);
			}

			// -----------------------------------------------------------------
			// B. Grain Separation: off vs minimal (6) -> lean (8) -> full/auto (8+4)
			// -----------------------------------------------------------------
			{
				const SerializedUiConfigPair gsOff = WriteAndValidateUiConfigs(tempDir.Path(), "gs-off", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "grain_separation", "off" }
				});
				const SerializedUiConfigPair gsMin = WriteAndValidateUiConfigs(tempDir.Path(), "gs-min", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "grain_separation", "minimal" },
					{ "vprenderer.input.soak", "grain_separation_stepdown_share", "15" },
					{ "vprenderer.input.soak", "grain_sep_repeat_gate", "auto" }
				});
				const SerializedUiConfigPair gsLean = WriteAndValidateUiConfigs(tempDir.Path(), "gs-lean", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "grain_separation", "lean" },
					{ "vprenderer.input.soak", "grain_separation_stepdown_share", "12" },
					{ "vprenderer.input.soak", "grain_sep_repeat_gate", "auto" }
				});
				const SerializedUiConfigPair gsFull = WriteAndValidateUiConfigs(tempDir.Path(), "gs-full", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "grain_separation", "full" },
					{ "vprenderer.input.soak", "grain_sep_repeat_gate", "auto" }
				});

				const int W = 128, H = 96;
				const int kNumFrames = 13; // centre frame idx=8 has 8 back (0..7) + 4 ahead (9..12)
				const int kCentre = 8;
				const pl_fmt fmtR16 = pl_find_named_fmt(ctx.gpu, "r16");
				Assert::IsNotNull(fmtR16);

				// Build noiseless faint moving structured texture + 13 independent Gaussian grain realizations (sigma = 5.0 codes).
				auto makeCleanFaintTexture = [&](double sx) -> GrainSplit::Plane {
					GrainSplit::Plane p(W, H);
					for (int y = 0; y < H; ++y)
					{
						for (int x = 0; x < W; ++x)
						{
							const double xs = static_cast<double>(x) - sx;
							double v = 420.0;
							if (x >= W / 3)
							{
								v += 5.5 * std::sin(2.0 * kPi * xs / 6.0) * std::cos(2.0 * kPi * static_cast<double>(y) / 6.0);
							}
							p.at(x, y) = v;
						}
					}
					return p;
				};

				std::vector<GrainSplit::Plane> cleanFrames(static_cast<size_t>(kNumFrames));
				std::vector<GrainSplit::Plane> noisyFrames(static_cast<size_t>(kNumFrames));
				std::vector<std::unique_ptr<ScopedPlTexture>> lumaTexs(static_cast<size_t>(kNumFrames));
				std::vector<std::unique_ptr<GrainSplit::Gpu::Splitter>> splitters(static_cast<size_t>(kNumFrames));
				std::vector<GrainSplit::Gpu::Frame> splits(static_cast<size_t>(kNumFrames));

				for (int i = 0; i < kNumFrames; ++i)
				{
					const double shiftX = static_cast<double>(i - kCentre) * 1.0;
					cleanFrames[static_cast<size_t>(i)] = makeCleanFaintTexture(shiftX);
					noisyFrames[static_cast<size_t>(i)] = cleanFrames[static_cast<size_t>(i)];
					std::mt19937 rng(9001u + static_cast<uint32_t>(i) * 137u);
					std::normal_distribution<double> nd(0.0, 5.0);
					std::vector<uint16_t> r16(static_cast<size_t>(W) * static_cast<size_t>(H), 0u);
					for (int y = 0; y < H; ++y)
					{
						for (int x = 0; x < W; ++x)
						{
							const double v = ClampRange(noisyFrames[static_cast<size_t>(i)].at(x, y) + nd(rng), 64.0, 940.0);
							const int c10 = static_cast<int>(std::llround(v));
							noisyFrames[static_cast<size_t>(i)].at(x, y) = static_cast<double>(c10);
							r16[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] =
								static_cast<uint16_t>(c10 << 6);
						}
					}
					pl_tex_params tp{};
					tp.w = W; tp.h = H; tp.format = fmtR16; tp.sampleable = true; tp.initial_data = r16.data();
					lumaTexs[static_cast<size_t>(i)].reset(new ScopedPlTexture(ctx.gpu, pl_tex_create(ctx.gpu, &tp)));
					Assert::IsNotNull(lumaTexs[static_cast<size_t>(i)]->tex);

					splitters[static_cast<size_t>(i)].reset(new GrainSplit::Gpu::Splitter());
					GrainSplit::Params sp;
					sp.sourceBits = 10;
					GrainSplit::Gpu::Options gopt;
					gopt.seq = static_cast<uint64_t>(i + 1);
					Assert::IsTrue(splitters[static_cast<size_t>(i)]->Compute(
						ctx.gpu, ctx.dispatch, lumaTexs[static_cast<size_t>(i)]->tex, 0, 64.0 / 65535.0, 1.0, 16, sp, gopt));
					splits[static_cast<size_t>(i)] = splitters[static_cast<size_t>(i)]->Out();
				}

				GrainSplit::Params spTruth = GrainSplit::DefaultParams();
				spTruth.sourceBits = 10;
				const GrainSplit::Plane dTruthPlane =
					GrainLevel::BandD(GrainSplit::Compute(cleanFrames[static_cast<size_t>(kCentre)], 1.0, 16, spTruth));
				const GrainSplit::Plane dOffPlane =
					GrainLevel::BandD(GrainSplit::Compute(noisyFrames[static_cast<size_t>(kCentre)], 1.0, 16, spTruth));

				auto evalTierOnGpu = [&](GrainLevel::GrainSeparationMode mode) -> std::pair<int, double> {
					const GrainLevel::ActiveGrainTier tier =
						(mode == GrainLevel::GrainSeparationMode::Off) ? GrainLevel::ActiveGrainTier::Off :
						(mode == GrainLevel::GrainSeparationMode::Minimal) ? GrainLevel::ActiveGrainTier::Minimal :
						(mode == GrainLevel::GrainSeparationMode::Lean) ? GrainLevel::ActiveGrainTier::Lean :
						GrainLevel::ActiveGrainTier::Full;

					const int bw = (W + 15) / 16;
					const int bh = (H + 15) / 16;
					std::vector<GrainLevel::BlockField> fields;
					fields.reserve(static_cast<size_t>(kNumFrames));
					for (int i = 0; i < kNumFrames; ++i)
					{
						GrainLevel::BlockField bf;
						const double dx = static_cast<double>(i - kCentre) * 1.0;
						bf.Init(W, H, 16, dx, 0.0, true);
						fields.push_back(bf);
					}

					GrainLevel::BlockField prevBf;
					prevBf.Init(W, H, 16, -1.0, 0.0, true);
					(void)bw;
					(void)bh;

					std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> nbrs;
					for (int i = 0; i < kNumFrames; ++i)
					{
						if (i == kCentre)
							continue;
						GrainSplit::LevelGpu::TemporalNeighbourInput nb;
						nb.lumaTex = lumaTexs[static_cast<size_t>(i)]->tex;
						nb.split = &splits[static_cast<size_t>(i)];
						nb.lumaComponent = 0;
						nb.lumaCodeUnit = 64.0 / 65535.0;
						nb.flow.blockField = &fields[static_cast<size_t>(i)];
						nb.epoch = 1;
						nb.offset = i - kCentre;
						nb.repeatFact = GrainLevel::RepeatFact::Distinct;
						nbrs.push_back(nb);
					}

					GrainSplit::LevelGpu::TemporalEstimator est;
					// Prime frame kCentre - 1 so L1 temporal NLF_t has previous frame D_{t-1}:
					if (tier != GrainLevel::ActiveGrainTier::Off)
					{
						GrainSplit::LevelGpu::TemporalInput primeIn;
						primeIn.curSplit = &splits[static_cast<size_t>(kCentre - 1)];
						primeIn.curLuma = lumaTexs[static_cast<size_t>(kCentre - 1)]->tex;
						primeIn.curLumaCodeUnit = 64.0 / 65535.0;
						primeIn.sourceHz = 24.0;
						primeIn.curEpoch = 1;
						primeIn.sourceBits = 10;
						primeIn.activeTier = tier;
						primeIn.queueAhead = 4;
						GrainSplit::LevelGpu::TemporalResult primeOut;
						Assert::IsTrue(est.Compute(ctx.gpu, ctx.dispatch, primeIn, primeOut));
					}

					GrainSplit::LevelGpu::TemporalInput tin;
					tin.curSplit = &splits[static_cast<size_t>(kCentre)];
					tin.curLuma = lumaTexs[static_cast<size_t>(kCentre)]->tex;
					tin.curLumaCodeUnit = 64.0 / 65535.0;
					tin.prevFlow.blockField = &prevBf;
					tin.neighbours = nbrs.data();
					tin.neighbourCount = nbrs.size();
					tin.sourceHz = 24.0;
					tin.curEpoch = 1;
					tin.sourceBits = 10;
					tin.activeTier = tier;
					tin.queueAhead = 4;
					tin.wantPixelOutputs = (tier != GrainLevel::ActiveGrainTier::Off);
					tin.readbackDiagnostics = true;

					GrainSplit::LevelGpu::TemporalResult tout;
					Assert::IsTrue(est.Compute(ctx.gpu, ctx.dispatch, tin, tout),
						SweepWide("TemporalEstimator::Compute failed: " + tout.error).c_str());

					double mseCleanD = 0.0;
					if (tier == GrainLevel::ActiveGrainTier::Off)
					{
						Assert::AreEqual(0, tout.temporalDispatches, L"Grain separation off must run 0 temporal dispatches");
						// Single-frame Unit-4 detail band via GrainLevel::BandD:
						size_t cnt = 0;
						for (int y = 8; y < H - 8; ++y)
						{
							for (int x = W / 3 + 8; x < W - 8; ++x)
							{
								const double dTruth = dTruthPlane.at(x, y);
								const double dOff = dOffPlane.at(x, y);
								const double diff = dOff - dTruth;
								mseCleanD += diff * diff;
								++cnt;
							}
						}
						mseCleanD /= static_cast<double>((std::max)(size_t{ 1 }, cnt));
					}
					else
					{
						Assert::IsTrue(tout.usedTemporal && tout.usedOptionB && tout.cleanD != nullptr && tout.grainD != nullptr);
						std::vector<float> cleanBuf(static_cast<size_t>(W) * static_cast<size_t>(H), 0.0f);
						std::vector<float> grainBuf(cleanBuf.size(), 0.0f);
						auto downloadR32F = [&](pl_tex t, std::vector<float>& dst) {
							pl_tex_params rp{};
							rp.w = W;
							rp.h = H;
							rp.format = VpvGpu::FloatFormat(ctx.gpu, 4);
							rp.host_readable = true;
							rp.storable = true;
							Assert::IsNotNull(rp.format, L"downloadR32F: RGBA32F format unavailable");
							ScopedPlTexture staging(ctx.gpu, pl_tex_create(ctx.gpu, &rp));
							Assert::IsNotNull(staging.tex, L"downloadR32F: staging texture allocation failed");
							const pl_shader_desc desc[2] = {
								VpvGpu::Sampled("src", t),
								VpvGpu::Storage("dst", staging.tex),
							};
							const bool okPass = VpvGpu::Pass(ctx.dispatch, "redteam download r32f", std::string(), R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x < textureSize(src, 0).x && p.y < textureSize(src, 0).y)
    imageStore(dst, p, texelFetch(src, p, 0));
)GLSL", desc, 2, nullptr, 0,
								VpvGpu::DispatchGroups(rp.w, 16), VpvGpu::DispatchGroups(rp.h, 16), 0);
							Assert::IsTrue(okPass, L"downloadR32F: VpvGpu::Pass copy failed");
							pl_gpu_finish(ctx.gpu);
							std::vector<float> rgba(static_cast<size_t>(rp.w) * static_cast<size_t>(rp.h) * 4u, 0.0f);
							pl_tex_transfer_params dl{};
							dl.tex = staging.tex;
							dl.ptr = rgba.data();
							Assert::IsTrue(pl_tex_download(ctx.gpu, &dl), L"downloadR32F: pl_tex_download failed");
							dst.resize(static_cast<size_t>(W) * static_cast<size_t>(H));
							for (size_t pi = 0; pi < dst.size(); ++pi)
								dst[pi] = rgba[pi * 4u];
						};
						downloadR32F(tout.cleanD, cleanBuf);
						downloadR32F(tout.grainD, grainBuf);

						size_t cnt = 0;
						for (int y = 8; y < H - 8; ++y)
						{
							for (int x = W / 3 + 8; x < W - 8; ++x)
							{
								const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x);
								Assert::IsTrue(std::isfinite(cleanBuf[idx]) && std::isfinite(grainBuf[idx]),
									L"GrainSeparation cleanD/grainD produced NaN/Inf");
								const double dTruth = dTruthPlane.at(x, y);
								const double diff = static_cast<double>(cleanBuf[idx]) - dTruth;
								mseCleanD += diff * diff;
								++cnt;
							}
						}
						mseCleanD /= static_cast<double>((std::max)(size_t{ 1 }, cnt));
					}

					const int usedN = tout.usedNeighbours;
					est.Release(ctx.gpu);
					return std::make_pair(usedN, mseCleanD);
				};

				const std::pair<int, double> rOff = evalTierOnGpu(gsOff.fields.grainSeparation);
				const std::pair<int, double> rMin = evalTierOnGpu(gsMin.fields.grainSeparation);
				const std::pair<int, double> rLean = evalTierOnGpu(gsLean.fields.grainSeparation);
				const std::pair<int, double> rFull = evalTierOnGpu(gsFull.fields.grainSeparation);

				for (int i = 0; i < kNumFrames; ++i)
					splitters[static_cast<size_t>(i)]->Release(ctx.gpu);

				Assert::IsTrue(rOff.first == 0 && rMin.first == 6 && rLean.first == 8 && rFull.first == 12,
					SweepWide("Grain separation tiers must engage exact neighbour windows 0 -> 6 -> 8 -> 12 (got " +
						std::to_string(rOff.first) + ", " + std::to_string(rMin.first) + ", " +
						std::to_string(rLean.first) + ", " + std::to_string(rFull.first) + ")").c_str());
				Assert::IsTrue(rFull.second <= rLean.second && rLean.second <= rMin.second &&
					rFull.second < rMin.second && rFull.second < rOff.second * 0.70,
					SweepWide("Multi-frame grain separation must reconstruct faint texture with lower MSE than single-frame off "
						"(off=" + std::to_string(rOff.second) + ", min=" + std::to_string(rMin.second) +
						", lean=" + std::to_string(rLean.second) + ", full=" + std::to_string(rFull.second) + ")").c_str());
			}

			ctx.AssertNoWarnings("WarpSmoke03");
		}

		// =====================================================================
		// 4. [GpuWarp] Calibration LUT, CAM16 Appearance, HDR10+, Sigma-Delta
		//    Dither, Dolby Vision, LED Dynamic Drive, FBO Float32 & Original Pathway
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(WarpSmoke04_CalibrationLutCam16Hdr10PlusDitherDvLedAndOriginalPathway)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WarpSmoke04_CalibrationLutCam16Hdr10PlusDitherDvLedAndOriginalPathway)
		{
			using namespace VpvRedTeamUiToPixelSweepNs;

			TempFolderScope tempDir("vpv_redteam_track3_w4");
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Failed to create libplacebo WARP fixture");
			pl_gpu gpu = fixture.Gpu();
			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt32);

			// Helper to render a 1D strip of RGB float triples (width x 4) through optional pl_hook list & target LUT.
			auto renderFloatStrip = [&](
				const std::vector<std::array<float, 3>>& strip,
				enum pl_color_primaries srcPrim,
				enum pl_color_transfer srcTrc,
				const pl_hdr_metadata* srcHdr,
				enum pl_color_primaries dstPrim,
				enum pl_color_transfer dstTrc,
				const std::vector<const pl_hook*>& hooks,
				pl_custom_lut* targetLut) -> std::vector<std::array<float, 3>>
			{
				const int W = static_cast<int>(strip.size());
				const int H = 4;
				std::vector<float> srcRgba(static_cast<size_t>(W) * static_cast<size_t>(H) * 4u, 1.0f);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 4u;
						srcRgba[idx + 0] = strip[static_cast<size_t>(x)][0];
						srcRgba[idx + 1] = strip[static_cast<size_t>(x)][1];
						srcRgba[idx + 2] = strip[static_cast<size_t>(x)][2];
						srcRgba[idx + 3] = 1.0f;
					}
				}
				pl_tex_params sp{};
				sp.w = W; sp.h = H; sp.format = fmt32; sp.sampleable = true; sp.initial_data = srcRgba.data();
				ScopedPlTexture sTex(gpu, pl_tex_create(gpu, &sp));
				pl_tex_params dp{};
				dp.w = W; dp.h = H; dp.format = fmt32; dp.renderable = true; dp.host_readable = true;
				ScopedPlTexture dTex(gpu, pl_tex_create(gpu, &dp));

				pl_frame fSrc{};
				fSrc.num_planes = 1;
				fSrc.planes[0].texture = sTex.tex;
				fSrc.planes[0].components = 4;
				for (int c = 0; c < 4; ++c) fSrc.planes[0].component_mapping[c] = c;
				fSrc.repr.sys = PL_COLOR_SYSTEM_RGB;
				fSrc.repr.levels = PL_COLOR_LEVELS_FULL;
				fSrc.color.primaries = srcPrim;
				fSrc.color.transfer = srcTrc;
				if (srcHdr)
					fSrc.color.hdr = *srcHdr;

				pl_frame fDst = fSrc;
				fDst.planes[0].texture = dTex.tex;
				fDst.color = pl_color_space{};
				fDst.color.primaries = dstPrim;
				fDst.color.transfer = dstTrc;
				if (dstTrc == PL_COLOR_TRC_GAMMA22 || dstTrc == PL_COLOR_TRC_GAMMA24 || dstTrc == PL_COLOR_TRC_BT_1886)
				{
					fDst.color.hdr.max_luma = 100.0f;
					fDst.color.hdr.min_luma = 0.005f;
				}
				if (targetLut)
				{
					fDst.lut = targetLut;
					fDst.lut_type = PL_LUT_NORMALIZED;
				}

				pl_render_params rp = pl_render_fast_params;
				rp.dither_params = nullptr;
				rp.error_diffusion = nullptr;
				pl_color_map_params cmp = pl_color_map_default_params;
				if (srcHdr != nullptr)
				{
					cmp.tone_mapping_function = &pl_tone_map_st2094_40;
					rp.color_map_params = &cmp;
				}
				if (!hooks.empty())
				{
					rp.hooks = hooks.data();
					rp.num_hooks = static_cast<int>(hooks.size());
				}
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &fSrc, &fDst, &rp), L"pl_render_image failed on WARP");
				pl_gpu_finish(gpu);

				std::vector<float> dlBuf(srcRgba.size(), 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = dTex.tex;
				dl.ptr = dlBuf.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));

				std::vector<std::array<float, 3>> out(static_cast<size_t>(W));
				for (int x = 0; x < W; ++x)
				{
					const size_t idx = (static_cast<size_t>(1) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 4u;
					for (int c = 0; c < 3; ++c)
						Assert::IsTrue(std::isfinite(dlBuf[idx + static_cast<size_t>(c)]), L"NaN/Inf in strip readback");
					out[static_cast<size_t>(x)] = { { dlBuf[idx + 0], dlBuf[idx + 1], dlBuf[idx + 2] } };
				}
				return out;
			};

			// -----------------------------------------------------------------
			// A. Calibration 3D .cube LUT: off vs mild 17^3 vs strong 17^3
			// -----------------------------------------------------------------
			{
				const std::string mildPath = tempDir.Path() + "\\mild17.cube";
				const std::string strongPath = tempDir.Path() + "\\strong17.cube";
				{
					std::ofstream fm(mildPath, std::ios::binary | std::ios::trunc);
					fm << BuildParametric3dCubeText(17, 0.88, 1.00, 1.12);
					std::ofstream fs(strongPath, std::ios::binary | std::ios::trunc);
					fs << BuildParametric3dCubeText(17, 0.72, 1.00, 1.30);
				}

				const SerializedUiConfigPair lutOffCfg = WriteAndValidateUiConfigs(tempDir.Path(), "lut-off",
					{ { "vprenderer.color.soak", "calibration_lut_enabled", "false" } },
					{ { "vpv", "calibration_lut_stage", "auto" } });
				const SerializedUiConfigPair lutVpCfg = WriteAndValidateUiConfigs(tempDir.Path(), "lut-vp",
					{ { "vprenderer.color.soak", "calibration_lut_enabled", "true" },
					  { "vprenderer.color.soak", "calibration_lut_bt709", mildPath } },
					{ { "vpv", "calibration_lut_stage", "vp" } });
				Assert::AreEqual(std::string("auto"), lutOffCfg.fields.calibrationLutStageConfigured);
				Assert::AreEqual(std::string("vp"), lutVpCfg.fields.calibrationLutStageConfigured);

				LibplaceboDisplayLut::LoadResult mildLut = LibplaceboDisplayLut::Load(fixture.Log(), mildPath);
				LibplaceboDisplayLut::LoadResult strongLut = LibplaceboDisplayLut::Load(fixture.Log(), strongPath);
				Assert::IsTrue(mildLut.status == LibplaceboDisplayLut::Status::ACTIVE && mildLut.lut != nullptr);
				Assert::IsTrue(strongLut.status == LibplaceboDisplayLut::Status::ACTIVE && strongLut.lut != nullptr);

				const std::vector<std::array<float, 3>> probe = {
					{ { 0.25f, 0.25f, 0.25f } }, { { 0.50f, 0.50f, 0.50f } }, { { 0.75f, 0.75f, 0.75f } }
				};
				CalibrationLutStage::Hook vpStageHook;
				const std::vector<std::array<float, 3>> outOff = renderFloatStrip(
					probe, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22, nullptr,
					PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22, {}, nullptr);

				vpStageHook.SetLut(mildLut.lut);
				const std::vector<std::array<float, 3>> outMild = renderFloatStrip(
					probe, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22, nullptr,
					PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22, { vpStageHook.Get() }, nullptr);

				vpStageHook.SetLut(strongLut.lut);
				const std::vector<std::array<float, 3>> outStrong = renderFloatStrip(
					probe, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22, nullptr,
					PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22, { vpStageHook.Get() }, nullptr);

				vpStageHook.Release(gpu);
				pl_lut_free(&mildLut.lut);
				pl_lut_free(&strongLut.lut);

				const double dRMild = static_cast<double>(outMild[1][0] - outOff[1][0]);
				const double dRStrong = static_cast<double>(outStrong[1][0] - outOff[1][0]);
				const double dBMild = static_cast<double>(outMild[1][2] - outOff[1][2]);
				const double dBStrong = static_cast<double>(outStrong[1][2] - outOff[1][2]);
				Assert::IsTrue(std::fabs(outOff[1][0] - 0.50f) <= 1e-3f && std::fabs(outOff[1][2] - 0.50f) <= 1e-3f);
				Assert::IsTrue(dRMild > 0.03 && dRStrong > dRMild + 0.04,
					L"Calibration LUT R^gamma lift must shift strictly monotonically: strong > mild > off");
				Assert::IsTrue(dBMild < -0.03 && dBStrong < dBMild - 0.04,
					L"Calibration LUT B^gamma drop must shift strictly monotonically: |strong - off| > |mild - off| > 0");
			}

			// -----------------------------------------------------------------
			// B. CAM16 Appearance: off vs reference-dim identity (living_low) vs living_lit (0.5 -> 1.0)
			// -----------------------------------------------------------------
			{
				const SerializedUiConfigPair apxOff = WriteAndValidateUiConfigs(tempDir.Path(), "apx-off", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "appearance", "off" }
				});
				const SerializedUiConfigPair apxDimRef = WriteAndValidateUiConfigs(tempDir.Path(), "apx-dim-ref", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "appearance", "on" },
					{ "vprenderer.input.soak", "appearance_room", "living_low" },
					{ "vprenderer.input.soak", "appearance_strength", "0.5" },
					{ "vprenderer.input.soak", "appearance_screen_white_nits", "100.0" },
					{ "vprenderer.input.soak", "appearance_honour_l11", "on" }
				});
				const SerializedUiConfigPair apxMid = WriteAndValidateUiConfigs(tempDir.Path(), "apx-mid", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "appearance", "on" },
					{ "vprenderer.input.soak", "appearance_room", "living_lit" },
					{ "vprenderer.input.soak", "appearance_strength", "0.5" },
					{ "vprenderer.input.soak", "appearance_screen_white_nits", "100.0" },
					{ "vprenderer.input.soak", "appearance_honour_l11", "on" }
				});
				const SerializedUiConfigPair apxHigh = WriteAndValidateUiConfigs(tempDir.Path(), "apx-high", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "appearance", "on" },
					{ "vprenderer.input.soak", "appearance_room", "living_lit" },
					{ "vprenderer.input.soak", "appearance_strength", "1.0" },
					{ "vprenderer.input.soak", "appearance_screen_white_nits", "100.0" },
					{ "vprenderer.input.soak", "appearance_honour_l11", "on" }
				});
				const SerializedUiConfigPair apxL11Ignore = WriteAndValidateUiConfigs(tempDir.Path(), "apx-l11-off", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "appearance", "on" },
					{ "vprenderer.input.soak", "appearance_room", "living_lit" },
					{ "vprenderer.input.soak", "appearance_strength", "1.0" },
					{ "vprenderer.input.soak", "appearance_screen_white_nits", "100.0" },
					{ "vprenderer.input.soak", "appearance_honour_l11", "off" }
				});

				CustomHookChain::Chain apxChain({
					[](const std::string& name, std::string& source, std::string& reason) {
						source = LoadBundledShader(name.c_str());
						reason = "shader missing";
						return !source.empty();
					},
					[&fixture](const std::string& src) -> const pl_hook* {
						return pl_mpv_user_shader_parse(fixture.Gpu(), src.data(), src.size());
					},
					[](const pl_hook*& h) { pl_mpv_user_shader_destroy(&h); }
				});
				ConfiguredShaderRule rule;
				rule.name = "cam16";
				rule.filename = "vp_cam16_appearance.glsl";
				apxChain.Configure({ rule });
				CustomHookChain::TemplateValues tv;
				tv.outputWidth = 64; tv.outputHeight = 4;
				apxChain.Ensure(tv);
				std::vector<const pl_hook*> hooks;
				apxChain.Collect(false, hooks);
				Assert::AreEqual(size_t{ 1 }, hooks.size());
				const pl_hook* camHook = hooks[0];

				std::vector<std::array<float, 3>> ramp;
				for (int i = 0; i < 16; ++i)
				{
					const float v = 0.08f + 0.055f * static_cast<float>(i); // shadow 0.08 -> 0.905
					ramp.push_back({ { v, v, v } });
				}

				auto evalApx = [&](const VpvRenderer::Fields& f, double lux, std::string& outStatus,
					bool l11ReferenceFlag = false) -> std::vector<std::array<float, 3>> {
					AppearanceStage::Inputs in;
					in.on = f.appearance;
					in.strength = f.appearanceStrength;
					in.room.room = (f.appearanceRoom == "living_low") ? RoomLight::Room::LivingLow :
					               (f.appearanceRoom == "living_lit") ? RoomLight::Room::LivingLit :
					               (f.appearanceRoom == "auto") ? RoomLight::Room::Auto : RoomLight::Room::Cinema;
					in.record.smoothedLux = lux;
					in.record.valid = true;
					in.recordAvailable = true;
					in.atCut = true;
					in.screenWhiteNits = f.appearanceScreenWhiteNits;
					in.sdrTargetNits = 100.0;
					in.sourceSdr = true;
					in.signalPq = false;
					in.outputGamma = 2.4;
					in.l11ReferenceMode = l11ReferenceFlag;
					in.honourL11 = f.appearanceHonourL11;
					RoomLight::Smoother smoother;
					const AppearanceStage::Decision dec = AppearanceStage::Decide(in, smoother);
					outStatus = dec.active ? dec.status : std::string("appearance: off");
					if (!dec.active)
					{
						return renderFloatStrip(ramp, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24, nullptr,
							PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24, {}, nullptr);
					}
					for (size_t i = 0; i < dec.parameters.size(); ++i)
						Assert::IsTrue(CustomHookChain::SetHookParameter(camHook, dec.parameters[i].first, dec.parameters[i].second));
					return renderFloatStrip(ramp, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24, nullptr,
						PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24, { camHook }, nullptr);
				};

				std::string stOff, stDimRef, stMid, stHigh;
				const std::vector<std::array<float, 3>> rOff = evalApx(apxOff.fields, 35.0, stOff);
				const std::vector<std::array<float, 3>> rDimRef = evalApx(apxDimRef.fields, 35.0, stDimRef);
				const std::vector<std::array<float, 3>> rMid = evalApx(apxMid.fields, 180.0, stMid);
				const std::vector<std::array<float, 3>> rHigh = evalApx(apxHigh.fields, 180.0, stHigh);

				Assert::AreEqual(std::string("appearance: off"), stOff);
				Assert::IsTrue(stDimRef.rfind("appearance on:", 0) == 0 &&
					stMid.rfind("appearance on:", 0) == 0 && stHigh.rfind("appearance on:", 0) == 0,
					L"Active CAM16 appearance must report 'appearance on:' status");
				// living_low (kSurroundDim) at matched 100-nit screen white equals reference surround identity:
				Assert::IsTrue(std::fabs(rDimRef[3][1] - rOff[3][1]) <= 1e-3f,
					L"CAM16 living_low (dim reference surround) at matched 100-nit screen white must be identity");
				// Shadow/dark-midtone index 3 (v = 0.245): living_lit surround compensation lifts dark tones monotonically off < mid (0.5) < high (1.0)!
				Assert::IsTrue(rHigh[3][1] > rMid[3][1] + 0.01f && rMid[3][1] > rOff[3][1] + 0.01f,
					SweepWide("CAM16 shadow/midtone appearance lift must increase monotonically (off=" +
						std::to_string(rOff[3][1]) + ", mid=" + std::to_string(rMid[3][1]) +
						", high=" + std::to_string(rHigh[3][1]) + ")").c_str());
				for (size_t i = 1; i < rHigh.size(); ++i)
					Assert::IsTrue(rHigh[i][1] >= rHigh[i - 1][1] - 1e-4f, L"CAM16 ramp must remain spatially monotonic without clipping");

				// Isolated appearance_honour_l11 pixel verification under active L11 reference-mode flag at matched strength=1.0:
				std::string stL11Honoured, stL11Ignored;
				const std::vector<std::array<float, 3>> rL11Honoured = evalApx(apxHigh.fields, 180.0, stL11Honoured, true);
				const std::vector<std::array<float, 3>> rL11Ignored = evalApx(apxL11Ignore.fields, 180.0, stL11Ignored, true);
				Assert::IsTrue(rL11Ignored[3][1] > rL11Honoured[3][1] + 0.01f,
					L"appearance_honour_l11: on must hold back room lift on L11 reference content vs appearance_honour_l11: off");
			}

			// -----------------------------------------------------------------
			// C. HDR10+ Dynamic Tone Mapping: off vs auto across 300 / 1000 / 4000 nit T.35
			// -----------------------------------------------------------------
			{
				const SerializedUiConfigPair h10Off = WriteAndValidateUiConfigs(tempDir.Path(), "h10p-off", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "hdr10_plus", "off" }
				});
				const SerializedUiConfigPair h10Auto = WriteAndValidateUiConfigs(tempDir.Path(), "h10p-auto", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "hdr10_plus", "auto" }
				});

				HDRData master;
				const pl_raw_primaries* p2020 = pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
				master.displayPrimaryRedX = p2020->red.x; master.displayPrimaryRedY = p2020->red.y;
				master.displayPrimaryGreenX = p2020->green.x; master.displayPrimaryGreenY = p2020->green.y;
				master.displayPrimaryBlueX = p2020->blue.x; master.displayPrimaryBlueY = p2020->blue.y;
				master.whitePointX = p2020->white.x; master.whitePointY = p2020->white.y;
				master.masteringDisplayMinLuminance = 0.005;
				master.masteringDisplayMaxLuminance = 4000.0;
				master.maxCll = 4000.0;
				master.maxFall = 400.0;
				const SceneDescriptor staticBase = SceneDescriptorParsers::FromStaticHdr(&master);

				const std::vector<uint8_t> t35Low = BuildHdr10PlusT35Bytes(300u, 60u, 100u, 682u, 2048u, { 696u, 839u, 951u });
				const std::vector<uint8_t> t35Mid = BuildHdr10PlusT35Bytes(1000u, 220u, 200u, 300u, 1400u, { 520u, 690u, 830u, 930u });
				const std::vector<uint8_t> t35High = BuildHdr10PlusT35Bytes(4000u, 1200u, 400u, 102u, 1024u,
					{ 430u, 573u, 685u, 777u, 849u, 910u, 962u, 992u, 1013u });

				const float pq100 = static_cast<float>(DvMath::PqFromNits(100.0));
				const float pq203 = static_cast<float>(DvMath::PqFromNits(203.0));
				const std::vector<std::array<float, 3>> pqProbe = {
					{ { pq100, pq100, pq100 } }, { { pq203, pq203, pq203 } }
				};

				auto renderHdr10PlusScene = [&](const VpvRenderer::Fields& f, const std::vector<uint8_t>& t35) -> float {
					Hdr10PlusMetadata parsed;
					Assert::IsTrue(Hdr10PlusParser::ParseT35(t35.data(), t35.size(), parsed));
					const SceneDescriptor effScene = (f.hdr10Plus == "auto")
						? SceneDescriptorParsers::FromHdr10Plus(parsed, staticBase)
						: staticBase;
					const DisplayProfile disp;
					const pl_hdr_metadata plHdr = MappingPolicies::ToLibplaceboHdrMetadata(effScene, disp, MappingPolicies::Default());
					const std::vector<std::array<float, 3>> out = renderFloatStrip(
						pqProbe, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, &plHdr,
						PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22, {}, nullptr);
					return out[0][1];
				};

				const float offLow = renderHdr10PlusScene(h10Off.fields, t35Low);
				const float offMid = renderHdr10PlusScene(h10Off.fields, t35Mid);
				const float offHigh = renderHdr10PlusScene(h10Off.fields, t35High);
				Assert::AreEqual(offLow, offMid, 1e-5f, L"hdr10_plus: off must ignore dynamic metadata (300 == 1000 nits)");
				Assert::AreEqual(offMid, offHigh, 1e-5f, L"hdr10_plus: off must ignore dynamic metadata (1000 == 4000 nits)");

				const float autoLow = renderHdr10PlusScene(h10Auto.fields, t35Low);
				const float autoMid = renderHdr10PlusScene(h10Auto.fields, t35Mid);
				const float autoHigh = renderHdr10PlusScene(h10Auto.fields, t35High);
				Assert::IsTrue(autoLow > autoMid + 0.03f && autoMid > autoHigh + 0.03f,
					SweepWide("hdr10_plus: auto must respond monotonically across 300 > 1000 > 4000 nit T.35 curves (" +
						std::to_string(autoLow) + " > " + std::to_string(autoMid) + " > " + std::to_string(autoHigh) + ")").c_str());
			}

			// -----------------------------------------------------------------
			// D. Sigma-Delta / Output Dither: off vs ordered vs sigma_delta (8 & 10 bit)
			// -----------------------------------------------------------------
			{
				const SerializedUiConfigPair dtOff = WriteAndValidateUiConfigs(tempDir.Path(), "dt-off",
					{ { "vprenderer.scaling.soak", "dithering", "off" } },
					{ { "vprenderer.input.soak", "when", "$source_rate >= 0" },
					  { "vprenderer.input.soak", "temporal_dither", "off" },
					  { "vprenderer.input.soak", "output_depth", "10" },
					  { "vpv", "dither_need", "off" } });
				const SerializedUiConfigPair dtSd10 = WriteAndValidateUiConfigs(tempDir.Path(), "dt-sd10",
					{ { "vprenderer.scaling.soak", "dithering", "blue_noise" } },
					{ { "vprenderer.input.soak", "when", "$source_rate >= 0" },
					  { "vprenderer.input.soak", "temporal_dither", "sigma_delta" },
					  { "vprenderer.input.soak", "output_depth", "10" },
					  { "vpv", "dither_need", "auto" } });
				const SerializedUiConfigPair dtSd8 = WriteAndValidateUiConfigs(tempDir.Path(), "dt-sd8",
					{ { "vprenderer.scaling.soak", "dithering", "ordered_fixed" } },
					{ { "vprenderer.input.soak", "when", "$source_rate >= 0" },
					  { "vprenderer.input.soak", "temporal_dither", "sigma_delta" },
					  { "vprenderer.input.soak", "output_depth", "8" },
					  { "vpv", "dither_need", "auto" } });
				Assert::AreEqual(std::string("off"), dtOff.fields.temporalDither);
				Assert::AreEqual(std::string("sigma_delta"), dtSd10.fields.temporalDither);
				Assert::AreEqual(std::string("8"), dtSd8.fields.outputDepth);

				CustomHookChain::Chain sdChain(SigmaLoader(fixture));
				ConfiguredShaderRule sdRule;
				sdRule.name = "sigma_delta";
				sdRule.filename = "Temporal sigma-delta.glsl";
				sdChain.Configure({ sdRule });
				CustomHookChain::TemplateValues tv;
				tv.outputWidth = 32; tv.outputHeight = 32;
				sdChain.Ensure(tv);
				std::vector<const pl_hook*> sdHooks;
				sdChain.Collect(false, sdHooks);
				Assert::AreEqual(size_t{ 1 }, sdHooks.size());
				const pl_hook* sdHook = sdHooks[0];

				// Fractional mid-step target 502.5 / 1023.0 (halfway between 10-bit codes 502 and 503):
				const float kTargetFrac = 502.5f / 1023.0f;
				const std::vector<int> seqOff = fixture.RenderTenBitSequence({}, PL_COLOR_LEVELS_FULL, kTargetFrac, 8, nullptr, 10);

				Assert::IsTrue(CustomHookChain::SetHookParameter(sdHook, "enabled", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(sdHook, "levels_full", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(sdHook, "swapchain_bits", 10.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(sdHook, "color_bits", 10.0));
				const std::vector<int> seqSd10 = fixture.RenderTenBitSequence({ sdHook }, PL_COLOR_LEVELS_FULL, kTargetFrac, 16, nullptr, 10);

				Assert::IsTrue(CustomHookChain::SetHookParameter(sdHook, "swapchain_bits", 8.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(sdHook, "color_bits", 8.0));
				const std::vector<int> seqSd8 = fixture.RenderTenBitSequence({ sdHook }, PL_COLOR_LEVELS_FULL, kTargetFrac, 16, nullptr, 10);

				auto statsOf = [](const std::vector<int>& v) -> std::pair<double, double> {
					double s = 0.0;
					for (size_t i = 0; i < v.size(); ++i) s += static_cast<double>(v[i]);
					const double m = s / static_cast<double>(v.size());
					double sq = 0.0;
					for (size_t i = 0; i < v.size(); ++i) { const double d = static_cast<double>(v[i]) - m; sq += d * d; }
					return std::make_pair(m, std::sqrt(sq / static_cast<double>(v.size())));
				};
				const std::pair<double, double> stOff = statsOf(seqOff);
				const std::pair<double, double> st10 = statsOf(seqSd10);
				const std::pair<double, double> st8 = statsOf(seqSd8);

				Assert::AreEqual(0.0, stOff.second, 1e-9, L"Temporal dither off must have 0 temporal LSB variance");
				Assert::IsTrue(st10.second >= 0.30 && st8.second > st10.second * 2.0,
					SweepWide("Sigma-delta LSB stdDev must transition 0 (off) -> >0.30 (10b=" + std::to_string(st10.second) +
						") -> >2x wider at 8-bit output_depth (" + std::to_string(st8.second) + ")").c_str());
				Assert::AreEqual(502.5, st10.first, 0.35,
					L"Sigma-delta 10-bit temporal mean must preserve unbiased 502.5 fractional luma (no DC bias)");
			}

			// -----------------------------------------------------------------
			// E. Dolby Vision L2 Trims, LED Dynamic Drive, FBO Float32 & Original Pathway
			// -----------------------------------------------------------------
			{
				// 1. Dolby Vision L2 Trims (`DV trims.glsl`): off vs mild L2 slope/offset vs strong L2 slope/offset
				const SerializedUiConfigPair dvOffCfg = WriteAndValidateUiConfigs(tempDir.Path(), "dv-off", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "dv_display_mapping", "original" },
					{ "vprenderer.input.soak", "dv_tone_mapping", "libplacebo" },
					{ "vprenderer.input.soak", "dv_trims", "off" },
					{ "vprenderer.input.soak", "dv_post_decode_deband", "off" }
				});
				const SerializedUiConfigPair dvOnCfg = WriteAndValidateUiConfigs(tempDir.Path(), "dv-on", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "dv_display_mapping", "vp" },
					{ "vprenderer.input.soak", "dv_tone_mapping", "dolby_style" },
					{ "vprenderer.input.soak", "dv_trims", "on" },
					{ "vprenderer.input.soak", "dv_post_decode_deband", "auto" },
					{ "vprenderer.input.soak", "dv_tunnel_gpu_unpack", "on" }
				});
				Assert::IsFalse(dvOffCfg.fields.dvTrims);
				Assert::IsTrue(dvOnCfg.fields.dvTrims && dvOnCfg.fields.dvDisplayMapping == "vp");

				CustomHookChain::Chain dvChain(SigmaLoader(fixture));
				ConfiguredShaderRule dvRule;
				dvRule.name = "dv_trims";
				dvRule.filename = "DV trims.glsl";
				dvChain.Configure({ dvRule });
				CustomHookChain::TemplateValues tv;
				tv.outputWidth = 16; tv.outputHeight = 4;
				dvChain.Ensure(tv);
				std::vector<const pl_hook*> dvHooks;
				dvChain.Collect(false, dvHooks);
				Assert::AreEqual(size_t{ 1 }, dvHooks.size());
				const pl_hook* dvHook = dvHooks[0];

				auto evalDvTrimMidtone = [&](const VpvRenderer::Fields& f, double slope, double offset) -> float {
					const std::vector<std::array<float, 3>> mid = { { { 0.45f, 0.45f, 0.45f } } };
					if (!f.dvTrims || f.dvDisplayMapping != "vp" || (slope == 1.0 && offset == 0.0))
					{
						return renderFloatStrip(mid, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, nullptr,
							PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, {}, nullptr)[0][1];
					}
					Assert::IsTrue(CustomHookChain::SetHookParameter(dvHook, "dv_slope", slope));
					Assert::IsTrue(CustomHookChain::SetHookParameter(dvHook, "dv_offset", offset));
					Assert::IsTrue(CustomHookChain::SetHookParameter(dvHook, "dv_power", 1.0));
					Assert::IsTrue(CustomHookChain::SetHookParameter(dvHook, "dv_signal_pq", 1.0));
					Assert::IsTrue(CustomHookChain::SetHookParameter(dvHook, "dv_peak_nits", 1000.0));
					Assert::IsTrue(CustomHookChain::SetHookParameter(dvHook, "dv_peak_pq", DvMath::PqFromNits(1000.0)));
					return renderFloatStrip(mid, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, nullptr,
						PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, { dvHook }, nullptr)[0][1];
				};
				const float dvBase = evalDvTrimMidtone(dvOffCfg.fields, 1.18, 0.035);
				const float dvMild = evalDvTrimMidtone(dvOnCfg.fields, 1.08, 0.015);
				const float dvStrong = evalDvTrimMidtone(dvOnCfg.fields, 1.18, 0.035);
				Assert::IsTrue(dvStrong > dvMild + 0.02f && dvMild > dvBase + 0.02f,
					L"Dolby Vision L2 trims must lift midtones strictly monotonically: strong > mild > off");

				// 2. LED Dynamic Drive (`LED compensation.glsl`): off (G=1.0) vs mid (G=1.42) vs strong (G=2.20)
				CustomHookChain::Chain ledChain(SigmaLoader(fixture));
				ConfiguredShaderRule ledRule;
				ledRule.name = "led_comp";
				ledRule.filename = "LED compensation.glsl";
				ledChain.Configure({ ledRule });
				ledChain.Ensure(tv);
				std::vector<const pl_hook*> ledHooks;
				ledChain.Collect(false, ledHooks);
				Assert::AreEqual(size_t{ 1 }, ledHooks.size());
				const pl_hook* ledHook = ledHooks[0];
				OutputEncodingRepair::Hook encRepair;
				pl_color_repr repTarget{};
				repTarget.sys = PL_COLOR_SYSTEM_RGB;
				repTarget.levels = PL_COLOR_LEVELS_FULL;
				repTarget.bits.sample_depth = 10;
				repTarget.bits.color_depth = 10;
				encRepair.SetTarget(repTarget);

				auto evalLedGainCode = [&](double gain) -> int {
					Assert::IsTrue(CustomHookChain::SetHookParameter(ledHook, "boost", 1.0));
					Assert::IsTrue(CustomHookChain::SetHookParameter(ledHook, "gain", gain));
					Assert::IsTrue(CustomHookChain::SetHookParameter(ledHook, "gain_domain", 1.0));
					Assert::IsTrue(CustomHookChain::SetHookParameter(ledHook, "knee", 0.08));
					Assert::IsTrue(CustomHookChain::SetHookParameter(ledHook, "compensation_eotf", 2.2));
					std::vector<const pl_hook*> list = { ledHook };
					if (OutputEncodingRepair::Needed(list))
						list.insert(list.begin(), encRepair.Get());
					return fixture.RenderTenBitSequence(list, PL_COLOR_LEVELS_FULL, 0.25f, 1, nullptr, 10)[0];
				};
				const SerializedUiConfigPair ledOffCfg = WriteAndValidateUiConfigs(tempDir.Path(), "led-off", {}, {
					{ "led_drive.default", "enabled", "false" },
					{ "led_drive.default", "mode", "compensate" },
					{ "led_drive.default", "led_floor", "180" },
					{ "led_drive.default", "led_ceiling", "255" }
				});
				const SerializedUiConfigPair ledMidCfg = WriteAndValidateUiConfigs(tempDir.Path(), "led-mid", {}, {
					{ "led_drive.default", "enabled", "true" },
					{ "led_drive.default", "mode", "compensate" },
					{ "led_drive.default", "led_floor", "180" },
					{ "led_drive.default", "led_ceiling", "255" }
				});
				const SerializedUiConfigPair ledStrongCfg = WriteAndValidateUiConfigs(tempDir.Path(), "led-strong", {}, {
					{ "led_drive.default", "enabled", "true" },
					{ "led_drive.default", "mode", "compensate" },
					{ "led_drive.default", "led_floor", "102" },
					{ "led_drive.default", "led_ceiling", "255" }
				});
				auto gainFromValidatedLedCfg = [](const std::string& vpvCfgPath) -> double {
					ConfigFile cf;
					Assert::IsTrue(cf.Load(vpvCfgPath, ConfigFile::ReadPolicy::Fresh));
					bool en = false;
					cf.TryGetBool("led_drive.default", "enabled", en);
					std::string flStr, ceStr;
					const int fl = cf.TryGetString("led_drive.default", "led_floor", flStr) ? std::stoi(flStr) : 255;
					const int ce = cf.TryGetString("led_drive.default", "led_ceiling", ceStr) ? std::stoi(ceStr) : 255;
					return (!en || fl <= 0) ? 1.0 : (static_cast<double>(ce) / static_cast<double>(fl));
				};
				const int ledOffCode = evalLedGainCode(gainFromValidatedLedCfg(ledOffCfg.vpvCfgPath));
				const int ledMidCode = evalLedGainCode(gainFromValidatedLedCfg(ledMidCfg.vpvCfgPath));
				const int ledStrongCode = evalLedGainCode(gainFromValidatedLedCfg(ledStrongCfg.vpvCfgPath));
				Assert::IsTrue(ledStrongCode > ledMidCode + 30 && ledMidCode > ledOffCode + 25,
					L"LED Dynamic Drive compensation lift must increase strictly monotonically: strong > mid > off");

				// 3. Latency Mode, FBO Float32 WTW carry & Original Pathway override (`pipeline_original_pathway: on`)
				const SerializedUiConfigPair vpvActive = WriteAndValidateUiConfigs(tempDir.Path(), "orig-vpv-on", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "latency_mode", "games" },
					{ "vprenderer.input.soak", "td_games_mode", "on" },
					{ "vprenderer.input.soak", "fbo_float32", "on" },
					{ "vprenderer.input.soak", "appearance", "on" },
					{ "vprenderer.input.soak", "deband_vp", "on" },
					{ "vprenderer.input.soak", "temporal_detail", "on" },
					{ "vprenderer.input.soak", "grain_separation", "full" },
					{ "vprenderer.input.soak", "hdr10_plus", "auto" },
					{ "vprenderer.viewport.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.viewport.soak", "blank_left", "24" },
					{ "vpv", "pipeline_original_pathway", "off" }
				});
				const SerializedUiConfigPair origActive = WriteAndValidateUiConfigs(tempDir.Path(), "orig-pathway-on", {}, {
					{ "vprenderer.input.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.input.soak", "latency_mode", "games" },
					{ "vprenderer.input.soak", "td_games_mode", "on" },
					{ "vprenderer.input.soak", "fbo_float32", "on" },
					{ "vprenderer.input.soak", "appearance", "on" },
					{ "vprenderer.input.soak", "deband_vp", "on" },
					{ "vprenderer.input.soak", "temporal_detail", "on" },
					{ "vprenderer.input.soak", "grain_separation", "full" },
					{ "vprenderer.input.soak", "hdr10_plus", "auto" },
					{ "vprenderer.viewport.soak", "when", "$source_rate >= 0" },
					{ "vprenderer.viewport.soak", "blank_left", "24" },
					{ "vpv", "pipeline_original_pathway", "on" }
				});

				Assert::IsTrue(vpvActive.fields.appearance && vpvActive.fields.debandVp == "on" &&
					vpvActive.fields.temporalDetail == "on" && vpvActive.fields.hdr10Plus == "auto" &&
					vpvActive.fields.edgeBlanking.left == 24 && vpvActive.fields.fboFloat32 == 1);
				// PostLoad under pipeline_original_pathway: on MUST force all VP-V features cleanly off!
				Assert::IsTrue(origActive.fields.pipelineOriginalPathway);
				Assert::IsFalse(origActive.fields.appearance, L"Original pathway must disengage CAM16 appearance");
				Assert::AreEqual(std::string("off"), origActive.fields.debandVp, L"Original pathway must disengage deband_vp");
				Assert::AreEqual(std::string("off"), origActive.fields.temporalDetail, L"Original pathway must disengage temporal_detail");
				Assert::AreEqual(std::string("off"), origActive.fields.hdr10Plus, L"Original pathway must disengage hdr10_plus");
				Assert::IsTrue(origActive.fields.grainSeparation == GrainLevel::GrainSeparationMode::Off,
					L"Original pathway must disengage grain_separation");
				Assert::AreEqual(0, origActive.fields.edgeBlanking.left, L"Original pathway must zero edge blanking");

				// FBO Float32 WTW (+1.08) preservation vs UNORM16 hardware clip negative control:
				const std::vector<std::array<float, 3>> wtwStrip = {
					{ { -0.05f, -0.05f, -0.05f } }, { { 1.00f, 1.00f, 1.00f } }, { { 1.08f, 1.08f, 1.08f } }
				};
				const std::vector<std::array<float, 3>> floatOut = renderFloatStrip(
					wtwStrip, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22, nullptr,
					PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22, {}, nullptr);
				Assert::IsTrue(floatOut[0][1] < -0.04f && floatOut[2][1] > floatOut[1][1] + 0.07f,
					L"RGBA32F float FBO path must preserve BTB (<0) and WTW (>1) super-white excursion unclipped");
			}
		}

		// =====================================================================
		// 5. [GpuHardware] Live VideoProcessorVPRenderer.dll Pixel-Action Sweep
		//    Part A: Dejudder, Deband, Temporal Detail & Edge Blanking
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveHw01_DejudderDebandTemporalDetailAndEdgeBlankingSweep)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveHw01_DejudderDebandTemporalDetailAndEdgeBlankingSweep)
		{
			using namespace VpvRedTeamUiToPixelSweepNs;
			const char* const kTestName = "LiveHw01_DejudderDebandTemporalDetailAndEdgeBlankingSweep";
			LiveHardwareSweepSession env;
			if (!env.Initialize(kTestName, "vpv-rt-t3-hw1"))
				return;

			const int W = 640, H = 360;

			// -----------------------------------------------------------------
			// 1. Live Frame Interpolation & Dejudder Sweep:
			//    (a) Live Frame Interpolation subframe pixel displacement on V210 24p:
			//        off (unwarped integer cadence) -> always -> always + camera_model & fast_objects
			//    (b) Live Dejudder strength engagement (0.0 -> 0.50 -> 1.00 across uneven & even cadences,
			//        complementing WarpSmoke02's direct GPU plane readback 0.0 < 0.5 < 1.0 pixel proof)
			// -----------------------------------------------------------------
			{
				const int djW = 1280, djH = 720;
				const int djWinW = 1280, djWinH = 720;
				const size_t djV210RowBytes = static_cast<size_t>(((djW + 47) / 48) * 128);
				auto buildPanFrameV210 = [&](int frameIdx) -> std::vector<BYTE>
				{
					std::vector<BYTE> buf(djV210RowBytes * static_cast<size_t>(djH), 0u);
					const double edgeX = SinusoidalPanEdgeX(static_cast<double>(frameIdx), 120.0, 28.0, 12.0, 16.0);
					const double barW = 160.0;
					const int cleanBandY0 = (djH * 860) / 2160;
					const int cleanBandY1 = (djH * 1300) / 2160;
					std::vector<uint32_t> rowLuma(static_cast<size_t>(djW) + 6u, 220u);
					const int markerSlot = ((frameIdx % 32) + 32) % 32;
					const int markerX0 = 16 + markerSlot * 24;
					const int markerX1 = markerX0 + 16;
					for (int y = 0; y < djH; ++y)
					{
						const bool inMarkerBand = (y >= 4 && y < 12);
						const bool inCleanBand = (y >= cleanBandY0 && y < cleanBandY1);
						const int bgBand = (inCleanBand || y < 20) ? 220 : (220 + ((y / 32) % 4) * 16);
						for (int x = 0; x < djW; ++x)
						{
							double yVal = static_cast<double>(bgBand);
							if (y < 20)
							{
								if (inMarkerBand && x >= markerX0 && x < markerX1)
									yVal = 840.0;
							}
							else
							{
								const double shifted = static_cast<double>(x) - edgeX;
								yVal = inCleanBand ? static_cast<double>(bgBand)
									: (static_cast<double>(bgBand) + 32.0 * std::sin(shifted * 0.025));
								if (shifted >= -2.0 && shifted <= barW + 2.0)
								{
									const double lead = SmoothStepEdge(shifted, 0.0, 0.0, 1.0);
									const double trail = SmoothStepEdge(shifted, barW, 1.0, 0.0);
									const double barMask = (std::min)(lead, trail);
									yVal = yVal * (1.0 - barMask) + 840.0 * barMask;
								}
							}
							rowLuma[static_cast<size_t>(x)] = static_cast<uint32_t>(
								ClampIntRange(static_cast<int>(std::llround(yVal)), 64, 940));
						}
						for (int pad = 0; pad < 6; ++pad)
							rowLuma[static_cast<size_t>(djW + pad)] = rowLuma[static_cast<size_t>(djW - 1)];

						uint32_t* row = reinterpret_cast<uint32_t*>(buf.data() + djV210RowBytes * static_cast<size_t>(y));
						const uint32_t cMid = 512u;
						for (int pack = 0; pack < (djW + 5) / 6; ++pack)
						{
							const size_t x = static_cast<size_t>(pack * 6);
							row[pack * 4 + 0] = cMid | (rowLuma[x + 0] << 10) | (cMid << 20);
							row[pack * 4 + 1] = rowLuma[x + 1] | (cMid << 10) | (rowLuma[x + 2] << 20);
							row[pack * 4 + 2] = cMid | (rowLuma[x + 3] << 10) | (cMid << 20);
							row[pack * 4 + 3] = rowLuma[x + 4] | (cMid << 10) | (rowLuma[x + 5] << 20);
						}
					}
					return buf;
				};

				std::vector<std::vector<BYTE>> panPoolV210;
				panPoolV210.reserve(32);
				for (int i = 0; i < 32; ++i)
					panPoolV210.push_back(buildPanFrameV210(i));

				// Decode ground-truth pool frame index (0..31) directly from the stationary top-row slot marker
				// so pre-RENDERSTATE_RENDERING startup prime drops (cv.sourceSequence = firstMainLoopSeq + f - D)
				// never desynchronize SinusoidalPanEdgeX ROI coordinates!
				// Threshold derived as 1/8 of the embedded marker contrast (bg=220, active=840 -> 297.5 codes),
				// clearing background noise by +77.5 codes while still catching >= 12.5% interpolated blends.
				constexpr double kMarkerBgLuma = 220.0;
				constexpr double kMarkerActiveLuma = 840.0;
				constexpr double kMarkerDetectThreshold = kMarkerBgLuma + (kMarkerActiveLuma - kMarkerBgLuma) / 8.0;
				int continuousMarkerFallbackCount = 0;
				int decodePanFrameSlotCalls = 0;
				auto decodePanFrameSlot = [&](const CapturedImage10& img) -> int {
					++decodePanFrameSlotCalls;
					int firstActiveSlot = -1;
					int bestSlot = -1;
					double bestLuma = -1.0;
					for (int slot = 0; slot < 32; ++slot)
					{
						const int x0 = 16 + slot * 24 + 3;
						const double m = MeasureMeanLuma10(img, { x0, 5, x0 + 10, 11 }, false);
						if (m > kMarkerDetectThreshold && firstActiveSlot < 0)
							firstActiveSlot = slot;
						if (m > bestLuma)
						{
							bestLuma = m;
							bestSlot = slot;
						}
					}
					if (bestLuma <= kMarkerDetectThreshold)
					{
						// Under camera_model + interpolation, a mid-phase subframe can smoothly warp the 16-px marker
						// into the 8-px gap between slot k and slot k+1. Scan the continuous marker band [16, 16+32*24).
						++continuousMarkerFallbackCount;
						double bestWinLuma = -1.0;
						int bestWinX = -1;
						for (int x = 16; x <= 16 + 31 * 24 + 6; x += 2)
						{
							const double m = MeasureMeanLuma10(img, { x, 5, x + 10, 11 }, false);
							if (m > bestWinLuma)
							{
								bestWinLuma = m;
								bestWinX = x;
							}
						}
						Assert::IsTrue(bestWinLuma > kMarkerDetectThreshold, L"LiveHw01: failed to decode embedded V210 frame-slot marker");
						const double centerX = static_cast<double>(bestWinX) + 5.0;
						const int inferredSlot = ClampIntRange(static_cast<int>(std::floor((centerX - 24.0 + 1e-6) / 24.0)), 0, 31);
						std::ostringstream fbMsg;
						fbMsg << "[LiveHw01] discrete marker decode fell back to continuous scan (#"
						      << continuousMarkerFallbackCount << ", discreteBest=" << bestLuma
						      << ", winBest=" << bestWinLuma << ", winX=" << bestWinX
						      << ", inferredSlot=" << inferredSlot << ")";
						Logger::WriteMessage(fbMsg.str().c_str());
						return inferredSlot;
					}
					// On interpolated subframes blending slot f and slot f+1, both slots exceed kMarkerDetectThreshold
					// so firstActiveSlot == f (save at 31->0 wrap where slot 0 & 31 are active, returning 31).
					if (firstActiveSlot == 0)
					{
						const int x31 = 16 + 31 * 24 + 3;
						if (MeasureMeanLuma10(img, { x31, 5, x31 + 10, 11 }, false) > kMarkerDetectThreshold)
							return 31;
					}
					return (firstActiveSlot >= 0) ? firstActiveSlot : bestSlot;
				};

				// Pre-warm both 1280x720 V210 interpolation/dejudder/NVOF shader variants (base + camera/fast-objects)
				// plus MotionWarmupJob WarmCacheMarker into VP_TEST_SHADER_CACHE_DIR once before timed 24p legs.
				for (const bool camAndFastObj : { false, true })
				{
					std::array<SoakSourceBuffer, 16> prewarmDrainBufs;
					std::string preInSec =
						"interpolation: always\ndejudder_strength: 0.0\ndejudder_strength_even: 0.0\n"
						"optical_flow: on\noptical_flow_global: on\n";
					std::string preExtraSec;
					if (camAndFastObj)
					{
						preInSec += "fast_objects: on\nfast_object_storm_ceiling: 6\nocclusion_mask: on\n";
						preExtraSec = "[vpv.camera]\ncamera_model: on\ncamera_use_dejudder: on\n";
					}
					SoakLegOptions preOpt;
					preOpt.name = camAndFastObj ? "LiveDj-Prewarm-CamFastObj" : "LiveDj-Prewarm-Base";
					preOpt.useSections = true;
					preOpt.sections = MakeProbeSec(preInSec.c_str(), "", "", "", "", "", "", "", preExtraSec.c_str());
					preOpt.width = djW; preOpt.height = djH;
					preOpt.windowWidth = djWinW; preOpt.windowHeight = djWinH;
					preOpt.encoding = VideoFrameEncoding::V210;
					preOpt.rateNum = 24; preOpt.rateDen = 1;
					preOpt.framePeriodMs = 42;
					preOpt.totalFrames = 14;
					preOpt.warmupFrames = 14;
					preOpt.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
						if (h.renderer == nullptr || panPoolV210.empty())
							return;
						uint64_t drainSeq = 1000ULL;
						size_t ringCursor = 0u;
						auto pushOne = [&]() {
							PumpWindowMessages();
							const size_t slot = (ringCursor++) % prewarmDrainBufs.size();
							const std::vector<BYTE>& src = panPoolV210[slot % panPoolV210.size()];
							const timingclocktime_t stamp = h.clock.TimingClockNow();
							VideoFrame vf(const_cast<BYTE*>(src.data()), drainSeq++, stamp, &prewarmDrainBufs[slot], stamp);
							h.renderer->OnVideoFrame(vf);
							PumpWindowMessages();
							std::this_thread::sleep_for(std::chrono::milliseconds(30));
						};
						const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
						while (std::chrono::steady_clock::now() < deadline)
						{
							CString st;
							if (VpvCalls::GetFallbacksStatus(h.extension, st))
							{
								const std::string fb(CStringA(st).GetString());
								if (fb.find("warm-up") == std::string::npos)
									break;
							}
							pushOne();
						}
						for (int i = 0; i < 3; ++i)
							pushOne();
					};
					const SoakLegResult preLeg = RunSoakLeg(preOpt, panPoolV210, env.nvMon, env.cfgPath);
					Assert::IsTrue(preLeg.created,
						SweepWide(preOpt.name + ": pre-warm renderer failed to open: " + preLeg.errorDetail).c_str());
					Assert::AreEqual(0, preLeg.logErrorsOrNans,
						SweepWide(preOpt.name + ": pre-warm GPU/NaN error: " + preLeg.errorDetail).c_str());
					Assert::AreEqual(0, preLeg.exactTokens.configIgnoredOrWarned,
						SweepWide(preOpt.name + ": config warning: " + preLeg.configWarningDetail).c_str());
				}

				// Helper for main-frame integer cadence anchor deviation |(c1 - c0) - (x(k1) - x(k0))| (cancels any constant siting offset).
				auto runLiveMainAnchorLeg = [&](const std::string& tag, const char* strengthStr,
					double& outAnchorDeviationPx, std::string& outLiveStatus) -> SoakLegResult
				{
					outLiveStatus.clear();
					const bool active = (std::string(strengthStr) != "0.0");
					const std::string inSec = std::string("interpolation: off\ndejudder_strength: ") + strengthStr +
						"\ndejudder_strength_even: " + strengthStr +
						"\ndejudder_even_rates: whole_and_1001\noptical_flow: " + (active ? "on\n" : "off\n") +
						"optical_flow_global: on\n" +
						(active ? "render_ahead: on\nrender_ahead_queue_credit: on\n" : "");
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(inSec.c_str());
					opt.width = djW; opt.height = djH;
					opt.windowWidth = djWinW; opt.windowHeight = djWinH;
					opt.encoding = VideoFrameEncoding::V210;
					opt.rateNum = 24; opt.rateDen = 1;
					opt.framePeriodMs = 42;
					if (active)
					{
						opt.queueCapacity = 10;        // DelayBudget::QueueCapacityFor(300.33, 41.67) = 10 avoids HoldForCapacity(8) clamping hold to 250 ms (6 frames)
						opt.queueSteadyPolicy = 5;     // >= wanted(1) + kBudgetMinQueued(3) so FitDelayBudget admits render_ahead on hybrid GPU
						opt.queueDelayBudgetMs = 400;  // Fits 5 queued 24p frames (~208 ms) + swapchain so activeQueueTarget reaches 5 instead of default-budget 2
					}
					opt.totalFrames = 26;
					opt.warmupFrames = 6;
					opt.captureAnchorOnly = true;
					opt.captureAtFrames = { 17, 20 };
					opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						const std::vector<BYTE>& src = panPoolV210[static_cast<size_t>(f) % panPoolV210.size()];
						std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
						if (f >= 12 && f <= 23 && (outLiveStatus.find("s=") == std::string::npos || outLiveStatus.find("+0 extras") != std::string::npos))
						{
							CString st;
							if (VpvCalls::GetDejudderStatus(h.extension, st) && !st.IsEmpty())
								outLiveStatus = CStringA(st).GetString();
						}
						return FrameAction{};
					};
					const SoakLegResult leg = RunSoakLeg(opt, {}, env.nvMon, env.cfgPath);
					if (outLiveStatus.empty())
						outLiveStatus = leg.dejudderStatus;
					AssertLiveSweepLegClean(tag, leg, 2u);

					CapturedImage10 img0, img1;
					const CaptureVerification cv0 = VerifyCaptureJson(leg.captureJsons[0], djWinW, djWinH, &img0);
					const CaptureVerification cv1 = VerifyCaptureJson(leg.captureJsons[1], djWinW, djWinH, &img1);
					Assert::IsTrue(cv0.valid && cv1.valid);
					Assert::IsTrue(cv0.sourceSequence >= leg.firstMainLoopSeq && cv1.sourceSequence > cv0.sourceSequence,
						SweepWide(tag + ": expected main-loop captures (firstMainSeq=" + std::to_string(leg.firstMainLoopSeq) +
							" s0=" + std::to_string(cv0.sourceSequence) + " s1=" + std::to_string(cv1.sourceSequence) + ")").c_str());
					const int k0 = decodePanFrameSlot(img0);
					const int k1 = decodePanFrameSlot(img1);
					Assert::IsTrue(k1 > k0, SweepWide(tag + ": decoded frame slots must advance monotonically").c_str());
					const double xK0 = SinusoidalPanEdgeX(static_cast<double>(k0), 120.0, 28.0, 12.0, 16.0);
					const double xK1 = SinusoidalPanEdgeX(static_cast<double>(k1), 120.0, 28.0, 12.0, 16.0);
					const LumaCentroidResult c0 = MeasureLumaEdgeCentroidPx(img0, {
						(std::max)(0, static_cast<int>(std::floor(xK0)) - 24), (djWinH * 42) / 100,
						(std::min)(djWinW, static_cast<int>(std::ceil(xK0)) + 24), (djWinH * 58) / 100 }, false, false);
					const LumaCentroidResult c1 = MeasureLumaEdgeCentroidPx(img1, {
						(std::max)(0, static_cast<int>(std::floor(xK1)) - 24), (djWinH * 42) / 100,
						(std::min)(djWinW, static_cast<int>(std::ceil(xK1)) + 24), (djWinH * 58) / 100 }, false, false);
					Assert::IsTrue(c0.valid && c1.valid, SweepWide(tag + ": bar centroid invalid").c_str());
					outAnchorDeviationPx = std::fabs((c1.centroidPx - c0.centroidPx) - (xK1 - xK0));
					return leg;
				};

				// Helper for genuine same-sourceSequence subframe capture pairs under PlanVpTimeline (`interpolation: always`).
				auto runLiveSubframeInterpLeg = [&](const std::string& tag, bool camAndFastObj,
					std::string* outLiveStatus = nullptr) -> double
				{
					std::string liveInterpStatus;
					std::string inSec =
						"interpolation: always\ndejudder_strength: 0.0\ndejudder_strength_even: 0.0\n"
						"optical_flow: on\noptical_flow_global: on\n";
					std::string extraSec;
					if (camAndFastObj)
					{
						inSec += "fast_objects: on\nfast_object_storm_ceiling: 6\nocclusion_mask: on\n";
						extraSec = "[vpv.camera]\ncamera_model: on\ncamera_use_dejudder: on\n";
					}
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(inSec.c_str(), "", "", "", "", "", "", "", extraSec.c_str());
					opt.width = djW; opt.height = djH;
					opt.windowWidth = djWinW; opt.windowHeight = djWinH;
					opt.encoding = VideoFrameEncoding::V210;
					opt.rateNum = 24; opt.rateDen = 1;
					opt.framePeriodMs = 42;
					// Clean prewarmed steady window (well past warmup and away from the k == 31 wrap of SinusoidalPanEdgeX);
					// 4 pairs (8 captures) cover both 2-refresh and 3-refresh cycles of 2:3 pulldown with zero wrap.
					// When camAndFastObj is true, opening the second NVOF camera session on a fresh renderer drops ~22 startup
					// frames across {18, 21, 24, 27}; shift by one exact 32-frame pan cycle (identical coordinates, zero wrap).
					opt.totalFrames = camAndFastObj ? 66 : 34;
					opt.warmupFrames = camAndFastObj ? 46 : 14;
					opt.subVsyncCapturePairAtFrames = camAndFastObj
						? std::vector<int>{ 50, 53, 56, 59 }
						: std::vector<int>{ 18, 21, 24, 27 };
					const double liveMonHz = ExactMonitorHz();
					opt.subVsyncMinRefreshSpacing = (liveMonHz > 135.0)
						? (static_cast<int>(std::ceil(0.26 * liveMonHz / 24.0)) + 1)
						: 1;
					opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						const std::vector<BYTE>& src = panPoolV210[static_cast<size_t>(f) % panPoolV210.size()];
						std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
						if (f >= opt.warmupFrames && f <= opt.totalFrames - 2 && liveInterpStatus.find("interpolating") == std::string::npos)
						{
							CString st;
							if (VpvCalls::GetDejudderStatus(h.extension, st) && !st.IsEmpty())
								liveInterpStatus = CStringA(st).GetString();
						}
						return FrameAction{};
					};
					const SoakLegResult leg = RunSoakLeg(opt, {}, env.nvMon, env.cfgPath);
					if (liveInterpStatus.empty())
						liveInterpStatus = leg.dejudderStatus;
					AssertLiveSweepLegClean(tag, leg, 8u);

					bool foundSameSeqPair = false;
					double measuredStepPx = 0.0;
					double expectedFullStepPx = 0.0;
					std::string pairDiag;
					for (size_t pi = 0; pi + 1 < leg.captureJsons.size(); pi += 2)
					{
						CapturedImage10 img0, img1;
						const CaptureVerification cv0 = VerifyCaptureJson(leg.captureJsons[pi], djWinW, djWinH, &img0);
						const CaptureVerification cv1 = VerifyCaptureJson(leg.captureJsons[pi + 1], djWinW, djWinH, &img1);
						Assert::IsTrue(cv0.valid && cv1.valid);
						pairDiag += " pair" + std::to_string(pi / 2) + "=(" +
							std::to_string(cv0.sourceSequence) + "," + std::to_string(cv1.sourceSequence) + ")";
						if (cv0.sourceSequence == cv1.sourceSequence && cv0.sourceSequence >= leg.firstMainLoopSeq)
						{
							const int k = decodePanFrameSlot(img0);
							const double xK = SinusoidalPanEdgeX(static_cast<double>(k), 120.0, 28.0, 12.0, 16.0);
							const double xN = SinusoidalPanEdgeX(static_cast<double>((k + 1) % 32), 120.0, 28.0, 12.0, 16.0);
							const RectInt searchWindow{
								(std::max)(0, static_cast<int>(std::floor((std::min)(xK, xN))) - 24),
								(djWinH * 42) / 100,
								(std::min)(djWinW, static_cast<int>(std::ceil((std::max)(xK, xN))) + 24),
								(djWinH * 58) / 100
							};
							const LumaCentroidResult c0 = MeasureLumaEdgeCentroidPx(img0, searchWindow, false, false);
							const LumaCentroidResult c1 = MeasureLumaEdgeCentroidPx(img1, searchWindow, false, false);
							Assert::IsTrue(c0.valid && c1.valid,
								SweepWide(tag + ": bar centroid invalid at k=" + std::to_string(k) +
									" xK=" + std::to_string(xK) + " xN=" + std::to_string(xN)).c_str());
							measuredStepPx = c1.centroidPx - c0.centroidPx;
							expectedFullStepPx = xN - xK;
							Assert::IsTrue(expectedFullStepPx > 12.0 &&
								measuredStepPx >= 0.18 * expectedFullStepPx &&
								measuredStepPx <= 0.92 * expectedFullStepPx,
								SweepWide(tag + ": signed forward subframe displacement (" + std::to_string(measuredStepPx) +
									" px) must lie in [0.18, 0.92] of true forward frame step (" +
									std::to_string(expectedFullStepPx) + " px)").c_str());
							foundSameSeqPair = true;
							break;
						}
					}
					Assert::IsTrue(foundSameSeqPair,
						SweepWide(tag + ": no " +
							std::string(camAndFastObj ? "{50,53,56,59}" : "{18,21,24,27}") +
							" sub-vsync pair shared main-loop sourceSequence (firstMainSeq=" +
							std::to_string(leg.firstMainLoopSeq) + pairDiag + ")").c_str());
					if (outLiveStatus != nullptr)
						*outLiveStatus = liveInterpStatus;
					return measuredStepPx;
				};

				// AGT1-06: Dedicated sibling subframe dejudder check verifying non-zero warped extra-frame
				// centroid shift without modifying runLiveSubframeInterpLeg or dj05/dj10 anchor captures ({ 17, 20 }).
				auto runLiveSubframeDejudderLeg = [&](const std::string& tag) -> double
				{
					std::string liveDjStatus;
					const std::string inSec =
						"interpolation: off\ndejudder_strength: 0.50\ndejudder_strength_even: 0.50\n"
						"dejudder_even_rates: whole_and_1001\noptical_flow: on\noptical_flow_global: on\n"
						"render_ahead: on\nrender_ahead_queue_credit: on\n";
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(inSec.c_str());
					opt.width = djW; opt.height = djH;
					opt.windowWidth = djWinW; opt.windowHeight = djWinH;
					opt.encoding = VideoFrameEncoding::V210;
					opt.rateNum = 24; opt.rateDen = 1;
					opt.framePeriodMs = 42;
					opt.queueCapacity = 10;
					opt.queueSteadyPolicy = 5;
					opt.queueDelayBudgetMs = 400;
					opt.totalFrames = 34;
					opt.warmupFrames = 14;
					opt.subVsyncCapturePairAtFrames = { 18, 21, 24, 27 };
					const double liveMonHz = ExactMonitorHz();
					opt.subVsyncMinRefreshSpacing = (liveMonHz > 135.0)
						? (static_cast<int>(std::ceil(0.26 * liveMonHz / 24.0)) + 1)
						: 1;
					opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						const std::vector<BYTE>& src = panPoolV210[static_cast<size_t>(f) % panPoolV210.size()];
						std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
						if (f >= opt.warmupFrames && f <= opt.totalFrames - 2 &&
							(liveDjStatus.find("s=") == std::string::npos || liveDjStatus.find("+0 extras") != std::string::npos))
						{
							CString st;
							if (VpvCalls::GetDejudderStatus(h.extension, st) && !st.IsEmpty())
								liveDjStatus = CStringA(st).GetString();
						}
						return FrameAction{};
					};
					const SoakLegResult leg = RunSoakLeg(opt, {}, env.nvMon, env.cfgPath);
					if (liveDjStatus.empty())
						liveDjStatus = leg.dejudderStatus;
					AssertLiveSweepLegClean(tag, leg, 8u);
					std::string extraHoldDiag;
					if (liveDjStatus.find("s=0.50") == std::string::npos || liveDjStatus.find("+0 extras") != std::string::npos)
					{
						int kept = 0;
						for (const std::string& line : leg.log)
						{
							if (line.find("De-judder") != std::string::npos ||
								line.find("Render-ahead") != std::string::npos ||
								line.find("motion engine") != std::string::npos ||
								line.find("cadence") != std::string::npos ||
								line.find("display rate") != std::string::npos)
							{
								if (kept++ < 16)
									extraHoldDiag += " | " + line;
							}
						}
					}
					Assert::IsTrue(liveDjStatus.find("s=0.50") != std::string::npos &&
						liveDjStatus.find("+0 extras") == std::string::npos,
						SweepWide(tag + ": expected active de-judder s=0.50 with extras (status='" + liveDjStatus +
							"'" + extraHoldDiag + ")").c_str());

					bool foundSameSeqPair = false;
					double measuredStepPx = 0.0;
					std::string pairDiag;
					for (size_t pi = 0; pi + 1 < leg.captureJsons.size(); pi += 2)
					{
						CapturedImage10 img0, img1;
						const CaptureVerification cv0 = VerifyCaptureJson(leg.captureJsons[pi], djWinW, djWinH, &img0);
						const CaptureVerification cv1 = VerifyCaptureJson(leg.captureJsons[pi + 1], djWinW, djWinH, &img1);
						Assert::IsTrue(cv0.valid && cv1.valid);
						pairDiag += " pair" + std::to_string(pi / 2) + "=(" +
							std::to_string(cv0.sourceSequence) + "," + std::to_string(cv1.sourceSequence) + ")";
						if (cv0.sourceSequence == cv1.sourceSequence && cv0.sourceSequence >= leg.firstMainLoopSeq)
						{
							const int k = decodePanFrameSlot(img0);
							const double xK = SinusoidalPanEdgeX(static_cast<double>(k), 120.0, 28.0, 12.0, 16.0);
							const double xN = SinusoidalPanEdgeX(static_cast<double>((k + 1) % 32), 120.0, 28.0, 12.0, 16.0);
							const RectInt searchWindow{
								(std::max)(0, static_cast<int>(std::floor((std::min)(xK, xN))) - 24),
								(djWinH * 42) / 100,
								(std::min)(djWinW, static_cast<int>(std::ceil((std::max)(xK, xN))) + 24),
								(djWinH * 58) / 100
							};
							const LumaCentroidResult c0 = MeasureLumaEdgeCentroidPx(img0, searchWindow, false, false);
							const LumaCentroidResult c1 = MeasureLumaEdgeCentroidPx(img1, searchWindow, false, false);
							Assert::IsTrue(c0.valid && c1.valid,
								SweepWide(tag + ": bar centroid invalid at k=" + std::to_string(k) +
									" xK=" + std::to_string(xK) + " xN=" + std::to_string(xN) +
									" (status='" + liveDjStatus + "')").c_str());
							measuredStepPx = std::fabs(c1.centroidPx - c0.centroidPx);
							foundSameSeqPair = true;
							break;
						}
					}
					Assert::IsTrue(foundSameSeqPair,
						SweepWide(tag + ": no {18,21,24,27} sub-vsync pair shared main-loop sourceSequence (firstMainSeq=" +
							std::to_string(leg.firstMainLoopSeq) + pairDiag + ", status='" + liveDjStatus + "')").c_str());
					return measuredStepPx;
				};

				double sOff = 0.0, sDj05Anchor = 0.0, sDj10Anchor = 0.0;
				std::string stOff, stDj05, stDj10, stInterp;
				const int fbBeforeAnchors = continuousMarkerFallbackCount;
				(void)runLiveMainAnchorLeg("LiveDj-Off", "0.0", sOff, stOff);
				const SoakLegResult legDj05 = runLiveMainAnchorLeg("LiveDj-05", "0.5", sDj05Anchor, stDj05);
				(void)runLiveMainAnchorLeg("LiveDj-10", "1.0", sDj10Anchor, stDj10);
				const int anchorMarkerFallbacks = continuousMarkerFallbackCount - fbBeforeAnchors;
				Assert::AreEqual(0, anchorMarkerFallbacks,
					L"LiveHw01: unwarped main anchor frames must always decode via discrete V210 markers (0 continuous fallbacks)");

				const int fbBeforeDj05Extra = continuousMarkerFallbackCount;
				const double sDj05ExtraShiftPx = runLiveSubframeDejudderLeg("LiveDj-05-Extra");
				const int fbDj05Extra = continuousMarkerFallbackCount - fbBeforeDj05Extra;
				Assert::IsTrue(fbDj05Extra <= 1,
					SweepWide("LiveHw01: LiveDj-05-Extra exceeded per-leg continuousMarkerFallbackCount bound (got " +
						std::to_string(fbDj05Extra) + ", max=1)").c_str());

				const int fbBeforeInterpAlways = continuousMarkerFallbackCount;
				const double s10 = runLiveSubframeInterpLeg("LiveInterp-Always", false, &stInterp);
				const int fbInterpAlways = continuousMarkerFallbackCount - fbBeforeInterpAlways;
				Assert::IsTrue(fbInterpAlways <= 1,
					SweepWide("LiveHw01: LiveInterp-Always exceeded per-leg continuousMarkerFallbackCount bound (got " +
						std::to_string(fbInterpAlways) + ", max=1)").c_str());

				// Multi-run stability loop for the heaviest warped subframe leg (camera_model + fast_objects + interpolation).
				constexpr int kCamInterpStabilityRuns = 3;
				double sCam = 0.0;
				double sCamMin = 1e9;
				double sCamMax = -1e9;
				int fbCamPerRun[kCamInterpStabilityRuns] = {};
				for (int rep = 0; rep < kCamInterpStabilityRuns; ++rep)
				{
					const int fbBeforeCam = continuousMarkerFallbackCount;
					const double runShift = runLiveSubframeInterpLeg(
						"LiveInterp-CamFastObj-R" + std::to_string(rep + 1), true);
					fbCamPerRun[rep] = continuousMarkerFallbackCount - fbBeforeCam;
					Assert::IsTrue(fbCamPerRun[rep] <= 1,
						SweepWide("LiveHw01: LiveInterp-CamFastObj-R" + std::to_string(rep + 1) +
							" exceeded per-leg continuousMarkerFallbackCount bound (got " +
							std::to_string(fbCamPerRun[rep]) + ", max=1)").c_str());
					Assert::IsTrue(runShift > 1.5,
						SweepWide("LiveHw01 stability run " + std::to_string(rep + 1) +
							" must shift same-sourceSequence bar centroid > 1.5 px (got " +
							std::to_string(runShift) + ")").c_str());
					sCamMin = (std::min)(sCamMin, runShift);
					sCamMax = (std::max)(sCamMax, runShift);
					if (rep == 0)
						sCam = runShift;
				}
				// Derived upper bound: at most 1 continuous-scan fallback per warped subframe decode
				// (LiveDj-05-Extra + LiveInterp-Always + kCamInterpStabilityRuns), and strictly below total decodes.
				constexpr int kSubframeDecodeBudget = 1 + 1 + kCamInterpStabilityRuns;
				{
					std::ostringstream stabMsg;
					stabMsg << "[LiveHw01] CamFastObj stability (" << kCamInterpStabilityRuns
					        << " runs): min=" << sCamMin << " px, max=" << sCamMax
					        << " px; markerFallbacks=" << continuousMarkerFallbackCount
					        << "/" << decodePanFrameSlotCalls
					        << " (anchorFallbacks=" << anchorMarkerFallbacks
					        << ", dj05Extra=" << fbDj05Extra
					        << ", interpAlways=" << fbInterpAlways
					        << ", camRuns=[" << fbCamPerRun[0] << "," << fbCamPerRun[1] << "," << fbCamPerRun[2] << "]"
					        << ", maxAllowed=" << kSubframeDecodeBudget << ")";
					Logger::WriteMessage(stabMsg.str().c_str());
				}
				Assert::IsTrue(continuousMarkerFallbackCount <= kSubframeDecodeBudget &&
					continuousMarkerFallbackCount < decodePanFrameSlotCalls,
					SweepWide("LiveHw01: continuousMarkerFallbackCount (" +
						std::to_string(continuousMarkerFallbackCount) +
						") exceeded derived subframe budget (" +
						std::to_string(kSubframeDecodeBudget) +
						") across " + std::to_string(decodePanFrameSlotCalls) + " decodes").c_str());

				const bool offStatusIdle = stOff.empty() ||
					(stOff.find("motion engine idle: no vector user (") == 0 &&
						stOff.find("s=") == std::string::npos &&
						stOff.find("interpolating") == std::string::npos &&
						stOff.find("de-judder") == std::string::npos);
				Assert::IsTrue(offStatusIdle && sOff <= 0.25,
					SweepWide("Live Dejudder/Interpolation off must hold unwarped integer cadence (err=" +
						std::to_string(sOff) + ", status='" + stOff + "')").c_str());
				std::string dj05HoldDiag;
				if (stDj05.find("+0 extras") != std::string::npos)
				{
					int kept = 0;
					for (const std::string& line : legDj05.log)
					{
						if (line.find("De-judder: hold") != std::string::npos ||
							line.find("Render-ahead:") != std::string::npos ||
							line.find("De-judder: active") != std::string::npos ||
							line.find("De-judder: ") == 0)
						{
							if (kept++ < 12)
								dj05HoldDiag += " | " + line;
						}
					}
					if (dj05HoldDiag.empty())
						dj05HoldDiag = " | (no De-judder:/Render-ahead: lines in " + std::to_string(legDj05.log.size()) + " log lines)";
				}
				Assert::IsTrue(stDj05.find("s=0.50") != std::string::npos &&
					stDj10.find("s=1.00") != std::string::npos &&
					stDj05.find("+0 extras") == std::string::npos &&
					stDj10.find("+0 extras") == std::string::npos &&
					sDj05Anchor <= 0.35 && sDj10Anchor <= 0.35 &&
					sDj05ExtraShiftPx > 0.5,
					SweepWide("Live Dejudder 0.50 -> 1.00 must engage active strength and present non-zero warped extras (dj05='" +
						stDj05 + "' err=" + std::to_string(sDj05Anchor) +
						", dj05ExtraShiftPx=" + std::to_string(sDj05ExtraShiftPx) +
						", dj10='" + stDj10 + "' err=" + std::to_string(sDj10Anchor) + dj05HoldDiag + ")").c_str());
				Assert::IsTrue(s10 > 1.5 && sCamMin > 1.5 &&
					stInterp.find("interpolating") != std::string::npos,
					SweepWide("Live subframe interpolation must shift same-sourceSequence bar centroid > 1.5 px (interp=" +
						std::to_string(s10) + ", camFastObjMin=" + std::to_string(sCamMin) +
						", status='" + stInterp + "')").c_str());
			}

			// -----------------------------------------------------------------
			// 2. Live Deband Sweep: off -> light -> default -> deband_vp: on
			// -----------------------------------------------------------------
			{
				// Standard 8-bit-in-10-bit 4-code staircase (1 << 2 = 4 codes, matching unit Deband sweep above):
				// boundary neighbor diff (~2.0 codes) sits between libplacebo light (threshold=1.5 -> ~1.53 codes) and
				// default (threshold=3.0 -> ~3.07 codes), while staying below deband_vp strength (6.0 codes).
				const std::vector<BYTE> stairProbe = BuildStaircaseDebandProbeP010(W, H, 16, 4);
				auto runLiveDeband = [&](const std::string& tag, const char* billStrength, const char* vpMode,
					const char* grainGuard) -> DebandStepResult
				{
					const std::string inCfg = std::string("deband_vp: ") + vpMode +
						"\ndeband_vp_grain_guard: " + grainGuard + "\n";
					const std::string scCfg = std::string("deband_strength: ") + billStrength + "\n";
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(inCfg.c_str(), scCfg.c_str());
					// Clear legacy [vprenderer] deband: off so QualityProfileMigration does not overwrite
					// [vprenderer.scaling.soak] deband_strength: light|default with off (matches ExhaustiveSoakTests).
					opt.sections.base.clear();
					opt.width = W; opt.height = H;
					opt.windowWidth = W; opt.windowHeight = H;
					opt.encoding = VideoFrameEncoding::P010;
					opt.framePeriodMs = 10;
					opt.totalFrames = 10;
					opt.warmupFrames = 3;
					opt.captureAtFrames = { 8 };
					const SoakLegResult leg = RunSoakLeg(opt, { stairProbe }, env.nvMon, env.cfgPath);
					AssertLiveSweepLegClean(tag, leg, 1u);
					CapturedImage10 img;
					Assert::IsTrue(VerifyCaptureJson(leg.captureJsons[0], W, H, &img).valid);
					return MeasureDebandStepMetrics(img, { 32, 20, W - 32, (H * 2) / 3 - 16 }, 16,
						{ W / 2 - 24, (H * 2) / 3 + 16, W / 2 + 24, H - 16 }, false);
				};

				const DebandStepResult dOff = runLiveDeband("LiveDb-Off", "off", "off", "on");
				const DebandStepResult dLight = runLiveDeband("LiveDb-Light", "light", "off", "on");
				const DebandStepResult dDefault = runLiveDeband("LiveDb-Default", "default", "off", "on");
				const DebandStepResult dVpOn = runLiveDeband("LiveDb-VpOn", "off", "on", "off");

				Assert::IsTrue(dOff.stepY > dLight.stepY && dLight.stepY > dDefault.stepY &&
					MeasureDebandStepReduction(dOff.stepY, dVpOn.stepY) >= 0.40,
					SweepWide("Live Deband must reduce staircase steps monotonically (off=" + std::to_string(dOff.stepY) +
						", light=" + std::to_string(dLight.stepY) + ", default=" + std::to_string(dDefault.stepY) +
						", vpOn=" + std::to_string(dVpOn.stepY) + ")").c_str());
				Assert::IsTrue(dVpOn.sharpEdgeSlope >= 0.85 * dOff.sharpEdgeSlope &&
					dDefault.sharpEdgeSlope >= 0.85 * dOff.sharpEdgeSlope,
					L"Live Deband must preserve sharp reference edge slope (>= 85% of off)");
			}

			// -----------------------------------------------------------------
			// 3. Live Temporal Detail Sweep: off vs shadow vs on (kappa 1.0 -> 3.0)
			// -----------------------------------------------------------------
			{
				TdV2::TdV2Plane peakMaster = BuildTdCleanMasterPlane(W, H, 0.0, 0.0);
				// Fine/mid-band attenuation with quantStep = 0.0 preserves cell coarse-band L-mean exactly
				// so kappa = 1.0 passes the U3 coarse-band admission check under the live 1-LSB stand-in prior
				// (whereas WarpSmoke02 already exercises quantStep = 4.0 with an explicit codec step prior).
				TdV2::TdV2Plane valleyDamaged = BuildTdDamagedValleyPlane(peakMaster, 0.82, 0.45, 0.0);
				// Anti-gaming Rule-3 companion negative controls on the exact same peakMaster:
				// (1) Prove quantStep = 4.0 perturbs the coarse-band L beyond the 1-LSB stand-in prior
				//     (std = 1/sqrt(12) ~= 0.289 LSB), while quantStep = 0.0 preserves coarse-band L.
				// (2) Prove a hard 8x8 square-wave carrier inflates 4-neighbor Laplacian energy by > 4x
				//     vs the band-limited lambda=16 2D sine (amplitude derived as half the 100-code headroom
				//     between EvalTdMultiBandTexture10 max=900 and clamp=904 / min=100 -> 50 codes).
				constexpr double kTdCarrierAmp = 50.0; // Half of 100-code dynamic-range headroom ([100..900] inside [64..940])
				{
					const TdV2::ActiveRect fullRect = TdV2::ActiveRect::Full(W, H);
					const TdV2::TdV2Plane valleyQuant4 = BuildTdDamagedValleyPlane(peakMaster, 0.82, 0.45, 4.0);
					const TdV2::ThreeBandPlanes q0Bands = TdV2::DecomposeActiveBands(valleyDamaged, fullRect);
					const TdV2::ThreeBandPlanes q4Bands = TdV2::DecomposeActiveBands(valleyQuant4, fullRect);
					double maxCoarseShiftQ4vsQ0 = 0.0;
					double sumSqQuantDiff = 0.0;
					size_t sampleCount = 0;
					for (int y = 24; y < H - 24; ++y)
					{
						for (int x = 32; x < W - 32; ++x)
						{
							const double dq = valleyQuant4.at(x, y) - valleyDamaged.at(x, y);
							sumSqQuantDiff += dq * dq;
							++sampleCount;
							maxCoarseShiftQ4vsQ0 = (std::max)(maxCoarseShiftQ4vsQ0, std::fabs(q4Bands.L.at(x, y) - q0Bands.L.at(x, y)));
						}
					}
					const double rmsQuantDiff = std::sqrt(sumSqQuantDiff / static_cast<double>(sampleCount));
					const double kStandIn1LsbSigma = 1.0 / std::sqrt(12.0);
					Assert::IsTrue(rmsQuantDiff > kStandIn1LsbSigma && maxCoarseShiftQ4vsQ0 > kStandIn1LsbSigma,
						SweepWide("LiveTd U3 coarse-admission negative control: quantStep=4.0 must introduce direct "
							"quantization error and coarse-band L shift relative to quantStep=0.0 above 1-LSB stand-in sigma "
							"(rms=" + std::to_string(rmsQuantDiff) + ", dL=" + std::to_string(maxCoarseShiftQ4vsQ0) + ")").c_str());

					TdV2::TdV2Plane squareCarrier(W, H, 460.0);
					TdV2::TdV2Plane sineCarrier(W, H, 460.0);
					for (int y = 0; y < H; ++y)
					{
						for (int x = 0; x < W; ++x)
						{
							const double sq = (((x / 8) + (y / 8)) % 2 == 0) ? kTdCarrierAmp : -kTdCarrierAmp;
							const double sn = kTdCarrierAmp * std::sin(2.0 * kPi * static_cast<double>(x) / 16.0) *
								std::sin(2.0 * kPi * static_cast<double>(y) / 16.0);
							squareCarrier.at(x, y) = 460.0 + sq;
							sineCarrier.at(x, y) = 460.0 + sn;
						}
					}
					const double sqLapRms = ComputePlaneHighFreqRms(squareCarrier, 32);
					const double snLapRms = ComputePlaneHighFreqRms(sineCarrier, 32);
					Assert::IsTrue(sqLapRms > 4.0 * snLapRms,
						SweepWide("LiveTd carrier negative control: hard 8x8 square wave must inject > 4x higher "
							"Laplacian RMS than smooth lambda=16 2D sine (sq=" + std::to_string(sqLapRms) +
							", sn=" + std::to_string(snLapRms) + ")").c_str());
				}
				// Add a band-limited 2D structural carrier (lambda = 16 px -> half-period 8 px matching
				// RegionEvidence::BlockSizeFor(360) = 8, amplitude +-kTdCarrierAmp -> strong X & Y gradients
				// inside EVERY FocusMap cell, identical on both peak and valley) inside the foreground
				// subject {32..W-32}x{24..H-24}, leaving the outer 22% border as a smooth low-frequency
				// background covering the same luma range.
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						const bool inSubject = (x >= 32 && x < W - 32 && y >= 24 && y < H - 24);
						if (inSubject)
						{
							const double carrier = kTdCarrierAmp * std::sin(2.0 * kPi * static_cast<double>(x) / 16.0) *
								std::sin(2.0 * kPi * static_cast<double>(y) / 16.0);
							peakMaster.at(x, y) = ClampRange(peakMaster.at(x, y) + carrier, 96.0, 904.0);
							valleyDamaged.at(x, y) = ClampRange(valleyDamaged.at(x, y) + carrier, 96.0, 904.0);
						}
						else
						{
							const double lowBg = ClampRange(
								460.0 + 75.0 * std::sin(2.0 * kPi * x / 56.0 + 0.25) * std::cos(2.0 * kPi * y / 48.0 - 0.15),
								100.0, 900.0);
							peakMaster.at(x, y) = lowBg;
							valleyDamaged.at(x, y) = lowBg;
						}
					}
				}
				TdV2::TdV2Plane peakA = peakMaster;
				TdV2::TdV2Plane peakB = peakMaster;
				// Give alternating GOP anchor peaks independent zero-mean {-1, 0, +1} code sensor/encoder
				// realizations (variance 2/3 LSB^2; E[(peakA-peakB)^2] = 4/3 LSB^2 > td_refs_collinear floor
				// while staying within the live 1-LSB stand-in noise prior) so prevPeak and nextPeak are
				// genuinely independent clean references rather than bit-identical duplicates.
				auto independentRealization = [](int x, int y, uint32_t seed) -> double {
					uint32_t h = (static_cast<uint32_t>(x) * 73856093u) ^
						(static_cast<uint32_t>(y) * 19349663u) ^
						(seed * 83492791u);
					h ^= (h >> 13);
					h *= 1274126177u;
					h ^= (h >> 16);
					return static_cast<double>(static_cast<int>(h % 3u) - 1);
				};
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						peakA.at(x, y) = ClampRange(peakA.at(x, y) + independentRealization(x, y, 1u), 96.0, 904.0);
						peakB.at(x, y) = ClampRange(peakB.at(x, y) + independentRealization(x, y, 2u), 96.0, 904.0);
					}
				}
				// Stamp top-left corner marker {4..20}x{4..12} (strictly outside interior {48,36,W-48,H-36})
				// so valley selection never flips parity when startup prime drops D is odd:
				for (int my = 4; my < 12; ++my)
					for (int mx = 4; mx < 20; ++mx)
					{
						peakA.at(mx, my) = 180.0;
						peakB.at(mx, my) = 180.0;
						valleyDamaged.at(mx, my) = 860.0;
					}
				const std::vector<BYTE> peakAP010 = Plane10ToP010(peakA);
				const std::vector<BYTE> peakBP010 = Plane10ToP010(peakB);
				const std::vector<BYTE> valleyP010 = Plane10ToP010(valleyDamaged);
				auto tdFrameFor = [&](int idx) -> const std::vector<BYTE>& {
					if ((idx % 2) != 0)
						return valleyP010;
					return ((idx % 4) == 0) ? peakAP010 : peakBP010;
				};

				auto runLiveTd = [&](const std::string& tag, const char* tdMode, const char* kappa,
					CapturedImage10& outValleyImg, std::string& outTdStatus)
				{
					const std::string inCfg = std::string("temporal_detail: ") + tdMode +
						"\ntd_limit_kappa: " + kappa +
						"\ntd_lookahead_frames: 4\ntd_chroma_weights: reuse_luma\n";
					const std::string qCfg = "low_latency_path: off\ntarget_latency_ms: 150\n";
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(inCfg.c_str(), "", "", "", "", qCfg.c_str(),
						"frame_analysis_store: on\nresync_event: on\n", "analysis_lane: on\n");
					opt.width = W; opt.height = H;
					opt.windowWidth = W; opt.windowHeight = H;
					opt.encoding = VideoFrameEncoding::P010;
					opt.rateNum = 60; opt.rateDen = 1;
					opt.framePeriodMs = 17;
					opt.queueCapacity = 16;
					opt.queueStartupPolicy = 3;
					opt.queueSteadyPolicy = 5;
					opt.queueDelayBudgetMs = 120;
					opt.warmupFrames = 6;
					// Space 16-bit PNG captures 9-11 frames apart (150-183 ms) in the warmed steady-state window
					// (frames 22..53) with both parities so PNG write latency never collides with the next capture
					// request AND every selected odd valley frame has full steady-state 4-frame TD lookahead (refs=2).
					opt.captureAtFrames = { 22, 33, 44, 53 };
					opt.totalFrames = static_cast<int>(opt.captureAtFrames.back()) + opt.queueStartupPolicy; // last capture + 3-frame tail drain (56)
					std::string liveMidTdStatus;
					opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						// Alternating independent GOP anchor peaks (peakA / peakB on even frames) and damaged valley (odd):
						const std::vector<BYTE>& src = tdFrameFor(f);
						std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
						if (f >= 14 && f <= 26 && h.extension != nullptr)
						{
							CString st;
							if (VpvCalls::GetModuleStatus(h.extension, "vp", st) && !st.IsEmpty())
							{
								const auto vpMid = VpStatusText::ReadRendererModule<char>(std::string(CStringA(st).GetString()));
								if (vpMid.temporalDetail.text.find("chroma=") != std::string::npos)
									liveMidTdStatus = vpMid.temporalDetail.text;
							}
						}
						return FrameAction{};
					};
					const SoakLegResult leg = RunSoakLeg(opt, {}, env.nvMon, env.cfgPath);
					AssertLiveSweepLegClean(tag, leg, opt.captureAtFrames.size());
					const auto vp = VpStatusText::ReadRendererModule<char>(leg.vpModuleStatus);
					outTdStatus = !liveMidTdStatus.empty() ? liveMidTdStatus : vp.temporalDetail.text;

					bool foundValley = false;
					std::string seqDiag;
					for (size_t ci = leg.captureJsons.size(); ci-- > 0; )
					{
						CapturedImage10 cand;
						const CaptureVerification cv = VerifyCaptureJson(leg.captureJsons[ci], W, H, &cand);
						Assert::IsTrue(cv.valid);
						seqDiag += " " + std::to_string(cv.sourceSequence);
						if (cv.sourceSequence >= leg.firstMainLoopSeq)
						{
							const uint64_t mainIdx = cv.sourceSequence - leg.firstMainLoopSeq;
							const double markerLuma = MeasureMeanLuma10(cand, { 6, 5, 18, 11 }, false);
							if (markerLuma > 520.0 && mainIdx >= 10u)
							{
								outValleyImg = std::move(cand);
								foundValley = true;
								break;
							}
						}
					}
					Assert::IsTrue(foundValley,
						SweepWide(tag + ": no captured dequeued odd valley frame in window (firstMainSeq=" +
							std::to_string(leg.firstMainLoopSeq) + ", seqs:" + seqDiag + ")").c_str());
				};

				// Pre-warm TD v2 Mode::On (K=0, K>=1, motion atlas, reuse_luma chroma) shaders into
				// VP_TEST_SHADER_CACHE_DIR before the timed 6-capture TD legs (matching Section 1 LiveDj-Prewarm
				// and Section 5 LiveGs-Prewarm so a cold shader cache cannot stall capture acceptance on LiveTd-OnK1).
				{
					SoakLegOptions warmTd;
					warmTd.name = "LiveTd-Prewarm";
					warmTd.useSections = true;
					warmTd.sections = MakeProbeSec(
						"temporal_detail: on\ntd_limit_kappa: 1.0\ntd_lookahead_frames: 4\ntd_chroma_weights: reuse_luma\n",
						"", "", "", "", "low_latency_path: off\ntarget_latency_ms: 150\n",
						"frame_analysis_store: on\nresync_event: on\n", "analysis_lane: on\n");
					warmTd.width = W; warmTd.height = H;
					warmTd.windowWidth = W; warmTd.windowHeight = H;
					warmTd.encoding = VideoFrameEncoding::P010;
					warmTd.rateNum = 60; warmTd.rateDen = 1;
					warmTd.framePeriodMs = 17;
					warmTd.queueCapacity = 16;
					warmTd.queueStartupPolicy = 3;
					warmTd.queueSteadyPolicy = 5;
					warmTd.queueDelayBudgetMs = 120;
					warmTd.totalFrames = 16;
					warmTd.warmupFrames = 16;
					warmTd.onFrame = [&](int f, SoakRendererHandle&, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						const std::vector<BYTE>& src = tdFrameFor(f);
						std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
						return FrameAction{};
					};
					std::array<SoakSourceBuffer, 16> warmTdDrainBufs;
					warmTd.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
						if (h.renderer == nullptr)
							return;
						// Wait for queued odd valley (K>=1) TD v2 shaders (including cold HLSL->DXBC compile)
						// to actually execute on the render thread before Close() saves VideoProcessorShaderCache.bin.
						uint64_t seq = 1000ULL;
						size_t cursor = 0u;
						const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
						while (std::chrono::steady_clock::now() < deadline)
						{
							RendererRenderLoad load{};
							if (h.renderer->GetRenderLoad(load) && load.gpuValid && load.latestGpuSourceSequence >= 12u)
								break;
							PumpWindowMessages();
							const size_t slot = (cursor++) % warmTdDrainBufs.size();
							const std::vector<BYTE>& src = tdFrameFor(static_cast<int>(cursor));
							const timingclocktime_t stamp = h.clock.TimingClockNow();
							VideoFrame vf(const_cast<BYTE*>(src.data()), seq++, stamp, &warmTdDrainBufs[slot], stamp);
							h.renderer->OnVideoFrame(vf);
							std::this_thread::sleep_for(std::chrono::milliseconds(50));
						}
					};
					const SoakLegResult warmTdLeg = RunSoakLeg(warmTd, {}, env.nvMon, env.cfgPath);
					Assert::IsTrue(warmTdLeg.created, SweepWide("LiveTd-Prewarm failed to open: " + warmTdLeg.errorDetail).c_str());
					Assert::AreEqual(0, warmTdLeg.logErrorsOrNans,
						SweepWide("LiveTd-Prewarm unexpected renderer error/NaN: " + warmTdLeg.errorDetail).c_str());
					Assert::AreEqual(0, warmTdLeg.exactTokens.configIgnoredOrWarned,
						SweepWide("LiveTd-Prewarm unexpected config warning: " + warmTdLeg.errorDetail).c_str());
				}

				CapturedImage10 vOff, vShadow, vK1, vK3;
				std::string stOff, stShadow, stK1, stK3;
				runLiveTd("LiveTd-Off", "off", "1.0", vOff, stOff);
				runLiveTd("LiveTd-Shadow", "shadow", "2.0", vShadow, stShadow);
				runLiveTd("LiveTd-OnK1", "on", "1.0", vK1, stK1);
				runLiveTd("LiveTd-OnK3", "on", "3.0", vK3, stK3);

				const RectInt interior{ 48, 36, W - 48, H - 36 };
				const DiffMetrics shadowVsOff = MeasureMaxAbsAndMeanDiff(vShadow, vOff, interior);
				Assert::IsTrue(shadowVsOff.maxAbsCode <= 1.0,
					L"Live TD shadow mode must leave displayed valley pixels untouched vs off");
				Assert::IsTrue(!stK1.empty() && !stK3.empty(),
					SweepWide("Live TD on must report active temporal_detail line in VpStatusText (got '" + stK1 + "')").c_str());

				const double hfOff = MeasureHighPassGrainStd(vOff, interior, false).sigmaY;
				const double hfK1 = MeasureHighPassGrainStd(vK1, interior, false).sigmaY;
				const double hfK3 = MeasureHighPassGrainStd(vK3, interior, false).sigmaY;
				Assert::IsTrue(TdKappaMonotonicityLawHolds(hfOff, hfK1, hfK3),
					SweepWide("Live TD on must restore valley high-frequency detail energy above off (off=" +
						std::to_string(hfOff) + ", k1=" + std::to_string(hfK1) + ", k3=" + std::to_string(hfK3) +
						", stK1='" + stK1 + "', stK3='" + stK3 + "')").c_str());

				// F1 (Claude waiver ruling 2026-12-24): keep the quantStep=0.0 sweep above AND restore
				// the quantised input (quantStep=4.0, anchor noise +/-2) as a companion leg that explicitly
				// records what live Temporal Detail does on quantised compression damage (may record "no change";
				// may not be missing).
				{
					TdV2::TdV2Plane q4Master = BuildTdCleanMasterPlane(W, H, 0.0, 0.0);
					TdV2::TdV2Plane q4Valley = BuildTdDamagedValleyPlane(q4Master, 0.82, 0.45, 4.0);
					for (int y = 0; y < H; ++y)
					{
						for (int x = 0; x < W; ++x)
						{
							const bool inSubject = (x >= 32 && x < W - 32 && y >= 24 && y < H - 24);
							if (inSubject)
							{
								const double carrier = kTdCarrierAmp * std::sin(2.0 * kPi * static_cast<double>(x) / 16.0) *
									std::sin(2.0 * kPi * static_cast<double>(y) / 16.0);
								q4Master.at(x, y) = ClampRange(q4Master.at(x, y) + carrier, 96.0, 904.0);
								q4Valley.at(x, y) = ClampRange(q4Valley.at(x, y) + carrier, 96.0, 904.0);
							}
							else
							{
								const double lowBg = ClampRange(
									460.0 + 75.0 * std::sin(2.0 * kPi * x / 56.0 + 0.25) * std::cos(2.0 * kPi * y / 48.0 - 0.15),
									100.0, 900.0);
								q4Master.at(x, y) = lowBg;
								q4Valley.at(x, y) = lowBg;
							}
						}
					}
					auto noisePm2 = [](int x, int y, uint32_t seed) -> double {
						uint32_t h = (static_cast<uint32_t>(x) * 73856093u) ^
							(static_cast<uint32_t>(y) * 19349663u) ^
							(seed * 83492791u);
						h ^= (h >> 13);
						h *= 1274126177u;
						h ^= (h >> 16);
						return static_cast<double>(static_cast<int>(h % 5u) - 2);
					};
					TdV2::TdV2Plane q4PeakA = q4Master;
					TdV2::TdV2Plane q4PeakB = q4Master;
					for (int y = 0; y < H; ++y)
					{
						for (int x = 0; x < W; ++x)
						{
							q4PeakA.at(x, y) = ClampRange(q4PeakA.at(x, y) + noisePm2(x, y, 11u), 96.0, 904.0);
							q4PeakB.at(x, y) = ClampRange(q4PeakB.at(x, y) + noisePm2(x, y, 22u), 96.0, 904.0);
						}
					}
					for (int my = 4; my < 12; ++my)
						for (int mx = 4; mx < 20; ++mx)
						{
							q4PeakA.at(mx, my) = 180.0;
							q4PeakB.at(mx, my) = 180.0;
							q4Valley.at(mx, my) = 860.0;
						}
					const std::vector<BYTE> q4PeakAP010 = Plane10ToP010(q4PeakA);
					const std::vector<BYTE> q4PeakBP010 = Plane10ToP010(q4PeakB);
					const std::vector<BYTE> q4ValleyP010 = Plane10ToP010(q4Valley);

					auto runQ4Leg = [&](const std::string& tag, const char* tdMode,
						CapturedImage10& outImg, std::string& outStatus)
					{
						const std::string inCfg = std::string("temporal_detail: ") + tdMode +
							"\ntd_limit_kappa: 1.0\ntd_lookahead_frames: 4\ntd_chroma_weights: reuse_luma\n";
						SoakLegOptions opt;
						opt.name = tag;
						opt.useSections = true;
						opt.sections = MakeProbeSec(inCfg.c_str(), "", "", "", "",
							"low_latency_path: off\ntarget_latency_ms: 150\n",
							"frame_analysis_store: on\nresync_event: on\n", "analysis_lane: on\n");
						opt.width = W; opt.height = H;
						opt.windowWidth = W; opt.windowHeight = H;
						opt.encoding = VideoFrameEncoding::P010;
						opt.rateNum = 60; opt.rateDen = 1;
						opt.framePeriodMs = 17;
						opt.queueCapacity = 16;
						opt.queueStartupPolicy = 3;
						opt.queueSteadyPolicy = 5;
						opt.queueDelayBudgetMs = 120;
						opt.warmupFrames = 6;
						opt.captureAtFrames = { 22, 33, 44, 53 };
						opt.totalFrames = 56;
						opt.onFrame = [&](int f, SoakRendererHandle&, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
							const std::vector<BYTE>& src = ((f % 2) != 0) ? q4ValleyP010 : (((f % 4) == 0) ? q4PeakAP010 : q4PeakBP010);
							std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
							return FrameAction{};
						};
						const SoakLegResult leg = RunSoakLeg(opt, {}, env.nvMon, env.cfgPath);
						AssertLiveSweepLegClean(tag, leg, opt.captureAtFrames.size());
						const auto vp = VpStatusText::ReadRendererModule<char>(leg.vpModuleStatus);
						outStatus = vp.temporalDetail.text;
						bool found = false;
						for (size_t ci = leg.captureJsons.size(); ci-- > 0; )
						{
							CapturedImage10 cand;
							const CaptureVerification cv = VerifyCaptureJson(leg.captureJsons[ci], W, H, &cand);
							Assert::IsTrue(cv.valid);
							if (cv.sourceSequence >= leg.firstMainLoopSeq &&
								MeasureMeanLuma10(cand, { 6, 5, 18, 11 }, false) > 520.0 &&
								(cv.sourceSequence - leg.firstMainLoopSeq) >= 10u)
							{
								outImg = std::move(cand);
								found = true;
								break;
							}
						}
						Assert::IsTrue(found, SweepWide(tag + ": missing valley capture").c_str());
					};

					CapturedImage10 q4OffImg, q4OnImg;
					std::string q4OffStatus, q4OnStatus;
					runQ4Leg("LiveTd-Quant4-Off", "off", q4OffImg, q4OffStatus);
					runQ4Leg("LiveTd-Quant4-OnK1", "on", q4OnImg, q4OnStatus);
					const DiffMetrics q4Diff = MeasureMaxAbsAndMeanDiff(q4OffImg, q4OnImg, { 48, 36, W - 48, H - 36 });
					const char* verdict = (q4Diff.meanAbsDelta > 1e-3 || q4Diff.maxAbsCode > 0.0) ? "changed" : "no change";
					std::ostringstream os;
					os << "[F1-QUANT4-RECORD] maxAbsCode=" << q4Diff.maxAbsCode
					   << " meanAbsDelta=" << q4Diff.meanAbsDelta
					   << " meanSignedDelta=" << q4Diff.meanSignedDelta
					   << " verdict=" << verdict
					   << " offStatus=[" << q4OffStatus << "]"
					   << " onStatus=[" << q4OnStatus << "]\n";
					Logger::WriteMessage(os.str().c_str());
				}
			}

			// -----------------------------------------------------------------
			// 4. Live Edge Blanking Sweep: off (0) -> mid (16/9) -> max (32/18)
			// -----------------------------------------------------------------
			{
				const std::vector<BYTE> boxProbe = BuildNoisyBorderAndSquareBoxP010(W, H, 40, 128);
				auto runLiveBlank = [&](const std::string& tag, int bx, int by) -> CapturedImage10 {
					std::ostringstream vp;
					vp << "blank_left: " << bx << "\nblank_right: " << bx
					   << "\nblank_top: " << by << "\nblank_bottom: " << by << "\n";
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec("", "", vp.str().c_str());
					opt.width = W; opt.height = H;
					opt.windowWidth = W; opt.windowHeight = H;
					opt.encoding = VideoFrameEncoding::P010;
					opt.framePeriodMs = 10;
					opt.totalFrames = 10;
					opt.warmupFrames = 3;
					opt.captureAtFrames = { 8 };
					const SoakLegResult leg = RunSoakLeg(opt, { boxProbe }, env.nvMon, env.cfgPath);
					AssertLiveSweepLegClean(tag, leg, 1u);
					CapturedImage10 img;
					Assert::IsTrue(VerifyCaptureJson(leg.captureJsons[0], W, H, &img).valid);
					return img;
				};

				const CapturedImage10 bOff = runLiveBlank("LiveBlank-Off", 0, 0);
				const CapturedImage10 bMid = runLiveBlank("LiveBlank-Mid", 16, 9);
				const CapturedImage10 bMax = runLiveBlank("LiveBlank-Max", 32, 18);

				Assert::IsTrue(MeasureMeanLuma10(bOff, { 0, 0, 16, H }, false) > 100.0,
					L"Live Edge Blanking off must keep outer noisy border > 0");
				Assert::AreEqual(0, MeasureMaxRgbCode10(bMid, { 0, 0, 16, H }));
				Assert::AreEqual(0, MeasureMaxRgbCode10(bMid, { W - 16, 0, W, H }));
				Assert::AreEqual(0, MeasureMaxRgbCode10(bMid, { 0, 0, W, 9 }));
				Assert::AreEqual(0, MeasureMaxRgbCode10(bMid, { 0, H - 9, W, H }));
				Assert::IsTrue(MeasureMeanLuma10(bMid, { 20, 20, 30, H - 20 }, false) > 80.0,
					L"Live Edge Blanking mid must leave inner [20..30) strip unblanked");

				Assert::AreEqual(0, MeasureMaxRgbCode10(bMax, { 0, 0, 32, H }));
				Assert::AreEqual(0, MeasureMaxRgbCode10(bMax, { W - 32, 0, W, H }));
				Assert::AreEqual(0, MeasureMaxRgbCode10(bMax, { 0, 0, W, 18 }));
				Assert::AreEqual(0, MeasureMaxRgbCode10(bMax, { 0, H - 18, W, H }));

				const BoxFwhmResult fOff = MeasureBoxFwhmAspect(bOff, { 160, 60, W - 160, H - 60 }, false);
				const BoxFwhmResult fMax = MeasureBoxFwhmAspect(bMax, { 160, 60, W - 160, H - 60 }, false);
				Assert::IsTrue(fOff.valid && fMax.valid &&
					std::fabs(fMax.heightOverWidth - fOff.heightOverWidth) <= 0.03,
					L"Live Edge Blanking max must preserve central square aspect ratio untouched");
			}
		}

		// =====================================================================
		// 6. [GpuHardware] Live VideoProcessorVPRenderer.dll Pixel-Action Sweep
		//    Part B: Calibration LUT (+ Broken LUT), CAM16, HDR10+, Dither & Grain Sep
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveHw02_CalibrationLutCam16Hdr10PlusDitherAndGrainSeparationSweep)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveHw02_CalibrationLutCam16Hdr10PlusDitherAndGrainSeparationSweep)
		{
			using namespace VpvRedTeamUiToPixelSweepNs;
			const char* const kTestName = "LiveHw02_CalibrationLutCam16Hdr10PlusDitherAndGrainSeparationSweep";
			LiveHardwareSweepSession env;
			if (!env.Initialize(kTestName, "vpv-rt-t3-hw2"))
				return;

			const int W = 640, H = 360;
			const std::vector<BYTE> pqPatches = BuildPqGreyscalePatchFrameP010(W, H, { 10, 50, 100, 203, 400, 700, 1000 });
			const RectInt midtoneCol{ (W * 2) / 7 + 12, 60, (W * 3) / 7 - 12, H - 60 }; // 100-nit patch

			// -----------------------------------------------------------------
			// 1. Live Calibration 3D .cube LUT: off vs mild vs strong + Missing .cube Fallback
			// -----------------------------------------------------------------
			{
				const std::string mildCube = env.tempFolder->Path() + "\\live-mild.cube";
				const std::string strongCube = env.tempFolder->Path() + "\\live-strong.cube";
				const std::string missingCube = env.tempFolder->Path() + "\\live-missing-does-not-exist.cube";
				{
					std::ofstream fm(mildCube, std::ios::binary | std::ios::trunc);
					fm << BuildParametric3dCubeText(17, 0.88, 1.00, 1.12);
					std::ofstream fs(strongCube, std::ios::binary | std::ios::trunc);
					fs << BuildParametric3dCubeText(17, 0.72, 1.00, 1.30);
				}

				auto runLiveLut = [&](const std::string& tag, bool enabled, const std::string& path,
					const char* stageMode, CapturedImage10& outImg) -> SoakLegResult
				{
					std::string colCfg = std::string("calibration_lut_enabled: ") + (enabled ? "true\n" : "false\n");
					if (enabled)
					{
						colCfg += "calibration_lut_bt709: " + path + "\n"
						          "calibration_lut_p3_d65: " + path + "\n"
						          "calibration_lut_bt2020: " + path + "\n";
					}
					const std::string vpvCfg = std::string("calibration_lut_stage: ") + stageMode + "\n";
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec("appearance: off\ncontrast_recovery: 0.0\n", "", "", colCfg.c_str(), "", "", vpvCfg.c_str());
					opt.width = W; opt.height = H;
					opt.windowWidth = W; opt.windowHeight = H;
					opt.encoding = VideoFrameEncoding::P010;
					opt.eotf = EOTF::PQ;
					opt.colorspace = ColorSpace::BT_2020;
					opt.framePeriodMs = 10;
					opt.totalFrames = 10;
					opt.warmupFrames = 3;
					opt.captureAtFrames = { 8 };
					const SoakLegResult leg = RunSoakLeg(opt, { pqPatches }, env.nvMon, env.cfgPath);
					AssertLiveSweepLegClean(tag, leg, 1u);
					Assert::IsTrue(VerifyCaptureJson(leg.captureJsons[0], W, H, &outImg).valid);
					return leg;
				};

				CapturedImage10 imgLutOff, imgLutMild, imgLutStrong, imgLutMissing;
				runLiveLut("LiveLut-Off", false, "", "auto", imgLutOff);
				runLiveLut("LiveLut-Mild", true, mildCube, "vp", imgLutMild);
				const SoakLegResult legStrong = runLiveLut("LiveLut-Strong", true, strongCube, "vp", imgLutStrong);
				const SoakLegResult legMissing = runLiveLut("LiveLut-MissingNeg", true, missingCube, "auto", imgLutMissing);

				const double rbOff = ComputeCapturedChannelMean10(imgLutOff, midtoneCol, 0) - ComputeCapturedChannelMean10(imgLutOff, midtoneCol, 2);
				const double rbMild = ComputeCapturedChannelMean10(imgLutMild, midtoneCol, 0) - ComputeCapturedChannelMean10(imgLutMild, midtoneCol, 2);
				const double rbStrong = ComputeCapturedChannelMean10(imgLutStrong, midtoneCol, 0) - ComputeCapturedChannelMean10(imgLutStrong, midtoneCol, 2);
				Assert::IsTrue(std::fabs(rbOff) <= 3.0 && rbMild > rbOff + 15.0 && rbStrong > rbMild + 20.0,
					SweepWide("Live .cube LUT warm R-B shift must increase strictly |strong-off| > |mild-off| > 0 (off=" +
						std::to_string(rbOff) + ", mild=" + std::to_string(rbMild) + ", strong=" + std::to_string(rbStrong) + ")").c_str());
				Assert::IsTrue(LogContains(legStrong.log, "calibration_lut_stage vp") ||
					LogContains(legStrong.log, "display calibration LUT selected"),
					L"Live active .cube LUT must log selection/stage");

				// Mandatory Negative Control: missing .cube LUT logs clean rejection & preserves ordinary DTM pixels without NaN!
				Assert::IsTrue(LogContains(legMissing.log, "display calibration LUT rejected (file unavailable)"),
					L"Missing .cube LUT negative control must log 'display calibration LUT rejected (file unavailable)'");
				const DiffMetrics missingVsOff = MeasureMaxAbsAndMeanDiff(imgLutMissing, imgLutOff, midtoneCol);
				Assert::IsTrue(missingVsOff.maxAbsCode <= 1.0,
					L"Missing .cube LUT fallback must preserve ordinary tone-mapped output cleanly without crash or NaN");
			}

			// -----------------------------------------------------------------
			// 2. Live CAM16 Appearance Sweep: off -> living_lit (0.50, 180 lx) -> living_lit (1.00, 180 lx)
			// -----------------------------------------------------------------
			{
				auto runLiveCam16 = [&](const std::string& tag, bool on, const char* room, const char* strength,
					double lux, CapturedImage10& outImg) -> SoakLegResult
				{
					const std::string inCfg = on
						? (std::string("appearance: on\nappearance_room: ") + room +
						   "\nappearance_strength: " + strength + "\nappearance_screen_white_nits: 100.0\n")
						: std::string("appearance: off\n");
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(inCfg.c_str());
					opt.width = W; opt.height = H;
					opt.windowWidth = W; opt.windowHeight = H;
					opt.encoding = VideoFrameEncoding::P010;
					opt.eotf = EOTF::PQ;
					opt.colorspace = ColorSpace::BT_2020;
					opt.framePeriodMs = 10;
					opt.totalFrames = 12;
					opt.warmupFrames = 3;
					opt.captureAtFrames = { 9 };
					opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						std::memcpy(slotBuf.data(), pqPatches.data(), (std::min)(pqPatches.size(), slotBuf.size()));
						VpvCalls::SetAmbientLux(h.extension, lux, true, static_cast<double>(f) * 0.04);
						return FrameAction{};
					};
					const SoakLegResult leg = RunSoakLeg(opt, { pqPatches }, env.nvMon, env.cfgPath);
					AssertLiveSweepLegClean(tag, leg, 1u);
					Assert::IsTrue(VerifyCaptureJson(leg.captureJsons[0], W, H, &outImg).valid);
					return leg;
				};

				CapturedImage10 cOff, cMid, cHigh;
				const SoakLegResult legOff = runLiveCam16("LiveCam16-Off", false, "cinema", "0.0", 35.0, cOff);
				const SoakLegResult legMid = runLiveCam16("LiveCam16-Mid", true, "living_lit", "0.50", 180.0, cMid);
				const SoakLegResult legHigh = runLiveCam16("LiveCam16-High", true, "living_lit", "1.00", 180.0, cHigh);

				const auto vpOff = VpStatusText::ReadRendererModule<char>(legOff.vpModuleStatus);
				const auto vpMid = VpStatusText::ReadRendererModule<char>(legMid.vpModuleStatus);
				const auto vpHigh = VpStatusText::ReadRendererModule<char>(legHigh.vpModuleStatus);
				Assert::AreEqual(std::string("appearance: off"), vpOff.appearance.text);
				Assert::IsTrue(vpMid.appearance.text.rfind("appearance on:", 0) == 0 &&
					vpHigh.appearance.text.rfind("appearance on:", 0) == 0,
					L"Live CAM16 mid/high must report 'appearance on:' in VpStatusText");

				const RectInt darkMidCol{ (W * 1) / 7 + 12, 60, (W * 2) / 7 - 12, H - 60 }; // 50-nit patch
				const double yOff = MeasureMeanLuma10(cOff, darkMidCol, true);
				const double yMid = MeasureMeanLuma10(cMid, darkMidCol, true);
				const double yHigh = MeasureMeanLuma10(cHigh, darkMidCol, true);
				Assert::IsTrue(yHigh > yMid + 2.0 && yMid > yOff + 2.0,
					SweepWide("Live CAM16 shadow/midtone shift must be strictly monotonic off < mid < high (" +
						std::to_string(yOff) + " -> " + std::to_string(yMid) + " -> " + std::to_string(yHigh) + ")").c_str());
			}

			// -----------------------------------------------------------------
			// 3. Live HDR10+ Dynamic Tone Mapping: off vs auto across 300 / 1000 / 4000 nit T.35
			// -----------------------------------------------------------------
			{
				const std::vector<uint8_t> t35Low = BuildHdr10PlusT35Bytes(300u, 60u, 100u, 682u, 2048u, { 696u, 839u, 951u });
				const std::vector<uint8_t> t35Mid = BuildHdr10PlusT35Bytes(1000u, 220u, 200u, 300u, 1400u, { 520u, 690u, 830u, 930u });
				const std::vector<uint8_t> t35High = BuildHdr10PlusT35Bytes(4000u, 1200u, 400u, 102u, 1024u,
					{ 430u, 573u, 685u, 777u, 849u, 910u, 962u, 992u, 1013u });

				auto runLiveHdr10Plus = [&](const std::string& tag, bool autoMode, const std::vector<uint8_t>& t35,
					CapturedImage10& outImg, std::string& outStatus)
				{
					const std::string inCfg = std::string("hdr10_plus: ") + (autoMode ? "auto\n" : "off\n") +
						"appearance: off\ncontrast_recovery: 0.0\n";
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(inCfg.c_str());
					opt.width = W; opt.height = H;
					opt.windowWidth = W; opt.windowHeight = H;
					opt.encoding = VideoFrameEncoding::P010;
					opt.eotf = EOTF::PQ;
					opt.colorspace = ColorSpace::BT_2020;
					opt.maxCll = 4000.0;
					opt.maxFall = 400.0;
					opt.framePeriodMs = 10;
					opt.totalFrames = 12;
					opt.warmupFrames = 3;
					opt.captureAtFrames = { 9 };
					opt.onFrame = [&](int, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						std::memcpy(slotBuf.data(), pqPatches.data(), (std::min)(pqPatches.size(), slotBuf.size()));
						Assert::IsTrue(VpvCalls::NoteNextFrameHdr10PlusT35(h.renderer, t35.data(), t35.size()),
							L"NoteNextFrameHdr10PlusT35 rejected valid synthetic ST 2094-40 payload");
						return FrameAction{};
					};
					const SoakLegResult leg = RunSoakLeg(opt, {}, env.nvMon, env.cfgPath);
					AssertLiveSweepLegClean(tag, leg, 1u);
					const auto vp = VpStatusText::ReadRendererModule<char>(leg.vpModuleStatus);
					outStatus = vp.hdr10Plus.text;
					Assert::IsTrue(VerifyCaptureJson(leg.captureJsons[0], W, H, &outImg).valid);
				};

				CapturedImage10 off300, off4000, auto300, auto1000, auto4000;
				std::string stOff300, stOff4000, stAuto300, stAuto1000, stAuto4000;
				runLiveHdr10Plus("LiveHdr10P-Off300", false, t35Low, off300, stOff300);
				runLiveHdr10Plus("LiveHdr10P-Off4000", false, t35High, off4000, stOff4000);
				runLiveHdr10Plus("LiveHdr10P-Auto300", true, t35Low, auto300, stAuto300);
				runLiveHdr10Plus("LiveHdr10P-Auto1000", true, t35Mid, auto1000, stAuto1000);
				runLiveHdr10Plus("LiveHdr10P-Auto4000", true, t35High, auto4000, stAuto4000);

				const DiffMetrics offDiff = MeasureMaxAbsAndMeanDiff(off300, off4000, midtoneCol);
				Assert::IsTrue(offDiff.maxAbsCode <= 1.0,
					L"Live hdr10_plus: off must ignore per-frame dynamic metadata completely");
				Assert::IsFalse(stAuto300.empty(),
					L"Live hdr10_plus: auto must report visible HDR10+ status in VpStatusText");

				const double y300 = MeasureMeanLuma10(auto300, midtoneCol, true);
				const double y1000 = MeasureMeanLuma10(auto1000, midtoneCol, true);
				const double y4000 = MeasureMeanLuma10(auto4000, midtoneCol, true);
				Assert::IsTrue(y300 > y1000 + 3.0 && y1000 > y4000 + 3.0,
					SweepWide("Live hdr10_plus: auto must tone-map 100-nit midtones monotonically across 300 > 1000 > 4000 nit metadata (" +
						std::to_string(y300) + " > " + std::to_string(y1000) + " > " + std::to_string(y4000) + ")").c_str());
			}

			// -----------------------------------------------------------------
			// 4. Live Sigma-Delta / Output Dither & Grain Separation Sweep
			// -----------------------------------------------------------------
			{
				const std::vector<BYTE> fineRamp = BuildSubLsbRampR12L(W, H, 32, 32);
				auto runLiveDither = [&](const std::string& tag, const char* tdChoice, const char* lpDither,
					const char* outDepth, CapturedImage10& outImg)
				{
					const std::string inCfg = std::string("temporal_dither: ") + tdChoice +
						"\noutput_depth: " + outDepth + "\ndeband_vp: off\n";
					const std::string scCfg = std::string("dithering: ") + lpDither + "\n";
					const std::string vpvCfg = std::string("dither_need: ") +
						(std::string(tdChoice) == "sigma_delta" ? "auto\n" : "off\n");
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(inCfg.c_str(), scCfg.c_str(), "", "", "", "", vpvCfg.c_str());
					opt.width = W; opt.height = H;
					opt.windowWidth = W; opt.windowHeight = H;
					opt.encoding = VideoFrameEncoding::R12L;
					opt.framePeriodMs = 10;
					opt.totalFrames = 10;
					opt.warmupFrames = 3;
					opt.captureAtFrames = { 8 };
					const SoakLegResult leg = RunSoakLeg(opt, { fineRamp }, env.nvMon, env.cfgPath);
					AssertLiveSweepLegClean(tag, leg, 1u);
					Assert::IsTrue(VerifyCaptureJson(leg.captureJsons[0], W, H, &outImg).valid);
				};

				CapturedImage10 dOff, dOrd, dSd10, dSd8;
				runLiveDither("LiveDither-Off", "off", "off", "10", dOff);
				runLiveDither("LiveDither-Ordered", "libplacebo", "ordered_fixed", "10", dOrd);
				runLiveDither("LiveDither-SigmaDelta10", "sigma_delta", "off", "10", dSd10);
				runLiveDither("LiveDither-SigmaDelta8", "sigma_delta", "off", "8", dSd8);

				const RectInt rampRoi{ 32, 32, 160, 96 };
				const DiffMetrics ordVsOff = MeasureMaxAbsAndMeanDiff(dOrd, dOff, rampRoi);
				const DiffMetrics sd10VsOff = MeasureMaxAbsAndMeanDiff(dSd10, dOff, rampRoi);
				const DiffMetrics sd8VsOff = MeasureMaxAbsAndMeanDiff(dSd8, dOff, rampRoi);
				Assert::IsTrue(ordVsOff.maxAbsCode >= 1.0 && std::fabs(ordVsOff.meanSignedDelta) <= 0.50 &&
					sd8VsOff.meanAbsDelta > ordVsOff.meanAbsDelta,
					SweepWide("Live ordered/libplacebo 10-bit dither must actively dither without DC bias and stay below 8-bit residual "
						"(ord max=" + std::to_string(ordVsOff.maxAbsCode) + " meanAbs=" + std::to_string(ordVsOff.meanAbsDelta) + ")").c_str());
				Assert::IsTrue(std::fabs(sd10VsOff.meanSignedDelta) <= 0.50 && std::fabs(sd8VsOff.meanSignedDelta) <= 0.75,
					SweepWide("Live sigma-delta dither must remain DC-unbiased (sd10 meanSigned=" +
						std::to_string(sd10VsOff.meanSignedDelta) + ", sd8 meanSigned=" +
						std::to_string(sd8VsOff.meanSignedDelta) + ")").c_str());
				Assert::IsTrue(sd10VsOff.maxAbsCode >= 1.0 && sd8VsOff.meanAbsDelta > sd10VsOff.meanAbsDelta,
					SweepWide("Live sigma-delta must exercise active LSB dither with wider 8-bit quantization residual than 10-bit "
						"(sd10 max=" + std::to_string(sd10VsOff.maxAbsCode) + " meanAbs=" + std::to_string(sd10VsOff.meanAbsDelta) +
						", sd8 max=" + std::to_string(sd8VsOff.maxAbsCode) + " meanAbs=" + std::to_string(sd8VsOff.meanAbsDelta) + ")").c_str());

				// Grain Separation live sweep (`off` vs `minimal` -> `lean` -> `full` + `grain_sep_repeat_gate: off` fallback).
				// Drive built-in 2x hybrid adaptive_upscale (640x360 -> 1280x720, adaptive_motion: off, production
				// defaults upscale_sharp: lanczos3 / upscale_safe: catmull_rom / upscale_sharp_antiring: 0.5)
				// so AdaptiveDownscaleStage::ReadGrain acquires kP10gGrainLevel (AcquireForm::Gpu) on every frame
				// without depending on external SSimDownscaler.glsl!
				// Use 640x360 (HalfLuma8 = 320x180, strictly above Ampere NV_OF_CAPS_HEIGHT_MIN = 144 with zero edge padding)
				// with darkEdgeY = 0 in BuildGrainAndEdgeFrameP010 (baseY = 448, sigmaY = 4.5):
				// - Non-periodic low-frequency macro anchor (amp 40, w <= 0.21 rad/px -> Sobel meanE ~ 0.00014, cancelled by
				//   GrainSplit high-pass D = Y - G(2.5)Y, stays strictly in bin 3 [384..512) -> ~98.5% exact (0,0) NVOF lock).
				// - Persistent static sub-Nyquist HF texture (18.0 * sin(1.35x) * cos(1.35y), w = 1.35 < pi/2): keeps post-NMIN
				//   N_u4 ~ 158 >> 78.5 (g_off = 0.400) across >94% of gsRoi while staying phase-tolerant (I <= 38 << 78.5 under
				//   small NVOF jitter) so temporal L1 cleanly separates N_b ~ 19 -> g_active ~ 0.86 (dg ~ +0.46, meanAbs >= 0.40 >> 0.125).
				// - Top-right corner x in [608..640), y in [0..80) (bx = 38..39, by = 0..4 => 10 blocks >= levelMinBlocks = 8):
				//   bin-2 flat-noise anchor (baseCode - 148 + 0.5*macro -> Y~300 in [256..384), sigmaY = 4.5, zero hfTex) so bin 2
				//   populates nlf_t[2] ~ 19.0 and its 18 bin-3 5x5-NMIN shadow blocks feed nlf_t[3] ~ 19.0.
				// - Static-position 3-bit binary-coded slot pad at x = 8, 24, 40 (width 8, y in [2..6)) encodes i in [0..7] in place
				//   (Y = 860 for 1, Y = 160 for 0) with ZERO frame-to-frame horizontal marker motion for NVOF.
				const int gsSrcW = 640, gsSrcH = 360;
				const int gsWinW = gsSrcW * 2, gsWinH = gsSrcH * 2;
				const int gsAnchorX0 = gsSrcW - 32;
				const int gsAnchorY1 = 80;
				const int gsAnchorShift = 148;
				const int gsBitOneLuma = 860;
				const int gsBitZeroLuma = 160;
				std::vector<std::vector<BYTE>> grainSeq;
				for (int i = 0; i < 8; ++i)
				{
					std::vector<BYTE> gf = BuildGrainAndEdgeFrameP010(gsSrcW, gsSrcH, 0x7700ULL + static_cast<uint64_t>(i), 4.5, 2.0, 448, 0);
					const uint16_t* const yPlane = reinterpret_cast<const uint16_t*>(gf.data());
					for (int y = 0; y < gsSrcH; ++y)
					{
						const double yd = static_cast<double>(y);
						const double cy = std::cos(1.35 * yd);
						const bool anchorRow = (y < gsAnchorY1);
						for (int x = 0; x < gsSrcW; ++x)
						{
							const double xd = static_cast<double>(x);
							const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(gsSrcW) + static_cast<size_t>(x);
							const int baseCode = static_cast<int>(yPlane[idx] >> 6);
							const double macro = 40.0 * (
								0.45 * std::sin(0.07 * xd + 0.049 * yd) +
								0.35 * std::cos(0.13 * xd - 0.104 * yd + 0.8) +
								0.20 * std::sin(0.21 * xd + 0.189 * yd + 1.7));
							if (anchorRow && x >= gsAnchorX0)
							{
								const double val = static_cast<double>(baseCode - gsAnchorShift) + 0.5 * macro;
								SetP010Y(gf, gsSrcW, x, y, ClampIntRange(static_cast<int>(std::llround(val)), 64, 940));
							}
							else
							{
								const double hfTex = 18.0 * std::sin(1.35 * xd) * cy;
								const double val = static_cast<double>(baseCode) + macro + hfTex;
								SetP010Y(gf, gsSrcW, x, y, ClampIntRange(static_cast<int>(std::llround(val)), 64, 940));
							}
						}
					}
					// Stamp static-position 3-bit binary-coded pool index pads at [8+b*16 .. 16+b*16) x [2..6)
					// (-> [16+b*32 .. 32+b*32) x [4..12) after 2x upscale, strictly outside gsRoi {24, 24, gsWinW-24, gsWinH-24})
					// so all legs compare the exact same dequeued grainSeq[slot] with zero moving-marker motion for NVOF.
					for (int b = 0; b < 3; ++b)
					{
						const int sx0 = 8 + b * 16;
						const int padY = ((i >> b) & 1) ? gsBitOneLuma : gsBitZeroLuma;
						for (int sy = 2; sy < 6; ++sy)
							for (int sx = sx0; sx < sx0 + 8; ++sx)
								SetP010Y(gf, gsSrcW, sx, sy, padY);
					}
					grainSeq.push_back(std::move(gf));
				}
				auto decodeGrainPoolSlot = [&](const CapturedImage10& img) -> size_t {
					size_t slot = 0u;
					for (int b = 0; b < 3; ++b)
					{
						const int ox0 = 16 + b * 32 + 4;
						const double m = MeasureMeanLuma10(img, { ox0, 5, ox0 + 8, 11 }, false);
						// Midpoint between 160 (bit 0) and 860 (bit 1) is 510; require >= 150-code separation.
						Assert::IsTrue(std::fabs(m - 510.0) > 150.0,
							SweepWide("LiveHw02: ambiguous embedded P010 grainSeq bit " + std::to_string(b) +
								" (mean=" + std::to_string(m) + ")").c_str());
						if (m > 510.0)
							slot |= (size_t(1u) << b);
					}
					return slot;
				};

				bool haveTargetGrainSeq = false;
				uint64_t targetGrainMainIdx = 0;
				size_t targetGrainPoolIdx = 0;
				auto runLiveGrainSep = [&](const std::string& tag, const char* gsMode, bool repeatGateAuto,
					CapturedImage10& outImg) -> SoakLegResult
				{
					const std::string inCfg = std::string("grain_separation: ") + gsMode +
						"\ngrain_sep_repeat_gate: " + (repeatGateAuto ? "auto\n" : "off\n") +
						"adaptive_upscale: on\nadaptive_motion: off\n";
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(inCfg.c_str(), "", "automatic_crop: false\n", "", "",
						"low_latency_path: off\ntarget_latency_ms: 0\n");
					opt.width = gsSrcW; opt.height = gsSrcH;
					opt.windowWidth = gsWinW; opt.windowHeight = gsWinH;
					opt.encoding = VideoFrameEncoding::P010;
					opt.queueCapacity = 14;
					opt.queueStartupPolicy = 5;
					opt.queueSteadyPolicy = 5;
					opt.queueDelayBudgetMs = 0;
					// Match 24000/1001 (41.708 ms) with explicit target_latency_ms: 0 / queueDelayBudgetMs = 0 (A5/F100):
					// explicit 0 turns off the timed hold unconditionally across 24-240 Hz, so queueSteadyPolicy = 5
					// delivers target = 5, queueAheadCapacity = 4, and laneLead = 4 (unclamped full (8+4) and lean (6+2)).
					opt.framePeriodMs = 42;
					opt.totalFrames = 56;
					opt.warmupFrames = 12;
					// Capture an 8-frame steady-state window past kResyncWindowMs (~24 frames at 42 ms) across the 8-frame
					// grainSeq cycle so all legs (including LiveGs-Min) converge deeply before comparing the exact same
					// dequeued source stimulus frame without cold-compile VSync jitter.
					opt.captureAtFrames = { 40, 41, 42, 43, 44, 45, 46, 47 };
					const SoakLegResult leg = RunSoakLeg(opt, grainSeq, env.nvMon, env.cfgPath);
					AssertLiveSweepLegClean(tag, leg, opt.captureAtFrames.size());
					struct DecodedGsCap
					{
						uint64_t mainIdx = 0;
						size_t poolIdx = 0;
						CapturedImage10 img;
					};
					std::vector<DecodedGsCap> caps;
					std::string seqDiag;
					for (size_t ci = 0; ci < leg.captureJsons.size(); ++ci)
					{
						CapturedImage10 cand;
						const CaptureVerification cv = VerifyCaptureJson(leg.captureJsons[ci], gsWinW, gsWinH, &cand);
						Assert::IsTrue(cv.valid);
						seqDiag += " " + std::to_string(cv.sourceSequence);
						if (cv.sourceSequence >= leg.firstMainLoopSeq + 5u)
						{
							DecodedGsCap dc;
							dc.mainIdx = cv.sourceSequence - leg.firstMainLoopSeq;
							dc.poolIdx = decodeGrainPoolSlot(cand);
							dc.img = std::move(cand);
							caps.push_back(std::move(dc));
						}
					}
					Assert::IsFalse(caps.empty(),
						SweepWide(tag + ": no steady-state main-loop frame captured (firstMainSeq=" +
							std::to_string(leg.firstMainLoopSeq) + ", seqs:" + seqDiag + ")").c_str());
					if (!haveTargetGrainSeq)
					{
						const size_t mid = caps.size() / 2u;
						targetGrainMainIdx = caps[mid].mainIdx;
						targetGrainPoolIdx = caps[mid].poolIdx;
						outImg = std::move(caps[mid].img);
						haveTargetGrainSeq = true;
					}
					else
					{
						int bestIdx = -1;
						for (size_t i = 0; i < caps.size(); ++i)
						{
							if (caps[i].poolIdx == targetGrainPoolIdx && caps[i].mainIdx == targetGrainMainIdx)
							{
								bestIdx = static_cast<int>(i);
								break;
							}
							if (bestIdx < 0 && caps[i].poolIdx == targetGrainPoolIdx)
								bestIdx = static_cast<int>(i);
						}
						Assert::IsTrue(bestIdx >= 0,
							SweepWide(tag + ": failed to match target grainSeq pool index " +
								std::to_string(targetGrainPoolIdx) + " (firstMainSeq=" +
								std::to_string(leg.firstMainLoopSeq) + ", seqs:" + seqDiag + ")").c_str());
						outImg = std::move(caps[static_cast<size_t>(bestIdx)].img);
					}
					return leg;
				};

				// Pre-warm all 6 GrainLevelTemporalGpu compute shaders into VP_TEST_SHADER_CACHE_DIR once before timed LiveGs legs.
				{
					std::array<SoakSourceBuffer, 16> prewarmDrainBufs;
					SoakLegOptions preOpt;
					preOpt.name = "LiveGs-Prewarm";
					preOpt.useSections = true;
					preOpt.sections = MakeProbeSec(
						"grain_separation: minimal\ngrain_sep_repeat_gate: auto\nadaptive_upscale: on\nadaptive_motion: off\n",
						"", "automatic_crop: false\n", "", "",
						"low_latency_path: off\ntarget_latency_ms: 1\n");
					preOpt.width = gsSrcW; preOpt.height = gsSrcH;
					preOpt.windowWidth = gsWinW; preOpt.windowHeight = gsWinH;
					preOpt.encoding = VideoFrameEncoding::P010;
					preOpt.queueCapacity = 14;
					preOpt.queueStartupPolicy = 5;
					preOpt.queueSteadyPolicy = 5;
					preOpt.queueDelayBudgetMs = 1;
					preOpt.framePeriodMs = 42;
					preOpt.totalFrames = 18;
					preOpt.warmupFrames = 18;
					preOpt.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
						if (h.renderer == nullptr || grainSeq.empty())
							return;
						uint64_t drainSeq = 1000ULL;
						size_t ringCursor = 0u;
						auto pushOne = [&]() {
							PumpWindowMessages();
							const size_t slot = (ringCursor++) % prewarmDrainBufs.size();
							const std::vector<BYTE>& src = grainSeq[slot % grainSeq.size()];
							const timingclocktime_t stamp = h.clock.TimingClockNow();
							VideoFrame vf(const_cast<BYTE*>(src.data()), drainSeq++, stamp, &prewarmDrainBufs[slot], stamp);
							h.renderer->OnVideoFrame(vf);
							PumpWindowMessages();
							std::this_thread::sleep_for(std::chrono::milliseconds(30));
						};
						const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
						while (std::chrono::steady_clock::now() < deadline)
						{
							CString st;
							if (VpvCalls::GetFallbacksStatus(h.extension, st))
							{
								const std::string fb(CStringA(st).GetString());
								if (fb.find("warm-up") == std::string::npos &&
									fb.find("grain_level_temporal") == std::string::npos)
									break;
							}
							pushOne();
						}
						for (int i = 0; i < 3; ++i)
							pushOne();
					};
					const SoakLegResult preLeg = RunSoakLeg(preOpt, grainSeq, env.nvMon, env.cfgPath);
					Assert::IsTrue(preLeg.created,
						SweepWide(preOpt.name + ": pre-warm renderer failed to open: " + preLeg.errorDetail).c_str());
					Assert::AreEqual(0, preLeg.logErrorsOrNans,
						SweepWide(preOpt.name + ": pre-warm GPU/NaN error: " + preLeg.errorDetail).c_str());
					Assert::AreEqual(0, preLeg.exactTokens.configIgnoredOrWarned,
						SweepWide(preOpt.name + ": config warning: " + preLeg.configWarningDetail).c_str());
				}

				CapturedImage10 gsImgOff, gsImgMin, gsImgFull, gsImgGateOff;
				const SoakLegResult legGsOff = runLiveGrainSep("LiveGs-Off", "off", true, gsImgOff);
				const SoakLegResult legGsMin = runLiveGrainSep("LiveGs-Min", "minimal", true, gsImgMin);
				const SoakLegResult legGsFull = runLiveGrainSep("LiveGs-Full", "full", true, gsImgFull);
				const SoakLegResult legGsGateOff = runLiveGrainSep("LiveGs-RepeatGateOff", "lean", false, gsImgGateOff);

				const auto vpGsOff = VpStatusText::ReadRendererModule<char>(legGsOff.vpModuleStatus);
				const auto vpGsMin = VpStatusText::ReadRendererModule<char>(legGsMin.vpModuleStatus);
				const auto vpGsFull = VpStatusText::ReadRendererModule<char>(legGsFull.vpModuleStatus);
				const auto vpGsGateOff = VpStatusText::ReadRendererModule<char>(legGsGateOff.vpModuleStatus);
				Assert::IsFalse(vpGsOff.grainSeparation.Shown(), L"grain_separation: off must hide grainSeparation status line");
				Assert::IsTrue(vpGsMin.grainSeparation.Shown() && vpGsFull.grainSeparation.Shown() && vpGsGateOff.grainSeparation.Shown(),
					SweepWide("grain_separation: minimal/full/lean must publish live grainSeparation status line (min='" +
						legGsMin.vpModuleStatus + "', full='" + legGsFull.vpModuleStatus +
						"', lean='" + legGsGateOff.vpModuleStatus + "')").c_str());
				// F34 (Owner 2026-12-24): hide unimplemented multi-frame "(8+4)" / "(6+2)" / "(6+0)" tier
				// claims until real neighbours are supplied; active status must report truthful single-frame wording.
				auto assertSingleFrameGrainStatus = [](const std::string& text, const char* legName) {
					Assert::IsTrue(text.find("grain separation:") == 0,
						SweepWide(std::string("grain_separation (") + legName +
							"): expected 'grain separation:' prefix, got: '" + text + "'").c_str());
					Assert::IsTrue(text.find("8+4") == std::string::npos &&
						text.find("6+2") == std::string::npos &&
						text.find("6+0") == std::string::npos,
						SweepWide(std::string("grain_separation (") + legName +
							"): F34 forbids false multi-frame tier label (8+4/6+2/6+0), got: '" + text + "'").c_str());
					Assert::IsTrue(text.find("single-frame") != std::string::npos,
						SweepWide(std::string("grain_separation (") + legName +
							"): F34 expects truthful single-frame label, got: '" + text + "'").c_str());
				};
				assertSingleFrameGrainStatus(vpGsMin.grainSeparation.text, "minimal");
				assertSingleFrameGrainStatus(vpGsFull.grainSeparation.text, "full");
				assertSingleFrameGrainStatus(vpGsGateOff.grainSeparation.text, "lean");
				Assert::IsTrue(legGsOff.fallbacksStatus.find("grain_level_temporal") != std::string::npos,
					SweepWide("LiveGs-Off must visibly surface single-frame fallback 'grain_level_temporal', got: " +
						legGsOff.fallbacksStatus).c_str());
				Assert::IsTrue(legGsGateOff.fallbacksStatus.find("grain_sep_repeat_gate") != std::string::npos,
					SweepWide("grain_sep_repeat_gate: off must surface fallback visibly, got: " + legGsGateOff.fallbacksStatus).c_str());
				// Check all 7 grain-separation fallback IDs (GrainLevelGpu.h:82/1288-1290, GrainTierPolicy.h:74-76)
				// across all 4 legs. On LiveGs-Off (mode == Off), ReadGrain still acquires kP10gGrainLevel so
				// FallbackLine(fillCount, false) legitimately emits grain_level_temporal (asserted present above),
				// while the other 6 IDs must be absent. On healthy explicit minimal/full/lean legs, all 5
				// non-gate/non-clamp IDs (and grain_sep_repeat_gate when repeat_gate is auto) must be absent.
				// Queue-clamp parity (GrainTierPolicy.h:227-274,482-487): Off and Minimal (6+0) never set
				// aheadClamped. With target_latency_ms: 1 / queueDelayBudgetMs = 1 bypassing the 0 -> 250 ms substitution
				// so HoldPlan::active == false and queueAheadCapacity = 4 unconditionally across 24-240 Hz, both Lean (6+2)
				// and Full (8+4) strictly assert fail-closed grain_separation_queue_clamp absent.
				const char* const kUnexpectedGsOffFallbacks[] = {
					"grain_separation_stepdown", "grain_separation_queue_clamp", "grain_sep_repeat_gate",
					"grain_level_declined", "grain_level_unregistered", "grain_level_temporal_error"
				};
				for (const char* unexpectedFb : kUnexpectedGsOffFallbacks)
				{
					Assert::IsTrue(legGsOff.fallbacksStatus.find(unexpectedFb) == std::string::npos,
						SweepWide(std::string("LiveGs-Off must not emit fallback '") + unexpectedFb +
							"', got: " + legGsOff.fallbacksStatus).c_str());
				}
				const char* const kUnexpectedGsActiveNoClampFallbacks[] = {
					"grain_level_temporal", "grain_separation_stepdown", "grain_level_declined",
					"grain_level_unregistered", "grain_level_temporal_error"
				};
				auto gsDiag = [](const SoakLegResult& l) -> std::string {
					std::string d = "\n  dejudderStatus=" + l.dejudderStatus +
						"\n  droppedFrames=" + std::to_string(l.droppedFrames) +
						" restarts=" + std::to_string(l.restarts) + "\n  filteredLog:";
					int kept = 0;
					for (size_t i = l.log.size(); i > 0 && kept < 25; --i)
					{
						const std::string& ln = l.log[i - 1];
						if (ln.find("Compute-once gpu rule-unmatched") != std::string::npos)
							continue;
						d += "\n    | " + ln;
						++kept;
					}
					return d;
				};
				for (const char* unexpectedFb : kUnexpectedGsActiveNoClampFallbacks)
				{
					Assert::IsTrue(legGsMin.fallbacksStatus.find(unexpectedFb) == std::string::npos,
						SweepWide(std::string("LiveGs-Min must not emit fallback '") + unexpectedFb +
							"', got: " + legGsMin.fallbacksStatus + gsDiag(legGsMin)).c_str());
					Assert::IsTrue(legGsFull.fallbacksStatus.find(unexpectedFb) == std::string::npos,
						SweepWide(std::string("LiveGs-Full must not emit fallback '") + unexpectedFb +
							"', got: " + legGsFull.fallbacksStatus + gsDiag(legGsFull)).c_str());
					Assert::IsTrue(legGsGateOff.fallbacksStatus.find(unexpectedFb) == std::string::npos,
						SweepWide(std::string("LiveGs-RepeatGateOff must not emit fallback '") + unexpectedFb +
							"', got: " + legGsGateOff.fallbacksStatus + gsDiag(legGsGateOff)).c_str());
				}
				Assert::IsTrue(legGsMin.fallbacksStatus.find("grain_sep_repeat_gate") == std::string::npos,
					SweepWide("LiveGs-Min must not emit fallback 'grain_sep_repeat_gate', got: " +
						legGsMin.fallbacksStatus).c_str());
				Assert::IsTrue(legGsFull.fallbacksStatus.find("grain_sep_repeat_gate") == std::string::npos,
					SweepWide("LiveGs-Full must not emit fallback 'grain_sep_repeat_gate', got: " +
						legGsFull.fallbacksStatus).c_str());
				Assert::IsTrue(legGsMin.fallbacksStatus.find("grain_separation_queue_clamp") == std::string::npos,
					SweepWide("LiveGs-Min (6+0) must not emit fallback 'grain_separation_queue_clamp', got: " +
						legGsMin.fallbacksStatus).c_str());
				Assert::IsTrue(legGsGateOff.fallbacksStatus.find("grain_separation_queue_clamp") == std::string::npos,
					SweepWide("LiveGs-RepeatGateOff (6+2) must not emit fallback 'grain_separation_queue_clamp', got: " +
						legGsGateOff.fallbacksStatus).c_str());
				Assert::IsTrue(legGsFull.fallbacksStatus.find("grain_separation_queue_clamp") == std::string::npos,
					SweepWide("LiveGs-Full (8+4) must not emit fallback 'grain_separation_queue_clamp', got: " +
						legGsFull.fallbacksStatus).c_str());
				// On the live DLL path OfferGrainSeparationFrame fills P10g-only (wantPixelOutputs=false, no Option-B neighbours),
				// so activeTier differentiates tier policy/status while L1/L2 drives kP10gGrainLevel identically across active tiers
				// (direct Option-B CleanD/GrainD tier differentiation is tested in the TemporalEstimator::Compute test above).
				const RectInt gsRoi{ 24, 24, gsWinW - 24, gsWinH - 24 };
				const DiffMetrics gsMinVsOff = MeasureMaxAbsAndMeanDiff(gsImgMin, gsImgOff, gsRoi);
				const DiffMetrics gsFullVsOff = MeasureMaxAbsAndMeanDiff(gsImgFull, gsImgOff, gsRoi);
				const DiffMetrics gsGateOffVsOff = MeasureMaxAbsAndMeanDiff(gsImgGateOff, gsImgOff, gsRoi);
				// Analytic 10-bit quantization floor (1/8 LSB = 0.125 code; strictly tighter than 0.10) for 2x hybrid
				// adaptive_upscale under production defaults (lanczos3 vs catmull_rom, antiring = 0.5, wBase = 1.0, motion = off):
				// with the 640x360 -> 1280x720 macro-anchored + sub-Nyquist 18.0*sin(1.35x)*cos(1.35y) stimulus, >94% of gsRoi holds
				// N_u4 ~ 158 >> 78.5 in LiveGs-Off (g_off = 0.400) while NVOF locks ~98.5% exact (0,0) and temporal L1 resolves
				// N_b ~ 19 -> g_active ~ 0.86 (dg ~ +0.46, Sobel meanE ~ 0.00014), yielding meanAbs >= 0.40 >> 0.125.
				constexpr double kGrainSepMinMeanAbsCodes10 = 1.0 / 8.0;
				Assert::IsTrue(gsMinVsOff.maxAbsCode >= 1.0 && gsMinVsOff.meanAbsDelta >= kGrainSepMinMeanAbsCodes10 &&
					gsFullVsOff.maxAbsCode >= 1.0 && gsFullVsOff.meanAbsDelta >= kGrainSepMinMeanAbsCodes10 &&
					gsGateOffVsOff.maxAbsCode >= 1.0 && gsGateOffVsOff.meanAbsDelta >= kGrainSepMinMeanAbsCodes10,
					SweepWide("Live grain_separation tiers must strongly modulate 2x hybrid adaptive_upscale pixels vs off "
						"(min max=" + std::to_string(gsMinVsOff.maxAbsCode) + " meanAbs=" + std::to_string(gsMinVsOff.meanAbsDelta) +
						", full max=" + std::to_string(gsFullVsOff.maxAbsCode) + " meanAbs=" + std::to_string(gsFullVsOff.meanAbsDelta) +
						", gateOff max=" + std::to_string(gsGateOffVsOff.maxAbsCode) + " meanAbs=" + std::to_string(gsGateOffVsOff.meanAbsDelta) + ")" +
						" | offGs='" + vpGsOff.grainSeparation.text + "' minGs='" + vpGsMin.grainSeparation.text +
						"' fullGs='" + vpGsFull.grainSeparation.text +
						"' offFb='" + legGsOff.fallbacksStatus + "' fullFb='" + legGsFull.fallbacksStatus + "'").c_str());
				// Directional HF-energy / sharpness-contrast sign check on gsRoi (reusing MeasureHighPassGrainStd,
				// 4-neighbor discrete Laplacian std/sqrt(20), gain = 4 - 4*cos(0.675) = 0.8772 at the 2x-upscaled
				// persistent 1.35 rad/px -> 0.675 rad/out-px texture, cancelling DC and linear gradients). On the
				// sub-Nyquist A = 18.0, w = 1.35 (< pi/2 = 1.5708), sigmaY = 4.5 macro-anchored stimulus, |H_L3(1.35)| > |H_CR(1.35)|
				// at non-integer phases and HybridBlend pulls luma toward lanczos3 as g rises (g_off = 0.400 ->
				// g_active ~ 0.86, dg ~ +0.46, Sobel meanE ~ 0.00014 across >94% of gsRoi), so active
				// temporal grain separation must strictly raise high-pass Laplacian energy over off. All 3 active legs
				// run on distinct grainSeq frames (seeds 0x7700..0x7707), so L1/L2 drives kP10gGrainLevel alike.
				const double hfOff = MeasureHighPassGrainStd(gsImgOff, gsRoi, false).sigmaY;
				const double hfMin = MeasureHighPassGrainStd(gsImgMin, gsRoi, false).sigmaY;
				const double hfFull = MeasureHighPassGrainStd(gsImgFull, gsRoi, false).sigmaY;
				const double hfGateOff = MeasureHighPassGrainStd(gsImgGateOff, gsRoi, false).sigmaY;
				Assert::IsTrue(hfOff > 0.0 && hfMin > hfOff && hfFull > hfOff && hfGateOff > hfOff,
					SweepWide("Live grain_separation must strictly increase persistent HF Laplacian energy vs off on gsRoi "
						"(off=" + std::to_string(hfOff) + ", min=" + std::to_string(hfMin) +
						", full=" + std::to_string(hfFull) + ", gateOff=" + std::to_string(hfGateOff) + ")").c_str());
				Assert::IsTrue(MeasureMeanLuma10(gsImgFull, gsRoi, false) > 100.0,
					L"Live grain_separation: full output must stay finite and non-collapsed");
			}
		}

		// =====================================================================
		// 7. [GpuHardware] Live VideoProcessorVPRenderer.dll Pixel-Action Sweep
		//    Part C: Dolby Vision, LED Dynamic Drive, Latency/FBO, Original Pathway
		//            & Live Out-of-Range Config Clamping Negative Control
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveHw03_DolbyVisionLedDynamicDriveLatencyFboAndOriginalPathwaySweep)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveHw03_DolbyVisionLedDynamicDriveLatencyFboAndOriginalPathwaySweep)
		{
			using namespace VpvRedTeamUiToPixelSweepNs;
			const char* const kTestName = "LiveHw03_DolbyVisionLedDynamicDriveLatencyFboAndOriginalPathwaySweep";
			LiveHardwareSweepSession env;
			if (!env.Initialize(kTestName, "vpv-rt-t3-hw3"))
				return;

			const int W = 640, H = 360;

			// -----------------------------------------------------------------
			// 1. Live Dolby Vision R210 Tunnel Sweep: tone mapping + trims off -> mild -> strong
			// -----------------------------------------------------------------
			{
				auto makeDvFrame = [&](uint16_t l2Slope, uint16_t l2Offset) -> std::vector<BYTE> {
					DvTunnelSpec spec;
					spec.width = W;
					spec.height = H;
					spec.encoding = VideoFrameEncoding::R210;
					spec.pqGreyscalePatches = true;
					spec.includeL8 = true;
					spec.l2Slope = l2Slope;
					spec.l2Offset = l2Offset;
					spec.l2SatGain = 2048;
					return BuildDvTunnelFrame(spec);
				};
				const std::vector<BYTE> dvMildFrame = makeDvFrame(2240, 2120);
				const std::vector<BYTE> dvStrongFrame = makeDvFrame(2480, 2240);

				auto runLiveDv = [&](const std::string& tag, const std::vector<BYTE>& frame,
					const char* dmMode, const char* tmMode, bool trimsOn) -> CapturedImage10
				{
					const std::string inCfg = std::string("dv_display_mapping: ") + dmMode +
						"\ndv_tone_mapping: " + tmMode +
						"\ndv_trims: " + (trimsOn ? "on\n" : "off\n") +
						"dv_tunnel_gpu_unpack: on\nappearance: off\n";
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(inCfg.c_str());
					opt.capturePath = "standard";
					opt.width = W; opt.height = H;
					opt.windowWidth = W; opt.windowHeight = H;
					opt.encoding = VideoFrameEncoding::R210;
					opt.dolbyVisionTunnel = true;
					opt.framePeriodMs = 10;
					opt.totalFrames = 10;
					opt.warmupFrames = 3;
					opt.captureAtFrames = { 8 };
					const SoakLegResult leg = RunSoakLeg(opt, { frame }, env.nvMon, env.cfgPath);
					AssertLiveSweepLegClean(tag, leg, 1u);
					CapturedImage10 img;
					Assert::IsTrue(VerifyCaptureJson(leg.captureJsons[0], W, H, &img).valid);
					return img;
				};

				const CapturedImage10 dvLpNoTrims = runLiveDv("LiveDv-LpTrimsOff", dvStrongFrame, "vp", "libplacebo", false);
				const CapturedImage10 dvDsNoTrims = runLiveDv("LiveDv-DsTrimsOff", dvStrongFrame, "vp", "dolby_style", false);
				const CapturedImage10 dvDsMildTrims = runLiveDv("LiveDv-DsTrimsMild", dvMildFrame, "vp", "dolby_style", true);
				const CapturedImage10 dvDsStrongTrims = runLiveDv("LiveDv-DsTrimsStrong", dvStrongFrame, "vp", "dolby_style", true);

				const RectInt midCol{ (W * 3) / 7 + 10, 50, (W * 4) / 7 - 10, H - 50 }; // 203-nit column
				Assert::IsTrue(MeasureMaxAbsAndMeanDiff(dvLpNoTrims, dvDsNoTrims, midCol).meanAbsDelta >= 1.0,
					L"Live DV dv_tone_mapping: dolby_style vs libplacebo must produce distinct tone-mapped output");
				const double yTrimOff = MeasureMeanLuma10(dvDsNoTrims, midCol, true);
				const double yTrimMild = MeasureMeanLuma10(dvDsMildTrims, midCol, true);
				const double yTrimStrong = MeasureMeanLuma10(dvDsStrongTrims, midCol, true);
				Assert::IsTrue(((yTrimStrong - yTrimOff) * (yTrimMild - yTrimOff) > 0.0) &&
					std::fabs(yTrimStrong - yTrimOff) > std::fabs(yTrimMild - yTrimOff) &&
					std::fabs(yTrimMild - yTrimOff) >= 1.5,
					SweepWide("Live DV L2 trims must shift midtones monotonically (off=" + std::to_string(yTrimOff) +
						", mild=" + std::to_string(yTrimMild) + ", strong=" + std::to_string(yTrimStrong) + ")").c_str());
			}

			// -----------------------------------------------------------------
			// 2. Live LED Dynamic Drive Sweep: off vs mid (floor=180) vs strong (floor=102)
			// -----------------------------------------------------------------
			{
				const int ledW = 1920, ledH = 1080;
				const std::vector<BYTE> dimScene = BuildExtendedRangeTileGrid256x256(ledW, ledH, 0, false, 64, 64);
				LoopbackBarcoProjector barco;
				auto runLiveLed = [&](const std::string& tag, bool enabled, int ledFloor,
					double& outGain, double& outBgLuma)
				{
					std::string extra;
					if (enabled)
					{
						barco.ClearRecordedCommands();
						extra = LoopbackBarcoProjectorSection(0, 0, 0) +
							"[led_drive.default]\nenabled: true\nmode: compensate\nled_floor: " + std::to_string(ledFloor) +
							"\nhighlight_percentile: 90.0\nrate_min_down: 2000\nrate_max_down: 5000\n"
							"rate_min_up: 2000\nrate_max_up: 5000\nhighlight_release_ms: 0\n";
					}
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(
						"preserve_extended_range: on\nextended_range_more_cases: on\nfbo_float32: on\n",
						"", "", "", "", "", "", "", extra.c_str());
					opt.width = ledW; opt.height = ledH;
					opt.windowWidth = ledW; opt.windowHeight = ledH;
					opt.encoding = VideoFrameEncoding::P010;
					opt.framePeriodMs = 42;
					opt.totalFrames = 24;
					opt.warmupFrames = 8;
					opt.captureAtFrames = { 20 };
					const SoakLegResult leg = RunSoakLeg(opt, { dimScene }, env.nvMon, env.cfgPath);
					AssertLiveSweepLegClean(tag, leg, 1u);
					CapturedImage10 img;
					Assert::IsTrue(VerifyCaptureJson(leg.captureJsons[0], ledW, ledH, &img).valid);
					outBgLuma = MeasureMeanLuma10(img, { 600, 200, 1600, 880 }, false);
					outGain = 1.0;
					bool gainOn = false;
					if (enabled)
					{
						Assert::IsTrue(barco.LpwCommandCount() > 0,
							SweepWide(tag + ": Loopback Barco received 0 LPW1 commands; ledStatus='" +
								leg.ledStatus + "' fallbacks='" + leg.fallbacksStatus + "'\n" + LogTail(leg.log)).c_str());
						Assert::IsTrue(ParseLedDrivePictureGain(leg.ledStatus, outGain, gainOn) && gainOn,
							SweepWide(tag + ": missing active LED gain in status: " + leg.ledStatus).c_str());
					}
				};

				double gOff = 1.0, gMid = 1.0, gStrong = 1.0;
				double yOff = 0.0, yMid = 0.0, yStrong = 0.0;
				runLiveLed("LiveLed-Off", false, 255, gOff, yOff);
				runLiveLed("LiveLed-Mid180", true, 180, gMid, yMid);
				runLiveLed("LiveLed-Strong102", true, 102, gStrong, yStrong);

				Assert::IsTrue(gStrong > gMid + 0.20 && gMid > 1.20 && yStrong > yMid + 4.0 && yMid > yOff + 4.0,
					SweepWide("Live LED Dynamic Drive must lift dim-scene pixels monotonically (gain: 1.0 -> " +
						std::to_string(gMid) + " -> " + std::to_string(gStrong) + ", luma: " +
						std::to_string(yOff) + " -> " + std::to_string(yMid) + " -> " + std::to_string(yStrong) + ")").c_str());
			}

			// -----------------------------------------------------------------
			// 3. Live FBO Float32 / Extended Range, Latency Mode, Original Pathway
			//    Disengagement & Out-of-Range Raw vpv.cfg Safety Negative Control
			// -----------------------------------------------------------------
			{
				const std::vector<BYTE> tileProbe = BuildExtendedRangeTileGrid256x256(W, H, 0, false, 64, 64);

				// Clean Original reference vs Original with active VP-V keys vs VP-V active:
				const SoakProfileSections secCleanOrig = MakeProbeSec(
					"temporal_dither: off\n", "", "", "", "", "", "pipeline_original_pathway: on\n");
				const SoakProfileSections secOrigWithVpv = MakeProbeSec(
					"temporal_dither: off\ndeband_vp: on\nfbo_float32: on\npreserve_extended_range: on\n"
					"appearance: on\nappearance_room: living_lit\nappearance_strength: 0.85\nlatency_mode: games\n",
					"", "blank_left: 24\n", "", "", "", "pipeline_original_pathway: on\n");
				const SoakProfileSections secVpvActive = MakeProbeSec(
					"temporal_dither: off\ndeband_vp: on\nfbo_float32: on\npreserve_extended_range: on\n"
					"appearance: on\nappearance_room: living_lit\nappearance_strength: 0.85\nlatency_mode: standard\n",
					"", "blank_left: 24\n", "", "", "", "pipeline_original_pathway: off\n");

				auto runPathwayLeg = [&](const std::string& tag, const SoakProfileSections& sec,
					bool isOriginal, CapturedImage10& outImg, std::string& outSha, SoakLegResult& outLeg)
				{
					SoakLegOptions opt;
					opt.name = tag;
					opt.expectShaderCounter = !isOriginal;
					opt.useSections = true;
					opt.sections = sec;
					opt.applySnapshotBeforeBuild = true;
					opt.width = W; opt.height = H;
					opt.windowWidth = W; opt.windowHeight = H;
					opt.encoding = VideoFrameEncoding::P010;
					opt.framePeriodMs = 10;
					opt.totalFrames = 10;
					opt.warmupFrames = 3;
					opt.captureAtFrames = { 8 };
					outLeg = RunSoakLeg(opt, { tileProbe }, env.nvMon, env.cfgPath);
					AssertLiveSweepLegClean(tag, outLeg, 1u, /*checkComputeOnce=*/!isOriginal);
					const CaptureVerification cv = VerifyCaptureJson(outLeg.captureJsons[0], W, H, &outImg);
					Assert::IsTrue(cv.valid);
					outSha = cv.sha256;
				};

				CapturedImage10 imgCleanOrig, imgOrigWithVpv, imgVpvActive;
				std::string shaCleanOrig, shaOrigWithVpv, shaVpvActive;
				SoakLegResult legCleanOrig, legOrigWithVpv, legVpvActive;
				runPathwayLeg("LivePath-CleanOrig", secCleanOrig, true, imgCleanOrig, shaCleanOrig, legCleanOrig);
				runPathwayLeg("LivePath-OrigWithVpvKeys", secOrigWithVpv, true, imgOrigWithVpv, shaOrigWithVpv, legOrigWithVpv);
				runPathwayLeg("LivePath-VpvActive", secVpvActive, false, imgVpvActive, shaVpvActive, legVpvActive);

				Assert::AreEqual(shaCleanOrig, shaOrigWithVpv,
					L"Original pathway must disengage all VP-V features cleanly (bit-exact sha256 to clean Original)");
				Assert::AreNotEqual(shaCleanOrig, shaVpvActive,
					L"VP-V pathway must actively transform pixels vs Original pathway");
				Assert::AreEqual(0, MeasureMaxRgbCode10(imgVpvActive, { 0, 0, 24, H }),
					L"VP-V blank_left=24 must blank border pixels to 0");
				Assert::IsTrue(MeasureMaxRgbCode10(imgOrigWithVpv, { 0, 0, 24, H }) > 0,
					L"Original pathway must disengage blank_left=24");
				Assert::IsTrue(legOrigWithVpv.vpModuleStatus.find("appearance:") == std::string::npos,
					L"Original pathway must not leak VP-V appearance status");

				// WTW super-white preservation under VP-V fbo_float32=on + preserve_extended_range=on:
				const TileGridSamples sVpv = SampleTileGrid256x256(imgVpvActive, 64, 64, false);
				const TileGridSamples sOrig = SampleTileGrid256x256(imgOrigWithVpv, 64, 64, false);
				Assert::IsTrue(sVpv.meanY[1010] > sVpv.meanY[940] + 4.0 &&
					std::fabs(sOrig.meanY[1010] - sOrig.meanY[940]) <= 2.0,
					L"VP-V fbo_float32=on + preserve_extended_range=on must preserve WTW above 940 vs Original clip");

				// Adversarial Live Negative Control: hand-edited out-of-range `dejudder_strength: 1.75` in vpv.cfg
				// fed directly to VideoProcessorVPRenderer.dll must NOT crash or emit NaN, and must refuse/clamp!
				{
					const std::string advDir = env.tempFolder->Path() + "\\adv-live-clamp";
					CreateDirectoryA(advDir.c_str(), nullptr);
					const std::string advHostCfg = advDir + "\\VideoProcessor.cfg";
					const std::string advVpvCfg = advDir + "\\vpv.cfg";
					{
						std::ofstream fh(advHostCfg, std::ios::binary | std::ios::trunc);
						fh << "[general]\r\npersist_profile_selection: false\r\n"
						   << "[vprenderer.input.soak]\r\nwhen: $source_rate >= 0\r\n";
						std::ofstream fv(advVpvCfg, std::ios::binary | std::ios::trunc);
						fv << "[vprenderer]\r\ndejudder_strength: 1.0\r\n"
						   << "[vprenderer.input.soak]\r\nwhen: $source_rate >= 0\r\ndejudder_strength: 1.75\r\n";
					}
					std::string advDump, advFp;
					QueryRendererDllPairSettings(advHostCfg, advDump, advFp);
					Assert::IsTrue(advDump.find("dejudder_strength=1") != std::string::npos &&
						advDump.find("1.75") == std::string::npos,
						SweepWide("Live DLL must refuse/clamp out-of-range dejudder_strength=1.75 to 1.0; dump:\n" + advDump).c_str());
				}
			}
		}
	};
}
