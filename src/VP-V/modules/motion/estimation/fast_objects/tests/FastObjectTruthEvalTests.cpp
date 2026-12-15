// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Audit B1 / H3 benches (Category Bench, env-gated: they log SKIP-OPT-IN and return unless VP_TEST_BENCH=1). No picture is ever
// written: the outputs are CSV numbers only; the clips stay where they are.
//
// 1. FastObjectsTruthSetEval (B1): the REAL shared motion path on a real clip. Per frame of an 8-bit 4:2:0 .y4m:
//      MotionAhead::Producer (the one NVOF session, preset Slow as the producer runs live) -> the pair's Flow ->
//      the camera ahead-fit's own conversion (engine cell trust OpticalFlowTrust::CellTrust, CameraLink::AheadToSourceGrid,
//      CameraLink::AssemblePair) -> CameraModel::Fitter (production config: CameraExtension sets only cpuLabels) -> P7 record ->
//      FastObjects::ApplySharedCamera -> FastObjectTracker::ProcessFrame (look-ahead resolve, P1-like half luma, labels from the
//      record regridded to the 16-px consumer grid as P8) -> one CSV row per frame and per track (the external
//      fastobj-truth score_fastobj.py scorer reads it).
//    Camera source (VP_FASTOBJ_CAMERA): "shared" (default, production), "standin" (owner ruling 2026-11-28: the EVALUATION-ONLY
//    2-DOF stand-in is the camera for every pair, used as ground truth while the shared camera is not accepted), or
//    "shared+standin" (shared, the stand-in fills only the pairs the shared camera called unusable).
//      VP_FASTOBJ_CLIP  the .y4m (required)        VP_FASTOBJ_OUT  the tracker CSV (required)
//      VP_FASTOBJ_FRAMES  max frames (default all) VP_FASTOBJ_CAMERA  as above
//    Chroma (VP_FASTOBJ_CHROMA, default 1, the production default): the y4m's 4:2:0 chroma as P1-like half-size planes.
// 2. FastObjectsWholePathCost (H3): the composed GPU path cost per frame on the hardware adapter (FastObjectGpuUploader ->
//    FastObjectGpu::RunSync -> PushFrameFromGpu -> ResolveAt) on synthetic 1080p60 and 2160p60 scenes. Cold window (first
//    frames after an idle start) and steady window (after a sustained warm-up) are reported separately as median and p95,
//    with the GPU timestamp time, the RunSync wall (dispatch + readback wait), the CPU extraction + Stage B time and the total.
//    The upload is timed apart (in production P1 is already on the GPU). Review MEDIUM-3: the clocks are sampled INSIDE the test
//    and carried by every timed iteration; steady starts only once the clocks settle; each scene runs isolated and beside a
//    render-like GPU load (the live player's load clocks); order 1080p, 2160p, 1080p again; per-iteration work in <out>.iter.csv.
//      VP_FASTOBJ_BENCH_OUT  the cost CSV (required)  VP_FASTOBJ_BENCH_WARMUP / VP_FASTOBJ_BENCH_STEADY  iterations (200 / 300)
//      VP_FASTOBJ_BENCH_SETTLE_CAP_S  the longest warm-up waiting for settled clocks (30 s)
#include "pch.h"
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelFit.h>
#include <VP-V/modules/motion/estimation/global_model/link/AheadFlow.h>
#include <VP-V/modules/motion/estimation/global_model/link/PairAssembly.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectGpu.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectSharedCamera.h>
#include <VP-V/modules/motion/estimation/fast_objects/tests/FastObjectSynthScenes.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	std::string FoEnv(const char* name)
	{
		char* v = nullptr;
		size_t n = 0;
		std::string out;
		if (_dupenv_s(&v, &n, name) == 0 && v)
			out = v;
		std::free(v);
		return out;
	}

	int FoEnvInt(const char* name, int fallback)
	{
		const std::string v = FoEnv(name);
		return v.empty() ? fallback : std::atoi(v.c_str());
	}

	// An 8-bit 4:2:0 .y4m, luma only (frames read in order).
	struct FoY4m
	{
		std::ifstream file;
		int width = 0, height = 0;
		double fps = 0.0;
		std::streamoff firstFrame = 0;
		size_t frameBytes = 0;
		bool Open(const std::string& path, std::string& why)
		{
			file.open(path, std::ios::binary);
			if (!file) { why = "cannot open " + path; return false; }
			std::string header;
			std::getline(file, header);
			if (header.compare(0, 9, "YUV4MPEG2") != 0) { why = "not a y4m"; return false; }
			std::istringstream words(header);
			std::string w;
			bool chromaOk = true;
			while (words >> w)
			{
				if (w[0] == 'W') width = std::atoi(w.c_str() + 1);
				else if (w[0] == 'H') height = std::atoi(w.c_str() + 1);
				else if (w[0] == 'F')
				{
					const size_t colon = w.find(':');
					const double num = std::atof(w.c_str() + 1), den = colon == std::string::npos ? 1.0 : std::atof(w.c_str() + colon + 1);
					fps = den > 0.0 ? num / den : 0.0;
				}
				else if (w[0] == 'C') chromaOk = w.compare(0, 4, "C420") == 0;
			}
			if (width <= 0 || height <= 0 || !chromaOk) { why = "needs 8-bit 4:2:0 (C420) with W and H"; return false; }
			firstFrame = file.tellg();
			frameBytes = static_cast<size_t>(width) * height * 3 / 2;
			return true;
		}
		// The 4:2:0 chroma planes of frame `index` as P1-like half-size planes (W/2 x H/2, the half-luma grid), (c - 128) / 255.
		bool Chroma(int index, std::vector<float>& cb, std::vector<float>& cr)
		{
			const size_t cw = static_cast<size_t>(width / 2), ch = static_cast<size_t>(height / 2);
			std::vector<uint8_t> raw(cw * ch * 2);
			const std::streamoff at = firstFrame + static_cast<std::streamoff>(index) * (static_cast<std::streamoff>(frameBytes) + 6);
			file.clear();
			file.seekg(at + 6 + static_cast<std::streamoff>(width) * height);
			file.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
			if (!file)
				return false;
			cb.resize(cw * ch);
			cr.resize(cw * ch);
			for (size_t i = 0; i < cw * ch; ++i)
			{
				cb[i] = (raw[i] - 128.0f) / 255.0f;
				cr[i] = (raw[cw * ch + i] - 128.0f) / 255.0f;
			}
			return true;
		}
		bool Luma(int index, std::vector<uint8_t>& out)
		{
			const std::streamoff at = firstFrame + static_cast<std::streamoff>(index) * (static_cast<std::streamoff>(frameBytes) + 6);
			file.clear();
			file.seekg(at + 6);
			out.resize(static_cast<size_t>(width) * height);
			file.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
			return static_cast<bool>(file);
		}
	};

	AnalysisLumaSource FoSource(const std::vector<uint8_t>& luma, int width, int height)
	{
		auto buffer = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(width) * height * 3 / 2, static_cast<uint16_t>(512 << 6));
		for (size_t i = 0; i < luma.size(); ++i)
			(*buffer)[i] = static_cast<uint16_t>(luma[i] << 8);
		AnalysisLumaSource source;
		source.data = reinterpret_cast<const uint8_t*>(buffer->data());
		source.dataBytes = buffer->size() * 2;
		source.width = width;
		source.height = height;
		source.rowBytes = static_cast<size_t>(width) * 2;
		source.chromaRowBytes = static_cast<size_t>(width) * 2;
		source.format = AnalysisLumaFormat::P010;
		source.backingOwner = buffer;
		return source;
	}

	// P1-like half luma: 2x2 box mean, normalized to [0, 1] (8-bit codes).
	void FoHalf(const std::vector<uint8_t>& luma, int w, int h, std::vector<float>& out)
	{
		const int hw = w / 2, hh = h / 2;
		out.resize(static_cast<size_t>(hw) * hh);
		for (int y = 0; y < hh; ++y)
			for (int x = 0; x < hw; ++x)
			{
				const size_t a = static_cast<size_t>(2 * y) * w + 2 * x;
				out[static_cast<size_t>(y) * hw + x] = (luma[a] + luma[a + 1] + luma[a + w] + luma[a + w + 1]) * (1.0f / (4.0f * 255.0f));
			}
	}

	Microsoft::WRL::ComPtr<ID3D11Device> FoNvidiaDevice(Microsoft::WRL::ComPtr<ID3D11DeviceContext>* ctx)
	{
		Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
		Microsoft::WRL::ComPtr<ID3D11Device> device;
		if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf()))))
			return device;
		for (UINT i = 0;; ++i)
		{
			Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
			if (factory->EnumAdapters1(i, adapter.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
			DXGI_ADAPTER_DESC1 desc{};
			adapter->GetDesc1(&desc);
			if (desc.VendorId != 0x10DE) continue;
			const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
			D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1, D3D11_SDK_VERSION,
				device.GetAddressOf(), nullptr, ctx ? ctx->GetAddressOf() : nullptr);
			break;
		}
		return device;
	}

	// The camera ahead fit's input from one producer Flow, built exactly as the camera link does (CopyAhead's fields, the engine's
	// one cell trust, AheadToSourceGrid, AssemblePair), then fitted by the shared Fitter.
	std::shared_ptr<const CameraModel::CameraMotion> FoFitPair(const MotionAhead::Flow& f, uint64_t from, uint64_t to, int srcW, int srcH,
		double pairSeconds, CameraModel::Fitter& fitter, std::string& why)
	{
		CameraLink::AheadCopy a;
		a.seq = to;
		a.pairFrom = from;
		a.pairTo = to;
		a.gridW = f.gridW;
		a.gridH = f.gridH;
		a.cellEnginePx = NvOpticalFlow::Engine::Grid;
		a.engineW = f.halfW;
		a.engineH = f.halfH;
		a.unitsPerEnginePx = 32.0;   // S10.5
		a.enginePxToSource = static_cast<double>(srcW) / static_cast<double>(f.halfW);
		a.forward = f.forward;
		a.backward = f.backward;
		a.forwardCost = f.forwardCost;
		const int grid = NvOpticalFlow::Engine::Grid, blockPx = MotionAhead::Flow::kBlockPx;
		const int blocksX = (f.halfW + blockPx - 1) / blockPx, blocksY = (f.halfH + blockPx - 1) / blockPx;
		std::vector<float> blockCost, cellError;
		const std::vector<float>* bc = &f.costWeight;
		if (!(f.blocksX == blocksX && f.blocksY == blocksY && f.costWeight.size() == static_cast<size_t>(blocksX) * blocksY))
		{
			if (!OpticalFlowTrust::CostWeights(f.forwardCost, f.gridW, f.gridH, grid, blockPx, blocksX, blocksY, blockCost)) { why = "cost weights"; return nullptr; }
			bc = &blockCost;
		}
		const std::vector<float>* ce = &f.fbError;
		if (f.fbError.size() != static_cast<size_t>(f.gridW) * f.gridH)
		{
			if (!OpticalFlowTrust::FbError(f.forward, f.backward, f.gridW, f.gridH, grid, cellError)) { why = "fb error"; return nullptr; }
			ce = &cellError;
		}
		const float tolerance = 2.0f;   // CameraLinkCore::m_aheadConsistency default (engine px)
		a.trustToleranceEnginePx = tolerance;
		if (!OpticalFlowTrust::CellTrust(*bc, blocksX, blocksY, *ce, f.gridW, f.gridH, grid, blockPx, tolerance, a.trust)) { why = "cell trust"; return nullptr; }
		CameraLink::FieldCopy field;
		const int sgw = (srcW + CameraLink::FieldCopy::kSourceBlockPx - 1) / CameraLink::FieldCopy::kSourceBlockPx;
		const int sgh = (srcH + CameraLink::FieldCopy::kSourceBlockPx - 1) / CameraLink::FieldCopy::kSourceBlockPx;
		if (!CameraLink::AheadToSourceGrid(a, sgw, sgh, field)) { why = "AheadToSourceGrid"; return nullptr; }
		CameraLink::PairFacts facts;
		facts.pairSeconds = pairSeconds;
		CameraModel::PairInput in;
		VpIndicator::Stamp stamp;
		if (CameraLink::AssemblePair(field, facts, stamp, in) != CameraLink::AssembleStatus::Ready) { why = "AssemblePair"; return nullptr; }
		std::shared_ptr<CameraModel::CameraMotion> rec = std::make_shared<CameraModel::CameraMotion>(fitter.Fit(in));
		std::shared_ptr<const CameraModel::CameraMotion> out = CameraLink::RegridToConsumerGrid(rec, sgw, sgh, static_cast<double>(CameraLink::FieldCopy::kSourceBlockPx));
		if (out)
			return out;
		return rec;
	}

	// Review MEDIUM-3: the GPU clock state DURING the measured window, sampled inside the test (nvidia-smi on a thread, one query
	// about every 150 ms), so each timed iteration carries its clock and P-state.
	struct FoClockSample
	{
		double tSec = 0.0;
		int clockMhz = -1, maxClockMhz = -1, pstate = -1, util = -1;
	};

	class FoClockSampler
	{
	public:
		void Start()
		{
			Stop();
			stop_ = false;
			t0_ = std::chrono::steady_clock::now();
			thread_ = std::thread([this]() {
				while (!stop_)
				{
					FoClockSample s;
					FILE* p = _popen("nvidia-smi --query-gpu=clocks.gr,clocks.max.gr,pstate,utilization.gpu --format=csv,noheader,nounits", "r");
					if (p)
					{
						char line[256] = {};
						if (std::fgets(line, sizeof(line), p))
						{
							int c = -1, m = -1, ps = -1, u = -1;
							if (sscanf_s(line, " %d , %d , P%d , %d", &c, &m, &ps, &u) == 4)
							{
								s.clockMhz = c;
								s.maxClockMhz = m;
								s.pstate = ps;
								s.util = u;
							}
						}
						_pclose(p);
					}
					s.tSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0_).count();
					{
						std::lock_guard<std::mutex> lock(mutex_);
						all_.push_back(s);
					}
					for (int i = 0; i < 15 && !stop_; ++i)
						std::this_thread::sleep_for(std::chrono::milliseconds(10));
				}
			});
		}
		void Stop()
		{
			stop_ = true;
			if (thread_.joinable())
				thread_.join();
		}
		FoClockSample Latest()
		{
			std::lock_guard<std::mutex> lock(mutex_);
			return all_.empty() ? FoClockSample() : all_.back();
		}
		// The last n samples agree: same P-state, graphics clock within tol of each other.
		bool Settled(size_t n, double tol)
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (all_.size() < n)
				return false;
			int lo = 1 << 30, hi = -1, ps = all_.back().pstate;
			for (size_t i = all_.size() - n; i < all_.size(); ++i)
			{
				if (all_[i].clockMhz < 0 || all_[i].pstate != ps)
					return false;
				lo = std::min(lo, all_[i].clockMhz);
				hi = std::max(hi, all_[i].clockMhz);
			}
			return hi > 0 && (hi - lo) <= tol * hi;
		}
		size_t Count()
		{
			std::lock_guard<std::mutex> lock(mutex_);
			return all_.size();
		}
		std::vector<FoClockSample> All()
		{
			std::lock_guard<std::mutex> lock(mutex_);
			return all_;
		}
		double Now() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0_).count(); }
		~FoClockSampler() { Stop(); }

	private:
		std::atomic<bool> stop_{ false };
		std::mutex mutex_;
		std::vector<FoClockSample> all_;
		std::chrono::steady_clock::time_point t0_;
		std::thread thread_;
	};

	// A render-like GPU load on its own device (the live player's renderer keeps the GPU at load clocks; the add-on alone
	// does not): back-to-back copies of a large texture, one event query per batch so the queue stays bounded.
	class FoGpuLoad
	{
	public:
		FoGpuLoad() = default;
		FoGpuLoad(const FoGpuLoad&) = delete;
		FoGpuLoad& operator=(const FoGpuLoad&) = delete;

		bool Start(int w, int h)
		{
			Stop();
			queryFailed_.store(false, std::memory_order_release);
			device_ = FoNvidiaDevice(&ctx_);
			if (!device_)
				return false;
			D3D11_TEXTURE2D_DESC d{};
			d.Width = static_cast<UINT>(w);
			d.Height = static_cast<UINT>(h);
			d.MipLevels = 1;
			d.ArraySize = 1;
			d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			d.SampleDesc.Count = 1;
			d.Usage = D3D11_USAGE_DEFAULT;
			if (FAILED(device_->CreateTexture2D(&d, nullptr, a_.ReleaseAndGetAddressOf())) ||
				FAILED(device_->CreateTexture2D(&d, nullptr, b_.ReleaseAndGetAddressOf())))
			{
				Stop();
				return false;
			}
			D3D11_QUERY_DESC q{ D3D11_QUERY_EVENT, 0 };
			if (FAILED(device_->CreateQuery(&q, query_.ReleaseAndGetAddressOf())))
			{
				Stop();
				return false;
			}
			stop_.store(false, std::memory_order_release);
			thread_ = std::thread([this]() {
				while (!stop_.load(std::memory_order_acquire))
				{
					for (int i = 0; i < 8; ++i)
						ctx_->CopyResource((i & 1) ? a_.Get() : b_.Get(), (i & 1) ? b_.Get() : a_.Get());
					ctx_->End(query_.Get());
					ctx_->Flush();
					BOOL done = FALSE;
					const auto qDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
					while (!stop_.load(std::memory_order_acquire))
					{
						const HRESULT hr = ctx_->GetData(query_.Get(), &done, sizeof(done), 0);
						if (hr == S_OK)
							break;
						if (FAILED(hr) || std::chrono::steady_clock::now() >= qDeadline)
						{
							queryFailed_.store(true, std::memory_order_release);
							stop_.store(true, std::memory_order_release);
							break;
						}
						std::this_thread::yield();
					}
				}
			});
			return true;
		}
		void Stop()
		{
			stop_.store(true, std::memory_order_release);
			if (thread_.joinable())
				thread_.join();
			query_.Reset();
			b_.Reset();
			a_.Reset();
			ctx_.Reset();
			device_.Reset();
		}
		bool QueryFailed() const { return queryFailed_.load(std::memory_order_acquire); }
		~FoGpuLoad() { Stop(); }

	private:
		struct ThreadJoiner
		{
			std::atomic<bool>& stop;
			std::thread& thread;
			~ThreadJoiner()
			{
				stop.store(true, std::memory_order_release);
				if (thread.joinable())
					thread.join();
			}
		};

		Microsoft::WRL::ComPtr<ID3D11Device> device_;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx_;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> a_, b_;
		Microsoft::WRL::ComPtr<ID3D11Query> query_;
		std::atomic<bool> stop_{ false };
		std::atomic<bool> queryFailed_{ false };
		std::thread thread_;
		ThreadJoiner joiner_{ stop_, thread_ };
	};

	const char* FoState(FastObjects::ValidityState s)
	{
		switch (s)
		{
		case FastObjects::ValidityState::Valid: return "Valid";
		case FastObjects::ValidityState::Predicted: return "Predicted";
		case FastObjects::ValidityState::Uncertain: return "Uncertain";
		case FastObjects::ValidityState::Coasting: return "Coasting";
		default: return "Invalid";
		}
	}

	const char* FoType(FastObjects::TrajectoryType t)
	{
		switch (t)
		{
		case FastObjects::TrajectoryType::LinearGlide: return "LinearGlide";
		case FastObjects::TrajectoryType::Ballistic: return "Ballistic";
		case FastObjects::TrajectoryType::Impulse: return "Impulse";
		case FastObjects::TrajectoryType::Clutter: return "Clutter";
		default: return "Unknown";
		}
	}

	// Per-stage diagnostics (VP_FASTOBJ_TRUTH): the truth CSV of the clip (frame,visible,x,y,radius,...; pixel-centre convention).
	struct FoTruthRow
	{
		bool visible = false;
		double x = 0.0, y = 0.0, r = 0.0;
	};

	std::vector<FoTruthRow> FoLoadTruth(const std::string& path)
	{
		std::vector<FoTruthRow> rows;
		std::ifstream f(path);
		std::string line;
		std::getline(f, line);
		while (std::getline(f, line))
		{
			std::vector<std::string> c;
			std::stringstream ss(line);
			std::string cell;
			while (std::getline(ss, cell, ','))
				c.push_back(cell);
			if (c.size() < 5)
				continue;
			const int frame = std::atoi(c[0].c_str());
			if (frame < 0)
				continue;
			if (static_cast<size_t>(frame) >= rows.size())
				rows.resize(static_cast<size_t>(frame) + 1);
			FoTruthRow& r = rows[static_cast<size_t>(frame)];
			r.visible = std::atoi(c[1].c_str()) == 1 && !c[2].empty() && !c[3].empty();
			if (r.visible)
			{
				// Pixel-centre convention -> the tracker's top-left edge convention (+0.5 px).
				r.x = std::atof(c[2].c_str()) + 0.5;
				r.y = std::atof(c[3].c_str()) + 0.5;
				r.r = std::atof(c[4].c_str());
			}
		}
		return rows;
	}

	// Displacement of point (x, y) (top-left source px) under homography p (picture-centred source px).
	void FoCamDisp(const CameraModel::Params& p, const CameraModel::Rect& pic, double x, double y, double* dx, double* dy)
	{
		double ox = 0.0, oy = 0.0;
		CameraModel::Apply(p, x - pic.CentreX(), y - pic.CentreY(), &ox, &oy);
		*dx = ox + pic.CentreX() - x;
		*dy = oy + pic.CentreY() - y;
	}

	// The forward engine vector (source px) of the 4x4 half-size cell containing source point (x, y); false outside the grid.
	bool FoFlowAt(const MotionAhead::Flow& f, int srcW, double x, double y, bool forward, double* vx, double* vy)
	{
		const double toHalf = static_cast<double>(f.halfW) / static_cast<double>(srcW);
		const int gx = static_cast<int>(std::floor(x * toHalf / NvOpticalFlow::Engine::Grid));
		const int gy = static_cast<int>(std::floor(y * toHalf / NvOpticalFlow::Engine::Grid));
		if (gx < 0 || gy < 0 || gx >= f.gridW || gy >= f.gridH)
			return false;
		const std::vector<int16_t>& v = forward ? f.forward : f.backward;
		const size_t i = (static_cast<size_t>(gy) * f.gridW + gx) * 2;
		if (i + 1 >= v.size())
			return false;
		*vx = v[i] / 32.0 / toHalf;
		*vy = v[i + 1] / 32.0 / toHalf;
		return true;
	}

	double FoPercentile(std::vector<double> v, double p)
	{
		if (v.empty()) return 0.0;
		std::sort(v.begin(), v.end());
		const size_t i = static_cast<size_t>(std::lround(p * static_cast<double>(v.size() - 1)));
		return v[std::min(i, v.size() - 1)];
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(FastObjectTruthEvalTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(FastObjectsTruthSetEval)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FastObjectsTruthSetEval)
		{
			const std::string clipPath = FoEnv("VP_FASTOBJ_CLIP"), outPath = FoEnv("VP_FASTOBJ_OUT");
			const bool optedIn = HardwarePrerequisites::BenchOptedIn() && !clipPath.empty() && !outPath.empty();
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "FastObjectsTruthSetEval", optedIn,
				"set VP_TEST_BENCH=1, VP_FASTOBJ_CLIP and VP_FASTOBJ_OUT"))
				return;
			Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
			Microsoft::WRL::ComPtr<ID3D11Device> device = FoNvidiaDevice(&ctx);
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, "FastObjectsTruthSetEval", device != nullptr, "no NVIDIA adapter"))
				return;
			FoY4m clip;
			std::string why;
			Assert::IsTrue(clip.Open(clipPath, why), std::wstring(why.begin(), why.end()).c_str());
			Assert::IsTrue(clip.fps > 1.0, L"the y4m needs its F tag (the pair duration is measured from it, never assumed)");
			const int W = clip.width, H = clip.height;
			const std::string camMode = FoEnv("VP_FASTOBJ_CAMERA").empty() ? std::string("shared") : FoEnv("VP_FASTOBJ_CAMERA");
			const bool useShared = camMode != "standin";
			const bool useStandIn = camMode == "standin" || camMode == "shared+standin";
			int maxFrames = FoEnvInt("VP_FASTOBJ_FRAMES", 1 << 30);
			// VP_FASTOBJ_LABELS=0: do not pass the shared record's block labels as P8 (diagnostic: separates the camera from the labels).
			const bool useLabels = FoEnvInt("VP_FASTOBJ_LABELS", 1) != 0;

			MotionAhead::Producer producer;
			Assert::IsTrue(producer.Start(device.Get(), NvOpticalFlow::Preset::Slow), L"the NVOF producer started");
			CameraModel::Config fitCfg;
			fitCfg.cpuLabels = true;
			CameraModel::Fitter fitter(fitCfg);

			FastObjects::Config cfg;
			cfg.enabled = true;
			cfg.lumaBitDepth = 8;
			// VP_FASTOBJ_CHROMA (default 1): the production default (Config::enableChromaResidual = true) with the y4m's own 4:2:0
			// chroma as the P1-like half-size Cb/Cr planes; 0 = luma only (the eval1 / diag1 runs).
			const bool useChroma = FoEnvInt("VP_FASTOBJ_CHROMA", 1) != 0;
			cfg.enableChromaResidual = useChroma;
			cfg.enableMaskedRefine = false;
			cfg.evaluationCameraStandIn = useStandIn;
			cfg.evaluationNoiseStandIn = true;   // no P10g producer in this harness: the MAD floor is the (evaluation-only) noise source
			FastObjects::FastObjectTracker tracker;
			tracker.Reserve(W / 2, H / 2, (W + 15) / 16, (H + 15) / 16);

			std::ofstream csv(outPath, std::ios::trunc);
			Assert::IsTrue(static_cast<bool>(csv), L"cannot write the csv");
			csv << "frame,processed,track_id,state,type,cx,cy,vx,vy,radius,confidence,flags,cam_usable\n";
			std::ofstream meta(outPath + ".meta.csv", std::ios::trunc);
			// Review L-c: the camera columns are the PUSHED frame's (frame); the tracker diagnostics are the RESOLVED frame's.
			meta << "frame,cam_prev_usable,cam_next_usable,cam_reason_prev,cam_conf_prev,cam_sigma_px,labels,standin_used,abstain,stageA_ms,resolve_ms,blobs,active_cells,resolved_frame\n";
			// Per-stage diagnostics: every Stage A blob of every pushed frame, and (with VP_FASTOBJ_TRUTH) one row per frame with the
			// truth ball's NVOF vector, shared and stand-in camera motion at the ball, the residual at the ball and the nearest blob.
			const std::string truthPath = FoEnv("VP_FASTOBJ_TRUTH");
			const std::vector<FoTruthRow> truth = truthPath.empty() ? std::vector<FoTruthRow>() : FoLoadTruth(truthPath);
			std::ofstream blobsCsv(outPath + ".blobs.csv", std::ios::trunc);
			blobsCsv << "frame,rank,cx,cy,radius,streak_len,peak_snr,int_snr,polarity,near_large,area_half,angle\n";
			std::ofstream tracksCsv(outPath + ".live.csv", std::ios::trunc);
			std::ofstream rejCsv(outPath + ".rej.csv", std::ios::trunc);
			rejCsv << "frame,track,blob,reason,history\n";
			tracksCsv << "frame,id,confirmed,history,coast,last_frame,cx,cy,radius,int_snr,type,occluded,births_refused\n";
			std::ofstream stage;
			if (!truth.empty())
			{
				stage.open(outPath + ".stage.csv", std::ios::trunc);
				stage << "frame,tx,ty,tr,tnx,tny,tn_vis,sh_prev,sh_next,sh_dx,sh_dy,sh_sigma,si_ok,si_dx,si_dy,si_sigma,"
					"flow_ok,flow_dx,flow_dy,flow_best_err,flow_med_dx,flow_med_dy,label,large_obj,excluded,"
					"stageA_abstain,disc_samples,disc_valid,disc_max_absz,disc_seeds,disc_max_absres,noise_sigma,"
					"blob_count,blob_dropped,nb_dist,nb_rank,nb_peak,nb_int,nb_radius,active_cells\n";
			}
			FastObjects::ResidualWorkspace diagWs;
			FastObjects::Config standInCfg = cfg;
			standInCfg.evaluationCameraStandIn = true;

			const double dt = 1.0 / clip.fps;
			std::vector<uint8_t> luma[3];
			std::vector<float> half[3], cbH[3], crH[3];
			std::shared_ptr<const CameraModel::CameraMotion> rec[3];   // rec[k] = pair (k-1 -> k) of the frame in that ring slot
			std::vector<double> stageMs, resolveMs;
			int pairsFitted = 0, pairsUsable = 0, framesWritten = 0, truthMatchedFrames = 0;
			const double pairWaitLimitSec = 20.0;

			for (int k = 0; k < maxFrames; ++k)
			{
				const int slot = k % 3;
				if (!clip.Luma(k, luma[slot]))
					break;
				FoHalf(luma[slot], W, H, half[slot]);
				if (useChroma && !clip.Chroma(k, cbH[slot], crH[slot]))
					break;
				producer.Submit(static_cast<uint64_t>(k + 1), 1, FoSource(luma[slot], W, H));
				rec[slot].reset();
				MotionAhead::FlowPtr flowNow;   // pair (k-1 -> k) = (n -> n+1) of the tracker frame n = k - 1
				if (k >= 1)
				{
					MotionAhead::FlowPtr flow;
					const auto t0 = std::chrono::steady_clock::now();
					while (!flow && std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < pairWaitLimitSec)
					{
						flow = producer.Take(static_cast<uint64_t>(k), static_cast<uint64_t>(k + 1));
						if (!flow) std::this_thread::sleep_for(std::chrono::milliseconds(2));
					}
					flowNow = flow;
					if (flow)
					{
						rec[slot] = FoFitPair(*flow, static_cast<uint64_t>(k - 1), static_cast<uint64_t>(k), W, H, dt, fitter, why);
						++pairsFitted;
						if (rec[slot] && CameraLink::Usable(*rec[slot]))
							++pairsUsable;
					}
				}
				if (k < 2)
					continue;
				// Tracker frame n = k - 1: triplet (n-1, n, n+1), pairs (n-1 -> n) and (n -> n+1).
				const int n = k - 1;
				const int sPrev = (k - 2) % 3, sCur = (k - 1) % 3, sNext = slot;
				FastObjects::TrackerFrameInput in;
				in.frameIndex = static_cast<uint64_t>(n);
				in.timestampSec = n * dt;
				in.dtFromPrevSec = dt;
				in.resyncGeneration = 1;
				FastObjects::ResidualInput& r = in.residual;
				r.lumaPrev = half[sPrev].data();
				r.lumaCur = half[sCur].data();
				r.lumaNext = half[sNext].data();
				if (useChroma)
				{
					r.cbPrev = cbH[sPrev].data(); r.cbCur = cbH[sCur].data(); r.cbNext = cbH[sNext].data();
					r.crPrev = crH[sPrev].data(); r.crCur = crH[sCur].data(); r.crNext = crH[sNext].data();
				}
				r.width = W / 2;
				r.height = H / 2;
				r.sourceScale = 2.0f;
				r.picture.right = W;
				r.picture.bottom = H;
				FastObjects::SharedCameraVerdict v;
				if (useShared)
				{
					v = FastObjects::ApplySharedCamera(rec[sCur].get(), static_cast<uint64_t>(n - 1), static_cast<uint64_t>(n),
						rec[sNext].get(), static_cast<uint64_t>(n), static_cast<uint64_t>(n + 1), r);
					const CameraModel::CameraMotion* lab = rec[sCur].get();
					if (useLabels && lab && lab->blocks && !lab->blocks->label.empty() && lab->blocks->blockSize > 0.0)
					{
						r.blockLabels = lab->blocks->label.data();
						r.blockExcluded = lab->blocks->excluded.size() == lab->blocks->label.size() ? lab->blocks->excluded.data() : nullptr;
						r.guardGridW = lab->blocks->gridW;
						r.guardGridH = lab->blocks->gridH;
						r.guardBlockSrcPx = lab->blocks->blockSize;
					}
				}
				FastObjects::FastObjectTrackSet ts;
				const auto a0 = std::chrono::steady_clock::now();
				FastObjects::ResidualOutput stageA;
				tracker.ProcessFrame(cfg, in, nullptr, ts, &stageA);
				const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a0).count();
				stageMs.push_back(ms);
				{
					FastObjects::TrajectoryTracker::DebugTrack dtr[FastObjects::kMaxTracksHardCap];
					const uint32_t nt = tracker.Trajectory().DebugTracks(dtr, FastObjects::kMaxTracksHardCap);
					const FastObjects::TrajectoryTracker::DebugReject* rj = nullptr;
					const uint32_t nr = tracker.Trajectory().DebugRejects(&rj);
					for (uint32_t i = 0; i < nr; ++i)
						rejCsv << n << ',' << rj[i].trackId << ',' << rj[i].blob << ',' << static_cast<int>(rj[i].reason) << ',' << rj[i].history << '\n';
					for (uint32_t i = 0; i < nt; ++i)
						tracksCsv << n << ',' << dtr[i].id << ',' << (dtr[i].confirmed ? 1 : 0) << ',' << dtr[i].historyCount << ',' << dtr[i].coastFrames << ','
							<< dtr[i].lastFrame << ',' << dtr[i].lastCx << ',' << dtr[i].lastCy << ',' << dtr[i].lastRadius << ',' << dtr[i].lastIntSnr << ','
							<< static_cast<int>(dtr[i].lastType) << ',' << (dtr[i].occludedByP8 ? 1 : 0) << ',' << tracker.Trajectory().LastBirthsRefused() << '\n';
				}
				for (uint32_t i = 0; i < stageA.blobCount; ++i)
				{
					const FastObjects::BlobCandidate& b = stageA.blobs[i];
					blobsCsv << n << ',' << i << ',' << b.cx << ',' << b.cy << ',' << b.radiusPx << ',' << b.streakLenPx << ',' << b.peakSnr << ','
						<< b.intSnr << ',' << static_cast<int>(b.polarity) << ',' << (b.nearLargeObject ? 1 : 0) << ',' << b.areaHalfPx << ',' << b.streakAngleRad << '\n';
				}
				if (stage.is_open() && static_cast<size_t>(n) < truth.size() && truth[static_cast<size_t>(n)].visible)
				{
					const FoTruthRow& t = truth[static_cast<size_t>(n)];
					const bool tnVis = static_cast<size_t>(n + 1) < truth.size() && truth[static_cast<size_t>(n + 1)].visible;
					const FoTruthRow tn = tnVis ? truth[static_cast<size_t>(n + 1)] : FoTruthRow();
					CameraModel::Rect pic = r.picture;
					pic.left = 0;
					pic.top = 0;
					double shDx = 0.0, shDy = 0.0;
					if (r.camNextUsable)
						FoCamDisp(r.camCurToNext, pic, t.x, t.y, &shDx, &shDy);
					// The evaluation stand-in, run on the same triplet as if the shared camera had nothing (both pairs).
					FastObjects::ResidualInput si = r;
					si.camPrevUsable = false;
					si.camNextUsable = false;
					si.camSigmaPx = 0.0;
					si.dynamicTextureVeto = false;
					FastObjects::FastPanCameraFallbackResult fb;
					const bool siOk = FastObjects::EstimateFastPanCameraFallback(standInCfg, si, diagWs, fb) && fb.nextRecovered;
					double siDx = 0.0, siDy = 0.0;
					if (siOk)
						FoCamDisp(fb.camCurToNext, pic, t.x, t.y, &siDx, &siDy);
					// NVOF at the ball: the forward vector of its cell, the best cell within r + one cell of the truth displacement,
					// and the field median (the dominant, camera motion).
					double fDx = 0.0, fDy = 0.0, bestErr = -1.0, medDx = 0.0, medDy = 0.0;
					bool fOk = false;
					if (flowNow)
					{
						const MotionAhead::Flow& fl = *flowNow;
						fOk = FoFlowAt(fl, W, t.x, t.y, true, &fDx, &fDy);
						const double toSrc = static_cast<double>(W) / fl.halfW;
						const double cellSrc = NvOpticalFlow::Engine::Grid * toSrc;
						if (tnVis)
						{
							const double dX = tn.x - t.x, dY = tn.y - t.y, reach = t.r + cellSrc;
							for (double oy = -reach; oy <= reach; oy += cellSrc * 0.5)
								for (double ox = -reach; ox <= reach; ox += cellSrc * 0.5)
								{
									double vx = 0.0, vy = 0.0;
									if (ox * ox + oy * oy > reach * reach || !FoFlowAt(fl, W, t.x + ox, t.y + oy, true, &vx, &vy))
										continue;
									const double e = std::hypot(vx - dX, vy - dY);
									if (bestErr < 0.0 || e < bestErr)
										bestErr = e;
								}
						}
						std::vector<double> xs, ys;
						for (size_t i = 0; i + 1 < fl.forward.size(); i += 2)
						{
							xs.push_back(fl.forward[i] / 32.0 * toSrc);
							ys.push_back(fl.forward[i + 1] / 32.0 * toSrc);
						}
						medDx = FoPercentile(xs, 0.5);
						medDy = FoPercentile(ys, 0.5);
					}
					// Labels at the ball's block, and the Stage A large-object mask built from them.
					int label = -1, largeObj = -1, excluded = -1;
					const FastObjects::ResidualWorkspace& tw = tracker.StageAWorkspace();
					if (r.blockLabels && r.guardBlockSrcPx > 0.0)
					{
						const int bx = static_cast<int>(t.x / r.guardBlockSrcPx), by = static_cast<int>(t.y / r.guardBlockSrcPx);
						if (bx >= 0 && by >= 0 && bx < r.guardGridW && by < r.guardGridH)
						{
							const size_t gi = static_cast<size_t>(by) * r.guardGridW + bx;
							label = r.blockLabels[gi];
							excluded = r.blockExcluded ? r.blockExcluded[gi] : 0;
							largeObj = gi < tw.largeObjectBlocks.size() ? tw.largeObjectBlocks[gi] : 0;
						}
					}
					// The residual inside the ball's disc (radius max(r, one working sample)) on frame n's Stage A scratch.
					// sampleMask bit 0 = valid sample, bit 1 = seed (FastObjectResidualRef.cpp kSampleValid / kSampleSeed).
					int discN = 0, discValid = 0, discSeeds = 0;
					double discMaxZ = 0.0, discMaxRes = 0.0;
					const bool wsFresh = tw.zMapY.size() == static_cast<size_t>(r.width) * r.height && tw.sampleMask.size() == tw.zMapY.size();
					if (wsFresh)
					{
						const double R = std::max(t.r, static_cast<double>(r.sourceScale));
						for (int hy = static_cast<int>((t.y - R) / r.sourceScale) - 1; hy <= static_cast<int>((t.y + R) / r.sourceScale) + 1; ++hy)
							for (int hx = static_cast<int>((t.x - R) / r.sourceScale) - 1; hx <= static_cast<int>((t.x + R) / r.sourceScale) + 1; ++hx)
							{
								if (hx < 0 || hy < 0 || hx >= r.width || hy >= r.height)
									continue;
								const double sx = (hx + 0.5) * r.sourceScale, sy = (hy + 0.5) * r.sourceScale;
								if (std::hypot(sx - t.x, sy - t.y) > R)
									continue;
								const size_t i = static_cast<size_t>(hy) * r.width + hx;
								++discN;
								if ((tw.sampleMask[i] & 1u) == 0)
									continue;
								++discValid;
								if ((tw.sampleMask[i] & 2u) != 0)
									++discSeeds;
								discMaxZ = std::max(discMaxZ, static_cast<double>(std::fabs(tw.zMapY[i])));
								discMaxRes = std::max(discMaxRes, static_cast<double>(std::fabs(tw.signedResY[i])));
							}
					}
					double nbDist = -1.0, nbPeak = 0.0, nbInt = 0.0, nbRad = 0.0;
					int nbRank = -1;
					for (uint32_t i = 0; i < stageA.blobCount; ++i)
					{
						const double d = std::hypot(stageA.blobs[i].cx - t.x, stageA.blobs[i].cy - t.y);
						if (nbDist < 0.0 || d < nbDist)
						{
							nbDist = d;
							nbRank = static_cast<int>(i);
							nbPeak = stageA.blobs[i].peakSnr;
							nbInt = stageA.blobs[i].intSnr;
							nbRad = stageA.blobs[i].radiusPx;
						}
					}
					if (nbDist >= 0.0 && nbDist <= std::max(16.0, 4.0 * t.r))
						++truthMatchedFrames;
					stage << n << ',' << t.x << ',' << t.y << ',' << t.r << ',' << tn.x << ',' << tn.y << ',' << (tnVis ? 1 : 0) << ','
						<< (r.camPrevUsable ? 1 : 0) << ',' << (r.camNextUsable ? 1 : 0) << ',' << shDx << ',' << shDy << ',' << r.camSigmaPx << ','
						<< (siOk ? 1 : 0) << ',' << siDx << ',' << siDy << ',' << fb.camSigmaPx << ','
						<< (fOk ? 1 : 0) << ',' << fDx << ',' << fDy << ',' << bestErr << ',' << medDx << ',' << medDy << ','
						<< label << ',' << largeObj << ',' << excluded << ','
						<< stageA.abstainReason << ',' << discN << ',' << discValid << ',' << discMaxZ << ',' << discSeeds << ',' << discMaxRes << ','
						<< stageA.noiseSigmaEst << ',' << stageA.blobCount << ',' << stageA.droppedBlobs << ',' << nbDist << ',' << nbRank << ','
						<< nbPeak << ',' << nbInt << ',' << nbRad << ',' << stageA.activeCells << '\n';
				}
				if (!ts.hasFrame)
					continue;
				const uint64_t f = ts.frameIndex;
				const bool camOk = (ts.abstainReason & FastObjects::AbstainReason::NoUsableCamera) == 0u;
				csv << f << ",1,-1,,,,,,,,,," << (camOk ? 1 : 0) << '\n';
				for (uint32_t i = 0; i < ts.count; ++i)
				{
					const FastObjects::FastObjectTrack& t = ts.tracks[i];
					csv << f << ",1," << t.id << ',' << FoState(t.state) << ',' << FoType(t.type) << ',' << t.cx << ',' << t.cy << ','
						<< t.vx << ',' << t.vy << ',' << t.radiusPx << ',' << t.confidence << ',' << t.flags << ',' << (camOk ? 1 : 0) << '\n';
				}
				const CameraModel::CameraMotion* pr = rec[sCur].get();
				meta << n << ',' << (v.prevUsable ? 1 : 0) << ',' << (v.nextUsable ? 1 : 0) << ','
					<< (pr ? CameraModel::ReasonTextOf(pr->reason, pr->verdictFlags) : "none") << ',' << (pr ? pr->confidence : 0.0) << ','
					<< r.camSigmaPx << ',' << (r.blockLabels ? 1 : 0) << ','
					<< (ts.diag.usedCameraFallback ? 1 : 0) << ',' << ts.abstainReason << ',' << ms << ",0," << ts.diag.blobCount << ','
					<< ts.diag.activeCells << ',' << f << '\n';
				++framesWritten;
			}
			producer.Stop();
			csv.close();
			meta.close();
			char line[512];
			std::snprintf(line, sizeof(line),
				"FastObjectsTruthSetEval: camera=%s frames=%d pairs fitted=%d usable=%d (%.1f%%) tracker ms median %.3f p95 %.3f\n",
				camMode.c_str(), framesWritten, pairsFitted, pairsUsable, pairsFitted ? 100.0 * pairsUsable / pairsFitted : 0.0,
				FoPercentile(stageMs, 0.5), FoPercentile(stageMs, 0.95));
			Logger::WriteMessage(line);
			Assert::IsTrue(framesWritten > 0, L"the clip gave no resolved frames");
			if (useShared)
				Assert::IsTrue(pairsUsable > 0, L"shared camera path must yield at least one usable pair");
			if (!truth.empty())
				Assert::IsTrue(truthMatchedFrames > 0, L"truth evaluation must detect at least one truth-matched blob");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(FastObjectsWholePathCost)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FastObjectsWholePathCost)
		{
			const std::string outPath = FoEnv("VP_FASTOBJ_BENCH_OUT");
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "FastObjectsWholePathCost",
				HardwarePrerequisites::BenchOptedIn() && !outPath.empty(), "set VP_TEST_BENCH=1 and VP_FASTOBJ_BENCH_OUT"))
				return;
			Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
			Microsoft::WRL::ComPtr<ID3D11Device> device = FoNvidiaDevice(&ctx);
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, "FastObjectsWholePathCost", device != nullptr, "no NVIDIA adapter"))
				return;
			// Review MEDIUM-3: (1) every timed iteration carries the GPU clock / P-state sampled DURING the window (in-test sampler);
			// (2) the steady window starts only after the clocks have SETTLED (same P-state, clock within 3 % over the last 5 samples,
			// at least `warmup` iterations, at most `settleCapSec`); (3) each scene runs twice, alone ("isolated") and beside a
			// render-like GPU load that holds the load clocks as the live player does ("loaded"); (4) the scene order is
			// 1080p, 2160p, 1080p again, so an order effect shows; (5) per-iteration rows (active cells, overflow, MAD reuse, blobs,
			// GPU time, clock) go to <out>.iter.csv, so a cost difference can be traced to the work done.
			const int warmup = FoEnvInt("VP_FASTOBJ_BENCH_WARMUP", 200), steady = FoEnvInt("VP_FASTOBJ_BENCH_STEADY", 300);
			const double settleCapSec = FoEnvInt("VP_FASTOBJ_BENCH_SETTLE_CAP_S", 30);
			const int coldN = 20;
			std::ofstream csv(outPath, std::ios::trunc);
			Assert::IsTrue(static_cast<bool>(csv), L"cannot write the csv");
			csv << "scene,load,window,metric,median_ms,p95_ms,n,clock_median_mhz,clock_min_mhz,pstate_mode,settled\n";
			std::ofstream iterCsv(outPath + ".iter.csv", std::ios::trunc);
			iterCsv << "scene,load,window,iter,t_s,gpu_ms,runsync_ms,cpu_ms,total_ms,active_cells,cell_count,overflow,mad_reused,abstain,blobs,clock_mhz,pstate,util\n";
			FoClockSampler clocks;
			clocks.Start();

			struct Scene { const char* name; int w, h; };
			const Scene scenes[3] = { { "1080p60", 1920, 1080 }, { "2160p60", 3840, 2160 }, { "1080p60-repeat", 1920, 1080 } };
			for (int loaded = 0; loaded < 2; ++loaded)
			for (const Scene& sc : scenes)
			{
				const char* loadName = loaded ? "loaded" : "isolated";
				FoGpuLoad load;
				FastObjectSynth::SceneRecipe r;
				r.srcW = sc.w; r.srcH = sc.h; r.numFrames = 12; r.fps = 60.0; r.shutterFraction = 0.25;
				r.surface = FastObjectSynth::SurfaceKind::SoccerGrass; r.camPanVxPxFrame = 6.0 * sc.w / 1920.0; r.grainSigma = 0.004;
				FastObjectSynth::BallSpec b;
				b.radiusPx = 6.0 * sc.w / 1920.0; b.x0 = 0.2 * sc.w; b.y0 = 0.5 * sc.h; b.vx0 = 1.0 * sc.w; b.vy0 = -0.4 * sc.h; b.ay = 2.2 * sc.h;
				r.balls.push_back(b);
				const FastObjectSynth::SynthSequence seq = FastObjectSynth::RenderSequence(r);

				FastObjects::Config cfg;
				cfg.enabled = true;
				cfg.enableMaskedRefine = false;
				cfg.enableDormantScheduler = false;   // the ACTIVE cost (the ball is in every frame)
				cfg.evaluationNoiseStandIn = true;    // GPU MAD floor included in the cost (no P10g producer here): an upper bound
				FastObjects::FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(device.Get(), &why));
				gpu.EnableTiming(true);
				// Same-rig 0-ball static-scene negative control: static frames must emit 0 active cells and 0 valid tracks.
				{
					FastObjectSynth::SceneRecipe staticRecipe = r;
					staticRecipe.numFrames = 4;
					staticRecipe.camPanVxPxFrame = 0.0;
					staticRecipe.grainSigma = 0.0;
					staticRecipe.balls.clear();
					const FastObjectSynth::SynthSequence staticSeq = FastObjectSynth::RenderSequence(staticRecipe);
					FastObjects::FastObjectGpuUploader staticUp;
					Assert::IsTrue(staticUp.Init(device.Get(), &why));
					FastObjects::FastObjectTracker staticTracker;
					std::unique_ptr<FastObjects::GpuReadbackResult> staticRb(new FastObjects::GpuReadbackResult());
					for (int sf = 0; sf < 2; ++sf)
					{
						FastObjects::TrackerFrameInput sin = FastObjectSynth::BuildTrackerFrameInput(staticSeq, sf + 1, false);
						sin.frameIndex = static_cast<uint64_t>(sf);
						sin.timestampSec = sf / 60.0;
						sin.dtFromPrevSec = 1.0 / 60.0;
						FastObjects::GpuResidualInput sgin;
						Assert::IsTrue(staticUp.Upload(ctx.Get(), cfg, sin.residual, sgin, &why));
						sgin.dtFromPrevSec = 1.0 / 60.0;
						Assert::IsTrue(gpu.RunSync(ctx.Get(), cfg, sgin, *staticRb, sin.frameIndex));
						Assert::AreEqual(FastObjects::AbstainReason::None, staticRb->abstainReason,
							L"0-ball static negative control must not abstain");
						Assert::AreEqual(0u, staticRb->totalActiveCells,
							L"0-ball static negative control must produce 0 active cells on the benchmark rig");
						FastObjects::ResidualOutput staticStageA;
						staticTracker.PushFrameFromGpu(cfg, sin, *staticRb, sin.frameIndex, &staticStageA);
						Assert::AreEqual(0u, staticStageA.blobCount);
					}
					FastObjects::FastObjectTrackSet staticTs;
					staticTracker.ResolveAt(cfg, 0u, nullptr, staticTs);
					Assert::AreEqual(0u, staticTs.diag.validTracks,
						L"0-ball static negative control must produce 0 valid tracks on the benchmark rig");
					gpu.ResetMadState();
				}
				// The planes are uploaded ONCE per rendered frame (in production P1 already lives on the GPU): the timed loop is the
				// GPU pass + readback + CPU extraction + Stage B only, back to back.
				const int span = static_cast<int>(seq.frames.size()) - 2;
				std::vector<std::unique_ptr<FastObjects::FastObjectGpuUploader>> ups;
				std::vector<FastObjects::GpuResidualInput> gins(static_cast<size_t>(span));
				std::vector<double> uploadOnceMs;
				for (int k = 0; k < span; ++k)
				{
					ups.emplace_back(new FastObjects::FastObjectGpuUploader());
					Assert::IsTrue(ups.back()->Init(device.Get(), &why));
					const FastObjects::TrackerFrameInput in0 = FastObjectSynth::BuildTrackerFrameInput(seq, k + 1, false);
					const auto u0 = std::chrono::steady_clock::now();
					Assert::IsTrue(ups.back()->Upload(ctx.Get(), cfg, in0.residual, gins[static_cast<size_t>(k)], &why));
					uploadOnceMs.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - u0).count());
					gins[static_cast<size_t>(k)].dtFromPrevSec = 1.0 / 60.0;
				}
				FastObjects::FastObjectTracker tracker;
				std::unique_ptr<FastObjects::GpuReadbackResult> rb(new FastObjects::GpuReadbackResult());

				struct Win { std::vector<double> up, gpu, sync, cpu, tot, clk; std::vector<int> ps; };
				Win win;
				const char* winName = "cold";
				size_t recordedIters = 0u, validTimingIters = 0u, validTrackIters = 0u;
				auto runOne = [&](int iter, bool record) {
					// Ping-pong through the rendered frames so the content stays a continuous trajectory.
					const int phase = iter % (2 * span);
					const int fi = 1 + (phase < span ? phase : (2 * span - 1 - phase));
					FastObjects::TrackerFrameInput in = FastObjectSynth::BuildTrackerFrameInput(seq, fi, false);
					in.frameIndex = static_cast<uint64_t>(iter);
					in.timestampSec = iter / 60.0;
					in.dtFromPrevSec = 1.0 / 60.0;
					const FastObjects::GpuResidualInput& gin = gins[static_cast<size_t>(fi - 1)];
					const auto s0 = std::chrono::steady_clock::now();
					Assert::IsTrue(gpu.RunSync(ctx.Get(), cfg, gin, *rb, in.frameIndex));
					Assert::AreEqual(FastObjects::AbstainReason::None, rb->abstainReason,
						L"synthetic moving-ball benchmark frame must not abstain");
					const auto c0 = std::chrono::steady_clock::now();
					FastObjects::ResidualOutput stageA;
					tracker.PushFrameFromGpu(cfg, in, *rb, in.frameIndex, &stageA);
					FastObjects::FastObjectTrackSet ts;
					if (iter > 0)
						tracker.ResolveAt(cfg, in.frameIndex - 1u, nullptr, ts);
					if (iter >= 4 && ts.diag.validTracks >= 1u)
						++validTrackIters;
					const auto c1 = std::chrono::steady_clock::now();
					if (!record) return;
					++recordedIters;
					const FoClockSample cs = clocks.Latest();
					const bool timingOk = rb->timing.valid && std::isfinite(rb->timing.gpuMs) && rb->timing.gpuMs > 0.0;
					if (timingOk)
						++validTimingIters;
					const double g = timingOk ? rb->timing.gpuMs : -1.0;
					const double syncMs = std::chrono::duration<double, std::milli>(c0 - s0).count();
					const double cpuMs = std::chrono::duration<double, std::milli>(c1 - c0).count();
					const double totMs = std::chrono::duration<double, std::milli>(c1 - s0).count();
					win.up.push_back(uploadOnceMs[static_cast<size_t>(fi - 1)]);
					win.gpu.push_back(g);
					win.sync.push_back(syncMs);
					win.cpu.push_back(cpuMs);
					win.tot.push_back(totMs);
					win.clk.push_back(cs.clockMhz);
					win.ps.push_back(cs.pstate);
					iterCsv << sc.name << ',' << loadName << ',' << winName << ',' << iter << ',' << clocks.Now() << ',' << g << ',' << syncMs << ','
						<< cpuMs << ',' << totMs << ',' << rb->totalActiveCells << ',' << rb->cellCount << ',' << (rb->clutterOverflow ? 1 : 0) << ','
						<< (rb->madReusedFromPrev ? 1 : 0) << ',' << rb->abstainReason << ',' << stageA.blobCount << ',' << cs.clockMhz << ','
						<< cs.pstate << ',' << cs.util << '\n';
				};
				bool settledFlag = false;
				auto flush = [&]() {
					int psMode = -1;
					{
						int counts[16] = {};
						for (int ps : win.ps) if (ps >= 0 && ps < 16) ++counts[ps];
						int best = 0;
						for (int i = 0; i < 16; ++i) if (counts[i] > best) { best = counts[i]; psMode = i; }
					}
					double clkMin = 1e9;
					for (double c : win.clk) if (c >= 0.0) clkMin = std::min(clkMin, c);
					const struct { const char* m; std::vector<double>* v; } rows[5] = {
						{ "upload_test_only", &win.up }, { "gpu_timestamp", &win.gpu }, { "runsync_wall", &win.sync },
						{ "cpu_extract_stageB_resolve", &win.cpu }, { "total_excl_upload", &win.tot } };
					for (const auto& row : rows)
						csv << sc.name << ',' << loadName << ',' << winName << ',' << row.m << ',' << FoPercentile(*row.v, 0.5) << ','
							<< FoPercentile(*row.v, 0.95) << ',' << row.v->size() << ',' << FoPercentile(win.clk, 0.5) << ','
							<< (clkMin < 1e9 ? clkMin : -1.0) << ",P" << psMode << ',' << (settledFlag ? 1 : 0) << '\n';
					win = Win();
				};
				int iter = 0;
				if (loaded)
				{
					Assert::IsTrue(load.Start(3840, 2160), L"the render-like load started");
				}
				else
				{
					// Poll for idle clock settle (bounded <= 3 s ceiling, exits early once clocks stabilize).
					const auto idleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
					const size_t idleSamplesStart = clocks.Count();
					while (std::chrono::steady_clock::now() < idleDeadline &&
						!(clocks.Count() >= idleSamplesStart + 3 && clocks.Settled(3, 0.03)))
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(50));
					}
				}
				winName = "cold";
				for (int i = 0; i < coldN; ++i) runOne(iter++, true);
				flush();
				// Warm-up until the clocks settle (at least `warmup` iterations; at most settleCapSec: then steady is marked unsettled).
				const double settleStart = clocks.Now();
				const size_t samplesAtStart = clocks.Count();
				for (int i = 0;; ++i)
				{
					runOne(iter++, false);
					if (i + 1 < warmup)
						continue;
					if (clocks.Count() >= samplesAtStart + 5 && clocks.Settled(5, 0.03)) { settledFlag = true; break; }
					if (clocks.Now() - settleStart > settleCapSec) break;
				}
				winName = "steady";
				for (int i = 0; i < steady; ++i) runOne(iter++, true);
				flush();
				Assert::IsTrue(recordedIters > 0u && validTimingIters * 10u >= recordedIters * 9u,
					L"at least 90% of recorded benchmark iterations must produce valid positive GPU timestamps");
				Assert::IsTrue(validTrackIters > 0u,
					L"synthetic moving-ball benchmark must lock at least one Valid track");

				// The production pipelining (FastObjectGpu's 3-slot ring, audit L1): Submit frame i, Collect frame i - 2, then the
				// tracker ingests frame i - 2 and resolves frame i - 3 (look-ahead). Per frame: the CPU time the render thread spends
				// (submit + collect + extraction + Stage B + resolve); the GPU work overlaps the next frame.
				{
					FastObjects::FastObjectTracker asyncTracker;
					std::vector<FastObjects::TrackerFrameInput> ring(3);
					std::vector<double> submitMs, collectMs, cpuAsyncMs, totAsyncMs, gpuAsyncMs, clk;
					const int asyncN = steady + 2;
					for (int i = 0; i < asyncN + warmup / 4; ++i)
					{
						const bool rec = i >= warmup / 4;
						const int phase = i % (2 * span);
						const int fi = 1 + (phase < span ? phase : (2 * span - 1 - phase));
						FastObjects::TrackerFrameInput& in = ring[static_cast<size_t>(i % 3)];
						in = FastObjectSynth::BuildTrackerFrameInput(seq, fi, false);
						const uint64_t idx = static_cast<uint64_t>(iter + i);
						in.frameIndex = idx;
						in.timestampSec = static_cast<double>(idx) / 60.0;
						in.dtFromPrevSec = 1.0 / 60.0;
						const auto a0 = std::chrono::steady_clock::now();
						Assert::IsTrue(gpu.Submit(ctx.Get(), cfg, gins[static_cast<size_t>(fi - 1)], idx));
						const auto a1 = std::chrono::steady_clock::now();
						if (i < 2)
							continue;
						Assert::IsTrue(gpu.Collect(ctx.Get(), true, *rb), L"the ring returns frame i - 2");
						const auto a2 = std::chrono::steady_clock::now();
						const FastObjects::TrackerFrameInput& old = ring[static_cast<size_t>((i - 2) % 3)];
						asyncTracker.PushFrameFromGpu(cfg, old, *rb, idx, nullptr);
						FastObjects::FastObjectTrackSet ts;
						if (i > 2)
							asyncTracker.ResolveAt(cfg, old.frameIndex - 1u, nullptr, ts);
						const auto a3 = std::chrono::steady_clock::now();
						if (!rec)
							continue;
						submitMs.push_back(std::chrono::duration<double, std::milli>(a1 - a0).count());
						collectMs.push_back(std::chrono::duration<double, std::milli>(a2 - a1).count());
						cpuAsyncMs.push_back(std::chrono::duration<double, std::milli>(a3 - a2).count());
						totAsyncMs.push_back(std::chrono::duration<double, std::milli>(a3 - a0).count());
						gpuAsyncMs.push_back(rb->timing.valid ? rb->timing.gpuMs : -1.0);
						clk.push_back(clocks.Latest().clockMhz);
					}
					const struct { const char* m; std::vector<double>* v; } arows[5] = {
						{ "async_submit", &submitMs }, { "async_collect_wait", &collectMs }, { "async_cpu_extract_stageB_resolve", &cpuAsyncMs },
						{ "async_total_render_thread", &totAsyncMs }, { "async_gpu_timestamp", &gpuAsyncMs } };
					for (const auto& row : arows)
						csv << sc.name << ',' << loadName << ",steady_async," << row.m << ',' << FoPercentile(*row.v, 0.5) << ',' << FoPercentile(*row.v, 0.95)
							<< ',' << row.v->size() << ',' << FoPercentile(clk, 0.5) << ",-1,P-1," << (settledFlag ? 1 : 0) << '\n';
				}
				load.Stop();
				Assert::IsFalse(load.QueryFailed(), L"FoGpuLoad D3D11 event query must not fail or time out");
			}
			clocks.Stop();
			{
				std::ofstream cl(outPath + ".clocks.csv", std::ios::trunc);
				cl << "t_s,clock_mhz,max_clock_mhz,pstate,util\n";
				for (const FoClockSample& c : clocks.All())
					cl << c.tSec << ',' << c.clockMhz << ',' << c.maxClockMhz << ",P" << c.pstate << ',' << c.util << '\n';
			}
			csv.close();
			Logger::WriteMessage(("FastObjectsWholePathCost: written to " + outPath + "\n").c_str());
		}
	};
}
