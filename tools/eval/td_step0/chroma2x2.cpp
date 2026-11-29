// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD v2 Step 0: the chroma 2x2 (owner 2026-11-28) - is TD's chroma recovery additive with the slot-95 chroma upscale, or
// synergistic? Order as designed: TD on the coded 4:2:0 grid first, then the upscale to 4:4:4.
//
// Reads the Step-0 harness's c2x2 dumps (<out>\c2x2\<arm>\<t>.bin: the arm's output luma and chroma, float32 codes; kind 0 =
// coded-grid chroma, kind 1 = delivered 4:4:4 chroma of a set-top-box-upsampled arm), the genuine 4:4:4 truth and the 4:2:0
// master (ffmpeg pipes), and writes per-cell statistics only (no pixels):
//   <out>\c2x2\<arm>.<ups>.c2x2.f32   per window frame, per 16 x 16 luma cell: 8 floats (layout below)
//   <out>\c2x2\truth.c2x2.f32         per window frame, per cell: 4 floats (layout below)
// Upscalers (the r2/fix-scaler CPU model, ChromaCfl.h = the specification of scaling.chroma_upscale; rule 24):
//   plain  ChromaUpscale::PlainUpsample - Catmull-Rom with the siting shifts: the Original-kernel stand-in (libplacebo's
//          default chroma upscaler is Catmull-Rom; the CfL module's own base)
//   cfl    ChromaUpscale::Upsample - chroma-from-luma, guided by the arm's own output luma (the slot order: TD luma at 90,
//          then 95 reads the repaired luma)
//   cflr   ChromaUpscale::Upsample guided by the RECEIVED luma (the Off arm's luma): separates the luma-guide channel
//   deliv  (kind 1 only) the delivered 4:4:4 planes as they are: what libplacebo shows without a re-base
// Kind-1 arms are reduced to the coded grid by the 2 x 2 mean before plain / cfl (stand-in for the SID-F re-base).
// Pseudo-arm M: the master's own 4:2:0 chroma with the master luma (a perfect coded grid: TD's ceiling at the grid).
//
// Build against an r2/fix-scaler export (its src first on the include path): build_chroma2x2.cmd <export root> <out dir>.
// Usage: chroma2x2.exe <cfg>   (key=value lines: ffmpeg, truth, master, master_av1, width, height, window_start, window_len,
//        out, arms (dump names), cflr_arms, recv_arm (default Off+c2x2), shift_x, shift_y, threads, follow (1 = wait for a
//        harness that is still writing the dumps))
#include <VP-V/modules/scaling/chroma_upscale/ChromaCfl.h>

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace
{
	using Plane = ChromaUpscale::Plane;
	constexpr int kCellPx = 16;

	struct Kv
	{
		std::map<std::string, std::string> m;
		std::string S(const std::string& k, const std::string& d = "") const { auto it = m.find(k); return it == m.end() ? d : it->second; }
		double D(const std::string& k, double d) const { auto it = m.find(k); return it == m.end() ? d : std::atof(it->second.c_str()); }
		int I(const std::string& k, int d) const { auto it = m.find(k); return it == m.end() ? d : std::atoi(it->second.c_str()); }
	};

	std::vector<std::string> SplitList(const std::string& s)
	{
		std::vector<std::string> out;
		std::stringstream ss(s);
		std::string t;
		while (std::getline(ss, t, ',')) if (!t.empty()) out.push_back(t);
		return out;
	}

	// ffmpeg rawvideo pipe, 10-bit planar (yuv444p10le or yuv420p10le)
	struct Pipe
	{
		std::FILE* f = nullptr;
		int w = 0, h = 0, cw = 0, ch = 0;
		bool Open(const std::string& ffmpeg, const std::string& path, bool av1, int W, int H, bool yuv444)
		{
			w = W; h = H; cw = yuv444 ? W : W / 2; ch = yuv444 ? H : H / 2;
			const std::string dec = av1 ? " -c:v libaom-av1" : "";
			const std::string cmd = "\"\"" + ffmpeg + "\" -hide_banner -loglevel error -nostdin -threads 1" + dec + " -i \"" + path +
				"\" -map 0:v:0 -fps_mode passthrough -pix_fmt " + (yuv444 ? "yuv444p10le" : "yuv420p10le") + " -f rawvideo -\"";
			f = _popen(cmd.c_str(), "rb");
			return f != nullptr;
		}
		bool Read(Plane& y, Plane& u, Plane& v)
		{
			std::vector<uint16_t> buf(static_cast<size_t>(w) * h);
			if (std::fread(buf.data(), 2, buf.size(), f) != buf.size()) return false;
			y = Plane(w, h);
			for (size_t i = 0; i < buf.size(); ++i) y.v[i] = buf[i];
			std::vector<uint16_t> cb(static_cast<size_t>(cw) * ch);
			for (Plane* p : { &u, &v })
			{
				if (std::fread(cb.data(), 2, cb.size(), f) != cb.size()) return false;
				*p = Plane(cw, ch);
				for (size_t i = 0; i < cb.size(); ++i) p->v[i] = cb[i];
			}
			return true;
		}
		void Close() { if (f) { _pclose(f); f = nullptr; } }
	};

	bool ReadDump(const std::string& path, int& kind, Plane& y, Plane& cb, Plane& cr)
	{
		std::FILE* f = std::fopen(path.c_str(), "rb");
		if (f == nullptr) return false;
		int32_t hdr[5] = {};
		bool ok = std::fread(hdr, sizeof(int32_t), 5, f) == 5;
		kind = hdr[4];
		std::vector<float> buf;
		auto rd = [&](Plane& p, int w, int h)
		{
			if (!ok) return;
			buf.resize(static_cast<size_t>(w) * h);
			ok = std::fread(buf.data(), sizeof(float), buf.size(), f) == buf.size();
			p = Plane(w, h);
			for (size_t i = 0; i < buf.size(); ++i) p.v[i] = buf[i];
		};
		rd(y, hdr[0], hdr[1]);
		rd(cb, hdr[2], hdr[3]);
		rd(cr, hdr[2], hdr[3]);
		std::fclose(f);
		return ok;
	}

	// 2 x 2 mean: delivered 4:4:4 -> coded 4:2:0 (stand-in for the re-base)
	Plane Reduce2x2(const Plane& p)
	{
		Plane o(p.w / 2, p.h / 2);
		for (int y = 0; y < o.h; ++y)
			for (int x = 0; x < o.w; ++x)
				o.at(x, y) = 0.25 * (p.at(2 * x, 2 * y) + p.at(2 * x + 1, 2 * y) + p.at(2 * x, 2 * y + 1) + p.at(2 * x + 1, 2 * y + 1));
		return o;
	}

	// p - mean3x3(p), clamped taps
	Plane HighPass(const Plane& p)
	{
		Plane o(p.w, p.h);
		for (int y = 0; y < p.h; ++y)
			for (int x = 0; x < p.w; ++x)
			{
				double s = 0.0;
				for (int j = -1; j <= 1; ++j)
					for (int i = -1; i <= 1; ++i)
						s += p.at((std::min)(p.w - 1, (std::max)(0, x + i)), (std::min)(p.h - 1, (std::max)(0, y + j)));
				o.at(x, y) = p.at(x, y) - s / 9.0;
			}
		return o;
	}

	// per-cell record of an upscaled pair vs the 4:4:4 truth:
	//  [0] SSE Cb  [1] SSE Cr  [2] mean signed error Cb  [3] mean signed error Cr  [4] HF energy of the output (Cb + Cr)
	//  [5] HF energy of the error (Cb + Cr)  [6] samples outside the 10-bit video range [64, 960] (Cb + Cr)  [7] SSE of the
	//  error's low part (error - HF(error)), Cb + Cr
	void CellStats(const Plane& ocb, const Plane& ocr, const Plane& tcb, const Plane& tcr, int cw, int ch, std::vector<float>& rec)
	{
		const int W = tcb.w, H = tcb.h;
		rec.assign(static_cast<size_t>(cw) * ch * 8, 0.0f);
		std::vector<double> acc(static_cast<size_t>(cw) * ch * 8, 0.0);
		std::vector<double> npx(static_cast<size_t>(cw) * ch, 0.0);
		Plane eb(W, H), er(W, H);
		for (size_t i = 0; i < eb.v.size(); ++i) { eb.v[i] = ocb.v[i] - tcb.v[i]; er.v[i] = ocr.v[i] - tcr.v[i]; }
		const Plane hb = HighPass(ocb), hr = HighPass(ocr), heb = HighPass(eb), her = HighPass(er);
		for (int y = 0; y < H; ++y)
			for (int x = 0; x < W; ++x)
			{
				const size_t c = static_cast<size_t>(y / kCellPx) * cw + x / kCellPx;
				const size_t i = static_cast<size_t>(y) * W + x;
				double* a = &acc[c * 8];
				a[0] += eb.v[i] * eb.v[i];
				a[1] += er.v[i] * er.v[i];
				a[2] += eb.v[i];
				a[3] += er.v[i];
				a[4] += hb.v[i] * hb.v[i] + hr.v[i] * hr.v[i];
				a[5] += heb.v[i] * heb.v[i] + her.v[i] * her.v[i];
				a[6] += ((ocb.v[i] < 64.0 || ocb.v[i] > 960.0) ? 1.0 : 0.0) + ((ocr.v[i] < 64.0 || ocr.v[i] > 960.0) ? 1.0 : 0.0);
				const double lb = eb.v[i] - heb.v[i], lr = er.v[i] - her.v[i];
				a[7] += lb * lb + lr * lr;
				npx[c] += 1.0;
			}
		for (size_t c = 0; c < npx.size(); ++c)
		{
			const double n = (std::max)(1.0, npx[c]);
			for (int k = 0; k < 8; ++k) rec[c * 8 + k] = static_cast<float>((k == 2 || k == 3) ? acc[c * 8 + k] / n : acc[c * 8 + k]);
		}
	}

	// truth record per cell: [0] HF energy (Cb + Cr) [1] samples outside [64, 960] [2] chroma variance (Cb + Cr, per pixel) [3] 0
	void TruthStats(const Plane& tcb, const Plane& tcr, int cw, int ch, std::vector<float>& rec)
	{
		const int W = tcb.w, H = tcb.h;
		const Plane hb = HighPass(tcb), hr = HighPass(tcr);
		std::vector<double> s(static_cast<size_t>(cw) * ch * 6, 0.0);
		for (int y = 0; y < H; ++y)
			for (int x = 0; x < W; ++x)
			{
				const size_t c = static_cast<size_t>(y / kCellPx) * cw + x / kCellPx;
				const size_t i = static_cast<size_t>(y) * W + x;
				double* a = &s[c * 6];
				a[0] += hb.v[i] * hb.v[i] + hr.v[i] * hr.v[i];
				a[1] += ((tcb.v[i] < 64.0 || tcb.v[i] > 960.0) ? 1.0 : 0.0) + ((tcr.v[i] < 64.0 || tcr.v[i] > 960.0) ? 1.0 : 0.0);
				a[2] += tcb.v[i] + tcr.v[i];
				a[3] += tcb.v[i] * tcb.v[i] + tcr.v[i] * tcr.v[i];
				a[4] += 1.0;
			}
		rec.assign(static_cast<size_t>(cw) * ch * 4, 0.0f);
		for (size_t c = 0; c < static_cast<size_t>(cw) * ch; ++c)
		{
			const double* a = &s[c * 6];
			const double n = (std::max)(1.0, a[4]);
			const double m = a[2] / (2.0 * n);
			rec[c * 4 + 0] = static_cast<float>(a[0]);
			rec[c * 4 + 1] = static_cast<float>(a[1]);
			rec[c * 4 + 2] = static_cast<float>((std::max)(0.0, a[3] / (2.0 * n) - m * m));
		}
	}
}

int main(int argc, char** argv)
{
	if (argc < 2) { std::fprintf(stderr, "usage: chroma2x2.exe <cfg>\n"); return 2; }
	Kv kv;
	{
		std::ifstream f(argv[1]);
		std::string line;
		while (std::getline(f, line))
		{
			const size_t eq = line.find('=');
			if (eq == std::string::npos) continue;
			std::string v = line.substr(eq + 1);
			while (!v.empty() && (v.back() == '\r' || v.back() == '\n')) v.pop_back();
			kv.m[line.substr(0, eq)] = v;
		}
	}
	const std::string ffmpeg = kv.S("ffmpeg", "D:\\tools\\ffmpeg\\bin\\ffmpeg.exe"), out = kv.S("out");
	const int W = kv.I("width", 1920), H = kv.I("height", 1080), ws = kv.I("window_start", 120), wl = kv.I("window_len", 120);
	const double sx = kv.D("shift_x", 0.0), sy = kv.D("shift_y", 0.0);
	const std::vector<std::string> arms = SplitList(kv.S("arms")), cflrArms = SplitList(kv.S("cflr_arms"));
	const std::string recvArm = kv.S("recv_arm", "Off+c2x2");   // the dump whose luma is the RECEIVED luma (cflr guide)
	const int cw = (W + kCellPx - 1) / kCellPx, ch = (H + kCellPx - 1) / kCellPx;
	const std::string dumps = out + "\\c2x2";
	std::FILE* logf = std::fopen((dumps + "\\chroma2x2.log").c_str(), "a");
	auto LOG = [&](const char* fmt, auto... a)
	{
		char b[1024]; std::snprintf(b, sizeof(b), fmt, a...);
		std::printf("%s\n", b); std::fflush(stdout);
		if (logf) { std::fprintf(logf, "%s\n", b); std::fflush(logf); }
	};
	LOG("chroma2x2: %dx%d window %d-%d, siting shifts (%.2f, %.2f), arms %s, cflr %s", W, H, ws, ws + wl - 1, sx, sy,
	    kv.S("arms").c_str(), kv.S("cflr_arms").c_str());

	Pipe truth, master;
	if (!truth.Open(ffmpeg, kv.S("truth"), false, W, H, true) || !master.Open(ffmpeg, kv.S("master"), kv.I("master_av1", 0) != 0, W, H, false))
	{
		LOG("cannot open the truth / master pipes");
		return 3;
	}
	// output files: one per (arm, upscaler)
	std::map<std::string, std::FILE*> files;
	std::mutex fileMu;
	auto fileFor = [&](const std::string& key) -> std::FILE*
	{
		std::lock_guard<std::mutex> lk(fileMu);
		auto it = files.find(key);
		if (it != files.end()) return it->second;
		std::FILE* f = std::fopen((dumps + "\\" + key + ".c2x2.f32").c_str(), "wb");
		files[key] = f;
		return f;
	};
	std::FILE* truthOut = std::fopen((dumps + "\\truth.c2x2.f32").c_str(), "wb");
	std::map<std::string, std::string> statusSeen;
	const int nThreads = (std::max)(1, kv.I("threads", 4));
	const auto t0 = GetTickCount64();
	int done = 0;
	for (int t = 0; t < ws + wl; ++t)
	{
		Plane ty, tcb, tcr, my, mcb, mcr;
		if (!truth.Read(ty, tcb, tcr) || !master.Read(my, mcb, mcr)) { LOG("pipe ended at frame %d", t); break; }
		if (t < ws) continue;
		{
			std::vector<float> tr;
			TruthStats(tcb, tcr, cw, ch, tr);
			std::fwrite(tr.data(), sizeof(float), tr.size(), truthOut);
		}
		// follow a harness that is still writing: frame t's dumps are complete once every arm has t + 1, or the run ended
		if (kv.I("follow", 0) != 0)
		{
			auto exists = [](const std::string& f) { return GetFileAttributesA(f.c_str()) != INVALID_FILE_ATTRIBUTES; };
			const auto w0 = GetTickCount64();
			for (;;)
			{
				if (exists(out + "\\run.txt")) break;
				bool all = true;
				for (const std::string& a : arms) all = all && exists(dumps + "\\" + a + "\\" + std::to_string(t + 1) + ".bin");
				if (all) break;
				if (GetTickCount64() - w0 > 4ull * 3600ull * 1000ull) { LOG("frame %d: gave up waiting for the harness", t); break; }
				Sleep(5000);
			}
		}
		// jobs: (name, kind, Y, Cb, Cr, guide for cflr)
		struct Job { std::string name; int kind = 0; Plane y, cb, cr; bool cflr = false; };
		std::vector<Job> jobs;
		jobs.push_back(Job{ "M", 0, my, mcb, mcr, false });
		Plane recvY;
		for (const std::string& a : arms)
		{
			Job j; j.name = a;
			if (!ReadDump(dumps + "\\" + a + "\\" + std::to_string(t) + ".bin", j.kind, j.y, j.cb, j.cr)) { LOG("frame %d: no dump for %s", t, a.c_str()); continue; }
			if (a == recvArm) recvY = j.y;
			j.cflr = std::find(cflrArms.begin(), cflrArms.end(), a) != cflrArms.end();
			jobs.push_back(std::move(j));
		}
		std::atomic<size_t> next{ 0 };
		auto worker = [&]()
		{
			for (size_t k; (k = next.fetch_add(1)) < jobs.size();)
			{
				const Job& j = jobs[k];
				std::vector<float> rec;
				Plane cb = j.cb, cr = j.cr;
				if (j.kind == 1)
				{
					CellStats(j.cb, j.cr, tcb, tcr, cw, ch, rec);
					std::FILE* f = fileFor(j.name + ".deliv");
					{ std::lock_guard<std::mutex> lk(fileMu); std::fwrite(rec.data(), sizeof(float), rec.size(), f); }
					cb = Reduce2x2(j.cb); cr = Reduce2x2(j.cr);
				}
				const Plane pb = ChromaUpscale::PlainUpsample(cb, W, H, sx, sy), pr = ChromaUpscale::PlainUpsample(cr, W, H, sx, sy);
				CellStats(pb, pr, tcb, tcr, cw, ch, rec);
				{ std::FILE* f = fileFor(j.name + ".plain"); std::lock_guard<std::mutex> lk(fileMu); std::fwrite(rec.data(), sizeof(float), rec.size(), f); }
				const ChromaUpscale::Result r = ChromaUpscale::Upsample(j.y, cb, cr, sx, sy, ChromaUpscale::ActiveRect(), 10, H);
				{
					std::lock_guard<std::mutex> lk(fileMu);
					if (statusSeen[j.name] != r.status) { statusSeen[j.name] = r.status; LOG("frame %d %s cfl status: %s", t, j.name.c_str(), r.status.c_str()); }
				}
				CellStats(r.cb, r.cr, tcb, tcr, cw, ch, rec);
				{ std::FILE* f = fileFor(j.name + ".cfl"); std::lock_guard<std::mutex> lk(fileMu); std::fwrite(rec.data(), sizeof(float), rec.size(), f); }
				if (j.cflr && !recvY.v.empty())
				{
					const ChromaUpscale::Result rr = ChromaUpscale::Upsample(recvY, cb, cr, sx, sy, ChromaUpscale::ActiveRect(), 10, H);
					CellStats(rr.cb, rr.cr, tcb, tcr, cw, ch, rec);
					std::FILE* f = fileFor(j.name + ".cflr");
					std::lock_guard<std::mutex> lk(fileMu);
					std::fwrite(rec.data(), sizeof(float), rec.size(), f);
				}
			}
		};
		std::vector<std::thread> th;
		for (int i = 0; i < nThreads; ++i) th.emplace_back(worker);
		for (auto& x : th) x.join();
		++done;
		if ((done % 10) == 0 || t == ws + wl - 1) LOG("frame %d done (%d of %d, %.0f s)", t, done, wl, (GetTickCount64() - t0) / 1000.0);
	}
	truth.Close();
	master.Close();
	for (auto& f : files) if (f.second) std::fclose(f.second);
	if (truthOut) std::fclose(truthOut);
	LOG("chroma2x2 done: %d window frames, %zu stats files, cells %dx%d", done, files.size(), cw, ch);
	if (logf) std::fclose(logf);
	return 0;
}
