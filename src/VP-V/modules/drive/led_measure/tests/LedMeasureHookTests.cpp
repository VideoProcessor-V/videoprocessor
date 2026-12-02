// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V GPU hook tests (moved out of Bill's LibplaceboLutParserTests.cpp; test names unchanged).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveFrame.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveHost.h>
#include <ConfigFile.h>

#include <fstream>
#include <mutex>

namespace VideoProcessorTest
{
	TEST_CLASS(LedMeasureHookTests)
	{
	public:


		TEST_METHOD(LedHighlightStatisticIgnoresGrain)
		{
			// Delta 8 R2: with the grain map (g = 1 everywhere), grain on a flat
			// field no longer raises the highlight percentile, a real highlight
			// patch in the same grain still does, and the APL and the block
			// maximum (script mode, SF-4) are exactly as without the map.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int size = 192;
			auto grainOf = [](int x, int y)
			{
				const unsigned h = (static_cast<unsigned>(x) * 73856093u) ^ (static_cast<unsigned>(y) * 19349663u);
				return static_cast<int>((h * 2654435761u >> 24) % 61u) - 30;
			};
			auto flat = [&](int, int x, int y) { return static_cast<double>(100 + grainOf(x, y)); };
			auto patch = [&](int, int x, int y)
			{
				const bool in = x >= 60 && x < 132 && y >= 60 && y < 132;
				return static_cast<double>(std::min(255, (in ? 225 : 100) + grainOf(x, y)));
			};
			const float texel[4] = { 0.4f, 1.0f, 0.0f, 1.0f };   // r = the floor: g = 1
			pl_tex_params mp{};
			mp.w = mp.h = 1;
			mp.format = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			mp.sampleable = true;
			mp.initial_data = texel;
			pl_tex map = mp.format ? pl_tex_create(gpu, &mp) : nullptr;
			Assert::IsNotNull(map);
			const double weights[3] = { 0.299, 0.587, 0.114 };
			const pl_rect2df crop{ 0.0f, 0.0f, static_cast<float>(size), static_cast<float>(size) };
			auto measure = [&](auto code, bool withGrain)
			{
				LedDrive::MeasurementHook hook;
				hook.SetFrame({}, weights);
				hook.SetGrain(withGrain ? map : nullptr, 0.4f, crop);
				fixture.RenderSequence(std::vector<const pl_hook*>{ hook.Hook() }, size, size, 1, code);
				std::vector<LedDrive::RawMeasurement> measured;
				Assert::AreEqual(1, hook.Collect(measured, 5000), L"No measurement came back");
				hook.Release();
				return measured.front();
			};
			auto p99 = [](const LedDrive::RawMeasurement& r)
			{
				return LedDrive::HistogramPercentile(r.histogram, r.blocks, 99.0);
			};
			const LedDrive::RawMeasurement flatOff = measure(flat, false), flatOn = measure(flat, true);
			const LedDrive::RawMeasurement patchOff = measure(patch, false), patchOn = measure(patch, true);
			pl_tex_destroy(gpu, &map);
			const std::wstring message = L"flat grain p99 " + std::to_wstring(p99(flatOff)) + L" -> " +
				std::to_wstring(p99(flatOn)) + L"; highlight patch p99 " + std::to_wstring(p99(patchOff)) + L" -> " +
				std::to_wstring(p99(patchOn)) + L"; log: " + std::wstring(log.begin(), log.end());
			Assert::IsTrue(p99(flatOn) < p99(flatOff) - 5.0, message.c_str());
			// The highlight survives at its own level (8-bit 225 = limited code
			// 209.2); the plain statistic's extra was the grain riding on it.
			Assert::IsTrue(std::fabs(p99(patchOn) - (16.0 + 219.0 * 225.0 / 255.0)) <= 3.0 &&
				p99(patchOn) > p99(flatOn) + 50.0, message.c_str());
			for (const auto& pair : { std::make_pair(&flatOff, &flatOn), std::make_pair(&patchOff, &patchOn) })
			{
				Assert::AreEqual(pair.first->sum, pair.second->sum, (L"the APL must not change; " + message).c_str());
				Assert::AreEqual(pair.first->maximum, pair.second->maximum, (L"the block maximum must not change; " + message).c_str());
				Assert::AreEqual(pair.first->blocks, pair.second->blocks);
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		// Bug hunt 2 (owner 2026-10-17), on the WARP device: the full-coverage peak
		// pass against its CPU reference (box = the script's share of the screen),
		// and a subtitle mask leaving its pixels out of every statistic.
		TEST_METHOD(LedMeasurementHookFullCoveragePeakAndPictureOnlyMask)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			fixture.CaptureLog(&log);
			const int size = 192;
			// Dark (40), a 2x2 specular (250) and a bright subtitle bar (230).
			auto code = [](int, int x, int y)
			{
				if (x >= 61 && x < 63 && y >= 61 && y < 63) return 250;
				if (x >= 40 && x < 150 && y >= 160 && y < 176) return 230;
				return 40;
			};
			const double weights[3] = { 0.299, 0.587, 0.114 };
			// A screen three times the script's grid: 3x3-pixel boxes.
			const double screenW = 3.0 * LedDrive::SCRIPT_PEAK_GRID_W, screenH = 3.0 * LedDrive::SCRIPT_PEAK_GRID_H;
			std::vector<int> rendered;   // the picture as rendered (red = grey), for the reference
			auto measure = [&](const LedDrive::MeasurementRect* masks, int count)
			{
				LedDrive::MeasurementHook hook;
				hook.SetFrame({}, weights);
				hook.SetPeak(true, screenW, screenH);
				hook.SetMask(masks, count);
				rendered = fixture.RenderSequence(std::vector<const pl_hook*>{ hook.Hook() }, size, size, 1, code).front();
				std::vector<LedDrive::RawMeasurement> measured;
				Assert::AreEqual(1, hook.Collect(measured, 5000), L"No measurement came back");
				hook.Release();
				return measured.front();
			};
			auto reference = [&](const LedDrive::PixelRect* masks, int count)
			{
				auto value = [&](int x, int y, double& v) { v = rendered[static_cast<size_t>(y) * size + x] / 255.0; return true; };
				return LedDrive::AreaAveragedMaximum(value, 0, 0, size, size, screenW, screenH, masks, count);
			};
			const LedDrive::RawMeasurement open = measure(nullptr, 0);
			const std::wstring message = L"peak " + std::to_wstring(open.maximum / 16.0) + L" reference " +
				std::to_wstring(reference(nullptr, 0)) + L"; log: " + std::wstring(log.begin(), log.end());
			Assert::AreEqual(reference(nullptr, 0), open.maximum / 16.0, 0.75, message.c_str());
			// The subtitle bar (16 rows of 230) is the brightest 3x3 area; masked, the
			// specular's box is: (4 x 250 + 5 x 40) / 9 in the box at 60..62.
			const LedDrive::MeasurementRect subtitle{ 36.0 / size, 156.0 / size, 154.0 / size, 180.0 / size };
			const LedDrive::PixelRect subtitlePx{ 36.0, 156.0, 154.0, 180.0 };
			const LedDrive::RawMeasurement picture = measure(&subtitle, 1);
			Assert::AreEqual(reference(&subtitlePx, 1), picture.maximum / 16.0, 0.75, message.c_str());
			Assert::IsTrue(picture.maximum < open.maximum, L"The masked subtitle is not the peak");
			Assert::IsTrue(picture.blocks < open.blocks && picture.sum / static_cast<double>(picture.blocks) <
				open.sum / static_cast<double>(open.blocks), L"nor in the blocks and the APL");
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		TEST_METHOD(LedMeasurementHookMeasuresWithoutTouchingThePicture)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(),
				L"Could not create the libplacebo WARP test device");
			// Every warning or error libplacebo logs fails the test (design review 4, N-6).
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			const std::vector<RgbaPixel> baseline = fixture.RenderCoordinateField(nullptr);
			LedDrive::MeasurementHook hook;
			const double weights[3] = { 0.299, 0.587, 0.114 };
			hook.SetFrame({}, weights);
			std::string libplaceboLog;
			fixture.CaptureLog(&libplaceboLog);
			const std::vector<RgbaPixel> pixels = fixture.RenderCoordinateField(hook.Hook());
			fixture.CaptureLog(nullptr);
			cleanLog += libplaceboLog;
			fixture.CaptureLog(&cleanLog);
			for (size_t i = 0; i < pixels.size(); ++i)
				Assert::IsTrue(pixels[i].r == baseline[i].r && pixels[i].g == baseline[i].g &&
					pixels[i].b == baseline[i].b, L"The measurement must never change the picture");
			std::vector<LedDrive::RawMeasurement> measured;
			const std::wstring failure = L"No measurement came back: " +
				std::wstring(libplaceboLog.begin(), libplaceboLog.end());
			Assert::AreEqual(1, hook.Collect(measured, 5000), failure.c_str());
			const LedDrive::RawMeasurement& raw = measured.front();

			// The same blocks measured on the CPU from the rendered pixels.
			const int blocks = 64 / 3;
			const double step = 64.0 / blocks;
			double expected = 0.0, brightest = 0.0;
			for (int by = 0; by < blocks; ++by)
				for (int bx = 0; bx < blocks; ++bx)
				{
					double acc = 0.0;
					for (int dy = 0; dy < 3; ++dy)
						for (int dx = 0; dx < 3; ++dx)
						{
							const int x = std::min(63, static_cast<int>(bx * step) + dx);
							const int y = std::min(63, static_cast<int>(by * step) + dy);
							const RgbaPixel& p = baseline[y * 64 + x];
							acc += (weights[0] * p.r + weights[1] * p.g + weights[2] * p.b) / 255.0;
						}
					expected += 16.0 + 219.0 * acc / 9.0;
					brightest = std::max(brightest, 16.0 + 219.0 * acc / 9.0);
				}
			expected /= blocks * blocks;
			Assert::AreEqual(static_cast<uint32_t>(blocks * blocks), raw.blocks);
			uint32_t histogramTotal = 0;
			for (uint32_t count : raw.histogram) histogramTotal += count;
			Assert::AreEqual(raw.blocks, histogramTotal);
			const double apl = static_cast<double>(raw.sum) / LedDrive::SUM_SCALE / raw.blocks;
			Assert::AreEqual(expected, apl, 0.75);
			// Bug hunt 2 (led_peak_full_coverage, the default): the peak over every
			// pixel; at 64x64 (under the script's 854x480) a box is one pixel.
			auto pixelValue = [&](int x, int y, double& v)
			{
				const RgbaPixel& p = baseline[y * 64 + x];
				v = (weights[0] * p.r + weights[1] * p.g + weights[2] * p.b) / 255.0;
				return true;
			};
			const double fullPeak = LedDrive::AreaAveragedMaximum(pixelValue, 0, 0, 64, 64, 64.0, 64.0);
			Assert::IsTrue(fullPeak >= brightest - 0.75);
			Assert::AreEqual(fullPeak, static_cast<double>(raw.maximum) / LedDrive::SUM_SCALE, 0.75,
				L"The full-coverage peak comes back in the same readback buffer");
			// Off: the brightest sample block, as before.
			hook.SetPeak(false);
			fixture.RenderCoordinateField(hook.Hook());
			measured.clear();
			Assert::AreEqual(1, hook.Collect(measured, 5000));
			Assert::AreEqual(brightest, static_cast<double>(measured.front().maximum) / LedDrive::SUM_SCALE, 0.75,
				L"The block maximum comes back in the same readback buffer");
			Assert::AreEqual(raw.sum, measured.front().sum, L"The peak mode never changes the APL");
			hook.SetPeak(true);

			// Measuring only the left half sees less red.
			hook.SetFrame({ 0.0, 0.0, 0.5, 1.0 }, weights);
			fixture.RenderCoordinateField(hook.Hook());
			measured.clear();
			Assert::AreEqual(1, hook.Collect(measured, 5000));
			const double left = static_cast<double>(measured.front().sum) / LedDrive::SUM_SCALE /
				measured.front().blocks;
			Assert::IsTrue(left < apl - 5.0);

			// The statistics describe the gamma-boosted picture.
			hook.SetFrame({}, weights, 2.2 / 2.4);
			fixture.RenderCoordinateField(hook.Hook());
			measured.clear();
			Assert::AreEqual(1, hook.Collect(measured, 5000));
			const double boostedApl = static_cast<double>(measured.front().sum) / LedDrive::SUM_SCALE /
				measured.front().blocks;
			Assert::IsTrue(boostedApl > apl + 2.0, L"The boost lifts the measured APL");
			hook.Release();
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// P7-10 (05-#16): deterministic bit-exact golden digest in GpuWarp lane (zero timing loop);
		// the 7-iteration timing harness lives in DdPerfMeasurementHookTimingBench (Category=Bench).
		TEST_METHOD(DdPerfMeasurementHookGolden)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int w = 384, h = 216;
			auto pattern = [](int, int x, int y)
			{
				const unsigned hh = (static_cast<unsigned>(x) * 73856093u) ^ (static_cast<unsigned>(y) * 19349663u);
				const int g = static_cast<int>((hh * 2654435761u >> 24) % 41u) - 20;
				const bool hl = x >= 120 && x < 180 && y >= 70 && y < 130;
				return static_cast<double>((std::min)(255, (std::max)(0, (hl ? 220 : 90) + g)));
			};
			const float texel[4] = { 0.4f, 1.0f, 0.0f, 1.0f };
			pl_tex_params mp{};
			mp.w = mp.h = 1;
			mp.format = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			mp.sampleable = true;
			mp.initial_data = texel;
			pl_tex map = mp.format ? pl_tex_create(gpu, &mp) : nullptr;
			Assert::IsNotNull(map);
			const double weights[3] = { 0.299, 0.587, 0.114 };
			const pl_rect2df crop{ 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
			const LedDrive::MeasurementRect mask{ 0.2, 0.75, 0.8, 0.9 };

			auto hashRaw = [](uint64_t& h, const LedDrive::RawMeasurement& r)
			{
				auto mix = [&](uint32_t v) { h ^= v; h *= 1099511628211ull; };
				for (uint32_t c : r.histogram) mix(c);
				mix(r.sum); mix(r.blocks); mix(r.maximum);
			};

			uint64_t digest = 14695981039346656037ull;
			struct Mode { const char* name; double boost; bool grain; bool fullPeak; };
			const Mode modes[4] = {
				{ "plain boost=1.0", 1.0, false, false },
				{ "plain boost=0.9167", 2.2 / 2.4, false, false },
				{ "grain+mask boost=1.0", 1.0, true, false },
				{ "fullPeak boost=1.0", 1.0, false, true }
			};
			for (const Mode& m : modes)
			{
				LedDrive::MeasurementHook hook;
				hook.SetFrame({}, weights, m.boost);
				hook.SetPeak(m.fullPeak, static_cast<double>(w), static_cast<double>(h));
				hook.SetMask(&mask, 1);
				hook.SetGrain(m.grain ? map : nullptr, 0.4f, crop);
				fixture.RenderSequence(std::vector<const pl_hook*>{ hook.Hook() }, w, h, 1, pattern);
				std::vector<LedDrive::RawMeasurement> measured;
				Assert::AreEqual(1, hook.Collect(measured, 5000));
				hashRaw(digest, measured.front());
				hook.Release();
			}
			pl_tex_destroy(gpu, &map);
			Assert::AreEqual<size_t>(1036, sizeof(LedDrive::RawMeasurement), L"GEM-199: dead cellSum/cellCount removed (5644 -> 1036 B)");
			Assert::AreEqual<uint64_t>(0x6fe339a231a79bc2ull, digest, L"GEM-199: bit-exact golden digest across boost/grain/fullPeak");
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		// P7-10 (05-#16): 7-iteration measurement hook GPU timing harness isolated to dedicated Bench lane.
		BEGIN_TEST_METHOD_ATTRIBUTE(DdPerfMeasurementHookTimingBench)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DdPerfMeasurementHookTimingBench)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "DdPerfMeasurementHookTimingBench",
				HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1"))
				return;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int w = 384, h = 216;
			auto pattern = [](int, int x, int y)
			{
				const unsigned hh = (static_cast<unsigned>(x) * 73856093u) ^ (static_cast<unsigned>(y) * 19349663u);
				const int g = static_cast<int>((hh * 2654435761u >> 24) % 41u) - 20;
				const bool hl = x >= 120 && x < 180 && y >= 70 && y < 130;
				return static_cast<double>((std::min)(255, (std::max)(0, (hl ? 220 : 90) + g)));
			};
			const double weights[3] = { 0.299, 0.587, 0.114 };
			const LedDrive::MeasurementRect mask{ 0.2, 0.75, 0.8, 0.9 };
			LedDrive::MeasurementHook hook;
			hook.SetFrame({}, weights, 1.0);
			hook.SetPeak(true, static_cast<double>(w), static_cast<double>(h));
			hook.SetMask(&mask, 1);
			fixture.RenderSequence(std::vector<const pl_hook*>{ hook.Hook() }, w, h, 1, pattern);
			std::vector<LedDrive::RawMeasurement> measured;
			Assert::AreEqual(1, hook.Collect(measured, 5000));
			const int kRuns = 7;
			std::vector<double> ms(kRuns);
			for (int i = 0; i < kRuns; ++i)
			{
				measured.clear();
				const auto t0 = std::chrono::steady_clock::now();
				fixture.RenderSequence(std::vector<const pl_hook*>{ hook.Hook() }, w, h, 1, pattern);
				Assert::AreEqual(1, hook.Collect(measured, 5000));
				ms[i] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			}
			std::sort(ms.begin(), ms.end());
			char line[256];
			std::snprintf(line, sizeof(line), "DD-PERF LedMeasurementHook [fullPeak] (384x216): median %.3f ms\n", ms[kRuns / 2]);
			Logger::WriteMessage(line);
			hook.Release();
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		// M4 (W23-NEON-H4, commit 3ad95bc94): when NativeTexReadback::Create fails on D3D11 (e.g. a D3D11
		// Feature Level 10_0 device where Texture2D D3D11_BIND_UNORDERED_ACCESS is unsupported -> E_INVALIDARG),
		// MeasurementHook::EnsureNativeReadback() MUST latch NativeReadbackFailed() == true (never silent) so
		// DynamicDriveFrame::CollectMeasurements() surfaces "LED measurement", and Release() + a full FL 11_0+ device
		// (same-hook negative/recovery control) clears NativeReadbackFailed() and enables NativeReadback().
		BEGIN_TEST_METHOD_ATTRIBUTE(NativeReadbackCreateFailureLatchesVisibleFallbackAndRecoversAfterRelease)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NativeReadbackCreateFailureLatchesVisibleFallbackAndRecoversAfterRelease)
		{
			char tempDir[MAX_PATH]{}, tempFile[MAX_PATH]{};
			Assert::IsTrue(GetTempPathA(MAX_PATH, tempDir) != 0);
			Assert::IsTrue(GetTempFileNameA(tempDir, "lmh", 0, tempFile) != 0);
			const std::string cfgPath = tempFile;
			{
				std::ofstream out(cfgPath, std::ios::trunc);
				out << "[projector.default]\nprotocol: none\n[led_drive.default]\nenabled: on\nmode: log_only\n";
			}
			auto cfg = std::make_shared<ConfigFile>();
			Assert::IsTrue(cfg->Load(cfgPath));

			std::mutex stateMutex;
			std::shared_ptr<QueuedFrameStatistics::IObserver> walkObserver;
			FallbackStatus::Registry reg;
			LedDrive::DynamicDriveFrame frame(walkObserver, reg, CustomHookChain::Loader{});
			LedDrive::DynamicDriveHost host(stateMutex);
			struct CleanupGuard
			{
				LedDrive::DynamicDriveHost& h;
				LedDrive::DynamicDriveFrame& f;
				std::string path;
				~CleanupGuard()
				{
					LedDrive::HostContext ctx;
					ctx.frame = &f;
					h.StopForShutdown(ctx);
					f.Clear();
					DeleteFileA(path.c_str());
				}
			} cleanup{ host, frame, cfgPath };

			LedDrive::HostContext hostCtx;
			hostCtx.frame = &frame;
			hostCtx.projectorAllowed = true;
			{
				std::lock_guard<std::mutex> lock(stateMutex);
				host.ApplySnapshot(cfg, std::string(), hostCtx);
			}
			Assert::IsNotNull(frame.Module().get(), L"log_only LED drive module must attach to DynamicDriveFrame");

			struct Fl10GpuScope
			{
				LedDrive::DynamicDriveFrame& frameRef;
				pl_log log = nullptr;
				pl_d3d11 d3d = nullptr;
				pl_tex tex = nullptr;
				void ReleaseNow()
				{
					if (tex && d3d)
						pl_tex_destroy(d3d->gpu, &tex);
					tex = nullptr;
					if (d3d)
					{
						frameRef.Release();
						pl_d3d11_destroy(&d3d);
					}
					if (log)
						pl_log_destroy(&log);
				}
				~Fl10GpuScope() { ReleaseNow(); }
			} fl10{ frame };

			pl_log_params logParams{};
			logParams.log_level = PL_LOG_NONE;
			fl10.log = pl_log_create(PL_API_VER, &logParams);
			pl_d3d11_params fl10Params = pl_d3d11_default_params;
			fl10Params.allow_software = true;
			fl10Params.force_software = true;
			fl10Params.max_feature_level = D3D_FEATURE_LEVEL_10_0;   // Texture2D UAV unsupported -> NativeTexReadback::Create returns false
			fl10.d3d = pl_d3d11_create(fl10.log, &fl10Params);
			Assert::IsNotNull(fl10.d3d, L"Could not create D3D11 Feature Level 10_0 WARP device");
			pl_gpu fl10Gpu = fl10.d3d->gpu;

			const pl_fmt fmt8 = pl_find_fmt(fl10Gpu, PL_FMT_UNORM, 4, 8, 8, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(fmt8);
			pl_tex_params tp{};
			tp.w = 8;
			tp.h = 8;
			tp.format = fmt8;
			tp.sampleable = true;
			fl10.tex = pl_tex_create(fl10Gpu, &tp);
			Assert::IsNotNull(fl10.tex);

			LedDrive::MeasurementHook& hook = frame.Measurement();
			const double weights[3] = { 0.299, 0.587, 0.114 };
			hook.SetFrame({}, weights);
			Assert::IsFalse(hook.NativeReadback());
			Assert::IsFalse(hook.NativeReadbackFailed());

			// Invoke the hook at PL_HOOK_PRE_OUTPUT with a 1x1 rect so Measure() runs EnsureNativeReadback()
			// on fl10Gpu and returns cleanly before compute dispatch:
			pl_hook_params hp{};
			hp.gpu = fl10Gpu;
			hp.tex = fl10.tex;
			hp.stage = PL_HOOK_PRE_OUTPUT;
			hp.rect = { 0.0f, 0.0f, 1.0f, 1.0f };
			(void)hook.Hook()->hook(hook.Hook()->priv, &hp);

			Assert::IsFalse(hook.NativeReadback(), L"FL 10_0 device cannot create UAV staging texture");
			Assert::IsTrue(hook.NativeReadbackFailed(),
				L"W23-NEON-H4 (3ad95bc94): NativeTexReadback::Create failure must set NativeReadbackFailed() == true");

			frame.CollectMeasurements();
			Assert::IsTrue(reg.Engaged(LedDrive::DynamicDriveFrame::kMeasurementFallbackId),
				L"DynamicDriveFrame::CollectMeasurements must engage 'LED measurement' when NativeReadbackFailed() is true");

			fl10.ReleaseNow();

			Assert::IsFalse(hook.NativeReadbackFailed(), L"Release() resets NativeReadbackFailed() for a new GPU");
			Assert::IsFalse(reg.Engaged(LedDrive::DynamicDriveFrame::kMeasurementFallbackId),
				L"DynamicDriveFrame::Release() must release 'LED measurement'");

			// Mandatory in-test negative/recovery control: exact same MeasurementHook on full FL 11_0+ WARP
			// succeeds EnsureNativeReadback(), sets NativeReadback() == true, keeps NativeReadbackFailed() == false,
			// and keeps "LED measurement" released after CollectMeasurements().
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create full FL 11_0+ WARP device");
			hook.SetFrame({}, weights);
			fixture.RenderCoordinateField(hook.Hook());
			frame.CollectMeasurements();
			Assert::IsTrue(hook.NativeReadback(), L"negative control: FL 11_0+ WARP must enable NativeReadback()");
			Assert::IsFalse(hook.NativeReadbackFailed(), L"negative control: FL 11_0+ WARP must keep NativeReadbackFailed() false");
			Assert::IsFalse(reg.Engaged(LedDrive::DynamicDriveFrame::kMeasurementFallbackId),
				L"negative control: FL 11_0+ WARP must keep 'LED measurement' released");
			frame.Release();
		}
	};
}
