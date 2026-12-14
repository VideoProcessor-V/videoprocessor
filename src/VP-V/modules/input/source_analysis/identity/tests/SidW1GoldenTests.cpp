/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// SID fix M1 (2026-11-28): the default-OFF identity of the source-identity code is proven against the REAL W1 code path, not the new
// code against itself. The golden file golden\sid_w1_default_trace.txt was recorded by THIS test compiled into a build of the W1 base
// bfd055d1f (VP_SID_W1_GOLDEN_RECORD=<file>, see the fix log); at every later tip the same script must reproduce it byte for byte.
// The script drives the production ChainEstimator (default settings; native, 2x 10-bit and 2x 8-bit planes, cuts) and the production
// SourceResolutionMonitor (default settings: consensus off, chain off; AnalyseTilesForTest + AutoFactors on the same planes) and writes
// every published record (G::Pack bytes), every evaluation detail, the status line, the counters and the monitor's snapshot / factors.
// The file uses only APIs present at bfd055d1f.
// P6-SID-EVAL B1: record mode (the env variable set) writes the trace and then FAILS: a recording run compares nothing and is never a pass.
// P6-SID-EVAL B2: the default trace never latches (every status row "acquiring", every monitor confidence 0), so it covers only the
// acquisition path. A second script (LatchScript: four 2x 10-bit shots with cuts) reaches the confident reading; its recording
// golden\sid_w1_latch_trace.txt (VP_SID_W1_LATCH_GOLDEN_RECORD=<file>, recorded from a bfd055d1f build, never from a later tip) must hold
// confident 2x rows (checked ON THE GOLDEN, so a recording that does not latch fails) and be reproduced byte for byte at every tip.
#include "pch.h"
#include "CppUnitTest.h"

#include "ChainEstimatorFixtures.h"

#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace SidW1Golden
	{
		namespace C = SourceIdentity::Chain;
		namespace G = SourceIdentity::Geometry;

		inline std::string Num(double v)
		{
			char b[48];
			std::snprintf(b, sizeof(b), "%.17g", v);
			return b;
		}

		inline std::string Hex(const G::Packed& p)
		{
			static const char* const k = "0123456789abcdef";
			std::string s;
			for (size_t i = 0; i < G::kRecordBytesMax; ++i)
			{
				s += k[p.bytes[i] >> 4];
				s += k[p.bytes[i] & 15];
			}
			return s;
		}

		// AUD02-T01 Option (a): project a current v2 SourceGeometry::Packed record (388 bytes, header version 2,
		// trailing bit-depth forensic fields at bytes 379..387) onto the W1 (bfd055d1f) v1 379-byte wire layout
		// (header version 1, total length 379 = 0x017b, zero-padded bytes 379..511) so W1 geometry behavioral
		// equivalence is verified byte-for-byte against the authentic bfd055d1f-recorded golden traces.
		inline G::Packed ProjectPackedToW1V1(const G::Packed& v2)
		{
			constexpr size_t kW1V1Bytes = 379u; // 8-byte header + 371-byte W1 v1 geometry payload
			G::Packed out = v2;
			out.bytes[0] = 1u;                                             // W1 unitVersion = 1
			out.bytes[1] = static_cast<uint8_t>(G::kMagic);                // kMagic = 0x47
			out.bytes[2] = static_cast<uint8_t>(kW1V1Bytes & 0xFFu);       // lengthBytes low byte (0x7b)
			out.bytes[3] = static_cast<uint8_t>((kW1V1Bytes >> 8) & 0xFFu);// lengthBytes high byte (0x01)
			std::memset(out.bytes + kW1V1Bytes, 0, sizeof(out.bytes) - kW1V1Bytes);
			return out;
		}

		// n x m bilinear upscale of a fixture plane to w x h, quantised to `step` codes.
		inline ChainFx::Plane Upscaled(int lw, int lh, int w, int h, uint32_t seed, int step)
		{
			const ChainFx::Plane lowRes = ChainFx::MakePlane(lw, lh, seed, 1);
			ChainFx::Plane p;
			p.w = w;
			p.h = h;
			p.luma.assign(static_cast<size_t>(w) * h, 0);
			const double kx = static_cast<double>(lw) / w, ky = static_cast<double>(lh) / h;
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double sx = (x + 0.5) * kx - 0.5, sy = (y + 0.5) * ky - 0.5;
					const int ix = (std::max)(0, (std::min)(lowRes.w - 2, static_cast<int>(std::floor(sx))));
					const int iy = (std::max)(0, (std::min)(lowRes.h - 2, static_cast<int>(std::floor(sy))));
					const double ax = (std::min)(1.0, (std::max)(0.0, sx - ix)), ay = (std::min)(1.0, (std::max)(0.0, sy - iy));
					auto at = [&](int xx, int yy) { return static_cast<double>(lowRes.luma[static_cast<size_t>(yy) * lowRes.w + xx]); };
					double v = (at(ix, iy) * (1 - ax) + at(ix + 1, iy) * ax) * (1 - ay) + (at(ix, iy + 1) * (1 - ax) + at(ix + 1, iy + 1) * ax) * ay;
					v = std::floor(v / step + 0.5) * step;
					p.luma[static_cast<size_t>(y) * w + x] = static_cast<uint16_t>(v);
				}
			return p;
		}

		inline void Script(std::vector<ChainFx::Plane>& planes)
		{
			planes.clear();
			planes.push_back(ChainFx::MakePlane(1920, 1080, 5, 1));            // native 10-bit
			planes.push_back(Upscaled(960, 540, 1920, 1080, 7, 1));          // 2x, 10-bit
			planes.push_back(Upscaled(960, 540, 1920, 1080, 11, 4));         // 2x, 8-bit ladder
			planes.push_back(Upscaled(1280, 720, 1920, 1080, 13, 1));        // 3/2, 10-bit
		}

		// One shot of a script: the plane shown and its length in source seconds (a cut starts every shot but the first). A plain
		// aggregate (brace-initialised everywhere).
		struct Shot
		{
			size_t plane;
			double seconds;
		};

		const double kEstimatorStep = 0.25;   // source seconds per estimator frame
		const double kMonitorStep = 0.5;      // source seconds per analysed monitor frame

		// Planes 0 .. count-1 once each, `seconds` per plane.
		inline std::vector<Shot> EachPlaneFor(size_t count, double seconds)
		{
			std::vector<Shot> shots;
			for (size_t k = 0; k < count; ++k)
				shots.push_back({ k, seconds });
			return shots;
		}

		// The shot index of frame i at `step` seconds per frame (-1 past the end).
		inline int ShotOfFrame(const std::vector<Shot>& shots, int i, double step, bool& first)
		{
			int start = 0;
			for (size_t s = 0; s < shots.size(); ++s)
			{
				const int frames = static_cast<int>(std::lround(shots[s].seconds / step));
				if (i < start + frames)
				{
					first = i == start;
					return static_cast<int>(s);
				}
				start += frames;
			}
			return -1;
		}

		inline int FramesOf(const std::vector<Shot>& shots, double step)
		{
			int n = 0;
			for (const Shot& s : shots)
				n += static_cast<int>(std::lround(s.seconds / step));
			return n;
		}

		inline void RunEstimatorShots(std::ostringstream& o, const std::vector<ChainFx::Plane>& planes, const std::vector<Shot>& shots)
		{
			ChainFx::ManualClock clock;
			C::ChainEstimator est(C::EstimatorSettings(), clock.Fn());
			est.SetSynchronous(true);
			est.SetEvaluationObserver([&o](const C::EvaluationDetail& d) {
				o << "E" << d.seq << ',' << d.timeUs << ',' << d.shotId << ',' << d.stepCodes << '\n';
				for (int a = 0; a < 2; ++a)
					for (const C::CandidateDetail& c : d.axis[a].cands)
						o << a << ',' << c.n << ',' << c.exact << ',' << Num(c.stat) << ',' << Num(c.coarseStat) << ',' << c.kernel << ','
							<< c.linesGated << ',' << c.informative << ',' << c.evJudged << ',' << Num(c.evStat) << '\n';
			});
			est.SetMode(C::EstimatorMode::Shadow);
			const double step = kEstimatorStep;
			const int frames = FramesOf(shots, step);
			for (int i = 0; i < frames; ++i)
			{
				const double t = step * i;
				clock.Set(t * 1000.0);
				const uint64_t seq = static_cast<uint64_t>(i) + 1;
				bool first = false;
				const int shot = ShotOfFrame(shots, i, step, first);
				if (i > 0 && first)
					est.NoteEvent(C::EstimatorEvent::Cut, seq);
				ChainFx::Feed(est, planes[shots[static_cast<size_t>(shot)].plane], seq, t);
				G::Record rec;
				if (est.Held().ReadLatest(0, rec))
					o << "R" << seq << ',' << Hex(ProjectPackedToW1V1(G::Pack(rec))) << '\n';
				o << "S" << est.StatusLine() << '\n';
			}
			const C::EstimatorCounters c = est.GetCounters();
			o << "C" << c.evaluations << ',' << c.delivered << ',' << c.dropped << ',' << c.discontinuities << ',' << c.windowClears << '\n';
			est.Stop();
		}

		inline void RunMonitorShots(std::ostringstream& o, const std::vector<ChainFx::Plane>& planes, const std::vector<Shot>& shots)
		{
			SourceResolutionMonitor::Monitor mon;
			const double black = 64.0 / 1023.0;
			const double step = kMonitorStep;
			const int frames = FramesOf(shots, step);
			for (int i = 0; i < frames; ++i)
			{
				bool first = false;
				const int shot = ShotOfFrame(shots, i, step, first);
				const ChainFx::Plane& p = planes[shots[static_cast<size_t>(shot)].plane];
				const double t = step * i;
				const uint64_t seq = static_cast<uint64_t>(i) + 1;
				const int tile = mon.TileFor(p.h);
				int base = 0;
				const std::vector<SourceResolution::TilePlace> places = SourceResolution::PlaceTiles(0, 0, p.w, p.h, tile, mon.DenseGrid(), &base);
				std::vector<float> values(places.size() * static_cast<size_t>(tile) * tile);
				std::vector<float> tx, ty;
				for (size_t k = 0; k < places.size(); ++k)
				{
					const SourceResolution::TilePlace& pl = places[k];
					for (int y = 0; y < tile; ++y)
					{
						const int sy = (std::min)(p.h - 1, pl.y0 + y);
						for (int x = 0; x < tile; ++x)
							values[(k * tile + y) * tile + x] = static_cast<float>(p.luma[static_cast<size_t>(sy) * p.w + (std::min)(p.w - 1, pl.x0 + x)]) / 1023.0f;
					}
					tx.push_back(pl.centreX);
					ty.push_back(pl.centreY);
				}
				mon.AnalyseTilesForTest(values, static_cast<int>(places.size()), t, p.w, p.h, tx, ty, base, tile, black, seq);
				const SourceResolutionMonitor::Snapshot s = mon.Read();
				std::string why;
				double nx = 1.0, ny = 1.0;
				mon.AutoFactors(p.w, p.h, 0.8, why, nx, ny, t, seq);
				o << "M" << seq << ',' << Num(s.declaredRatio) << ',' << Num(s.confidence) << ',' << Num(s.frameQuality) << ',' << Num(s.frameNoise) << ','
					<< Num(s.bitrateQuality) << ',' << s.cuts << ',' << Num(nx) << ',' << Num(ny) << ',' << why << '\n';
			}
		}

		// The default script: every plane once, in order. Estimator 6 s per plane, monitor 20 s per plane (as recorded at W1).
		const size_t kDefaultPlanes = 4;
		const double kDefaultEstimatorShotSeconds = 6.0;
		const double kDefaultMonitorShotSeconds = 20.0;
		inline std::string Trace()
		{
			std::vector<ChainFx::Plane> planes;
			Script(planes);
			std::ostringstream o;
			RunEstimatorShots(o, planes, EachPlaneFor(planes.size(), kDefaultEstimatorShotSeconds));
			RunMonitorShots(o, planes, EachPlaneFor(planes.size(), kDefaultMonitorShotSeconds));
			return o.str();
		}

		// B2: the latch script. Derivation of why it must latch (W1 code, default settings):
		//  - c1 = 14.9 nats (the default golden's status rows "of 14.9 nats"; ChainEvidence ComputeThresholds);
		//  - a shot's evidence is capped at shotCapFraction x c1 = 0.5 x 14.9 = 7.45 and counts once the shot lasted kMinShotDwellSec = 3 s;
		//  - the two axes agreeing on 960/1920 = 540/1080 add agreementBonus = 2.0. The default golden shows ONE 2x 10-bit shot reaching
		//    9.4 = 7.45 + 2.0 (its candidate 960 / 540 dips at T ~ -1.17 on every evaluation, so the cap is reached inside the shot);
		//  - so a SECOND 2x 10-bit shot gives 2 x 7.45 + 2.0 = 16.9 > c1 at its dwell: 6 + 8 + 3 = 17 s. The recent window
		//    (windowMargin 1.5 x c1 / 1.4 nats x 1 s interval = 16 s) still holds the first 2x shot (closed at 14 s) then.
		// Four 2x shots of different content (seeds), then a native shot and a 3/2 shot (what the reading does after the 2x scene).
		const double kLatchShotSeconds = 8.0;
		inline std::vector<Shot> LatchShots()
		{
			const double s = kLatchShotSeconds;
			return { { 0, 6.0 }, { 1, s }, { 2, s }, { 3, s }, { 4, s }, { 5, s }, { 6, s } };
		}

		inline void LatchScript(std::vector<ChainFx::Plane>& planes, std::vector<Shot>& shots)
		{
			planes.clear();
			planes.push_back(ChainFx::MakePlane(1920, 1080, 5, 1));            // 0 native 10-bit
			planes.push_back(Upscaled(960, 540, 1920, 1080, 7, 1));          // 1 2x, 10-bit
			planes.push_back(Upscaled(960, 540, 1920, 1080, 17, 1));         // 2 2x, 10-bit, other content
			planes.push_back(Upscaled(960, 540, 1920, 1080, 19, 1));         // 3 2x, 10-bit, other content
			planes.push_back(Upscaled(960, 540, 1920, 1080, 23, 1));         // 4 2x, 10-bit, other content
			planes.push_back(ChainFx::MakePlane(1920, 1080, 29, 1));           // 5 native 10-bit, other content
			planes.push_back(Upscaled(1280, 720, 1920, 1080, 13, 1));        // 6 3/2, 10-bit
			shots = LatchShots();
		}

		inline std::string LatchTrace()
		{
			std::vector<ChainFx::Plane> planes;
			std::vector<Shot> shots;
			LatchScript(planes, shots);
			std::ostringstream o;
			RunEstimatorShots(o, planes, shots);
			RunMonitorShots(o, planes, shots);
			return o.str();
		}

		inline std::string GoldenFile(const char* name)
		{
			std::string here = __FILE__;
			const size_t p = here.find_last_of("\\/");
			return here.substr(0, p) + "\\golden\\" + name;
		}

		inline std::string GoldenPath()
		{
			return GoldenFile("sid_w1_default_trace.txt");
		}

		inline std::string LatchGoldenPath()
		{
			return GoldenFile("sid_w1_latch_trace.txt");
		}

		// The value of an environment variable ("" when unset).
		inline std::string EnvValue(const char* name)
		{
			char* buf = nullptr;
			size_t len = 0;
			std::string v;
			if (_dupenv_s(&buf, &len, name) == 0 && buf != nullptr)
				v = buf;
			free(buf);
			return v;
		}

		// A golden file with CR removed (false when it cannot be read). git (core.autocrlf) may check it out with CRLF; recordings are LF.
		inline bool ReadGolden(const std::string& path, std::string& text)
		{
			std::ifstream in(path, std::ios::binary);
			if (!in.good())
				return false;
			std::ostringstream ss;
			ss << in.rdbuf();
			text = ss.str();
			text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
			return true;
		}

		// B1: record mode writes the trace and FAILS (a recording is not a comparison, so it can never count as a pass).
		inline void RecordAndFail(const std::string& file, const std::string& trace, const std::string& note)
		{
			std::ofstream out(file, std::ios::binary);
			out << trace;
			out.close();
			const std::string msg = "RECORD MODE (not a pass): " + std::string(out.good() ? "wrote " : "could NOT write ") + file + note;
			Logger::WriteMessage(msg.c_str());
			Assert::Fail(std::wstring(msg.begin(), msg.end()).c_str());
		}

		inline bool TracesEqual(const std::string& golden, const std::string& trace, size_t* firstDiffOut = nullptr)
		{
			size_t firstDiff = 0;
			while (firstDiff < golden.size() && firstDiff < trace.size() && golden[firstDiff] == trace[firstDiff])
				++firstDiff;
			if (firstDiffOut != nullptr)
				*firstDiffOut = firstDiff;
			return firstDiff == golden.size() && golden.size() == trace.size();
		}

		// Byte comparison with the first difference logged.
		inline void AssertSameTrace(const std::string& golden, const std::string& trace, const wchar_t* what)
		{
			size_t firstDiff = 0;
			if (!TracesEqual(golden, trace, &firstDiff))
			{
				const size_t from = firstDiff > 80 ? firstDiff - 80 : 0;
				Logger::WriteMessage(("first difference at byte " + std::to_string(firstDiff) + "\nW1 : " + golden.substr(from, 240) +
					"\nTIP: " + trace.substr(from, 240)).c_str());
			}
			Assert::AreEqual(golden.size(), trace.size(), L"trace length equals the W1 recording");
			Assert::IsTrue(golden == trace, what);
		}

		// B2 structural reading of a recorded trace: the estimator's status rows ("S...") that read confident, and those that name the
		// scripted 2x geometry (ChainStatus: both axes confident name the V rung "540 -> 1080"; one confident axis "H 960 -> 1920" /
		// "V 540 -> 1080").
		struct LatchShape
		{
			int statusRows = 0;
			int confidentRows = 0;
			int confident2xRows = 0;
		};

		inline LatchShape ReadLatchShape(const std::string& trace)
		{
			LatchShape s;
			std::istringstream in(trace);
			std::string line;
			while (std::getline(in, line))
			{
				if (line.empty() || line[0] != 'S')
					continue;
				++s.statusRows;
				if (line.find(", confident") == std::string::npos)
					continue;
				++s.confidentRows;
				if (line.find("540 -> 1080") != std::string::npos || line.find("960 -> 1920") != std::string::npos)
					++s.confident2xRows;
			}
			return s;
		}

		// The bar: at least one whole 2x shot of confident 2x rows (8 s / 0.25 s = 32). Expected ~84 (17 s .. 38 s); the bar still
		// holds when the latch comes one 2x shot later (at the third shot's dwell, 25 s: 13 s x 4 = 52 rows).
		inline int MinConfident2xRows()
		{
			return static_cast<int>(std::lround(kLatchShotSeconds / kEstimatorStep));
		}
	}

	TEST_CLASS(SidW1GoldenTests)
	{
	public:
		TEST_METHOD(DefaultOffTraceEqualsTheW1BaseRecording)
		{
			const std::string trace = SidW1Golden::Trace();
			const std::string rec = SidW1Golden::EnvValue("VP_SID_W1_GOLDEN_RECORD");
			if (!rec.empty())
			{
				SidW1Golden::RecordAndFail(rec, trace, "");
				return;
			}
			std::string golden;
			Assert::IsTrue(SidW1Golden::ReadGolden(SidW1Golden::GoldenPath(), golden), L"golden file present (recorded from a bfd055d1f build)");
			Assert::IsTrue(golden.size() > 1000, L"golden file is a real recording");
			SidW1Golden::AssertSameTrace(golden, trace, L"default-OFF trace is byte-identical to the W1 (bfd055d1f) recording");
		}

		// B2: the latched / confident path against the W1 recording. Missing golden = FAIL (it is recorded by the train from a bfd055d1f
		// build; see the commit that added this test for the procedure), never a skip.
		TEST_METHOD(LatchTraceEqualsTheW1BaseRecording)
		{
			const std::string trace = SidW1Golden::LatchTrace();
			const std::string rec = SidW1Golden::EnvValue("VP_SID_W1_LATCH_GOLDEN_RECORD");
			if (!rec.empty())
			{
				const SidW1Golden::LatchShape s = SidW1Golden::ReadLatchShape(trace);
				SidW1Golden::RecordAndFail(rec, trace, "; status rows " + std::to_string(s.statusRows) + ", confident " +
					std::to_string(s.confidentRows) + ", confident 2x " + std::to_string(s.confident2xRows) + " (bar " +
					std::to_string(SidW1Golden::MinConfident2xRows()) + ")");
				return;
			}
			std::string golden;
			Assert::IsTrue(SidW1Golden::ReadGolden(SidW1Golden::LatchGoldenPath(), golden),
				L"golden\\sid_w1_latch_trace.txt present (record it from a bfd055d1f build: VP_SID_W1_LATCH_GOLDEN_RECORD)");
			const SidW1Golden::LatchShape s = SidW1Golden::ReadLatchShape(golden);
			Logger::WriteMessage(("latch golden: status rows " + std::to_string(s.statusRows) + ", confident " + std::to_string(s.confidentRows) +
				", confident 2x " + std::to_string(s.confident2xRows)).c_str());
			Assert::AreEqual(SidW1Golden::FramesOf(SidW1Golden::LatchShots(), SidW1Golden::kEstimatorStep), s.statusRows,
				L"latch golden holds one status row per estimator frame of the latch script");
			Assert::IsTrue(s.confident2xRows >= SidW1Golden::MinConfident2xRows(),
				L"latch golden reaches the confident 2x reading for at least one whole 2x shot (a non-latching recording fails)");
			SidW1Golden::AssertSameTrace(golden, trace, L"latch trace is byte-identical to the W1 (bfd055d1f) recording");
		}

		// B2 control: the structural check on a REAL recording that never latches (the default golden: every status row acquiring /
		// unsure) finds no confident row, so a latch recording of that shape would fail the bar above.
		TEST_METHOD(LatchShapeFindsNoConfidentRowInTheAcquisitionOnlyDefaultRecording)
		{
			std::string golden;
			Assert::IsTrue(SidW1Golden::ReadGolden(SidW1Golden::GoldenPath(), golden), L"default golden present");
			const SidW1Golden::LatchShape s = SidW1Golden::ReadLatchShape(golden);
			const int rows = SidW1Golden::FramesOf(SidW1Golden::EachPlaneFor(SidW1Golden::kDefaultPlanes, SidW1Golden::kDefaultEstimatorShotSeconds),
				SidW1Golden::kEstimatorStep);
			Assert::AreEqual(rows, s.statusRows, L"the default golden holds one status row per estimator frame (4 planes x 6 s at 0.25 s)");
			Assert::AreEqual(0, s.confidentRows, L"the default (acquisition-only) recording has no confident row");
			Assert::IsTrue(s.confident2xRows < SidW1Golden::MinConfident2xRows(), L"so it would fail the latch golden's bar");
		}

		// AUD02-T01 negative control: a 1-row perturbation (or truncation) of the W1 golden trace must be
		// deterministically detected and rejected by the byte-level comparator backing AssertSameTrace.
		BEGIN_TEST_METHOD_ATTRIBUTE(MutatedTraceNegativeControlIsRejectedByTraceComparison)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MutatedTraceNegativeControlIsRejectedByTraceComparison)
		{
			std::string golden;
			Assert::IsTrue(SidW1Golden::ReadGolden(SidW1Golden::GoldenPath(), golden), L"default golden present");
			Assert::IsTrue(SidW1Golden::TracesEqual(golden, golden), L"identical golden trace matches itself");

			const size_t r1Pos = golden.find("R1,");
			Assert::IsTrue(r1Pos != std::string::npos && r1Pos + 20 < golden.size(), L"golden contains R1 packed record row");
			const size_t mutatePos = r1Pos + 19; // inside the projected W1 v1 geometry payload
			std::string mutated = golden;
			mutated[mutatePos] = (mutated[mutatePos] == '0') ? '1' : '0';

			size_t firstDiff = 0;
			Assert::IsFalse(SidW1Golden::TracesEqual(golden, mutated, &firstDiff),
				L"1-row mutated trace must be rejected by TracesEqual / AssertSameTrace");
			Assert::AreEqual(mutatePos, firstDiff, L"firstDiff must pinpoint the exact mutated byte offset");

			std::string truncated = golden.substr(0, golden.size() - 1);
			size_t truncDiff = 0;
			Assert::IsFalse(SidW1Golden::TracesEqual(golden, truncated, &truncDiff),
				L"truncated trace must be rejected by TracesEqual / AssertSameTrace");
			Assert::AreEqual(truncated.size(), truncDiff);
		}
	};
}
