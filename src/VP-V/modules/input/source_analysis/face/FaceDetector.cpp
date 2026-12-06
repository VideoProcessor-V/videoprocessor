// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include "FaceDetector.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <dml_provider_factory.h>
#include <onnxruntime_c_api.h>

#include <mutex>
#include <stdexcept>

namespace FaceMask
{
	namespace
	{
		using OrtGetApiBaseFn = const OrtApiBase*(ORT_API_CALL*)();
		using DmlCreateDeviceFn = HRESULT(WINAPI*)(ID3D12Device*, DML_CREATE_DEVICE_FLAGS, REFIID, void**);
		using D3d12CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
		using CreateDxgiFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);

		template <class T> void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

		std::string Narrow(const std::wstring& w)
		{
			std::string s;
			for (wchar_t c : w) s.push_back(c < 128 ? char(c) : '?');
			return s;
		}

		const char* kHeadNames[4][3] = {
			{ "cls_8", "cls_16", "cls_32" }, { "obj_8", "obj_16", "obj_32" }, { "bbox_8", "bbox_16", "bbox_32" }, { nullptr, nullptr, nullptr } };
	}

	class Detector::Impl
	{
	public:
		HMODULE runtime = nullptr;
		HMODULE directMl = nullptr;
		HMODULE d3d12 = nullptr;
		HMODULE dxgi = nullptr;
		const OrtApi* api = nullptr;
		OrtEnv* env = nullptr;
		OrtSessionOptions* options = nullptr;
		OrtSession* session = nullptr;
		OrtMemoryInfo* memory = nullptr;
		ID3D12Device* device = nullptr;
		ID3D12CommandQueue* queue = nullptr;
		IDMLDevice* dml = nullptr;
		std::string inputName;
		std::vector<std::string> outputNames;   // in kHeadNames order: cls x3, obj x3, bbox x3
		Absence state = Absence::NoRuntime;
		std::string lastError;
		std::string deviceName;
		DetectorConfig cfg;
		std::mutex runMu;                        // guards runOptions / terminateRequested (RequestTerminate comes from another thread)
		OrtRunOptions* runOptions = nullptr;     // created on the first run; carries the terminate flag for the run in flight
		bool terminateRequested = false;         // sticky: a retiring detector never starts another full run

		~Impl()
		{
			OrtRunOptions* opts = nullptr;
			const OrtApi* localApi = nullptr;
			{
				std::lock_guard<std::mutex> lk(runMu);
				opts = runOptions;
				runOptions = nullptr;
				localApi = api;
			}
			if (localApi && opts) localApi->ReleaseRunOptions(opts);
			Close();
			{
				std::lock_guard<std::mutex> lk(runMu);
				api = nullptr;
			}
		}

		void RequestTerminate()
		{
			std::lock_guard<std::mutex> lk(runMu);
			terminateRequested = true;
			if (api && runOptions)
				if (OrtStatus* st = api->RunOptionsSetTerminate(runOptions)) api->ReleaseStatus(st);
		}

		OrtRunOptions* AcquireRunOptions()
		{
			std::lock_guard<std::mutex> lk(runMu);
			if (!runOptions)
				Check(api->CreateRunOptions(&runOptions));
			if (terminateRequested)
				Check(api->RunOptionsSetTerminate(runOptions));
			return runOptions;
		}

		void Close()
		{
			if (api)
			{
				if (session) api->ReleaseSession(session);
				if (options) api->ReleaseSessionOptions(options);
				if (memory) api->ReleaseMemoryInfo(memory);
				if (env) api->ReleaseEnv(env);
			}
			session = nullptr; options = nullptr; memory = nullptr; env = nullptr;
			SafeRelease(dml); SafeRelease(queue); SafeRelease(device);
			// The DLLs stay loaded for the process (ORT does not support unloading cleanly; the subtitle detector keeps them too).
		}

		void Check(OrtStatus* st)
		{
			if (!st) return;
			const std::string msg = api->GetErrorMessage(st);
			api->ReleaseStatus(st);
			throw std::runtime_error(msg);
		}

		// The DXGI factory, plus the D3D12 / DirectML entry points the device builders need.
		IDXGIFactory4* OpenFactory(D3d12CreateDeviceFn& createDevice, DmlCreateDeviceFn& dmlCreate)
		{
			d3d12 = d3d12 ? d3d12 : LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			dxgi = dxgi ? dxgi : LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			if (!d3d12 || !dxgi) throw std::runtime_error("d3d12.dll / dxgi.dll not found");
			createDevice = reinterpret_cast<D3d12CreateDeviceFn>(GetProcAddress(d3d12, "D3D12CreateDevice"));
			auto createFactory = reinterpret_cast<CreateDxgiFactory1Fn>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
			dmlCreate = reinterpret_cast<DmlCreateDeviceFn>(GetProcAddress(directMl, "DMLCreateDevice"));
			if (!createDevice || !createFactory || !dmlCreate) throw std::runtime_error("D3D12 / DXGI / DirectML exports unavailable");
			IDXGIFactory4* factory = nullptr;
			if (FAILED(createFactory(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&factory))))
				throw std::runtime_error("CreateDXGIFactory1 failed");
			return factory;
		}

		void MakeWarpDevice()
		{
			D3d12CreateDeviceFn createDevice = nullptr;
			DmlCreateDeviceFn dmlCreate = nullptr;
			IDXGIFactory4* factory = OpenFactory(createDevice, dmlCreate);
			IDXGIAdapter* warp = nullptr;
			const HRESULT hrW = factory->EnumWarpAdapter(__uuidof(IDXGIAdapter), reinterpret_cast<void**>(&warp));
			SafeRelease(factory);
			if (FAILED(hrW)) throw std::runtime_error("no WARP adapter");
			const HRESULT hrD = createDevice(warp, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&device));
			SafeRelease(warp);
			if (FAILED(hrD)) throw std::runtime_error("D3D12CreateDevice on WARP failed");
			BuildQueueAndDml(dmlCreate);
			deviceName = "WARP (Microsoft Basic Render Driver)";
		}

		// The D3D12 device, command queue and DirectML device on the RENDERER's adapter (cfg.adapterLuid), never another one. A software
		// adapter is only ever used when it IS the render adapter (the LUID names it). deviceName = the adapter description.
		void MakeRenderAdapterDevice()
		{
			if (cfg.adapterLuid == 0) throw std::runtime_error(kAdapterUnknownText);
			D3d12CreateDeviceFn createDevice = nullptr;
			DmlCreateDeviceFn dmlCreate = nullptr;
			IDXGIFactory4* factory = OpenFactory(createDevice, dmlCreate);
			LUID luid = {};
			luid.LowPart = static_cast<DWORD>(cfg.adapterLuid & 0xFFFFFFFFull);
			luid.HighPart = static_cast<LONG>(static_cast<int32_t>(cfg.adapterLuid >> 32));
			IDXGIAdapter1* adapter = nullptr;
			const HRESULT hrA = factory->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adapter));
			SafeRelease(factory);
			if (FAILED(hrA) || !adapter) throw std::runtime_error(kAdapterNotFoundText);
			DXGI_ADAPTER_DESC1 desc = {};
			const HRESULT hrDesc = adapter->GetDesc1(&desc);
			if (FAILED(hrDesc))
			{
				SafeRelease(adapter);
				throw std::runtime_error("render adapter description unavailable");
			}
			const std::string name = Narrow(std::wstring(desc.Description));
			const HRESULT hrD = createDevice(adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&device));
			SafeRelease(adapter);
			if (FAILED(hrD)) throw std::runtime_error("D3D12CreateDevice failed on the render adapter (" + name + ")");
			BuildQueueAndDml(dmlCreate);
			deviceName = name;
		}

		void BuildQueueAndDml(DmlCreateDeviceFn dmlCreate)
		{
			D3D12_COMMAND_QUEUE_DESC qd = {};
			qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
			if (FAILED(device->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue))))
				throw std::runtime_error("CreateCommandQueue failed");
			if (FAILED(dmlCreate(device, DML_CREATE_DEVICE_FLAG_NONE, __uuidof(IDMLDevice), reinterpret_cast<void**>(&dml))))
				throw std::runtime_error("DMLCreateDevice failed");
		}

		OrtSessionOptions* NewOptions()
		{
			OrtSessionOptions* o = nullptr;
			Check(api->CreateSessionOptions(&o));
			try
			{
				Check(api->SetSessionGraphOptimizationLevel(o, ORT_ENABLE_ALL));
				Check(api->SetIntraOpNumThreads(o, 1));   // CPU thread budget: the reference runs single-threaded
				if (cfg.backend != Backend::Cpu)
				{
					Check(api->DisableMemPattern(o));                // DirectML EP requirement
					Check(api->SetSessionExecutionMode(o, ORT_SEQUENTIAL));
				}
			}
			catch (...)
			{
				api->ReleaseSessionOptions(o);
				throw;
			}
			return o;
		}

		void ReadNames()
		{
			OrtAllocator* alloc = nullptr;
			Check(api->GetAllocatorWithDefaultOptions(&alloc));
			size_t nIn = 0, nOut = 0;
			Check(api->SessionGetInputCount(session, &nIn));
			Check(api->SessionGetOutputCount(session, &nOut));
			if (nIn != 1) throw std::runtime_error("unexpected YuNet input count");
			char* name = nullptr;
			Check(api->SessionGetInputName(session, 0, alloc, &name));
			inputName = name;
			Check(api->AllocatorFree(alloc, name));
			std::vector<std::string> have;
			for (size_t i = 0; i < nOut; ++i)
			{
				Check(api->SessionGetOutputName(session, i, alloc, &name));
				have.push_back(name);
				Check(api->AllocatorFree(alloc, name));
			}
			outputNames.clear();
			for (int k = 0; k < 3; ++k)
				for (int s = 0; s < 3; ++s)
				{
					bool found = false;
					for (const std::string& h : have)
						found = found || h == kHeadNames[k][s];
					if (!found) throw std::runtime_error(std::string("YuNet output missing: ") + kHeadNames[k][s]);
					outputNames.push_back(kHeadNames[k][s]);
				}
		}

		bool Open(const DetectorConfig& c)
		{
			Close();
			cfg = c;
			const std::wstring dir = cfg.runtimeDir.empty() ? Detector::ExeDirectory() : cfg.runtimeDir;
			const std::wstring model = cfg.modelPath.empty() ? Detector::ExeDirectory() + L"\\" + kModelFileName : cfg.modelPath;
			state = Absence::NoRuntime;
			try
			{
				if (cfg.backend != Backend::Cpu && !directMl)
				{
					// DirectML.dll first, from the same directory, so ORT binds the redistributable rather than a system copy.
					// Decoupled from !runtime so Cpu -> DirectMl re-open on the same Detector loads DirectML cleanly (Audit A-5).
					directMl = LoadLibraryExW((dir + L"\\DirectML.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
				}
				if (!runtime)
				{
					runtime = LoadLibraryExW((dir + L"\\onnxruntime.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
				}
				if (!runtime) throw std::runtime_error("onnxruntime.dll not found in " + Narrow(dir));
				auto getBase = reinterpret_cast<OrtGetApiBaseFn>(GetProcAddress(runtime, "OrtGetApiBase"));
				const OrtApiBase* base = getBase ? getBase() : nullptr;
				const OrtApi* const nextApi = base ? base->GetApi(ORT_API_VERSION) : nullptr;
				{
					std::lock_guard<std::mutex> lk(runMu);
					if (runOptions && api && api != nextApi)
					{
						api->ReleaseRunOptions(runOptions);
						runOptions = nullptr;
					}
					api = nextApi;
				}
				if (!nextApi) throw std::runtime_error("ONNX Runtime API version mismatch");
				if (cfg.backend != Backend::Cpu && !directMl) throw std::runtime_error("DirectML.dll not found in " + Narrow(dir));
				Check(api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "VpvFaceMask", &env));
				Check(api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &memory));
			}
			catch (const std::exception& e)
			{
				lastError = e.what();
				state = Absence::NoRuntime;
				Close();
				return false;
			}
			if (GetFileAttributesW(model.c_str()) == INVALID_FILE_ATTRIBUTES)
			{
				lastError = "model not found: " + Narrow(model);
				state = Absence::NoModel;
				Close();
				return false;
			}
			std::string lastTry;
			{
				OrtSessionOptions* o = nullptr;
				try
				{
					o = NewOptions();
					if (cfg.backend == Backend::DirectMl)
					{
						const OrtDmlApi* dmlApi = nullptr;
						Check(api->GetExecutionProviderApi("DML", ORT_API_VERSION, reinterpret_cast<const void**>(&dmlApi)));
						if (!dmlApi) throw std::runtime_error("OrtDmlApi unavailable");
						if (!dml) MakeRenderAdapterDevice();
						Check(dmlApi->SessionOptionsAppendExecutionProvider_DML1(o, dml, queue));
					}
					else if (cfg.backend == Backend::DirectMlWarp)
					{
						const OrtDmlApi* dmlApi = nullptr;
						Check(api->GetExecutionProviderApi("DML", ORT_API_VERSION, reinterpret_cast<const void**>(&dmlApi)));
						if (!dmlApi) throw std::runtime_error("OrtDmlApi unavailable");
						if (!dml) MakeWarpDevice();
						Check(dmlApi->SessionOptionsAppendExecutionProvider_DML1(o, dml, queue));
					}
					else
						deviceName = "cpu";
					Check(api->CreateSession(env, model.c_str(), o, &session));
					options = o;
				}
				catch (const std::exception& e)
				{
					lastTry = e.what();
					if (o) api->ReleaseSessionOptions(o);
				}
			}
			if (!session)
			{
				lastError = lastTry;
				// A model that does not parse is NoModel; a backend that cannot open is NoDevice.
				state = (lastTry.find("INVALID_PROTOBUF") != std::string::npos || lastTry.find("Load model") != std::string::npos) ? Absence::NoModel : Absence::NoDevice;
				Close();
				return false;
			}
			try
			{
				ReadNames();
			}
			catch (const std::exception& e)
			{
				lastError = e.what();
				state = Absence::NoModel;
				Close();
				return false;
			}
			state = Absence::None;
			lastError.clear();
			return true;
		}

		bool RunRaw(const ModelInput& in, RawHeads& out)
		{
			if (!session) return false;
			OrtValue* input = nullptr;
			std::vector<OrtValue*> outs(outputNames.size(), nullptr);
			bool ok = true;
			try
			{
				const int64_t shape[4] = { 1, 3, in.height, in.width };
				if (in.planes.size() != size_t(3) * size_t(in.width) * size_t(in.height))
					throw std::runtime_error("model input size mismatch");
				Check(api->CreateTensorWithDataAsOrtValue(memory, const_cast<float*>(in.planes.data()), in.planes.size() * sizeof(float),
				                                          shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &input));
				const char* inNames[1] = { inputName.c_str() };
				std::vector<const char*> outNames;
				for (const std::string& n : outputNames) outNames.push_back(n.c_str());
				Check(api->Run(session, AcquireRunOptions(), inNames, &input, 1, outNames.data(), outNames.size(), outs.data()));
				out.modelW = in.width;
				out.modelH = in.height;
				for (size_t k = 0; k < outs.size(); ++k)
				{
					OrtTensorTypeAndShapeInfo* info = nullptr;
					Check(api->GetTensorTypeAndShape(outs[k], &info));
					ONNXTensorElementDataType elemType = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
					OrtStatus* stType = api->GetTensorElementType(info, &elemType);
					size_t n = 0;
					OrtStatus* stCount = stType ? nullptr : api->GetTensorShapeElementCount(info, &n);
					api->ReleaseTensorTypeAndShapeInfo(info);
					Check(stType);
					Check(stCount);
					if (elemType != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT)
						throw std::runtime_error("unexpected YuNet output tensor element type (expected float32, got " + std::to_string(int(elemType)) + ")");
					float* data = nullptr;
					Check(api->GetTensorMutableData(outs[k], reinterpret_cast<void**>(&data)));
					if (n > 0 && !data)
						throw std::runtime_error("null YuNet output tensor buffer");
					std::vector<float>* dst = k < 3 ? &out.cls[k] : k < 6 ? &out.obj[k - 3] : &out.bbox[k - 6];
					dst->assign(data, data + n);
				}
			}
			catch (const std::exception& e)
			{
				lastError = e.what();
				ok = false;
			}
			if (input) api->ReleaseValue(input);
			for (OrtValue* v : outs)
				if (v) api->ReleaseValue(v);
			state = ok ? Absence::None : Absence::InferenceFailed;   // per run: one failed frame does not latch the session
			return ok;
		}
	};

	Detector::Detector() : impl_(new Impl) {}
	Detector::~Detector() = default;
	bool Detector::Open(const DetectorConfig& cfg) { return impl_->Open(cfg); }
	bool Detector::IsOpen() const { return impl_->session != nullptr; }
	Absence Detector::State() const { return impl_->state; }
	const std::string& Detector::LastError() const { return impl_->lastError; }
	std::string Detector::DeviceName() const { return impl_->deviceName; }
	bool Detector::RunRaw(const ModelInput& in, RawHeads& out) { return impl_->RunRaw(in, out); }
	void Detector::RequestTerminate() { impl_->RequestTerminate(); }

	bool Detector::Detect(const ModelInput& in, int srcW, int srcH, std::vector<Box>& faces, bool* truncated)
	{
		RawHeads raw;
		if (!RunRaw(in, raw))
			return false;
		if (!DecodeYuNet(raw.View(), raw.modelW, raw.modelH, impl_->cfg.decode, faces, truncated))
		{
			impl_->lastError = "YuNet head sizes do not match the input";
			impl_->state = Absence::InferenceFailed;
			return false;
		}
		MapToSource(faces, in, srcW, srcH);
		return true;
	}

	std::wstring Detector::ExeDirectory()
	{
		// Resolve the owning module (renderer DLL when hosted inside MPC/DirectShow, or EXE when
		// linked directly) rather than the host process EXE directory.
		HMODULE self = nullptr;
		if (!GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&Detector::ExeDirectory),
			&self))
		{
			self = nullptr;
		}
		std::wstring path(MAX_PATH, L'\0');
		for (;;)
		{
			const DWORD n = GetModuleFileNameW(self, &path[0], DWORD(path.size()));
			if (n == 0) return std::wstring();
			if (n < path.size()) { path.resize(n); break; }
			path.resize(path.size() * 2);
		}
		const size_t sep = path.find_last_of(L"\\/");
		return sep == std::wstring::npos ? std::wstring() : path.substr(0, sep);
	}
}
