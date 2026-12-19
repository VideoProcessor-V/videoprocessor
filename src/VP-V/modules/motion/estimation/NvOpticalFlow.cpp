// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "NvOpticalFlow.h"

#include "../../../../../3rdparty/nvidia-optical-flow/nvOpticalFlowD3D11.h"

#include <dxgi.h>

#include <VP-V/core/GpuAttribution.h>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace NvOpticalFlow
{
	namespace
	{
		struct SessionTable
		{
			std::mutex mutex;
			std::map<uint64_t, int> open[3], peak[3];
			unsigned long long violations = 0;
		};
		SessionTable& Table()
		{
			static SessionTable* table = new SessionTable();   // never destroyed: an engine may close during static teardown
			return *table;
		}
		int Index(SessionKind kind) { return kind == SessionKind::Engine ? 0 : kind == SessionKind::Hinted ? 1 : 2; }

		using CreateInstance = NV_OF_STATUS(NVOFAPI*)(uint32_t, NV_OF_D3D11_API_FUNCTION_LIST*);
		NV_OF_D3D11_API_FUNCTION_LIST* List(void* p) { return static_cast<NV_OF_D3D11_API_FUNCTION_LIST*>(p); }
	}

	uint64_t Sessions::AdapterKey(ID3D11Device* device)
	{
		if (!device)
			return kUnknownAdapterKey;
		CComPtr<IDXGIDevice> dxgiDevice;
		CComPtr<IDXGIAdapter> adapter;
		DXGI_ADAPTER_DESC desc{};
		if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
			FAILED(adapter->GetDesc(&desc)))
			return kUnknownAdapterKey;
		return (static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32) | desc.AdapterLuid.LowPart;
	}

	void Sessions::Opened(SessionKind kind, uint64_t adapter)
	{
		SessionTable& t = Table();
		std::lock_guard<std::mutex> lock(t.mutex);
		int& now = t.open[Index(kind)][adapter];
		if ((kind == SessionKind::Engine || kind == SessionKind::Camera) && now >= 1)
			++t.violations;
		++now;
		int& high = t.peak[Index(kind)][adapter];
		if (now > high)
			high = now;
	}

	void Sessions::Closed(SessionKind kind, uint64_t adapter)
	{
		SessionTable& t = Table();
		std::lock_guard<std::mutex> lock(t.mutex);
		int& now = t.open[Index(kind)][adapter];
		if (now > 0)
			--now;
	}

	int Sessions::Open(SessionKind kind, uint64_t adapter)
	{
		SessionTable& t = Table();
		std::lock_guard<std::mutex> lock(t.mutex);
		int sum = 0;
		for (const auto& entry : t.open[Index(kind)])
			if (adapter == 0 || entry.first == adapter)
				sum += entry.second;
		return sum;
	}

	int Sessions::MostOpenOnOneGpu(SessionKind kind)
	{
		SessionTable& t = Table();
		std::lock_guard<std::mutex> lock(t.mutex);
		int most = 0;
		for (const auto& entry : t.open[Index(kind)])
			if (entry.second > most)
				most = entry.second;
		return most;
	}

	int Sessions::Peak(SessionKind kind, uint64_t adapter)
	{
		SessionTable& t = Table();
		std::lock_guard<std::mutex> lock(t.mutex);
		int high = 0;
		for (const auto& entry : t.peak[Index(kind)])
			if ((adapter == 0 || entry.first == adapter) && entry.second > high)
				high = entry.second;
		return high;
	}

	unsigned long long Sessions::Violations()
	{
		SessionTable& t = Table();
		std::lock_guard<std::mutex> lock(t.mutex);
		return t.violations;
	}

	void Sessions::ResetForTest()
	{
		SessionTable& t = Table();
		std::lock_guard<std::mutex> lock(t.mutex);
		for (int i = 0; i < 3; ++i)
		{
			t.open[i].clear();
			t.peak[i].clear();
		}
		t.violations = 0;
	}

	Engine::~Engine()
	{
		Close();
		// nvofapi64.dll stays loaded for the process: unloading the driver's library
		// while its threads may still run is unsafe, and it is loaded once anyway.
		delete List(functions);
	}

	void Engine::DrainGpu()
	{
		if (!context || !queryStart)
			return;
		if (device && FAILED(device->GetDeviceRemovedReason()))
			return;
		context->End(queryStart);
		context->Flush();
		// Bounded GPU drain matching MotionAheadProducer's 10 s NVOF completion ceiling (5x WDDM 2 s TDR).
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		for (;;)
		{
			if (device && FAILED(device->GetDeviceRemovedReason()))
				break;
			const HRESULT hr = context->GetData(queryStart, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (hr != S_FALSE)
				break;
			if (std::chrono::steady_clock::now() >= deadline)
				break;
			std::this_thread::yield();
		}
	}

	void Engine::Close()
	{
		DrainGpu();
		NV_OF_D3D11_API_FUNCTION_LIST* f = List(functions);
		if (f)
			for (auto& entry : registered)
				if (entry.second.buffer)
					f->nvOFUnregisterResourceD3D11(static_cast<NvOFGPUBufferHandle>(entry.second.buffer));
		registered.clear();   // releases every CComPtr<ID3D11Texture2D> strictly AFTER nvOFUnregisterResourceD3D11
		if (f && handle)
			f->nvOFDestroy(static_cast<NvOFHandle>(handle));
		if (handle)
			Sessions::Closed(sessionKind, sessionAdapter);
		handle = nullptr;
		hintsEnabled = false;
		activeHintsMode = false;
		queryStart.Release();
	}

	void Engine::Unregister(ID3D11Texture2D* texture)
	{
		if (!texture)
			return;
		NV_OF_D3D11_API_FUNCTION_LIST* const f = List(functions);
		auto it = registered.lower_bound(NvOpticalFlow::TextureKey(texture, 0));
		if (it == registered.end() || it->first.first != texture)
			return;
		DrainGpu();
		for (; it != registered.end() && it->first.first == texture;)
		{
			if (f && it->second.buffer)
				f->nvOFUnregisterResourceD3D11(static_cast<NvOFGPUBufferHandle>(it->second.buffer));
			it = registered.erase(it);   // releases CComPtr<ID3D11Texture2D> strictly AFTER nvOFUnregisterResourceD3D11
		}
	}

	bool Engine::ReinitHintsMode(bool wantHints)
	{
		if (!handle || !device || !context || !functions)
		{
			error = "not open";
			return false;
		}
		CComPtr<ID3D11Device> dev = device;
		CComPtr<ID3D11DeviceContext> ctx = context;
		const int w = width, h = height;
		const Preset p = sessionPreset;
		const bool wantCosts = costs;
		const SessionKind kind = sessionKind;
		Close();

		NV_OF_D3D11_API_FUNCTION_LIST* f = List(functions);
		NvOFHandle h0 = nullptr;
		if (f->nvCreateOpticalFlowD3D11(dev, ctx, &h0) != NV_OF_SUCCESS || !h0)
		{
			error = "this GPU has no optical flow engine (or it is busy)";
			return false;
		}
		handle = h0;
		sessionAdapter = Sessions::AdapterKey(dev);
		sessionKind = kind;
		sessionPreset = p;
		Sessions::Opened(sessionKind, sessionAdapter);
		device = dev;
		context = ctx;
		width = w;
		height = h;
		costs = wantCosts;

		NV_OF_INIT_PARAMS init{};
		init.width = static_cast<uint32_t>(w);
		init.height = static_cast<uint32_t>(h);
		init.outGridSize = NV_OF_OUTPUT_VECTOR_GRID_SIZE_4;
		init.hintGridSize = wantHints ? NV_OF_HINT_VECTOR_GRID_SIZE_4 : NV_OF_HINT_VECTOR_GRID_SIZE_UNDEFINED;
		init.mode = NV_OF_MODE_OPTICALFLOW;
		init.perfLevel = p == Preset::Slow ? NV_OF_PERF_LEVEL_SLOW : p == Preset::Fast ? NV_OF_PERF_LEVEL_FAST :
			NV_OF_PERF_LEVEL_MEDIUM;
		init.enableExternalHints = wantHints ? NV_OF_TRUE : NV_OF_FALSE;
		init.enableOutputCost = wantCosts ? NV_OF_TRUE : NV_OF_FALSE;
		init.predDirection = NV_OF_PRED_DIRECTION_BOTH;
		init.inputBufferFormat = NV_OF_BUFFER_FORMAT_GRAYSCALE8;
		const NV_OF_STATUS status = f->nvOFInit(static_cast<NvOFHandle>(handle), &init);
		if (status != NV_OF_SUCCESS)
		{
			char text[256] = {};
			uint32_t size = sizeof(text);
			f->nvOFGetLastError(static_cast<NvOFHandle>(handle), text, &size);
			error = std::string(wantHints ? "optical flow (external hints) init failed: " : "optical flow init failed: ") + text;
			Close();
			return false;
		}
		hintsEnabled = true;
		activeHintsMode = wantHints;
		D3D11_QUERY_DESC q{};
		q.Query = D3D11_QUERY_EVENT;
		queryStart.Release();
		if (FAILED(device->CreateQuery(&q, &queryStart)) || !queryStart)
		{
			error = "cannot create optical flow synchronization query";
			Close();
			return false;
		}
		return true;
	}

	bool Engine::Open(ID3D11Device* deviceIn, ID3D11DeviceContext* contextIn, int w, int h, Preset preset, bool wantCosts, SessionKind kind,
		bool externalHints)
	{
		Close();
		error.clear();
		if (!deviceIn || !contextIn || w <= 0 || h <= 0)
		{
			error = "no device or size";
			return false;
		}
		if (!module)
		{
			module = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			if (!module)
			{
				error = "nvofapi64.dll not found (no NVIDIA driver with the optical flow engine)";
				return false;
			}
		}
		if (!functions)
		{
			const auto create = reinterpret_cast<CreateInstance>(
				GetProcAddress(static_cast<HMODULE>(module), "NvOFAPICreateInstanceD3D11"));
			auto list = std::make_unique<NV_OF_D3D11_API_FUNCTION_LIST>();
			*list = {};
			if (!create || create(NV_OF_API_VERSION, list.get()) != NV_OF_SUCCESS)
			{
				error = "the driver's optical flow interface is older than API 5.0";
				return false;
			}
			functions = list.release();
		}
		NV_OF_D3D11_API_FUNCTION_LIST* f = List(functions);
		NvOFHandle h0 = nullptr;
		if (f->nvCreateOpticalFlowD3D11(deviceIn, contextIn, &h0) != NV_OF_SUCCESS || !h0)
		{
			error = "this GPU has no optical flow engine (or it is busy)";
			return false;
		}
		handle = h0;
		sessionAdapter = Sessions::AdapterKey(deviceIn);
		sessionKind = kind;
		sessionPreset = preset;
		Sessions::Opened(sessionKind, sessionAdapter);   // SK-MV: the one-engine guard counts the open session (P-NVOF-SPLIT: Engine or Camera)
		int hwW = w, hwH = h;
		if (f->nvOFGetCaps)
		{
			uint32_t minW = 0, minH = 0, capSize = 1;
			if (f->nvOFGetCaps(h0, NV_OF_CAPS_WIDTH_MIN, &minW, &capSize) == NV_OF_SUCCESS &&
			    minW > 0 && hwW < static_cast<int>(minW))
				hwW = static_cast<int>(minW);
			capSize = 1;
			if (f->nvOFGetCaps(h0, NV_OF_CAPS_HEIGHT_MIN, &minH, &capSize) == NV_OF_SUCCESS &&
			    minH > 0 && hwH < static_cast<int>(minH))
				hwH = static_cast<int>(minH);
		}
		if (hwW != w || hwH != h)
		{
			hwW = ((hwW + Grid - 1) / Grid) * Grid;
			hwH = ((hwH + Grid - 1) / Grid) * Grid;
		}
		device = deviceIn;
		context = contextIn;
		width = hwW;
		height = hwH;
		costs = wantCosts;
		hintsEnabled = false;
		activeHintsMode = false;
		if (externalHints)
		{
			// The hint capability is checked first so a refusal carries its own words (the caller opens again without hints).
			uint32_t hintCap = 0, capSize = 1;
			if (!f->nvOFGetCaps || f->nvOFGetCaps(h0, NV_OF_CAPS_SUPPORT_HINT_WITH_OF_MODE, &hintCap, &capSize) != NV_OF_SUCCESS || hintCap == 0)
			{
				error = "this driver / GPU does not support external hints for optical flow";
				Close();
				return false;
			}
		}
		NV_OF_INIT_PARAMS init{};
		init.width = static_cast<uint32_t>(width);
		init.height = static_cast<uint32_t>(height);
		init.outGridSize = NV_OF_OUTPUT_VECTOR_GRID_SIZE_4;
		init.hintGridSize = externalHints ? NV_OF_HINT_VECTOR_GRID_SIZE_4 : NV_OF_HINT_VECTOR_GRID_SIZE_UNDEFINED;   // hintGridSize >= outGridSize
		init.mode = NV_OF_MODE_OPTICALFLOW;
		init.perfLevel = preset == Preset::Slow ? NV_OF_PERF_LEVEL_SLOW : preset == Preset::Fast ? NV_OF_PERF_LEVEL_FAST :
			NV_OF_PERF_LEVEL_MEDIUM;
		init.enableExternalHints = externalHints ? NV_OF_TRUE : NV_OF_FALSE;
		init.enableOutputCost = wantCosts ? NV_OF_TRUE : NV_OF_FALSE;
		init.predDirection = NV_OF_PRED_DIRECTION_BOTH;
		init.inputBufferFormat = NV_OF_BUFFER_FORMAT_GRAYSCALE8;
		const NV_OF_STATUS status = f->nvOFInit(static_cast<NvOFHandle>(handle), &init);
		if (status != NV_OF_SUCCESS)
		{
			char text[256] = {};
			uint32_t size = sizeof(text);
			f->nvOFGetLastError(static_cast<NvOFHandle>(handle), text, &size);
			error = std::string(externalHints ? "optical flow (external hints) init failed: " : "optical flow init failed: ") + text;
			Close();
			return false;
		}
		hintsEnabled = externalHints;
		activeHintsMode = externalHints;
		D3D11_QUERY_DESC q{};
		q.Query = D3D11_QUERY_EVENT;
		queryStart.Release();
		if (FAILED(device->CreateQuery(&q, &queryStart)) || !queryStart)
		{
			error = "cannot create optical flow synchronization query";
			Close();
			return false;
		}
		return true;
	}

	void* Engine::Registered(ID3D11Texture2D* texture)
	{
		// MOA-7: keyed by (pointer, texture generation). A different generation at a cached address is a recreated texture: the
		// old registration names a dead/re-tagged resource, so drain GPU once, unregister it, release its COM ref, and register afresh.
		const NvOpticalFlow::TextureKey key(texture, NvOpticalFlow::TextureGeneration(texture));
		auto it = registered.find(key);
		if (it != registered.end())
			return it->second.buffer;
		NV_OF_D3D11_API_FUNCTION_LIST* const f = List(functions);
		auto stale = registered.lower_bound(NvOpticalFlow::TextureKey(texture, 0));
		if (stale != registered.end() && stale->first.first == texture)
		{
			DrainGpu();
			for (; stale != registered.end() && stale->first.first == texture;)
			{
				if (f && stale->second.buffer)
					f->nvOFUnregisterResourceD3D11(static_cast<NvOFGPUBufferHandle>(stale->second.buffer));
				stale = registered.erase(stale);   // releases CComPtr<ID3D11Texture2D> strictly AFTER nvOFUnregisterResourceD3D11
			}
		}
		if (!texture || !handle)
			return nullptr;
		NvOFGPUBufferHandle buffer = nullptr;
		if (f->nvOFRegisterResourceD3D11(static_cast<NvOFHandle>(handle), texture, &buffer) != NV_OF_SUCCESS)
			return nullptr;
		++registrations;
		RegisteredResource entry;
		entry.buffer = buffer;
		entry.texture = texture;
		registered[key] = std::move(entry);
		return buffer;
	}

	bool Engine::Run(ID3D11Texture2D* from, ID3D11Texture2D* to, ID3D11Texture2D* forward, ID3D11Texture2D* backward,
		ID3D11Texture2D* forwardCost, ID3D11Texture2D* backwardCost, Result* result, bool continuous, ID3D11Texture2D* hint)
	{
		if (!handle)
		{
			error = "not open";
			return false;
		}
		if (hint && !hintsEnabled)
		{
			error = "this session was opened without external hints";
			return false;
		}
		// NVIDIA NVOF 5.0 D3D11 returns NV_OF_ERR_INVALID_PTR when nvOFExecute receives externalHints == nullptr
		// on a session initialized with enableExternalHints = NV_OF_TRUE. Switch the single session's driver init
		// mode transparently without fabricating a zero-hint buffer (which would bias flow toward (0,0)).
		const bool wantHints = (hint != nullptr);
		if (hintsEnabled && activeHintsMode != wantHints)
		{
			if (!ReinitHintsMode(wantHints))
				return false;
		}
		void* in = Registered(from);
		void* ref = Registered(to);
		void* fwd = Registered(forward);
		void* bwd = Registered(backward);
		void* cost = costs && forwardCost ? Registered(forwardCost) : nullptr;
		void* bwdCost = costs && backwardCost ? Registered(backwardCost) : nullptr;
		void* hints = hint ? Registered(hint) : nullptr;
		if (!in || !ref || !fwd || !bwd || (costs && (!cost || !bwdCost)) || (hint && !hints))
		{
			error = "a texture was not accepted by the optical flow engine";
			return false;
		}
		NV_OF_EXECUTE_INPUT_PARAMS input{};
		input.inputFrame = static_cast<NvOFGPUBufferHandle>(in);
		input.referenceFrame = static_cast<NvOFGPUBufferHandle>(ref);
		input.externalHints = static_cast<NvOFGPUBufferHandle>(hints);   // null without a hint: the SDK's optional input
		input.disableTemporalHints = continuous ? NV_OF_FALSE : NV_OF_TRUE;
		NV_OF_EXECUTE_OUTPUT_PARAMS output{};
		output.outputBuffer = static_cast<NvOFGPUBufferHandle>(fwd);
		output.bwdOutputBuffer = static_cast<NvOFGPUBufferHandle>(bwd);
		output.outputCostBuffer = static_cast<NvOFGPUBufferHandle>(cost);
		output.bwdOutputCostBuffer = static_cast<NvOFGPUBufferHandle>(bwdCost);
		// Timed (tests, the self-check): the GPU idle first, then the wall
		// time to the engine's completion (it runs beside the graphics queue,
		// so graphics timestamps would not see it).
		const bool timed = result && queryStart;
		LARGE_INTEGER t0{}, t1{}, frequency{};
		if (timed)
		{
			context->End(queryStart);
			context->Flush();
			const auto waitStart = std::chrono::steady_clock::now();
			for (;;)
			{
				const HRESULT qhr = context->GetData(queryStart, nullptr, 0, 0);
				if (qhr == S_OK)
					break;
				if (FAILED(qhr) || (device && FAILED(device->GetDeviceRemovedReason())) || std::chrono::steady_clock::now() - waitStart > std::chrono::seconds(10))
				{
					error = "optical flow start query timed out or device lost";
					return false;
				}
				std::this_thread::yield();
			}
			QueryPerformanceFrequency(&frequency);
			QueryPerformanceCounter(&t0);
		}
		const NV_OF_STATUS status = List(functions)->nvOFExecute(static_cast<NvOFHandle>(handle), &input, &output);
		GpuAttribution::NoteExternal("nvof execute", "motion_engine_nvof");   // compute-once detector 3: NVOF pass
		if (status != NV_OF_SUCCESS)
		{
			char text[256] = {};
			uint32_t size = sizeof(text);
			List(functions)->nvOFGetLastError(static_cast<NvOFHandle>(handle), text, &size);
			error = std::string("optical flow failed: ") + text;
			return false;
		}
		if (timed)
		{
			context->End(queryStart);
			context->Flush();
			const auto waitEnd = std::chrono::steady_clock::now();
			for (;;)
			{
				const HRESULT qhr = context->GetData(queryStart, nullptr, 0, 0);
				if (qhr == S_OK)
					break;
				if (FAILED(qhr) || (device && FAILED(device->GetDeviceRemovedReason())) || std::chrono::steady_clock::now() - waitEnd > std::chrono::seconds(10))
				{
					error = "optical flow end query timed out or device lost";
					return false;
				}
				std::this_thread::yield();
			}
			QueryPerformanceCounter(&t1);
			result->gpuMs = frequency.QuadPart > 0 ?
				static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart) : 0.0;
			if (result->gpuMs > 0.0)
				GpuAttribution::NoteExternalTimed("nvof execute (wall)", "motion_engine_nvof",
					static_cast<uint64_t>(result->gpuMs * 1e6 + 0.5));
		}
		return true;
	}

	bool ReadStagingRows(ID3D11DeviceContext* context, ID3D11Texture2D* staging, int rows, size_t rowBytes, uint8_t* dst, HRESULT& hr)
	{
		hr = E_POINTER;
		if (!context || !staging || !dst || rows <= 0 || rowBytes == 0)
			return false;
		D3D11_MAPPED_SUBRESOURCE map{};
		hr = context->Map(staging, 0, D3D11_MAP_READ, 0, &map);
		if (FAILED(hr) || !map.pData)
		{
			if (SUCCEEDED(hr))
			{
				context->Unmap(staging, 0);
				hr = E_FAIL;
			}
			return false;
		}
		for (int y = 0; y < rows; ++y)
			std::memcpy(dst + static_cast<size_t>(y) * rowBytes, static_cast<const uint8_t*>(map.pData) + static_cast<size_t>(y) * map.RowPitch, rowBytes);
		context->Unmap(staging, 0);
		return true;
	}
}
