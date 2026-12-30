// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Scene camera (CAMERA-BUILD-SPEC-2, Step 1): verbatim D3D11_1 compute port of card.cpp + card.hlsl.
// Preserves exact shader compilation flags (cs_5_0, O3 | IEEE_STRICTNESS), buffer layouts, texture formats,
// constant-buffer layout, sampler state, and dispatch order while separating FIT (steps 0..5) and
// CORRECTION (steps 6..9) cleanly behind an internal CorrectionMode switch.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <VP-V/modules/motion/estimation/scene_camera/CardCameraRunner.h>
#include <VP-V/modules/motion/estimation/scene_camera/CardCameraShaderSource.h>

#include <VP-V/core/VramUsers.h>

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <utility>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace VpSceneCamera
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		constexpr uint32_t kNvidiaVendorId = 0x10DEu;

		enum ShaderId : int
		{
			kMeans = 0,
			kLocal,
			kHold,
			kCarry,
			kClear,
			kNeigh,
			kDense,
			kRows,
			kList,
			kTries,
			kBest,
			kFitSum,
			kFitSolve,
			kUse,
			kShSum,
			kRed,
			kShSolve,
			kStruct,
			kCosts,
			kMeas,
			kPast,
			kLev0,
			kLev,
			kRing,
			kGlob,
			kGlobEnd,
			kPrior,
			kFinal,
			kThrough,
			kEndPair,
			kBlurX,
			kBlurY,
			kSlope,
			kShaderCountInternal
		};
		static_assert(kShaderCountInternal == kShaderCount, "shader enum count mismatch");

		const char* const kEntryNames[kShaderCount] = {
			"Means",
			"Local",
			"Hold",
			"Carry",
			"Clear",
			"Neigh",
			"Dense",
			"Rows",
			"List",
			"Tries",
			"Best",
			"FitSum",
			"FitSolve",
			"Use",
			"ShSum",
			"Red",
			"ShSolve",
			"Struct",
			"Costs",
			"Meas",
			"Past",
			"Lev0",
			"Lev",
			"Ring",
			"Glob",
			"GlobEnd",
			"Prior",
			"Final",
			"Through",
			"EndPair",
			"BlurX",
			"BlurY",
			"Slope"
		};

		// Exact 16 structured buffer strides and element counts from card.cpp:32.
		constexpr int kNumBuffers = 16;
		constexpr int kBufStrides[kNumBuffers] = {
			16, 16, 16, 4, 4, 4, 16, 4, 16, 16, 16, 16, 16, 16, 16, 16
		};
		constexpr int kBufCounts[kNumBuffers] = {
			kNvofCellCount * 5,
			kBlockCount * 2,
			kBlockCount * 5,
			kBlockCount * 2,
			kBlockCount * 3 + 200,
			kCameraStateFloats,
			258,
			2090 * 64,
			kBlockCount,
			kBlockCount,
			kBlockCount,
			kBlockCount * 2,
			kBlockCount * 10,
			kBlockCount * 15,
			kBlockCount,
			kBlockCount * 5
		};

		constexpr int kNumSrvSlots = 8;  // t0..t7
		constexpr int kNumUavSlots = 18; // u0..u17 (requires D3D_FEATURE_LEVEL_11_1)

		std::string FormatHr(const char* what, HRESULT hr)
		{
			char buf[160] = {};
			std::snprintf(buf, sizeof(buf), "%s (HRESULT 0x%08lX)", what, static_cast<unsigned long>(hr));
			return std::string(buf);
		}

		// Process-wide cache of compiled CS 5.0 blobs (D3DCompile is deterministic and device-independent).
		struct CompiledBlobCache
		{
			std::mutex mutex;
			bool ok = false;
			ComPtr<ID3DBlob> blobs[kShaderCount];
		};

		CompiledBlobCache& SharedBlobCache()
		{
			static CompiledBlobCache cache;
			return cache;
		}

		bool EnsureCompiledBlobs(std::string& outError)
		{
			CompiledBlobCache& cache = SharedBlobCache();
			std::lock_guard<std::mutex> lock(cache.mutex);
			if (cache.ok)
				return true;

#if (defined(_MSVC_LANG) && _MSVC_LANG >= 201703L) || (__cplusplus >= 201703L)
			const std::string_view srcView = CardCameraHlslSource();
			const char* const srcData = srcView.data();
			const std::size_t srcSize = srcView.size();
#else
			const char* const srcData = CardCameraHlslData();
			const std::size_t srcSize = CardCameraHlslSize();
#endif
			ComPtr<ID3DBlob> compiled[kShaderCount];
			for (int i = 0; i < kShaderCount; ++i)
			{
				ComPtr<ID3DBlob> err;
				const HRESULT hr = D3DCompile(
					srcData,
					srcSize,
					"card",
					nullptr,
					nullptr,
					kEntryNames[i],
					"cs_5_0",
					D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS,
					0,
					&compiled[i],
					&err);
				if (FAILED(hr))
				{
					outError = FormatHr(std::string("D3DCompile failed for ").append(kEntryNames[i]).c_str(), hr);
					if (err && err->GetBufferPointer() && err->GetBufferSize() > 0)
					{
						outError += ": ";
						outError.append(static_cast<const char*>(err->GetBufferPointer()), err->GetBufferSize());
					}
					return false;
				}
			}

			for (int i = 0; i < kShaderCount; ++i)
				cache.blobs[i] = std::move(compiled[i]);
			cache.ok = true;
			return true;
		}

		struct Tex2D
		{
			ComPtr<ID3D11Texture2D> t;
			ComPtr<ID3D11ShaderResourceView> s;
			ComPtr<ID3D11UnorderedAccessView> u;
			uint64_t bytes = 0;
		};

		struct StructBuf
		{
			ComPtr<ID3D11Buffer> b;
			ComPtr<ID3D11UnorderedAccessView> u;
			uint32_t bytes = 0;
		};

		void UnbindComputeState(ID3D11DeviceContext* ctx) noexcept
		{
			if (!ctx)
				return;
			ID3D11ShaderResourceView* nullSrvs[kNumSrvSlots] = {};
			ID3D11UnorderedAccessView* nullUavs[kNumUavSlots] = {};
			ID3D11Buffer* nullCbs[1] = {};
			ID3D11SamplerState* nullSamplers[1] = {};
			ctx->CSSetShader(nullptr, nullptr, 0);
			ctx->CSSetShaderResources(0, static_cast<UINT>(kNumSrvSlots), nullSrvs);
			ctx->CSSetUnorderedAccessViews(0, static_cast<UINT>(kNumUavSlots), nullUavs, nullptr);
			ctx->CSSetConstantBuffers(0, 1, nullCbs);
			ctx->CSSetSamplers(0, 1, nullSamplers);
		}

		struct ComputeStateScopeGuard
		{
			ID3D11DeviceContext* ctx = nullptr;
			explicit ComputeStateScopeGuard(ID3D11DeviceContext* c) noexcept : ctx(c) {}
			~ComputeStateScopeGuard() { UnbindComputeState(ctx); }
			ComputeStateScopeGuard(const ComputeStateScopeGuard&) = delete;
			ComputeStateScopeGuard& operator=(const ComputeStateScopeGuard&) = delete;
		};

		const std::string& MovedFromError() noexcept
		{
			static const std::string kErr = "CardCameraRunner instance was moved from";
			return kErr;
		}
	} // namespace

	struct CardCameraRunner::Impl
	{
		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11DeviceContext> ctx;
		ComPtr<ID3D11ComputeShader> shaders[kShaderCount];
		StructBuf bufs[kNumBuffers];
		ID3D11UnorderedAccessView* uavTable[kNumBuffers] = {};
		Tex2D pic[kRingSlots];
		Tex2D soft[kRingSlots];
		Tex2D sl[kRingSlots];
		Tex2D tmp;
		ComPtr<ID3D11SamplerState> sampler;
		ComPtr<ID3D11Buffer> cb;
		ComPtr<ID3D11Buffer> stagingHs;
		ComPtr<ID3D11Buffer> stagingOut;

		CardCameraCB cbData{};
		int lastResetPair = -1;
		bool hasPrev = false;
		bool lastOk = false;
		FitResult lastFit{};
		bool ready = false;
		uint64_t allocatedBytes = 0;
		bool vramDeclared = false;
		std::string lastError;

		~Impl()
		{
			ReleaseResources();
		}

		void WithdrawVram()
		{
			if (vramDeclared)
			{
				VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserCameraModel);
				vramDeclared = false;
			}
		}

		void ReleaseResources()
		{
			WithdrawVram();
			for (int i = 0; i < kShaderCount; ++i)
				shaders[i].Reset();
			for (int i = 0; i < kNumBuffers; ++i)
			{
				bufs[i] = StructBuf{};
				uavTable[i] = nullptr;
			}
			for (int i = 0; i < kRingSlots; ++i)
			{
				pic[i] = Tex2D{};
				soft[i] = Tex2D{};
				sl[i] = Tex2D{};
			}
			tmp = Tex2D{};
			sampler.Reset();
			cb.Reset();
			stagingHs.Reset();
			stagingOut.Reset();
			ctx.Reset();
			device.Reset();
			cbData = CardCameraCB{};
			lastResetPair = -1;
			hasPrev = false;
			lastOk = false;
			lastFit = FitResult{};
			ready = false;
			allocatedBytes = 0;
		}

		bool CreateTex(int w, int h, DXGI_FORMAT fmt, UINT bytesPerTexel, const void* zeroInit, Tex2D& out, const char* label)
		{
			D3D11_TEXTURE2D_DESC d{};
			d.Width = static_cast<UINT>(w);
			d.Height = static_cast<UINT>(h);
			d.MipLevels = 1;
			d.ArraySize = 1;
			d.Format = fmt;
			d.SampleDesc.Count = 1;
			d.SampleDesc.Quality = 0;
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			d.CPUAccessFlags = 0;
			d.MiscFlags = 0;

			D3D11_SUBRESOURCE_DATA initData{};
			initData.pSysMem = zeroInit;
			initData.SysMemPitch = static_cast<UINT>(w) * bytesPerTexel;
			initData.SysMemSlicePitch = 0;

			HRESULT hr = device->CreateTexture2D(&d, zeroInit ? &initData : nullptr, &out.t);
			if (FAILED(hr))
			{
				lastError = FormatHr(std::string("CreateTexture2D failed for ").append(label).c_str(), hr);
				return false;
			}
			hr = device->CreateShaderResourceView(out.t.Get(), nullptr, &out.s);
			if (FAILED(hr))
			{
				lastError = FormatHr(std::string("CreateShaderResourceView failed for ").append(label).c_str(), hr);
				return false;
			}
			hr = device->CreateUnorderedAccessView(out.t.Get(), nullptr, &out.u);
			if (FAILED(hr))
			{
				lastError = FormatHr(std::string("CreateUnorderedAccessView failed for ").append(label).c_str(), hr);
				return false;
			}
			out.bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * static_cast<uint64_t>(bytesPerTexel);
			return true;
		}

		bool CreateStructuredBuf(int count, int stride, const void* zeroInit, StructBuf& out, const char* label)
		{
			const uint32_t byteWidth = static_cast<uint32_t>(count) * static_cast<uint32_t>(stride);
			D3D11_BUFFER_DESC d{};
			d.ByteWidth = byteWidth;
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			d.CPUAccessFlags = 0;
			d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			d.StructureByteStride = static_cast<UINT>(stride);

			D3D11_SUBRESOURCE_DATA initData{};
			initData.pSysMem = zeroInit;
			initData.SysMemPitch = 0;
			initData.SysMemSlicePitch = 0;

			HRESULT hr = device->CreateBuffer(&d, zeroInit ? &initData : nullptr, &out.b);
			if (FAILED(hr))
			{
				lastError = FormatHr(std::string("CreateBuffer failed for ").append(label).c_str(), hr);
				return false;
			}
			hr = device->CreateUnorderedAccessView(out.b.Get(), nullptr, &out.u);
			if (FAILED(hr))
			{
				lastError = FormatHr(std::string("CreateUnorderedAccessView failed for ").append(label).c_str(), hr);
				return false;
			}
			out.bytes = byteWidth;
			return true;
		}

		bool DispatchPass(ShaderId id, int groupsX, int groupsY = 1, int p0 = 0, int p1 = 0)
		{
			cbData.P0 = p0;
			cbData.P1 = p1;
			D3D11_MAPPED_SUBRESOURCE mapped{};
			const HRESULT hr = ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
			if (FAILED(hr))
			{
				lastError = FormatHr(std::string("Map(CB) failed before ").append(kEntryNames[id]).c_str(), hr);
				return false;
			}
			std::memcpy(mapped.pData, &cbData, sizeof(cbData));
			ctx->Unmap(cb.Get(), 0);
			ctx->CSSetShader(shaders[id].Get(), nullptr, 0);
			ctx->Dispatch(static_cast<UINT>(groupsX), static_cast<UINT>(groupsY), 1u);
			return true;
		}

		bool DispatchRed(int groupsX, int groupsY)
		{
			return DispatchPass(kRed, 1, groupsY, groupsX, 0)
				&& DispatchPass(kRed, 1, 1, groupsY, 2048);
		}

		bool DispatchConv(const Tex2D& src, const Tex2D& dst, ShaderId id, UINT uavSlot)
		{
			ID3D11ShaderResourceView* nullSrv = nullptr;
			ID3D11UnorderedAccessView* nullUav = nullptr;
			ID3D11ShaderResourceView* srcSrv = src.s.Get();
			ID3D11UnorderedAccessView* dstUav = dst.u.Get();
			ctx->CSSetShaderResources(6, 1, &nullSrv);
			ctx->CSSetUnorderedAccessViews(uavSlot, 1, &dstUav, nullptr);
			ctx->CSSetShaderResources(6, 1, &srcSrv);
			const bool ok = DispatchPass(id, 120, 68, 0, 0);
			ctx->CSSetUnorderedAccessViews(uavSlot, 1, &nullUav, nullptr);
			ctx->CSSetShaderResources(6, 1, &nullSrv);
			return ok;
		}

		void BindPairResources(int pairIndex, int lag) noexcept
		{
			const int a = pairIndex % kRingSlots;
			const int q = (pairIndex + 1) % kRingSlots;
			const int s0 = ((pairIndex + 1 - lag) % kRingSlots + kRingSlots) % kRingSlots;
			ID3D11Buffer* cbs[1] = { cb.Get() };
			ID3D11SamplerState* samplers[1] = { sampler.Get() };
			ID3D11ShaderResourceView* srvs[6] = {
				pic[a].s.Get(),
				pic[q].s.Get(),
				soft[s0].s.Get(),
				soft[q].s.Get(),
				sl[q].s.Get(),
				sl[a].s.Get()
			};
			ctx->CSSetConstantBuffers(0, 1, cbs);
			ctx->CSSetSamplers(0, 1, samplers);
			ctx->CSSetUnorderedAccessViews(0, static_cast<UINT>(kNumBuffers), uavTable, nullptr);
			ctx->CSSetShaderResources(0, 6, srvs);
		}
	};

	bool CreateNvidiaD3D11_1Device(
		ID3D11Device** outDevice,
		ID3D11DeviceContext** outContext,
		std::string* outError)
	{
		if (outDevice)
			*outDevice = nullptr;
		if (outContext)
			*outContext = nullptr;
		if (!outDevice || !outContext)
		{
			if (outError)
				*outError = "CreateNvidiaD3D11_1Device: null output pointer";
			return false;
		}

		ComPtr<IDXGIFactory1> factory;
		HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
		if (FAILED(hr))
		{
			if (outError)
				*outError = FormatHr("CreateDXGIFactory1 failed", hr);
			return false;
		}

		ComPtr<IDXGIAdapter1> chosen;
		for (UINT idx = 0;; ++idx)
		{
			ComPtr<IDXGIAdapter1> adapter;
			hr = factory->EnumAdapters1(idx, &adapter);
			if (hr == DXGI_ERROR_NOT_FOUND)
				break;
			if (FAILED(hr))
			{
				if (outError)
					*outError = FormatHr("IDXGIFactory1::EnumAdapters1 failed", hr);
				return false;
			}
			DXGI_ADAPTER_DESC1 desc{};
			hr = adapter->GetDesc1(&desc);
			if (SUCCEEDED(hr) && desc.VendorId == kNvidiaVendorId)
			{
				chosen = std::move(adapter);
				break;
			}
		}

		if (!chosen)
		{
			if (outError)
				*outError = "no NVIDIA DXGI adapter (VendorId 0x10DE) found";
			return false;
		}

		const D3D_FEATURE_LEVEL reqLevel = D3D_FEATURE_LEVEL_11_1;
		D3D_FEATURE_LEVEL gotLevel = D3D_FEATURE_LEVEL_11_0;
		ComPtr<ID3D11Device> dev;
		ComPtr<ID3D11DeviceContext> ctx;
		hr = D3D11CreateDevice(
			chosen.Get(),
			D3D_DRIVER_TYPE_UNKNOWN,
			nullptr,
			0,
			&reqLevel,
			1,
			D3D11_SDK_VERSION,
			&dev,
			&gotLevel,
			&ctx);
		if (FAILED(hr))
		{
			if (outError)
				*outError = FormatHr("D3D11CreateDevice(FL 11_1) failed on NVIDIA adapter", hr);
			return false;
		}
		if (gotLevel < D3D_FEATURE_LEVEL_11_1)
		{
			if (outError)
				*outError = "NVIDIA adapter returned D3D feature level below 11_1";
			return false;
		}

		*outDevice = dev.Detach();
		*outContext = ctx.Detach();
		return true;
	}

	CardCameraRunner::CardCameraRunner()
		: m_impl(std::make_unique<Impl>())
	{
	}

	CardCameraRunner::~CardCameraRunner() = default;
	CardCameraRunner::CardCameraRunner(CardCameraRunner&&) noexcept = default;
	CardCameraRunner& CardCameraRunner::operator=(CardCameraRunner&&) noexcept = default;

	bool CardCameraRunner::Init(ID3D11Device* device, ID3D11DeviceContext* context)
	{
		if (!m_impl)
			m_impl = std::make_unique<Impl>();

		Impl& im = *m_impl;
		im.ReleaseResources();
		im.lastError.clear();

		if (!device || !context)
		{
			im.lastError = "Init requires non-null ID3D11Device and ID3D11DeviceContext";
			return false;
		}

		const D3D_FEATURE_LEVEL fl = device->GetFeatureLevel();
		if (fl < D3D_FEATURE_LEVEL_11_1)
		{
			im.lastError = "D3D11 feature level below 11_1 (card.hlsl requires 18 UAV slots)";
			return false;
		}

		if (!EnsureCompiledBlobs(im.lastError))
			return false;

		im.device = device;
		im.ctx = context;

		{
			CompiledBlobCache& cache = SharedBlobCache();
			std::lock_guard<std::mutex> lock(cache.mutex);
			for (int i = 0; i < kShaderCount; ++i)
			{
				const HRESULT hr = device->CreateComputeShader(
					cache.blobs[i]->GetBufferPointer(),
					cache.blobs[i]->GetBufferSize(),
					nullptr,
					&im.shaders[i]);
				if (FAILED(hr))
				{
					im.lastError = FormatHr(std::string("CreateComputeShader failed for ").append(kEntryNames[i]).c_str(), hr);
					im.ReleaseResources();
					return false;
				}
			}
		}

		// Zero-initialization backing block large enough for the largest buffer (B[0] = 2,592,000 bytes)
		// and largest texture (sl[i] = 2,073,600 bytes), guaranteeing deterministic all-zero initial GPU state.
		uint32_t maxInitBytes = static_cast<uint32_t>(kHalfWidth) * static_cast<uint32_t>(kHalfHeight) * 4u;
		for (int i = 0; i < kNumBuffers; ++i)
		{
			const uint32_t bytes = static_cast<uint32_t>(kBufCounts[i]) * static_cast<uint32_t>(kBufStrides[i]);
			if (bytes > maxInitBytes)
				maxInitBytes = bytes;
		}
		const std::vector<uint32_t> zeroWords((maxInitBytes + 3u) / 4u, 0u);

		uint64_t totalBytes = 0;
		for (int i = 0; i < kNumBuffers; ++i)
		{
			char label[16] = {};
			std::snprintf(label, sizeof(label), "B[%d]", i);
			if (!im.CreateStructuredBuf(kBufCounts[i], kBufStrides[i], zeroWords.data(), im.bufs[i], label))
			{
				im.ReleaseResources();
				return false;
			}
			im.uavTable[i] = im.bufs[i].u.Get();
			totalBytes += im.bufs[i].bytes;
		}

		// PRECISION-OK CAMERA-SPEC-2: card.cpp:33 half-picture scratch texture (R16_FLOAT, unchanged for Step 1 byte-equality)
		if (!im.CreateTex(kHalfWidth, kHalfHeight, DXGI_FORMAT_R16_FLOAT, 2u, zeroWords.data(), im.tmp, "tmp"))
		{
			im.ReleaseResources();
			return false;
		}
		totalBytes += im.tmp.bytes;

		for (int i = 0; i < kRingSlots; ++i)
		{
			char label[24] = {};
			std::snprintf(label, sizeof(label), "pic[%d]", i);
			// PRECISION-OK CAMERA-SPEC-2: 8-bit 960x540 half-luma analysis texture (CAMERA-BUILD-SPEC-2 s3, card.cpp:33)
			if (!im.CreateTex(kHalfWidth, kHalfHeight, DXGI_FORMAT_R8_UNORM, 1u, zeroWords.data(), im.pic[i], label))
			{
				im.ReleaseResources();
				return false;
			}
			totalBytes += im.pic[i].bytes;

			std::snprintf(label, sizeof(label), "soft[%d]", i);
			// PRECISION-OK CAMERA-SPEC-2: solid-test blurred half-picture texture (card.cpp:33, unchanged for Step 1 byte-equality)
			if (!im.CreateTex(kHalfWidth, kHalfHeight, DXGI_FORMAT_R16_FLOAT, 2u, zeroWords.data(), im.soft[i], label))
			{
				im.ReleaseResources();
				return false;
			}
			totalBytes += im.soft[i].bytes;

			std::snprintf(label, sizeof(label), "sl[%d]", i);
			// PRECISION-OK CAMERA-SPEC-2: Scharr slope half-picture texture (card.cpp:33, unchanged for Step 1 byte-equality)
			if (!im.CreateTex(kHalfWidth, kHalfHeight, DXGI_FORMAT_R16G16_FLOAT, 4u, zeroWords.data(), im.sl[i], label))
			{
				im.ReleaseResources();
				return false;
			}
			totalBytes += im.sl[i].bytes;
		}

		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MipLODBias = 0.0f;
		sd.MaxAnisotropy = 1;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		sd.MinLOD = 0.0f;
		sd.MaxLOD = 0.0f;
		HRESULT hr = device->CreateSamplerState(&sd, &im.sampler);
		if (FAILED(hr))
		{
			im.lastError = FormatHr("CreateSamplerState failed", hr);
			im.ReleaseResources();
			return false;
		}

		D3D11_BUFFER_DESC cbd{};
		cbd.ByteWidth = sizeof(CardCameraCB);
		cbd.Usage = D3D11_USAGE_DYNAMIC;
		cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		hr = device->CreateBuffer(&cbd, nullptr, &im.cb);
		if (FAILED(hr))
		{
			im.lastError = FormatHr("CreateBuffer(CB) failed", hr);
			im.ReleaseResources();
			return false;
		}
		totalBytes += sizeof(CardCameraCB);

		D3D11_BUFFER_DESC stHs{};
		stHs.ByteWidth = static_cast<UINT>(kCameraStateFloats * sizeof(float));
		stHs.Usage = D3D11_USAGE_STAGING;
		stHs.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		hr = device->CreateBuffer(&stHs, nullptr, &im.stagingHs);
		if (FAILED(hr))
		{
			im.lastError = FormatHr("CreateBuffer(stagingHs) failed", hr);
			im.ReleaseResources();
			return false;
		}

		D3D11_BUFFER_DESC stOut{};
		stOut.ByteWidth = static_cast<UINT>(kBlockCount * 4 * sizeof(float));
		stOut.Usage = D3D11_USAGE_STAGING;
		stOut.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		hr = device->CreateBuffer(&stOut, nullptr, &im.stagingOut);
		if (FAILED(hr))
		{
			im.lastError = FormatHr("CreateBuffer(stagingOut) failed", hr);
			im.ReleaseResources();
			return false;
		}

		im.cbData = CardCameraCB{};
		im.lastResetPair = -1;
		im.hasPrev = false;
		im.lastOk = false;
		im.lastFit = FitResult{};
		im.allocatedBytes = totalBytes;
		im.ready = true;

		VpSkeleton::VramUsers::Instance().MarkActive(&im, VpSkeleton::kUserCameraModel, true);
		VpSkeleton::VramUsers::Instance().DeclareFixed(&im, VpSkeleton::kUserCameraModel, totalBytes);
		im.vramDeclared = true;

		return true;
	}

	void CardCameraRunner::Shutdown()
	{
		if (m_impl)
		{
			m_impl->lastError.clear();
			m_impl->ReleaseResources();
		}
	}

	bool CardCameraRunner::IsInitialized() const noexcept
	{
		return m_impl && m_impl->ready;
	}

	const std::string& CardCameraRunner::LastError() const noexcept
	{
		return m_impl ? m_impl->lastError : MovedFromError();
	}

	uint64_t CardCameraRunner::AllocatedVramBytes() const noexcept
	{
		return (m_impl && m_impl->ready) ? m_impl->allocatedBytes : 0u;
	}

	bool CardCameraRunner::ResetState()
	{
		if (!m_impl || !m_impl->ready)
		{
			if (m_impl)
				m_impl->lastError = "ResetState called before Init";
			return false;
		}

		Impl& im = *m_impl;
		im.lastError.clear();
		ComputeStateScopeGuard unbind(im.ctx.Get());
		UnbindComputeState(im.ctx.Get());

		uint32_t maxBufBytes = 0;
		for (int i = 0; i < kNumBuffers; ++i)
		{
			if (im.bufs[i].bytes > maxBufBytes)
				maxBufBytes = im.bufs[i].bytes;
		}
		const std::vector<uint32_t> zeroWords((maxBufBytes + 3u) / 4u, 0u);
		for (int i = 0; i < kNumBuffers; ++i)
		{
			im.ctx->UpdateSubresource(im.bufs[i].b.Get(), 0, nullptr, zeroWords.data(), 0, 0);
		}

		const float zeroFloat4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		im.ctx->ClearUnorderedAccessViewFloat(im.tmp.u.Get(), zeroFloat4);
		for (int i = 0; i < kRingSlots; ++i)
		{
			im.ctx->ClearUnorderedAccessViewFloat(im.pic[i].u.Get(), zeroFloat4);
			im.ctx->ClearUnorderedAccessViewFloat(im.soft[i].u.Get(), zeroFloat4);
			im.ctx->ClearUnorderedAccessViewFloat(im.sl[i].u.Get(), zeroFloat4);
		}

		im.cbData = CardCameraCB{};
		im.lastResetPair = -1;
		im.hasPrev = false;
		im.lastOk = false;
		im.lastFit = FitResult{};
		return true;
	}

	bool CardCameraRunner::UploadHalfPictureAndPreprocess(
		int frameIndex,
		const uint8_t* halfLuma960x540, // PRECISION-OK CAMERA-SPEC-2: 8-bit 960x540 half-luma engine input (CAMERA-BUILD-SPEC-2 s3, card.cpp:33)
		int srcStrideBytes)
	{
		if (!m_impl || !m_impl->ready)
		{
			if (m_impl)
				m_impl->lastError = "UploadHalfPictureAndPreprocess called before Init";
			return false;
		}

		Impl& im = *m_impl;
		im.lastError.clear();
		if (frameIndex < 0)
		{
			im.lastError = "UploadHalfPictureAndPreprocess: frameIndex must be >= 0";
			return false;
		}
		if (!halfLuma960x540)
		{
			im.lastError = "UploadHalfPictureAndPreprocess: null halfLuma960x540 pointer";
			return false;
		}
		if (srcStrideBytes < kHalfWidth)
		{
			im.lastError = "UploadHalfPictureAndPreprocess: srcStrideBytes < 960";
			return false;
		}

		ComputeStateScopeGuard unbind(im.ctx.Get());
		UnbindComputeState(im.ctx.Get());

		const int q = frameIndex % kRingSlots;
		im.ctx->UpdateSubresource(im.pic[q].t.Get(), 0, nullptr, halfLuma960x540, static_cast<UINT>(srcStrideBytes), 0);

		ID3D11Buffer* cbs[1] = { im.cb.Get() };
		ID3D11SamplerState* samplers[1] = { im.sampler.Get() };
		im.ctx->CSSetConstantBuffers(0, 1, cbs);
		im.ctx->CSSetSamplers(0, 1, samplers);

		if (!im.DispatchConv(im.pic[q], im.tmp, kBlurX, 16u))
			return false;
		if (!im.DispatchConv(im.tmp, im.soft[q], kBlurY, 16u))
			return false;
		if (!im.DispatchConv(im.pic[q], im.sl[q], kSlope, 17u))
			return false;

		return true;
	}

	bool CardCameraRunner::RunFit(
		int pairIndex,
		const float* nvofVecs240x135x4,
		int lagMax,
		bool hasPrev,
		bool chain,
		bool useP,
		FitResult& outFit)
	{
		outFit = FitResult{};
		if (!m_impl || !m_impl->ready)
		{
			if (m_impl)
				m_impl->lastError = "RunFit called before Init";
			return false;
		}

		Impl& im = *m_impl;
		im.lastError.clear();
		if (pairIndex < 0)
		{
			im.lastError = "RunFit: pairIndex must be >= 0";
			return false;
		}
		if (!nvofVecs240x135x4)
		{
			im.lastError = "RunFit: null nvofVecs240x135x4 pointer";
			return false;
		}
		if (lagMax < kMinLagMax || lagMax > kMaxLagMax)
		{
			im.lastError = "RunFit: lagMax must be within [1, 4] for the 5-slot ring";
			return false;
		}

		ComputeStateScopeGuard unbind(im.ctx.Get());
		UnbindComputeState(im.ctx.Get());

		const int slot = pairIndex % kRingSlots;
		const UINT byteStart = static_cast<UINT>(slot * kNvofCellCount * 16);
		const UINT byteEnd = static_cast<UINT>((slot + 1) * kNvofCellCount * 16);
		const D3D11_BOX box{ byteStart, 0u, 0u, byteEnd, 1u, 1u };
		im.ctx->UpdateSubresource(im.bufs[0].b.Get(), 0, &box, nvofVecs240x135x4, 0, 0);

		const int lag = (std::min)(lagMax, pairIndex - im.lastResetPair);
		const bool ok = lag >= (std::min)(lagMax, 3);

		im.cbData.W = static_cast<float>(kRefWidth);
		im.cbData.H = static_cast<float>(kRefHeight);
		im.cbData.slot = slot;
		im.cbData.lag = lag;
		im.cbData.P0 = 0;
		im.cbData.P1 = 0;
		im.cbData.P2 = 0;
		im.cbData.P3 = 0;
		im.cbData.useP = useP ? 1.0f : 0.0f;
		im.cbData.chain = chain ? 1.0f : 0.0f;
		im.cbData.hasPrev = hasPrev ? 1.0f : 0.0f;
		im.cbData.dummy = 0.0f;

		im.BindPairResources(pairIndex, lag);

		// Steps 1 & 2: both-ways check, block means, robust local motion.
		if (!im.DispatchPass(kMeans, 15, 9))
			return false;
		if (!im.DispatchPass(kLocal, 15, 9))
			return false;

		if (ok)
		{
			// Step 3: solid test over lag pairs.
			if (!im.DispatchPass(kHold, 15, 9))
				return false;
			for (int i = 0; i < lag - 1; ++i)
			{
				if (!im.DispatchPass(kClear, 15, 9, 1 - (i & 1)))
					return false;
				if (!im.DispatchPass(kCarry, 15, 9, i))
					return false;
			}
			if (!im.DispatchPass(kNeigh, 15, 9))
				return false;
			if (!im.DispatchPass(kDense, 15, 9, 0))
				return false;
			if (!im.DispatchPass(kDense, 15, 9, 1))
				return false;
			if (!im.DispatchPass(kRows, 1, 67))
				return false;
			if (!im.DispatchPass(kList, 1, 67))
				return false;

			// Step 4: 128 tries + previous camera, then 8 weighted fit rounds.
			if (!im.DispatchPass(kTries, 129, 1))
				return false;
			if (!im.DispatchPass(kBest, 1, 1))
				return false;
			for (int i = 0; i < 8; ++i)
			{
				if (!im.DispatchPass(kFitSum, 15, 9, i))
					return false;
				if (!im.DispatchRed(15, 9))
					return false;
				if (!im.DispatchPass(kFitSolve, 1, 1, i))
					return false;
			}

			// Step 5: sharpen on half pictures (3 updates + 1 final evaluation).
			if (!im.DispatchPass(kUse, 15, 9))
				return false;
			for (int i = 0; i < 4; ++i)
			{
				if (!im.DispatchPass(kShSum, 30, 17))
					return false;
				if (!im.DispatchRed(30, 17))
					return false;
				if (!im.DispatchPass(kShSolve, 1, 1, 0, i == 3 ? 1 : 0))
					return false;
			}
		}

		outFit.pairIndex = pairIndex;
		outFit.slot = slot;
		outFit.lag = lag;
		outFit.historyReady = ok;
		im.lastFit = outFit;
		im.lastOk = ok;
		return true;
	}

	bool CardCameraRunner::RunCorrection(
		int pairIndex,
		const float* matcherField8040x4,
		bool ok,
		CorrectionMode mode)
	{
		if (!m_impl || !m_impl->ready)
		{
			if (m_impl)
				m_impl->lastError = "RunCorrection called before Init";
			return false;
		}

		Impl& im = *m_impl;
		im.lastError.clear();
		if (pairIndex < 0)
		{
			im.lastError = "RunCorrection: pairIndex must be >= 0";
			return false;
		}
		if (im.lastFit.pairIndex != pairIndex)
		{
			im.lastError = "RunCorrection called without matching RunFit for pairIndex";
			return false;
		}
		if (ok && !im.lastFit.historyReady)
		{
			im.lastError = "RunCorrection: ok=true requested when RunFit had historyReady=false";
			return false;
		}

		ComputeStateScopeGuard unbind(im.ctx.Get());
		UnbindComputeState(im.ctx.Get());

		if (mode == CorrectionMode::None)
		{
			// Leave output field B[14] untouched; still populate Hs[40..49], Hs[50..58], Hs[126] via EndPair when ok.
			if (ok)
			{
				im.BindPairResources(pairIndex, im.lastFit.lag);
				if (!im.DispatchPass(kEndPair, 1, 1))
					return false;
			}
			im.lastOk = ok;
			im.hasPrev = ok;
			return true;
		}

		if (mode != CorrectionMode::CameraRule)
		{
			im.lastError = "RunCorrection: unknown CorrectionMode";
			return false;
		}

		if (!matcherField8040x4)
		{
			im.lastError = "RunCorrection(CameraRule): null matcherField8040x4 pointer";
			return false;
		}

		// Upload matcher (or steps) field into B[9] (Ui) while UAVs/SRVs are unbound.
		im.ctx->UpdateSubresource(im.bufs[9].b.Get(), 0, nullptr, matcherField8040x4, 0, 0);
		im.BindPairResources(pairIndex, im.lastFit.lag);

		if (ok)
		{
			// Step 6: structure tensor, picture costs, fused measurement per block.
			if (!im.DispatchPass(kStruct, 15, 9))
				return false;
			if (!im.DispatchPass(kCosts, 15, 9))
				return false;
			if (!im.DispatchPass(kMeas, 15, 9))
				return false;

			// Step 7: 2 rounds of multi-scale rings + self-check.
			for (int i = 0; i < 2; ++i)
			{
				if (!im.DispatchPass(kLev0, 15, 9))
					return false;
				if (!im.DispatchPass(kLev, 15, 9, 1, 1))
					return false;
				if (!im.DispatchPass(kLev, 15, 9, 2, 3))
					return false;
				if (!im.DispatchPass(kLev, 15, 9, 3, 9))
					return false;
				if (!im.DispatchPass(kGlob, 15, 9, 1))
					return false;
				if (!im.DispatchRed(15, 9))
					return false;
				if (!im.DispatchPass(kGlobEnd, 1, 1, 1))
					return false;
				int d = 1;
				for (int j = 0; j < 4; ++j, d *= 3)
				{
					if (!im.DispatchPass(kRing, 15, 9, j, d))
						return false;
					if (!im.DispatchPass(kGlob, 15, 9, 0, j))
						return false;
					if (!im.DispatchRed(15, 9))
						return false;
					if (!im.DispatchPass(kGlobEnd, 1, 1, 0, j))
						return false;
				}
				if (!im.DispatchPass(kPrior, 15, 9))
					return false;
			}
			if (!im.DispatchPass(kGlob, 15, 9, 2))
				return false;
			if (!im.DispatchRed(15, 9))
				return false;
			if (!im.DispatchPass(kGlobEnd, 1, 1, 2))
				return false;

			// Steps 8 & 9: final block decision, camera state commit + inverse, past residual for next pair.
			if (!im.DispatchPass(kFinal, 15, 9))
				return false;
			if (!im.DispatchPass(kEndPair, 1, 1))
				return false;
			if (!im.DispatchPass(kPast, 15, 9))
				return false;
		}
		else
		{
			// No history yet: pass matcher vectors through untouched with statedError = 9, taken = 0, Hs[49] = 0.
			if (!im.DispatchPass(kThrough, 15, 9))
				return false;
		}

		im.lastOk = ok;
		im.hasPrev = ok;
		return true;
	}

	bool CardCameraRunner::RunPair(
		int pairIndex,
		const float* nvofVecs240x135x4,
		const float* matcherField8040x4,
		int lagMax,
		bool chain,
		bool useP,
		CorrectionMode mode)
	{
		if (!m_impl || !m_impl->ready)
		{
			if (m_impl)
				m_impl->lastError = "RunPair called before Init";
			return false;
		}

		FitResult fit{};
		if (!RunFit(pairIndex, nvofVecs240x135x4, lagMax, m_impl->hasPrev, chain, useP, fit))
			return false;
		return RunCorrection(pairIndex, matcherField8040x4, fit.historyReady, mode);
	}

	bool CardCameraRunner::ReadbackCameraState(std::array<float, kCameraStateFloats>& outHs)
	{
		outHs.fill(0.0f);
		if (!m_impl || !m_impl->ready)
		{
			if (m_impl)
				m_impl->lastError = "ReadbackCameraState called before Init";
			return false;
		}

		Impl& im = *m_impl;
		im.lastError.clear();
		const UINT byteCount = static_cast<UINT>(kCameraStateFloats * sizeof(float));
		const D3D11_BOX box{ 0u, 0u, 0u, byteCount, 1u, 1u };
		im.ctx->CopySubresourceRegion(im.stagingHs.Get(), 0, 0, 0, 0, im.bufs[5].b.Get(), 0, &box);

		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT hr = im.ctx->Map(im.stagingHs.Get(), 0, D3D11_MAP_READ, 0, &mapped);
		if (FAILED(hr))
		{
			im.lastError = FormatHr("Map(stagingHs) failed", hr);
			return false;
		}
		std::memcpy(outHs.data(), mapped.pData, byteCount);
		im.ctx->Unmap(im.stagingHs.Get(), 0);

		// Match card.cpp:57 exactly.
		outHs[127] = im.lastOk ? outHs[49] : 0.0f;
		return true;
	}

	bool CardCameraRunner::ReadbackOutputField(std::vector<float>& outVec4x8040)
	{
		outVec4x8040.clear();
		if (!m_impl || !m_impl->ready)
		{
			if (m_impl)
				m_impl->lastError = "ReadbackOutputField called before Init";
			return false;
		}

		Impl& im = *m_impl;
		im.lastError.clear();
		const UINT byteCount = static_cast<UINT>(kBlockCount * 4 * sizeof(float));
		const D3D11_BOX box{ 0u, 0u, 0u, byteCount, 1u, 1u };
		im.ctx->CopySubresourceRegion(im.stagingOut.Get(), 0, 0, 0, 0, im.bufs[14].b.Get(), 0, &box);

		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT hr = im.ctx->Map(im.stagingOut.Get(), 0, D3D11_MAP_READ, 0, &mapped);
		if (FAILED(hr))
		{
			im.lastError = FormatHr("Map(stagingOut) failed", hr);
			return false;
		}
		outVec4x8040.resize(static_cast<std::size_t>(kBlockCount) * 4u);
		std::memcpy(outVec4x8040.data(), mapped.pData, byteCount);
		im.ctx->Unmap(im.stagingOut.Get(), 0);
		return true;
	}

	bool CardCameraRunner::HasPreviousPair() const noexcept
	{
		return m_impl && m_impl->ready && m_impl->hasPrev;
	}

	FitResult CardCameraRunner::LastFitResult() const noexcept
	{
		return (m_impl && m_impl->ready) ? m_impl->lastFit : FitResult{};
	}
} // namespace VpSceneCamera
