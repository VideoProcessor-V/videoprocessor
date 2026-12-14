/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// Machine-time evaluation of P14 on the streaming suite (tools/eval/suites/streaming_*.json): CPU only, no GPU. SKIPS (passes
// without doing anything) unless VP_SOURCE_ID_EVAL_DIR names a folder holding reels.tsv, written by
// tools/eval/source_id/make_abr_reels.py. Each reel is a list of segments of the suite's decoded rung files (the same content
// timeline at different rungs, spliced at IDR points like a player's ABR switch). The test decodes them with ffmpeg (10-bit luma),
// feeds tile copies every 0.5 s of the frame clock to TWO real source-resolution monitors - consensus off (today) and consensus
// on - exactly as the render loop does (AnalyseTilesForTest + AutoFactors on every frame) and writes CSV traces that
// tools/eval/source_id/replay.py scores:
//   frames.csv   per analysed frame: frame quality, noise, classical bitrate quality, tier, level, consensus axes, reasons
//   events.csv   every ABR event: detection time and the boundary time
//   engages.csv  every change of the re-base factor, per lane
//   notices.csv  every fired one-time notice
// Enforces hard per-frame finiteness and (0, 1] snapshot/record ratio bounds plus zero false upscale latches on native ABR reels during replay; full metrics are scored in RESULTS.md.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/SourceResolutionDetector.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace SidEval
	{
		struct Segment { std::string path; int start = 0, end = 0; };
		struct Reel
		{
			std::string id, kind;
			double fps = 24.0;
			int width = 0, height = 0;
			std::vector<Segment> segments;
		};

		inline std::string Env(const char* name)
		{
			char* v = nullptr;
			size_t n = 0;
			if (_dupenv_s(&v, &n, name) != 0 || !v)
				return std::string();
			std::string s(v);
			free(v);
			return s;
		}

		inline std::vector<std::string> Split(const std::string& s, char sep)
		{
			std::vector<std::string> out;
			std::string cur;
			for (char c : s)
			{
				if (c == sep) { out.push_back(cur); cur.clear(); }
				else cur.push_back(c);
			}
			out.push_back(cur);
			return out;
		}

		inline std::vector<Reel> ReadManifest(const std::string& path)
		{
			std::vector<Reel> reels;
			std::ifstream in(path);
			std::string line;
			while (std::getline(in, line))
			{
				if (line.empty() || line[0] == '#')
					continue;
				if (!line.empty() && line.back() == '\r') line.pop_back();
				const std::vector<std::string> f = Split(line, '\t');
				if (f.size() < 6 || f[0] == "id")
					continue;
				Reel r;
				r.id = f[0];
				r.kind = f[1];
				r.fps = atof(f[2].c_str());
				r.width = atoi(f[3].c_str());
				r.height = atoi(f[4].c_str());
				for (const std::string& seg : Split(f[5], ';'))
				{
					const size_t at = seg.rfind('@');
					const size_t dash = seg.find('-', at);
					if (at == std::string::npos || dash == std::string::npos) continue;
					Segment s;
					s.path = seg.substr(0, at);
					s.start = atoi(seg.substr(at + 1, dash - at - 1).c_str());
					s.end = atoi(seg.substr(dash + 1).c_str());
					r.segments.push_back(s);
				}
				if (r.fps > 0 && r.width > 0 && r.height > 0 && !r.segments.empty())
					reels.push_back(r);
			}
			return reels;
		}

		// IN-16 (P6-SID-EVAL M3): the NATIVE controls of make_abr_reels.py. The writer names a constant-rung reel
		// "<clip>_<preset>[_cbr]_const_<rung>" with kind "control" and rung "<height>p_<kbps>" (rung_info); the lower rungs of a clip are
		// already scaled to the top raster (an upscale), the top rung (index 0 of the ladder: the greatest height, then the greatest
		// kbps) is coded at the reel raster. So a reel is a native control when it is a control and its rung is the top rung of its clip.
		struct RungName { int height = 0, kbps = 0; };
		inline bool ParseRungName(const std::string& s, RungName& out)
		{
			const size_t p = s.find("p_");
			if (p == std::string::npos || p == 0 || p + 2 >= s.size())
				return false;
			for (size_t i = 0; i < s.size(); ++i)
				if (i != p && i != p + 1 && (s[i] < '0' || s[i] > '9'))
					return false;
			out.height = atoi(s.substr(0, p).c_str());
			out.kbps = atoi(s.substr(p + 2).c_str());
			return out.height > 0 && out.kbps > 0;
		}
		inline bool ControlRung(const Reel& r, std::string& base, RungName& rung)
		{
			static const std::string kConst = "_const_";
			if (r.kind != "control")
				return false;
			const size_t at = r.id.rfind(kConst);
			if (at == std::string::npos)
				return false;
			base = r.id.substr(0, at);
			return ParseRungName(r.id.substr(at + kConst.size()), rung);
		}
		// One flag per reel of `all` (same order): true for the top-rung control of its clip.
		inline std::vector<bool> NativeControlFlags(const std::vector<Reel>& all)
		{
			std::vector<bool> flags(all.size(), false);
			for (size_t i = 0; i < all.size(); ++i)
			{
				std::string base;
				RungName mine;
				if (!ControlRung(all[i], base, mine))
					continue;
				bool top = true;
				for (size_t j = 0; j < all.size() && top; ++j)
				{
					std::string otherBase;
					RungName other;
					if (j == i || !ControlRung(all[j], otherBase, other) || otherBase != base)
						continue;
					if (other.height > mine.height || (other.height == mine.height && other.kbps > mine.kbps))
						top = false;
				}
				flags[i] = top;
			}
			return flags;
		}

		struct ScopedPopen
		{
			FILE* pipe = nullptr;
			explicit ScopedPopen(FILE* p) : pipe(p) {}
			~ScopedPopen() { Close(); }
			ScopedPopen(const ScopedPopen&) = delete;
			ScopedPopen& operator=(const ScopedPopen&) = delete;
			bool Valid() const { return pipe != nullptr; }
			FILE* Get() const { return pipe; }
			int Close()
			{
				if (!pipe)
					return 0;
				FILE* p = pipe;
				pipe = nullptr;
				return _pclose(p);
			}
		};

		// Decodes a segment's frames (10-bit luma) through ffmpeg and calls back with each frame's samples.
		// Returns false if _popen fails, _pclose exits non-zero, or the decoded frame count differs from seg.end - seg.start.
		template <class Fn>
		inline bool DecodeSegment(const std::string& ffmpeg, const Segment& seg, int width, int height, Fn&& fn,
			int* outFrames = nullptr, int* outExitCode = nullptr)
		{
			if (outFrames)
				*outFrames = 0;
			if (outExitCode)
				*outExitCode = -1;
			if (width <= 0 || height <= 0)
				return false;
			std::ostringstream cmd;
			cmd << "\"\"" << ffmpeg << "\" -v error -i \"" << seg.path << "\" -an -vf trim=start_frame=" << seg.start
				<< ":end_frame=" << seg.end << " -pix_fmt gray10le -f rawvideo -\"";
			ScopedPopen pipe(_popen(cmd.str().c_str(), "rb"));
			if (!pipe.Valid())
				return false;
			std::vector<uint16_t> frame(static_cast<size_t>(width) * height);
			int decoded = 0;
			while (fread(frame.data(), sizeof(uint16_t), frame.size(), pipe.Get()) == frame.size())
			{
				fn(frame);
				++decoded;
			}
			const int exitCode = pipe.Close();
			if (outFrames)
				*outFrames = decoded;
			if (outExitCode)
				*outExitCode = exitCode;
			const int expected = (seg.end > seg.start) ? (seg.end - seg.start) : 0;
			if (exitCode != 0)
				return false;
			if (expected > 0 && decoded != expected)
				return false;
			return true;
		}

		struct Lane
		{
			SourceResolutionMonitor::Monitor monitor;
			double fx = 1.0, fy = 1.0;
			uint64_t noticeSeen = 0;
			unsigned long long events = 0;
			bool consensus = false;
		};
	}

	TEST_CLASS(SourceIdStreamingEvalTests)
	{
	public:
		// M3 control (no footage): reel ids and kinds exactly as make_abr_reels.py writes them (:106-146). Old form (id contains
		// "native") selects none of them, so the top-rung controls below are the cases it fails on.
		TEST_METHOD(NativeAbrGateSelectsTheTopRungControls)
		{
			using namespace SidEval;
			auto reel = [](const char* id, const char* kind) {
				Reel r;
				r.id = id;
				r.kind = kind;
				return r;
			};
			const std::vector<Reel> all = {
				reel("sintel_x265_const_1080p_6000", "control"),
				reel("sintel_x265_const_1080p_4500", "control"),
				reel("sintel_x265_const_720p_1500", "control"),
				reel("sintel_x265_down_res_1080p_6000_to_720p_1500", "down_res"),
				reel("sintel_x265_dip_720p_1500", "dip"),
				reel("tos_x265_uhd_cbr_const_1080p_4500", "control"),
				reel("tos_x265_uhd_cbr_const_2160p_16000", "control"),
				reel("streaming_congestion_sintel", "congestion"),
			};
			const std::vector<bool> f = NativeControlFlags(all);
			Assert::IsTrue(f[0], L"the top rung control of a clip is native");
			Assert::IsFalse(f[1], L"a lower-rate rung of the same clip is not the top rung");
			Assert::IsFalse(f[2], L"a lower-resolution rung (scaled to the top raster) is not native");
			Assert::IsFalse(f[3], L"a switch reel is not a control");
			Assert::IsFalse(f[4], L"a dip reel is not a control");
			Assert::IsFalse(f[5], L"the 1080 rung of a 2160 ladder is an upscale");
			Assert::IsTrue(f[6], L"the top rung of the UHD clip is native (listed after a lower rung: order does not decide)");
			Assert::IsFalse(f[7], L"a congestion reel is not a control");
		}

		// AUD02-T28 negative control (pure CPU): DecodeSegment rejects a failing command (_pclose != 0)
		// and rejects a truncated stream (exitCode == 0) whose frame count is below seg.end - seg.start.
		BEGIN_TEST_METHOD_ATTRIBUTE(DecodeSegmentRejectsFailingCommandAndTruncatedStream)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DecodeSegmentRejectsFailingCommandAndTruncatedStream)
		{
			using namespace SidEval;
			Segment seg;
			seg.path = "vpv_missing_input_02.mkv";
			seg.start = 0;
			seg.end = 4;
			int decoded = -1;
			int exitCode = 0;
			const bool okBadCmd = DecodeSegment("vpv_nonexistent_ffmpeg_02.exe", seg, 16, 16,
				[](const std::vector<uint16_t>&) {}, &decoded, &exitCode);
			Assert::IsFalse(okBadCmd, L"DecodeSegment must fail when child command exits non-zero");
			Assert::AreEqual(0, decoded);
			Assert::AreNotEqual(0, exitCode, L"failing command must report non-zero _pclose exit code");

			// Truncated stream with exit code 0: break out of DecodeSegment's inner quote so cmd.exe /c runs
			// "cmd.exe" /c "exit 0" & rem "" -v error ..., outputting 0 bytes (< expected 4 frames) with exitCode == 0
			// and exercising `if (expected > 0 && decoded != expected) return false;` directly.
			decoded = -1;
			exitCode = -1;
			const bool okTrunc = DecodeSegment("cmd.exe\" /c \"exit 0\" & rem \"", seg, 16, 16,
				[](const std::vector<uint16_t>&) {}, &decoded, &exitCode);
			Assert::IsFalse(okTrunc, L"DecodeSegment must reject truncated stream with fewer than seg.end - seg.start frames");
			Assert::AreEqual(0, exitCode, L"truncated stream fixture must exit with code 0 so decoded != expected is exercised");
			Assert::AreEqual(0, decoded, L"truncated stream fixture outputs 0 complete frames");

			// Positive control on zero-length segment (expected == 0, exitCode == 0, decoded == 0): succeeds cleanly.
			Segment emptySeg = seg;
			emptySeg.end = 0;
			decoded = -1;
			exitCode = -1;
			const bool okEmpty = DecodeSegment("cmd.exe\" /c \"exit 0\" & rem \"", emptySeg, 16, 16,
				[](const std::vector<uint16_t>&) {}, &decoded, &exitCode);
			Assert::IsTrue(okEmpty, L"positive control: 0-frame expected segment with exitCode == 0 succeeds");
			Assert::AreEqual(0, exitCode);
			Assert::AreEqual(0, decoded);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ReplayTheAbrReelsThroughTheRealMonitor)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReplayTheAbrReelsThroughTheRealMonitor)
		{
			using namespace SidEval;
			const std::string dir = Env("VP_SOURCE_ID_EVAL_DIR");
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage,
				"ReplayTheAbrReelsThroughTheRealMonitor", !dir.empty(), "set VP_SOURCE_ID_EVAL_DIR"))
				return;
			const std::string manifest = dir + "\\reels.tsv";
			const std::vector<Reel> all = ReadManifest(manifest);
			Assert::IsFalse(all.empty(), L"VP_SOURCE_ID_EVAL_DIR is set but reels.tsv is missing or empty");
			// M3: the zero-false-latch gate must be able to fire: at least one top-rung control in the manifest.
			const std::vector<bool> nativeControl = NativeControlFlags(all);
			int nativeInManifest = 0;
			for (bool b : nativeControl)
				nativeInManifest += b ? 1 : 0;
			Logger::WriteMessage(("SourceIdStreamingEvalTests: " + std::to_string(nativeInManifest) + " native (top-rung control) reels of " +
				std::to_string(all.size())).c_str());
			Assert::IsTrue(nativeInManifest > 0, L"IN-16: no top-rung control reel in reels.tsv: the zero false latch gate would never run");
			std::string ffmpeg = Env("VP_SOURCE_ID_EVAL_FFMPEG");
			if (ffmpeg.empty())
				ffmpeg = "D:\\tools\\ffmpeg-full\\bin\\ffmpeg.exe";
			const std::string only = Env("VP_SOURCE_ID_EVAL_ONLY");

			std::ofstream frames(dir + "\\frames.csv"), events(dir + "\\events.csv"), engages(dir + "\\engages.csv"), notices(dir + "\\notices.csv");
			frames << "reel,t,frame_quality,noise,classical_quality,tier,level,ratioH,ratioV,gen,quality_reason,declared,conf\n";
			events << "reel,detect_t,event_t,direction,magnitude,ratio_step,confidence\n";
			engages << "reel,lane,t,from_y,to_y,why\n";
			notices << "reel,t,text\n";

			int done = 0, nativeDone = 0;
			for (size_t ri = 0; ri < all.size(); ++ri)
			{
				const Reel& reel = all[ri];
				if (!only.empty() && reel.id.find(only) == std::string::npos)
					continue;
				const bool isNativeControl = nativeControl[ri];
				Lane off, on;
				on.consensus = true;
				on.monitor.SetSourceIdConsensus(true);
				Lane* lanes[2] = { &off, &on };
				const double black = 64.0 / 1023.0;
				double lastSubmit = -1e9;
				int g = 0;
				for (const Segment& seg : reel.segments)
				{
					int segFrames = 0;
					const bool segOk = DecodeSegment(ffmpeg, seg, reel.width, reel.height, [&](const std::vector<uint16_t>& luma) {
						const double t = g / reel.fps;
						const uint64_t seq = static_cast<uint64_t>(g) + 1;
						if (t - lastSubmit >= 0.5 - 1e-9)
						{
							lastSubmit = t;
							for (Lane* l : lanes)
							{
								const int tile = l->monitor.TileFor(reel.height);
								int base = 0;
								const std::vector<SourceResolution::TilePlace> places =
									SourceResolution::PlaceTiles(0, 0, reel.width, reel.height, tile, l->monitor.DenseGrid(), &base);
								std::vector<float> values(places.size() * static_cast<size_t>(tile) * tile);
								std::vector<float> tx, ty;
								for (size_t p = 0; p < places.size(); ++p)
								{
									const SourceResolution::TilePlace& pl = places[p];
									for (int y = 0; y < tile; ++y)
									{
										const int sy = (std::min)(reel.height - 1, pl.y0 + y);
										const uint16_t* row = luma.data() + static_cast<size_t>(sy) * reel.width;
										float* dst = &values[(p * tile + y) * tile];
										for (int x = 0; x < tile; ++x)
											dst[x] = static_cast<float>(row[(std::min)(reel.width - 1, pl.x0 + x)]) / 1023.0f;
									}
									tx.push_back(pl.centreX);
									ty.push_back(pl.centreY);
								}
								l->monitor.AnalyseTilesForTest(values, static_cast<int>(places.size()), t, reel.width, reel.height, tx, ty, base,
									tile, black, seq);
							}
							// One row per analysed frame of the consensus lane.
							const SourceResolutionMonitor::Snapshot s = on.monitor.Read();
							SourceIdentity::Record rec;
							const bool have = on.monitor.SourceIdRecord(rec);
							Assert::IsTrue(std::isfinite(s.frameQuality) && std::isfinite(s.frameNoise) &&
								std::isfinite(s.bitrateQuality) && std::isfinite(s.declaredRatio) && std::isfinite(s.confidence),
								L"IN-16: streaming eval monitor snapshot metrics must stay finite");
							if (have)
							{
								Assert::IsTrue(std::isfinite(rec.ratioH) && rec.ratioH > 0.0f && rec.ratioH <= 1.0f + 1e-6f,
									L"IN-16: consensus ratioH must stay finite in (0, 1]");
								Assert::IsTrue(std::isfinite(rec.ratioV) && rec.ratioV > 0.0f && rec.ratioV <= 1.0f + 1e-6f,
									L"IN-16: consensus ratioV must stay finite in (0, 1]");
							}
							frames << reel.id << ',' << t << ',' << s.frameQuality << ',' << s.frameNoise << ',' << s.bitrateQuality << ','
								<< (have ? rec.tier : -2) << ',' << (have ? rec.level : -1.0f) << ',' << (have ? rec.ratioH : -1.0f) << ','
								<< (have ? rec.ratioV : -1.0f) << ',' << (have ? rec.consensusGen : 0ull) << ','
								<< (have ? SourceIdentity::ReasonText(static_cast<SourceIdentity::ReasonCode>(rec.reason[static_cast<int>(SourceIdentity::Field::Quality)])) : "none")
								<< ',' << s.declaredRatio << ',' << s.confidence << '\n';
							if (have && on.monitor.SourceIdEvents() != on.events)
							{
								on.events = on.monitor.SourceIdEvents();
								events << reel.id << ',' << t << ',' << rec.abrTimeUs / 1e6 << ',' << (rec.abrDirection == 1 ? "drop" : "rise") << ','
									<< rec.abrMagnitude << ',' << rec.abrRatioStep << ',' << rec.abrConfidence << '\n';
							}
							std::string text;
							if (on.monitor.TakeSourceIdNotice(on.noticeSeen, text))
								notices << reel.id << ',' << t << ",\"" << text << "\"\n";
						}
						for (int i = 0; i < 2; ++i)
						{
							Lane& l = *lanes[i];
							std::string why;
							double nx = 1.0, ny = 1.0;
							l.monitor.AutoFactors(reel.width, reel.height, 0.8, why, nx, ny, t, seq);
							Assert::IsTrue(std::isfinite(nx) && nx > 0.0 && nx <= 1.0 + 1e-9, L"IN-16: AutoFactors fx must stay finite in (0, 1]");
							Assert::IsTrue(std::isfinite(ny) && ny > 0.0 && ny <= 1.0 + 1e-9, L"IN-16: AutoFactors fy must stay finite in (0, 1]");
							if (isNativeControl)
								Assert::IsTrue(nx >= 1.0 - 1e-9 && ny >= 1.0 - 1e-9, L"IN-16: native ABR rung must produce zero false upscale latches");
							if (std::fabs(nx - l.fx) > 1e-9 || std::fabs(ny - l.fy) > 1e-9)
							{
								engages << reel.id << ',' << (i == 0 ? "off" : "on") << ',' << t << ',' << l.fy << ',' << ny << ",\"" << why << "\"\n";
								l.fx = nx;
								l.fy = ny;
							}
						}
						++g;
					}, &segFrames);
					Assert::IsTrue(segOk, L"DecodeSegment must succeed with _pclose == 0 and exact segment frame count");
					if (seg.end > seg.start)
						Assert::AreEqual(seg.end - seg.start, segFrames, L"per-segment decoded frame count must equal seg.end - seg.start");
				}
				Assert::IsTrue(g > 0, L"each evaluated ABR reel must decode at least one frame");
				++done;
				nativeDone += isNativeControl ? 1 : 0;
				Logger::WriteMessage((reel.id + ": " + std::to_string(g) + " frames").c_str());
			}
			Logger::WriteMessage(("SourceIdStreamingEvalTests: " + std::to_string(done) + " reels, zero false latch gate applied to " +
				std::to_string(nativeDone)).c_str());
			Assert::IsTrue(done > 0, L"at least one ABR reel must be evaluated");
		}
	};
}
