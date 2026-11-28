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
//      record regridded to the 16-px consumer grid as P8) -> one CSV row per frame and per track (the scorer
//      D:\testclips\fastobj-truth\tools\score_fastobj.py reads it).
//    Camera source (VP_FASTOBJ_CAMERA): "shared" (default, production), "standin" (owner ruling 2026-11-28: the EVALUATION-ONLY
//    2-DOF stand-in is the camera for every pair, used as ground truth while the shared camera is not accepted), or
//    "shared+standin" (shared, the stand-in fills only the pairs the shared camera called unusable).
//      VP_FASTOBJ_CLIP  the .y4m (required)        VP_FASTOBJ_OUT  the tracker CSV (required)
//      VP_FASTOBJ_FRAMES  max frames (default all) VP_FASTOBJ_CAMERA  as above
//    Luma only (chroma residual off): the y4m path has no shared P1 chroma product here; noted in the report.
// 2. FastObjectsWholePathCost (H3): the composed GPU path cost per frame on the hardware adapter (FastObjectGpuUploader ->
//    FastObjectGpu::RunSync -> PushFrameFromGpu -> ResolveAt) on synthetic 1080p60 and 2160p60 scenes. Cold window (first
//    frames after an idle start) and steady window (after a sustained warm-up) are reported separately as median and p95,
//    with the GPU timestamp time, the RunSync wall (dispatch + readback wait), the CPU extraction + Stage B time and the total.
//    The upload is timed apart (in production P1 is already on the GPU). Clocks are logged OUTSIDE the test (nvidia-smi).
//      VP_FASTOBJ_BENCH_OUT  the cost CSV (required)  VP_FASTOBJ_BENCH_WARMUP / VP_FASTOBJ_BENCH_STEADY  iterations (200 / 300)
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
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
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
			cfg.enableChromaResidual = false;
			cfg.enableMaskedRefine = false;
			cfg.evaluationCameraStandIn = useStandIn;
			cfg.evaluationNoiseStandIn = true;   // no P10g producer in this harness: the MAD floor is the (evaluation-only) noise source
			FastObjects::FastObjectTracker tracker;
			tracker.Reserve(W / 2, H / 2, (W + 15) / 16, (H + 15) / 16);

			std::ofstream csv(outPath, std::ios::trunc);
			Assert::IsTrue(static_cast<bool>(csv), L"cannot write the csv");
			csv << "frame,processed,track_id,state,type,cx,cy,vx,vy,radius,confidence,flags,cam_usable\n";
			std::ofstream meta(outPath + ".meta.csv", std::ios::trunc);
			meta << "frame,cam_prev_usable,cam_next_usable,cam_reason_prev,cam_conf_prev,cam_sigma_px,labels,standin_used,abstain,stageA_ms,resolve_ms,blobs,active_cells\n";

			const double dt = 1.0 / clip.fps;
			std::vector<uint8_t> luma[3];
			std::vector<float> half[3];
			std::shared_ptr<const CameraModel::CameraMotion> rec[3];   // rec[k] = pair (k-1 -> k) of the frame in that ring slot
			std::vector<double> stageMs, resolveMs;
			int pairsFitted = 0, pairsUsable = 0, framesWritten = 0;
			const double pairWaitLimitSec = 20.0;

			for (int k = 0; k < maxFrames; ++k)
			{
				const int slot = k % 3;
				if (!clip.Luma(k, luma[slot]))
					break;
				FoHalf(luma[slot], W, H, half[slot]);
				producer.Submit(static_cast<uint64_t>(k + 1), 1, FoSource(luma[slot], W, H));
				rec[slot].reset();
				if (k >= 1)
				{
					MotionAhead::FlowPtr flow;
					const auto t0 = std::chrono::steady_clock::now();
					while (!flow && std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < pairWaitLimitSec)
					{
						flow = producer.Take(static_cast<uint64_t>(k), static_cast<uint64_t>(k + 1));
						if (!flow) std::this_thread::sleep_for(std::chrono::milliseconds(2));
					}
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
				tracker.ProcessFrame(cfg, in, nullptr, ts);
				const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a0).count();
				stageMs.push_back(ms);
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
					<< ts.diag.activeCells << '\n';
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
			const int warmup = FoEnvInt("VP_FASTOBJ_BENCH_WARMUP", 200), steady = FoEnvInt("VP_FASTOBJ_BENCH_STEADY", 300);
			const int coldN = 20;
			std::ofstream csv(outPath, std::ios::trunc);
			Assert::IsTrue(static_cast<bool>(csv), L"cannot write the csv");
			csv << "scene,window,metric,median_ms,p95_ms,n\n";

			struct Scene { const char* name; int w, h; };
			const Scene scenes[2] = { { "1080p60", 1920, 1080 }, { "2160p60", 3840, 2160 } };
			for (const Scene& sc : scenes)
			{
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
				// The planes are uploaded ONCE per rendered frame (in production P1 already lives on the GPU): the timed loop is the
				// GPU pass + readback + CPU extraction + Stage B only, back to back, so the GPU is kept busy as in the live player.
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

				std::vector<double> upMs, gpuMs, syncMs, cpuMs, totMs;
				auto runOne = [&](int iter, bool record) {
					// Ping-pong through the rendered frames so the content stays a continuous trajectory.
					const int phase = iter % (2 * span);
					const int fi = 1 + (phase < span ? phase : (2 * span - 1 - phase));
					FastObjects::TrackerFrameInput in = FastObjectSynth::BuildTrackerFrameInput(seq, fi, false);
					in.frameIndex = static_cast<uint64_t>(iter);
					in.timestampSec = iter / 60.0;
					in.dtFromPrevSec = 1.0 / 60.0;
					const FastObjects::GpuResidualInput& gin = gins[static_cast<size_t>(fi - 1)];
					const auto u0 = std::chrono::steady_clock::now();
					const auto s0 = u0;
					Assert::IsTrue(gpu.RunSync(ctx.Get(), cfg, gin, *rb, in.frameIndex));
					const auto c0 = std::chrono::steady_clock::now();
					tracker.PushFrameFromGpu(cfg, in, *rb, in.frameIndex, nullptr);
					FastObjects::FastObjectTrackSet ts;
					if (iter > 0)
						tracker.ResolveAt(cfg, in.frameIndex - 1u, nullptr, ts);
					const auto c1 = std::chrono::steady_clock::now();
					if (!record) return;
					upMs.push_back(uploadOnceMs[static_cast<size_t>(fi - 1)]);
					syncMs.push_back(std::chrono::duration<double, std::milli>(c0 - s0).count());
					cpuMs.push_back(std::chrono::duration<double, std::milli>(c1 - c0).count());
					totMs.push_back(std::chrono::duration<double, std::milli>(c1 - s0).count());
					gpuMs.push_back(rb->timing.valid ? rb->timing.gpuMs : -1.0);
				};
				auto flush = [&](const char* window) {
					const struct { const char* m; std::vector<double>* v; } rows[5] = {
						{ "upload_test_only", &upMs }, { "gpu_timestamp", &gpuMs }, { "runsync_wall", &syncMs },
						{ "cpu_extract_stageB_resolve", &cpuMs }, { "total_excl_upload", &totMs } };
					for (const auto& row : rows)
						csv << sc.name << ',' << window << ',' << row.m << ',' << FoPercentile(*row.v, 0.5) << ',' << FoPercentile(*row.v, 0.95) << ',' << row.v->size() << '\n';
					upMs.clear(); gpuMs.clear(); syncMs.clear(); cpuMs.clear(); totMs.clear();
				};
				int iter = 0;
				std::this_thread::sleep_for(std::chrono::seconds(3));   // let the clocks drop: the COLD window starts from idle
				for (int i = 0; i < coldN; ++i) runOne(iter++, true);
				flush("cold");
				for (int i = 0; i < warmup; ++i) runOne(iter++, false);
				for (int i = 0; i < steady; ++i) runOne(iter++, true);
				flush("steady");

				// The production pipelining (FastObjectGpu's 3-slot ring, audit L1): Submit frame i, Collect frame i - 2, then the
				// tracker ingests frame i - 2 and resolves frame i - 3 (look-ahead). Per frame: the CPU time the render thread spends
				// (submit + collect + extraction + Stage B + resolve); the GPU work overlaps the next frame.
				{
					FastObjects::FastObjectTracker asyncTracker;
					std::vector<FastObjects::TrackerFrameInput> ring(3);
					std::vector<double> submitMs, collectMs, cpuAsyncMs, totAsyncMs, gpuAsyncMs;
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
					}
					const struct { const char* m; std::vector<double>* v; } arows[5] = {
						{ "async_submit", &submitMs }, { "async_collect_wait", &collectMs }, { "async_cpu_extract_stageB_resolve", &cpuAsyncMs },
						{ "async_total_render_thread", &totAsyncMs }, { "async_gpu_timestamp", &gpuAsyncMs } };
					for (const auto& row : arows)
						csv << sc.name << ",steady_async," << row.m << ',' << FoPercentile(*row.v, 0.5) << ',' << FoPercentile(*row.v, 0.95) << ',' << row.v->size() << '\n';
				}
			}
			csv.close();
			Logger::WriteMessage(("FastObjectsWholePathCost: written to " + outPath + "\n").c_str());
		}
	};
}
