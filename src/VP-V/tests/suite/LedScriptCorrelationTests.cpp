#include "pch.h"
#include "CppUnitTest.h"

#include <AnalysisLumaSource.h>
#include <VP-V/modules/drive/led_compensation/LedController.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/drive/led_measure/LedLookahead.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace LedDrive;

// The owner's LED script against VP's copy of its rules, synthetically (owner
// 2026-10-15): the real clips (VP_TEST_REAL_FOOTAGE, e.g. D:\hfr) measured as
// VP measures a frame, built into scenes that reach every brightness band
// (darkened copies, cuts, fades through black), shown at 24 frames per
// second. The real main_vp.py runs on that timeline through
// tools\led_script_sim.py (a virtual clock; fed VP's measurement of the frame
// on screen, as python_feed does, and again with its screenshots), and VP's
// ScriptController runs on the same frames:
//   A  rules: VP's copy ticked on exactly the frame each script loop decided
//      on - targets and commands, loop by loop, and the first divergence;
//   B  timing: VP's internal script mode (its own tick_ms loop) against the
//      script's command timeline - LED and CNTR levels over time;
//   C  the feed against the screenshots: the same script, the feed padded to
//      the screenshot's time - the command timelines should match.
// Bug hunt 2 (owner 2026-10-17): judged against the intended behaviour - the
// script's screenshot runs (and C) read the whole picture as the script's
// INTER_AREA downscale would (ScriptScreenshot, independent of VP's code);
// the fed runs read VP's measurement (the peak from every pixel). I reports
// how often VP's highlight decision and APL band input match the picture's.
// Opt-in: VP_TEST_LED_CORRELATION=1. Writes led-correlation.txt (and the
// timeline and the script's output) to VP_TEST_CORPUS_DIR or beside the DLL.
namespace
{
	std::string Env(const char* name)
	{
		char* value = nullptr;
		size_t length = 0;
		std::string result;
		if (_dupenv_s(&value, &length, name) == 0 && value) result = value;
		free(value);
		return result;
	}

	struct Clip
	{
		std::string name;
		std::string path;
		int width = 3840, height = 2160;
		bool y4m = false;      // 8-bit 4:2:0 with FRAME headers; else 10-bit LE planar 4:2:0
		double fps = 120.0;
		long long headerBytes = 0;
		long long frameBytes = 0;
		int frames = 0;
	};

	struct FileGuard
	{
		FILE* f = nullptr;
		~FileGuard()
		{
			if (f)
				fclose(f);
		}
	};

	bool OpenClip(Clip& clip)
	{
		FileGuard fg;
		if (fopen_s(&fg.f, clip.path.c_str(), "rb") != 0 || !fg.f) return false;
		FILE* f = fg.f;
		_fseeki64(f, 0, SEEK_END);
		const long long size = _ftelli64(f);
		if (clip.y4m)
		{
			_fseeki64(f, 0, SEEK_SET);
			char header[512] = {};
			fgets(header, sizeof(header), f);
			const std::string text(header);
			clip.headerBytes = static_cast<long long>(text.size());
			std::istringstream in(text);
			for (std::string word; in >> word;)
			{
				if (word[0] == 'W') clip.width = std::stoi(word.substr(1));
				else if (word[0] == 'H') clip.height = std::stoi(word.substr(1));
				else if (word[0] == 'F')
				{
					const size_t colon = word.find(':');
					clip.fps = std::stod(word.substr(1, colon - 1)) / std::stod(word.substr(colon + 1));
				}
			}
			clip.frameBytes = 6 + static_cast<long long>(clip.width) * clip.height * 3 / 2;
		}
		else
			clip.frameBytes = static_cast<long long>(clip.width) * clip.height * 3;   // 2 bytes x 1.5
		clip.frames = static_cast<int>((size - clip.headerBytes) / clip.frameBytes);
		return clip.frames > 0;
	}

	// Bug hunt 2 (owner 2026-10-17): the intended measurement, independent of
	// VP's code - what the owner's script's screenshot would read of the whole
	// picture, the picture only (no subtitles or overlays in these clips): the
	// frame as the screen's 8-bit grey (madVR's limited levels inside Windows'
	// full range: the limited code), cv2.resize to 854x480 with INTER_AREA
	// (exact fractional area weights, rounded to 8 bits as cv2 does), its
	// maximum, and its mean over the whole picture (the script's fixed crop
	// rows 57..423 assumed a scope picture: a limitation, not its intent).
	struct ScriptView
	{
		double apl = 16.0;
		double maximum = 16.0;
	};

	ScriptView ScriptScreenshot(const std::vector<uint8_t>& grey, int width, int height)
	{
		const int gridW = 854, gridH = 480;
		const double sx = static_cast<double>(width) / gridW, sy = static_cast<double>(height) / gridH;
		struct Split { int box; double w0; };
		auto splits = [](int count, double scale, int boxes)
		{
			std::vector<Split> out(count);
			for (int i = 0; i < count; ++i)
			{
				const int box = std::min(boxes - 1, static_cast<int>(std::floor(i / scale)));
				const double edge = (box + 1) * scale;
				out[i] = { box, box + 1 < boxes ? std::min(1.0, edge - i) : 1.0 };
			}
			return out;
		};
		const std::vector<Split> columns = splits(width, sx, gridW), rows = splits(height, sy, gridH);
		std::vector<double> acc(static_cast<size_t>(gridW) * gridH, 0.0);
		std::vector<double> line(static_cast<size_t>(gridW) + 1);
		for (int y = 0; y < height; ++y)
		{
			std::fill(line.begin(), line.end(), 0.0);
			const uint8_t* row = grey.data() + static_cast<size_t>(y) * width;
			for (int x = 0; x < width; ++x)
			{
				const Split& c = columns[x];
				line[c.box] += c.w0 * row[x];
				line[c.box + 1] += (1.0 - c.w0) * row[x];
			}
			const Split& r = rows[y];
			for (int bx = 0; bx < gridW; ++bx)
			{
				acc[static_cast<size_t>(r.box) * gridW + bx] += r.w0 * line[bx];
				if (r.box + 1 < gridH)
					acc[static_cast<size_t>(r.box + 1) * gridW + bx] += (1.0 - r.w0) * line[bx];
			}
		}
		ScriptView view;
		double sum = 0.0, maximum = 0.0;
		for (double a : acc)
		{
			const double value = std::min(255.0, std::floor(a / (sx * sy) + 0.5));
			sum += value;
			maximum = std::max(maximum, value);
		}
		view.apl = sum / acc.size();
		view.maximum = maximum;
		return view;
	}

	// Every `step`-th frame measured as VP's look-ahead measures a raw frame
	// (3x3 block means on a grid of at most 96 x 54, limited-range codes; the
	// identity transfer: the frame's own signal; the peak from every pixel at
	// the look-ahead's bounded read, led_peak_full_coverage), and the script's
	// view of the same frame (ScriptScreenshot), cached per clip.
	bool MeasureClip(const Clip& clip, int step, const std::string& cacheDir, std::vector<RawMeasurement>& out,
		std::vector<ScriptView>& views)
	{
		const std::string cache = cacheDir + clip.name + "-" + std::to_string(step) + "-v2.ledraw";
		{
			std::ifstream in(cache, std::ios::binary);
			int count = 0;
			if (in.read(reinterpret_cast<char*>(&count), sizeof(count)) && count > 0)
			{
				out.resize(count);
				views.resize(count);
				if (in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(sizeof(RawMeasurement)) * count) &&
					in.read(reinterpret_cast<char*>(views.data()), static_cast<std::streamsize>(sizeof(ScriptView)) * count))
					return true;
			}
		}
		FileGuard fg;
		if (fopen_s(&fg.f, clip.path.c_str(), "rb") != 0 || !fg.f) return false;
		FILE* f = fg.f;
		const size_t lumaSamples = static_cast<size_t>(clip.width) * clip.height;
		std::vector<uint16_t> p010(lumaSamples * 3 / 2, 0);
		std::vector<uint8_t> bytes(clip.y4m ? lumaSamples : 0);
		AnalysisLumaSource luma;
		luma.data = reinterpret_cast<const uint8_t*>(p010.data());
		luma.dataBytes = p010.size() * 2;
		luma.width = clip.width;
		luma.height = clip.height;
		luma.rowBytes = luma.chromaRowBytes = static_cast<size_t>(clip.width) * 2;
		luma.format = AnalysisLumaFormat::P010;
		luma.encoding = VideoFrameEncoding::V210;
		luma.colorspace = ColorSpace::REC_709;
		QueuedFrameStatistics::PictureRect rect{ 0, 0, clip.width, clip.height };
		const RawTransfer transfer = IdentityRawTransfer();
		std::vector<uint8_t> grey(lumaSamples);
		out.clear();
		views.clear();
		for (int frame = 0; frame < clip.frames; frame += step)
		{
			const long long offset = clip.headerBytes + static_cast<long long>(frame) * clip.frameBytes + (clip.y4m ? 6 : 0);
			_fseeki64(f, offset, SEEK_SET);
			if (clip.y4m)
			{
				if (fread(bytes.data(), 1, lumaSamples, f) != lumaSamples) break;
				for (size_t i = 0; i < lumaSamples; ++i) p010[i] = static_cast<uint16_t>(bytes[i] << 8);
				grey = bytes;
			}
			else
			{
				if (fread(p010.data(), 2, lumaSamples, f) != lumaSamples) break;
				for (size_t i = 0; i < lumaSamples; ++i)
				{
					grey[i] = static_cast<uint8_t>(std::min(255, (p010[i] + 2) / 4));   // 10-bit to the screen's 8 bits
					p010[i] = static_cast<uint16_t>(p010[i] << 6);
				}
			}
			RawMeasurement raw;
			RawMeasureOptions options;   // the defaults: the peak from every pixel, the frame fills the screen
			if (!MeasureRawFrame(luma, rect, transfer, raw, -1, &options)) break;
			out.push_back(raw);
			views.push_back(ScriptScreenshot(grey, clip.width, clip.height));
		}
		if (out.empty()) return false;
		std::ofstream save(cache, std::ios::binary | std::ios::trunc);
		const int count = static_cast<int>(out.size());
		save.write(reinterpret_cast<const char*>(&count), sizeof(count));
		save.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(sizeof(RawMeasurement)) * count);
		save.write(reinterpret_cast<const char*>(views.data()), static_cast<std::streamsize>(sizeof(ScriptView)) * count);
		return true;
	}

	// The picture darkened about black: code' = 16 + (code - 16) k. Exact for
	// the block means (sums, cells, the maximum); the histogram is re-binned.
	RawMeasurement Darkened(const RawMeasurement& raw, double k)
	{
		if (k == 1.0) return raw;
		RawMeasurement out = raw;
		const double black = 16.0 * SUM_SCALE;
		auto scale = [&](uint32_t value, uint32_t count)
		{
			const double base = black * count;
			return static_cast<uint32_t>(std::max(0.0, base + (static_cast<double>(value) - base) * k) + 0.5);
		};
		out.sum = scale(raw.sum, raw.blocks);
		out.maximum = raw.maximum ? scale(raw.maximum, 1) : 0;
		std::fill(std::begin(out.histogram), std::end(out.histogram), 0u);
		for (int bin = 0; bin < HISTOGRAM_BINS; ++bin)
		{
			const double code = 16.0 + (bin + 0.5 - 16.0) * k;
			out.histogram[std::max(0, std::min(static_cast<int>(code), HISTOGRAM_BINS - 1))] += raw.histogram[bin];
		}
		return out;
	}

	ScriptView Darkened(const ScriptView& view, double k)
	{
		return { 16.0 + (view.apl - 16.0) * k, 16.0 + (view.maximum - 16.0) * k };
	}

	struct Tick { double t; int frame, mean, maximum, hl, tp, tc; };
	struct Command { double t; std::string kind; int value; };

	std::vector<std::vector<std::string>> ReadCsv(const std::string& path)
	{
		std::vector<std::vector<std::string>> rows;
		std::ifstream in(path);
		std::string line;
		std::getline(in, line);   // header
		while (std::getline(in, line))
		{
			std::vector<std::string> cells;
			std::stringstream row(line);
			for (std::string cell; std::getline(row, cell, ',');) cells.push_back(cell);
			rows.push_back(cells);
		}
		return rows;
	}

	std::vector<Tick> ReadTicks(const std::string& path)
	{
		std::vector<Tick> ticks;
		for (const auto& c : ReadCsv(path))
			if (c.size() >= 7)
				ticks.push_back({ std::stod(c[0]), std::stoi(c[1]), std::stoi(c[2]), std::stoi(c[3]), std::stoi(c[4]),
					std::stoi(c[5]), std::stoi(c[6]) });
		return ticks;
	}

	std::vector<Command> ReadCommands(const std::string& path)
	{
		std::vector<Command> commands;
		for (const auto& c : ReadCsv(path))
			if (c.size() >= 3) commands.push_back({ std::stod(c[0]), c[1], std::stoi(c[2]) });
		return commands;
	}

	// A command timeline's level at time t (ms): the last value sent at or before t.
	int LevelAt(const std::vector<Command>& commands, const char* kind, double t, int initial)
	{
		int level = initial;
		for (const Command& c : commands)
		{
			if (c.t > t) break;
			if (c.kind == kind) level = c.value;
		}
		return level;
	}

	struct LevelDifference { double meanLight = 0, meanContrast = 0; int maxLight = 0, maxContrast = 0; double sameShare = 0; };

	LevelDifference Compare(const std::vector<Command>& a, const std::vector<Command>& b, double endMs)
	{
		LevelDifference d;
		int samples = 0, same = 0;
		for (double t = 0; t < endMs; t += 50.0)
		{
			const int la = LevelAt(a, "LPW1", t, 255), lb = LevelAt(b, "LPW1", t, 255);
			const int ca = LevelAt(a, "CNTR", t, 50), cb = LevelAt(b, "CNTR", t, 50);
			d.meanLight += std::abs(la - lb);
			d.meanContrast += std::abs(ca - cb);
			d.maxLight = std::max(d.maxLight, std::abs(la - lb));
			d.maxContrast = std::max(d.maxContrast, std::abs(ca - cb));
			same += la == lb && ca == cb ? 1 : 0;
			++samples;
		}
		if (samples)
		{
			d.meanLight /= samples;
			d.meanContrast /= samples;
			d.sameShare = static_cast<double>(same) / samples;
		}
		return d;
	}

	std::string Describe(const LevelDifference& d)
	{
		char text[256];
		sprintf_s(text, "LED level |diff| mean %.2f max %d; CNTR |diff| mean %.2f max %d; identical %.1f%% of the time",
			d.meanLight, d.maxLight, d.meanContrast, d.maxContrast, d.sameShare * 100.0);
		return text;
	}

	struct ProcessGuard
	{
		PROCESS_INFORMATION pi{};
		bool running = false;
		~ProcessGuard()
		{
			if (running && pi.hProcess)
			{
				TerminateProcess(pi.hProcess, 1);
				WaitForSingleObject(pi.hProcess, 5000);
			}
			if (pi.hThread)
				CloseHandle(pi.hThread);
			if (pi.hProcess)
				CloseHandle(pi.hProcess);
		}
	};

	bool RunPython(const std::string& commandLine, std::string& output)
	{
		STARTUPINFOA startup{};
		startup.cb = sizeof(startup);
		ProcessGuard proc;
		std::string line = commandLine;
		if (!CreateProcessA(nullptr, &line[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &proc.pi))
		{
			output = "could not start: " + commandLine;
			return false;
		}
		proc.running = true;
		const DWORD waitResult = WaitForSingleObject(proc.pi.hProcess, 600000);
		if (waitResult != WAIT_OBJECT_0)
		{
			output = "timed out waiting for: " + commandLine;
			return false;
		}
		proc.running = false;
		DWORD code = 1;
		GetExitCodeProcess(proc.pi.hProcess, &code);
		return code == 0;
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(LedScriptCorrelationTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(ScriptAndVpCopyAgreeOnRealClips)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ScriptAndVpCopyAgreeOnRealClips)
		{
			std::string footage = Env("VP_TEST_REAL_FOOTAGE");
			const DWORD footageAttrs = footage.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesA(footage.c_str());
			const bool footageReady = !footage.empty() && footageAttrs != INVALID_FILE_ATTRIBUTES &&
				(footageAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
			char python[MAX_PATH] = {};
			const bool pythonReady = SearchPathA(nullptr, "python.exe", nullptr, MAX_PATH, python, nullptr) != 0;
			const std::string prereqReason = footage.empty()
				? "set VP_TEST_REAL_FOOTAGE to the 4K clip directory"
				: (!footageReady ? ("VP_TEST_REAL_FOOTAGE directory not found: " + footage) : "python.exe not found on PATH");
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage,
				"ScriptAndVpCopyAgreeOnRealClips", footageReady && pythonReady, prereqReason))
				return;
			if (footage.back() != '\\' && footage.back() != '/')
				footage += "\\";
			const VpvTestSupport::ScopedTempDir scratchDir("vp-led-correlation");
			std::string outDir = scratchDir.path;
			if (!outDir.empty() && outDir.back() != '\\' && outDir.back() != '/')
				outDir += "\\";
			// The repository from this source file's path: src\VP-V\tests\suite\LedScriptCorrelationTests.cpp.
			std::string repo = __FILE__;
			for (int up = 0; up < 5; ++up) repo = repo.substr(0, repo.find_last_of("\\/"));
			const std::string simulator = repo + "\\tools\\led_script_sim.py";
			const std::string script = repo + "\\tools\\led-reference\\main_vp.py";

			// Every expected clip must exist, open, and contain frames once Kind::Footage is satisfied.
			std::vector<Clip> clips;
			for (const char* name : { "Bosphorus", "Jockey", "ReadySetGo", "ShakeNDry", "YachtRide" })
			{
				Clip c;
				c.name = name;
				c.path = footage + name + "_3840x2160_120fps_420_10bit_YUV.yuv";
				Assert::IsTrue(OpenClip(c),
					(L"missing or unreadable required clip: " + std::wstring(c.path.begin(), c.path.end())).c_str());
				clips.push_back(c);
			}
			for (const char* name : { "crowd_run", "park_joy" })
			{
				Clip c;
				c.name = name;
				c.path = footage + name + "_2160p50.y4m";
				c.y4m = true;
				Assert::IsTrue(OpenClip(c),
					(L"missing or unreadable required clip: " + std::wstring(c.path.begin(), c.path.end())).c_str());
				clips.push_back(c);
			}
			Assert::AreEqual<size_t>(7, clips.size(), L"all 7 expected clips in VP_TEST_REAL_FOOTAGE must be loaded");
			std::vector<std::vector<RawMeasurement>> measured(clips.size());
			std::vector<std::vector<ScriptView>> viewed(clips.size());
			for (size_t i = 0; i < clips.size(); ++i)
			{
				const int step = std::max(1, static_cast<int>(std::lround(clips[i].fps / 24.0)));
				Assert::IsTrue(MeasureClip(clips[i], step, outDir, measured[i], viewed[i]), std::wstring(clips[i].name.begin(), clips[i].name.end()).c_str());
			}

			// The scenes: per clip bright, a cut to darker, a fade through black,
			// dark, very dark, and a cut back to bright - every band of the
			// script's power and contrast tables, its fast dumps and its
			// anti-pump. Played forwards, then backwards (seamless).
			struct Shown { const RawMeasurement* raw; const ScriptView* view; double k; };
			std::vector<Shown> shown;
			const RawMeasurement black = Darkened(measured[0][0], 0.0);
			const ScriptView blackView = Darkened(viewed[0][0], 0.0);
			for (size_t i = 0; i < clips.size(); ++i)
			{
				const auto& m = measured[i];
				const auto& v = viewed[i];
				const int n = static_cast<int>(m.size());
				auto play = [&](double k, bool backwards)
				{
					for (int j = 0; j < n; ++j)
					{
						const int at = backwards ? n - 1 - j : j;
						shown.push_back({ &m[at], &v[at], k });
					}
				};
				auto fade = [&](double from, double to, int frames, bool backwards)
				{
					for (int j = 0; j < frames; ++j)
					{
						const int at = backwards ? n - 1 - (j % n) : j % n;
						shown.push_back({ &m[at], &v[at], from + (to - from) * (j + 1) / frames });
					}
				};
				play(1.0, false);
				play(0.4, true);
				fade(0.4, 0.0, 48, false);
				for (int j = 0; j < 24; ++j) shown.push_back({ &black, &blackView, 1.0 });
				fade(0.0, 0.15, 48, true);
				play(0.15, false);
				play(0.08, true);
				play(1.0, false);
			}

			LedDriveConfig config;
			config.enabled = true;
			config.mode = Mode::Script;
			StatsBuilder builder(config);
			const double frameMs = 1000.0 / 24.0;
			std::vector<FrameStats> stats;
			stats.reserve(shown.size());
			// I: VP's measurement against the picture's (the script's view).
			int highlightAgree = 0;
			double peakDifference = 0.0, peakDifferenceMax = 0.0, aplDifference = 0.0, aplDifferenceMax = 0.0;
			{
				std::ofstream timeline(outDir + "led-timeline.csv", std::ios::trunc);
				// apl/max/hl: the picture as the script's screenshot reads it (screenshot
				// loops); vp_*: VP's measurement (the feed).
				timeline << "t_ms,apl,max,hl,vp_apl,vp_max,vp_hl\n";
				for (size_t f = 0; f < shown.size(); ++f)
				{
					stats.push_back(builder.Build(Darkened(*shown[f].raw, shown[f].k), f * frameMs));
					const FrameStats& s = stats.back();
					const ScriptView view = Darkened(*shown[f].view, shown[f].k);
					const int vpHl = s.maximum >= config.scriptHighlightCode ? 1 : 0;
					const int viewHl = view.maximum >= config.scriptHighlightCode ? 1 : 0;
					highlightAgree += vpHl == viewHl ? 1 : 0;
					peakDifference += std::abs(s.maximum - view.maximum);
					peakDifferenceMax = std::max(peakDifferenceMax, std::abs(s.maximum - view.maximum));
					aplDifference += std::abs(s.apl - view.apl);
					aplDifferenceMax = std::max(aplDifferenceMax, std::abs(s.apl - view.apl));
					timeline << f * frameMs << "," << view.apl << "," << view.maximum << "," << viewHl << ","
						<< s.apl << "," << s.maximum << "," << vpHl << "\n";
				}
			}
			const double endMs = shown.size() * frameMs;

			// The real script on that timeline: fed VP's measurement, and with its screenshots.
			std::string output;
			const std::string base = std::string("\"") + python + "\" -I \"" + simulator + "\" --script \"" + script +
				"\" --timeline \"" + outDir + "led-timeline.csv\"" +
				// The script's real costs on the cinema PC (seconds): a screenshot
				// with its resize, and one cmd echo to the port.
				(Env("VP_TEST_LED_SHOT").empty() ? std::string() : " --shot " + Env("VP_TEST_LED_SHOT")) +
				(Env("VP_TEST_LED_CMD").empty() ? std::string() : " --cmd " + Env("VP_TEST_LED_CMD")) + " --out \"";
			Assert::IsTrue(RunPython(base + outDir + "fed\"", output), L"the simulator (fed) ran");
			Assert::IsTrue(RunPython(base + outDir + "shots\" --no-feed", output), L"the simulator (screenshots) ran");
			const std::vector<Tick> ticks = ReadTicks(outDir + "fed_ticks.csv");
			const std::vector<Command> scriptCommands = ReadCommands(outDir + "fed_commands.csv");
			const std::vector<Command> shotCommands = ReadCommands(outDir + "shots_commands.csv");
			Assert::IsTrue(ticks.size() > 100, L"the script ran its loop");

			// A: VP's copy on exactly the frame each loop decided on.
			ScriptController shadow(config);
			shadow.Reset(255, 50);
			int lightTargetDiffer = 0, contrastTargetDiffer = 0, commandsDiffer = 0, compared = 0;
			std::string firstDivergence;
			size_t next = 0;
			while (next < scriptCommands.size() && (ticks.empty() || scriptCommands[next].t < ticks[0].t)) ++next;   // the start's LPW1 255 / CNTR 50
			for (size_t i = 0; i < ticks.size(); ++i)
			{
				const Tick& tick = ticks[i];
				if (tick.frame < 0 || tick.frame >= static_cast<int>(stats.size())) continue;
				const ControllerOutput out = shadow.Tick(stats[tick.frame]);
				std::vector<std::pair<std::string, int>> mine, theirs;
				if (out.lightCommand >= 0) mine.push_back({ "LPW1", out.lightCommand });
				for (const ContrastStep& step : out.contrastSchedule) mine.push_back({ "CNTR", step.contrast });
				const double until = i + 1 < ticks.size() ? ticks[i + 1].t : 1e18;
				while (next < scriptCommands.size() && scriptCommands[next].t < until)
				{
					theirs.push_back({ scriptCommands[next].kind, scriptCommands[next].value });
					++next;
				}
				++compared;
				const bool targetsDiffer = out.lightTarget != tick.tp || out.contrastTarget != tick.tc;
				lightTargetDiffer += out.lightTarget != tick.tp ? 1 : 0;
				contrastTargetDiffer += out.contrastTarget != tick.tc ? 1 : 0;
				commandsDiffer += mine != theirs ? 1 : 0;
				if (firstDivergence.empty() && (targetsDiffer || mine != theirs))
				{
					std::ostringstream text;
					text << "first divergence at loop " << i << " (t=" << tick.t / 1000.0 << " s, frame " << tick.frame << ", mean "
						<< tick.mean << ", max " << tick.maximum << "): script targets " << tick.tp << "/" << tick.tc << " VP "
						<< out.lightTarget << "/" << out.contrastTarget << "; script sent";
					for (const auto& c : theirs) text << " " << c.first << " " << c.second;
					text << "; VP would send";
					for (const auto& c : mine) text << " " << c.first << " " << c.second;
					firstDivergence = text.str();
				}
			}

			// B: VP's internal script mode in its own timing on the same frames.
			ScriptController internal(config);
			internal.Reset(255, 50);
			std::vector<Command> vpCommands = { { 0.0, "LPW1", 255 }, { 0.0, "CNTR", 50 } };
			for (double t = 0.0; t < endMs;)
			{
				const int frame = std::min(static_cast<int>(t / frameMs), static_cast<int>(stats.size()) - 1);
				const ControllerOutput out = internal.Tick(stats[frame]);
				double sendsDone = t, floor = t;
				if (out.lightCommand >= 0)
				{
					vpCommands.push_back({ t, "LPW1", out.lightCommand });
					if (out.contrastSchedule.empty()) floor = t + out.durationMs;
				}
				int previous = 0;
				for (const ContrastStep& step : out.contrastSchedule)
				{
					sendsDone += step.offsetMs - previous;
					previous = step.offsetMs;
					vpCommands.push_back({ sendsDone, "CNTR", step.contrast });
				}
				t = std::max({ t + config.tickMs, sendsDone, floor });
			}

			// B': the same with script_pacing: script, at the simulator's costs.
			const int shotMs = Env("VP_TEST_LED_SHOT").empty() ? 150 : static_cast<int>(std::lround(std::stod(Env("VP_TEST_LED_SHOT")) * 1000.0));
			const int echoMs = Env("VP_TEST_LED_CMD").empty() ? 30 : static_cast<int>(std::lround(std::stod(Env("VP_TEST_LED_CMD")) * 1000.0));
			ScriptController paced(config);
			paced.Reset(255, 50);
			std::vector<Command> pacedCommands = { { 0.0, "LPW1", 255 }, { 0.0, "CNTR", 50 } };
			std::vector<ScriptSend> sends;
			// The script's start: LPW1 255 and CNTR 50, one echo each, then its loop.
			for (double t = 2.0 * echoMs; t < endMs;)
			{
				const int frame = std::min(static_cast<int>(t / frameMs), static_cast<int>(stats.size()) - 1);
				const ControllerOutput out = paced.Tick(stats[frame]);
				const int length = PaceScriptTick(out, shotMs, echoMs, sends);
				for (const ScriptSend& send : sends)
					pacedCommands.push_back({ t + send.offsetMs, send.light ? "LPW1" : "CNTR", send.value });
				t += std::max(length, 1);
			}
			const LevelDifference pacedVsScript = Compare(pacedCommands, scriptCommands, endMs);
			const LevelDifference internalVsScript = Compare(vpCommands, scriptCommands, endMs);
			const LevelDifference fedVsShots = Compare(scriptCommands, shotCommands, endMs);
			std::ostringstream report;
			report << "LED script correlation (" << clips.size() << " clips, " << shown.size() << " frames at 24 fps, "
				<< endMs / 1000.0 << " s)\n"
				<< "A  rules, VP's copy on the frame each script loop used: " << compared << " loops; light target differs "
				<< lightTargetDiffer << ", contrast target differs " << contrastTargetDiffer << ", commands differ "
				<< commandsDiffer << "\n   " << (firstDivergence.empty() ? std::string("no divergence") : firstDivergence) << "\n"
				<< "B  VP internal script mode (tick_ms " << config.tickMs << ") vs the script: " << Describe(internalVsScript)
				<< "; commands " << vpCommands.size() << " vs " << scriptCommands.size() << "\n"
				<< "B' with script_pacing: script (screenshot " << shotMs << " ms, echo " << echoMs << " ms): "
				<< Describe(pacedVsScript) << "; commands " << pacedCommands.size() << " vs " << scriptCommands.size() << "\n"
				<< "C  the script fed VP's measurement vs its screenshots of the whole picture: " << Describe(fedVsShots)
				<< "; commands " << scriptCommands.size() << " vs " << shotCommands.size() << "\n"
				<< "I  VP's measurement vs the picture (the script's INTER_AREA view): highlight decision agrees on "
				<< 100.0 * highlightAgree / std::max<size_t>(1, shown.size()) << "% of frames; peak |diff| mean "
				<< peakDifference / std::max<size_t>(1, shown.size()) << " max " << peakDifferenceMax
				<< " codes; APL |diff| mean " << aplDifference / std::max<size_t>(1, shown.size()) << " max "
				<< aplDifferenceMax << " codes\n";
			std::ofstream(outDir + "led-correlation.txt", std::ios::trunc) << report.str();
			Logger::WriteMessage(report.str().c_str());
			// The intent: exact rule identity on Section A, finite/populated B' and C timelines
			// (numeric B'/C bounds require a measured reel run), and the same highlight decisions
			// as the whole picture gives (near-threshold frames may round differently).
			const std::string text = report.str();
			const std::wstring wtext(text.begin(), text.end());
			Assert::IsTrue(compared > 0, L"Section A: at least one script loop must be compared");
			Assert::AreEqual(0, lightTargetDiffer, wtext.c_str());
			Assert::AreEqual(0, contrastTargetDiffer, wtext.c_str());
			Assert::AreEqual(0, commandsDiffer, wtext.c_str());
			Assert::IsFalse(pacedCommands.empty(), L"Section B': paced commands must not be empty");
			Assert::IsFalse(scriptCommands.empty(), L"Section B'/C: script commands must not be empty");
			Assert::IsFalse(shotCommands.empty(), L"Section C: screenshot commands must not be empty");
			Assert::IsTrue(std::isfinite(pacedVsScript.sameShare) && std::isfinite(pacedVsScript.meanLight) &&
				std::isfinite(fedVsShots.meanLight) && std::isfinite(fedVsShots.meanContrast), wtext.c_str());
			// P7-19 (05-#28): derived 1-tick quantization upper bounds for Sections B' & C.
			// ScriptController max single-tick step is max(stepsUpDark, stepsDown) (<= 7 levels/tick);
			// one sampling tick (shotMs / frameMs frames) bounds time-averaged mean light drift.
			const double maxStepPerTick = static_cast<double>(config.stepsUpDark.StepFor(255));
			const double pacedTickBound = maxStepPerTick * (static_cast<double>(std::max(config.tickMs, shotMs)) / std::max(frameMs, 1.0));
			const double shotTickBound = maxStepPerTick * (static_cast<double>(std::max(shotMs, 1)) / std::max(frameMs, 1.0));
			Assert::IsTrue(pacedVsScript.meanLight <= pacedTickBound,
				(L"Section B': pacedVsScript.meanLight exceeded derived 1-tick bound: " + wtext).c_str());
			Assert::IsTrue(fedVsShots.meanLight <= shotTickBound,
				(L"Section C: fedVsShots.meanLight exceeded derived 1-tick bound: " + wtext).c_str());
			// Mandatory negative control (Rule 3): shifting the script timeline by +5 ticks must degrade agreement visibly.
			std::vector<Command> shifted = scriptCommands;
			const double shiftMs = 5.0 * static_cast<double>(std::max(config.tickMs, shotMs));
			for (Command& c : shifted)
				c.t += shiftMs;
			const LevelDifference shiftedDiff = Compare(shifted, scriptCommands, endMs);
			Assert::IsTrue(shiftedDiff.meanLight > pacedVsScript.meanLight || shiftedDiff.sameShare < pacedVsScript.sameShare,
				L"negative control: +5-tick shifted timeline must degrade script correlation");
			Assert::IsTrue(highlightAgree >= 0.97 * shown.size(), wtext.c_str());
		}
	};
}
