// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Bench dump for tools/eval/motion_bench/longpair_bench.py (rows: hint benefit, long-pair accuracy on I-to-I spans).
// Real GPU, run by the lead only: VP_LONGPAIR_BENCH_DIR=<root>\<scene>\longpair and VP_TEST_GPU=hardware.
// Reads half/f_%06d.y8 (640x360 8-bit), pairs.csv (span,from,to) and hint/h_<from>_<to>.bin (int16 S10.5, 4x4 grid, forward);
// writes out/<mode>/l_<from>_<to>.bin (int16 fwd, int16 bwd, u8 fwd cost, u8 bwd cost; little endian, no header) and
// out/<mode>/path.txt for mode nohint (no hint buffer) and hint (hints on). Without the env variable the test only reports.
// N-10: accuracy is scored against hint_gt_<from>_<to>.npy, the bench's TRUTH field (longpair_bench.py prep): the synthetic
// per-pair ground-truth flows of synth_gt.py composed over the span (compose_spans), averaged per 8x8 source px cell (= one
// 4x4 half-luma cell), in half-luma px, NaN where any step was occluded or left the frame. The hint is that truth plus an
// independent random-walk drift (drift_field), so the reference is independent of the seed; the old form scored against
// the hint itself, which a hinted run is trivially close to.
// CFA-4 (owner 2026-12-05, OD:1176): the long pair runs on the look-ahead producer's ONE NVOF session (no second, hinted session).
// The dump starts a producer on the render adapter, opens its session at the bench size (two frames of 2w x 2h whose half luma is
// the first pair's frame) and binds the service to it; the pairs are submitted and taken asynchronously (the producer's worker).
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/longpair/LongPairService.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#include <windows.h>
#include <atlbase.h>
#include <d3d11.h>
#include <dxgi.h>
#include <chrono>
#include <memory>
#include <thread>

#pragma comment(lib, "dxgi.lib")

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		bool ReadAll(const std::string& path, std::vector<uint8_t>& out)
		{
			std::ifstream f(path, std::ios::binary);
			if (!f)
				return false;
			out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
			return true;
		}

		void MakeDir(const std::string& path) { CreateDirectoryA(path.c_str(), nullptr); }

		// The render adapter for the producer: the first NVIDIA hardware adapter, else the first hardware one.
		CComPtr<IDXGIAdapter> HardwareAdapter()
		{
			CComPtr<IDXGIFactory1> factory;
			CComPtr<IDXGIAdapter> first, nvidia;
			if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
				return first;
			CComPtr<IDXGIAdapter1> a;
			for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i, a.Release())
			{
				DXGI_ADAPTER_DESC1 d{};
				a->GetDesc1(&d);
				if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
					continue;
				CComPtr<IDXGIAdapter> base;
				a->QueryInterface(IID_PPV_ARGS(&base));
				if (!first)
					first = base;
				if (d.VendorId == 0x10DE && !nvidia)
					nvidia = base;
			}
			return nvidia ? nvidia : first;
		}

		// Minimal .npy reader for the bench truth: little-endian float32 ('<f4'), C order, any rank. False + why on anything else.
		bool ReadNpyF32(const std::string& path, std::vector<float>& data, std::vector<size_t>& shape, std::string& why)
		{
			std::vector<uint8_t> raw;
			if (!ReadAll(path, raw))
			{
				why = "missing";
				return false;
			}
			if (raw.size() < 10 || std::memcmp(raw.data(), "\x93NUMPY", 6) != 0)
			{
				why = "not an .npy file";
				return false;
			}
			const int major = raw[6];
			size_t headerLen = 0, headerAt = 0;
			if (major == 1)
			{
				headerLen = raw[8] | (static_cast<size_t>(raw[9]) << 8);
				headerAt = 10;
			}
			else if ((major == 2 || major == 3) && raw.size() >= 12)
			{
				headerLen = raw[8] | (static_cast<size_t>(raw[9]) << 8) | (static_cast<size_t>(raw[10]) << 16) |
					(static_cast<size_t>(raw[11]) << 24);
				headerAt = 12;
			}
			else
			{
				why = "unknown .npy version";
				return false;
			}
			if (raw.size() < headerAt + headerLen)
			{
				why = "truncated header";
				return false;
			}
			const std::string header(reinterpret_cast<const char*>(raw.data()) + headerAt, headerLen);
			if (header.find("'descr': '<f4'") == std::string::npos || header.find("'fortran_order': False") == std::string::npos)
			{
				why = "expected '<f4' C-order: " + header;
				return false;
			}
			const size_t open = header.find("'shape': (");
			const size_t close = open == std::string::npos ? open : header.find(')', open);
			if (close == std::string::npos)
			{
				why = "no shape: " + header;
				return false;
			}
			shape.clear();
			std::stringstream dims(header.substr(open + 10, close - open - 10));
			std::string item;
			size_t count = 1;
			while (std::getline(dims, item, ','))
			{
				if (item.find_first_not_of(' ') == std::string::npos)
					continue;
				shape.push_back(static_cast<size_t>(std::stoull(item)));
				count *= shape.back();
			}
			const size_t dataAt = headerAt + headerLen;
			if (shape.empty() || raw.size() - dataAt != count * sizeof(float))
			{
				why = "data size does not match the shape";
				return false;
			}
			data.resize(count);
			std::memcpy(data.data(), raw.data() + dataAt, count * sizeof(float));
			return true;
		}

		void WriteBin(const std::string& path, const VpLongPair::Field& f)
		{
			std::ofstream o(path, std::ios::binary);
			o.write(reinterpret_cast<const char*>(f.forward.data()), static_cast<std::streamsize>(f.forward.size() * 2));
			o.write(reinterpret_cast<const char*>(f.backward.data()), static_cast<std::streamsize>(f.backward.size() * 2));
			o.write(reinterpret_cast<const char*>(f.forwardCost.data()), static_cast<std::streamsize>(f.forwardCost.size()));
			o.write(reinterpret_cast<const char*>(f.backwardCost.data()), static_cast<std::streamsize>(f.backwardCost.size()));
		}
	}

	TEST_CLASS(LongPairBenchDumpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(LongPairBenchDump)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LongPairBenchDump)
		{
			char* env = nullptr;
			size_t envLen = 0;
			_dupenv_s(&env, &envLen, "VP_LONGPAIR_BENCH_DIR");
			const std::string dir = env ? env : "";
			free(env);
			const bool optedIn = HardwarePrerequisites::BenchOptedIn() && !dir.empty();
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "LongPairBenchDump",
				optedIn, "set VP_TEST_BENCH=1 and VP_LONGPAIR_BENCH_DIR"))
				return;
			std::ifstream pairs(dir + "\\pairs.csv");
			Assert::IsTrue(static_cast<bool>(pairs), L"pairs.csv not found");
			std::string line;
			std::getline(pairs, line);   // header
			std::vector<std::pair<int, int>> list;
			while (std::getline(pairs, line))
			{
				int span = 0, from = 0, to = 0;
				if (sscanf_s(line.c_str(), "%d,%d,%d", &span, &from, &to) == 3)
					list.push_back({ from, to });
			}
			Assert::IsFalse(list.empty(), L"pairs.csv must contain at least one pair");
			const int w = 640, h = 360;
			std::map<int, std::vector<uint8_t>> frames;
			auto frame = [&](int t) -> const std::vector<uint8_t>&
			{
				auto it = frames.find(t);
				if (it == frames.end())
				{
					char name[64];
					snprintf(name, sizeof(name), "\\half\\f_%06d.y8", t);
					std::vector<uint8_t> v;
					Assert::IsTrue(ReadAll(dir + name, v) && v.size() == static_cast<size_t>(w) * h, L"half frame missing or wrong size");
					it = frames.emplace(t, std::move(v)).first;
				}
				return it->second;
			};
			MakeDir(dir + "\\out");
			// The producer whose ONE session runs the long pairs, opened at the bench size w x h: two P010 frames of 2w x 2h whose 2x2
			// blocks repeat the first pair's half frame (any content opens the session; this keeps it the bench's own picture).
			CComPtr<IDXGIAdapter> adapter = HardwareAdapter();
			Assert::IsTrue(adapter != nullptr, L"no hardware adapter for the producer");
			CComPtr<ID3D11Device> device;
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
				nullptr, nullptr)), L"D3D11 device on the render adapter");
			auto producer = std::make_shared<MotionAhead::Producer>();
			Assert::IsTrue(producer->Start(device, NvOpticalFlow::Preset::Slow), L"the producer starts");
			{
				const std::vector<uint8_t>& half = frame(list.front().first);
				const int sw = 2 * w, sh = 2 * h;
				auto buffer = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(sw) * sh * 3 / 2, static_cast<uint16_t>(512 << 6));
				for (int y = 0; y < sh; ++y)
					for (int x = 0; x < sw; ++x)
						(*buffer)[static_cast<size_t>(y) * sw + x] = static_cast<uint16_t>(half[static_cast<size_t>(y / 2) * w + x / 2] << 8);
				AnalysisLumaSource s;
				s.data = reinterpret_cast<const uint8_t*>(buffer->data());
				s.dataBytes = buffer->size() * 2;
				s.width = sw;
				s.height = sh;
				s.rowBytes = static_cast<size_t>(sw) * 2;
				s.chromaRowBytes = static_cast<size_t>(sw) * 2;
				s.format = AnalysisLumaFormat::P010;
				s.backingOwner = buffer;
				producer->Submit(1, 1, s);
				producer->Submit(2, 1, s);
				MotionAhead::FlowPtr opened;
				for (int k = 0; k < 2000 && !opened && producer->Running(); ++k)
				{
					opened = producer->Take(1, 2);
					if (!opened)
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				const std::string err = producer->Error();
				Assert::IsTrue(opened != nullptr, (L"the producer's session did not open: " + std::wstring(err.begin(), err.end())).c_str());
				Assert::IsTrue(opened->halfW == w && opened->halfH == h, L"the session runs at the bench size");
			}
			int nvofPairs = 0, fallbackPairs = 0;
			std::map<std::pair<int, int>, double> epeNoHintByPair, epeHintByPair;
			int largeDispPairs = 0, hintBetterOrEqualLargeDisp = 0;
			for (const char* mode : { "nohint", "hint" })
			{
				MakeDir(dir + "\\out\\" + mode);
				VpLongPair::Config cfg;
				cfg.useNvof = true;
				VpLongPair::Service svc(cfg);
				svc.SetNvofExecutor(producer);
				VpLongPair::Path last = VpLongPair::Path::None;
				for (const auto& p : list)
				{
					VpLongPair::HintField hf;
					bool useHint = std::string(mode) == "hint";
					{
						char name[96];
						snprintf(name, sizeof(name), "\\hint\\h_%d_%d.bin", p.first, p.second);
						std::vector<uint8_t> raw;
						const size_t hintBytes = static_cast<size_t>(160) * 90 * 4;
						Assert::IsTrue(ReadAll(dir + name, raw) && raw.size() == hintBytes, L"hint file missing or wrong size");
						hf.gridW = 160;
						hf.gridH = 90;
						hf.cellPx = 4;
						hf.vx.resize(160 * 90);
						hf.vy.resize(160 * 90);
						const int16_t* s = reinterpret_cast<const int16_t*>(raw.data());
						for (size_t i = 0; i < hf.vx.size(); ++i)
						{
							hf.vx[i] = VpLongPair::FromS105(s[i * 2]);
							hf.vy[i] = VpLongPair::FromS105(s[i * 2 + 1]);
						}
					}
					// The truth field (independent of the hint; see the header). Shape (gridH, gridW, 2), 4 half-luma px per cell.
					std::vector<float> truth;
					std::vector<size_t> truthShape;
					{
						char name[96];
						snprintf(name, sizeof(name), "\\hint_gt_%d_%d.npy", p.first, p.second);
						std::string why;
						const bool read = ReadNpyF32(dir + name, truth, truthShape, why);
						const std::wstring msg = L"truth field " + std::wstring(why.begin(), why.end());
						Assert::IsTrue(read, msg.c_str());
					}
					Assert::IsTrue(truthShape.size() == 3 && truthShape[2] == 2, L"truth field shape (gridH, gridW, 2)");
					const int truthW = static_cast<int>(truthShape[1]), truthH = static_cast<int>(truthShape[0]);
					const int truthCellPx = VpLongPair::kGrid;   // prep: 8x8 source px cell == 4x4 half-luma cell
					const uint64_t ticket = svc.SubmitLongPair(frame(p.first).data(), frame(p.second).data(), w, h, useHint ? &hf : nullptr);
					Assert::IsTrue(ticket > 0, L"the long pair was accepted");
					VpLongPair::Result r;
					bool taken = false;
					for (int k = 0; k < 4000 && !taken; ++k)
					{
						taken = svc.TryTake(ticket, r);
						if (!taken)
							std::this_thread::sleep_for(std::chrono::milliseconds(5));
					}
					Assert::IsTrue(taken, L"the long pair finished");
					Assert::IsTrue(r.ok, L"no path produced a field");
					Assert::AreEqual(VpLongPair::GridOf(w), r.field.gridW, L"field grid: 4 half-luma px per cell across");
					Assert::AreEqual(VpLongPair::GridOf(h), r.field.gridH, L"field grid: 4 half-luma px per cell down");
					const size_t cells = static_cast<size_t>(r.field.gridW) * static_cast<size_t>(r.field.gridH);
					Assert::IsTrue(r.field.forward.size() >= cells * 2, L"field contains forward vectors");
					// Explicit grid mapping: field cell (cx, cy) is centred at half-luma px ((cx + 0.5) * kGrid, (cy + 0.5) * kGrid);
					// it is scored against the truth cell and the hint cell that contain that centre. Cells whose centre falls outside
					// the truth grid (prep floors H / 8, W / 8), whose truth is non-finite (occluded / left the frame) or whose hint is
					// non-finite are skipped and counted.
					double epeSum = 0.0, truthMag = 0.0, hintVsTruth = 0.0;
					size_t scored = 0, skipped = 0;
					for (int cy = 0; cy < r.field.gridH; ++cy)
					{
						for (int cx = 0; cx < r.field.gridW; ++cx)
						{
							const double px = (cx + 0.5) * VpLongPair::kGrid, py = (cy + 0.5) * VpLongPair::kGrid;
							const int tx = static_cast<int>(px / truthCellPx), ty = static_cast<int>(py / truthCellPx);
							const int hx = static_cast<int>(px / hf.cellPx), hy = static_cast<int>(py / hf.cellPx);
							if (tx >= truthW || ty >= truthH || hx >= hf.gridW || hy >= hf.gridH)
							{
								++skipped;
								continue;
							}
							const size_t ti = (static_cast<size_t>(ty) * truthW + tx) * 2;
							const size_t hi = static_cast<size_t>(hy) * hf.gridW + hx;
							const double gx = truth[ti], gy = truth[ti + 1];
							if (!std::isfinite(gx) || !std::isfinite(gy) || !std::isfinite(hf.vx[hi]) || !std::isfinite(hf.vy[hi]))
							{
								++skipped;
								continue;
							}
							const size_t fi = (static_cast<size_t>(cy) * r.field.gridW + cx) * 2;
							const double vx = VpLongPair::FromS105(r.field.forward[fi]);
							const double vy = VpLongPair::FromS105(r.field.forward[fi + 1]);
							epeSum += std::hypot(vx - gx, vy - gy);
							truthMag += std::hypot(gx, gy);
							hintVsTruth += std::hypot(hf.vx[hi] - gx, hf.vy[hi] - gy);
							++scored;
						}
					}
					Assert::IsTrue(scored > 0, L"no cell with a finite truth and hint: nothing scored");
					const double meanEpe = epeSum / static_cast<double>(scored);
					const double meanTruthMag = truthMag / static_cast<double>(scored);
					// Independence guard (fails on the old circular form, a reference equal to the hint): the hint is S10.5, so a
					// reference equal to the unquantised hint differs by <= 1/64 px per axis, <= sqrt(2)/64 = 0.022 px per cell.
					// The bench drift is a k-step walk of 0.15 px per axis per step: E|drift| = 0.15 * sqrt(k) * sqrt(pi / 2) >= 0.188 px
					// at k >= 1. One S10.5 LSB (1/32 = 0.031 px) sits above the quantisation bound and 6x below the drift.
					const double meanHintVsTruth = hintVsTruth / static_cast<double>(scored);
					Assert::IsTrue(meanHintVsTruth > 1.0 / 32.0, L"the truth field must not be the hint (circular reference)");
					Assert::IsTrue(std::isfinite(meanEpe) && meanEpe >= 0.0, L"finite non-negative EPE");
					char row[200];
					snprintf(row, sizeof(row), "LONGPAIR_BENCH pair %d-%d mode=%s epe_vs_truth=%.4f hint_vs_truth=%.4f truth_mag=%.3f scored=%zu skipped=%zu\n",
						p.first, p.second, mode, meanEpe, meanHintVsTruth, meanTruthMag, scored, skipped);
					Logger::WriteMessage(row);
					if (useHint)
					{
						epeHintByPair[p] = meanEpe;
						if (meanTruthMag > 32.0)   // large displacement by the TRUTH magnitude (half-luma px), not the hint's
						{
							++largeDispPairs;
							if (meanEpe <= epeNoHintByPair[p])
								++hintBetterOrEqualLargeDisp;
						}
					}
					else
					{
						epeNoHintByPair[p] = meanEpe;
					}
					last = r.path;
					(r.path == VpLongPair::Path::SeededSearch ? fallbackPairs : nvofPairs) += 1;
					char name[96];
					snprintf(name, sizeof(name), "\\out\\%s\\l_%d_%d.bin", mode, p.first, p.second);
					WriteBin(dir + name, r.field);
					if (r.path == VpLongPair::Path::SeededSearch)
						Logger::WriteMessage((std::string("LONGPAIR_BENCH fallback: ") + svc.StatusLine() + "\n").c_str());
				}
				std::ofstream(dir + "\\out\\" + mode + "\\path.txt") << VpLongPair::PathName(last) << "\n";
				svc.SetNvofExecutor(nullptr);
			}
			producer->Stop();
			// F-20: verify NVOF actually ran and seeded hints do not degrade large-displacement pairs vs unseeded control.
			Assert::IsTrue(nvofPairs > 0, L"LongPairBenchDump must exercise NVOF pairs (nvofPairs > 0)");
			// Both modes are scored against the same truth; nohint (the same service, no hint buffer) is the control.
			if (largeDispPairs > 0)
				Assert::AreEqual(largeDispPairs, hintBetterOrEqualLargeDisp, L"seeded hints must not worsen large-displacement (>32 px) EPE vs truth");
			else
				Logger::WriteMessage("LONGPAIR_BENCH NOT-RUN large_disp: no pair with mean truth motion > 32 half-luma px; hint bar not evaluated\n");
			char msg[160];
			snprintf(msg, sizeof(msg), "LONGPAIR_BENCH pairs=%zu nvof=%d seeded_fallback=%d large_disp=%d/%d\n",
				list.size(), nvofPairs, fallbackPairs, hintBetterOrEqualLargeDisp, largeDispPairs);
			Logger::WriteMessage(msg);
		}
	};
}
