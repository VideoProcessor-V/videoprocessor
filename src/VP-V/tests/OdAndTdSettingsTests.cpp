// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Independent Red-Team MSTest Unit + Live GPU (WARP) Regression Suite for OD-01..OD-12 & TD Settings Hardening:
//   1. OD-05 = B: Vpv::ApplyPolicy::IsVpvRendererRebuildKey contract + IsVpvRestartKey isolation.
//   2. OD-10 = B: RetiredSettings::FindVpvGeneralKey contract + FindVpvKey isolation.
//   3. TD-Bug 8:  td_limit_kappa (& td_h_band_top_sigma) schema/parser parity + FormatTdCtrlIStatus classic locale.
//   4. TD-Bug 5:  TdHostConnection::EpochSignature sensitivity to td_stats_pooling (band_shrink / legacy_1x1 / two_frame_same_role).
//   5. TD-Bug 4:  TdHostConnection::RebuildStatusString stepped-down tier + 8x8 coding grid vs P_B status honesty.
//   6. TD-Bug 6:  TdHostConnection::HasTemporalDetailSlotOff & pipeline_slots_off = repair.temporal_detail.
//   7. TD-Bug 10: VpStatusText::BundleRendererSettings & StatusExtension::Bundle include temporal_detail.
//   8. TD-Bug 1:  CPU TdV2ReferenceEngine::SetConfig stale anchor & sameRoleStats reset +
//                 GPU (WARP) TdHostConnection live-reload td_anchored_carry = off -> on re-reserves ScratchArena
//                 with zero GpuScratchShortage (with direct in-test negative control proving stale arena fails).
//
// C++14 clean. Every test carries an explicit in-test negative control.

#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <VP-V/core/OverloadOrder.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/StatusText.h>
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/modules/control/config/VpvApplyPolicy.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSchemaKeys.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/diagnostics/StatusExtension.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/host/tests/TdHostTestSupport.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Settings.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace OdAndTdSettingsTestsNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	namespace
	{
		std::string NarrowAscii(const std::wstring& wide)
		{
			std::string out;
			out.reserve(wide.size());
			for (size_t i = 0; i < wide.size(); ++i)
				out.push_back(static_cast<char>(wide[i] & 0xFF));
			return out;
		}

		bool LoadIni(const VpvTestSupport::ScopedTempDir& dir,
			const std::string& iniText,
			ConfigFile& outCfg,
			const char* filename = "vpv.cfg")
		{
			const std::string fullPath = dir.path + "\\" + filename;
			{
				std::ofstream out(fullPath.c_str(), std::ios::binary | std::ios::trunc);
				if (!out.is_open())
					return false;
				out.write(iniText.data(), static_cast<std::streamsize>(iniText.size()));
			}
			return outCfg.Load(fullPath, ConfigFile::ReadPolicy::Fresh) && outCfg.GetWarnings().empty();
		}

		struct OverloadDemand : public TdHostTestSupport::RecordingDemand
		{
			bool hasOverload = false;
			VpSkeleton::OverloadState overloadState;

			const VpSkeleton::OverloadState* OverloadStateOf(const void*) const override
			{
				return hasOverload ? &overloadState : nullptr;
			}
		};

		TdV2Plane MakeWavePlane(int w, int h, double base, double amp, double freqX, double freqY, double phase)
		{
			TdV2Plane p(w, h, base);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const double v = base +
						amp * std::sin(freqX * static_cast<double>(x) + phase) *
						std::cos(freqY * static_cast<double>(y) - 0.5 * phase);
					p.at(x, y) = (std::max)(64.0, (std::min)(940.0, v));
				}
			}
			return p;
		}

		TdV2Plane MakeBoxBlurredPlane(const TdV2Plane& src, int radius)
		{
			TdV2Plane dst(src.w, src.h, 0.0);
			for (int y = 0; y < src.h; ++y)
			{
				for (int x = 0; x < src.w; ++x)
				{
					double sum = 0.0;
					int cnt = 0;
					for (int dy = -radius; dy <= radius; ++dy)
					{
						for (int dx = -radius; dx <= radius; ++dx)
						{
							const int nx = (std::max)(0, (std::min)(src.w - 1, x + dx));
							const int ny = (std::max)(0, (std::min)(src.h - 1, y + dy));
							sum += src.at(nx, ny);
							++cnt;
						}
					}
					dst.at(x, y) = sum / static_cast<double>(cnt);
				}
			}
			return dst;
		}

		struct WarpGpuFixture
		{
			struct LogOwner
			{
				pl_log h = nullptr;
				~LogOwner() { if (h) pl_log_destroy(&h); }
			};
			struct D3d11Owner
			{
				pl_d3d11 h = nullptr;
				~D3d11Owner() { if (h) ::vpv::tests::DetachCacheAndDestroyD3d11(&h); }
			};
			struct DispatchOwner
			{
				pl_dispatch h = nullptr;
				~DispatchOwner() { if (h) pl_dispatch_destroy(&h); }
			};

			std::string capturedLog;
			LogOwner logOwner;
			D3d11Owner d3d11Owner;
			DispatchOwner dispatchOwner;
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;

			static void LogCb(void* priv, enum pl_log_level level, const char* msg)
			{
				auto* out = static_cast<std::string*>(priv);
				if (out && msg && level <= PL_LOG_WARN)
				{
					if (std::strstr(msg, "Spent ") != nullptr && std::strstr(msg, "(slow!)") != nullptr)
						return;
					out->append(msg);
					out->push_back('\n');
				}
			}

			WarpGpuFixture()
			{
				pl_log_params lp = pl_log_default_params;
				lp.log_level = PL_LOG_WARN;
				lp.log_cb = &LogCb;
				lp.log_priv = &capturedLog;
				logOwner.h = pl_log_create(PL_API_VER, &lp);
				log = logOwner.h;
				if (!log) return;

				const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
				d3d11Owner.h = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
				d3d11 = d3d11Owner.h;
				if (!d3d11) return;
				gpu = d3d11->gpu;
				if (!gpu) return;

				dispatchOwner.h = pl_dispatch_create(log, gpu);
				dispatch = dispatchOwner.h;
			}

			WarpGpuFixture(const WarpGpuFixture&) = delete;
			WarpGpuFixture& operator=(const WarpGpuFixture&) = delete;

			void AssertReady() const
			{
				Assert::IsNotNull(log, L"pl_log_create failed on WARP");
				Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
				Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
				Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP");
			}

			void AssertCleanLog(const wchar_t* tag) const
			{
				if (!capturedLog.empty())
				{
					const std::wstring w(capturedLog.begin(), capturedLog.end());
					Assert::Fail((std::wstring(tag) + L": unexpected PL_LOG_WARN/ERR: " + w).c_str());
				}
			}
		};

		struct TexOwner
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			explicit TexOwner(pl_gpu g = nullptr) : gpu(g) {}
			~TexOwner() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		};

		template <typename T>
		struct ScopedGpuRelease
		{
			T* obj = nullptr;
			pl_gpu gpu = nullptr;
			~ScopedGpuRelease() { if (obj) obj->Release(gpu); }
		};

		struct FakeVectorEngine : public VpMotion::IVectorEngine
		{
			uint64_t era = 1;
			uint64_t latestSeq = 0;
			std::map<uint64_t, VpMotion::VerifiedField> fields;

			uint64_t LatestVerifiedFieldSeq() const override { return latestSeq; }
			uint64_t FieldEra() const override { return era; }
			bool FieldOf(uint64_t seq, VpMotion::VerifiedField& out) const override
			{
				const auto it = fields.find(seq);
				if (it == fields.end()) return false;
				out = it->second;
				return true;
			}
			float FieldScale() const override { return 1.0f; }
			bool GlobalFromEngine() const override { return false; }
			bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
			bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
			bool FlowIsCpuResident() const override { return false; }
			bool FlowOf(uint64_t, VpMotion::FlowView&) const override { return false; }
			void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
		};

		pl_tex CreateR16Plane(pl_gpu gpu, int w, int h, const std::vector<uint16_t>& u16)
		{
			const pl_fmt fmt = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16);
			Assert::IsNotNull(fmt, L"R16 UNORM unsupported");
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.sampleable = true;
			tp.storable = true;
			tp.host_writable = true;
			tp.host_readable = true;
			tp.initial_data = u16.data();
			pl_tex t = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(t, L"pl_tex_create R16 failed");
			return t;
		}

		pl_tex CreateRg16Plane(pl_gpu gpu, int w, int h, uint16_t cbCode10, uint16_t crCode10)
		{
			const pl_fmt fmt = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
			Assert::IsNotNull(fmt, L"RG16 UNORM unsupported");
			std::vector<uint16_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 2u, 0u);
			for (size_t i = 0; i < static_cast<size_t>(w) * static_cast<size_t>(h); ++i)
			{
				buf[i * 2u + 0u] = static_cast<uint16_t>(cbCode10 << 6);
				buf[i * 2u + 1u] = static_cast<uint16_t>(crCode10 << 6);
			}
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.sampleable = true;
			tp.storable = true;
			tp.host_writable = true;
			tp.host_readable = true;
			tp.initial_data = buf.data();
			pl_tex t = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(t, L"pl_tex_create RG16 failed");
			return t;
		}

		pl_tex CreateRgba32Field(pl_gpu gpu, int gw, int gh, const std::vector<float>& rgba)
		{
			const pl_fmt fmt = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
			Assert::IsNotNull(fmt, L"RGBA32F unsupported");
			pl_tex_params tp{};
			tp.w = gw;
			tp.h = gh;
			tp.format = fmt;
			tp.sampleable = true;
			tp.storable = true;
			tp.host_writable = true;
			tp.host_readable = true;
			tp.initial_data = rgba.data();
			pl_tex t = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(t, L"pl_tex_create RGBA32F failed");
			return t;
		}

		pl_frame MakeP010Frame(pl_tex yTex, pl_tex uvTex, int w, int h)
		{
			pl_frame f{};
			f.num_planes = (uvTex != nullptr) ? 2 : 1;
			f.planes[0].texture = yTex;
			f.planes[0].components = 1;
			f.planes[0].component_mapping[0] = 0;
			if (uvTex != nullptr)
			{
				f.planes[1].texture = uvTex;
				f.planes[1].components = 2;
				f.planes[1].component_mapping[0] = 1;
				f.planes[1].component_mapping[1] = 2;
			}
			f.repr.sys = PL_COLOR_SYSTEM_BT_709;
			f.repr.levels = PL_COLOR_LEVELS_LIMITED;
			f.repr.bits.sample_depth = 16;
			f.repr.bits.color_depth = 10;
			f.repr.bits.bit_shift = 6;
			f.color = pl_color_space_bt709;
			f.crop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
			return f;
		}
	}

	TEST_CLASS(OdAndTdSettingsContractTests)
	{
	public:
		// 1. OD-05 = B: IsVpvRendererRebuildKey contract + IsVpvRestartKey isolation.
		BEGIN_TEST_METHOD_ATTRIBUTE(Od05_IsVpvRendererRebuildKeyContractAndNegativeControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Od05_IsVpvRendererRebuildKeyContractAndNegativeControls)
		{
			const char* rendererSections[] = {
				"vprenderer",
				"vprenderer.default",
				"vprenderer.Cinema",
				"VPRenderer.HDR_Movie",
				"vpvr.display",
				"display",
				"vpv",
				"VPV"
			};
			for (size_t i = 0; i < sizeof(rendererSections) / sizeof(rendererSections[0]); ++i)
			{
				Assert::IsTrue(Vpv::ApplyPolicy::IsVpvRendererRebuildKey(rendererSections[i], "fbo_float32"),
					L"fbo_float32 must be a renderer-rebuild key across all renderer/profile sections");
				Assert::IsTrue(Vpv::ApplyPolicy::IsVpvRendererRebuildKey(rendererSections[i], "FBO_FLOAT32"),
					L"fbo_float32 check must be case-insensitive");
				Assert::IsTrue(Vpv::ApplyPolicy::IsVpvRendererRebuildKey(rendererSections[i], "dejudder_warp_stage"),
					L"dejudder_warp_stage must be a renderer-rebuild key across all renderer/profile sections");
				Assert::IsTrue(Vpv::ApplyPolicy::IsVpvRendererRebuildKey(rendererSections[i], "Dejudder_Warp_Stage"),
					L"dejudder_warp_stage check must be case-insensitive");
			}

			// Negative controls: live-apply keys and unrelated sections return false.
			Assert::IsFalse(Vpv::ApplyPolicy::IsVpvRendererRebuildKey("vprenderer.default", "hdr10_plus"));
			Assert::IsFalse(Vpv::ApplyPolicy::IsVpvRendererRebuildKey("vprenderer.default", "temporal_detail"));
			Assert::IsFalse(Vpv::ApplyPolicy::IsVpvRendererRebuildKey("vprenderer.default", "td_limit_kappa"));
			Assert::IsFalse(Vpv::ApplyPolicy::IsVpvRendererRebuildKey("general", "fbo_float32"));
			Assert::IsFalse(Vpv::ApplyPolicy::IsVpvRendererRebuildKey("led_drive.default", "fbo_float32"));
			Assert::IsFalse(Vpv::ApplyPolicy::IsVpvRendererRebuildKey("general", "dejudder_warp_stage"));
			Assert::IsFalse(Vpv::ApplyPolicy::IsVpvRendererRebuildKey("led_drive.default", "dejudder_warp_stage"));

			// Restart-key separation: IsVpvRestartKey must still return false for fbo_float32 on named profiles.
			Assert::IsFalse(Vpv::ApplyPolicyDetail::IsVpvRestartKey("vprenderer.cinema", "fbo_float32"));
			Assert::IsFalse(Vpv::ApplyPolicyDetail::IsVpvRestartKey("vprenderer.default", "dejudder_warp_stage"));
			Assert::IsTrue(Vpv::ApplyPolicyDetail::IsVpvRestartKey("vpv", "pipeline_original_pathway"),
				L"Sanity control: pipeline_original_pathway remains a restart key");
		}

		// 2. OD-10 = B: RetiredSettings::FindVpvGeneralKey contract + FindVpvKey isolation.
		BEGIN_TEST_METHOD_ATTRIBUTE(Od10_RetiredGeneralKeyContractAndProfileIsolation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Od10_RetiredGeneralKeyContractAndProfileIsolation)
		{
			const RetiredSettings::Key* magewell = RetiredSettings::FindVpvGeneralKey("magewell_recover_faults");
			const RetiredSettings::Key* capDisp = RetiredSettings::FindVpvGeneralKey("capture_display_fixes");
			Assert::IsNotNull(magewell, L"magewell_recover_faults must be registered in FindVpvGeneralKey");
			Assert::IsNotNull(capDisp, L"capture_display_fixes must be registered in FindVpvGeneralKey");
			Assert::IsNotNull(magewell->replacement);
			Assert::IsNotNull(capDisp->replacement);
			Assert::IsTrue(std::strlen(magewell->replacement) > 0u);
			Assert::IsTrue(std::strlen(capDisp->replacement) > 0u);

			const std::string noteMw = RetiredSettings::KeyNote("general", *magewell);
			Assert::IsTrue(noteMw.find("magewell_recover_faults") != std::string::npos);

			// Negative controls: live [general] keys return nullptr; [general] retired keys never leak into FindVpvKey.
			Assert::IsNull(RetiredSettings::FindVpvGeneralKey("file_av_offset_ms"));
			Assert::IsNull(RetiredSettings::FindVpvGeneralKey("renderer"));
			Assert::IsNull(RetiredSettings::FindVpvKey("magewell_recover_faults"),
				L"[general] retired key must not leak into [vprenderer.*] FindVpvKey");
			Assert::IsNull(RetiredSettings::FindVpvKey("capture_display_fixes"),
				L"[general] retired key must not leak into [vprenderer.*] FindVpvKey");
			Assert::IsNotNull(RetiredSettings::FindVpvKey("ambient_adapt"),
				L"Positive profile control: ambient_adapt remains in FindVpvKey");
		}

		// 3. TD-Bug 8: td_limit_kappa schema/parser parity & locale-independent formatting.
		BEGIN_TEST_METHOD_ATTRIBUTE(TdBug8_LimitKappaSchemaParserParityAndClassicLocale)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TdBug8_LimitKappaSchemaParserParityAndClassicLocale)
		{
			const char* rejectedTokens[] = {
				"3/2",
				"0x1.8p+0",
				"0X1.4p+0",
				"1,5",
				"1.5abc",
				"0.5",
				"3.5",
				"-1.0",
				""
			};

			for (size_t i = 0; i < sizeof(rejectedTokens) / sizeof(rejectedTokens[0]); ++i)
			{
				const std::string tok = rejectedTokens[i];
				// Schema must reject.
				const auto schemaVerdict = RendererProfileConfig::ProfileSchemaHooks::Validate("input", "td_limit_kappa", tok);
				Assert::IsTrue(schemaVerdict == RendererProfileConfig::ProfileSchemaHooks::Verdict::Invalid,
					L"VpvSchemaKeys must reject malformed/out-of-range td_limit_kappa token");

				// Full sidecar ValidateVpvConfig must also reject non-empty invalid tokens.
				if (!tok.empty())
				{
					VpvTestSupport::ScopedTempDir dir("vpv-td-kappa-bad");
					ConfigFile cfg;
					Assert::IsTrue(LoadIni(dir, "[vprenderer.default]\ntd_limit_kappa: " + tok + "\n", cfg));
					std::string vpvErr;
					Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(cfg, vpvErr),
						L"ValidateVpvConfig must reject invalid td_limit_kappa token");
				}

				// Runtime parser must reject AND preserve previous valid setting.
				TdV2RuntimeSettings rs;
				rs.limitKappa = 2.25;
				std::string problem;
				Assert::IsFalse(ParseTdV2Settings("td_limit_kappa", tok, rs, problem),
					L"ParseTdV2Settings must reject malformed/out-of-range td_limit_kappa token");
				Assert::IsFalse(problem.empty(), L"ParseTdV2Settings must report diagnostic problem on rejection");
				Assert::AreEqual(2.25, rs.limitKappa, 1e-12,
					L"ParseTdV2Settings must preserve previous limitKappa on rejection");
			}

			// Negative control: valid boundary and interior floats are accepted identically by schema and parser.
			const std::pair<const char*, double> validCases[] = {
				{ "1.0", 1.0 },
				{ "1.75", 1.75 },
				{ "3.0", 3.0 }
			};
			for (size_t i = 0; i < sizeof(validCases) / sizeof(validCases[0]); ++i)
			{
				const std::string tok = validCases[i].first;
				const auto schemaVerdict = RendererProfileConfig::ProfileSchemaHooks::Validate("input", "td_limit_kappa", tok);
				Assert::IsTrue(schemaVerdict == RendererProfileConfig::ProfileSchemaHooks::Verdict::Valid,
					L"VpvSchemaKeys must accept valid td_limit_kappa value");

				VpvTestSupport::ScopedTempDir dir("vpv-td-kappa-ok");
				ConfigFile cfg;
				Assert::IsTrue(LoadIni(dir, "[vprenderer.default]\ntd_limit_kappa: " + tok + "\n", cfg));
				std::string vpvErr;
				Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(cfg, vpvErr),
					L"ValidateVpvConfig must accept valid td_limit_kappa value");

				TdV2RuntimeSettings rs;
				std::string problem;
				Assert::IsTrue(ParseTdV2Settings("td_limit_kappa", tok, rs, problem),
					L"ParseTdV2Settings must accept valid td_limit_kappa value");
				Assert::IsTrue(problem.empty());
				Assert::AreEqual(validCases[i].second, rs.limitKappa, 1e-12);
			}

			// FormatTdCtrlIStatus uses classic '.' decimal separator.
			TdCtrlIStatusInput st;
			st.settings.mode = Mode::On;
			st.settings.limitKappa = 1.75;
			st.wiredToLiveRenderer = true;
			st.picturePassConnected = true;
			const std::string formatted = FormatTdCtrlIStatus(st);
			Assert::IsTrue(formatted.find("kappa=1.8") != std::string::npos,
				L"FormatTdCtrlIStatus must format kappa with classic '.' decimal separator");
			Assert::IsTrue(formatted.find("kappa=1,8") == std::string::npos,
				L"FormatTdCtrlIStatus must never emit locale comma decimal separator");
		}

		// 4. TD-Bug 5: EpochSignature distinguishes band_shrink, legacy_1x1, and two_frame_same_role.
		BEGIN_TEST_METHOD_ATTRIBUTE(TdBug5_EpochSignatureSensitiveToTdStatsPooling)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TdBug5_EpochSignatureSensitiveToTdStatsPooling)
		{
			auto evalSignature = [](const char* poolingToken, uint64_t& outSeq10, uint64_t& outSeq11)
			{
				TdHostTestSupport::RecordingDemand demand;
				TdHostTestSupport::RecordingProducts products;
				products.p15[10u] = TdHostTestSupport::P15Record(10u, QualityPattern::FrameRole::Peak, true);
				products.p15[11u] = TdHostTestSupport::P15Record(11u, QualityPattern::FrameRole::NonReference, true);
				products.p16[10u] = TdHostTestSupport::P16Entry(10u, 2.0, 8.0, 0x1010u);
				products.p16[11u] = TdHostTestSupport::P16Entry(11u, 3.0, 8.0, 0x1111u);

				VpvRenderer::Fields settings;
				settings.temporalDetail = "shadow";
				settings.tdStatsPooling = poolingToken;
				const int hostKey = 0;

				TdHostConnection conn;
				TdHostConnection::Frame f{};
				f.settings = &settings;
				f.host = &hostKey;
				f.seq = 10u;
				f.width = 128;
				f.height = 128;
				f.rebaseFactorX = 1.0;
				f.rebaseFactorY = 1.0;
				f.demand = &demand;
				f.products = &products;
				conn.OnFrame(f);
				outSeq10 = conn.EpochSignature();

				f.seq = 11u;
				conn.OnFrame(f);
				outSeq11 = conn.EpochSignature();
				conn.Release(nullptr);
			};

			uint64_t sigBand10 = 0, sigBand11 = 0;
			uint64_t sigLegacy10 = 0, sigLegacy11 = 0;
			uint64_t sigTwoFrame10 = 0, sigTwoFrame11 = 0;
			evalSignature("band_shrink", sigBand10, sigBand11);
			evalSignature("legacy_1x1", sigLegacy10, sigLegacy11);
			evalSignature("two_frame_same_role", sigTwoFrame10, sigTwoFrame11);

			Assert::AreNotEqual(sigBand10, sigLegacy10,
				L"TD-Bug 5: band_shrink vs legacy_1x1 must produce distinct EpochSignature values");
			Assert::AreNotEqual(sigBand10, sigTwoFrame10,
				L"TD-Bug 5: band_shrink vs two_frame_same_role must produce distinct EpochSignature values");
			Assert::AreNotEqual(sigLegacy10, sigTwoFrame10,
				L"TD-Bug 5: legacy_1x1 vs two_frame_same_role must produce distinct EpochSignature values");

			// Negative control: identical settings at next sequence step preserve EpochSignature.
			Assert::AreEqual(sigBand10, sigBand11,
				L"TD-Bug 5 negative control: identical settings across consecutive frames must keep EpochSignature unchanged");
			Assert::AreEqual(sigLegacy10, sigLegacy11);
			Assert::AreEqual(sigTwoFrame10, sigTwoFrame11);
		}

		// 5. TD-Bug 4: RebuildStatusString reflects stepped-down effectiveTier_ & 8x8 coding grid vs P_B.
		BEGIN_TEST_METHOD_ATTRIBUTE(TdBug4_StatusStringReflectsSteppedDownTierAnd8x8GridWithoutPb)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TdBug4_StatusStringReflectsSteppedDownTierAnd8x8GridWithoutPb)
		{
			OverloadDemand demand;
			TdHostTestSupport::RecordingProducts products;
			products.p15[20u] = TdHostTestSupport::P15Record(20u, QualityPattern::FrameRole::Peak, true);
			products.p15[21u] = TdHostTestSupport::P15Record(21u, QualityPattern::FrameRole::NonReference, true);
			products.p15[22u] = TdHostTestSupport::P15Record(22u, QualityPattern::FrameRole::NonReference, true);
			// P16 with dominantPeriod = 8.0 -> codingGrid 8x8 detected (no P_B).
			products.p16[20u] = TdHostTestSupport::P16Entry(20u, 3.0, 8.0, 0x2020u);
			products.p16[21u] = TdHostTestSupport::P16Entry(21u, 3.0, 8.0, 0x2121u);
			// P16 with dominantPeriod = 0.0 -> transform unknown negative control on frame 22.
			products.p16[22u] = TdHostTestSupport::P16Entry(22u, 3.0, 0.0, 0x2222u);

			VpvRenderer::Fields settings;
			settings.temporalDetail = "on";
			const int hostKey = 0;

			TdHostConnection conn;
			TdHostConnection::Frame f{};
			f.settings = &settings;
			f.host = &hostKey;
			f.width = 128;
			f.height = 128;
			f.demand = &demand;
			f.products = &products;

			// Full tier + 8x8 P16 grid (no P_B).
			f.seq = 20u;
			conn.OnFrame(f);
			Assert::IsTrue(conn.EffectiveTier() == TdTier::Full);
			Assert::IsTrue(conn.StatusLine().find("tier=full (tier 3)") != std::string::npos,
				L"Full tier baseline must report tier=full (tier 3)");
			Assert::IsTrue(conn.StatusLine().find("8x8 grid, no P_B") != std::string::npos,
				L"TD-Bug 4: TdHostConnection with 8x8 P16 grid must report '8x8 grid, no P_B'");
			Assert::IsTrue(conn.StatusLine().find("transform unknown") == std::string::npos,
				L"TD-Bug 4: 8x8 P16 grid must NOT report 'transform unknown'");

			// Stepped down to ReducedAnchor.
			demand.hasOverload = true;
			demand.overloadState = VpSkeleton::OverloadState{};
			demand.overloadState.step = VpSkeleton::OverloadStep::TdStepDown;
			demand.overloadState.tdTier = static_cast<uint8_t>(TdTier::ReducedAnchor);
			f.seq = 21u;
			conn.OnFrame(f);
			Assert::IsTrue(conn.EffectiveTier() == TdTier::ReducedAnchor);
			Assert::IsTrue(conn.StatusLine().find("tier=reduced anchor (tier 2)") != std::string::npos,
				L"TD-Bug 4: stepped-down ReducedAnchor must report tier=reduced anchor (tier 2)");
			Assert::IsTrue(conn.StatusLine().find("tier=full") == std::string::npos,
				L"TD-Bug 4: stepped-down ReducedAnchor must NOT print tier=full");

			// F25 (AUDIT-3-8-A §5 granted): forced FeatureOff + tier 0 clamps to LocalPeaksOnly (tier 1); "transform unknown" stays.
			demand.overloadState.step = VpSkeleton::OverloadStep::FeatureOff;
			demand.overloadState.tdTier = static_cast<uint8_t>(TdTier::OffBudget);
			f.seq = 22u;
			conn.OnFrame(f);
			Assert::IsTrue(conn.EffectiveTier() == TdTier::LocalPeaksOnly);
			Assert::IsTrue(conn.StatusLine().find("tier=local peaks only (tier 1)") != std::string::npos,
				L"F25: forced FeatureOff + 0 clamps to tier=local peaks only (tier 1)");
			Assert::IsTrue(conn.StatusLine().find("tier=full") == std::string::npos,
				L"F25: clamped tier 1 must NOT print tier=full");
			Assert::IsTrue(conn.StatusLine().find("transform unknown") != std::string::npos,
				L"TD-Bug 4 negative control: unknown period P16 must still report 'transform unknown'");
			conn.Release(nullptr);

			// Direct FormatTdCtrlIStatus unit contract (3 combinations).
			TdCtrlIStatusInput stGridNoPb;
			stGridNoPb.settings.mode = Mode::On;
			stGridNoPb.wiredToLiveRenderer = true;
			stGridNoPb.transformIdentified8x8 = true;
			stGridNoPb.hasCodecModelPb = false;
			const std::string lineGridNoPb = FormatTdCtrlIStatus(stGridNoPb);
			Assert::IsTrue(lineGridNoPb.find("8x8 grid, no P_B") != std::string::npos);
			Assert::IsTrue(lineGridNoPb.find("inactive: no P_B") != std::string::npos);
			Assert::IsTrue(lineGridNoPb.find("transform unknown") == std::string::npos);

			TdCtrlIStatusInput stUnknown = stGridNoPb;
			stUnknown.transformIdentified8x8 = false;
			const std::string lineUnknown = FormatTdCtrlIStatus(stUnknown);
			Assert::IsTrue(lineUnknown.find("transform unknown") != std::string::npos,
				L"Negative control: (false, false) must report 'transform unknown'");
			Assert::IsTrue(lineUnknown.find("8x8 grid, no P_B") == std::string::npos);

			TdCtrlIStatusInput stCellActive = stGridNoPb;
			stCellActive.hasCodecModelPb = true;
			const std::string lineCellActive = FormatTdCtrlIStatus(stCellActive);
			Assert::IsTrue(lineCellActive.find("limit: cell (AVC 8x8)") != std::string::npos,
				L"Positive control: (true, true) reports active cell limit");
			Assert::IsTrue(lineCellActive.find("inactive") == std::string::npos);
		}

		// 6. TD-Bug 6: HasTemporalDetailSlotOff & pipeline_slots_off = repair.temporal_detail.
		BEGIN_TEST_METHOD_ATTRIBUTE(TdBug6_HasTemporalDetailSlotOffAndPipelineSlotsOffContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TdBug6_HasTemporalDetailSlotOffAndPipelineSlotsOffContract)
		{
			Assert::IsFalse(TdHostConnection::HasTemporalDetailSlotOff(nullptr));

			VpvRenderer::Fields f;
			Assert::IsFalse(TdHostConnection::HasTemporalDetailSlotOff(&f),
				L"Negative control: empty pipelineSlotsOff returns false");

			f.pipelineSlotsOff = "repair.encoding, colour.appearance";
			Assert::IsFalse(TdHostConnection::HasTemporalDetailSlotOff(&f),
				L"Negative control: other slots (including repair.encoding) return false");

			f.pipelineSlotsOff = "repair.temporal_detail_extra, my_repair.temporal_detail";
			Assert::IsFalse(TdHostConnection::HasTemporalDetailSlotOff(&f),
				L"Negative control: superstring tokens must not match repair.temporal_detail");

			f.pipelineSlotsOff = "repair.temporal_detail";
			Assert::IsTrue(TdHostConnection::HasTemporalDetailSlotOff(&f));

			f.pipelineSlotsOff = "scaling.rebase, repair.temporal_detail; colour.appearance";
			Assert::IsTrue(TdHostConnection::HasTemporalDetailSlotOff(&f));

			f.pipelineSlotsOff = "scaling.rebase repair.temporal_detail";
			Assert::IsTrue(TdHostConnection::HasTemporalDetailSlotOff(&f));

			// Direct ASCII case-insensitive match without prior normalization.
			f.pipelineSlotsOff = "scaling.rebase, REPAIR.TEMPORAL_DETAIL";
			Assert::IsTrue(TdHostConnection::HasTemporalDetailSlotOff(&f),
				L"HasTemporalDetailSlotOff must match repair.temporal_detail case-insensitively");

			// End-to-end config loader path ([vpv] pipeline_slots_off via ReadBase + ReadGlobal -> HasTemporalDetailSlotOff + TdHostConnection).
			VpvTestSupport::ScopedTempDir dir("vpv-td-slotoff");
			ConfigFile cfg;
			Assert::IsTrue(LoadIni(dir,
				"[vpv]\n"
				"pipeline_slots_off: scaling.rebase, REPAIR.TEMPORAL_DETAIL\n"
				"[vprenderer]\n"
				"temporal_detail: shadow\n",
				cfg));
			VpvRenderer::Fields loaded;
			VpvRendererSettings::ReadBase(cfg, loaded);
			VpvRendererSettings::ReadGlobal(cfg, loaded);
			Assert::IsTrue(TdHostConnection::HasTemporalDetailSlotOff(&loaded),
				L"Case-insensitive pipeline_slots_off config with REPAIR.TEMPORAL_DETAIL must disable TD slot");

			TdHostTestSupport::RecordingDemand demand;
			TdHostTestSupport::RecordingProducts products;
			const int hostKey = 0;
			TdHostConnection conn;
			TdHostConnection::Frame hf{};
			hf.settings = &loaded;
			hf.host = &hostKey;
			hf.seq = 1u;
			hf.width = 128;
			hf.height = 128;
			hf.demand = &demand;
			hf.products = &products;
			conn.OnFrame(hf);
			Assert::IsFalse(conn.Active(),
				L"TdHostConnection must stay inactive when pipeline_slots_off disables repair.temporal_detail");
			Assert::AreEqual(0ull, demand.TotalCalls(),
				L"TdHostConnection must make zero skeleton calls when repair.temporal_detail slot is off");

			// Negative control: clearing pipeline_slots_off activates TdHostConnection on the exact same frame.
			loaded.pipelineSlotsOff = "repair.encoding";
			conn.OnFrame(hf);
			Assert::IsTrue(conn.Active(),
				L"Negative control: unrelated repair.encoding in pipeline_slots_off must NOT block Temporal Detail");
			conn.Release(nullptr);
		}

		// 7. TD-Bug 10: StatusText diagnostic bundle includes temporal_detail when known and omits when absent.
		BEGIN_TEST_METHOD_ATTRIBUTE(TdBug10_StatusTextBundleIncludesTemporalDetail)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TdBug10_StatusTextBundleIncludesTemporalDetail)
		{
			VpStatusText::BundleInputs<wchar_t> in;
			in.temporalDetail.Set(true, L"on (active)");
			const auto pairs = VpStatusText::BundleRendererSettings(in, &NarrowAscii);

			bool foundTd = false;
			for (size_t i = 0; i < pairs.size(); ++i)
			{
				if (pairs[i].first == "temporal_detail")
				{
					foundTd = true;
					Assert::AreEqual(std::string("on (active)"), pairs[i].second);
				}
			}
			Assert::IsTrue(foundTd, L"TD-Bug 10: BundleRendererSettings must include 'temporal_detail' when known");

			// End-to-end wire -> StatusExtension::Read -> StatusExtension::Bundle verification.
			VpStatusText::RendererLines<wchar_t> lines;
			lines.temporalDetail.Set(true, L"Temporal detail: on, tier=full (tier 3)");
			const std::wstring wire = VpStatusText::ComposeRendererModule(lines);
			const StatusExtension::Snapshot snap = StatusExtension::Read(true, true, wire);
			const StatusExtension::HostLines host;
			const StatusExtension::Pairs extBundle = StatusExtension::Bundle(snap, host, &NarrowAscii);
			std::map<std::string, std::string> extMap(extBundle.begin(), extBundle.end());
			Assert::AreEqual(std::string("Temporal detail: on, tier=full (tier 3)"), extMap["temporal_detail"]);

			// Negative control: unknown/empty temporalDetail omits the line cleanly.
			VpStatusText::BundleInputs<wchar_t> emptyIn;
			const auto emptyPairs = VpStatusText::BundleRendererSettings(emptyIn, &NarrowAscii);
			for (size_t i = 0; i < emptyPairs.size(); ++i)
				Assert::AreNotEqual(std::string("temporal_detail"), emptyPairs[i].first,
					L"TD-Bug 10 negative control: unset temporalDetail must be omitted from bundle");

			const StatusExtension::Snapshot emptySnap = StatusExtension::Read(true, true, std::wstring());
			const StatusExtension::Pairs emptyExtBundle = StatusExtension::Bundle(emptySnap, host, &NarrowAscii);
			for (size_t i = 0; i < emptyExtBundle.size(); ++i)
				Assert::AreNotEqual(std::string("temporal_detail"), emptyExtBundle[i].first);
		}

		// 8a. TD-Bug 1 (CPU): TdV2ReferenceEngine::SetConfig clears stale anchor & sameRoleStats on disable.
		BEGIN_TEST_METHOD_ATTRIBUTE(TdBug1_CpuReferenceSetConfigClearsAnchorAndSameRoleStats)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TdBug1_CpuReferenceSetConfigClearsAnchorAndSameRoleStats)
		{
			constexpr int kW = 64, kH = 64;
			constexpr int kCW = kW / 16, kCH = kH / 16;

			const TdV2Plane frame1 = MakeWavePlane(kW, kH, 500.0, 28.0, 0.45, 0.35, 0.0);
			const TdV2Plane frame2 = MakeBoxBlurredPlane(MakeWavePlane(kW, kH, 500.0, 24.0, 0.45, 0.35, 0.25), 1);
			const TdV2Plane frame3 = MakeBoxBlurredPlane(MakeWavePlane(kW, kH, 500.0, 22.0, 0.45, 0.35, 0.50), 2);
			const CellMotionField zeroMv = CellMotionField::Uniform(kCW, kCH, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			Config cfgOn = MakeRealTime4k60Preset(Mode::On);
			cfgOn.enableAnchoredCarry = true;
			cfgOn.enableDpbDetailBankV2 = true;
			cfgOn.enableTwoFrameSameRoleStatsPool = true;
			cfgOn.sourceBits = 10;

			Config cfgOff = cfgOn;
			cfgOff.enableAnchoredCarry = false;
			cfgOff.enableTwoFrameSameRoleStatsPool = false;

			// Engine A: toggles anchored carry on -> off -> on.
			// Engine B (negative control): keeps anchored carry on continuously.
			TdV2ReferenceEngine engToggle(cfgOn);
			TdV2ReferenceEngine engContinuous(cfgOn);

			auto makeBaseInput = [&](uint64_t seq, const TdV2Plane& p)
			{
				FrameProcessInput in{};
				in.seq = seq;
				in.receivedY = p;
				in.hasCleanSplit = true;
				in.cleanY = p;
				in.activeRect = ActiveRect{ 0, 0, kW, kH };
				in.hasStepPrior = true;
				in.estimatedStepDelta = 12.0;
				return in;
			};

			// Frame 1: confirmed peak seeds anchor on both engines.
			FrameProcessInput in1 = makeBaseInput(1u, frame1);
			in1.isConfirmedPeak = true;
			in1.frameRole = QualityPattern::FrameRole::Peak;
			(void)engToggle.ProcessFrame(in1);
			(void)engContinuous.ProcessFrame(in1);
			Assert::IsTrue(engToggle.HasAnchor(), L"Precondition: confirmed peak must seed anchor");
			Assert::IsFalse(engToggle.AnchorClean().Empty());
			Assert::IsTrue(engContinuous.HasAnchor());

			// Frame 2: non-peak with prevPeak=frame1 advances anchor age and populates sameRoleStats_.
			FrameProcessInput in2 = makeBaseInput(2u, frame2);
			in2.frameRole = QualityPattern::FrameRole::NonReference;
			in2.prevPeak.cleanPlane = &frame1;
			in2.prevPeak.motion = &zeroMv;
			in2.hasAnchorComposedMotion = true;
			in2.anchorComposedMotion = zeroMv;
			(void)engToggle.ProcessFrame(in2);
			(void)engContinuous.ProcessFrame(in2);
			Assert::IsTrue(engToggle.HasAnchor());
			Assert::IsTrue(engToggle.AnchorAgeFrames() >= 2);

			// Toggle anchored carry & two-frame same-role stats OFF on engToggle -> immediate reset!
			engToggle.SetConfig(cfgOff);
			Assert::IsFalse(engToggle.HasAnchor(),
				L"TD-Bug 1: SetConfig(enableAnchoredCarry=false) must immediately clear hasAnchor_");
			Assert::IsTrue(engToggle.AnchorClean().Empty(),
				L"TD-Bug 1: SetConfig(enableAnchoredCarry=false) must clear anchorClean_");
			Assert::AreEqual(0, engToggle.AnchorAgeFrames(),
				L"TD-Bug 1: SetConfig(enableAnchoredCarry=false) must zero anchorAgeFrames_");

			// Re-enable anchored carry before Frame 3 -> must stay cold (no stale anchor from Frame 1!).
			engToggle.SetConfig(cfgOn);
			FrameProcessInput in3 = makeBaseInput(3u, frame3);
			in3.frameRole = QualityPattern::FrameRole::NonReference;
			in3.prevPeak.cleanPlane = &frame2;
			in3.prevPeak.motion = &zeroMv;
			in3.hasAnchorComposedMotion = true;
			in3.anchorComposedMotion = zeroMv;
			const FrameProcessResult resToggle3 = engToggle.ProcessFrame(in3);
			const FrameProcessResult resCont3 = engContinuous.ProcessFrame(in3);

			Assert::IsFalse(resToggle3.anchoredCarryUsed,
				L"TD-Bug 1: after on->off->on toggle, Frame 3 must NOT use stale anchor from Frame 1");
			Assert::IsFalse(engToggle.HasAnchor(),
				L"TD-Bug 1: without a new confirmed peak, anchor must remain absent after reset");
			Assert::IsTrue(resCont3.anchoredCarryUsed,
				L"TD-Bug 1 negative control: uninterrupted engine MUST genuinely use Frame 1 anchor on Frame 3");
			Assert::IsTrue(engContinuous.HasAnchor());

			// Behavioral proof that toggling enableTwoFrameSameRoleStatsPool clears sameRoleStats_:
			// All three engines run identical Frame 2 (identical elapsedSec_/a2eHistory_); ONLY sameRoleStats_ differs:
			//   - engPoolReset:   Frame 2 with poolOn -> SetConfig(poolOff) -> SetConfig(poolOn) -> Frame 3
			//   - engPoolNeverOn: Frame 2 with poolOff -> SetConfig(poolOn) -> Frame 3 (exact clean baseline)
			//   - engPoolCont:    Frame 2 with poolOn -> (no toggle) -> Frame 3 (negative control: pooled stats active)
			Config poolOn = MakeRealTime4k60Preset(Mode::On);
			poolOn.enableAnchoredCarry = false;
			poolOn.enableCarryForward = false;
			poolOn.enableA2eEmpiricalPrior = false;
			poolOn.enableTwoFrameSameRoleStatsPool = true;
			poolOn.sourceBits = 10;
			Config poolOff = poolOn;
			poolOff.enableTwoFrameSameRoleStatsPool = false;

			TdV2ReferenceEngine engPoolReset(poolOn);
			TdV2ReferenceEngine engPoolCont(poolOn);
			TdV2ReferenceEngine engPoolNeverOn(poolOff);

			const TdV2Plane poolFrame2 = MakeWavePlane(kW, kH, 500.0, 26.0, 0.45, 0.35, 0.0);
			const TdV2Plane poolFrame3 = MakeBoxBlurredPlane(MakeWavePlane(kW, kH, 500.0, 18.0, 0.45, 0.35, 0.0), 2);

			FrameProcessInput pIn2 = makeBaseInput(2u, poolFrame2);
			pIn2.frameRole = QualityPattern::FrameRole::NonReference;
			pIn2.prevPeak.cleanPlane = &frame1;
			pIn2.prevPeak.motion = &zeroMv;
			(void)engPoolReset.ProcessFrame(pIn2);
			(void)engPoolCont.ProcessFrame(pIn2);
			(void)engPoolNeverOn.ProcessFrame(pIn2);

			// Toggle off -> on on engPoolReset to wipe sameRoleStats_; enable on engPoolNeverOn with empty slot.
			engPoolReset.SetConfig(poolOff);
			engPoolReset.SetConfig(poolOn);
			engPoolNeverOn.SetConfig(poolOn);

			FrameProcessInput pIn3 = makeBaseInput(3u, poolFrame3);
			pIn3.frameRole = QualityPattern::FrameRole::NonReference;
			pIn3.prevPeak.cleanPlane = &frame1;
			pIn3.prevPeak.motion = &zeroMv;

			const FrameProcessResult rReset = engPoolReset.ProcessFrame(pIn3);
			const FrameProcessResult rNeverOn = engPoolNeverOn.ProcessFrame(pIn3);
			const FrameProcessResult rCont = engPoolCont.ProcessFrame(pIn3);

			double maxDiffResetVsNeverOn = 0.0;
			double maxDiffContVsNeverOn = 0.0;
			for (size_t i = 0; i < rReset.outputY.v.size(); ++i)
			{
				maxDiffResetVsNeverOn = (std::max)(maxDiffResetVsNeverOn, std::fabs(rReset.outputY.v[i] - rNeverOn.outputY.v[i]));
				maxDiffContVsNeverOn = (std::max)(maxDiffContVsNeverOn, std::fabs(rCont.outputY.v[i] - rNeverOn.outputY.v[i]));
			}
			Assert::IsTrue(maxDiffResetVsNeverOn <= 1e-9,
				L"TD-Bug 1: toggling enableTwoFrameSameRoleStatsPool true->false->true must match unpopulated stats bit-identically");
			Assert::IsTrue(maxDiffContVsNeverOn > 1e-4,
				L"TD-Bug 1 negative control: uninterrupted two-frame same-role stats pooling must measurably differ from unpopulated stats");
		}

		// 8b. HIGH-1 (CPU Chroma): TdV2ChromaEngine::SetConfig clears anchorCanvas_ on enableAnchoredCarry true -> false.
		BEGIN_TEST_METHOD_ATTRIBUTE(TdBug1_High1_ChromaSetConfigClearsAnchorCanvasOnDisable)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TdBug1_High1_ChromaSetConfigClearsAnchorCanvasOnDisable)
		{
			constexpr int kW = 64, kH = 64;
			constexpr int kChW = kW / 2, kChH = kH / 2;
			constexpr int kCW = kW / 16, kCH = kH / 16;

			const TdV2Plane anchorCb = MakeWavePlane(kChW, kChH, 512.0, 26.0, 0.45, 0.35, 0.0);
			const TdV2Plane anchorCr = MakeWavePlane(kChW, kChH, 512.0, 22.0, 0.35, 0.45, 0.4);
			const TdV2Plane frame2Cb = MakeBoxBlurredPlane(anchorCb, 1);
			const TdV2Plane frame2Cr = MakeBoxBlurredPlane(anchorCr, 1);
			const TdV2Plane frame3Cb = MakeBoxBlurredPlane(anchorCb, 2);
			const TdV2Plane frame3Cr = MakeBoxBlurredPlane(anchorCr, 2);
			const CellMotionField zeroMv = CellMotionField::Uniform(kCW, kCH, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			Config cfgOn = MakeRealTime4k60Preset(Mode::On);
			cfgOn.enableAnchoredCarry = true;
			cfgOn.enableDpbDetailBankV2 = true;
			cfgOn.enableA2eEmpiricalPrior = false;
			cfgOn.sourceBits = 10;

			Config cfgOff = cfgOn;
			cfgOff.enableAnchoredCarry = false;

			TdV2ChromaEngine engToggle(cfgOn);
			TdV2ChromaEngine engContinuous(cfgOn);
			TdV2ChromaEngine engCold(cfgOn);

			auto makeChromaInput = [&](uint64_t seq, const TdV2Plane& cb, const TdV2Plane& cr)
			{
				ChromaProcessInput in{};
				in.seq = seq;
				in.deliveredFormat = DeliveredChromaFormat::Yuv420;
				in.codedSubsampling = ChromaSubsampling::Yuv420;
				in.gridStatus = ChromaGridStatus::Identified;
				in.lumaW = kW;
				in.lumaH = kH;
				in.activeRect = ActiveRect{ 0, 0, kW, kH };
				in.receivedCb = cb;
				in.receivedCr = cr;
				in.hasCleanSplit = true;
				in.cleanCb = cb;
				in.cleanCr = cr;
				in.hasStepPrior = true;
				in.estimatedStepDelta = 12.0;
				in.enableAnchorCanvasRef = true;
				in.enableCarriedCfl = false;
				return in;
			};

			// Frame 1: anchor frame seeds 4:4:4 chroma anchorCanvas_ on both engines.
			ChromaProcessInput in1 = makeChromaInput(1u, anchorCb, anchorCr);
			in1.isAnchorFrame = true;
			in1.frameRole = QualityPattern::FrameRole::Peak;
			(void)engToggle.ProcessFrame(in1);
			(void)engContinuous.ProcessFrame(in1);
			Assert::IsTrue(engToggle.AnchorCanvas().HasData(),
				L"HIGH-1 precondition: anchor frame must populate TdV2ChromaEngine anchorCanvas_");
			Assert::IsTrue(engToggle.AnchorCanvas().AccumulatedFrames() >= 1u);
			Assert::IsTrue(engContinuous.AnchorCanvas().HasData());

			// Frame 2: non-anchor frame keeps anchor alive on both engines.
			ChromaProcessInput in2 = makeChromaInput(2u, frame2Cb, frame2Cr);
			in2.frameRole = QualityPattern::FrameRole::NonReference;
			in2.prevPeak.cleanCb = &anchorCb;
			in2.prevPeak.cleanCr = &anchorCr;
			in2.prevPeak.lumaMotion = &zeroMv;
			in2.hasAnchorReadMotion = true;
			in2.anchorReadMotion = zeroMv;
			(void)engToggle.ProcessFrame(in2);
			(void)engContinuous.ProcessFrame(in2);
			Assert::IsTrue(engToggle.AnchorCanvas().HasData());

			// Toggle enableAnchoredCarry true -> false on engToggle -> anchorCanvas_ MUST clear immediately!
			engToggle.SetConfig(cfgOff);
			Assert::IsFalse(engToggle.AnchorCanvas().HasData(),
				L"HIGH-1: TdV2ChromaEngine::SetConfig(enableAnchoredCarry=false) must immediately clear anchorCanvas_");
			Assert::AreEqual(static_cast<size_t>(0), engToggle.AnchorCanvas().AccumulatedFrames(),
				L"HIGH-1: cleared anchorCanvas_ must have 0 accumulated frames");

			// Re-enable enableAnchoredCarry -> Frame 3 (no prevPeak, anchor canvas only) must stay cold on engToggle!
			engToggle.SetConfig(cfgOn);
			ChromaProcessInput in3 = makeChromaInput(3u, frame3Cb, frame3Cr);
			in3.frameRole = QualityPattern::FrameRole::NonReference;
			in3.hasAnchorReadMotion = true;
			in3.anchorReadMotion = zeroMv;

			const ChromaProcessResult resToggle3 = engToggle.ProcessFrame(in3);
			const ChromaProcessResult resCold3 = engCold.ProcessFrame(in3);
			const ChromaProcessResult resCont3 = engContinuous.ProcessFrame(in3);

			Assert::IsFalse(resToggle3.anchorCanvasUsed,
				L"HIGH-1: after enableAnchoredCarry true->false->true, Frame 3 must NOT use stale Frame 1 chroma anchor");
			Assert::IsFalse(engToggle.AnchorCanvas().HasData(),
				L"HIGH-1: without a new anchor frame, anchorCanvas_ must remain empty after reset");
			Assert::IsTrue(resCont3.anchorCanvasUsed,
				L"HIGH-1 negative control: uninterrupted TdV2ChromaEngine MUST genuinely use Frame 1 anchor canvas on Frame 3");
			Assert::IsTrue(engContinuous.AnchorCanvas().HasData());

			double maxDiffToggleVsCold = 0.0;
			double maxDiffContVsToggle = 0.0;
			for (size_t i = 0; i < resToggle3.outputCb.v.size(); ++i)
			{
				maxDiffToggleVsCold = (std::max)(maxDiffToggleVsCold,
					std::fabs(resToggle3.outputCb.v[i] - resCold3.outputCb.v[i]));
				maxDiffContVsToggle = (std::max)(maxDiffContVsToggle,
					std::fabs(resCont3.outputCb.v[i] - resToggle3.outputCb.v[i]));
			}
			Assert::IsTrue(maxDiffToggleVsCold <= 1e-9,
				L"HIGH-1: toggled TdV2ChromaEngine Frame 3 output must match cold-start baseline bit-identically");
			Assert::IsTrue(maxDiffContVsToggle > 1e-3,
				L"HIGH-1 negative control: uninterrupted twin carrying Frame 1 chroma anchor must measurably diverge on Frame 3");
		}
	};

	TEST_CLASS(TdSettingsLiveReloadGpuTests)
	{
	public:
		// 8b. TD-Bug 1 (Real GPU WARP): Live-reload td_anchored_carry = off -> on re-reserves ScratchArena
		// with zero GpuScratchShortage, with direct negative control proving stale arena fails!
		BEGIN_TEST_METHOD_ATTRIBUTE(TdBug1_LiveReloadAnchoredCarryOffToOnReReservesArenaWithoutShortage)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TdBug1_LiveReloadAnchoredCarryOffToOnReReservesArenaWithoutShortage)
		{
			WarpGpuFixture wf;
			wf.AssertReady();

			constexpr int kW = 64, kH = 64;
			constexpr int kCW = kW / 16, kCH = kH / 16;

			// 1. Direct Negative Control: prove ArenaRequestsForConfig genuinely demands +1 full-res R16 plane
			//    when enableAnchoredCarry = true AND that running TdV2GpuEngine(cfgOn) on an arena reserved
			//    only for cfgOff FAILS with StandInKind::GpuScratchShortage!
			{
				Config cfgOff = MakeRealTime4k60Preset(Mode::On);
				cfgOff.enableAnchoredCarry = false;
				cfgOff.enableDpbDetailBankV2 = true;
				cfgOff.enableDpbKalmanAccum = true;
				cfgOff.sourceBits = 10;

				Config cfgOn = cfgOff;
				cfgOn.enableAnchoredCarry = true;

				auto countFullR16 = [&](const std::vector<VpSkeleton::ArenaRequest>& reqs) -> int
				{
					int total = 0;
					for (size_t i = 0; i < reqs.size(); ++i)
					{
						if (reqs[i].shape.w == static_cast<uint32_t>(kW) &&
							reqs[i].shape.h == static_cast<uint32_t>(kH) &&
							reqs[i].shape.fmt == VpSkeleton::TexFormat::R16)
						{
							total += static_cast<int>(reqs[i].count);
						}
					}
					return total;
				};

				const auto reqsOff = TdV2GpuEngine::ArenaRequestsForConfig(wf.gpu, kW, kH, cfgOff);
				const auto reqsOn = TdV2GpuEngine::ArenaRequestsForConfig(wf.gpu, kW, kH, cfgOn);
				const int r16Off = countFullR16(reqsOff);
				const int r16On = countFullR16(reqsOn);
				Assert::AreEqual(r16Off + 1, r16On,
					L"TD-Bug 1 negative control: enableAnchoredCarry=on must request exactly +1 full-res R16 arena plane");

				// Reserve a stale arena sized ONLY for cfgOff, then run cfgOn with 1 active ref -> MUST hit GpuScratchShortage!
				VpSkeleton::PlTexBackend backend(wf.gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> staleArena(backend);
				Assert::IsTrue(staleArena.Reserve(VpSkeleton::PlanArena(reqsOff, VpSkeleton::Tier::T2)));

				const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::R32F);
				Assert::IsNotNull(fmtR32);
				std::vector<float> planeA(static_cast<size_t>(kW * kH), 420.0f);
				std::vector<float> planeB(static_cast<size_t>(kW * kH), 410.0f);
				TexOwner tCur(wf.gpu), tRef(wf.gpu), tOut(wf.gpu);
				pl_tex_params tp{};
				tp.w = kW; tp.h = kH; tp.format = fmtR32;
				tp.sampleable = true; tp.storable = true; tp.host_writable = true;
				tp.initial_data = planeA.data();
				tCur.tex = pl_tex_create(wf.gpu, &tp);
				tp.initial_data = planeB.data();
				tRef.tex = pl_tex_create(wf.gpu, &tp);
				tp.initial_data = nullptr;
				tOut.tex = pl_tex_create(wf.gpu, &tp);
				Assert::IsNotNull(tCur.tex);
				Assert::IsNotNull(tRef.tex);
				Assert::IsNotNull(tOut.tex);

				CellMotionField zeroMv = CellMotionField::Uniform(kCW, kCH, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
				zeroMv.confidence.assign(zeroMv.vx.size(), 1.0);

				TdV2GpuEngine engStale(cfgOn);
				ScopedGpuRelease<TdV2GpuEngine> engGuard{ &engStale, wf.gpu };
				GpuFrameInput gi{};
				gi.seq = 2u; gi.w = kW; gi.h = kH; gi.activeRect = ActiveRect{ 0, 0, kW, kH };
				gi.receivedYTex = tCur.tex; gi.cleanYTex = tCur.tex; gi.hasCleanSplit = true;
				gi.prevPeak.cleanTex = tRef.tex; gi.prevPeak.cleanSeq = 1u; gi.prevPeak.motion = &zeroMv;
				GpuFrameOutput go{};
				go.outputYTex = tOut.tex;
				StandInRegistry staleStandIns;

				staleArena.BeginFrame();
				const bool staleOk = engStale.ProcessFrameGpu(wf.gpu, wf.dispatch, gi, go, &staleArena, &staleStandIns);
				Assert::IsFalse(staleOk,
					L"TD-Bug 1 negative control: cfgOn against un-re-reserved cfgOff arena must fail");
				Assert::IsTrue(staleStandIns.IsActive(StandInKind::GpuScratchShortage),
					L"TD-Bug 1 negative control: un-re-reserved cfgOff arena must trigger GpuScratchShortage");

				staleArena.Release();
				engStale.Release(wf.gpu);
			}

			// 2. Live-reload proof through real TdHostConnection (LiveGpuRuntime::EnsureArenaReserved + TdV2GpuEngine::SetConfig):
			//    Frame 1..2 with td_anchored_carry = "off" -> live-toggle td_anchored_carry = "on" on Frame 3 ->
			//    MUST re-reserve ScratchArena and succeed with zero GpuScratchShortage!
			const TdV2Plane p1 = MakeWavePlane(kW, kH, 512.0, 26.0, 0.50, 0.42, 0.0);
			const TdV2Plane p2 = MakeBoxBlurredPlane(p1, 1);
			const TdV2Plane p3 = MakeBoxBlurredPlane(p1, 2);
			const TdV2Plane p4 = MakeBoxBlurredPlane(p1, 1);

			auto toP010 = [](const TdV2Plane& p)
			{
				std::vector<uint16_t> u(p.v.size(), 0u);
				for (size_t i = 0; i < p.v.size(); ++i)
				{
					const int c = (std::max)(64, (std::min)(940, static_cast<int>(std::lround(p.v[i]))));
					u[i] = static_cast<uint16_t>(c << 6);
				}
				return u;
			};

			TexOwner y1(wf.gpu), y2(wf.gpu), y3(wf.gpu), y4(wf.gpu), uv(wf.gpu), vfTex(wf.gpu);
			y1.tex = CreateR16Plane(wf.gpu, kW, kH, toP010(p1));
			y2.tex = CreateR16Plane(wf.gpu, kW, kH, toP010(p2));
			y3.tex = CreateR16Plane(wf.gpu, kW, kH, toP010(p3));
			y4.tex = CreateR16Plane(wf.gpu, kW, kH, toP010(p4));
			uv.tex = CreateRg16Plane(wf.gpu, kW / 2, kH / 2, 512u, 512u);

			std::vector<float> vfData(static_cast<size_t>(kCW * kCH * 4), 0.0f);
			for (int i = 0; i < kCW * kCH; ++i)
			{
				vfData[static_cast<size_t>(i * 4 + 2)] = 0.95f; // trusted confidence
				vfData[static_cast<size_t>(i * 4 + 3)] = 12.0f; // low SAD
			}
			vfTex.tex = CreateRgba32Field(wf.gpu, kCW, kCH, vfData);

			FakeVectorEngine ve;
			for (uint64_t seq = 2u; seq <= 4u; ++seq)
			{
				VpMotion::VerifiedField vf{};
				vf.seq = seq;
				vf.pairFrom = seq - 1u;
				vf.pairTo = seq;
				vf.bwd = vfTex.tex;
				vf.gridW = kCW;
				vf.gridH = kCH;
				vf.blockSize = 16;
				vf.scaleToSourcePx = 1.0f;
				ve.fields[seq] = vf;
			}
			ve.latestSeq = 4u;

			TdHostTestSupport::RecordingDemand demand;
			TdHostTestSupport::RecordingProducts products;
			products.p15[1u] = TdHostTestSupport::P15Record(1u, QualityPattern::FrameRole::Peak, true);
			products.p15[1u].SetBitDepthForensics(1.0f, 0u);
			for (uint64_t seq = 2u; seq <= 4u; ++seq)
			{
				products.p15[seq] = TdHostTestSupport::P15Record(seq, QualityPattern::FrameRole::NonReference, true);
				products.p15[seq].SetBitDepthForensics(18.0f, 0u);
				products.p16[seq] = TdHostTestSupport::P16Entry(seq, 5.0, 8.0, static_cast<uint32_t>(0x1000u + seq));
			}
			products.p16[1u] = TdHostTestSupport::P16Entry(1u, 1.0, 8.0, 0x1001u);

			VpvRenderer::Fields settings;
			settings.temporalDetail = "on";
			settings.tdGamesMode = true;
			settings.tdAnchoredCarry = "off";
			const int hostKey = 0;

			TdHostConnection conn;
			ScopedGpuRelease<TdHostConnection> connGuard{ &conn, wf.gpu };

			auto stepFrame = [&](uint64_t seq, pl_tex yTex) -> bool
			{
				const pl_frame f = MakeP010Frame(yTex, uv.tex, kW, kH);
				TdHostConnection::Frame hf{};
				hf.settings = &settings;
				hf.host = &hostKey;
				hf.seq = seq;
				hf.width = kW;
				hf.height = kH;
				hf.backwardOnly = true;
				hf.demand = &demand;
				hf.products = &products;
				conn.OnFrame(hf);
				conn.ArmRenderContext(wf.gpu, wf.dispatch, f, &ve, 24.0, false, nullptr);
				pl_frame out{};
				return conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, f, out, seq, 1.0, 1.0, 0, false, false, nullptr);
			};

			// Frame 1 (seed) & Frame 2 (active ref) with td_anchored_carry = off.
			Assert::IsTrue(stepFrame(1u, y1.tex), L"Frame 1 (td_anchored_carry=off) must succeed");
			Assert::IsTrue(stepFrame(2u, y2.tex), L"Frame 2 (td_anchored_carry=off) must succeed");
			Assert::IsTrue(conn.LastActiveRefs() >= 1u, L"Frame 2 must fuse >= 1 active reference");
			Assert::IsFalse(conn.StandIns().IsActive(StandInKind::GpuScratchShortage));
			Assert::IsFalse(conn.StandIns().IsActive(StandInKind::GpuDispatchFailed));
			const uint64_t bytesOff = conn.AllocatedGpuBytes();
			Assert::IsTrue(bytesOff > 0u);

			// Live-toggle td_anchored_carry = off -> on WITHOUT releasing host connection!
			settings.tdAnchoredCarry = "on";
			Assert::IsTrue(stepFrame(3u, y3.tex),
				L"TD-Bug 1: Frame 3 after live-reload td_anchored_carry=off->on must succeed without GpuScratchShortage");
			Assert::IsTrue(conn.LastActiveRefs() >= 1u,
				L"TD-Bug 1: Frame 3 must execute real fusion with >= 1 active reference");
			Assert::IsFalse(conn.StandIns().IsActive(StandInKind::GpuScratchShortage),
				L"TD-Bug 1: Live-reload td_anchored_carry=off->on must NOT engage GpuScratchShortage");
			Assert::IsFalse(conn.StandIns().IsActive(StandInKind::GpuDispatchFailed),
				L"TD-Bug 1: Live-reload td_anchored_carry=off->on must NOT fail GPU dispatch");
			Assert::IsTrue(conn.AllocatedGpuBytes() > bytesOff,
				L"TD-Bug 1: Re-reserved ScratchArena must reflect the additional anchor plane allocation");

			// Live-toggle back on -> off on Frame 4 to confirm clean reverse transition & stale anchor clear.
			settings.tdAnchoredCarry = "off";
			Assert::IsTrue(stepFrame(4u, y4.tex), L"Frame 4 after td_anchored_carry=on->off must succeed cleanly");
			Assert::IsFalse(conn.StandIns().IsActive(StandInKind::GpuScratchShortage));
			Assert::IsFalse(conn.StandIns().IsActive(StandInKind::GpuDispatchFailed));

			conn.Release(wf.gpu);
			wf.AssertCleanLog(L"TdBug1_LiveReloadAnchoredCarry");
		}
	};
}
