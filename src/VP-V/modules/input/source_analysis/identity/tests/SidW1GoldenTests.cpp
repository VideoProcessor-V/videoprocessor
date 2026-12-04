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
#include "pch.h"
#include "CppUnitTest.h"

#include "ChainEstimatorFixtures.h"

#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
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

		inline void RunEstimator(std::ostringstream& o, const std::vector<ChainFx::Plane>& planes)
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
			const int perShot = 24;   // 6 s per plane at 0.25 s
			for (int i = 0; i < perShot * static_cast<int>(planes.size()); ++i)
			{
				const double t = 0.25 * i;
				clock.Set(t * 1000.0);
				const uint64_t seq = static_cast<uint64_t>(i) + 1;
				if (i > 0 && i % perShot == 0)
					est.NoteEvent(C::EstimatorEvent::Cut, seq);
				ChainFx::Feed(est, planes[static_cast<size_t>(i / perShot)], seq, t);
				G::Record rec;
				if (est.Held().ReadLatest(0, rec))
					o << "R" << seq << ',' << Hex(G::Pack(rec)) << '\n';
				o << "S" << est.StatusLine() << '\n';
			}
			const C::EstimatorCounters c = est.GetCounters();
			o << "C" << c.evaluations << ',' << c.delivered << ',' << c.dropped << ',' << c.discontinuities << ',' << c.windowClears << '\n';
			est.Stop();
		}

		inline void RunMonitor(std::ostringstream& o, const std::vector<ChainFx::Plane>& planes)
		{
			SourceResolutionMonitor::Monitor mon;
			const double black = 64.0 / 1023.0;
			const int perShot = 40;   // 20 s per plane at 0.5 s
			for (int i = 0; i < perShot * static_cast<int>(planes.size()); ++i)
			{
				const ChainFx::Plane& p = planes[static_cast<size_t>(i / perShot)];
				const double t = 0.5 * i;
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

		inline std::string Trace()
		{
			std::vector<ChainFx::Plane> planes;
			Script(planes);
			std::ostringstream o;
			RunEstimator(o, planes);
			RunMonitor(o, planes);
			return o.str();
		}

		inline std::string GoldenPath()
		{
			std::string here = __FILE__;
			const size_t p = here.find_last_of("\\/");
			return here.substr(0, p) + "\\golden\\sid_w1_default_trace.txt";
		}
	}

	TEST_CLASS(SidW1GoldenTests)
	{
	public:
		TEST_METHOD(DefaultOffTraceEqualsTheW1BaseRecording)
		{
			const std::string trace = SidW1Golden::Trace();
			char* recBuf = nullptr;
			size_t recLen = 0;
			std::string rec;
			if (_dupenv_s(&recBuf, &recLen, "VP_SID_W1_GOLDEN_RECORD") == 0 && recBuf != nullptr)
				rec = recBuf;
			free(recBuf);
			if (!rec.empty())
			{
				std::ofstream out(rec, std::ios::binary);
				out << trace;
				Assert::IsTrue(out.good(), L"golden recording written");
				return;
			}
			std::ifstream in(SidW1Golden::GoldenPath(), std::ios::binary);
			Assert::IsTrue(in.good(), L"golden file present (recorded from a bfd055d1f build)");
			std::ostringstream ss;
			ss << in.rdbuf();
			std::string golden = ss.str();
			// git (core.autocrlf) may check the text file out with CRLF line ends; the recording itself is LF only.
			golden.erase(std::remove(golden.begin(), golden.end(), '\r'), golden.end());
			Assert::IsTrue(golden.size() > 1000, L"golden file is a real recording");
			size_t firstDiff = 0;
			while (firstDiff < golden.size() && firstDiff < trace.size() && golden[firstDiff] == trace[firstDiff])
				++firstDiff;
			if (firstDiff != golden.size() || golden.size() != trace.size())
			{
				const size_t from = firstDiff > 80 ? firstDiff - 80 : 0;
				Logger::WriteMessage(("first difference at byte " + std::to_string(firstDiff) + "\nW1 : " + golden.substr(from, 240) +
					"\nTIP: " + trace.substr(from, 240)).c_str());
			}
			Assert::AreEqual(golden.size(), trace.size(), L"trace length equals the W1 recording");
			Assert::IsTrue(golden == trace, L"default-OFF trace is byte-identical to the W1 (bfd055d1f) recording");
		}
	};
}
