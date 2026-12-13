// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Paired CPU + GPU regression tests for Deep-Dive Pack 05 Drive fixes:
//   - 05/02 (drive.led_compensation): FallbackPlainText registration for kLinkFallbackId ("projector connection"),
//     led_floor=0 / rate_max_up=0 config rules, and degenerate BT.1886 BuildRawTransfer finiteness.
//   - 05/03 + 05/09 (drive.led_measure + LED compensation.glsl): C1-matched linear shadow-toe reconciliation
//     for boost > 1.0 (zero divergence across shader, GPU LedMeasurementHook, LedLookahead, SourceStatsDisplay),
//     deep gain > 16.0 (up to 256.0), and P11 blockMaxY peak preservation.
//   - 05/04 (drive.projector_control): BarcoAsciiDriver clamping across SendNow, QueueSequence, QueueSequenceNow.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/modules/drive/led_compensation/LedController.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_compensation/LedRawTransfer.h>
#include <VP-V/modules/drive/led_measure/LedLookahead.h>
#include <VP-V/modules/drive/led_measure/LedMeasurementHook.h>
#include <VP-V/modules/drive/led_measure/SourceStatsDisplay.h>
#include <VP-V/modules/drive/projector_control/BarcoAsciiDriver.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		struct Pack05ScopedLogCapture
		{
			TargetLutGpuFixture& fx;
			Pack05ScopedLogCapture(TargetLutGpuFixture& f, std::string* dst) : fx(f) { fx.CaptureLog(dst); }
			~Pack05ScopedLogCapture() { fx.CaptureLog(nullptr); }
		};

		struct Pack05TexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			~Pack05TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		};

		struct Pack05TempIniFile
		{
			std::string path;
			Pack05TempIniFile(const char* tag, const std::string& content)
			{
				char dir[MAX_PATH] = {};
				const DWORD n = GetTempPathA(MAX_PATH, dir);
				path = (n > 0 && n < MAX_PATH ? std::string(dir, n) : std::string(".\\")) +
					"vpv_pack05_" + tag + "_" + std::to_string(GetCurrentProcessId()) + ".cfg";
				std::ofstream out(path, std::ios::binary | std::ios::trunc);
				out.write(content.data(), static_cast<std::streamsize>(content.size()));
			}
			~Pack05TempIniFile()
			{
				if (!path.empty())
					DeleteFileA(path.c_str());
			}
		};

		// Exact reconciled C1-matched shadow-toe law for boost > 1.0 (matches LED compensation.glsl,
		// LedMeasurementHook.cpp, LedLookahead.cpp, and SourceStatsDisplay.h).
		double ReconciledBoostToe(double v, double boost, double knee, double width)
		{
			if (boost == 1.0)
				return v;
			const double boosted = std::pow(v, boost);
			if (!(knee > 0.0))
				return boosted;
			const double toe = (boost > 1.0) ? (v * std::pow(knee, boost - 1.0)) : v;
			const double kw = (std::max)(1e-4, width);
			const double t = (std::max)(0.0, (std::min)(1.0, (v - knee) / kw));
			const double w = t * t * (3.0 - 2.0 * t);
			return toe + (boosted - toe) * w;
		}

		// Legacy un-reconciled formula (negative control proving the 29.95..59.90-code divergence & dip).
		double LegacyDivergentBoostToe(double v, double boost, double knee, double width)
		{
			const double boosted = std::pow(v, boost);
			const double kw = (std::max)(1e-4, width);
			const double t = (std::max)(0.0, (std::min)(1.0, (v - knee) / kw));
			const double w = t * t * (3.0 - 2.0 * t);
			return v + (boosted - v) * w;
		}

		class Pack05FakeSerialPort final : public LedDrive::ISerialPort
		{
		public:
			bool Open(const std::string&, int, std::string&) override
			{
				std::lock_guard<std::mutex> lock(mu);
				open = true;
				return true;
			}
			void Close() override
			{
				std::lock_guard<std::mutex> lock(mu);
				open = false;
			}
			bool IsOpen() const override
			{
				std::lock_guard<std::mutex> lock(mu);
				return open;
			}
			void DiscardInput() override {}
			bool Write(const std::string& bytes, std::string&) override
			{
				std::lock_guard<std::mutex> lock(mu);
				written.push_back(bytes);
				cv.notify_all();
				return true;
			}
			bool ReadLine(int, std::string& line) override
			{
				line.clear();
				return false;
			}
			bool WaitForWrites(size_t want, int timeoutMs = 2000)
			{
				std::unique_lock<std::mutex> lock(mu);
				return cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&]() { return written.size() >= want; });
			}
			std::vector<std::string> Snapshot() const
			{
				std::lock_guard<std::mutex> lock(mu);
				return written;
			}

		private:
			mutable std::mutex mu;
			std::condition_variable cv;
			bool open = false;
			std::vector<std::string> written;
		};
	}

	TEST_CLASS(Pack05DriveRegressionTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(FallbackPlainTextRegistersProjectorConnectionAndInvalidCropGeometry)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FallbackPlainTextRegistersProjectorConnectionAndInvalidCropGeometry)
		{
			const char* linkSentence = FallbackPlainText::Sentence(LedDrive::LedDriveModule::kLinkFallbackId);
			Assert::IsNotNull(linkSentence);
			Assert::IsTrue(linkSentence[0] != '\0', L"kLinkFallbackId ('projector connection') must be registered in FallbackPlainText");
			const std::string linkNotice = FallbackPlainText::FallbackNoticeText(LedDrive::LedDriveModule::kLinkFallbackId, "RS-232 unplugged");
			Assert::IsTrue(linkNotice.find("RS-232 unplugged") != std::string::npos);

			const char* cropSentence = FallbackPlainText::Sentence("Invalid crop geometry");
			Assert::IsNotNull(cropSentence);
			Assert::IsTrue(cropSentence[0] != '\0', L"'Invalid crop geometry' must be registered in FallbackPlainText");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LedDriveZeroFloorRateSentinelAndDegenerateBt1886TransferStayFinite)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LedDriveZeroFloorRateSentinelAndDegenerateBt1886TransferStayFinite)
		{
			// 05/02 (T1-02 / T1-05): led_floor=0, led_floor_black=0, and rate_max_up=0 ("unlimited" sentinel)
			// must validate cleanly, while inverted cross-key bounds must be rejected.
			{
				ConfigFile cfg;
				std::string err;
				const std::string validIni =
					"[led_drive.default]\n"
					"enabled = true\n"
					"led_floor = 0\n"
					"led_floor_black = 0\n"
					"led_ceiling = 255\n"
					"rate_min_up = 5\n"
					"rate_max_up = 0\n"
					"rate_min_down = 5\n"
					"rate_max_down = 0\n";
				Pack05TempIniFile tmp("valid_led", validIni);
				Assert::IsTrue(cfg.Load(tmp.path, ConfigFile::ReadPolicy::Fresh), L"ConfigFile::Load valid led_drive.default");
				Assert::IsTrue(LedDrive::Validate(cfg, err), L"led_floor=0 and rate_max=0 unlimited sentinel must pass Validate");
				const LedDrive::LedDriveConfig parsed = LedDrive::ReadLedDriveConfigWith(cfg, false);
				Assert::AreEqual(0, parsed.ledFloor);
				Assert::AreEqual(0, parsed.ledFloorBlack);
				Assert::IsTrue(LedDrive::RateOrderError(parsed).empty(), L"rate_max=0 sentinel must not trip RateOrderError");
			}
			{
				ConfigFile badCfg;
				std::string err;
				const std::string badIni =
					"[led_drive.default]\n"
					"led_ceiling = 200\n"
					"led_floor_reactive = 220\n";
				Pack05TempIniFile tmp("bad_led", badIni);
				Assert::IsTrue(badCfg.Load(tmp.path, ConfigFile::ReadPolicy::Fresh));
				Assert::IsFalse(LedDrive::Validate(badCfg, err), L"inverted led_floor_reactive > led_ceiling must be rejected");
			}
			// 05/02 (T1-04): degenerate BT.1886 min_luma >= max_luma produces finite monotonic [0, 1] 1024-entry LUT.
			const std::pair<float, float> degenerateCases[] = {
				{ 100.0f, 100.0f },
				{ 120.0f, 80.0f },
				{ std::numeric_limits<float>::quiet_NaN(), 100.0f },
				{ -1.0f, 0.0f }
			};
			for (const auto& mm : degenerateCases)
			{
				pl_color_space src = pl_color_space_bt709;
				src.transfer = PL_COLOR_TRC_BT_1886;
				src.hdr.min_luma = mm.first;
				src.hdr.max_luma = mm.second;
				pl_color_space dst = src;
				const LedDrive::RawTransfer lut = LedDrive::BuildRawTransfer(src, dst, nullptr);
				Assert::AreEqual(static_cast<size_t>(LedDrive::RAW_TRANSFER_SIZE), lut.size());
				for (size_t i = 0; i < lut.size(); ++i)
				{
					Assert::IsTrue(std::isfinite(lut[i]), L"BuildRawTransfer entry must be finite on degenerate min/max luma");
					Assert::IsTrue(lut[i] >= 0.0f && lut[i] <= 1.0f, L"BuildRawTransfer entry must stay in [0, 1]");
					if (i > 0)
						Assert::IsTrue(lut[i] >= lut[i - 1] - 1e-6f, L"BuildRawTransfer LUT must stay monotonically non-decreasing");
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LedLookaheadP11BlockMaxYPreservesSubBlockSpecularPeak)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LedLookaheadP11BlockMaxYPreservesSubBlockSpecularPeak)
		{
			// DRV-T2-08: dark 10-bit P11 grid (blockMeanY=64) with one sub-block specular highlight (blockMaxY=940)
			// must report peak8 >= 230 when blockMaxY is supplied, vs < 25 when blockMaxY is absent (negative control).
			const int gw = 16, gh = 9;
			std::vector<float> meanY(size_t(gw) * gh, 64.0f);
			std::vector<float> maxY(size_t(gw) * gh, 64.0f);
			meanY[size_t(4) * gw + 8] = 78.0f;
			maxY[size_t(4) * gw + 8] = 940.0f;

			LedDrive::P11BlockStats p11{};
			p11.blockMeanY = meanY.data();
			p11.blockMaxY = maxY.data();
			p11.gridW = gw;
			p11.gridH = gh;
			p11.blockSize = 16;
			p11.frameW = gw * 16;
			p11.frameH = gh * 16;
			p11.fullRange = false;

			const LedDrive::RawTransfer id = LedDrive::IdentityRawTransfer();
			QueuedFrameStatistics::PictureRect rect{};
			rect.left = 0; rect.top = 0; rect.right = p11.frameW; rect.bottom = p11.frameH;

			LedDrive::RawMeasureOptions opts{};
			opts.peakFullCoverage = false;
			LedDrive::RawMeasurement withMax{}, withoutMax{};
			Assert::IsTrue(LedDrive::MeasureFromP11Blocks(p11, rect, id, withMax, 0, &opts));
			const double peakWithMax = static_cast<double>(withMax.maximum) / static_cast<double>(LedDrive::SUM_SCALE);
			Assert::IsTrue(peakWithMax >= 230.0, L"DRV-T2-08: P11 blockMaxY=940 must preserve specular peak >= 230 in 8-bit limited codes");

			p11.blockMaxY = nullptr;
			Assert::IsTrue(LedDrive::MeasureFromP11Blocks(p11, rect, id, withoutMax, 0, &opts));
			const double peakWithoutMax = static_cast<double>(withoutMax.maximum) / static_cast<double>(LedDrive::SUM_SCALE);
			Assert::IsTrue(peakWithoutMax < 25.0, L"Negative control: without blockMaxY, block-mean dilutes sub-block highlight below 25");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(BarcoAsciiDriverClampsOutOfRangeValuesInQueueSequenceAndSendNow)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BarcoAsciiDriverClampsOutOfRangeValuesInQueueSequenceAndSendNow)
		{
			// 05/04 + DRV-T2-07: SendNow, QueueSequence, and QueueSequenceNow must clamp CNTR to [0, 100] and LPW1 to [0, 255].
			LedDrive::ProjectorConfig pcfg;
			pcfg.port = "COM9";
			pcfg.readBack = false;
			pcfg.terminator = LedDrive::Terminator::Cr;
			pcfg.minCommandGapMs = 1;
			pcfg.ackTimeoutMs = 50;
			pcfg.lightMin = 0;
			pcfg.lightMax = 255;

			auto port = std::make_unique<Pack05FakeSerialPort>();
			Pack05FakeSerialPort* rawPort = port.get();
			LedDrive::BarcoAsciiDriver driver(pcfg, std::move(port));
			struct CloseGuard { LedDrive::BarcoAsciiDriver& d; ~CloseGuard() { d.Close(); } } cg{ driver };

			std::string err;
			Assert::IsTrue(driver.Open(err));
			Assert::IsTrue(driver.SendNow("CNTR", 999, 0));
			Assert::IsTrue(driver.SendNow("LPW1", -50, 0));
			Assert::IsTrue(driver.QueueSequenceNow({ { "CNTR", 500 }, { "LPW1", -25 } }, 1));
			Assert::IsTrue(rawPort->WaitForWrites(4, 3000), L"Driver must transmit SendNow and QueueSequenceNow commands");
			Assert::IsTrue(driver.QueueSequence({ { "CNTR", -10 }, { "LPW1", 999 } }, 1));
			Assert::IsTrue(rawPort->WaitForWrites(6, 3000), L"Driver must transmit QueueSequence commands");

			const auto writes = rawPort->Snapshot();
			Assert::IsTrue(writes.size() >= 6u);
			for (const std::string& w : writes)
			{
				Assert::IsTrue(w.find("999") == std::string::npos, L"Unclamped 999 must never reach serial wire");
				Assert::IsTrue(w.find("500") == std::string::npos, L"Unclamped 500 must never reach serial wire");
				Assert::IsTrue(w.find("-50") == std::string::npos, L"Unclamped -50 must never reach serial wire");
				Assert::IsTrue(w.find("-25") == std::string::npos, L"Unclamped -25 must never reach serial wire");
				Assert::IsTrue(w.find("-10") == std::string::npos, L"Unclamped -10 must never reach serial wire");
			}
			Assert::IsTrue(writes[0].find(":CNTR100") != std::string::npos);
			Assert::IsTrue(writes[1].find(":LPW10") != std::string::npos);
			Assert::IsTrue(writes[2].find(":CNTR100") != std::string::npos);
			Assert::IsTrue(writes[3].find(":LPW10") != std::string::npos);
			Assert::IsTrue(writes[4].find(":CNTR0") != std::string::npos);
			Assert::IsTrue(writes[5].find(":LPW1255") != std::string::npos);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LedBoostShadowToeParityAndDeepGainUpTo256OnGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LedBoostShadowToeParityAndDeepGainUpTo256OnGpu)
		{
			// DRV-T2-06 + LED-SH-02 + LED-SH-04:
			// Verify boost = 1.5, knee = 0.10, width = 0.05 produces identical, strictly monotonic shadow-toe outputs
			// across shaders/LED compensation.glsl (GPU), LedMeasurementHook (GPU), and SourceStatsDisplay (CPU),
			// eliminating the 29.95..59.90 10-bit code divergence (proven by legacy negative control).
			// Also verify gain > 16.0 (gain = 32.0 and 64.0) is honored up to 256.0 in LED compensation.glsl.
			const double boost = 1.5, knee = 0.10, width = 0.05;
			// Negative control: prove old formula diverged by > 25 10-bit limited codes at v=0.05 and dipped in (0.10, 0.15).
			{
				const double legacy05 = LegacyDivergentBoostToe(0.05, boost, knee, width);
				const double fixed05 = ReconciledBoostToe(0.05, boost, knee, width);
				Assert::IsTrue((legacy05 - fixed05) * 876.0 > 25.0,
					L"Negative control: un-reconciled toe diverges by ~29.95 10-bit limited codes at v=0.05");
				const double legacy10 = LegacyDivergentBoostToe(0.10, boost, knee, width);
				const double legacy14 = LegacyDivergentBoostToe(0.14, boost, knee, width);
				Assert::IsTrue(legacy14 < legacy10,
					L"Negative control: un-reconciled toe has a non-monotonic backward dip in (0.10, 0.15)");
			}

			std::string cleanLog;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Create GPU test device");
			Pack05ScopedLogCapture logGuard(fixture, &cleanLog);

			CustomHookChain::Chain chain(SigmaLoader(fixture));
			ConfiguredShaderRule rule;
			rule.name = "led_compensation";
			rule.filename = "LED compensation.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues tplVals;
			tplVals.outputWidth = tplVals.outputHeight = 32;
			chain.Ensure(tplVals);
			std::vector<const pl_hook*> loadedHooks;
			chain.Collect(false, loadedHooks);
			Assert::AreEqual(size_t{ 1 }, loadedHooks.size(), L"LED compensation.glsl must load cleanly");
			const pl_hook* compHook = loadedHooks[0];
			Assert::IsNotNull(compHook);

			Assert::IsTrue(CustomHookChain::SetHookParameter(compHook, "boost", boost));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compHook, "boost_knee", knee));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compHook, "boost_knee_width", width));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compHook, "gain", 1.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compHook, "gain_domain", 0.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compHook, "shadow_lift", 0.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compHook, "veil", 0.0));

			OutputEncodingRepair::Hook repair;
			pl_color_repr targetRepr{};
			targetRepr.sys = PL_COLOR_SYSTEM_RGB;
			targetRepr.levels = PL_COLOR_LEVELS_FULL;
			targetRepr.bits.sample_depth = 10;
			targetRepr.bits.color_depth = 10;
			repair.SetTarget(targetRepr);
			std::vector<const pl_hook*> compHooks = { compHook };
			if (OutputEncodingRepair::Needed(compHooks))
				compHooks.insert(compHooks.begin(), repair.Get());

			LedDrive::MeasurementHook measHook;
			struct MeasGuard { LedDrive::MeasurementHook& m; ~MeasGuard() { m.Release(); } } mg{ measHook };
			const double weights[3] = { 0.2126, 0.7152, 0.0722 };
			LedDrive::MeasurementRect fullRect{ 0.0f, 0.0f, 1.0f, 1.0f };

			const double samples[] = { 0.02, 0.05, 0.08, 0.10, 0.125, 0.15, 0.25, 0.50 };
			double prevComp = -1.0;
			uint64_t seq = 1u;
			for (double v : samples)
			{
				const double expected = ReconciledBoostToe(v, boost, knee, width);
				// 1. GPU shaders/LED compensation.glsl
				const int compCode10 = fixture.RenderTenBitSequence(compHooks, PL_COLOR_LEVELS_FULL, static_cast<float>(v), 1, nullptr, 10)[0];
				const double compNorm = static_cast<double>(compCode10) / 1023.0;
				Assert::IsTrue(std::fabs(compNorm - expected) * 1023.0 <= 2.0,
					L"LED compensation.glsl GPU output must match reconciled monotonic toe within <= 2 10-bit codes");
				Assert::IsTrue(compNorm >= prevComp - 1e-4, L"LED compensation.glsl toe must be strictly monotonic for boost > 1");
				prevComp = compNorm;

				// 2. GPU LedMeasurementHook (PRE_OUTPUT compute pass on 32x32 frame >= 3x3 minimum block)
				measHook.SetFrame(fullRect, weights, boost, seq++, knee, width);
				measHook.SetPeak(false);
				std::vector<const pl_hook*> measList = { measHook.Hook() };
				fixture.RenderSequence(measList, 32, 32, 1, [v](int, int, int) { return v * 255.0; });
				pl_gpu_finish(fixture.Gpu());
				std::vector<LedDrive::RawMeasurement> gotRaw;
				measHook.Collect(gotRaw, 2000);
				Assert::IsFalse(gotRaw.empty(), L"LedMeasurementHook must produce GPU readback");
				const auto gpuRec = LedDrive::SourceStatsDisplay::SummaryFromRaw(gotRaw.back());

				// 3. CPU SourceStatsDisplay::MeasureDisplayFrame
				LedDrive::SourceStatsDisplay::MeasureParams sp;
				sp.rect = fullRect;
				sp.weights[0] = weights[0]; sp.weights[1] = weights[1]; sp.weights[2] = weights[2];
				sp.boost = boost; sp.boostKnee = knee; sp.boostKneeWidth = width;
				sp.peakFullCoverage = false;
				const auto cpuRec = LedDrive::SourceStatsDisplay::MeasureDisplayFrame(
					32, 32,
					[v](int, int, double& r, double& g, double& b) { r = g = b = v; return true; },
					sp);

				const double expectedCode8 = 16.0 + 219.0 * expected;
				Assert::IsTrue(std::fabs(gpuRec.apl - expectedCode8) <= 1.0,
					L"DRV-T2-06: GPU LedMeasurementHook APL must match reconciled shadow toe within 1 8-bit code");
				Assert::IsTrue(std::fabs(cpuRec.apl - expectedCode8) <= 0.5,
					L"DRV-T2-06: CPU SourceStatsDisplay APL must match reconciled shadow toe within 0.5 8-bit code");
				Assert::IsTrue(std::fabs(gpuRec.apl - cpuRec.apl) <= 1.0,
					L"DRV-T2-06: GPU measurement and CPU SourceStatsDisplay must agree within 1 8-bit code");
			}

			// LED-SH-02: gain //!MAXIMUM raised from 16.0 to 256.0 -> gain=32.0 must exceed gain=16.0 on dark input.
			Assert::IsTrue(CustomHookChain::SetHookParameter(compHook, "boost", 1.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compHook, "boost_knee", 0.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compHook, "gain_domain", 0.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compHook, "knee", 1.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compHook, "gain", 16.0));
			const int codeAt16 = fixture.RenderTenBitSequence(compHooks, PL_COLOR_LEVELS_FULL, 0.01f, 1, nullptr, 10)[0];
			Assert::IsTrue(CustomHookChain::SetHookParameter(compHook, "gain", 32.0));
			const int codeAt32 = fixture.RenderTenBitSequence(compHooks, PL_COLOR_LEVELS_FULL, 0.01f, 1, nullptr, 10)[0];
			Assert::IsTrue(codeAt32 > codeAt16 + 100,
				L"LED-SH-02: gain=32.0 must scale dark input well above old gain=16.0 clamp");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(BarcoQueueSequenceUpdatesLightAndContrastTelemetry)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BarcoQueueSequenceUpdatesLightAndContrastTelemetry)
		{
			using namespace LedDrive;
			ProjectorConfig cfg; cfg.port = "COM9"; cfg.readBack = false; cfg.terminator = Terminator::Cr;
			cfg.minCommandGapMs = 1; cfg.ackTimeoutMs = 50; cfg.lightMin = 10; cfg.lightMax = 220;
			auto port = std::make_unique<Pack05FakeSerialPort>(); Pack05FakeSerialPort* raw = port.get();
			BarcoAsciiDriver drv(cfg, std::move(port));
			struct CG { BarcoAsciiDriver& d; ~CG() { d.Close(); } } cg{ drv };
			std::string err; Assert::IsTrue(drv.Open(err));
			Assert::IsTrue(drv.QueueSequenceNow({ { "LPW1", 400 }, { "CNTR", 72 } }, 1) && raw->WaitForWrites(2, 3000));
			for (int i = 0; i < 500 && (drv.Status().sequenceBusy || drv.Status().sequencesDone < 1); ++i) Sleep(2);
			const auto s = drv.Status();
			Assert::IsTrue(s.lightSends == 1 && s.lastSentLight == 220 && s.lastLight == 220);
			Assert::IsTrue(s.contrastSends == 1 && s.lastSentContrast == 72 && drv.ReadState().contrastKnown && drv.ReadState().contrast == 72);
		}
	};
}
