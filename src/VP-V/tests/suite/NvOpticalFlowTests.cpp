#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/motion/estimation/NvOpticalFlow.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>
#include <chrono>
#include <thread>

#include <dxgi1_2.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// The NVIDIA optical flow engine's self-check (owner 2026-10-14): a textured
// picture moved by a known amount, through the engine in both directions,
// at 1080p and 4K on each preset; the vectors and the time. Hardware only
// (VP_TEST_GPU=hardware) and NVIDIA only; elsewhere it reports and passes.
namespace
{
	bool RequireGpu(const char* test, bool met, const std::string& reason)
	{
		return HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, test, met, reason);
	}

	bool OnHardware()
	{
		char* v = nullptr;
		size_t n = 0;
		const bool on = _dupenv_s(&v, &n, "VP_TEST_GPU") == 0 && v && std::string(v) == "hardware";
		std::free(v);
		return on;
	}

	CComPtr<ID3D11Texture2D> Texture(ID3D11Device* device, int w, int h, DXGI_FORMAT format, const void* data, UINT pitch)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = static_cast<UINT>(w);
		desc.Height = static_cast<UINT>(h);
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = format;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		D3D11_SUBRESOURCE_DATA init{ data, pitch, 0 };
		CComPtr<ID3D11Texture2D> tex;
		device->CreateTexture2D(&desc, data ? &init : nullptr, &tex);
		return tex;
	}

	struct ProducerStopGuard
	{
		MotionAhead::Producer& producer;
		~ProducerStopGuard() { producer.Stop(); }
	};

	// The flow texture's vectors in pixels (S10.5 fixed point); returns true iff staging readback succeeded and cells > 0.
	bool Read(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* flow,
		std::vector<std::pair<float, float>>& v)
	{
		v.clear();
		if (!device || !context || !flow)
			return false;
		D3D11_TEXTURE2D_DESC desc{};
		flow->GetDesc(&desc);
		if (desc.Width == 0 || desc.Height == 0)
			return false;
		desc.Usage = D3D11_USAGE_STAGING;
		desc.BindFlags = 0;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		CComPtr<ID3D11Texture2D> staging;
		if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging)))
			return false;
		context->CopyResource(staging, flow);
		D3D11_MAPPED_SUBRESOURCE map{};
		if (FAILED(context->Map(staging, 0, D3D11_MAP_READ, 0, &map)))
			return false;
		v.reserve(static_cast<size_t>(desc.Width) * desc.Height);
		for (UINT y = 0; y < desc.Height; ++y)
		{
			const int16_t* row = reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(map.pData) + y * map.RowPitch);
			for (UINT x = 0; x < desc.Width; ++x)
				v.emplace_back(row[x * 2] / 32.0f, row[x * 2 + 1] / 32.0f);
		}
		context->Unmap(staging, 0);
		return !v.empty();
	}

	int ClampInt(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

	float Median(std::vector<float> values)
	{
		if (values.empty()) return 0.0f;
		std::nth_element(values.begin(), values.begin() + values.size() / 2, values.end());
		return values[values.size() / 2];
	}
}

namespace Tests
{
	TEST_CLASS(NvOpticalFlowTests)
	{
	public:
		TEST_METHOD(EngineSelfCheckFindsAKnownPanQuickly)
		{
			if (!RequireGpu("EngineSelfCheckFindsAKnownPanQuickly", OnHardware(), "VP_TEST_GPU is not hardware"))
				return;
			// The NVIDIA adapter.
			CComPtr<IDXGIFactory1> factory;
			Assert::IsTrue(SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))));
			CComPtr<IDXGIAdapter1> nvidia;
			for (UINT i = 0; !nvidia; ++i)
			{
				CComPtr<IDXGIAdapter1> adapter;
				if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
					break;
				DXGI_ADAPTER_DESC1 desc{};
				adapter->GetDesc1(&desc);
				if (desc.VendorId == 0x10DE)
					nvidia = adapter;
			}
			if (!RequireGpu("EngineSelfCheckFindsAKnownPanQuickly", nvidia != nullptr, "no NVIDIA adapter"))
				return;
			CComPtr<ID3D11Device> device;
			CComPtr<ID3D11DeviceContext> context;
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nvidia, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
				D3D11_SDK_VERSION, &device, nullptr, &context)), L"D3D11 device on the NVIDIA GPU");

			const int dx = 8, dy = 3;   // the pan, pixels
			struct Size { int w, h; };
			for (Size size : { Size{ 1920, 1080 }, Size{ 3840, 2160 } })
			{
				// A textured picture (smoothed noise) and the same moved by (dx, dy).
				std::vector<uint8_t> a(static_cast<size_t>(size.w) * size.h), b(a.size());
				uint32_t seed = 12345u;
				std::vector<uint8_t> noise(a.size());
				for (uint8_t& p : noise) { seed = seed * 1664525u + 1013904223u; p = static_cast<uint8_t>(seed >> 24); }
				for (int y = 0; y < size.h; ++y)
					for (int x = 0; x < size.w; ++x)
					{
						int s = 0;
						for (int k = -1; k <= 1; ++k)
							for (int j = -1; j <= 1; ++j)
								s += noise[static_cast<size_t>(ClampInt(y + k, 0, size.h - 1)) * size.w + ClampInt(x + j, 0, size.w - 1)];
						a[static_cast<size_t>(y) * size.w + x] = static_cast<uint8_t>(s / 9);
					}
				for (int y = 0; y < size.h; ++y)
					for (int x = 0; x < size.w; ++x)
						b[static_cast<size_t>(y) * size.w + x] = a[static_cast<size_t>(ClampInt(y - dy, 0, size.h - 1)) * size.w +
							ClampInt(x - dx, 0, size.w - 1)];
				auto texA = Texture(device, size.w, size.h, NvOpticalFlow::Engine::InputFormat(), a.data(), static_cast<UINT>(size.w));
				auto texB = Texture(device, size.w, size.h, NvOpticalFlow::Engine::InputFormat(), b.data(), static_cast<UINT>(size.w));
				const int gw = size.w / NvOpticalFlow::Engine::Grid, gh = size.h / NvOpticalFlow::Engine::Grid;
				auto fwd = Texture(device, gw, gh, NvOpticalFlow::Engine::FlowFormat(), nullptr, 0);
				auto bwd = Texture(device, gw, gh, NvOpticalFlow::Engine::FlowFormat(), nullptr, 0);
				auto cost = Texture(device, gw, gh, NvOpticalFlow::Engine::CostFormat(), nullptr, 0);
				auto bwdCost = Texture(device, gw, gh, NvOpticalFlow::Engine::CostFormat(), nullptr, 0);
				Assert::IsTrue(texA && texB && fwd && bwd && cost && bwdCost, L"textures");

				const NvOpticalFlow::Preset presets[] = { NvOpticalFlow::Preset::Fast, NvOpticalFlow::Preset::Medium, NvOpticalFlow::Preset::Slow };
				const char* names[] = { "fast", "medium", "slow" };
				for (int p = 0; p < 3; ++p)
				{
					NvOpticalFlow::Engine engine;
					const bool opened = engine.Open(device, context, size.w, size.h, presets[p]);
					if (!RequireGpu("EngineSelfCheckFindsAKnownPanQuickly", opened, "optical flow engine not available: " + engine.LastError()))
						return;
					// Warm up, then time 10 pairs.
					double total = 0.0, best = 1e9;
					for (int r = 0; r < 12; ++r)
					{
						NvOpticalFlow::Result result;
						const bool ran = engine.Run(texA, texB, fwd, bwd, cost, bwdCost, &result, false);
						const std::string why = engine.LastError();
						Assert::IsTrue(ran, std::wstring(why.begin(), why.end()).c_str());
						if (r >= 2) { total += result.gpuMs; best = std::min(best, result.gpuMs); }
					}
					const size_t expectedCells = static_cast<size_t>(gw) * gh;
					std::vector<std::pair<float, float>> fwdVecs, bwdVecs;
					Assert::IsTrue(Read(device, context, fwd, fwdVecs) && fwdVecs.size() == expectedCells && expectedCells > 0,
						L"forward flow readback must succeed with non-empty cells");
					Assert::IsTrue(Read(device, context, bwd, bwdVecs) && bwdVecs.size() == expectedCells && expectedCells > 0,
						L"backward flow readback must succeed with non-empty cells");
					std::vector<float> fx, fy, bx, by;
					fx.reserve(fwdVecs.size()); fy.reserve(fwdVecs.size());
					bx.reserve(bwdVecs.size()); by.reserve(bwdVecs.size());
					for (const auto& v : fwdVecs) { fx.push_back(v.first); fy.push_back(v.second); }
					for (const auto& v : bwdVecs) { bx.push_back(v.first); by.push_back(v.second); }
					char line[256];
					std::snprintf(line, sizeof(line), "optical flow %dx%d %s: both directions %.2f ms mean, %.2f best; forward median (%.2f, %.2f), backward (%.2f, %.2f)",
						size.w, size.h, names[p], total / 10.0, best, Median(fx), Median(fy), Median(bx), Median(by));
					Logger::WriteMessage(line);
					Assert::AreEqual(static_cast<float>(dx), Median(fx), 0.5f, L"forward x");
					Assert::AreEqual(static_cast<float>(dy), Median(fy), 0.5f, L"forward y");
					Assert::AreEqual(static_cast<float>(-dx), Median(bx), 0.5f, L"backward x");
					Assert::AreEqual(static_cast<float>(-dy), Median(by), 0.5f, L"backward y");
				}
			}
		}

		TEST_METHOD(ProducerCarriesTheEngineTrustExtras)
		{
			// 2026-10-17 (the engine's extras): each pair computed ahead carries the cost per
			// de-judder block as a weight and the engine's own forward/backward error per cell;
			// on a clean pan nearly every block is as sure as usual and consistent, and the
			// whole-frame motion is clear. Reports the extras' time on the worker.
			if (!RequireGpu("ProducerCarriesTheEngineTrustExtras", OnHardware(), "VP_TEST_GPU is not hardware"))
				return;
			CComPtr<IDXGIFactory1> factory;
			Assert::IsTrue(SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))));
			CComPtr<IDXGIAdapter1> nvidia;
			for (UINT i = 0; !nvidia; ++i)
			{
				CComPtr<IDXGIAdapter1> adapter;
				if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
				DXGI_ADAPTER_DESC1 desc{};
				adapter->GetDesc1(&desc);
				if (desc.VendorId == 0x10DE) nvidia = adapter;
			}
			if (!RequireGpu("ProducerCarriesTheEngineTrustExtras", nvidia != nullptr, "no NVIDIA adapter")) return;
			CComPtr<ID3D11Device> device;
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nvidia, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
				D3D11_SDK_VERSION, &device, nullptr, nullptr)));
			const int W = 1920, H = 1080, dx = 8, dy = 4, BW = W + 64, BH = H + 64;
			std::vector<uint8_t> base(static_cast<size_t>(BW) * BH), noise(base.size());
			uint32_t seed = 4242u;
			for (uint8_t& v : noise) { seed = seed * 1664525u + 1013904223u; v = static_cast<uint8_t>(seed >> 24); }
			for (int y = 0; y < BH; ++y)
				for (int x = 0; x < BW; ++x)
				{
					int sum = 0;
					for (int k = -2; k <= 2; ++k)
						for (int j = -2; j <= 2; ++j)
							sum += noise[static_cast<size_t>(ClampInt(y + k, 0, BH - 1)) * BW + ClampInt(x + j, 0, BW - 1)];
					base[static_cast<size_t>(y) * BW + x] = static_cast<uint8_t>(sum / 25);
				}
			auto frame = [&](int index) {
				auto buffer = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(W) * H * 3 / 2, static_cast<uint16_t>(512 << 6));
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						const int sx = ClampInt(x - index * dx + 32, 0, BW - 1), sy = ClampInt(y - index * dy + 32, 0, BH - 1);
						(*buffer)[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((64 + base[static_cast<size_t>(sy) * BW + sx] * 3) << 6);
					}
				AnalysisLumaSource source;
				source.data = reinterpret_cast<const uint8_t*>(buffer->data());
				source.dataBytes = buffer->size() * 2;
				source.width = W;
				source.height = H;
				source.rowBytes = static_cast<size_t>(W) * 2;
				source.chromaRowBytes = static_cast<size_t>(W) * 2;
				source.format = AnalysisLumaFormat::P010;
				source.backingOwner = buffer;
				return source;
			};
			MotionAhead::Producer producer;
			ProducerStopGuard stopGuard{ producer };
			Assert::IsTrue(producer.Start(device, NvOpticalFlow::Preset::Slow), L"producer started");
			for (int f = 0; f < 4; ++f) producer.Submit(static_cast<uint64_t>(f + 1), 1, frame(f));
			MotionAhead::FlowPtr flow;
			for (int k = 0; k < 400 && !flow; ++k)
			{
				flow = producer.Take(3, 4);
				if (!flow) std::this_thread::sleep_for(std::chrono::milliseconds(10));
				if (!flow && !producer.Running()) break;
			}
			if (!flow && !producer.Running())
			{
				RequireGpu("ProducerCarriesTheEngineTrustExtras", false, "engine unavailable: " + producer.Error());
				return;
			}
			Assert::IsTrue(static_cast<bool>(flow), L"a pair computed ahead");
			const size_t pairBlocks = static_cast<size_t>(flow->blocksX) * flow->blocksY;
			const size_t pairCells = static_cast<size_t>(flow->gridW) * flow->gridH;
			Assert::IsTrue(pairBlocks > 0 && pairCells > 0, L"flow grid and block counts must be non-zero");
			Assert::AreEqual(pairBlocks, flow->costWeight.size(), L"the cost weights, per block");
			Assert::AreEqual(pairCells, flow->fbError.size(), L"the consistency, per cell");
			double meanWeight = 0.0;
			for (float w : flow->costWeight) meanWeight += w;
			meanWeight /= flow->costWeight.size();
			const float fbMedian = Median(flow->fbError);
			std::vector<float> fbWeights;
			Assert::IsTrue(OpticalFlowTrust::FbWeights(flow->fbError, flow->gridW, flow->gridH, NvOpticalFlow::Engine::Grid,
				MotionAhead::Flow::kBlockPx, flow->blocksX, flow->blocksY, 1.0f, fbWeights));
			double meanFb = 0.0;
			for (float w : fbWeights) meanFb += w;
			meanFb /= fbWeights.size();
			char line[260];
			std::snprintf(line, sizeof(line), "producer extras (1080p pan, half %dx%d): mean cost weight %.3f, fb error median %.3f px, mean fb weight %.3f, global (%.2f, %.2f) z %.2f; extras %.2f ms, pair %.1f ms\n",
				flow->halfW, flow->halfH, meanWeight, fbMedian, meanFb, flow->global[0][0], flow->global[0][1], flow->global[0][2],
				producer.GetStats().extrasMs, producer.GetStats().lastPairMs);
			Logger::WriteMessage(line);
			Assert::IsTrue(meanWeight > 0.9, L"a clean pan: nearly every block as sure as usual");
			Assert::IsTrue(fbMedian < 1.0f, L"the engine's two directions agree");
			Assert::IsTrue(meanFb > 0.9, L"nearly every block consistent");
			Assert::IsTrue(OpticalFlowTrust::GlobalUsable(flow->global[0]), L"the camera is clear");
			Assert::IsTrue(producer.GetStats().extrasMs < 5.0, L"the extras are cheap on the worker");

			// Coherent pair (1, 2) positive control vs incoherent scene-cut pair (4, 5) negative control.
			MotionAhead::FlowPtr flow12;
			for (int k = 0; k < 400 && !flow12; ++k)
			{
				flow12 = producer.Take(1, 2);
				if (!flow12) std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			Assert::IsTrue(static_cast<bool>(flow12) && !flow12->fbError.empty(), L"coherent pair (1, 2) computed");
			const double agreement12 = (1.05 - static_cast<double>(flow12->global[0][2])) / 1.5;
			Assert::IsTrue(OpticalFlowTrust::GlobalUsable(flow12->global[0]) && agreement12 > 0.55,
				L"coherent pair (1, 2) must report high global motion agreement");

			// Submit uncorrelated scene-cut frame 5 (independent multi-quadrant random texture) and query pair (4, 5).
			std::vector<uint8_t> cutNoise(static_cast<size_t>(BW) * BH), cutBase(static_cast<size_t>(BW) * BH);
			uint32_t cutSeed = 987654321u;
			for (uint8_t& v : cutNoise) { cutSeed = cutSeed * 1664525u + 1013904223u; v = static_cast<uint8_t>(cutSeed >> 24); }
			for (int y = 0; y < BH; ++y)
				for (int x = 0; x < BW; ++x)
				{
					int sum = 0;
					for (int k = -2; k <= 2; ++k)
						for (int j = -2; j <= 2; ++j)
							sum += cutNoise[static_cast<size_t>(ClampInt(y + k, 0, BH - 1)) * BW + ClampInt(x + j, 0, BW - 1)];
					cutBase[static_cast<size_t>(y) * BW + x] = static_cast<uint8_t>(sum / 25);
				}
			auto cutBuffer = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(W) * H * 3 / 2, static_cast<uint16_t>(512 << 6));
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					(*cutBuffer)[static_cast<size_t>(y) * W + x] =
						static_cast<uint16_t>((64 + cutBase[static_cast<size_t>(y + 16) * BW + (x + 16)] * 3) << 6);
			AnalysisLumaSource cutSource;
			cutSource.data = reinterpret_cast<const uint8_t*>(cutBuffer->data());
			cutSource.dataBytes = cutBuffer->size() * 2;
			cutSource.width = W;
			cutSource.height = H;
			cutSource.rowBytes = static_cast<size_t>(W) * 2;
			cutSource.chromaRowBytes = static_cast<size_t>(W) * 2;
			cutSource.format = AnalysisLumaFormat::P010;
			cutSource.backingOwner = cutBuffer;
			producer.Submit(5, 1, cutSource);
			MotionAhead::FlowPtr flow45;
			for (int k = 0; k < 400 && !flow45; ++k)
			{
				flow45 = producer.Take(4, 5);
				if (!flow45) std::this_thread::sleep_for(std::chrono::milliseconds(10));
				if (!flow45 && !producer.Running()) break;
			}
			Assert::IsTrue(static_cast<bool>(flow45) && !flow45->fbError.empty(), L"incoherent pair (4, 5) computed");
			std::vector<float> fbWeights45;
			Assert::IsTrue(OpticalFlowTrust::FbWeights(flow45->fbError, flow45->gridW, flow45->gridH, NvOpticalFlow::Engine::Grid,
				MotionAhead::Flow::kBlockPx, flow45->blocksX, flow45->blocksY, 1.0f, fbWeights45) && !fbWeights45.empty());
			double meanFb45 = 0.0;
			for (float w : fbWeights45) meanFb45 += w;
			meanFb45 /= fbWeights45.size();
			const double agreement45 = (1.05 - static_cast<double>(flow45->global[0][2])) / 1.5;
			Assert::IsTrue(!OpticalFlowTrust::GlobalUsable(flow45->global[0]) || agreement45 < 0.5 || meanFb45 < 0.5,
				L"negative control: incoherent scene-cut pair (4, 5) must degrade global usability/agreement or F/B consistency below 0.5");
			producer.Stop();
		}

		TEST_METHOD(ProducerComputesPairsAheadAndAdaptsToTheQueue)
		{
			// docs/VP-nvof-ahead.md (owner 2026-10-16): the producer computes each
			// consecutive pair ahead of display, keyed by source frame, under the
			// continuity generation; a pair not computed is a miss (the de-judder then
			// estimates at render time); it never waits for frames.
			if (!RequireGpu("ProducerComputesPairsAheadAndAdaptsToTheQueue", OnHardware(), "VP_TEST_GPU is not hardware"))
				return;
			CComPtr<IDXGIFactory1> factory;
			Assert::IsTrue(SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))));
			CComPtr<IDXGIAdapter1> nvidia;
			for (UINT i = 0; !nvidia; ++i)
			{
				CComPtr<IDXGIAdapter1> adapter;
				if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
				DXGI_ADAPTER_DESC1 desc{};
				adapter->GetDesc1(&desc);
				if (desc.VendorId == 0x10DE) nvidia = adapter;
			}
			if (!RequireGpu("ProducerComputesPairsAheadAndAdaptsToTheQueue", nvidia != nullptr, "no NVIDIA adapter")) return;
			CComPtr<ID3D11Device> device;
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nvidia, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
				D3D11_SDK_VERSION, &device, nullptr, nullptr)));

			// P010 frames (a 4K picture of smoothed noise) panning (dx, dy) per frame.
			const int W = 3840, H = 2160, dx = 8, dy = 4;
			std::vector<uint8_t> base(static_cast<size_t>(W + 64) * (H + 64));
			uint32_t seed = 777u;
			std::vector<uint8_t> noise(base.size());
			for (uint8_t& v : noise) { seed = seed * 1664525u + 1013904223u; v = static_cast<uint8_t>(seed >> 24); }
			const int BW = W + 64, BH = H + 64;
			for (int y = 0; y < BH; ++y)
				for (int x = 0; x < BW; ++x)
				{
					int sum = 0;
					for (int k = -2; k <= 2; ++k)
						for (int j = -2; j <= 2; ++j)
							sum += noise[static_cast<size_t>(ClampInt(y + k, 0, BH - 1)) * BW + ClampInt(x + j, 0, BW - 1)];
					base[static_cast<size_t>(y) * BW + x] = static_cast<uint8_t>(sum / 25);
				}
			auto frame = [&](int index) {
				// Content moves by (dx, dy) per frame: frame(i)(x) = base(x - i * d).
				auto buffer = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(W) * H * 3 / 2, static_cast<uint16_t>(512 << 6));
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						const int sx = ClampInt(x - index * dx + 32, 0, BW - 1), sy = ClampInt(y - index * dy + 32, 0, BH - 1);
						(*buffer)[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((64 + base[static_cast<size_t>(sy) * BW + sx] * 3) << 6);
					}
				AnalysisLumaSource source;
				source.data = reinterpret_cast<const uint8_t*>(buffer->data());
				source.dataBytes = buffer->size() * 2;
				source.width = W;
				source.height = H;
				source.rowBytes = static_cast<size_t>(W) * 2;
				source.chromaRowBytes = static_cast<size_t>(W) * 2;
				source.format = AnalysisLumaFormat::P010;
				source.backingOwner = buffer;   // the producer's worker keeps it alive
				return source;
			};
			auto median = [](std::vector<float> v) { return Median(std::move(v)); };
			auto waitFor = [](MotionAhead::Producer& producer, uint64_t from, uint64_t to) {
				for (int k = 0; k < 400; ++k)
				{
					MotionAhead::FlowPtr f = producer.Take(from, to);
					if (f) return f;
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
				}
				return MotionAhead::FlowPtr();
			};

			for (int quarter = 0; quarter < 2; ++quarter)
			{
				MotionAhead::Producer producer;
				ProducerStopGuard stopGuard{ producer };
				Assert::IsTrue(producer.Start(device, NvOpticalFlow::Preset::Medium), L"producer started");
				// The de-judder's engine size: the half size, or the quarter (its inner matcher at 4K).
				const int tw = quarter ? (W / 2 + 1) / 2 : W / 2, th = quarter ? (H / 2 + 1) / 2 : H / 2;
				producer.SetTargetSize(tw, th);
				// An empty queue: nothing submitted, every pair a miss, never a wait.
				Assert::IsFalse(static_cast<bool>(producer.Take(1, 2)), L"empty: a miss");
				// Frames 10..14 arrive (a partly filled queue: 10, 11, then three more).
				for (int f = 10; f <= 11; ++f) producer.Submit(static_cast<uint64_t>(f), 1, frame(f - 10));
				MotionAhead::FlowPtr first = waitFor(producer, 10, 11);
				if (!first && !producer.Running())
				{
					RequireGpu("ProducerComputesPairsAheadAndAdaptsToTheQueue", false, "engine unavailable: " + producer.Error());
					return;   // a GPU without the engine: the matcher covers everything
				}
				Assert::IsTrue(static_cast<bool>(first), L"the first pair is computed ahead");
				for (int f = 12; f <= 14; ++f) producer.Submit(static_cast<uint64_t>(f), 1, frame(f - 10));
				MotionAhead::FlowPtr later = waitFor(producer, 13, 14);
				Assert::IsTrue(static_cast<bool>(later), L"later pairs follow");
				Assert::AreEqual(tw, later->halfW, L"the de-judder's engine size");
				Assert::AreEqual(th, later->halfH);
				// The motion, in the engine's pixels (half or quarter of the source).
				const float scale = quarter ? 0.25f : 0.5f;
				std::vector<float> fx, fy, bx, by;
				const size_t cells = static_cast<size_t>(later->gridW) * later->gridH;
				Assert::IsTrue(cells > 0 && later->forward.size() >= cells * 2 && later->backward.size() >= cells * 2,
					L"flow vectors must be non-empty and match grid cell count before computing medians");
				fx.reserve(cells); fy.reserve(cells); bx.reserve(cells); by.reserve(cells);
				for (size_t c = 0; c < cells; ++c)
				{
					fx.push_back(later->forward[c * 2] / 32.0f); fy.push_back(later->forward[c * 2 + 1] / 32.0f);
					bx.push_back(later->backward[c * 2] / 32.0f); by.push_back(later->backward[c * 2 + 1] / 32.0f);
				}
				char line[200];
				const auto stats = producer.GetStats();
				std::snprintf(line, sizeof(line), "producer (%s, %dx%d): forward (%.2f, %.2f) backward (%.2f, %.2f); expected (%.2f, %.2f); last pair %.1f ms, luma %.1f ms\n",
					quarter ? "quarter" : "half", tw, th, median(fx), median(fy), median(bx), median(by), dx * scale, dy * scale, stats.lastPairMs, stats.lumaMs);
				Logger::WriteMessage(line);
				Assert::AreEqual(dx * scale, median(fx), 0.5f, L"forward x");
				Assert::AreEqual(dy * scale, median(fy), 0.5f, L"forward y");
				Assert::AreEqual(-dx * scale, median(bx), 0.5f, L"backward x");
				Assert::AreEqual(-dy * scale, median(by), 0.5f, L"backward y");
				// A pair not computed (frames not consecutive in the chain) is a miss.
				Assert::IsFalse(static_cast<bool>(producer.Take(10, 14)), L"not a computed pair: a miss");
				// A discontinuity (new generation) clears the store and the chain.
				producer.Submit(20, 2, frame(0));
				producer.Submit(21, 2, frame(1));
				Assert::IsTrue(static_cast<bool>(waitFor(producer, 20, 21)), L"the new generation's pair");
				Assert::IsFalse(static_cast<bool>(producer.Take(12, 13)), L"the old generation's pairs are gone");
				// Stopping with work queued: no hang, no crash.
				for (int f = 30; f < 36; ++f) producer.Submit(static_cast<uint64_t>(f), 2, frame(f - 30));
				producer.Stop();
			}
		}
	};
}
