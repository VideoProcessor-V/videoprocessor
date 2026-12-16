// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave-A Track 3 (Test-Blame & Negative-Control Delta Auditor) Strictly Additive Hardening Suite:
//   1. US_F01_AdaptivePairClampsEnforceStrictOrderAndExactInvalidChoiceKeys (Cpu):
//      Hardens SettingsDeepDiveCarbonTests::T1_AdaptivePairClampsStayWithinSchemaBoundsAndReportInvalidChoice
//      against 3af2242 (VpvRendererSettings.cpp:646-666): verifies strict lo < hi clamping + exact reported
//      InvalidChoice schema keys ("adaptive_edge_hi", "adaptive_grain_hi", "adaptive_motion_speed_hi", never
//      bogus "adaptive_motion_hi"), with ordered-pair negative control and RAII session notice cleanup.
//   2. US_F02_TargetShaderPolicyClassicLocaleNumericValidationRejectsHexTrailingAndComma (Cpu):
//      Hardens 198b451 (TargetShaderPolicy.cpp:268-280): verifies classic-locale decimal float parsing and
//      normalization in Vpv::TargetShaderPolicy::ParseCustomShaderParameters while rejecting C99 hex floats
//      ("0x1.8p+0"), trailing tokens ("0.5px"), comma decimals ("0,75"), and non-finite tokens ("nan", "inf").
//   3. US_F04_SkeletonSettingsCustomLoaderMergesSidecarVpvCfgAndFailsClosedOnCorruptSidecar (Cpu):
//      Hardens 198b451 (SkeletonSettings.h:240-255): verifies Vpv::Skeleton::Load(customLoader) merges sibling
//      vpv.cfg via SidecarConfig::LoadEffective, fails closed to all-off Settings() on malformed vpv.cfg, and
//      suppresses LaneWanted()/CameraWanted()/FaceWanted() on pipeline_original_pathway: on.
//   4. US_F05_BuildPipelineSlotsPlanBypassesPipelineSlotsOffOnOriginalPathwayWithVpvControl (Cpu):
//      Hardens 198b451 (OutputSegments.cpp:1352-1362): verifies OutputSegments::BuildPipelineSlotsPlan completely
//      bypasses pipeline_slots_off when pipelineOriginalPathway == true (neither disabling valid slots nor engaging
//      "pipeline settings" fallback on unknown tokens), contrasted against same-input VP-V pathway negative control.
//   5. US_OD_CalibrationControllerStartPhaseCancelRecordsCancelledStatusBeforeCreateMeter (Cpu):
//      Hardens 3af2242 (CalibrationController.cpp:503-513): deterministically cancels a starting LED run during
//      projectorFactory (before line 503 startCancel check and CreateMeter), asserting CreateMeter is skipped and
//      status reports SessionStep::Cancelled / "Calibration cancelled.", with uncancelled negative control.
//   6. Pack04_RealSlotContractsDefaultOrderValidationAndPrecedenceRejection (Cpu):
//      Hardens RepairStackOrderTests::PipelineDefaultOrderAndRepairedTemporalDetailContractsAgreeWithStack (681169e)
//      by calling real PipelineSlots::Validate and PipelineSlots::ContractOf directly (zero local-lambda contract
//      overrides) with negative controls rejecting vector-consumer and HardRules() precedence inversions.
//   7. TDPatch05_Prod10AlignedSharpnessCellEnergyAndGrainContaminatedOlsDetrending (Cpu):
//      Hardens TdV2SchedulerAndConfigTests (80e16fd / 49de1f9) by exercising the real cell-energy -> tracker pipeline
//      (MeasureAlignedSharpnessFromCellEnergies -> AlignedSharpnessTracker::PushPairAndBuildEvidence) under causal
//      contrast decay + grain floor, paired with un-detrended collapse and un-subtracted grain negative controls.
//   8. US_TdBug1_GpuLumaSetConfigClearsStaleAnchorAndSameRoleStatsOnLiveDisable (GpuWarp):
//      Hardens OdAndTdSettingsTests (6b25070) against 3af2242 (TdV2GpuResources.cpp:382-409): exercises live GPU
//      TdV2GpuEngine::SetConfig true -> false -> true transitions on both enableAnchoredCarry and
//      enableTwoFrameSameRoleStatsPool against cold-start GPU baselines and uninterrupted GPU negative controls.
//   9. US_High1_GpuChromaSetConfigClearsStaleChromaAnchorOnLiveDisable (GpuWarp):
//      Hardens OdAndTdSettingsTests (6b25070) against 3af2242 (TdV2ChromaGpu.h:430-440): exercises live GPU
//      TdV2ChromaGpuEngine::SetConfig true -> false -> true on enableAnchoredCarry against a cold-start GPU baseline
//      and an uninterrupted GPU negative control.
//  10. P2Batch2_F03_RealResolveVpNlsHookSubstitutionWithdrawOnlyAndSafeFitRaiiGuard (GpuWarp):
//      Hardens NlsRetryHooksTests::SubstitutedVpNlsUpdatesSubmittedHookPointerForRetry (7ddc7013) by calling real
//      compiled Vpv::RendererHost::ResolveVpNlsHook on WARP pl_d3d11 + Vpv::NlsRetry::Hooks::Snapshot/WithdrawOnly +
//      RAII-guarded safe-fit / warm-up source restoration, with non-NLS rule negative control.
//
// Strict MSVC C++14 clean (#include "pch.h", (std::min)/(std::max), explicit Category attributes, RAII cleanup).

#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/SlotContracts.h>
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <VP-V/core/lib/RetiredChoiceNotice.h>
#include <VP-V/modules/control/config/TargetShaderPolicy.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/control/skeleton/RendererHostHelpers.h>
#include <VP-V/modules/control/skeleton/SkeletonSettings.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationController.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationSession.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationSimulation.h>
#include <VP-V/modules/output/calibration_lut/calibration/LedRun.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/scaling/geometry/NlsRetryHooks.h>
#include <VP-V/segments/OutputSegments.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <future>
#include <locale>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace WaveATrack3DeltaHardeningTestsNs
{
	namespace
	{
		struct ScopedChoiceNoticeReset
		{
			ScopedChoiceNoticeReset()
			{
				InvalidChoice::ResetSessionForTests();
				RetiredChoice::ResetSessionForTests();
			}
			~ScopedChoiceNoticeReset()
			{
				InvalidChoice::ResetSessionForTests();
				RetiredChoice::ResetSessionForTests();
			}
			ScopedChoiceNoticeReset(const ScopedChoiceNoticeReset&) = delete;
			ScopedChoiceNoticeReset& operator=(const ScopedChoiceNoticeReset&) = delete;
		};

		struct ScopedClassicCppLocaleGuard
		{
			std::locale savedGlobal;
			ScopedClassicCppLocaleGuard() : savedGlobal(std::locale::global(std::locale::classic())) {}
			~ScopedClassicCppLocaleGuard()
			{
				try { std::locale::global(savedGlobal); }
				catch (...) {}
			}
			ScopedClassicCppLocaleGuard(const ScopedClassicCppLocaleGuard&) = delete;
			ScopedClassicCppLocaleGuard& operator=(const ScopedClassicCppLocaleGuard&) = delete;
		};

		bool WriteTextFile(const std::string& fullPath, const std::string& body)
		{
			std::ofstream out(fullPath.c_str(), std::ios::binary | std::ios::trunc);
			if (!out.is_open())
				return false;
			out.write(body.data(), static_cast<std::streamsize>(body.size()));
			return out.good();
		}

		bool LoadFreshIniInDir(
			const VpvTestSupport::ScopedTempDir& dir,
			const std::string& iniText,
			ConfigFile& outConfig,
			const char* filename)
		{
			const std::string fullPath = dir.path + "\\" + filename;
			if (!WriteTextFile(fullPath, iniText))
				return false;
			return outConfig.Load(fullPath, ConfigFile::ReadPolicy::Fresh) &&
				outConfig.GetWarnings().empty();
		}

		TdV2::TdV2Plane MakeWavePlane(int w, int h, double base, double amp, double freqX, double freqY, double phase)
		{
			TdV2::TdV2Plane p(w, h, base);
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

		TdV2::TdV2Plane MakeBoxBlurredPlane(const TdV2::TdV2Plane& src, int radius)
		{
			TdV2::TdV2Plane dst(src.w, src.h, 0.0);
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

		double MaxAbsPlaneDiff(const TdV2::TdV2Plane& a, const TdV2::TdV2Plane& b)
		{
			Assert::AreEqual(a.v.size(), b.v.size(), L"Plane sizes must match for MaxAbsPlaneDiff");
			double maxDiff = 0.0;
			for (size_t i = 0; i < a.v.size(); ++i)
				maxDiff = (std::max)(maxDiff, std::fabs(a.v[i] - b.v[i]));
			return maxDiff;
		}

		class MinimalFakeProjector final : public Calibration::IProjectorControl
		{
		public:
			bool Open(std::string&) override { open_ = true; return true; }
			bool SetLight(int, double& sentAt) override { sentAt = 0.0; return true; }
			bool SetContrast(int, double& sentAt) override { sentAt = 0.0; return true; }
			bool Restore(int, std::string&) override { return true; }
			void Close() override { open_ = false; }
			bool IsOpen() const override { return open_; }
		private:
			bool open_ = false;
		};

		struct StartPhaseBarrierPair
		{
			std::promise<void> onEnteredPromise;
			std::shared_future<void> onEnteredFuture;
			std::promise<void> allowProceedPromise;
			std::shared_future<void> allowProceedFuture;
			std::atomic<bool> proceedSignaled{ false };

			StartPhaseBarrierPair()
				: onEnteredFuture(onEnteredPromise.get_future().share())
				, allowProceedFuture(allowProceedPromise.get_future().share())
			{
			}
		};

		struct WarpComputeScope
		{
			std::string capturedLog;
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;

			static void LogCb(void* priv, enum pl_log_level level, const char* msg)
			{
				if (!priv || !msg || level > PL_LOG_WARN)
					return;
				std::string* dst = static_cast<std::string*>(priv);
				dst->append(msg);
				dst->push_back('\n');
			}

			WarpComputeScope()
			{
				pl_log_params lp{};
				lp.log_cb = &WarpComputeScope::LogCb;
				lp.log_priv = &capturedLog;
				lp.log_level = PL_LOG_WARN;
				log = pl_log_create(PL_API_VER, &lp);
				if (!log)
					return;
				const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
				d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
				if (!d3d11 || !d3d11->gpu)
					return;
				gpu = d3d11->gpu;
				dispatch = pl_dispatch_create(log, gpu);
			}

			~WarpComputeScope()
			{
				if (dispatch)
					pl_dispatch_destroy(&dispatch);
				if (d3d11)
					::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
				if (log)
					pl_log_destroy(&log);
			}

			WarpComputeScope(const WarpComputeScope&) = delete;
			WarpComputeScope& operator=(const WarpComputeScope&) = delete;

			void AssertReady() const
			{
				Assert::IsNotNull(log, L"pl_log_create failed on WARP");
				Assert::IsNotNull(d3d11, L"pl_d3d11_create failed on WARP");
				Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
				Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP");
			}

			void AssertCleanLog(const wchar_t* tag) const
			{
				std::string filtered;
				std::istringstream iss(capturedLog);
				for (std::string line; std::getline(iss, line);)
				{
					if (line.find("Spent ") != std::string::npos && line.find("ms ") != std::string::npos)
						continue;
					if (!line.empty())
						filtered += line + "\n";
				}
				if (!filtered.empty())
				{
					const std::wstring wmsg(filtered.begin(), filtered.end());
					Assert::Fail((std::wstring(tag) + L": unexpected libplacebo warning/error:\n" + wmsg).c_str());
				}
			}
		};

		template <typename EngineT>
		struct ScopedEngineGpuRelease
		{
			EngineT* eng = nullptr;
			pl_gpu gpu = nullptr;
			~ScopedEngineGpuRelease()
			{
				if (eng && gpu)
					eng->Release(gpu);
			}
			ScopedEngineGpuRelease(const ScopedEngineGpuRelease&) = delete;
			ScopedEngineGpuRelease& operator=(const ScopedEngineGpuRelease&) = delete;
		};

		struct ScopedUserShaderHook
		{
			const pl_hook* hook = nullptr;
			explicit ScopedUserShaderHook(const pl_hook* h) : hook(h) {}
			~ScopedUserShaderHook()
			{
				if (hook)
					pl_mpv_user_shader_destroy(&hook);
			}
			ScopedUserShaderHook(const ScopedUserShaderHook&) = delete;
			ScopedUserShaderHook& operator=(const ScopedUserShaderHook&) = delete;
		};

		struct ScopedCachedVpNlsHook
		{
			const pl_hook* cachedHook = nullptr;
			std::string cachedKey;
			std::string missingReason;
			~ScopedCachedVpNlsHook()
			{
				Vpv::RendererHost::ReleaseVpNlsHook(cachedHook, cachedKey, missingReason);
			}
			ScopedCachedVpNlsHook() = default;
			ScopedCachedVpNlsHook(const ScopedCachedVpNlsHook&) = delete;
			ScopedCachedVpNlsHook& operator=(const ScopedCachedVpNlsHook&) = delete;
		};

		struct ScopedVpNlsHostStateGuard
		{
			const void* hostKey = nullptr;
			std::string* billSource = nullptr;
			ScopedVpNlsHostStateGuard(const void* key, std::string* src)
				: hostKey(key), billSource(src)
			{
				Vpv::RendererHost::ClearVpNlsSafeFit(hostKey, nullptr, nullptr);
			}
			~ScopedVpNlsHostStateGuard()
			{
				if (billSource)
					Vpv::RendererHost::RestoreBillNlsShaderSource(hostKey, *billSource);
				Vpv::RendererHost::ClearVpNlsSafeFit(hostKey, nullptr, nullptr);
			}
			ScopedVpNlsHostStateGuard(const ScopedVpNlsHostStateGuard&) = delete;
			ScopedVpNlsHostStateGuard& operator=(const ScopedVpNlsHostStateGuard&) = delete;
		};

		bool MockReadVpNlsUserShader(
			const std::string& file,
			std::string& outSource,
			std::string& outPath,
			std::string& outReason)
		{
			if (file != "vp_NLS.glsl")
			{
				outReason = "unexpected substitute filename: " + file;
				return false;
			}
			outPath = "shaders\\vp_NLS.glsl";
			outSource =
				"//!PARAM stretch_ratio\n"
				"//!TYPE DYNAMIC float\n"
				"//!MINIMUM 0.1\n"
				"//!MAXIMUM 4.0\n"
				"1.0\n"
				"//!HOOK OUTPUT\n"
				"//!BIND HOOKED\n"
				"//!DESC VP-V Test Substituted NLS\n"
				"vec4 hook() {\n"
				"    const float s = {{strength}};\n"
				"    const float c = {{curve}};\n"
				"    return HOOKED_texOff(vec2(0.0)) * (1.0 + 0.0 * (s + c + stretch_ratio));\n"
				"}\n";
			return true;
		}
	}

	TEST_CLASS(WaveATrack3CpuDeltaHardeningTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(US_F01_AdaptivePairClampsEnforceStrictOrderAndExactInvalidChoiceKeys)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(US_F01_AdaptivePairClampsEnforceStrictOrderAndExactInvalidChoiceKeys)
		{
			ScopedChoiceNoticeReset noticeReset;

			// 1. Same-schema negative control: strictly ordered lo < hi pairs apply verbatim with zero InvalidChoice notices.
			{
				VpvTestSupport::ScopedTempDir dirValid("wA-t3-adap-ok");
				ConfigFile validCfg;
				Assert::IsTrue(LoadFreshIniInDir(dirValid,
					"[vprenderer.default]\n"
					"adaptive_edge_lo: 12\n"
					"adaptive_edge_hi: 48\n"
					"adaptive_grain_lo: 3\n"
					"adaptive_grain_hi: 9\n"
					"adaptive_motion_speed_lo: 0.4\n"
					"adaptive_motion_speed_hi: 2.2\n",
					validCfg,
					"VideoProcessor.cfg"));
				VpvRenderer::Fields okFields;
				VpvRendererSettings::ReadProfile(validCfg, "vprenderer.default", "default", false, okFields);
				Assert::AreEqual(12.0f, okFields.adaptive.edgeLo, 1e-5f);
				Assert::AreEqual(48.0f, okFields.adaptive.edgeHi, 1e-5f);
				Assert::AreEqual(3.0f, okFields.adaptive.grainLo, 1e-5f);
				Assert::AreEqual(9.0f, okFields.adaptive.grainHi, 1e-5f);
				Assert::AreEqual(0.4f, okFields.adaptive.motionSpeedLo, 1e-5f);
				Assert::AreEqual(2.2f, okFields.adaptive.motionSpeedHi, 1e-5f);
				Assert::AreEqual(static_cast<size_t>(0), InvalidChoice::SessionCount(),
					L"Negative control: valid ordered adaptive lo/hi pairs must emit zero InvalidChoice notices");
				Assert::IsTrue(InvalidChoice::SessionText().empty());
			}

			// 2. Interior inversion: hi <= lo clamps strictly above lo (+1.0, +0.5, +0.05) and reports exact schema keys
			//    ("adaptive_edge_hi", "adaptive_grain_hi", "adaptive_motion_speed_hi" — NEVER bogus "adaptive_motion_hi").
			{
				VpvTestSupport::ScopedTempDir dirInv("wA-t3-adap-inv");
				ConfigFile invCfg;
				Assert::IsTrue(LoadFreshIniInDir(dirInv,
					"[vprenderer.default]\n"
					"adaptive_edge_lo: 40\n"
					"adaptive_edge_hi: 10\n"
					"adaptive_grain_lo: 8\n"
					"adaptive_grain_hi: 2\n"
					"adaptive_motion_speed_lo: 2.0\n"
					"adaptive_motion_speed_hi: 0.5\n",
					invCfg,
					"VideoProcessor.cfg"));
				VpvRenderer::Fields invFields;
				VpvRendererSettings::ReadProfile(invCfg, "vprenderer.default", "default", false, invFields);
				Assert::IsTrue(invFields.adaptive.edgeHi > invFields.adaptive.edgeLo,
					L"Interior inverted adaptive_edge_hi must clamp strictly above adaptive_edge_lo");
				Assert::AreEqual(41.0f, invFields.adaptive.edgeHi, 1e-5f);
				Assert::IsTrue(invFields.adaptive.grainHi > invFields.adaptive.grainLo,
					L"Interior inverted adaptive_grain_hi must clamp strictly above adaptive_grain_lo");
				Assert::AreEqual(8.5f, invFields.adaptive.grainHi, 1e-5f);
				Assert::IsTrue(invFields.adaptive.motionSpeedHi > invFields.adaptive.motionSpeedLo,
					L"Interior inverted adaptive_motion_speed_hi must clamp strictly above adaptive_motion_speed_lo");
				Assert::AreEqual(2.05f, invFields.adaptive.motionSpeedHi, 1e-5f);

				Assert::AreEqual(static_cast<size_t>(3), InvalidChoice::SessionCount());
				const std::string text = InvalidChoice::SessionText();
				Assert::IsTrue(text.find("adaptive_edge_hi") != std::string::npos,
					L"SessionText must report exact schema key 'adaptive_edge_hi'");
				Assert::IsTrue(text.find("adaptive_grain_hi") != std::string::npos,
					L"SessionText must report exact schema key 'adaptive_grain_hi'");
				Assert::IsTrue(text.find("adaptive_motion_speed_hi") != std::string::npos,
					L"3af2242 regression guard: SessionText must report exact schema key 'adaptive_motion_speed_hi'");
				Assert::IsTrue(text.find("adaptive_motion_hi:") == std::string::npos &&
					text.find("adaptive_motion_hi ") == std::string::npos,
					L"3af2242 regression guard: SessionText must never emit non-existent key 'adaptive_motion_hi'");
			}

			// 3. Upper-bound saturation: lo == hi at schema ceiling saturates hi at [255, 64, 10] without exceeding schema max.
			InvalidChoice::ResetSessionForTests();
			{
				VpvTestSupport::ScopedTempDir dirCeil("wA-t3-adap-ceil");
				ConfigFile ceilCfg;
				Assert::IsTrue(LoadFreshIniInDir(dirCeil,
					"[vprenderer.default]\n"
					"adaptive_edge_lo: 255\n"
					"adaptive_edge_hi: 255\n"
					"adaptive_grain_lo: 64\n"
					"adaptive_grain_hi: 64\n"
					"adaptive_motion_speed_lo: 10\n"
					"adaptive_motion_speed_hi: 10\n",
					ceilCfg,
					"VideoProcessor.cfg"));
				VpvRenderer::Fields ceilFields;
				VpvRendererSettings::ReadProfile(ceilCfg, "vprenderer.default", "default", false, ceilFields);
				Assert::AreEqual(255.0f, ceilFields.adaptive.edgeHi, 1e-5f);
				Assert::AreEqual(64.0f, ceilFields.adaptive.grainHi, 1e-5f);
				Assert::AreEqual(10.0f, ceilFields.adaptive.motionSpeedHi, 1e-5f);
				Assert::AreEqual(static_cast<size_t>(3), InvalidChoice::SessionCount());
				Assert::IsTrue(InvalidChoice::SessionText().find("adaptive_motion_speed_hi") != std::string::npos);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(US_F02_TargetShaderPolicyClassicLocaleNumericValidationRejectsHexTrailingAndComma)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(US_F02_TargetShaderPolicyClassicLocaleNumericValidationRejectsHexTrailingAndComma)
		{
			ScopedClassicCppLocaleGuard localeGuard;
			// Best-effort comma-decimal C++ global locale probe: classic-imbued istringstream/ostringstream must stay immune.
			for (const char* locName : { "de-DE", "de_DE.UTF-8", "fr-FR", "German_Germany.1252" })
			{
				try
				{
					std::locale::global(std::locale(locName));
					break;
				}
				catch (...)
				{
				}
			}

			// Positive control: standard dot-decimal and scientific scalars parse and normalize in classic locale.
			{
				VpvTestSupport::ScopedTempDir dirOk("wA-t3-tsp-ok");
				ConfigFile okCfg;
				Assert::IsTrue(LoadFreshIniInDir(dirOk,
					"[shader.custom.sharpen]\n"
					"shader_type: custom\n"
					"param_strength: 0.7500\n"
					"param_bias: -1.25e-1\n"
					"param_clamp: 1.5\n"
					"cinema_only: true\n",
					okCfg,
					"vpv.cfg"));
				std::map<std::string, std::string> params;
				bool cinemaOnly = false;
				std::string err;
				Assert::IsTrue(Vpv::TargetShaderPolicy::ParseCustomShaderParameters(
					okCfg, "shader.custom.sharpen", params, cinemaOnly, err));
				Assert::IsTrue(err.empty());
				Assert::IsTrue(cinemaOnly);
				Assert::AreEqual(static_cast<size_t>(3), params.size());
				Assert::AreEqual(std::string("0.75"), params["strength"]);
				Assert::AreEqual(std::string("-0.125"), params["bias"]);
				Assert::AreEqual(std::string("1.5"), params["clamp"]);
				Assert::IsTrue(params["strength"].find(',') == std::string::npos,
					L"Normalized float output must always use classic '.' decimal separator");
			}

			// Negative controls (198b451 F-series): C99 hex floats ("0x1.8p+0", accepted by std::stod pre-198b451!),
			// trailing characters, comma decimals, and non-finite tokens must all fail closed.
			const char* const badValues[] = {
				"0x1.8p+0",
				"0x10",
				"0.75px",
				"0,75",
				"nan",
				"inf",
				"-inf",
				""
			};
			for (size_t i = 0; i < sizeof(badValues) / sizeof(badValues[0]); ++i)
			{
				VpvTestSupport::ScopedTempDir dirBad("wA-t3-tsp-bad");
				ConfigFile badCfg;
				Assert::IsTrue(LoadFreshIniInDir(dirBad,
					std::string("[shader.custom.sharpen]\nshader_type: custom\nparam_strength: ") + badValues[i] + "\n",
					badCfg,
					"vpv.cfg"));
				std::map<std::string, std::string> params;
				params["stale"] = "must_clear_or_reject";
				bool cinemaOnly = false;
				std::string err;
				const bool ok = Vpv::TargetShaderPolicy::ParseCustomShaderParameters(
					badCfg, "shader.custom.sharpen", params, cinemaOnly, err);
				const std::wstring wtok(badValues[i], badValues[i] + std::strlen(badValues[i]));
				Assert::IsFalse(ok, (L"ParseCustomShaderParameters must reject invalid token: " + wtok).c_str());
				Assert::IsFalse(err.empty(), (L"Rejected token must populate diagnostic error: " + wtok).c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(US_F04_SkeletonSettingsCustomLoaderMergesSidecarVpvCfgAndFailsClosedOnCorruptSidecar)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(US_F04_SkeletonSettingsCustomLoaderMergesSidecarVpvCfgAndFailsClosedOnCorruptSidecar)
		{
			// 1. Positive path: custom loader reads pure-Bill VideoProcessor.cfg while Vpv::Skeleton::Load(loader)
			//    automatically merges sibling vpv.cfg [vpv.skeleton] via SidecarConfig::LoadEffective.
			{
				VpvTestSupport::ScopedTempDir dir("wA-t3-skel-ok");
				const std::string hostPath = dir.path + "\\VideoProcessor.cfg";
				const std::string vpvPath = Vpv::SidecarConfig::ResolveVpvConfigPath(hostPath);
				Assert::IsTrue(WriteTextFile(hostPath,
					"[general]\n"
					"fullscreen: false\n"));
				Assert::IsTrue(WriteTextFile(vpvPath,
					"[vpv.skeleton]\n"
					"analysis_lane: on\n"
					"camera_link: report\n"
					"face_detect: on\n"
					"skeleton_gpu_gap: after_render\n"));

				const Vpv::Skeleton::Settings loaded = Vpv::Skeleton::Load(
					[&hostPath](ConfigFile& cfg) {
						return cfg.Load(hostPath.c_str(), ConfigFile::ReadPolicy::Fresh);
					});
				Assert::IsFalse(loaded.originalPathway);
				Assert::IsTrue(loaded.lane.mode == VpSkeleton::LaneSettings::Mode::On,
					L"198b451: Skeleton::Load(customLoader) must merge sibling vpv.cfg analysis_lane: on");
				Assert::IsTrue(loaded.camera == Vpv::Skeleton::CameraLinkMode::Report,
					L"198b451: Skeleton::Load(customLoader) must merge sibling vpv.cfg camera_link: report");
				Assert::IsTrue(loaded.faceDetect,
					L"198b451: Skeleton::Load(customLoader) must merge sibling vpv.cfg face_detect: on");
				Assert::IsTrue(loaded.gpuGap == Vpv::Skeleton::GpuGapMode::AfterRender);
				Assert::IsTrue(loaded.LaneWanted() && loaded.CameraWanted() && loaded.FaceWanted());
			}

			// 2. Same-host negative control A: sibling vpv.cfg with [vpv] pipeline_original_pathway: on suppresses Wanted() gates.
			{
				VpvTestSupport::ScopedTempDir dirOrig("wA-t3-skel-orig");
				const std::string hostPath = dirOrig.path + "\\VideoProcessor.cfg";
				const std::string vpvPath = Vpv::SidecarConfig::ResolveVpvConfigPath(hostPath);
				Assert::IsTrue(WriteTextFile(hostPath, "[general]\nfullscreen: false\n"));
				Assert::IsTrue(WriteTextFile(vpvPath,
					"[vpv]\n"
					"pipeline_original_pathway: on\n"
					"[vpv.skeleton]\n"
					"analysis_lane: on\n"
					"camera_link: report\n"
					"face_detect: on\n"));

				const Vpv::Skeleton::Settings loaded = Vpv::Skeleton::Load(
					[&hostPath](ConfigFile& cfg) {
						return cfg.Load(hostPath.c_str(), ConfigFile::ReadPolicy::Fresh);
					});
				Assert::IsTrue(loaded.originalPathway);
				Assert::IsFalse(loaded.LaneWanted(),
					L"Negative control: pipeline_original_pathway: on in vpv.cfg must force LaneWanted() false");
				Assert::IsFalse(loaded.CameraWanted());
				Assert::IsFalse(loaded.FaceWanted());
			}

			// 3. Same-host negative control B: malformed/duplicate sibling vpv.cfg fails closed to all-off Settings().
			{
				VpvTestSupport::ScopedTempDir dirBad("wA-t3-skel-bad");
				const std::string hostPath = dirBad.path + "\\VideoProcessor.cfg";
				const std::string vpvPath = Vpv::SidecarConfig::ResolveVpvConfigPath(hostPath);
				Assert::IsTrue(WriteTextFile(hostPath, "[general]\nfullscreen: false\n"));
				Assert::IsTrue(WriteTextFile(vpvPath,
					"[vpv.skeleton]\n"
					"analysis_lane: on\n"
					"analysis_lane: off\n" // duplicate key warning -> LoadEffective fails closed
					"unterminated_garbage_line_without_colon\n"));

				const Vpv::Skeleton::Settings failClosed = Vpv::Skeleton::Load(
					[&hostPath](ConfigFile& cfg) {
						return cfg.Load(hostPath.c_str(), ConfigFile::ReadPolicy::Fresh);
					});
				Assert::IsTrue(failClosed.lane.mode == VpSkeleton::LaneSettings::Mode::Off,
					L"198b451 negative control: malformed sibling vpv.cfg must fail closed to default Off Settings()");
				Assert::IsTrue(failClosed.camera == Vpv::Skeleton::CameraLinkMode::Off);
				Assert::IsFalse(failClosed.faceDetect);
				Assert::IsTrue(failClosed.gpuGap == Vpv::Skeleton::GpuGapMode::Off);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(US_F05_BuildPipelineSlotsPlanBypassesPipelineSlotsOffOnOriginalPathwayWithVpvControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(US_F05_BuildPipelineSlotsPlanBypassesPipelineSlotsOffOnOriginalPathwayWithVpvControl)
		{
			auto findPipelineSettingsFallback = [](const OutputSegments::PipelineSlotsPlan& plan)
				-> const FallbackCatalog::Decision*
			{
				for (size_t i = 0; i < plan.fallbacks.size(); ++i)
				{
					if (plan.fallbacks[i].id == "pipeline settings")
						return &plan.fallbacks[i];
				}
				return nullptr;
			};

			VpvRenderer::Fields baseFields;
			baseFields.temporalDetail = "on";
			baseFields.pipelineSlotsOff = "output.presentation, repair.deband, unknown.nonexistent_slot";

			// 1. Same-input negative control (VP-V pathway, pipelineOriginalPathway == false):
			//    valid slots "output.presentation" & "repair.deband" are disabled AND unknown token engages "pipeline settings" fallback.
			VpvRenderer::Fields vpvFields = baseFields;
			vpvFields.pipelineOriginalPathway = false;
			const OutputSegments::PipelineSlotsPlan vpvPlan = OutputSegments::BuildPipelineSlotsPlan(vpvFields);
			Assert::IsFalse(vpvPlan.next.OriginalPathway());
			Assert::IsFalse(vpvPlan.next.Enabled(PipelineSlots::Id::OutputPresentation),
				L"Negative control (VP-V pathway): pipeline_slots_off must disable output.presentation");
			Assert::IsFalse(vpvPlan.next.Enabled(PipelineSlots::Id::RepairDeband),
				L"Negative control (VP-V pathway): pipeline_slots_off must disable repair.deband");
			const FallbackCatalog::Decision* vpvFb = findPipelineSettingsFallback(vpvPlan);
			Assert::IsNotNull(vpvFb);
			Assert::IsTrue(vpvFb->engaged,
				L"Negative control (VP-V pathway): unknown token in pipeline_slots_off must engage 'pipeline settings' fallback");
			Assert::IsTrue(vpvFb->reason.find("unknown.nonexistent_slot") != std::string::npos);

			// 2. Original pathway (198b451 OutputSegments.cpp:1352-1362, pipelineOriginalPathway == true):
			//    EXACT same pipelineSlotsOff string is completely bypassed — Origin::Mixed slot (output.presentation)
			//    stays Enabled (true), Origin::Vp slot (repair.deband) is disabled by ApplyOriginalPathway(),
			//    and "pipeline settings" fallback stays Released!
			VpvRenderer::Fields origFields = baseFields;
			origFields.pipelineOriginalPathway = true;
			const OutputSegments::PipelineSlotsPlan origPlan = OutputSegments::BuildPipelineSlotsPlan(origFields);
			Assert::IsTrue(origPlan.next.OriginalPathway());
			Assert::IsTrue(origPlan.next.Enabled(PipelineSlots::Id::OutputPresentation),
				L"198b451: Original pathway must bypass pipeline_slots_off without disabling mixed/upstream slots");
			Assert::IsFalse(origPlan.next.Enabled(PipelineSlots::Id::RepairDeband),
				L"Original pathway ApplyOriginalPathway() disables Origin::Vp slots");
			Assert::IsFalse(origPlan.next.Runs(PipelineSlots::Id::RepairDeband),
				L"Original pathway still suppresses Vp-origin slot execution via OriginalPathway()");
			const FallbackCatalog::Decision* origFb = findPipelineSettingsFallback(origPlan);
			Assert::IsNotNull(origFb);
			Assert::IsFalse(origFb->engaged,
				L"198b451: Original pathway must release 'pipeline settings' fallback instead of parsing pipeline_slots_off");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(US_OD_CalibrationControllerStartPhaseCancelRecordsCancelledStatusBeforeCreateMeter)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(US_OD_CalibrationControllerStartPhaseCancelRecordsCancelledStatusBeforeCreateMeter)
		{
			VpvTestSupport::ScopedTempDir dir("wA-t3-cal-cancel");
			const std::string hostPath = dir.path + "\\VideoProcessor.cfg";
			const std::string vpvPath = Vpv::SidecarConfig::ResolveVpvConfigPath(hostPath);
			Assert::IsTrue(WriteTextFile(hostPath,
				"[general]\r\n"
				"fullscreen: false\r\n"
				"[vprenderer.color.Rec709]\r\n"
				"calibration_lut_enabled: false\r\n"
				"calibration_lut_bt709: none\r\n"
				"output_gamma: 2.2\r\n"));
			Assert::IsTrue(WriteTextFile(vpvPath,
				"[projector.default]\r\n"
				"protocol: barco_ascii\r\n"
				"port: COM7\r\n"
				"cntr_max_usable: 74\r\n"
				"dmd_clip_cntr: 59\r\n"
				"[led_drive.default]\r\n"
				"[calibration]\r\n"
				"meter_model: simulated\r\n"
				"warmup_minutes: 0\r\n"));

			auto runStartPhaseProbe = [&](bool sendCancelWhileOpeningProjector, int& outMeterCalls) -> Calibration::SessionStatus
			{
				outMeterCalls = 0;
				std::atomic<int> meterCalls{ 0 };
				std::shared_ptr<StartPhaseBarrierPair> gate = std::make_shared<StartPhaseBarrierPair>();
				Calibration::ManualClock clock;

				Calibration::CalibrationController::Hooks hooks;
				hooks.configPath = [hostPath]() { return hostPath; };
				hooks.renderer = []() { return std::shared_ptr<IVideoRenderer>(); };
				hooks.clock = &clock;
				hooks.projectorFactory = [gate](const LedDrive::ProjectorConfig&, std::string&)
				{
					gate->onEnteredPromise.set_value();
					(void)gate->allowProceedFuture.wait_for(std::chrono::seconds(5));
					return std::unique_ptr<Calibration::IProjectorControl>(new MinimalFakeProjector());
				};
				hooks.meterFactory = [&meterCalls](
					const Calibration::CalibrationSettings&,
					Calibration::IPatternSink&,
					double&,
					std::string& error)
				{
					meterCalls.fetch_add(1, std::memory_order_acq_rel);
					error = "no meter (uncancelled negative control)";
					return std::unique_ptr<Calibration::IMeter>();
				};

				Calibration::CalibrationController controller(hooks);
				struct ScopedControllerShutdown
				{
					Calibration::CalibrationController& c;
					std::shared_ptr<StartPhaseBarrierPair> g;
					~ScopedControllerShutdown()
					{
						if (g && !g->proceedSignaled.exchange(true))
							g->allowProceedPromise.set_value();
						c.Shutdown();
					}
				} shutdownGuard{ controller, gate };

				Calibration::SessionStatus initialStatus;
				Assert::IsTrue(Calibration::ParseStatus(controller.Handle("start", "kind: led"), initialStatus));
				Assert::IsTrue(initialStatus.step == Calibration::SessionStep::OpeningMeter);
				Assert::AreEqual(std::string("starting"), initialStatus.message);
				Assert::IsTrue((gate->onEnteredFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready), L"RunWorker must enter projectorFactory asynchronously");

				if (sendCancelWhileOpeningProjector)
				{
					const std::string cancelReply = controller.Handle("cancel", "");
					Assert::IsTrue(cancelReply.find("error:") == std::string::npos,
						L"cancel while starting LED projector open must succeed");
				}

				if (!gate->proceedSignaled.exchange(true)) gate->allowProceedPromise.set_value();

				Calibration::SessionStatus finalStatus;
				for (int i = 0; i < 400; ++i)
				{
					Assert::IsTrue(Calibration::ParseStatus(controller.Handle("status", ""), finalStatus));
					if (!controller.Active() && finalStatus.message != "starting")
						break;
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				outMeterCalls = meterCalls.load(std::memory_order_acquire);
				return finalStatus;
			};

			// 1. Positive check (3af2242 CalibrationController.cpp:503-513): cancel queued before line 503
			//    aborts before CreateMeter and records SessionStep::Cancelled + "Calibration cancelled."
			//    (pre-3af2242 left startFailed == false so status silently reverted to SessionStep::Idle!).
			int cancelledMeterCalls = -1;
			const Calibration::SessionStatus cancelled = runStartPhaseProbe(true, cancelledMeterCalls);
			Assert::AreEqual(0, cancelledMeterCalls,
				L"3af2242: startCancel before sink handoff must return before invoking CreateMeter");
			Assert::AreEqual(std::string("led"), cancelled.kind);
			Assert::IsTrue(cancelled.step == Calibration::SessionStep::Cancelled,
				L"3af2242: start-phase cancel must record SessionStep::Cancelled (never revert to Idle)");
			Assert::AreEqual(std::string("Calibration cancelled."), cancelled.message);

			// 2. Same-input negative control: without cancel, RunWorker proceeds past line 503 into CreateMeter.
			int controlMeterCalls = 0;
			const Calibration::SessionStatus uncancelled = runStartPhaseProbe(false, controlMeterCalls);
			Assert::AreEqual(1, controlMeterCalls,
				L"Negative control: uncancelled LED start must proceed past line 503 into CreateMeter");
			Assert::IsTrue(uncancelled.step == Calibration::SessionStep::Failed);
			Assert::AreEqual(std::string("no meter (uncancelled negative control)"), uncancelled.message);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Pack04_RealSlotContractsDefaultOrderValidationAndPrecedenceRejection)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Pack04_RealSlotContractsDefaultOrderValidationAndPrecedenceRejection)
		{
			// Calls real compiled PipelineSlots::ContractOf and PipelineSlots::Validate directly (zero local-lambda contract overrides).
			const std::vector<PipelineSlots::Id> defOrder = PipelineSlots::DefaultOrder();
			std::string reason = "preset";
			Assert::IsTrue(PipelineSlots::Validate(defOrder, &reason),
				L"Real PipelineSlots::Validate(DefaultOrder()) must pass");
			Assert::AreEqual(std::string(), reason);

			const PipelineSlots::Contract texRestoreC = PipelineSlots::ContractOf(PipelineSlots::Id::RepairTextureRestore);
			Assert::IsTrue(texRestoreC.movable && texRestoreC.needsVectors && texRestoreC.stateful && texRestoreC.modifies,
				L"Real ContractOf(RepairTextureRestore) must require vectors, modify picture, and be stateful");

			const PipelineSlots::Contract ditherC = PipelineSlots::ContractOf(PipelineSlots::Id::OutputDither);
			Assert::IsTrue(!ditherC.movable && ditherC.stateful && ditherC.allowAfterFrameVarying && ditherC.modifies,
				L"Real ContractOf(OutputDither) must carry explicit statefulExceptionReason downstream of frameVaryingParams");
			Assert::IsTrue(ditherC.statefulExceptionReason != nullptr && ditherC.statefulExceptionReason[0] != '\0');

			// Negative control 1 (real PipelineSlots::Validate): moving vector-requiring RepairTextureRestore before MotionEstimation fails.
			{
				std::vector<PipelineSlots::Id> beforeMotion = defOrder;
				const auto trIt = std::find(beforeMotion.begin(), beforeMotion.end(), PipelineSlots::Id::RepairTextureRestore);
				Assert::IsTrue(trIt != beforeMotion.end());
				beforeMotion.erase(trIt);
				const auto meIt = std::find(beforeMotion.begin(), beforeMotion.end(), PipelineSlots::Id::MotionEstimation);
				Assert::IsTrue(meIt != beforeMotion.end());
				beforeMotion.insert(meIt, PipelineSlots::Id::RepairTextureRestore);

				std::string err1;
				Assert::IsFalse(PipelineSlots::Validate(beforeMotion, &err1),
					L"Real PipelineSlots::Validate must reject vector-consuming RepairTextureRestore before MotionEstimation");
				Assert::IsTrue(err1.find("repair.texture_restore") != std::string::npos &&
					err1.find("motion.estimation") != std::string::npos);
			}

			// Negative control 2 (real PipelineSlots::Validate): violating HardRules() (DriveLedCompensation before DriveLedMeasure) fails.
			{
				std::vector<PipelineSlots::Id> swappedLed = defOrder;
				const auto measIt = std::find(swappedLed.begin(), swappedLed.end(), PipelineSlots::Id::DriveLedMeasure);
				const auto compIt = std::find(swappedLed.begin(), swappedLed.end(), PipelineSlots::Id::DriveLedCompensation);
				Assert::IsTrue(measIt != swappedLed.end() && compIt != swappedLed.end() && measIt < compIt);
				std::iter_swap(measIt, compIt);

				std::string err2;
				Assert::IsFalse(PipelineSlots::Validate(swappedLed, &err2),
					L"Real PipelineSlots::Validate must reject DriveLedCompensation placed before DriveLedMeasure");
				Assert::IsTrue(err2.find("drive.led_measure") != std::string::npos ||
					err2.find("drive.led_compensation") != std::string::npos);
			}

			// Negative control 3 (real PipelineSlots::Validate): placing stateful RepairTextureRestore after ColourToneGamut
			// (frameVaryingParams = true without allowAfterFrameVarying) fails closed.
			{
				std::vector<PipelineSlots::Id> afterFv = defOrder;
				const auto trIt = std::find(afterFv.begin(), afterFv.end(), PipelineSlots::Id::RepairTextureRestore);
				Assert::IsTrue(trIt != afterFv.end());
				afterFv.erase(trIt);
				const auto fvIt = std::find(afterFv.begin(), afterFv.end(), PipelineSlots::Id::ColourToneGamut);
				Assert::IsTrue(fvIt != afterFv.end());
				afterFv.insert(fvIt + 1, PipelineSlots::Id::RepairTextureRestore);

				std::string err3;
				Assert::IsFalse(PipelineSlots::Validate(afterFv, &err3),
					L"Real PipelineSlots::Validate must reject RepairTextureRestore moved past ColourToneGamut");
				Assert::IsTrue(err3.find("repair.texture_restore") != std::string::npos);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TDPatch05_Prod10AlignedSharpnessCellEnergyAndGrainContaminatedOlsDetrending)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TDPatch05_Prod10AlignedSharpnessCellEnergyAndGrainContaminatedOlsDetrending)
		{
			// Exercises the real cell-energy -> log-ratio -> OLS window detrending pipeline:
			//   MeasureAlignedSharpnessFromCellEnergies -> AlignedSharpnessTracker::PushPairAndBuildEvidence
			// across 60 frames with:
			//   - asymmetric P=3 GOP clean energy modulation [160.0, 80.0, 40.0] (10-bit code^2 units),
			//   - exponential scene-contrast decay exp(-0.08 * t) (inducing linear -0.08/frame log-sharpness drift),
			//   - additive uncorrelated film-grain variance sigma_g^2 = 220.0 contaminating both M and H bands.
			constexpr size_t kCells = 16u;
			constexpr int kSourceBits = 10;
			constexpr double kGrainVar = 220.0;
			const TdV2::BandWhiteNoiseGains gains = TdV2::ComputeBandWhiteNoiseGains(0.0);
			const double gopClean[3] = { 160.0, 80.0, 40.0 };

			const std::vector<double> zeroVx(kCells, 0.0);
			const std::vector<double> zeroVy(kCells, 0.0);
			const std::vector<uint8_t> validMask(kCells, uint8_t(1));
			const std::vector<double> grainVec(kCells, kGrainVar);

			TdV2::AlignedSharpnessTracker trkGrainSubtracted;
			TdV2::AlignedSharpnessTracker trkNaiveNoGrainSub;
			std::vector<double> scoresProtected(60u, 0.5);
			std::vector<double> scoresNaiveNoGrainSub(60u, 0.5);
			double rawUndetrendedSum = 0.0;

			std::vector<double> prevMid(kCells, 0.0);
			std::vector<double> prevFine(kCells, 0.0);

			for (int t = 0; t < 60; ++t)
			{
				const double cleanE = gopClean[t % 3] * std::exp(-0.08 * static_cast<double>(t));
				std::vector<double> curMid(kCells, 0.0);
				std::vector<double> curFine(kCells, 0.0);
				for (size_t c = 0; c < kCells; ++c)
				{
					// Small deterministic spatial variation across cells above 0-dB 1-LSB texture floor.
					const double cellScale = 0.90 + 0.015 * static_cast<double>(c);
					curMid[c] = cellScale * (0.55 * cleanE) + kGrainVar * gains.mid;
					curFine[c] = cellScale * (0.45 * cleanE) + kGrainVar * gains.fine;
				}

				TdV2::AlignedSharpnessSummary sumProt{};
				TdV2::AlignedSharpnessSummary sumNaive{};
				if (t > 0)
				{
					sumProt = TdV2::MeasureAlignedSharpnessFromCellEnergies(
						curMid, curFine, prevMid, prevFine, zeroVx, zeroVy, validMask,
						nullptr, &grainVec, kSourceBits);
					// Same-input Negative Control B: omitting P10g retainedGrainVar leaves grain floor unsubtracted.
					sumNaive = TdV2::MeasureAlignedSharpnessFromCellEnergies(
						curMid, curFine, prevMid, prevFine, zeroVx, zeroVy, validMask,
						nullptr, nullptr, kSourceBits);
					Assert::IsTrue(sumProt.valid && sumProt.trustedCellCount == kCells);
					Assert::IsTrue(sumNaive.valid && sumNaive.trustedCellCount == kCells);
					rawUndetrendedSum += sumProt.relativeSharpnessR;
				}

				scoresProtected[static_cast<size_t>(t)] = trkGrainSubtracted.PushPairAndBuildEvidence(
					static_cast<uint64_t>(t), sumProt, nullptr, false, false, kSourceBits).qualityScore;
				scoresNaiveNoGrainSub[static_cast<size_t>(t)] = trkNaiveNoGrainSub.PushPairAndBuildEvidence(
					static_cast<uint64_t>(t), sumNaive, nullptr, false, false, kSourceBits).qualityScore;

				prevMid = curMid;
				prevFine = curFine;
			}

			// At cycle t = 57 (Peak), 58 (Mid), 59 (Valley), clean energy has decayed by exp(-0.08*57) ~ 0.0105
			// (~1.7 code^2, >100x smaller than the 220.0 grain variance floor!), yet P10g subtraction + PROD-10
			// causal OLS detrending preserves strict Peak > Mid > Valley ordering and > 0.30 Peak-Valley separation!
			const double protPeak57 = scoresProtected[57];
			const double protMid58 = scoresProtected[58];
			const double protVal59 = scoresProtected[59];
			const double protSpread = protPeak57 - protVal59;
			Assert::IsTrue(protPeak57 > protMid58 && protMid58 > protVal59,
				L"Grain-subtracted + OLS-detrended pipeline must preserve strict Peak > Mid > Valley ordering at t=57..59");
			Assert::IsTrue(protSpread > 0.30,
				L"Grain-subtracted + OLS-detrended pipeline must retain > 0.30 Peak-vs-Valley qualityScore separation");
			Assert::AreEqual(scoresProtected[15], protPeak57, 1e-6,
				L"Multiplicative exp(-0.08*t) decay is exact linear drift in log-energy, so OLS peak score stays time-invariant");

			// Negative control A: un-detrended running log-sharpness sum collapses tanh score below 0.02 under exp(-0.08*t) decay.
			const double rawUndetrendedScore = 0.5 + 0.5 * std::tanh(rawUndetrendedSum);
			Assert::IsTrue(rawUndetrendedScore < 0.02,
				L"Negative control A: un-detrended running sum collapses to < 0.02 under exponential contrast decay");

			// Negative control B: un-subtracted grain floor drowns the decayed GOP modulation, collapsing Peak-Valley spread > 10x.
			const double naiveSpread = scoresNaiveNoGrainSub[57] - scoresNaiveNoGrainSub[59];
			Assert::IsTrue(naiveSpread < 0.05 && protSpread > 6.0 * naiveSpread,
				L"Negative control B: omitting retainedGrainVar subtraction collapses Peak-vs-Valley separation into grain floor");
		}
	};

	TEST_CLASS(WaveATrack3GpuWarpDeltaHardeningTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(US_TdBug1_GpuLumaSetConfigClearsStaleAnchorAndSameRoleStatsOnLiveDisable)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(US_TdBug1_GpuLumaSetConfigClearsStaleAnchorAndSameRoleStatsOnLiveDisable)
		{
			WarpComputeScope wf;
			wf.AssertReady();

			constexpr int kW = 64;
			constexpr int kH = 64;
			constexpr int kCW = kW / 16;
			constexpr int kCH = kH / 16;

			const TdV2::TdV2Plane frame1 = MakeWavePlane(kW, kH, 500.0, 28.0, 0.45, 0.35, 0.0);
			const TdV2::TdV2Plane frame2 = MakeBoxBlurredPlane(MakeWavePlane(kW, kH, 500.0, 24.0, 0.45, 0.35, 0.25), 1);
			const TdV2::TdV2Plane frame3 = MakeBoxBlurredPlane(MakeWavePlane(kW, kH, 500.0, 22.0, 0.45, 0.35, 0.50), 2);
			const TdV2::CellMotionField zeroMv =
				TdV2::CellMotionField::Uniform(kCW, kCH, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Still);

			auto makeLumaInput = [&](uint64_t seq, const TdV2::TdV2Plane& p)
			{
				TdV2::FrameProcessInput in{};
				in.seq = seq;
				in.receivedY = p;
				in.hasCleanSplit = true;
				in.cleanY = p;
				in.activeRect = TdV2::ActiveRect{ 0, 0, kW, kH };
				in.hasStepPrior = true;
				in.estimatedStepDelta = 12.0;
				return in;
			};

			// ---- Part A: TdV2GpuEngine::SetConfig(enableAnchoredCarry: true -> false -> true) clears GPU anchor ----
			{
				TdV2::Config cfgOn = TdV2::MakeRealTime4k60Preset(TdV2::Mode::On);
				cfgOn.enableAnchoredCarry = true;
				cfgOn.enableDpbDetailBankV2 = true;
				cfgOn.enableCarryForward = false;
				cfgOn.enableA2eEmpiricalPrior = false;
				cfgOn.enableTwoFrameSameRoleStatsPool = false;
				cfgOn.sourceBits = 10;

				TdV2::Config cfgOff = cfgOn;
				cfgOff.enableAnchoredCarry = false;

				VpSkeleton::PlTexBackend backend(wf.gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
					TdV2::Gpu::TdV2GpuEngine::ArenaRequestsForConfig(wf.gpu, kW, kH, cfgOn), VpSkeleton::Tier::T1)));

				TdV2::Gpu::TdV2GpuEngine engToggle(cfgOn);
				TdV2::Gpu::TdV2GpuEngine engContinuous(cfgOn);
				TdV2::Gpu::TdV2GpuEngine engNeverAnchored(cfgOff);
				ScopedEngineGpuRelease<TdV2::Gpu::TdV2GpuEngine> gToggle{ &engToggle, wf.gpu };
				ScopedEngineGpuRelease<TdV2::Gpu::TdV2GpuEngine> gCont{ &engContinuous, wf.gpu };
				ScopedEngineGpuRelease<TdV2::Gpu::TdV2GpuEngine> gNever{ &engNeverAnchored, wf.gpu };

				// Frame 1: confirmed peak seeds GPU anchor on engToggle and engContinuous (not on engNeverAnchored).
				TdV2::FrameProcessInput in1 = makeLumaInput(1u, frame1);
				in1.isConfirmedPeak = true;
				in1.frameRole = QualityPattern::FrameRole::Peak;
				arena.BeginFrame();
				Assert::IsTrue(engToggle.ProcessFrame(wf.gpu, wf.dispatch, in1, &arena).succeeded);
				arena.BeginFrame();
				Assert::IsTrue(engContinuous.ProcessFrame(wf.gpu, wf.dispatch, in1, &arena).succeeded);
				arena.BeginFrame();
				Assert::IsTrue(engNeverAnchored.ProcessFrame(wf.gpu, wf.dispatch, in1, &arena).succeeded);

				// Frame 2: non-peak frame uses Frame 1 anchor on both anchored GPU engines.
				TdV2::FrameProcessInput in2 = makeLumaInput(2u, frame2);
				in2.frameRole = QualityPattern::FrameRole::NonReference;
				in2.prevPeak.cleanPlane = &frame1;
				in2.prevPeak.motion = &zeroMv;
				in2.hasAnchorComposedMotion = true;
				in2.anchorComposedMotion = zeroMv;
				arena.BeginFrame();
				const TdV2::Gpu::GpuProcessResult rTog2 = engToggle.ProcessFrame(wf.gpu, wf.dispatch, in2, &arena);
				arena.BeginFrame();
				const TdV2::Gpu::GpuProcessResult rCont2 = engContinuous.ProcessFrame(wf.gpu, wf.dispatch, in2, &arena);
				arena.BeginFrame();
				Assert::IsTrue(engNeverAnchored.ProcessFrame(wf.gpu, wf.dispatch, in2, &arena).succeeded);
				Assert::IsTrue(rTog2.succeeded && rCont2.succeeded);

				// Live toggle enableAnchoredCarry true -> false -> true on engToggle; enable true on engNeverAnchored (empty anchor).
				engToggle.SetConfig(cfgOff);
				engToggle.SetConfig(cfgOn);
				engNeverAnchored.SetConfig(cfgOn);

				// Frame 3: prevPeak = frame2 (different from Frame 1 anchor!) + anchorComposedMotion supplied.
				// If SetConfig(cfgOff) failed to clear GPU hasAnchor_ (pre-3af2242 bug!), engToggle would fuse stale Frame 1 anchor!
				TdV2::FrameProcessInput in3 = makeLumaInput(3u, frame3);
				in3.frameRole = QualityPattern::FrameRole::NonReference;
				in3.prevPeak.cleanPlane = &frame2;
				in3.prevPeak.motion = &zeroMv;
				in3.hasAnchorComposedMotion = true;
				in3.anchorComposedMotion = zeroMv;

				arena.BeginFrame();
				const TdV2::Gpu::GpuProcessResult resToggle3 = engToggle.ProcessFrame(wf.gpu, wf.dispatch, in3, &arena);
				arena.BeginFrame();
				const TdV2::Gpu::GpuProcessResult resNever3 = engNeverAnchored.ProcessFrame(wf.gpu, wf.dispatch, in3, &arena);
				arena.BeginFrame();
				const TdV2::Gpu::GpuProcessResult resCont3 = engContinuous.ProcessFrame(wf.gpu, wf.dispatch, in3, &arena);

				Assert::IsTrue(resToggle3.succeeded && resNever3.succeeded && resCont3.succeeded);
				Assert::IsFalse(resToggle3.anchoredCarryUsed,
					L"3af2242 GPU Luma: after enableAnchoredCarry true->false->true, Frame 3 must NOT use stale Frame 1 GPU anchor");
				Assert::IsTrue(resCont3.anchoredCarryUsed,
					L"Negative control: uninterrupted TdV2GpuEngine MUST use Frame 1 GPU anchor on Frame 3");
				Assert::IsTrue(MaxAbsPlaneDiff(resToggle3.outputY, resNever3.outputY) <= 1e-5,
					L"3af2242 GPU Luma: toggled engine output must match unseeded baseline on WARP");
				Assert::IsTrue(MaxAbsPlaneDiff(resCont3.outputY, resToggle3.outputY) > 1e-3,
					L"Negative control: uninterrupted GPU anchor fusion must measurably diverge from cleared-anchor output");

				arena.Release();
			}

			// ---- Part B: TdV2GpuEngine::SetConfig(enableTwoFrameSameRoleStatsPool: true -> false -> true) clears GPU stats ----
			{
				TdV2::Config poolOn = TdV2::MakeRealTime4k60Preset(TdV2::Mode::On);
				poolOn.enableAnchoredCarry = false;
				poolOn.enableCarryForward = false;
				poolOn.enableA2eEmpiricalPrior = false;
				poolOn.enableBandRingCache = false;
				poolOn.enableTwoFrameSameRoleStatsPool = true;
				poolOn.sourceBits = 10;

				TdV2::Config poolOff = poolOn;
				poolOff.enableTwoFrameSameRoleStatsPool = false;

				VpSkeleton::PlTexBackend backend(wf.gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
					TdV2::Gpu::TdV2GpuEngine::ArenaRequestsForConfig(wf.gpu, kW, kH, poolOn), VpSkeleton::Tier::T1)));

				TdV2::Gpu::TdV2GpuEngine engPoolReset(poolOn);
				TdV2::Gpu::TdV2GpuEngine engPoolCont(poolOn);
				TdV2::Gpu::TdV2GpuEngine engPoolNeverOn(poolOff);
				ScopedEngineGpuRelease<TdV2::Gpu::TdV2GpuEngine> gReset{ &engPoolReset, wf.gpu };
				ScopedEngineGpuRelease<TdV2::Gpu::TdV2GpuEngine> gCont{ &engPoolCont, wf.gpu };
				ScopedEngineGpuRelease<TdV2::Gpu::TdV2GpuEngine> gNever{ &engPoolNeverOn, wf.gpu };

				const TdV2::TdV2Plane poolFrame2 = MakeWavePlane(kW, kH, 500.0, 26.0, 0.45, 0.35, 0.0);
				const TdV2::TdV2Plane poolFrame3 = MakeBoxBlurredPlane(MakeWavePlane(kW, kH, 500.0, 18.0, 0.45, 0.35, 0.0), 2);

				TdV2::FrameProcessInput pIn2 = makeLumaInput(2u, poolFrame2);
				pIn2.frameRole = QualityPattern::FrameRole::NonReference;
				pIn2.prevPeak.cleanPlane = &frame1;
				pIn2.prevPeak.motion = &zeroMv;

				arena.BeginFrame();
				Assert::IsTrue(engPoolReset.ProcessFrame(wf.gpu, wf.dispatch, pIn2, &arena).succeeded);
				arena.BeginFrame();
				Assert::IsTrue(engPoolCont.ProcessFrame(wf.gpu, wf.dispatch, pIn2, &arena).succeeded);
				arena.BeginFrame();
				Assert::IsTrue(engPoolNeverOn.ProcessFrame(wf.gpu, wf.dispatch, pIn2, &arena).succeeded);

				engPoolReset.SetConfig(poolOff);
				engPoolReset.SetConfig(poolOn);
				engPoolNeverOn.SetConfig(poolOn);

				TdV2::FrameProcessInput pIn3 = makeLumaInput(3u, poolFrame3);
				pIn3.frameRole = QualityPattern::FrameRole::NonReference;
				pIn3.prevPeak.cleanPlane = &frame1;
				pIn3.prevPeak.motion = &zeroMv;

				arena.BeginFrame();
				const TdV2::Gpu::GpuProcessResult rReset = engPoolReset.ProcessFrame(wf.gpu, wf.dispatch, pIn3, &arena);
				arena.BeginFrame();
				const TdV2::Gpu::GpuProcessResult rNever = engPoolNeverOn.ProcessFrame(wf.gpu, wf.dispatch, pIn3, &arena);
				arena.BeginFrame();
				const TdV2::Gpu::GpuProcessResult rCont = engPoolCont.ProcessFrame(wf.gpu, wf.dispatch, pIn3, &arena);

				Assert::IsTrue(rReset.succeeded && rNever.succeeded && rCont.succeeded);
				Assert::IsTrue(MaxAbsPlaneDiff(rReset.outputY, rNever.outputY) <= 1e-5,
					L"3af2242 GPU Luma: SetConfig(enableTwoFrameSameRoleStatsPool=false->true) must clear GPU prevRoleStats");
				Assert::IsTrue(MaxAbsPlaneDiff(rCont.outputY, rNever.outputY) > 1e-4,
					L"Negative control: uninterrupted GPU two-frame same-role stats pooling must measurably alter Frame 3 output");

				arena.Release();
			}

			wf.AssertCleanLog(L"US_TdBug1_GpuLumaSetConfigClearsStaleAnchorAndSameRoleStatsOnLiveDisable");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(US_High1_GpuChromaSetConfigClearsStaleChromaAnchorOnLiveDisable)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(US_High1_GpuChromaSetConfigClearsStaleChromaAnchorOnLiveDisable)
		{
			WarpComputeScope wf;
			wf.AssertReady();

			constexpr int kW = 64;
			constexpr int kH = 64;
			constexpr int kChW = kW / 2;
			constexpr int kChH = kH / 2;
			constexpr int kCW = kW / 16;
			constexpr int kCH = kH / 16;

			const TdV2::TdV2Plane anchorCb = MakeWavePlane(kChW, kChH, 512.0, 26.0, 0.45, 0.35, 0.0);
			const TdV2::TdV2Plane anchorCr = MakeWavePlane(kChW, kChH, 512.0, 22.0, 0.35, 0.45, 0.4);
			const TdV2::TdV2Plane frame2Cb = MakeBoxBlurredPlane(anchorCb, 1);
			const TdV2::TdV2Plane frame2Cr = MakeBoxBlurredPlane(anchorCr, 1);
			const TdV2::TdV2Plane frame3Cb = MakeBoxBlurredPlane(anchorCb, 2);
			const TdV2::TdV2Plane frame3Cr = MakeBoxBlurredPlane(anchorCr, 2);
			const TdV2::CellMotionField zeroMv =
				TdV2::CellMotionField::Uniform(kCW, kCH, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Still);

			TdV2::Config cfgOn = TdV2::MakeRealTime4k60Preset(TdV2::Mode::On);
			cfgOn.enableAnchoredCarry = true;
			cfgOn.enableDpbDetailBankV2 = true;
			cfgOn.enableA2eEmpiricalPrior = false;
			cfgOn.sourceBits = 10;

			TdV2::Config cfgOff = cfgOn;
			cfgOff.enableAnchoredCarry = false;

			VpSkeleton::PlTexBackend backend(wf.gpu);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
			Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
				TdV2::Gpu::TdV2ChromaGpuEngine::ArenaRequestsForConfig(
					wf.gpu, kW, kH, TdV2::ChromaSubsampling::Yuv420, TdV2::DeliveredChromaFormat::Yuv420, cfgOn),
				VpSkeleton::Tier::T1)));

			TdV2::Gpu::TdV2ChromaGpuEngine engToggle(cfgOn);
			TdV2::Gpu::TdV2ChromaGpuEngine engContinuous(cfgOn);
			TdV2::Gpu::TdV2ChromaGpuEngine engCold(cfgOn);
			ScopedEngineGpuRelease<TdV2::Gpu::TdV2ChromaGpuEngine> gToggle{ &engToggle, wf.gpu };
			ScopedEngineGpuRelease<TdV2::Gpu::TdV2ChromaGpuEngine> gCont{ &engContinuous, wf.gpu };
			ScopedEngineGpuRelease<TdV2::Gpu::TdV2ChromaGpuEngine> gCold{ &engCold, wf.gpu };

			auto makeChromaInput = [&](uint64_t seq, const TdV2::TdV2Plane& cb, const TdV2::TdV2Plane& cr)
			{
				TdV2::ChromaProcessInput in{};
				in.seq = seq;
				in.deliveredFormat = TdV2::DeliveredChromaFormat::Yuv420;
				in.codedSubsampling = TdV2::ChromaSubsampling::Yuv420;
				in.gridStatus = TdV2::ChromaGridStatus::Identified;
				in.lumaW = kW;
				in.lumaH = kH;
				in.activeRect = TdV2::ActiveRect{ 0, 0, kW, kH };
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

			// Frame 1: anchor frame seeds GPU chromaAnchorUvTex_ / hasChromaAnchor_ on engToggle and engContinuous.
			TdV2::ChromaProcessInput in1 = makeChromaInput(1u, anchorCb, anchorCr);
			in1.isAnchorFrame = true;
			in1.frameRole = QualityPattern::FrameRole::Peak;
			arena.BeginFrame();
			Assert::IsTrue(engToggle.ProcessChromaPlanes(wf.gpu, wf.dispatch, in1, &arena).succeeded);
			arena.BeginFrame();
			Assert::IsTrue(engContinuous.ProcessChromaPlanes(wf.gpu, wf.dispatch, in1, &arena).succeeded);
			Assert::IsTrue(engToggle.HasChromaAnchor(),
				L"Precondition: anchor frame must populate TdV2ChromaGpuEngine HasChromaAnchor()");
			Assert::IsTrue(engContinuous.HasChromaAnchor());

			// Frame 2: non-anchor frame keeps GPU chroma anchor alive.
			TdV2::ChromaProcessInput in2 = makeChromaInput(2u, frame2Cb, frame2Cr);
			in2.frameRole = QualityPattern::FrameRole::NonReference;
			in2.prevPeak.cleanCb = &anchorCb;
			in2.prevPeak.cleanCr = &anchorCr;
			in2.prevPeak.lumaMotion = &zeroMv;
			in2.hasAnchorReadMotion = true;
			in2.anchorReadMotion = zeroMv;
			arena.BeginFrame();
			Assert::IsTrue(engToggle.ProcessChromaPlanes(wf.gpu, wf.dispatch, in2, &arena).succeeded);
			arena.BeginFrame();
			Assert::IsTrue(engContinuous.ProcessChromaPlanes(wf.gpu, wf.dispatch, in2, &arena).succeeded);
			Assert::IsTrue(engToggle.HasChromaAnchor());
			Assert::IsTrue(engToggle.ChromaAnchorAge() >= 1);

			// Live toggle enableAnchoredCarry true -> false on engToggle MUST immediately clear GPU hasChromaAnchor_!
			engToggle.SetConfig(cfgOff);
			Assert::IsFalse(engToggle.HasChromaAnchor(),
				L"3af2242 GPU Chroma: SetConfig(enableAnchoredCarry=false) must immediately clear HasChromaAnchor()");
			Assert::AreEqual(0, engToggle.ChromaAnchorAge(),
				L"3af2242 GPU Chroma: SetConfig(enableAnchoredCarry=false) must zero ChromaAnchorAge()");

			// Re-enable enableAnchoredCarry -> Frame 3 (no prevPeak, anchor ref only) must stay cold on engToggle!
			engToggle.SetConfig(cfgOn);
			TdV2::ChromaProcessInput in3 = makeChromaInput(3u, frame3Cb, frame3Cr);
			in3.frameRole = QualityPattern::FrameRole::NonReference;
			in3.hasAnchorReadMotion = true;
			in3.anchorReadMotion = zeroMv;

			arena.BeginFrame();
			const TdV2::Gpu::ChromaGpuProcessResult resToggle3 =
				engToggle.ProcessChromaPlanes(wf.gpu, wf.dispatch, in3, &arena);
			arena.BeginFrame();
			const TdV2::Gpu::ChromaGpuProcessResult resCold3 =
				engCold.ProcessChromaPlanes(wf.gpu, wf.dispatch, in3, &arena);
			arena.BeginFrame();
			const TdV2::Gpu::ChromaGpuProcessResult resCont3 =
				engContinuous.ProcessChromaPlanes(wf.gpu, wf.dispatch, in3, &arena);

			Assert::IsTrue(resToggle3.succeeded && resCold3.succeeded && resCont3.succeeded);
			Assert::IsFalse(engToggle.HasChromaAnchor());
			Assert::AreEqual(static_cast<size_t>(0), resToggle3.activeRefCount,
				L"3af2242 GPU Chroma: cleared chroma anchor must supply 0 active refs on Frame 3");
			Assert::IsTrue(engContinuous.HasChromaAnchor() && resCont3.activeRefCount >= 1u,
				L"Negative control: uninterrupted TdV2ChromaGpuEngine must fuse >= 1 active chroma anchor ref on Frame 3");
			Assert::IsTrue(MaxAbsPlaneDiff(resToggle3.outputCb, resCold3.outputCb) <= 1e-5 &&
				MaxAbsPlaneDiff(resToggle3.outputCr, resCold3.outputCr) <= 1e-5,
				L"3af2242 GPU Chroma: toggled engine output must match cold-start GPU baseline");
			Assert::IsTrue(MaxAbsPlaneDiff(resCont3.outputCb, resToggle3.outputCb) > 1e-3,
				L"Negative control: uninterrupted GPU chroma anchor must measurably restore/diverge on Frame 3");

			arena.Release();
			wf.AssertCleanLog(L"US_High1_GpuChromaSetConfigClearsStaleChromaAnchorOnLiveDisable");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P2Batch2_F03_RealResolveVpNlsHookSubstitutionWithdrawOnlyAndSafeFitRaiiGuard)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P2Batch2_F03_RealResolveVpNlsHookSubstitutionWithdrawOnlyAndSafeFitRaiiGuard)
		{
			WarpComputeScope wf;
			wf.AssertReady();

			const char* const kBillShaderSrc =
				"//!PARAM stretch_ratio\n"
				"//!TYPE DYNAMIC float\n"
				"//!MINIMUM 0.1\n"
				"//!MAXIMUM 4.0\n"
				"1.0\n"
				"//!HOOK OUTPUT\n"
				"//!BIND HOOKED\n"
				"//!DESC Bill Original NLS\n"
				"vec4 hook() { return HOOKED_texOff(vec2(0.0)) * (1.0 + 0.0 * stretch_ratio); }\n";
			ScopedUserShaderHook billHook(pl_mpv_user_shader_parse(wf.gpu, kBillShaderSrc, std::strlen(kBillShaderSrc)));
			Assert::IsNotNull(billHook.hook, L"Bill NLS user shader must parse on WARP");

			// Update stretch_ratio dynamic parameter on Bill's hook before substitution to verify CopyNlsDynamicParams.
			for (int i = 0; i < billHook.hook->num_parameters; ++i)
			{
				if (billHook.hook->parameters[i].name &&
					std::strcmp(billHook.hook->parameters[i].name, "stretch_ratio") == 0 &&
					billHook.hook->parameters[i].data)
				{
					billHook.hook->parameters[i].data->f = 1.33f;
				}
			}

			std::map<std::string, std::string> fixedParams;
			fixedParams["strength"] = "0.85";
			fixedParams["curve"] = "2.0";
			CustomHookChain::TemplateValues templates{};
			templates.outputWidth = 3840;
			templates.outputHeight = 2160;
			templates.sourceWidth = 1920;
			templates.sourceHeight = 1080;
			templates.refreshHz = 60.0;
			templates.sourceFps = 24.0;

			ScopedCachedVpNlsHook cacheGuard;

			// 1. Negative control: non-NLS shader rule returns Bill's submittedNls unchanged (no substitution).
			ConfiguredShaderRule nonNlsRule{};
			nonNlsRule.filename = "Sharpen.glsl";
			const pl_hook* nonNlsResolved = Vpv::RendererHost::ResolveVpNlsHook(
				billHook.hook, nonNlsRule, fixedParams, templates, wf.d3d11,
				&MockReadVpNlsUserShader, cacheGuard.cachedHook, cacheGuard.cachedKey, cacheGuard.missingReason);
			Assert::IsTrue(nonNlsResolved == billHook.hook,
				L"Negative control: non-NLS rule must return submittedNls unchanged");
			Assert::IsNull(cacheGuard.cachedHook);

			// 2. Real production substitution: NLS.glsl resolves to parsed vp_NLS.glsl with distinct signature and copied stretch_ratio.
			ConfiguredShaderRule nlsRule{};
			nlsRule.filename = "NLS.glsl";
			const pl_hook* submittedNls = billHook.hook;
			const pl_hook* effectiveNls = Vpv::RendererHost::ResolveVpNlsHook(
				submittedNls, nlsRule, fixedParams, templates, wf.d3d11,
				&MockReadVpNlsUserShader, cacheGuard.cachedHook, cacheGuard.cachedKey, cacheGuard.missingReason);
			Assert::IsTrue(cacheGuard.missingReason.empty());
			Assert::IsNotNull(effectiveNls);
			Assert::IsTrue(effectiveNls != billHook.hook,
				L"Real ResolveVpNlsHook must substitute parsed vp_NLS.glsl hook");
			Assert::AreNotEqual(billHook.hook->signature, effectiveNls->signature,
				L"Substituted vp_NLS hook must carry a distinct shader signature from Bill's NLS hook");

			float copiedStretch = 0.0f;
			for (int i = 0; i < effectiveNls->num_parameters; ++i)
			{
				if (effectiveNls->parameters[i].name &&
					std::strcmp(effectiveNls->parameters[i].name, "stretch_ratio") == 0 &&
					effectiveNls->parameters[i].data)
				{
					copiedStretch = effectiveNls->parameters[i].data->f;
				}
			}
			Assert::AreEqual(1.33f, copiedStretch, 1e-5f,
				L"ResolveVpNlsHook must copy dynamic stretch_ratio parameter from submittedNls to substituted vp_NLS");

			// Feed real substituted hook into NlsRetry::Hooks::Snapshot + Bill retry clear + WithdrawOnly.
			submittedNls = effectiveNls;
			pl_hook siblingBefore{}, siblingAfter{};
			siblingBefore.signature = 0x1111ULL;
			siblingAfter.signature = 0x2222ULL;
			std::vector<const pl_hook*> frameHooks = { &siblingBefore, submittedNls, &siblingAfter };
			pl_render_params params{};
			params.hooks = frameHooks.data();
			params.num_hooks = static_cast<int>(frameHooks.size());

			Vpv::NlsRetry::Hooks retry;
			retry.Snapshot(params, submittedNls);
			params.hooks = nullptr;
			params.num_hooks = 0;
			Assert::IsTrue(retry.WithdrawOnly(params),
				L"WithdrawOnly must withdraw the real substituted vp_NLS hook while restoring sibling hooks");
			Assert::AreEqual(2, params.num_hooks);
			Assert::IsTrue(params.hooks[0] == &siblingBefore && params.hooks[1] == &siblingAfter);

			// 3. Exception-safe RAII per-host safe-fit latch & warm-up source staging/restoration check.
			int hostTag = 0;
			const std::string origBillSrc = "//!HOOK OUTPUT\n// original Bill source\n";
			std::string stagedBillSrc = origBillSrc;
			{
				ScopedVpNlsHostStateGuard stateGuard(&hostTag, &stagedBillSrc);
				Vpv::RendererHost::StageVpNlsShaderSourceForWarmup(
					&hostTag, stagedBillSrc, nlsRule, fixedParams, templates, &MockReadVpNlsUserShader);
				Assert::AreNotEqual(origBillSrc, stagedBillSrc);
				Assert::IsTrue(stagedBillSrc.find("0.85") != std::string::npos);

				Vpv::RendererHost::RecordVpNlsSafeFitRetry(&hostTag, effectiveNls);
				Assert::IsTrue(Vpv::RendererHost::IsVpNlsSafeFitLatched(&hostTag));
				Assert::IsTrue(Vpv::RendererHost::HasFailedVpNlsSignature(&hostTag));
			}
			Assert::AreEqual(origBillSrc, stagedBillSrc,
				L"ScopedVpNlsHostStateGuard must restore Bill's original shader source on scope exit");
			Assert::IsFalse(Vpv::RendererHost::IsVpNlsSafeFitLatched(&hostTag),
				L"ScopedVpNlsHostStateGuard must clear process-global per-host safe-fit latch on scope exit");
			Assert::IsFalse(Vpv::RendererHost::HasFailedVpNlsSignature(&hostTag));

			wf.AssertCleanLog(L"P2Batch2_F03_RealResolveVpNlsHookSubstitutionWithdrawOnlyAndSafeFitRaiiGuard");
		}
	};
}
