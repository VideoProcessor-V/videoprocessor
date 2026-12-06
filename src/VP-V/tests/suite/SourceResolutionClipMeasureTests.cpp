// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// LS-IN-SRM red, contract item 1 (SR-5 PICTURE CHANGE; spec D:\codex\vp-handover\p3-audit\ls-in-srm-spec.md): a before/after
// MEASUREMENT on one full-range clip. The production SourceResolutionMonitor::Monitor is driven over every frame of the clip in the
// host's order (the look-ahead walk of the queued frames, then the render's AutoFactor, then the frame's tile copy analysed),
// and the per-frame look-ahead verdict and the engage frame are written with Logger::WriteMessage. The train runs it in the red
// AND the green phase; the integrator compares the two logs (re-base timing on full-range input with source_resolution auto).
// Category Footage: gates ffmpeg and the clip via HardwarePrerequisites::RequireOrSkip(Kind::Footage, ...) (skips when absent
// unless VP_TEST_REQUIRE_FOOTAGE=1 / VP_TEST_REQUIRE_HARDWARE=1, in which case it fails), and asserts only invariants that hold
// before and after: frames were decoded and analysed, and the look-ahead produced a verdict per walked frame.
//
// The clip (made on this workstation from an existing D:\testclips source; media is never committed):
//   D:\tools\ffmpeg\bin\ffmpeg.exe -y -v error -ss 120 -i "D:\testclips\tears_of_steel_src\x\tears_of_steel_1080p.mov" -t 60 -an
//     -vf "scale=960:400:flags=bicubic,scale=1920:800:flags=bicubic:in_range=tv:out_range=pc,format=yuv420p10le"
//     -c:v libx265 -preset medium -crf 12 -x265-params range=full:log-level=error -color_range pc
//     "D:\testclips\scratch\srm-fullrange\tos_up2x_960x400_to_1920x800_24p_fullrange.mkv"
//   -> 1920x800, 24 fps, 1440 frames, yuv420p10le, color_range pc (ffprobe), a 2x bicubic upscale of a 960x400 rendition
//   (so auto has a lower source to engage on), full range (luma reaches codes below 64; the decoded minimum was 27 in a probe).
// Decoding: the luma plane exactly (extractplanes=y -> gray10le), no range conversion: the codes the capture would deliver.
// Tier: CLIP (CPU, needs the workstation clip and ffmpeg; about 1-2 minutes).
//
// Drive details (each derived from the production host, not tuned):
// - full range: the frame path's black level is 0, exactly what SubmitTiles computes for PL_COLOR_LEVELS_FULL; the tiles are
//   copied at SourceResolution::PlaceTiles' origins with TileFor(height) and the monitor's dense-grid state, every
//   Monitor::intervalSeconds of source time (SubmitTiles' interval), and analysed at the end of the frame (available from the next).
// - the look-ahead queue depth is Monitor::kLatencyFrames (the frames the worker lags the render by; the walk sees frames up to
//   that far ahead); each new queued frame is walked once, oldest first, before the render's AutoFactor (host order).
// - the look-ahead worker is waited for (bounded) when a job is queued, so the logged verdicts do not depend on thread timing.
// - no shared U7 / P4 records exist in a unit test: the look-ahead takes its visible fallback (the cheap check), counted.
// - minimum confidence: VpvRenderer::Fields' default source_resolution_auto_min_confidence.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionDetector.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SourceResolutionClipMeasureTestsNs
{
	using SourceResolutionMonitor::Monitor;

	const char* const kClip = "D:\\testclips\\scratch\\srm-fullrange\\tos_up2x_960x400_to_1920x800_24p_fullrange.mkv";
	const char* const kFfmpeg = "D:\\tools\\ffmpeg\\bin\\ffmpeg.exe";
	constexpr int kWidth = 1920, kHeight = 800;
	constexpr double kRate = 24.0;   // the clip's rate (ffprobe r_frame_rate 24/1): the source clock of every frame

	bool FileExists(const char* path)
	{
		const DWORD a = GetFileAttributesA(path);
		return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
	}

	struct PipeCloser
	{
		FILE* pipe = nullptr;
		explicit PipeCloser(FILE* p) : pipe(p) {}
		~PipeCloser()
		{
			Close();
		}
		void Close()
		{
			if (pipe != nullptr)
			{
				_pclose(pipe);
				pipe = nullptr;
			}
		}
		PipeCloser(const PipeCloser&) = delete;
		PipeCloser& operator=(const PipeCloser&) = delete;
	};

	using Frame = std::vector<uint16_t>;

	// The frame path (SubmitTiles' placement law and full-range black), analysed synchronously for source frame `seq`.
	void AnalyseFrame(Monitor& m, const Frame& f, double seconds, uint64_t seq)
	{
		const int T = m.TileFor(kHeight);
		int base = 0;
		const std::vector<SourceResolution::TilePlace> places = SourceResolution::PlaceTiles(0.0, 0.0, kWidth, kHeight, T, m.DenseGrid(), &base);
		std::vector<float> tiles(places.size() * static_cast<size_t>(T) * T);
		std::vector<float> tileX, tileY;
		for (size_t i = 0; i < places.size(); ++i)
		{
			for (int y = 0; y < T; ++y)
				for (int x = 0; x < T; ++x)
				{
					const size_t src = static_cast<size_t>(places[i].y0 + y) * kWidth + places[i].x0 + x;
					tiles[(i * T + y) * T + x] = static_cast<float>((std::min)(1023, static_cast<int>(f[src])) / 1023.0);
				}
			tileX.push_back(places[i].centreX);
			tileY.push_back(places[i].centreY);
		}
		const double fullRangeBlack = 0.0;
		m.AnalyseTilesForTest(tiles, static_cast<int>(places.size()), seconds, kWidth, kHeight, tileX, tileY, base, T, fullRangeBlack, seq);
	}
}

namespace VideoProcessorTest
{
	using namespace SourceResolutionClipMeasureTestsNs;

	TEST_CLASS(SourceResolutionClipMeasureTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(FullRangeLookAheadEngageTimingOnClip)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FullRangeLookAheadEngageTimingOnClip)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage,
				"SourceResolutionClipMeasureTests::FullRangeLookAheadEngageTimingOnClip",
				FileExists(kFfmpeg),
				"ffmpeg executable not found at configured footage tool path"))
				return;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage,
				"SourceResolutionClipMeasureTests::FullRangeLookAheadEngageTimingOnClip",
				FileExists(kClip),
				"full-range test clip missing at configured footage clip path"))
				return;
			std::ostringstream cmd;
			cmd << "\"\"" << kFfmpeg << "\" -v error -i \"" << kClip << "\" -an -vf extractplanes=y -pix_fmt gray10le -f rawvideo -\"";
			PipeCloser pipe(_popen(cmd.str().c_str(), "rb"));
			Assert::IsNotNull(pipe.pipe, L"ffmpeg could not be started");

			Monitor m;
			m.SetSelection("auto");
			const double minimumConfidence = VpvRenderer::Fields().sourceResolutionAutoMinConfidence;
			const size_t depth = Monitor::kLatencyFrames;
			std::deque<std::pair<uint64_t, Frame>> queue;   // decoded, not yet rendered (oldest first)
			uint64_t decoded = 0, rendered = 0, analysed = 0, aheadWalked = 0, aheadReady = 0;
			uint64_t engageFrame = 0;
			double lastCopy = -1e9;
			std::string why, log;
			double factor = 1.0;
			const double budget = 2.0;   // seconds: a bounded wait for one look-ahead job (one 8-tile analysis takes milliseconds)
			auto render = [&]() {
				const uint64_t seq = queue.front().first;
				const double t = static_cast<double>(seq - 1) / kRate;
				const double was = factor;
				factor = m.AutoFactor(kHeight, minimumConfidence, why, t, seq);
				if (factor < 1.0 && engageFrame == 0) engageFrame = seq;
				if (t - lastCopy >= m.intervalSeconds)
				{
					AnalyseFrame(m, queue.front().second, t, seq);
					lastCopy = t;
					++analysed;
				}
				const Monitor::AheadState a = m.Ahead();
				char line[320];
				snprintf(line, sizeof(line),
					"frame %llu: factor %.4f%s | ahead event %llu target %llu ready %d informative %d ratio %.4f verified %llu cancelled %llu%s%s\n",
					static_cast<unsigned long long>(seq), factor, was != factor ? " (changed)" : "", static_cast<unsigned long long>(a.eventSequence),
					static_cast<unsigned long long>(a.targetSequence), a.ready ? 1 : 0, a.informative ? 1 : 0, a.ratio, a.verified, a.cancelled,
					why.empty() ? "" : " | ", why.c_str());
				log += line;
				aheadReady += a.ready ? 1 : 0;
				queue.pop_front();
				++rendered;
			};
			Frame frame(static_cast<size_t>(kWidth) * kHeight);
			while (fread(frame.data(), sizeof(uint16_t), frame.size(), pipe.pipe) == frame.size())
			{
				const uint64_t seq = ++decoded;
				queue.emplace_back(seq, frame);
				// The walk: the newest queued frame (the older ones were walked when they were queued).
				const Frame& f = queue.back().second;
				const Monitor::LumaSampler luma = [&f](int x, int y) { return static_cast<int>(f[static_cast<size_t>(y) * kWidth + x]); };
				m.LookAheadFrame(seq, kWidth, kHeight, luma, 0, 0, kWidth, kHeight);
				++aheadWalked;
				const Monitor::AheadState a = m.Ahead();
				if (a.eventSequence != 0 && a.targetSequence != 0 && !a.ready)
				{
					const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(budget);
					while (!m.Ahead().ready && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				if (queue.size() > depth) render();
			}
			pipe.Close();
			while (!queue.empty()) render();
			const SourceResolutionMonitor::Snapshot s = m.Read();
			char summary[400];
			snprintf(summary, sizeof(summary), "clip %s: decoded %llu, rendered %llu, analysed %llu (snapshot frames %llu), look-ahead walked %llu, "
				"frames with a ready verdict %llu, engage frame %llu, final factor %.4f, declared %.4f confidence %.3f, look-ahead visits %llu\n", kClip,
				static_cast<unsigned long long>(decoded), static_cast<unsigned long long>(rendered), static_cast<unsigned long long>(analysed), s.frames,
				static_cast<unsigned long long>(aheadWalked), static_cast<unsigned long long>(aheadReady), static_cast<unsigned long long>(engageFrame),
				factor, s.declaredRatio, s.confidence, s.u7SceneShared + s.u7SceneFallback);
			Logger::WriteMessage(log.c_str());
			Logger::WriteMessage(summary);
			Logger::WriteMessage(engageFrame != 0 ? ("ENGAGE FRAME " + std::to_string(engageFrame) + "\n").c_str() : "ENGAGE FRAME none\n");
			Assert::IsTrue(decoded > 0, L"frames were decoded from the clip");
			Assert::AreEqual(decoded, rendered, L"every decoded frame was rendered");
			Assert::IsTrue(s.frames > 0, L"the frame path analysed frames");
			Assert::AreEqual(aheadWalked, s.u7SceneShared + s.u7SceneFallback, L"the look-ahead produced a verdict for every walked frame");
		}
	};
}
