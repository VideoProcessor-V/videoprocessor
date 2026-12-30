// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Scene camera (CAMERA-BUILD-SPEC-2, Step 4): live D3D11_1 compute engine inside MotionWarp::Estimate.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "SceneCameraEngine.h"
#include "SceneCameraShaderSource.h"

#include <VP-V/core/VramUsers.h>
#include <VP-V/core/WarmCacheMarker.h>

#include <libplacebo/d3d11.h>

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace VpSceneCamera
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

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
			kLoadVec,
			kLoadMatcher,
			kCheck,
			kWrite,
			kShaderCountInternal
		};
		static_assert(kShaderCountInternal == kEngineShaderCount, "scene_camera shader enum count mismatch");

		const char* const kEntryNames[kEngineShaderCount] = {
			"Means", "Local", "Hold", "Carry", "Clear", "Neigh", "Dense", "Rows", "List",
			"Tries", "Best", "FitSum", "FitSolve", "Use", "ShSum", "Red", "ShSolve",
			"Struct", "Costs", "Meas", "Past", "Lev0", "Lev", "Ring", "Glob", "GlobEnd",
			"Prior", "Final", "Through", "EndPair", "BlurX", "BlurY", "Slope",
			"LoadVec", "LoadMatcher", "Check", "Write"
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

		constexpr int kNumSrvSlots = 11; // t0..t10
		constexpr int kNumUavSlots = 21; // u0..u20 (D3D_FEATURE_LEVEL_11_1 supports 64 UAV slots)
		constexpr int kReadbackSlots = 4;
		// M-19 (Rule 1): power-of-two ring capacity = 4x kReadbackSlots (exceeds max look-ahead queue
		// depth + async readback latency while keeping linear scans over records and skippedUnknownSeqs bounded).
		constexpr size_t kRecordRingSize = static_cast<size_t>(kReadbackSlots) * 4u;
		static_assert(kRecordRingSize == 16u && (kRecordRingSize & (kRecordRingSize - 1u)) == 0u,
			"kRecordRingSize must be 16 and power-of-two");

		// M-19 (Rule 1): derived from async readback pipeline depth (kReadbackSlots = 4); bounds
		// incremental draw-thread fallback creation to at most 4 shaders or 4 GPU resources per step
		// (37 shaders -> 10 steps; 43 resource items -> 11 steps).
		constexpr int kShadersPerDrawStep = kReadbackSlots;
		constexpr int kResourcesPerDrawStep = kReadbackSlots;
		// 16 structured buffers + 1 tmp + 15 ring textures (5 pic + 5 soft + 5 sl) + 3 field/aux
		// textures + 1 summary + 1 overlay mask + 1 sampler/CB group + 4 readback slots + 1 pl_d3d11_wrap/finalize.
		constexpr int kTotalSpreadResourceItems = kNumBuffers + 1 + 3 * kRingSlots + 3 + 1 + 1 + 1 + kReadbackSlots + 1;
		static_assert(kTotalSpreadResourceItems == 43, "scene_camera spread resource item count mismatch");

		// Content-addressed pl_cache DXBC bundle header layout ("VPVSCAM1", Entry #40 Should-Fix 4).
		constexpr uint64_t kSceneCamCacheMagic = 0x5650565343414D31ULL; // "VPVSCAM1"
		constexpr uint32_t kSceneCamCacheVersion = 1u;
		constexpr size_t kSceneCamCacheHeaderBytes =
			sizeof(uint64_t) + sizeof(uint32_t) + sizeof(uint32_t) + sizeof(uint64_t) + sizeof(uint64_t);
		static_assert(kSceneCamCacheHeaderBytes == 32u, "VPVSCAM1 header must be 32 bytes");
		// Matches libplacebo / VpWarmCacheMarker cache object caps.
		constexpr size_t kSceneCamPlCacheObjectCapBytes = 64u * 1024u * 1024u;
		constexpr size_t kSceneCamPlCacheTotalCapBytes = 256u * 1024u * 1024u;
		constexpr UINT kSceneCamCompileFlags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS;

		uint64_t Fnv1aBytes(const void* data, size_t size, uint64_t seed = 14695981039346656037ULL) noexcept
		{
			const uint8_t* p = static_cast<const uint8_t*>(data);
			uint64_t h = seed;
			for (size_t i = 0; i < size; ++i)
			{
				h ^= p[i];
				h *= 1099511628211ULL;
			}
			return h;
		}

		uint64_t Fnv1aCString(const char* text, uint64_t seed) noexcept
		{
			uint64_t h = seed;
			if (text)
				h = Fnv1aBytes(text, std::strlen(text), h);
			const uint8_t sep = 0xFFu;
			return Fnv1aBytes(&sep, 1u, h);
		}

		void WriteU32LE(uint8_t* dst, uint32_t v) noexcept { std::memcpy(dst, &v, sizeof(v)); }
		void WriteU64LE(uint8_t* dst, uint64_t v) noexcept { std::memcpy(dst, &v, sizeof(v)); }
		uint32_t ReadU32LE(const uint8_t* src) noexcept { uint32_t v = 0; std::memcpy(&v, src, sizeof(v)); return v; }
		uint64_t ReadU64LE(const uint8_t* src) noexcept { uint64_t v = 0; std::memcpy(&v, src, sizeof(v)); return v; }

		uint64_t ComputeSceneCameraHlslHash() noexcept
		{
			return Fnv1aBytes(SceneCameraHlslData(), SceneCameraHlslSize());
		}

		// M-12: Mix compile-time D3D_COMPILER_VERSION and loaded d3dcompiler_47.dll PE stamp/checksum
		// (zero extra link libs) so compiler updates automatically miss stale VPVSCAM1 cache blobs.
		uint64_t GetD3dCompilerRuntimeFingerprint() noexcept
		{
			uint64_t h = Fnv1aCString("d3dcompiler", 14695981039346656037ULL);
			const uint32_t compilerVer = static_cast<uint32_t>(D3D_COMPILER_VERSION);
			h = Fnv1aBytes(&compilerVer, sizeof(compilerVer), h);
			HMODULE mod = GetModuleHandleW(L"d3dcompiler_47.dll");
			bool loadedMod = false;
			if (!mod)
			{
				mod = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_AS_DATAFILE);
				loadedMod = (mod != nullptr);
			}
			if (mod)
			{
				const uint8_t* const base = reinterpret_cast<const uint8_t*>(
					reinterpret_cast<uintptr_t>(mod) & ~static_cast<uintptr_t>(3u));
				const IMAGE_DOS_HEADER* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
				if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 && static_cast<size_t>(dos->e_lfanew) <= 4096u - sizeof(IMAGE_NT_HEADERS))
				{
					const IMAGE_NT_HEADERS* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
					if (nt->Signature == IMAGE_NT_SIGNATURE)
					{
						const uint32_t ts = nt->FileHeader.TimeDateStamp;
						const uint32_t cs = nt->OptionalHeader.CheckSum;
						h = Fnv1aBytes(&ts, sizeof(ts), h);
						h = Fnv1aBytes(&cs, sizeof(cs), h);
					}
				}
				if (loadedMod)
					FreeLibrary(mod);
			}
			return h;
		}

		uint64_t ComputeSceneCameraCacheKey(ID3D11Device* device) noexcept
		{
			uint64_t h = Fnv1aCString("vpv-scene-camera-dxbc-v1", 14695981039346656037ULL);
			h = Fnv1aBytes(SceneCameraHlslData(), SceneCameraHlslSize(), h);
			const uint8_t sep = 0xFFu;
			h = Fnv1aBytes(&sep, 1u, h);
			for (int i = 0; i < kEngineShaderCount; ++i)
				h = Fnv1aCString(kEntryNames[i], h);
			h = Fnv1aCString("cs_5_0", h);
			const uint32_t flags = static_cast<uint32_t>(kSceneCamCompileFlags);
			h = Fnv1aBytes(&flags, sizeof(flags), h);
			const uint64_t compilerFp = GetD3dCompilerRuntimeFingerprint();
			h = Fnv1aBytes(&compilerFp, sizeof(compilerFp), h);
			if (device)
			{
				int32_t luidHigh = 0;
				uint32_t luidLow = 0;
				const int fl = static_cast<int>(device->GetFeatureLevel());
				ComPtr<IDXGIDevice> dxgiDevice;
				ComPtr<IDXGIAdapter> adapter;
				DXGI_ADAPTER_DESC desc{};
				if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))) &&
					SUCCEEDED(dxgiDevice->GetAdapter(adapter.GetAddressOf())) &&
					SUCCEEDED(adapter->GetDesc(&desc)))
				{
					luidHigh = desc.AdapterLuid.HighPart;
					luidLow = desc.AdapterLuid.LowPart;
				}
				try
				{
					const std::string envTag = VpWarmCacheMarker::FormatAdapterEnvTag(luidHigh, luidLow, fl, false);
					h = Fnv1aBytes(envTag.data(), envTag.size(), h);
				}
				catch (...)
				{
				}
			}
			return h != 0u ? h : 1u;
		}

		// M-01 + M-18: Single shared full validator for VPVSCAM1 cache objects used by BOTH
		// HasSceneCameraShadersInPlCache and TryLoadSceneCameraShadersFromPlCache.
		bool ValidateVpvScam1Payload(
			const uint8_t* data,
			size_t size,
			uint32_t (&outSizes)[kEngineShaderCount],
			std::string* outError)
		{
			if (!data || size == 0)
			{
				if (outError) *outError = "empty VPVSCAM1 cache payload";
				return false;
			}
			if (size > kSceneCamPlCacheObjectCapBytes)
			{
				if (outError) *outError = "VPVSCAM1 payload exceeds object size cap";
				return false;
			}
			const size_t minBytes = kSceneCamCacheHeaderBytes + static_cast<size_t>(kEngineShaderCount) * sizeof(uint32_t);
			if (size < minBytes)
			{
				if (outError) *outError = "truncated VPVSCAM1 cache header";
				return false;
			}
			const uint64_t magic = ReadU64LE(data + 0u);
			const uint32_t version = ReadU32LE(data + 8u);
			const uint32_t count = ReadU32LE(data + 12u);
			const uint64_t hlslHash = ReadU64LE(data + 16u);
			const uint64_t payloadFnv = ReadU64LE(data + 24u);
			if (magic != kSceneCamCacheMagic || version != kSceneCamCacheVersion || count != static_cast<uint32_t>(kEngineShaderCount))
			{
				if (outError) *outError = "VPVSCAM1 header magic/version/count mismatch";
				return false;
			}
			if (hlslHash != ComputeSceneCameraHlslHash())
			{
				if (outError) *outError = "VPVSCAM1 HLSL source hash mismatch";
				return false;
			}
			const uint64_t computedFnv = Fnv1aBytes(data + kSceneCamCacheHeaderBytes, size - kSceneCamCacheHeaderBytes);
			if (computedFnv != payloadFnv)
			{
				if (outError) *outError = "VPVSCAM1 payload checksum mismatch";
				return false;
			}
			uint64_t totalPayload = 0;
			const uint8_t* const table = data + kSceneCamCacheHeaderBytes;
			for (int i = 0; i < kEngineShaderCount; ++i)
			{
				outSizes[i] = ReadU32LE(table + static_cast<size_t>(i) * sizeof(uint32_t));
				if (outSizes[i] == 0u)
				{
					if (outError) *outError = "VPVSCAM1 zero-length DXBC entry";
					return false;
				}
				totalPayload += static_cast<uint64_t>(outSizes[i]);
			}
			if (totalPayload == 0u || totalPayload != static_cast<uint64_t>(size - minBytes))
			{
				if (outError) *outError = "VPVSCAM1 payload byte length mismatch";
				return false;
			}
			const uint8_t* cursor = data + minBytes;
			for (int i = 0; i < kEngineShaderCount; ++i)
			{
				if (outSizes[i] < 4u || std::memcmp(cursor, "DXBC", 4u) != 0)
				{
					if (outError) *outError = "VPVSCAM1 entry missing DXBC magic";
					return false;
				}
				cursor += outSizes[i];
			}
			return true;
		}

		struct SceneCameraCB1
		{
			int32_t picX0 = 0;
			int32_t picY0 = 0;
			int32_t picX1 = kBlockCols;
			int32_t picY1 = kBlockRows;
			int32_t hasPicRect = 0;
			int32_t useMask = 0;
			int32_t trustMode = 0;
			int32_t silentOut = 0;
		};
		static_assert(sizeof(SceneCameraCB1) == 32, "SceneCameraCB1 must match HLSL cbuffer C1 (32 bytes)");

		constexpr size_t kDiagBufferBytes = 160u;

		std::string FormatHr(const char* what, HRESULT hr)
		{
			char buf[kDiagBufferBytes] = {};
			std::snprintf(buf, sizeof(buf), "%s (HRESULT 0x%08lX)", what, static_cast<unsigned long>(hr));
			return std::string(buf);
		}

		std::string TrimErrorForReason(const std::string& raw)
		{
			std::string clean;
			clean.reserve((std::min)(raw.size(), kDiagBufferBytes));
			bool prevSpace = true;
			for (char ch : raw)
			{
				if (ch == '\0')
					continue;
				const bool ws = (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ');
				if (ws)
				{
					if (!prevSpace)
					{
						clean.push_back(' ');
						prevSpace = true;
					}
					continue;
				}
				clean.push_back(ch);
				prevSpace = false;
			}
			while (!clean.empty() && clean.back() == ' ')
				clean.pop_back();
			if (clean.size() > kDiagBufferBytes)
			{
				clean.resize(kDiagBufferBytes - 3u);
				clean += "...";
			}
			return clean;
		}

		bool IsFatalD3D11Hr(HRESULT hr) noexcept
		{
			return hr == E_OUTOFMEMORY ||
				hr == DXGI_ERROR_DEVICE_REMOVED ||
				hr == DXGI_ERROR_DEVICE_RESET ||
				hr == DXGI_ERROR_DEVICE_HUNG ||
				hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
		}

		void EmitThrottledWarn(pl_gpu gpu, uint64_t occurrence, const char* msg) noexcept
		{
			// Power-of-two cadence (1, 2, 4, 8, ...): immediate visibility with zero log flooding.
			if (occurrence == 0u || (occurrence & (occurrence - 1u)) != 0u)
				return;
			const char* const text = msg ? msg : "";
			char buf[kDiagBufferBytes * 2u] = {};
			if (gpu && gpu->log && gpu->log->params.log_cb && gpu->log->params.log_level >= PL_LOG_WARN)
			{
				std::snprintf(buf, sizeof(buf), "SceneCamera: %s", text);
				gpu->log->params.log_cb(gpu->log->params.log_priv, PL_LOG_WARN, buf);
			}
			else
			{
				const int n = std::snprintf(buf, sizeof(buf), "SceneCamera: %s\n", text);
				if (n < 0 || static_cast<size_t>(n) >= sizeof(buf))
				{
					buf[sizeof(buf) - 2u] = '\n';
					buf[sizeof(buf) - 1u] = '\0';
				}
				OutputDebugStringA(buf);
			}
		}

		void EmitThrottledWarn(pl_gpu gpu, uint64_t occurrence, const std::string& msg) noexcept
		{
			EmitThrottledWarn(gpu, occurrence, msg.c_str());
		}

		// Process-wide cache of precompiled CS 5.0 blobs (populated ONLY by PrecompileAllSceneCameraShaders
		// from MotionWarmupJob on its background worker thread — NEVER compiled on the drawing thread!).
		struct EngineBlobCache
		{
			std::mutex mutex;
			std::atomic<bool> ready{ false };
			std::atomic<bool> failed{ false };
			std::string error;
			ComPtr<ID3DBlob> blobs[kEngineShaderCount];
		};

		EngineBlobCache& SharedEngineBlobCache()
		{
			static EngineBlobCache cache;
			return cache;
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

		struct ReadbackSlot
		{
			ComPtr<ID3D11Buffer> stagingHs;
			ComPtr<ID3D11Buffer> stagingSummary;
			ComPtr<ID3D11Query> eventQuery;
			bool pending = false;
			uint64_t fromSeq = 0;
			uint64_t toSeq = 0;
			uint64_t streamEra = 0;
			uint64_t clearEpoch = 0;
			uint64_t statusSeq = 0;
			bool expectedActive = false;
			bool correctionApplied = false;
		};

		void UnbindComputeState(ID3D11DeviceContext* ctx) noexcept
		{
			if (!ctx)
				return;
			ID3D11ShaderResourceView* nullSrvs[kNumSrvSlots] = {};
			ID3D11UnorderedAccessView* nullUavs[kNumUavSlots] = {};
			ID3D11Buffer* nullCbs[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};
			ID3D11SamplerState* nullSamplers[1] = {};
			ctx->CSSetShader(nullptr, nullptr, 0);
			ctx->CSSetShaderResources(0, static_cast<UINT>(kNumSrvSlots), nullSrvs);
			ctx->CSSetUnorderedAccessViews(0, static_cast<UINT>(kNumUavSlots), nullUavs, nullptr);
			ctx->CSSetConstantBuffers(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT, nullCbs);
			ctx->CSSetSamplers(0, 1, nullSamplers);
		}

		struct ComputeStateScopeGuard
		{
			const ComPtr<ID3D11DeviceContext>& ctxRef;
			explicit ComputeStateScopeGuard(const ComPtr<ID3D11DeviceContext>& c) noexcept : ctxRef(c) {}
			~ComputeStateScopeGuard() { UnbindComputeState(ctxRef.Get()); }
			ComputeStateScopeGuard(const ComputeStateScopeGuard&) = delete;
			ComputeStateScopeGuard& operator=(const ComputeStateScopeGuard&) = delete;
		};

		bool IsFiniteMatrix(const float m[9]) noexcept
		{
			for (int i = 0; i < 9; ++i)
			{
				if (!std::isfinite(m[i]))
					return false;
			}
			return std::fabs(m[8]) > 1e-30f;
		}

		bool SnapshotCompiledBlobs(ComPtr<ID3DBlob> (&outBlobs)[kEngineShaderCount])
		{
			EngineBlobCache& cache = SharedEngineBlobCache();
			std::lock_guard<std::mutex> lock(cache.mutex);
			if (!cache.ready.load(std::memory_order_relaxed))
				return false;
			for (int i = 0; i < kEngineShaderCount; ++i)
			{
				if (!cache.blobs[i] || !cache.blobs[i]->GetBufferPointer() || cache.blobs[i]->GetBufferSize() == 0)
					return false;
				outBlobs[i] = cache.blobs[i];
			}
			return true;
		}

		bool CreateTexOnDevice(
			ID3D11Device* dev,
			int w,
			int h,
			DXGI_FORMAT fmt,
			UINT bytesPerTexel,
			UINT extraBind,
			const void* zeroInit,
			Tex2D& out,
			std::string& err,
			const char* label)
		{
			D3D11_TEXTURE2D_DESC d{};
			d.Width = static_cast<UINT>(w);
			d.Height = static_cast<UINT>(h);
			d.MipLevels = 1;
			d.ArraySize = 1;
			d.Format = fmt;
			d.SampleDesc.Count = 1;
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | extraBind;

			D3D11_SUBRESOURCE_DATA initData{};
			initData.pSysMem = zeroInit;
			initData.SysMemPitch = static_cast<UINT>(w) * bytesPerTexel;

			HRESULT hr = dev->CreateTexture2D(&d, zeroInit ? &initData : nullptr, &out.t);
			if (FAILED(hr))
			{
				err = FormatHr(std::string("CreateTexture2D failed for ").append(label).c_str(), hr);
				return false;
			}
			hr = dev->CreateShaderResourceView(out.t.Get(), nullptr, &out.s);
			if (FAILED(hr))
			{
				err = FormatHr(std::string("CreateShaderResourceView failed for ").append(label).c_str(), hr);
				return false;
			}
			hr = dev->CreateUnorderedAccessView(out.t.Get(), nullptr, &out.u);
			if (FAILED(hr))
			{
				err = FormatHr(std::string("CreateUnorderedAccessView failed for ").append(label).c_str(), hr);
				return false;
			}
			out.bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * static_cast<uint64_t>(bytesPerTexel);
			return true;
		}

		bool CreateStructuredBufOnDevice(
			ID3D11Device* dev,
			int count,
			int stride,
			const void* zeroInit,
			StructBuf& out,
			std::string& err,
			const char* label)
		{
			const uint32_t byteWidth = static_cast<uint32_t>(count) * static_cast<uint32_t>(stride);
			D3D11_BUFFER_DESC d{};
			d.ByteWidth = byteWidth;
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			d.StructureByteStride = static_cast<UINT>(stride);

			D3D11_SUBRESOURCE_DATA initData{};
			initData.pSysMem = zeroInit;

			HRESULT hr = dev->CreateBuffer(&d, zeroInit ? &initData : nullptr, &out.b);
			if (FAILED(hr))
			{
				err = FormatHr(std::string("CreateBuffer failed for ").append(label).c_str(), hr);
				return false;
			}
			hr = dev->CreateUnorderedAccessView(out.b.Get(), nullptr, &out.u);
			if (FAILED(hr))
			{
				err = FormatHr(std::string("CreateUnorderedAccessView failed for ").append(label).c_str(), hr);
				return false;
			}
			out.bytes = byteWidth;
			return true;
		}

		bool CreateSummaryOnDevice(
			ID3D11Device* dev,
			const void* zeroInit,
			ComPtr<ID3D11Buffer>& outBuf,
			ComPtr<ID3D11UnorderedAccessView>& outUav,
			uint64_t& outBytes,
			std::string& err)
		{
			D3D11_BUFFER_DESC sd{};
			sd.ByteWidth = 16u;
			sd.Usage = D3D11_USAGE_DEFAULT;
			sd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			sd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			D3D11_SUBRESOURCE_DATA init{};
			init.pSysMem = zeroInit;
			HRESULT hr = dev->CreateBuffer(&sd, zeroInit ? &init : nullptr, &outBuf);
			if (FAILED(hr))
			{
				err = FormatHr("CreateBuffer(summary) failed", hr);
				return false;
			}
			D3D11_UNORDERED_ACCESS_VIEW_DESC uvd{};
			uvd.Format = DXGI_FORMAT_R32_TYPELESS;
			uvd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uvd.Buffer.FirstElement = 0;
			uvd.Buffer.NumElements = 4;
			uvd.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			hr = dev->CreateUnorderedAccessView(outBuf.Get(), &uvd, &outUav);
			if (FAILED(hr))
			{
				err = FormatHr("CreateUnorderedAccessView(summary) failed", hr);
				return false;
			}
			outBytes = 16u;
			return true;
		}

		bool CreateOverlayMaskOnDevice(
			ID3D11Device* dev,
			const void* zeroInit,
			ComPtr<ID3D11Buffer>& outBuf,
			ComPtr<ID3D11ShaderResourceView>& outSrv,
			uint64_t& outBytes,
			std::string& err)
		{
			const uint32_t maskBytes = static_cast<uint32_t>(kBlockCount) * sizeof(uint32_t);
			D3D11_BUFFER_DESC md{};
			md.ByteWidth = maskBytes;
			md.Usage = D3D11_USAGE_DEFAULT;
			md.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			md.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			md.StructureByteStride = sizeof(uint32_t);
			D3D11_SUBRESOURCE_DATA init{};
			std::vector<uint32_t> fallbackZero;
			if (zeroInit)
			{
				init.pSysMem = zeroInit;
			}
			else
			{
				// M-24: SRV-only overlay mask (32 KB) cannot be cleared via UAV; zero-init locally instead of allocating 2.6 MB.
				fallbackZero.assign(static_cast<size_t>(kBlockCount), 0u);
				init.pSysMem = fallbackZero.data();
			}
			HRESULT hr = dev->CreateBuffer(&md, &init, &outBuf);
			if (FAILED(hr))
			{
				err = FormatHr("CreateBuffer(overlayMask) failed", hr);
				return false;
			}
			hr = dev->CreateShaderResourceView(outBuf.Get(), nullptr, &outSrv);
			if (FAILED(hr))
			{
				err = FormatHr("CreateShaderResourceView(overlayMask) failed", hr);
				return false;
			}
			outBytes = maskBytes;
			return true;
		}

		bool CreateSamplerAndCbsOnDevice(
			ID3D11Device* dev,
			ComPtr<ID3D11SamplerState>& outSampler,
			ComPtr<ID3D11Buffer>& outCb0,
			ComPtr<ID3D11Buffer>& outCb1,
			uint64_t& outBytes,
			std::string& err)
		{
			D3D11_SAMPLER_DESC samp{};
			samp.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
			samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
			samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
			samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			samp.MaxAnisotropy = 1;
			samp.ComparisonFunc = D3D11_COMPARISON_NEVER;
			HRESULT hr = dev->CreateSamplerState(&samp, &outSampler);
			if (FAILED(hr))
			{
				err = FormatHr("CreateSamplerState failed", hr);
				return false;
			}
			D3D11_BUFFER_DESC cbd{};
			cbd.ByteWidth = sizeof(CardCameraCB);
			cbd.Usage = D3D11_USAGE_DYNAMIC;
			cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			hr = dev->CreateBuffer(&cbd, nullptr, &outCb0);
			if (FAILED(hr))
			{
				err = FormatHr("CreateBuffer(CB0) failed", hr);
				return false;
			}
			cbd.ByteWidth = sizeof(SceneCameraCB1);
			hr = dev->CreateBuffer(&cbd, nullptr, &outCb1);
			if (FAILED(hr))
			{
				err = FormatHr("CreateBuffer(CB1) failed", hr);
				return false;
			}
			outBytes = sizeof(CardCameraCB) + sizeof(SceneCameraCB1);
			return true;
		}

		bool CreateReadbackSlotOnDevice(ID3D11Device* dev, ReadbackSlot& outSlot, std::string& err)
		{
			D3D11_BUFFER_DESC stHs{};
			stHs.ByteWidth = static_cast<UINT>(kCameraStateFloats * sizeof(float));
			stHs.Usage = D3D11_USAGE_STAGING;
			stHs.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			HRESULT hr = dev->CreateBuffer(&stHs, nullptr, &outSlot.stagingHs);
			if (FAILED(hr))
			{
				err = FormatHr("CreateBuffer(stagingHs) failed", hr);
				return false;
			}
			D3D11_BUFFER_DESC stSum{};
			stSum.ByteWidth = 16u;
			stSum.Usage = D3D11_USAGE_STAGING;
			stSum.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			hr = dev->CreateBuffer(&stSum, nullptr, &outSlot.stagingSummary);
			if (FAILED(hr))
			{
				err = FormatHr("CreateBuffer(stagingSummary) failed", hr);
				return false;
			}
			D3D11_QUERY_DESC qd{};
			qd.Query = D3D11_QUERY_EVENT;
			hr = dev->CreateQuery(&qd, &outSlot.eventQuery);
			if (FAILED(hr))
			{
				err = FormatHr("CreateQuery(event) failed", hr);
				return false;
			}
			outSlot.pending = false;
			return true;
		}

		// Pure ID3D11Device-only resource bundle built off the drawing thread (never touches
		// ID3D11DeviceContext or pl_d3d11_wrap). Accounts VRAM under kUserCameraModel while staged
		// and releases it automatically on destruction or ownership handoff.
		struct PrebuiltDeviceResources
		{
			ComPtr<ID3D11ComputeShader> shaders[kEngineShaderCount];
			StructBuf bufs[kNumBuffers];
			Tex2D tmp;
			Tex2D pic[kRingSlots];
			Tex2D soft[kRingSlots];
			Tex2D sl[kRingSlots];
			Tex2D fieldIn;
			Tex2D fieldOut;
			Tex2D auxOut;
			ComPtr<ID3D11Buffer> summaryBuf;
			ComPtr<ID3D11UnorderedAccessView> summaryUav;
			ComPtr<ID3D11Buffer> overlayMaskBuf;
			ComPtr<ID3D11ShaderResourceView> overlayMaskSrv;
			ComPtr<ID3D11SamplerState> sampler;
			ComPtr<ID3D11Buffer> cb0;
			ComPtr<ID3D11Buffer> cb1;
			ReadbackSlot readbacks[kReadbackSlots];
			uint64_t allocatedBytes = 0;
			bool vramDeclared = false;

			~PrebuiltDeviceResources() { WithdrawVram(); }

			void WithdrawVram()
			{
				if (vramDeclared)
				{
					VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserCameraModel);
					vramDeclared = false;
				}
			}
		};

		bool BuildDeviceResourcesOnDevice(
			ID3D11Device* dev,
			PrebuiltDeviceResources& out,
			uint64_t& outShadersCreated,
			uint64_t& outBytesCreated,
			std::string& err,
			const std::atomic<bool>* cancel)
		{
			outShadersCreated = 0;
			outBytesCreated = 0;
			auto isCancelled = [cancel]() noexcept {
				return cancel != nullptr && cancel->load(std::memory_order_acquire);
			};
			if (isCancelled())
				return false;

			ComPtr<ID3DBlob> blobs[kEngineShaderCount];
			if (!SnapshotCompiledBlobs(blobs))
			{
				err = "scene camera shader blobs not ready";
				return false;
			}
			for (int i = 0; i < kEngineShaderCount; ++i)
			{
				if (isCancelled())
					return false;
				const HRESULT hr = dev->CreateComputeShader(
					blobs[i]->GetBufferPointer(),
					blobs[i]->GetBufferSize(),
					nullptr,
					&out.shaders[i]);
				if (FAILED(hr))
				{
					err = FormatHr("shader creation failed", hr);
					return false;
				}
				++outShadersCreated;
			}

			// M-24: create GPU buffers/textures with nullptr initial data (eliminates ~2.6 MB CPU zero buffer
			// and upload traffic); callers clear all UAVs on the GPU via ClearAllGpuResourcesOnContext().
			uint64_t totalBytes = 0;
			for (int i = 0; i < kNumBuffers; ++i)
			{
				if (isCancelled())
					return false;
				char label[16] = {};
				std::snprintf(label, sizeof(label), "B[%d]", i);
				if (!CreateStructuredBufOnDevice(dev, kBufCounts[i], kBufStrides[i], nullptr, out.bufs[i], err, label))
					return false;
				totalBytes += out.bufs[i].bytes;
			}
			if (isCancelled())
				return false;
			// PRECISION-OK CAMERA-SPEC-2: half-picture scratch texture (R16_FLOAT, card.cpp:33 contract)
			if (!CreateTexOnDevice(dev, kHalfWidth, kHalfHeight, DXGI_FORMAT_R16_FLOAT, 2u, 0u, nullptr, out.tmp, err, "tmp"))
				return false;
			totalBytes += out.tmp.bytes;

			for (int i = 0; i < kRingSlots; ++i)
			{
				if (isCancelled())
					return false;
				char label[24] = {};
				std::snprintf(label, sizeof(label), "pic[%d]", i);
				// PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 960x540 8-bit half-picture contract
				if (!CreateTexOnDevice(dev, kHalfWidth, kHalfHeight, DXGI_FORMAT_R8_UNORM, 1u, 0u, nullptr, out.pic[i], err, label))
					return false;
				totalBytes += out.pic[i].bytes;

				std::snprintf(label, sizeof(label), "soft[%d]", i);
				// PRECISION-OK CAMERA-SPEC-2: solid-test blurred half-picture texture (card.cpp:33)
				if (!CreateTexOnDevice(dev, kHalfWidth, kHalfHeight, DXGI_FORMAT_R16_FLOAT, 2u, 0u, nullptr, out.soft[i], err, label))
					return false;
				totalBytes += out.soft[i].bytes;

				std::snprintf(label, sizeof(label), "sl[%d]", i);
				// PRECISION-OK CAMERA-SPEC-2: Scharr slope half-picture texture (card.cpp:33)
				if (!CreateTexOnDevice(dev, kHalfWidth, kHalfHeight, DXGI_FORMAT_R16G16_FLOAT, 4u, 0u, nullptr, out.sl[i], err, label))
					return false;
				totalBytes += out.sl[i].bytes;
			}
			if (isCancelled())
				return false;

			// Native D3D11 textures wrapped for libplacebo (120 x 68 RGBA32F: fieldIn, fieldOut, auxOut).
			if (!CreateTexOnDevice(dev, kMatcherFieldCols, kMatcherFieldRows, DXGI_FORMAT_R32G32B32A32_FLOAT, 16u, D3D11_BIND_RENDER_TARGET, nullptr, out.fieldIn, err, "fieldIn") ||
				!CreateTexOnDevice(dev, kMatcherFieldCols, kMatcherFieldRows, DXGI_FORMAT_R32G32B32A32_FLOAT, 16u, D3D11_BIND_RENDER_TARGET, nullptr, out.fieldOut, err, "fieldOut") ||
				!CreateTexOnDevice(dev, kMatcherFieldCols, kMatcherFieldRows, DXGI_FORMAT_R32G32B32A32_FLOAT, 16u, D3D11_BIND_RENDER_TARGET, nullptr, out.auxOut, err, "auxOut"))
			{
				return false;
			}
			totalBytes += out.fieldIn.bytes + out.fieldOut.bytes + out.auxOut.bytes;
			if (isCancelled())
				return false;

			uint64_t summaryBytes = 0;
			if (!CreateSummaryOnDevice(dev, nullptr, out.summaryBuf, out.summaryUav, summaryBytes, err))
				return false;
			totalBytes += summaryBytes;

			uint64_t maskBytes = 0;
			if (!CreateOverlayMaskOnDevice(dev, nullptr, out.overlayMaskBuf, out.overlayMaskSrv, maskBytes, err))
				return false;
			totalBytes += maskBytes;

			uint64_t cbBytes = 0;
			if (!CreateSamplerAndCbsOnDevice(dev, out.sampler, out.cb0, out.cb1, cbBytes, err))
				return false;
			totalBytes += cbBytes;

			for (int i = 0; i < kReadbackSlots; ++i)
			{
				if (isCancelled())
					return false;
				if (!CreateReadbackSlotOnDevice(dev, out.readbacks[i], err))
					return false;
			}

			out.allocatedBytes = totalBytes;
			outBytesCreated = totalBytes;
			return true;
		}

		struct PrebuildStage
		{
			std::mutex mutex;
			uint64_t globalEpoch = 1;
			uint64_t nextInFlightToken = 1;
			std::unordered_map<ID3D11Device*, uint64_t> deviceEpochs;
			std::unordered_map<ID3D11Device*, std::unique_ptr<PrebuiltDeviceResources>> staged;
			std::unordered_map<ID3D11Device*, int> activeBuilds;
			// M-10: per-job token set prevents a cancelled older job from clearing a newer job's in-flight flag.
			std::unordered_map<ID3D11Device*, std::unordered_set<uint64_t>> externalInFlightTokens;
			std::unordered_map<ID3D11Device*, bool> legacyExternalInFlight;
		};

		PrebuildStage& SharedPrebuildStage()
		{
			static PrebuildStage stage;
			return stage;
		}

		std::unique_ptr<PrebuiltDeviceResources> TakePrebuiltSceneCameraDeviceResources(ID3D11Device* device)
		{
			if (!device)
				return nullptr;
			PrebuildStage& stage = SharedPrebuildStage();
			std::lock_guard<std::mutex> lock(stage.mutex);
			auto it = stage.staged.find(device);
			if (it == stage.staged.end() || !it->second)
				return nullptr;
			std::unique_ptr<PrebuiltDeviceResources> taken = std::move(it->second);
			stage.staged.erase(it);
			return taken;
		}
	} // namespace

	bool PrecompileAllSceneCameraShaders(std::string* outError)
	{
		EngineBlobCache& cache = SharedEngineBlobCache();
		if (cache.ready.load(std::memory_order_acquire))
			return true;

		std::lock_guard<std::mutex> lock(cache.mutex);
		if (cache.ready.load(std::memory_order_relaxed))
			return true;

		const char* const srcData = SceneCameraHlslData();
		const std::size_t srcSize = SceneCameraHlslSize();
		ComPtr<ID3DBlob> compiled[kEngineShaderCount];
		for (int i = 0; i < kEngineShaderCount; ++i)
		{
			ComPtr<ID3DBlob> err;
			const HRESULT hr = D3DCompile(
				srcData,
				srcSize,
				"scene_camera",
				nullptr,
				nullptr,
				kEntryNames[i],
				"cs_5_0",
				kSceneCamCompileFlags,
				0,
				&compiled[i],
				&err);
			if (FAILED(hr))
			{
				std::string msg = FormatHr(std::string("D3DCompile failed for ").append(kEntryNames[i]).c_str(), hr);
				if (err && err->GetBufferPointer() && err->GetBufferSize() > 0)
				{
					const char* errText = static_cast<const char*>(err->GetBufferPointer());
					size_t errLen = err->GetBufferSize();
					while (errLen > 0 && errText[errLen - 1] == '\0')
						--errLen;
					if (errLen > 0)
					{
						msg += ": ";
						msg.append(errText, errLen);
					}
				}
				cache.error = msg;
				cache.failed.store(true, std::memory_order_release);
				if (outError)
					*outError = msg;
				return false;
			}
		}

		for (int i = 0; i < kEngineShaderCount; ++i)
			cache.blobs[i] = std::move(compiled[i]);
		cache.error.clear();
		cache.failed.store(false, std::memory_order_release);
		cache.ready.store(true, std::memory_order_release);
		return true;
	}

	bool AreSceneCameraShadersReady() noexcept
	{
		return SharedEngineBlobCache().ready.load(std::memory_order_acquire);
	}

	bool DidSceneCameraShaderCompileFail(std::string* outError)
	{
		EngineBlobCache& cache = SharedEngineBlobCache();
		if (!cache.failed.load(std::memory_order_acquire))
			return false;
		if (outError)
		{
			std::lock_guard<std::mutex> lock(cache.mutex);
			*outError = cache.error;
		}
		return true;
	}

	void ResetSceneCameraShaderCacheForTest()
	{
		EngineBlobCache& cache = SharedEngineBlobCache();
		std::lock_guard<std::mutex> lock(cache.mutex);
		cache.ready.store(false, std::memory_order_release);
		cache.failed.store(false, std::memory_order_release);
		cache.error.clear();
		for (int i = 0; i < kEngineShaderCount; ++i)
			cache.blobs[i].Reset();
	}

	uint64_t SceneCameraShaderCacheKey(ID3D11Device* device) noexcept
	{
		if (!device)
		{
			return ComputeSceneCameraCacheKey(nullptr);
		}
		return ComputeSceneCameraCacheKey(device);
	}

	bool HasSceneCameraShadersInPlCache(pl_cache cache, ID3D11Device* device) noexcept
	{
		if (!cache)
			return false;
		struct Probe
		{
			uint64_t targetKey = 0;
			bool found = false;
		} probe{ SceneCameraShaderCacheKey(device), false };
		pl_cache_iterate(cache, [](void* priv, pl_cache_obj obj) {
			Probe* p = static_cast<Probe*>(priv);
			if (p->found || obj.key != p->targetKey || !obj.data || obj.size == 0)
				return;
			// M-01 + M-18: run the full validator (size cap, magic/version/count, HLSL hash, FNV-1a, exact table sum).
			uint32_t sizes[kEngineShaderCount] = {};
			if (ValidateVpvScam1Payload(static_cast<const uint8_t*>(obj.data), obj.size, sizes, nullptr))
				p->found = true;
		}, &probe);
		return probe.found;
	}

	bool TryLoadSceneCameraShadersFromPlCache(pl_cache cache, std::string* outError, ID3D11Device* device)
	{
		if (AreSceneCameraShadersReady())
			return true;
		if (!cache)
			return false;

		struct Lookup
		{
			uint64_t targetKey = 0;
			bool oversized = false;
			std::vector<uint8_t> raw;
		} lookup{ SceneCameraShaderCacheKey(device), false, {} };
		pl_cache_iterate(cache, [](void* priv, pl_cache_obj obj) {
			Lookup* l = static_cast<Lookup*>(priv);
			if (!l->raw.empty() || l->oversized || obj.key != l->targetKey || !obj.data || obj.size == 0)
				return;
			// M-18: check object size cap BEFORE copying obj.data into memory.
			if (obj.size > kSceneCamPlCacheObjectCapBytes)
			{
				l->oversized = true;
				return;
			}
			const uint8_t* bytes = static_cast<const uint8_t*>(obj.data);
			l->raw.assign(bytes, bytes + obj.size);
		}, &lookup);

		if (lookup.oversized)
		{
			if (outError) *outError = "VPVSCAM1 payload exceeds object size cap";
			return false;
		}
		if (lookup.raw.empty())
			return false;

		uint32_t sizes[kEngineShaderCount] = {};
		if (!ValidateVpvScam1Payload(lookup.raw.data(), lookup.raw.size(), sizes, outError))
			return false;

		const size_t minBytes = kSceneCamCacheHeaderBytes + static_cast<size_t>(kEngineShaderCount) * sizeof(uint32_t);
		const uint8_t* const p = lookup.raw.data();
		ComPtr<ID3DBlob> loaded[kEngineShaderCount];
		const uint8_t* cursor = p + minBytes;
		for (int i = 0; i < kEngineShaderCount; ++i)
		{
			const HRESULT hr = D3DCreateBlob(static_cast<SIZE_T>(sizes[i]), &loaded[i]);
			if (FAILED(hr) || !loaded[i] || !loaded[i]->GetBufferPointer())
			{
				if (outError) *outError = FormatHr("D3DCreateBlob failed unpacking VPVSCAM1", hr);
				return false;
			}
			std::memcpy(loaded[i]->GetBufferPointer(), cursor, sizes[i]);
			cursor += sizes[i];
		}

		EngineBlobCache& blobCache = SharedEngineBlobCache();
		std::lock_guard<std::mutex> lock(blobCache.mutex);
		if (!blobCache.ready.load(std::memory_order_relaxed))
		{
			for (int i = 0; i < kEngineShaderCount; ++i)
				blobCache.blobs[i] = std::move(loaded[i]);
			blobCache.error.clear();
			blobCache.failed.store(false, std::memory_order_release);
			blobCache.ready.store(true, std::memory_order_release);
		}
		return true;
	}

	bool SerializeSceneCameraShadersToPlCacheBlob(std::vector<uint8_t>& outPlCacheBlob, ID3D11Device* device)
	{
		outPlCacheBlob.clear();
		ComPtr<ID3DBlob> blobs[kEngineShaderCount];
		if (!SnapshotCompiledBlobs(blobs))
			return false;

		uint64_t dxbcSum = 0;
		for (int i = 0; i < kEngineShaderCount; ++i)
		{
			const size_t sz = blobs[i]->GetBufferSize();
			if (sz == 0 || sz > static_cast<size_t>((std::numeric_limits<uint32_t>::max)()))
				return false;
			dxbcSum += static_cast<uint64_t>(sz);
		}
		const size_t tableOffset = kSceneCamCacheHeaderBytes;
		const size_t dataOffset = tableOffset + static_cast<size_t>(kEngineShaderCount) * sizeof(uint32_t);
		if (dxbcSum > static_cast<uint64_t>(kSceneCamPlCacheObjectCapBytes - dataOffset))
			return false;

		std::vector<uint8_t> payload(dataOffset + static_cast<size_t>(dxbcSum));
		uint8_t* const p = payload.data();
		uint8_t* cursor = p + dataOffset;
		for (int i = 0; i < kEngineShaderCount; ++i)
		{
			const uint32_t sz = static_cast<uint32_t>(blobs[i]->GetBufferSize());
			WriteU32LE(p + tableOffset + static_cast<size_t>(i) * sizeof(uint32_t), sz);
			std::memcpy(cursor, blobs[i]->GetBufferPointer(), sz);
			cursor += sz;
		}
		const uint64_t payloadFnv = Fnv1aBytes(p + kSceneCamCacheHeaderBytes, payload.size() - kSceneCamCacheHeaderBytes);
		WriteU64LE(p + 0u, kSceneCamCacheMagic);
		WriteU32LE(p + 8u, kSceneCamCacheVersion);
		WriteU32LE(p + 12u, static_cast<uint32_t>(kEngineShaderCount));
		WriteU64LE(p + 16u, ComputeSceneCameraHlslHash());
		WriteU64LE(p + 24u, payloadFnv);

		pl_cache_params cp = pl_cache_default_params;
		cp.max_object_size = kSceneCamPlCacheObjectCapBytes;
		cp.max_total_size = kSceneCamPlCacheTotalCapBytes;
		pl_cache temp = pl_cache_create(&cp);
		if (!temp)
			return false;
		pl_cache_obj obj{};
		obj.key = SceneCameraShaderCacheKey(device);
		obj.data = payload.data();
		obj.size = payload.size();
		obj.free = nullptr; // libplacebo memdups the payload
		if (pl_cache_try_set(temp, &obj))
		{
			const size_t required = pl_cache_save(temp, nullptr, 0);
			if (required > 0)
			{
				outPlCacheBlob.resize(required);
				const size_t written = pl_cache_save(temp, outPlCacheBlob.data(), outPlCacheBlob.size());
				if (written != required)
					outPlCacheBlob.clear();
			}
		}
		pl_cache_destroy(&temp);
		return !outPlCacheBlob.empty();
	}

	bool PrebuildSceneCameraDeviceResources(
		ID3D11Device* device,
		std::string* outError,
		const std::atomic<bool>* cancel)
	{
		if (!device)
		{
			if (outError) *outError = "no Direct3D 11 device";
			return false;
		}
		// M-11: refuse to prebuild on a removed/reset device.
		const HRESULT removedEntry = device->GetDeviceRemovedReason();
		if (FAILED(removedEntry))
		{
			if (outError) *outError = FormatHr("Direct3D 11 device removed", removedEntry);
			return false;
		}
		if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_1)
		{
			if (outError) *outError = "requires Direct3D 11.1";
			return false;
		}
		if ((device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) != 0u)
		{
			if (outError) *outError = "single-threaded Direct3D 11 device cannot prebuild off draw thread";
			return false;
		}
		if (!AreSceneCameraShadersReady())
		{
			if (outError) *outError = "scene camera shader blobs not ready";
			return false;
		}
		if (cancel && cancel->load(std::memory_order_acquire))
			return false;

		PrebuildStage& stage = SharedPrebuildStage();
		uint64_t startGlobalEpoch = 0;
		uint64_t startDeviceEpoch = 0;
		{
			std::lock_guard<std::mutex> lock(stage.mutex);
			startGlobalEpoch = stage.globalEpoch;
			startDeviceEpoch = stage.deviceEpochs[device];
			++stage.activeBuilds[device];
		}
		struct ActiveBuildGuard
		{
			PrebuildStage& s;
			ID3D11Device* dev;
			~ActiveBuildGuard()
			{
				std::lock_guard<std::mutex> lock(s.mutex);
				auto it = s.activeBuilds.find(dev);
				if (it != s.activeBuilds.end())
				{
					if (it->second <= 1)
						s.activeBuilds.erase(it);
					else
						--it->second;
				}
			}
		} activeGuard{ stage, device };

		std::unique_ptr<PrebuiltDeviceResources> bundle(new PrebuiltDeviceResources());
		uint64_t shadersCreated = 0;
		uint64_t bytesCreated = 0;
		std::string err;
		if (!BuildDeviceResourcesOnDevice(device, *bundle, shadersCreated, bytesCreated, err, cancel))
		{
			if (outError && !err.empty())
				*outError = err;
			return false;
		}
		if (cancel && cancel->load(std::memory_order_acquire))
			return false;
		// M-11: re-check device-removed status before committing staged resources.
		const HRESULT removedCommit = device->GetDeviceRemovedReason();
		if (FAILED(removedCommit))
		{
			if (outError) *outError = FormatHr("Direct3D 11 device removed", removedCommit);
			return false;
		}

		// Declare staged VRAM outside stage.mutex so VramUsers mutex never nests inside stage.mutex.
		VpSkeleton::VramUsers::Instance().MarkActive(bundle.get(), VpSkeleton::kUserCameraModel, true);
		VpSkeleton::VramUsers::Instance().DeclareFixed(bundle.get(), VpSkeleton::kUserCameraModel, bundle->allocatedBytes);
		bundle->vramDeclared = true;

		std::unique_ptr<PrebuiltDeviceResources> toDestroy;
		bool committed = false;
		{
			std::lock_guard<std::mutex> lock(stage.mutex);
			const bool cancelled = (cancel != nullptr && cancel->load(std::memory_order_acquire));
			const bool stale = (stage.globalEpoch != startGlobalEpoch) || (stage.deviceEpochs[device] != startDeviceEpoch);
			if (cancelled || stale)
			{
				toDestroy = std::move(bundle);
			}
			else
			{
				toDestroy = std::move(stage.staged[device]);
				stage.staged[device] = std::move(bundle);
				committed = true;
			}
		}
		// Destroy any superseded/cancelled bundle (withdrawing its VramUsers entry) outside stage.mutex.
		toDestroy.reset();
		return committed;
	}

	bool HasPrebuiltSceneCameraDeviceResources(ID3D11Device* device) noexcept
	{
		if (!device)
			return false;
		PrebuildStage& stage = SharedPrebuildStage();
		std::lock_guard<std::mutex> lock(stage.mutex);
		const auto it = stage.staged.find(device);
		return it != stage.staged.end() && it->second != nullptr;
	}

	bool IsSceneCameraPrebuildInFlight(ID3D11Device* device) noexcept
	{
		if (!device)
			return false;
		PrebuildStage& stage = SharedPrebuildStage();
		std::lock_guard<std::mutex> lock(stage.mutex);
		const auto itAct = stage.activeBuilds.find(device);
		if (itAct != stage.activeBuilds.end() && itAct->second > 0)
			return true;
		const auto itTok = stage.externalInFlightTokens.find(device);
		if (itTok != stage.externalInFlightTokens.end() && !itTok->second.empty())
			return true;
		const auto itExt = stage.legacyExternalInFlight.find(device);
		return itExt != stage.legacyExternalInFlight.end() && itExt->second;
	}

	uint64_t AcquireSceneCameraPrebuildInFlightToken(ID3D11Device* device) noexcept
	{
		if (!device)
			return 0;
		PrebuildStage& stage = SharedPrebuildStage();
		std::lock_guard<std::mutex> lock(stage.mutex);
		try
		{
			uint64_t token = stage.nextInFlightToken++;
			if (token == 0)
				token = stage.nextInFlightToken++;
			stage.externalInFlightTokens[device].insert(token);
			return token;
		}
		catch (...)
		{
			return 0;
		}
	}

	void ReleaseSceneCameraPrebuildInFlightToken(ID3D11Device* device, uint64_t token) noexcept
	{
		if (!device || token == 0)
			return;
		PrebuildStage& stage = SharedPrebuildStage();
		std::lock_guard<std::mutex> lock(stage.mutex);
		auto it = stage.externalInFlightTokens.find(device);
		if (it != stage.externalInFlightTokens.end())
		{
			it->second.erase(token);
			if (it->second.empty())
				stage.externalInFlightTokens.erase(it);
		}
	}

	void SetSceneCameraPrebuildInFlight(ID3D11Device* device, bool inFlight) noexcept
	{
		if (!device)
			return;
		PrebuildStage& stage = SharedPrebuildStage();
		std::lock_guard<std::mutex> lock(stage.mutex);
		if (inFlight)
			stage.legacyExternalInFlight[device] = true;
		else
			stage.legacyExternalInFlight.erase(device);
	}

	void ReleasePrebuiltSceneCameraDeviceResources(ID3D11Device* device)
	{
		PrebuildStage& stage = SharedPrebuildStage();
		std::vector<std::unique_ptr<PrebuiltDeviceResources>> toDestroy;
		{
			std::lock_guard<std::mutex> lock(stage.mutex);
			if (device == nullptr)
			{
				++stage.globalEpoch;
				// BH3-3: do NOT erase externalInFlightTokens here; let only each job's RAII InFlightGuard release its own token.
				stage.legacyExternalInFlight.clear();
				for (auto& entry : stage.staged)
				{
					if (entry.second)
						toDestroy.push_back(std::move(entry.second));
				}
				stage.staged.clear();
			}
			else
			{
				++stage.deviceEpochs[device];
				// BH3-3: do NOT erase externalInFlightTokens[device] while a worker job may still be running.
				stage.legacyExternalInFlight.erase(device);
				const auto it = stage.staged.find(device);
				if (it != stage.staged.end())
				{
					if (it->second)
						toDestroy.push_back(std::move(it->second));
					stage.staged.erase(it);
				}
			}
		}
		// Destroy COM resources and withdraw VramUsers strictly outside stage.mutex.
		toDestroy.clear();
	}

	struct SceneCameraEngine::Impl
	{
		pl_gpu gpu = nullptr;
		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11DeviceContext> ctx;
		ComPtr<ID3D11ComputeShader> shaders[kEngineShaderCount];
		StructBuf bufs[kNumBuffers];
		ID3D11UnorderedAccessView* uavTable[kNumBuffers] = {};
		Tex2D pic[kRingSlots];
		Tex2D soft[kRingSlots];
		Tex2D sl[kRingSlots];
		Tex2D tmp;
		Tex2D fieldIn;
		Tex2D fieldOut;
		Tex2D auxOut;
		pl_tex fieldInPl = nullptr;
		pl_tex fieldOutPl = nullptr;
		pl_tex auxOutPl = nullptr;

		ComPtr<ID3D11Buffer> summaryBuf;
		ComPtr<ID3D11UnorderedAccessView> summaryUav;

		ComPtr<ID3D11Buffer> overlayMaskBuf;
		ComPtr<ID3D11ShaderResourceView> overlayMaskSrv;
		bool overlayMaskActive = false;
		bool overlayMaskDirty = false;
		std::vector<uint32_t> pendingOverlayMask;

		ComPtr<ID3D11Texture2D> cachedNvofTex[2];
		ComPtr<ID3D11ShaderResourceView> cachedNvofSrv[2];
		std::vector<float> cpuVecScratch;

		ComPtr<ID3D11SamplerState> sampler;
		ComPtr<ID3D11Buffer> cb0;
		ComPtr<ID3D11Buffer> cb1;
		ReadbackSlot readbacks[kReadbackSlots];
		int nextReadbackSlot = 0;

		CardCameraCB cb0Data{};
		SceneCameraCB1 cb1Data{};
		HalfLumaUploadTracker lumaTracker;

		bool ready = false;
		bool vramDeclared = false;
		uint64_t allocatedBytes = 0;
		bool gpuResetPending = false;
		int pairCursor = 0;
		bool hasPrev = false;
		bool afterCut = false;
		uint64_t lastFromSeq = 0;
		uint64_t lastToSeq = 0;
		uint64_t lastEra = 0;
		bool lastEraValid = false;
		bool lastFieldModified = false;
		bool lastPairActive = false;
		bool lastAuxIntact = false;
		CorrectionMode lastExecutedCorrectionMode = CorrectionMode::CameraRule;
		TrustOption lastExecutedTrustOption = TrustOption::A_KeepMatcher;
		ActiveBlockRect lastExecutedActiveRect{};
		CropHysteresisState cropState{};
		uint64_t clearEpoch = 1;
		int lastFitPairIndex = -1;
		int lastFitLag = 0;
		bool lastFitHistoryReady = false;

		bool preferAsyncOrSpreadInit = false;
		bool spreadActive = false;
		int spreadShaderIdx = 0;
		int spreadResourceIdx = 0;
		ComPtr<ID3DBlob> spreadBlobs[kEngineShaderCount];

		CorrectionMode correctionMode = CorrectionMode::CameraRule;
		TrustOption trustOption = TrustOption::A_KeepMatcher;

		// M-09: bounded ring of frames skipped while !u7Known so SweepLateCuts can withdraw on late cuts.
		struct SkippedUnknownEntry
		{
			uint64_t seq = 0;
			uint64_t streamEra = 0;
		};
		mutable std::mutex stateMutex;
		std::array<SceneCameraRecord, kRecordRingSize> records{};
		size_t recordWriteIdx = 0;
		std::array<SkippedUnknownEntry, kRecordRingSize> skippedUnknownSeqs{};
		size_t skippedUnknownWriteIdx = 0;
		uint64_t statusSeq = 0;
		std::string statusText = "none: waiting";
		std::atomic<bool> sessionDisabled{ false };
		std::string sessionDisabledReason;
		std::string lastExecuteError;
		std::atomic<uint64_t> readbackDropCount{ 0 };
		std::atomic<uint64_t> readbackErrorCount{ 0 };
		std::atomic<uint64_t> executeFailureCount{ 0 };
		SilentReasonCounts silentCounts{};
		std::atomic<uint64_t> unknownSceneVerdictCount{ 0 };
		TimingTelemetry timing{};
		double lastPrepareMs = 0.0;

		explicit Impl(pl_gpu g) : gpu(g) {}
		~Impl() { ReleaseResources(); }

		void WithdrawVram()
		{
			if (vramDeclared)
			{
				VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserCameraModel);
				vramDeclared = false;
			}
		}

		void UpdateVramDeclaration()
		{
			VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserCameraModel, true);
			VpSkeleton::VramUsers::Instance().DeclareFixed(this, VpSkeleton::kUserCameraModel, allocatedBytes);
			vramDeclared = true;
		}

		void IncrementSilentReason(uint64_t SilentReasonCounts::* field)
		{
			std::lock_guard<std::mutex> lock(stateMutex);
			++(silentCounts.*field);
		}

		void RecordPrepareTiming(double prepareMs, bool willExecute)
		{
			lastPrepareMs = willExecute ? prepareMs : 0.0;
			std::lock_guard<std::mutex> lock(stateMutex);
			if (prepareMs > timing.maxPrepareMs)
				timing.maxPrepareMs = prepareMs;
			if (prepareMs > timing.maxTotalStepMs)
				timing.maxTotalStepMs = prepareMs;
		}

		void SetStatusLocked(const std::string& text)
		{
			statusText = text;
		}

		void SetSilentStatus(const char* reason)
		{
			std::lock_guard<std::mutex> lock(stateMutex);
			if (sessionDisabled.load(std::memory_order_acquire))
				return;
			++statusSeq;
			if (reason && reason[0])
				statusText = std::string("none: ") + reason;
			else
				statusText.clear();
		}

		void LatchSessionDisabled(const std::string& reason)
		{
			if (sessionDisabled.load(std::memory_order_acquire))
				return;
			const std::string clean = TrimErrorForReason(reason);
			const std::string shown = clean.empty() ? std::string("unavailable") : clean;
			EmitThrottledWarn(gpu, 1u, "disabled for session: " + shown);
			// M-11: drop any staged prebuilt resources for this device BEFORE releasing the ComPtr ref.
			if (device)
				ReleasePrebuiltSceneCameraDeviceResources(device.Get());
			ReleaseResources();
			{
				std::lock_guard<std::mutex> lock(stateMutex);
				if (sessionDisabled.load(std::memory_order_relaxed))
					return;
				sessionDisabledReason = shown;
				lastExecuteError = shown;
				statusText = "none: not available: " + shown;
				sessionDisabled.store(true, std::memory_order_release);
			}
		}

		void RecordExecuteFailure(const std::string& reason, HRESULT hr = S_OK, bool forceFatal = false)
		{
			const uint64_t count = executeFailureCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
			const std::string clean = TrimErrorForReason(reason);
			const std::string detail = clean.empty() ? std::string("execution failed") : clean;
			{
				std::lock_guard<std::mutex> lock(stateMutex);
				lastExecuteError = detail;
			}
			EmitThrottledWarn(gpu, count, detail + " (failures: " + std::to_string(count) + ")");
			const bool deviceRemoved = device && FAILED(device->GetDeviceRemovedReason());
			if (forceFatal || IsFatalD3D11Hr(hr) || deviceRemoved)
			{
				LatchSessionDisabled(detail);
				return;
			}
			SetSilentStatus(("execution failed: " + detail).c_str());
		}

		void ReleaseResources()
		{
			WithdrawVram();
			if (gpu)
			{
				if (fieldInPl) pl_tex_destroy(gpu, &fieldInPl);
				if (fieldOutPl) pl_tex_destroy(gpu, &fieldOutPl);
				if (auxOutPl) pl_tex_destroy(gpu, &auxOutPl);
			}
			for (int i = 0; i < 2; ++i)
			{
				cachedNvofSrv[i].Reset();
				cachedNvofTex[i].Reset();
			}
			for (int i = 0; i < kReadbackSlots; ++i)
			{
				readbacks[i].stagingHs.Reset();
				readbacks[i].stagingSummary.Reset();
				readbacks[i].eventQuery.Reset();
				readbacks[i].pending = false;
			}
			for (int i = 0; i < kEngineShaderCount; ++i)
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
			fieldIn = Tex2D{};
			fieldOut = Tex2D{};
			auxOut = Tex2D{};
			summaryUav.Reset();
			summaryBuf.Reset();
			overlayMaskSrv.Reset();
			overlayMaskBuf.Reset();
			sampler.Reset();
			cb0.Reset();
			cb1.Reset();
			if (ctx)
				UnbindComputeState(ctx.Get());
			ctx.Reset();
			device.Reset();
			ready = false;
			spreadActive = false;
			spreadShaderIdx = 0;
			spreadResourceIdx = 0;
			for (int i = 0; i < kEngineShaderCount; ++i)
				spreadBlobs[i].Reset();
			allocatedBytes = 0;
			lastFieldModified = false;
			lastPairActive = false;
			lastAuxIntact = false;
			if (overlayMaskActive && pendingOverlayMask.size() == static_cast<size_t>(kBlockCount))
				overlayMaskDirty = true;
			else
			{
				overlayMaskActive = false;
				overlayMaskDirty = false;
				pendingOverlayMask.clear();
			}
			lastExecutedActiveRect = ActiveBlockRect{};
			lastFromSeq = 0;
			lastToSeq = 0;
			lastPrepareMs = 0.0;
			pairCursor = 0;
			hasPrev = false;
			cropState = CropHysteresisState{};
			lumaTracker.Reset();
			{
				std::lock_guard<std::mutex> lock(stateMutex);
				skippedUnknownSeqs.fill(SkippedUnknownEntry{});
				skippedUnknownWriteIdx = 0;
			}
		}

		// M-24: zero all UAV-backed buffers and textures directly on the GPU (no 2.6 MB CPU zero buffer).
		void ClearAllGpuResourcesOnContext() noexcept
		{
			if (!ctx)
				return;
			const UINT zeroUint4[4] = { 0u, 0u, 0u, 0u };
			const FLOAT zeroFloat4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			for (int i = 0; i < kNumBuffers; ++i)
			{
				if (bufs[i].u)
					ctx->ClearUnorderedAccessViewUint(bufs[i].u.Get(), zeroUint4);
			}
			if (summaryUav)
				ctx->ClearUnorderedAccessViewUint(summaryUav.Get(), zeroUint4);
			if (tmp.u) ctx->ClearUnorderedAccessViewFloat(tmp.u.Get(), zeroFloat4);
			for (int i = 0; i < kRingSlots; ++i)
			{
				if (pic[i].u) ctx->ClearUnorderedAccessViewFloat(pic[i].u.Get(), zeroFloat4);
				if (soft[i].u) ctx->ClearUnorderedAccessViewFloat(soft[i].u.Get(), zeroFloat4);
				if (sl[i].u) ctx->ClearUnorderedAccessViewFloat(sl[i].u.Get(), zeroFloat4);
			}
			if (fieldIn.u) ctx->ClearUnorderedAccessViewFloat(fieldIn.u.Get(), zeroFloat4);
			if (fieldOut.u) ctx->ClearUnorderedAccessViewFloat(fieldOut.u.Get(), zeroFloat4);
			if (auxOut.u) ctx->ClearUnorderedAccessViewFloat(auxOut.u.Get(), zeroFloat4);
		}

		bool WrapSharedPlTextures()
		{
			auto wrapPl = [this](ID3D11Texture2D* tex) -> pl_tex {
				pl_d3d11_wrap_params wp{};
				wp.tex = tex;
				return pl_d3d11_wrap(gpu, &wp);
			};
			fieldInPl = wrapPl(fieldIn.t.Get());
			fieldOutPl = wrapPl(fieldOut.t.Get());
			auxOutPl = wrapPl(auxOut.t.Get());
			if (!fieldInPl || !fieldOutPl || !auxOutPl)
			{
				LatchSessionDisabled("cannot share scene camera textures with libplacebo");
				return false;
			}
			return true;
		}

		bool AdoptPrebuiltBundle(PrebuiltDeviceResources& bundle)
		{
			auto wrapPl = [this](ID3D11Texture2D* tex) -> pl_tex {
				pl_d3d11_wrap_params wp{};
				wp.tex = tex;
				return pl_d3d11_wrap(gpu, &wp);
			};
			fieldInPl = wrapPl(bundle.fieldIn.t.Get());
			fieldOutPl = wrapPl(bundle.fieldOut.t.Get());
			auxOutPl = wrapPl(bundle.auxOut.t.Get());
			if (!fieldInPl || !fieldOutPl || !auxOutPl)
			{
				LatchSessionDisabled("cannot share scene camera textures with libplacebo");
				return false;
			}
			for (int i = 0; i < kEngineShaderCount; ++i)
				shaders[i] = std::move(bundle.shaders[i]);
			for (int i = 0; i < kNumBuffers; ++i)
			{
				bufs[i] = std::move(bundle.bufs[i]);
				uavTable[i] = bufs[i].u.Get();
			}
			tmp = std::move(bundle.tmp);
			for (int i = 0; i < kRingSlots; ++i)
			{
				pic[i] = std::move(bundle.pic[i]);
				soft[i] = std::move(bundle.soft[i]);
				sl[i] = std::move(bundle.sl[i]);
			}
			fieldIn = std::move(bundle.fieldIn);
			fieldOut = std::move(bundle.fieldOut);
			auxOut = std::move(bundle.auxOut);
			summaryBuf = std::move(bundle.summaryBuf);
			summaryUav = std::move(bundle.summaryUav);
			overlayMaskBuf = std::move(bundle.overlayMaskBuf);
			overlayMaskSrv = std::move(bundle.overlayMaskSrv);
			sampler = std::move(bundle.sampler);
			cb0 = std::move(bundle.cb0);
			cb1 = std::move(bundle.cb1);
			for (int i = 0; i < kReadbackSlots; ++i)
			{
				readbacks[i] = std::move(bundle.readbacks[i]);
				readbacks[i].pending = false;
			}
			allocatedBytes = bundle.allocatedBytes;
			ready = true;
			// M-24: zero all adopted UAV-backed resources directly on the GPU before first use.
			ClearAllGpuResourcesOnContext();
			gpuResetPending = false;
			// Declare live Impl owner BEFORE releasing staged owner so kUserCameraModel never drops to 0.
			UpdateVramDeclaration();
			bundle.WithdrawVram();
			return true;
		}

		bool CreateSingleSpreadResourceItem(int idx, uint64_t& outItemBytes, std::string& err)
		{
			outItemBytes = 0;
			const void* const zeroPtr = nullptr;
			if (idx >= 0 && idx < kNumBuffers)
			{
				char label[16] = {};
				std::snprintf(label, sizeof(label), "B[%d]", idx);
				if (!CreateStructuredBufOnDevice(device.Get(), kBufCounts[idx], kBufStrides[idx], zeroPtr, bufs[idx], err, label))
					return false;
				uavTable[idx] = bufs[idx].u.Get();
				outItemBytes = bufs[idx].bytes;
				return true;
			}
			if (idx == 16)
			{
				// PRECISION-OK CAMERA-SPEC-2: half-picture scratch texture (R16_FLOAT, card.cpp:33 contract)
				if (!CreateTexOnDevice(device.Get(), kHalfWidth, kHalfHeight, DXGI_FORMAT_R16_FLOAT, 2u, 0u, zeroPtr, tmp, err, "tmp"))
					return false;
				outItemBytes = tmp.bytes;
				return true;
			}
			if (idx >= 17 && idx < 22)
			{
				const int s = idx - 17;
				char label[24] = {};
				std::snprintf(label, sizeof(label), "pic[%d]", s);
				// PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 960x540 8-bit half-picture contract
				if (!CreateTexOnDevice(device.Get(), kHalfWidth, kHalfHeight, DXGI_FORMAT_R8_UNORM, 1u, 0u, zeroPtr, pic[s], err, label))
					return false;
				outItemBytes = pic[s].bytes;
				return true;
			}
			if (idx >= 22 && idx < 27)
			{
				const int s = idx - 22;
				char label[24] = {};
				std::snprintf(label, sizeof(label), "soft[%d]", s);
				// PRECISION-OK CAMERA-SPEC-2: solid-test blurred half-picture texture (card.cpp:33)
				if (!CreateTexOnDevice(device.Get(), kHalfWidth, kHalfHeight, DXGI_FORMAT_R16_FLOAT, 2u, 0u, zeroPtr, soft[s], err, label))
					return false;
				outItemBytes = soft[s].bytes;
				return true;
			}
			if (idx >= 27 && idx < 32)
			{
				const int s = idx - 27;
				char label[24] = {};
				std::snprintf(label, sizeof(label), "sl[%d]", s);
				// PRECISION-OK CAMERA-SPEC-2: Scharr slope half-picture texture (card.cpp:33)
				if (!CreateTexOnDevice(device.Get(), kHalfWidth, kHalfHeight, DXGI_FORMAT_R16G16_FLOAT, 4u, 0u, zeroPtr, sl[s], err, label))
					return false;
				outItemBytes = sl[s].bytes;
				return true;
			}
			if (idx == 32)
			{
				if (!CreateTexOnDevice(device.Get(), kMatcherFieldCols, kMatcherFieldRows, DXGI_FORMAT_R32G32B32A32_FLOAT, 16u, D3D11_BIND_RENDER_TARGET, zeroPtr, fieldIn, err, "fieldIn"))
					return false;
				outItemBytes = fieldIn.bytes;
				return true;
			}
			if (idx == 33)
			{
				if (!CreateTexOnDevice(device.Get(), kMatcherFieldCols, kMatcherFieldRows, DXGI_FORMAT_R32G32B32A32_FLOAT, 16u, D3D11_BIND_RENDER_TARGET, zeroPtr, fieldOut, err, "fieldOut"))
					return false;
				outItemBytes = fieldOut.bytes;
				return true;
			}
			if (idx == 34)
			{
				if (!CreateTexOnDevice(device.Get(), kMatcherFieldCols, kMatcherFieldRows, DXGI_FORMAT_R32G32B32A32_FLOAT, 16u, D3D11_BIND_RENDER_TARGET, zeroPtr, auxOut, err, "auxOut"))
					return false;
				outItemBytes = auxOut.bytes;
				return true;
			}
			if (idx == 35)
				return CreateSummaryOnDevice(device.Get(), zeroPtr, summaryBuf, summaryUav, outItemBytes, err);
			if (idx == 36)
				return CreateOverlayMaskOnDevice(device.Get(), zeroPtr, overlayMaskBuf, overlayMaskSrv, outItemBytes, err);
			if (idx == 37)
				return CreateSamplerAndCbsOnDevice(device.Get(), sampler, cb0, cb1, outItemBytes, err);
			if (idx >= 38 && idx < 42)
				return CreateReadbackSlotOnDevice(device.Get(), readbacks[idx - 38], err);
			if (idx == 42)
			{
				if (!WrapSharedPlTextures())
					return false;
				// M-24: zero all UAV-backed buffers/textures directly on the GPU (no 2.6 MB CPU zero buffer).
				ClearAllGpuResourcesOnContext();
				spreadActive = false;
				ready = true;
				gpuResetPending = false;
				UpdateVramDeclaration();
				// BH3-2: if a background prebuild finished while StepSpreadInit was running, drop the
				// unused ~27 MB staged bundle immediately outside stage.mutex so VRAM is never doubled.
				if (device)
				{
					std::unique_ptr<PrebuiltDeviceResources> unusedStaged =
						TakePrebuiltSceneCameraDeviceResources(device.Get());
					unusedStaged.reset();
				}
				return true;
			}
			err = "invalid spread init resource index";
			return false;
		}

		bool StepSpreadInit(ID3D11Device* d3dDevice, uint64_t& outShaders, uint64_t& outBytes)
		{
			outShaders = 0;
			outBytes = 0;
			if (!spreadActive)
			{
				device = d3dDevice;
				device->GetImmediateContext(&ctx);
				if (!ctx)
				{
					LatchSessionDisabled("no Direct3D 11 immediate context");
					return false;
				}
				if (!SnapshotCompiledBlobs(spreadBlobs))
				{
					device.Reset();
					ctx.Reset();
					return false;
				}
				spreadActive = true;
				spreadShaderIdx = 0;
				spreadResourceIdx = 0;
				allocatedBytes = 0;
			}

			if (spreadShaderIdx < kEngineShaderCount)
			{
				const int limit = (std::min)(kEngineShaderCount, spreadShaderIdx + kShadersPerDrawStep);
				for (; spreadShaderIdx < limit; ++spreadShaderIdx)
				{
					const HRESULT hr = device->CreateComputeShader(
						spreadBlobs[spreadShaderIdx]->GetBufferPointer(),
						spreadBlobs[spreadShaderIdx]->GetBufferSize(),
						nullptr,
						&shaders[spreadShaderIdx]);
					if (FAILED(hr))
					{
						LatchSessionDisabled(FormatHr("shader creation failed", hr));
						return false;
					}
					spreadBlobs[spreadShaderIdx].Reset();
					++outShaders;
				}
				return false;
			}

			const int limit = (std::min)(kTotalSpreadResourceItems, spreadResourceIdx + kResourcesPerDrawStep);
			std::string err;
			for (; spreadResourceIdx < limit; ++spreadResourceIdx)
			{
				uint64_t itemBytes = 0;
				if (!CreateSingleSpreadResourceItem(spreadResourceIdx, itemBytes, err))
				{
					if (!sessionDisabled.load(std::memory_order_acquire))
						LatchSessionDisabled(err);
					return false;
				}
				allocatedBytes += itemBytes;
				outBytes += itemBytes;
			}
			if (allocatedBytes > 0u && !ready)
				UpdateVramDeclaration();
			return ready;
		}

		bool InitSynchronously(ID3D11Device* d3dDevice, uint64_t& outShaders, uint64_t& outBytes)
		{
			outShaders = 0;
			outBytes = 0;
			device = d3dDevice;
			device->GetImmediateContext(&ctx);
			if (!ctx)
			{
				LatchSessionDisabled("no Direct3D 11 immediate context");
				return false;
			}
			PrebuiltDeviceResources localBundle;
			std::string err;
			if (!BuildDeviceResourcesOnDevice(d3dDevice, localBundle, outShaders, outBytes, err, nullptr))
			{
				if (!AreSceneCameraShadersReady())
				{
					device.Reset();
					ctx.Reset();
					return false;
				}
				LatchSessionDisabled(err);
				return false;
			}
			return AdoptPrebuiltBundle(localBundle);
		}

		bool EnsureInitialized(pl_gpu activeGpu)
		{
			if (sessionDisabled.load(std::memory_order_acquire))
				return false;
			if (ready && gpu == activeGpu)
			{
				// BH3-2: if a background prebuild completed after StepSpreadInit became ready,
				// release the orphaned staged bundle outside stage.mutex to prevent ~27 MB double VRAM.
				if (device && HasPrebuiltSceneCameraDeviceResources(device.Get()))
				{
					std::unique_ptr<PrebuiltDeviceResources> unusedStaged =
						TakePrebuiltSceneCameraDeviceResources(device.Get());
					unusedStaged.reset();
				}
				return true;
			}
			if ((ready || spreadActive) && gpu != activeGpu)
				ReleaseResources();
			gpu = activeGpu;
			if (!gpu)
			{
				LatchSessionDisabled("no graphics device");
				return false;
			}
			const pl_d3d11 d3d = pl_d3d11_get(gpu);
			if (!d3d || !d3d->device)
			{
				LatchSessionDisabled("not a Direct3D 11 device");
				return false;
			}
			// M-11: drop staged resources and disable session immediately if the device was removed/reset.
			const HRESULT removedHr = d3d->device->GetDeviceRemovedReason();
			if (FAILED(removedHr))
			{
				ReleasePrebuiltSceneCameraDeviceResources(d3d->device);
				LatchSessionDisabled(FormatHr("Direct3D 11 device removed", removedHr));
				return false;
			}
			if (d3d->device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_1)
			{
				LatchSessionDisabled("requires Direct3D 11.1");
				return false;
			}
			if (!AreSceneCameraShadersReady())
				return false;

			// Path 1: Always adopt an off-draw-thread prebuilt bundle in O(1) when available.
			if (!spreadActive)
			{
				if (std::unique_ptr<PrebuiltDeviceResources> bundle = TakePrebuiltSceneCameraDeviceResources(d3d->device))
				{
					const auto t0 = std::chrono::steady_clock::now();
					device = d3d->device;
					device->GetImmediateContext(&ctx);
					if (!ctx)
					{
						LatchSessionDisabled("no Direct3D 11 immediate context");
						return false;
					}
					if (!AdoptPrebuiltBundle(*bundle))
						return false;
					const double initMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
					{
						std::lock_guard<std::mutex> lock(stateMutex);
						++timing.prebuiltAdoptions;
						if (initMs > timing.maxInitStepMs)
							timing.maxInitStepMs = initMs;
					}
					return true;
				}
			}

			// Path 2: Player mode (preferAsyncOrSpreadInit == true) waits while worker prebuild is in flight
			// (0 shaders / 0 bytes on draw thread), or spreads creation across bounded slices (4 shaders / 4 resources).
			if (preferAsyncOrSpreadInit)
			{
				if (!spreadActive && IsSceneCameraPrebuildInFlight(d3d->device))
					return false;

				const auto t0 = std::chrono::steady_clock::now();
				uint64_t stepShaders = 0;
				uint64_t stepBytes = 0;
				const bool done = StepSpreadInit(d3d->device, stepShaders, stepBytes);
				const double initMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
				{
					std::lock_guard<std::mutex> lock(stateMutex);
					++timing.spreadInitSteps;
					timing.shadersCreatedOnDrawThread += stepShaders;
					timing.bytesCreatedOnDrawThread += stepBytes;
					if (initMs > timing.maxInitStepMs)
						timing.maxInitStepMs = initMs;
				}
				return done;
			}

			// Path 3: Standalone synchronous init (unit tests without prebuild).
			const auto t0 = std::chrono::steady_clock::now();
			uint64_t createdShaders = 0;
			uint64_t createdBytes = 0;
			const bool ok = InitSynchronously(d3d->device, createdShaders, createdBytes);
			const double initMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			{
				std::lock_guard<std::mutex> lock(stateMutex);
				timing.shadersCreatedOnDrawThread += createdShaders;
				timing.bytesCreatedOnDrawThread += createdBytes;
				if (initMs > timing.maxInitStepMs)
					timing.maxInitStepMs = initMs;
			}
			return ok;
		}

		bool UploadCB1()
		{
			D3D11_MAPPED_SUBRESOURCE mapped{};
			const HRESULT hr = ctx->Map(cb1.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
			if (FAILED(hr))
			{
				// Blocking D3D11_MAP_WRITE_DISCARD fails only on fatal GPU/OOM/device-lost conditions.
				RecordExecuteFailure(FormatHr("Map(CB1) failed", hr), hr, true);
				return false;
			}
			std::memcpy(mapped.pData, &cb1Data, sizeof(cb1Data));
			ctx->Unmap(cb1.Get(), 0);
			return true;
		}

		bool DispatchPass(ShaderId id, int groupsX, int groupsY = 1, int p0 = 0, int p1 = 0)
		{
			cb0Data.P0 = p0;
			cb0Data.P1 = p1;
			D3D11_MAPPED_SUBRESOURCE mapped{};
			const HRESULT hr = ctx->Map(cb0.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
			if (FAILED(hr))
			{
				RecordExecuteFailure(
					FormatHr(std::string("Map(CB0) failed before ").append(kEntryNames[id]).c_str(), hr),
					hr,
					true);
				return false;
			}
			std::memcpy(mapped.pData, &cb0Data, sizeof(cb0Data));
			ctx->Unmap(cb0.Get(), 0);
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
			if (ctx)
			{
				ctx->CSSetUnorderedAccessViews(uavSlot, 1, &nullUav, nullptr);
				ctx->CSSetShaderResources(6, 1, &nullSrv);
			}
			return ok;
		}

		void BindPairResources(int pairIndex, int lag) noexcept
		{
			const int a = pairIndex % kRingSlots;
			const int q = (pairIndex + 1) % kRingSlots;
			const int s0 = ((pairIndex + 1 - lag) % kRingSlots + kRingSlots) % kRingSlots;
			ID3D11Buffer* cbs[2] = { cb0.Get(), cb1.Get() };
			ID3D11SamplerState* samplers[1] = { sampler.Get() };
			ID3D11ShaderResourceView* srvs[6] = {
				pic[a].s.Get(),
				pic[q].s.Get(),
				soft[s0].s.Get(),
				soft[q].s.Get(),
				sl[q].s.Get(),
				sl[a].s.Get()
			};
			ID3D11ShaderResourceView* maskSrv = overlayMaskSrv.Get();
			ctx->CSSetConstantBuffers(0, 2, cbs);
			ctx->CSSetSamplers(0, 1, samplers);
			ctx->CSSetUnorderedAccessViews(0, static_cast<UINT>(kNumBuffers), uavTable, nullptr);
			ctx->CSSetShaderResources(0, 6, srvs);
			ctx->CSSetShaderResources(7, 1, &maskSrv);
		}

		bool EnsureNvofSrvs(ID3D11Texture2D* fwd, ID3D11Texture2D* bwd)
		{
			ID3D11Texture2D* const wanted[2] = { fwd, bwd };
			for (int i = 0; i < 2; ++i)
			{
				if (cachedNvofTex[i].Get() == wanted[i] && cachedNvofSrv[i])
					continue;
				cachedNvofSrv[i].Reset();
				cachedNvofTex[i] = wanted[i];
				if (!wanted[i])
					return false;
				const HRESULT hr = device->CreateShaderResourceView(wanted[i], nullptr, &cachedNvofSrv[i]);
				if (FAILED(hr))
				{
					cachedNvofTex[i].Reset();
					return false;
				}
			}
			return true;
		}

		void ClearGpuTemporalState()
		{
			if (!ready || !ctx)
				return;
			const UINT zeroUint4[4] = { 0u, 0u, 0u, 0u };
			// D3D11 spec: ClearUnorderedAccessViewUint is required for raw/structured buffers (0x00000000 == +0.0f / 0u).
			ctx->ClearUnorderedAccessViewUint(bufs[0].u.Get(), zeroUint4);
			ctx->ClearUnorderedAccessViewUint(bufs[1].u.Get(), zeroUint4);
			ctx->ClearUnorderedAccessViewUint(bufs[2].u.Get(), zeroUint4);
			ctx->ClearUnorderedAccessViewUint(bufs[3].u.Get(), zeroUint4);
			ctx->ClearUnorderedAccessViewUint(bufs[4].u.Get(), zeroUint4);
			ctx->ClearUnorderedAccessViewUint(bufs[5].u.Get(), zeroUint4);
			ctx->ClearUnorderedAccessViewUint(bufs[15].u.Get(), zeroUint4);
			gpuResetPending = false;
		}

		void PollReadbacks(bool blockingForTest)
		{
			if (!ready || !ctx)
				return;
			for (int i = 0; i < kReadbackSlots; ++i)
			{
				ReadbackSlot& slot = readbacks[i];
				if (!slot.pending || !slot.eventQuery)
					continue;
				HRESULT qhr = S_FALSE;
				if (blockingForTest)
				{
					ctx->Flush();
					while ((qhr = ctx->GetData(slot.eventQuery.Get(), nullptr, 0, 0)) == S_FALSE) {}
				}
				else
				{
					qhr = ctx->GetData(slot.eventQuery.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
				}
				if (qhr == S_FALSE)
					continue;
				if (FAILED(qhr))
				{
					slot.pending = false;
					const uint64_t errs = readbackErrorCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
					const std::string msg = FormatHr("async readback GetData failed", qhr);
					EmitThrottledWarn(gpu, errs, msg + " (errors: " + std::to_string(errs) + ")");
					if (IsFatalD3D11Hr(qhr) || (device && FAILED(device->GetDeviceRemovedReason())))
					{
						LatchSessionDisabled(msg);
						return;
					}
					continue;
				}

				const UINT mapFlags = blockingForTest ? 0u : D3D11_MAP_FLAG_DO_NOT_WAIT;
				D3D11_MAPPED_SUBRESOURCE mapHs{};
				const HRESULT hrHs = ctx->Map(slot.stagingHs.Get(), 0, D3D11_MAP_READ, mapFlags, &mapHs);
				if (hrHs == DXGI_ERROR_WAS_STILL_DRAWING)
					continue;
				if (FAILED(hrHs))
				{
					slot.pending = false;
					const uint64_t errs = readbackErrorCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
					const std::string msg = FormatHr("async readback Map(stagingHs) failed", hrHs);
					EmitThrottledWarn(gpu, errs, msg + " (errors: " + std::to_string(errs) + ")");
					if (IsFatalD3D11Hr(hrHs) || (device && FAILED(device->GetDeviceRemovedReason())))
					{
						LatchSessionDisabled(msg);
						return;
					}
					continue;
				}
				std::array<float, kCameraStateFloats> hs{};
				std::memcpy(hs.data(), mapHs.pData, kCameraStateFloats * sizeof(float));
				ctx->Unmap(slot.stagingHs.Get(), 0);

				uint32_t sums[4] = {};
				D3D11_MAPPED_SUBRESOURCE mapSum{};
				const HRESULT hrSum = ctx->Map(slot.stagingSummary.Get(), 0, D3D11_MAP_READ, mapFlags, &mapSum);
				if (hrSum == DXGI_ERROR_WAS_STILL_DRAWING)
					continue; // Keep slot.pending = true so both staging buffers retry cleanly next frame.
				if (FAILED(hrSum))
				{
					slot.pending = false;
					const uint64_t errs = readbackErrorCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
					const std::string msg = FormatHr("async readback Map(stagingSummary) failed", hrSum);
					EmitThrottledWarn(gpu, errs, msg + " (errors: " + std::to_string(errs) + ")");
					if (IsFatalD3D11Hr(hrSum) || (device && FAILED(device->GetDeviceRemovedReason())))
					{
						LatchSessionDisabled(msg);
						return;
					}
					continue; // Never publish fabricated zero counts when stagingSummary fails to map.
				}
				std::memcpy(sums, mapSum.pData, sizeof(sums));
				ctx->Unmap(slot.stagingSummary.Get(), 0);

				slot.pending = false;

				// Ignore stale readbacks from before a clear/cut so withdrawn records never resurrect.
				if (slot.clearEpoch != clearEpoch)
					continue;

				SceneCameraRecord rec;
				rec.fromFrame = static_cast<int64_t>(slot.fromSeq);
				rec.toFrame = static_cast<int64_t>(slot.toSeq);
				rec.streamEra = slot.streamEra;
				const bool gpuValid = slot.expectedActive && hs[124] > 0.0f && hs[49] > 0.0f;
				if (gpuValid)
				{
					float h[9], hInv[9];
					for (int k = 0; k < 9; ++k)
					{
						h[k] = hs[static_cast<size_t>(k)];
						hInv[k] = hs[static_cast<size_t>(50 + k)];
					}
					if (IsFiniteMatrix(h) && IsFiniteMatrix(hInv))
					{
						rec.valid = true;
						for (int k = 0; k < 9; ++k)
						{
							rec.h[k] = h[k];
							rec.hInv[k] = hInv[k];
						}
						rec.solidBlocks = std::isfinite(hs[126]) ? static_cast<int32_t>(std::lround(hs[126])) : 0;
						rec.measuredBlocks = std::isfinite(hs[125]) ? static_cast<int32_t>(std::lround(hs[125])) : 0;
						rec.activeBlocks = static_cast<int32_t>(sums[0]);
						rec.replacedBlocks = static_cast<int32_t>(sums[1]);
						rec.onPlaneBlocks = static_cast<int32_t>(sums[2]);
						rec.planeShare = std::isfinite(hs[65]) ? hs[65] : 0.0f;
						rec.pictureSpread = std::isfinite(hs[64]) ? hs[64] : 0.0f;
						const float shift = std::hypot(rec.h[2], rec.h[5]);
						rec.shiftPx = std::isfinite(shift) ? shift : 0.0f;
					}
				}
				else
				{
					rec.activeBlocks = static_cast<int32_t>(sums[0]);
				}

				{
					std::lock_guard<std::mutex> lock(stateMutex);
					// Overwrite existing entry for same (toFrame, streamEra) or push into ring.
					bool updated = false;
					for (size_t r = 0; r < kRecordRingSize; ++r)
					{
						if (records[r].toFrame == rec.toFrame && records[r].streamEra == rec.streamEra && rec.toFrame != 0)
						{
							records[r] = rec;
							updated = true;
							break;
						}
					}
					if (!updated)
					{
						records[recordWriteIdx] = rec;
						recordWriteIdx = (recordWriteIdx + 1u) % kRecordRingSize;
					}
					if (rec.valid)
						++silentCounts.activePairs;
					else if (slot.expectedActive)
						++silentCounts.tooFewSolidBlocks;
					// BH3-4: never let a delayed async readback clobber a newer silent status
					// (such as "scene verdict unknown" or "warming up") set after EnqueueReadback.
					if (!sessionDisabled.load(std::memory_order_acquire) && slot.statusSeq == statusSeq)
					{
						if (rec.valid)
							statusText = FormatStatusLine(true, rec, std::string());
						else if (slot.expectedActive)
							statusText = "none: too few solid blocks";
						else
							statusText = afterCut ? "none: waiting after a cut" : "none: waiting";
					}
				}
			}
		}

		void EnqueueReadback(uint64_t fromSeq, uint64_t toSeq, uint64_t streamEra, bool expectedActive, bool correctionApplied)
		{
			if (!ready || !ctx)
				return;
			int chosen = -1;
			for (int offset = 0; offset < kReadbackSlots; ++offset)
			{
				const int idx = (nextReadbackSlot + offset) % kReadbackSlots;
				if (!readbacks[idx].pending)
				{
					chosen = idx;
					break;
				}
			}
			if (chosen < 0)
			{
				// All staging slots still in flight: never overwrite an active staging buffer.
				const uint64_t drops = readbackDropCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
				char buf[kDiagBufferBytes] = {};
				std::snprintf(buf, sizeof(buf),
					"async readback ring full (%d pending); readback deferred for pair %llu->%llu (drops: %llu)",
					kReadbackSlots,
					static_cast<unsigned long long>(fromSeq),
					static_cast<unsigned long long>(toSeq),
					static_cast<unsigned long long>(drops));
				EmitThrottledWarn(gpu, drops, buf);
				return;
			}
			ReadbackSlot& slot = readbacks[chosen];
			nextReadbackSlot = (chosen + 1) % kReadbackSlots;
			ctx->CopyResource(slot.stagingHs.Get(), bufs[5].b.Get());
			ctx->CopyResource(slot.stagingSummary.Get(), summaryBuf.Get());
			ctx->End(slot.eventQuery.Get());
			slot.pending = true;
			slot.fromSeq = fromSeq;
			slot.toSeq = toSeq;
			slot.streamEra = streamEra;
			slot.clearEpoch = clearEpoch;
			{
				std::lock_guard<std::mutex> lock(stateMutex);
				slot.statusSeq = statusSeq;
			}
			slot.expectedActive = expectedActive;
			slot.correctionApplied = correctionApplied;
		}
	};

	SceneCameraEngine::SceneCameraEngine(pl_gpu gpu)
		: m_impl(std::make_unique<Impl>(gpu))
	{
	}

	SceneCameraEngine::~SceneCameraEngine() = default;

	void SceneCameraEngine::Shutdown()
	{
		if (m_impl)
			m_impl->ReleaseResources();
	}

	void SceneCameraEngine::ForgetHistory(const char* reason)
	{
		if (!m_impl)
			return;
		Impl& im = *m_impl;
		im.pairCursor = 0;
		im.hasPrev = false;
		im.lastFromSeq = 0;
		im.lastToSeq = 0;
		im.lastFieldModified = false;
		im.lastPairActive = false;
		im.lastExecutedActiveRect = ActiveBlockRect{};
		im.cropState = CropHysteresisState{};
		im.lumaTracker.Reset();
		im.gpuResetPending = true;
		++im.clearEpoch;
		im.afterCut = (reason != nullptr && std::strcmp(reason, "waiting after a cut") == 0);
		{
			std::lock_guard<std::mutex> lock(im.stateMutex);
			im.skippedUnknownSeqs.fill(Impl::SkippedUnknownEntry{});
			im.skippedUnknownWriteIdx = 0;
		}
		if (reason && reason[0])
			im.SetSilentStatus(reason);
	}

	void SceneCameraEngine::WithdrawFromCut(uint64_t cutSeq, uint64_t streamEra)
	{
		if (!m_impl)
			return;
		Impl& im = *m_impl;
		{
			std::lock_guard<std::mutex> lock(im.stateMutex);
			for (size_t i = 0; i < kRecordRingSize; ++i)
			{
				SceneCameraRecord& rec = im.records[i];
				if (rec.toFrame != 0 &&
					(streamEra == 0 || rec.streamEra == streamEra) &&
					static_cast<uint64_t>(rec.toFrame) >= cutSeq)
				{
					rec = SceneCameraRecord{};
				}
				Impl::SkippedUnknownEntry& sk = im.skippedUnknownSeqs[i];
				if (sk.seq != 0 && (streamEra == 0 || sk.streamEra == streamEra))
					sk = Impl::SkippedUnknownEntry{};
			}
		}
		ForgetHistory("waiting after a cut");
	}

	void SceneCameraEngine::SweepLateCuts(uint64_t streamEra, const std::function<bool(uint64_t)>& isConfirmedCut)
	{
		if (!m_impl || !isConfirmedCut)
			return;
		Impl& im = *m_impl;
		im.PollReadbacks(false);
		uint64_t candidates[kRecordRingSize * 2u] = {};
		size_t candidateCount = 0;
		{
			std::lock_guard<std::mutex> lock(im.stateMutex);
			for (size_t i = 0; i < kRecordRingSize; ++i)
			{
				const SceneCameraRecord& rec = im.records[i];
				if (rec.toFrame > 0 && (streamEra == 0 || rec.streamEra == streamEra))
					candidates[candidateCount++] = static_cast<uint64_t>(rec.toFrame);
				// M-09: also scan frames skipped while !u7Known so late-confirmed cuts trigger withdrawal.
				const Impl::SkippedUnknownEntry& sk = im.skippedUnknownSeqs[i];
				if (sk.seq != 0 && (streamEra == 0 || sk.streamEra == streamEra))
					candidates[candidateCount++] = sk.seq;
			}
		}
		uint64_t earliestCut = 0;
		for (size_t i = 0; i < candidateCount; ++i)
		{
			const uint64_t seq = candidates[i];
			if (isConfirmedCut(seq))
			{
				if (earliestCut == 0 || seq < earliestCut)
					earliestCut = seq;
			}
		}
		if (earliestCut != 0)
			WithdrawFromCut(earliestCut, streamEra);
	}

	PrepareResult SceneCameraEngine::PrepareForPair(const PairInput& in)
	{
		if (!m_impl)
			return PrepareResult::Silent;
		Impl& im = *m_impl;
		const auto prepStart = std::chrono::steady_clock::now();
		auto finish = [&](PrepareResult res) -> PrepareResult {
			if (res == PrepareResult::Silent)
			{
				im.lastPairActive = false;
				im.lastAuxIntact = false;
			}
			const double ms = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - prepStart).count();
			im.RecordPrepareTiming(ms, res == PrepareResult::RunGpu);
			return res;
		};

		im.IncrementSilentReason(&SilentReasonCounts::totalPairs);
		im.PollReadbacks(false);

		if (im.sessionDisabled.load(std::memory_order_acquire))
		{
			im.IncrementSilentReason(&SilentReasonCounts::sessionDisabled);
			return finish(PrepareResult::Silent);
		}

		std::string compileErr;
		if (DidSceneCameraShaderCompileFail(&compileErr))
		{
			const std::string detail = TrimErrorForReason(compileErr);
			const std::string reason = detail.empty()
				? std::string("shader compile failed")
				: (std::string("shader compile failed: ") + detail);
			im.LatchSessionDisabled(reason);
			im.IncrementSilentReason(&SilentReasonCounts::sessionDisabled);
			return finish(PrepareResult::Silent);
		}
		if (!AreSceneCameraShadersReady())
		{
			im.IncrementSilentReason(&SilentReasonCounts::warmingUp);
			im.SetSilentStatus("warming up");
			return finish(PrepareResult::Silent);
		}

		// Spec Section 7: Repeated frame -> skip the pair, KEEP all memory; next real pair continues.
		if (in.isRepeat || (in.fromSeq != 0 && in.fromSeq == in.toSeq))
		{
			im.IncrementSilentReason(&SilentReasonCounts::repeat);
			return finish(PrepareResult::Silent);
		}

		// Spec Section 7: New era -> clear.
		if (im.lastEraValid && in.streamEra != im.lastEra)
		{
			ForgetHistory("waiting");
			im.lastEra = in.streamEra;
		}

		// Spec Section 7: Supported size check (1920x1080 or 3840x2160 with lowRes=all, search at 1920x1080).
		if (!IsSupportedSize(in.outerWidth, in.outerHeight, in.outerLowResAll, in.searchWidth, in.searchHeight))
		{
			im.IncrementSilentReason(&SilentReasonCounts::unsupportedSize);
			ForgetHistory("not used at this size");
			return finish(PrepareResult::Silent);
		}

		// Spec Section 7: Film rate above 36 Hz (50/60p) -> silent.
		if (!(in.filmRateHz <= kMaxFilmRateHz))
		{
			im.IncrementSilentReason(&SilentReasonCounts::unsupportedRate);
			ForgetHistory("not used at this frame rate");
			return finish(PrepareResult::Silent);
		}

		// Spec Section 5: dejudder_est_split on -> silent, shown.
		if (in.estSplit)
		{
			im.IncrementSilentReason(&SilentReasonCounts::estSplit);
			ForgetHistory("not used with split blocks");
			return finish(PrepareResult::Silent);
		}

		// Entry #40 Must-Fix 2 + M-02/M-09: Unknown U7 scene verdict -> silent, shown, KEEP all temporal
		// memory (pairCursor, hasPrev, lastToSeq, GPU buffers/ring, records) intact.
		// We intentionally do NOT bypass the contiguity check (in.fromSeq != im.lastToSeq) with a
		// skipped-unknown shortcut:
		//   - If the SAME pair (e.g. 4->5) is retried once U7 arrives (u7Known == true),
		//     in.fromSeq (4) == im.lastToSeq (4) is contiguous and resumes immediately active with kept memory.
		//   - If a non-repeat pair (4->5) is permanently skipped and (5->6) arrives next,
		//     in.fromSeq (5) != im.lastToSeq (4) MUST fire ForgetHistory("waiting") so Hold never compares
		//     soft[1] vs soft[4] across a missing displacement and Meas never fuses stale Rg[4*NB]/Hs[40..48].
		if (!in.u7Known)
		{
			im.IncrementSilentReason(&SilentReasonCounts::unknownSceneVerdict);
			im.unknownSceneVerdictCount.fetch_add(1u, std::memory_order_relaxed);
			im.SetSilentStatus("scene verdict unknown");
			if (in.toSeq != 0)
			{
				std::lock_guard<std::mutex> lock(im.stateMutex);
				bool seen = false;
				for (size_t i = 0; i < kRecordRingSize; ++i)
				{
					if (im.skippedUnknownSeqs[i].seq == in.toSeq && im.skippedUnknownSeqs[i].streamEra == in.streamEra)
					{
						seen = true;
						break;
					}
				}
				if (!seen)
				{
					im.skippedUnknownSeqs[im.skippedUnknownWriteIdx] = Impl::SkippedUnknownEntry{ in.toSeq, in.streamEra };
					im.skippedUnknownWriteIdx = (im.skippedUnknownWriteIdx + 1u) % kRecordRingSize;
				}
			}
			return finish(PrepareResult::Silent);
		}

		// Spec Section 7: Cut -> pair across it silent, clear; withdraw from cut on.
		if (in.u7Cut)
		{
			im.IncrementSilentReason(&SilentReasonCounts::cut);
			WithdrawFromCut(in.toSeq, in.streamEra);
			return finish(PrepareResult::Silent);
		}

		// Spec Section 7: Fade -> silent, clear.
		if (in.u7Fade)
		{
			im.IncrementSilentReason(&SilentReasonCounts::fade);
			ForgetHistory("off during a fade");
			return finish(PrepareResult::Silent);
		}

		// Spec Section 7 + BH3-5: Missing or late NVIDIA pair -> silent, clear, no replacement fit.
		// Distinguish a flow that arrived on time without shared half-luma (e.g. walk transition frame)
		// from a genuinely missing/late NVIDIA optical-flow pair.
		if (!FlowHasSceneCameraInputs(in.flow))
		{
			if (!in.opticalFlowEnabled)
			{
				im.IncrementSilentReason(&SilentReasonCounts::noOpticalFlow);
				ForgetHistory("needs NVIDIA motion");
			}
			else if (in.flow != nullptr && !in.flow->forward.empty() && !in.flow->backward.empty())
			{
				im.IncrementSilentReason(&SilentReasonCounts::cameraLumaPending);
				ForgetHistory("camera luma pending");
			}
			else
			{
				im.IncrementSilentReason(&SilentReasonCounts::motionLate);
				ForgetHistory("motion late");
			}
			return finish(PrepareResult::Silent);
		}

		// Spec Section 7 + Entry #40 Should-Fix 5 + M-20/M-21: Resolve effective picture-area status.
		const PairPictureStatus effectivePicStatus =
			(in.pictureStatus != PairPictureStatus::Unknown)
				? in.pictureStatus
				: ((in.pictureRect[2] > in.pictureRect[0] && in.pictureRect[3] > in.pictureRect[1])
					? PairPictureStatus::Known
					: PairPictureStatus::Unknown);

		// Spec Section 5 + BH3-1: Same pair estimated twice -> reuse stored result ONLY AFTER verifying
		// era, size, rate, estSplit, u7Known/u7Cut/u7Fade, flow inputs, correctionMode, trustOption, and crop rect.
		if (im.ready &&
			in.fromSeq != 0 && in.toSeq != 0 &&
			in.fromSeq == im.lastFromSeq && in.toSeq == im.lastToSeq &&
			im.lastEraValid && in.streamEra == im.lastEra &&
			im.lastAuxIntact &&
			!im.overlayMaskDirty &&
			im.correctionMode == im.lastExecutedCorrectionMode &&
			im.trustOption == im.lastExecutedTrustOption)
		{
			CropHysteresisState probeCrop = im.cropState;
			bool probeCleared = false;
			const bool probeNonEmpty = UpdateCropWithHysteresis(probeCrop, in.pictureRect, effectivePicStatus, probeCleared);
			if (probeNonEmpty && !probeCleared && probeCrop.activeRect == im.lastExecutedActiveRect)
			{
				im.IncrementSilentReason(&SilentReasonCounts::samePairReused);
				return finish(PrepareResult::ReuseSamePair);
			}
		}

		// Spec Section 7 + M-02: Gap pair or discontinuity -> clear.
		// No skipped-unknown bypass: retrying the same pair preserves in.fromSeq == im.lastToSeq and resumes
		// immediately active; skipping ahead past a permanently skipped pair triggers ForgetHistory("waiting")
		// so Hold and Meas never bridge across a missing displacement or stale past residuals.
		if (in.fromSeq != 0 && in.toSeq != 0)
		{
			if (in.toSeq != in.fromSeq + 1u)
			{
				im.IncrementSilentReason(&SilentReasonCounts::gap);
				ForgetHistory("waiting");
				return finish(PrepareResult::Silent);
			}
			if (im.lastToSeq != 0 && in.fromSeq != im.lastToSeq)
				ForgetHistory("waiting");
		}

		// Spec Section 7 + Entry #40 Should-Fix 5 + M-20/M-21: Active picture area with half-block hysteresis (8 px at 1080p).
		bool cropClearedHistory = false;
		const bool cropNonEmpty = UpdateCropWithHysteresis(im.cropState, in.pictureRect, effectivePicStatus, cropClearedHistory);
		if (cropClearedHistory)
		{
			const CropHysteresisState savedCrop = im.cropState;
			ForgetHistory("waiting");
			im.cropState = savedCrop;
		}
		if (!cropNonEmpty)
		{
			im.IncrementSilentReason(&SilentReasonCounts::emptyPictureArea);
			ForgetHistory("waiting");
			return finish(PrepareResult::Silent);
		}

		// Lazy D3D11_1 resource adoption / bounded spread / sync init ONLY once eligible to run.
		if (!im.EnsureInitialized(in.gpu ? in.gpu : im.gpu))
		{
			if (im.sessionDisabled.load(std::memory_order_acquire))
				im.IncrementSilentReason(&SilentReasonCounts::sessionDisabled);
			else
			{
				im.IncrementSilentReason(&SilentReasonCounts::warmingUp);
				im.SetSilentStatus("warming up");
			}
			return finish(PrepareResult::Silent);
		}
		// If EnsureInitialized released resources for a GPU device recreate, re-commit this pair's crop.
		if (!im.cropState.hasCommitted)
		{
			bool reinitCleared = false;
			if (!UpdateCropWithHysteresis(im.cropState, in.pictureRect, effectivePicStatus, reinitCleared))
			{
				im.IncrementSilentReason(&SilentReasonCounts::emptyPictureArea);
				ForgetHistory("waiting");
				return finish(PrepareResult::Silent);
			}
		}

		return finish(PrepareResult::RunGpu);
	}

	bool SceneCameraEngine::RunFit(const PairInput& in, bool& outHistoryReady)
	{
		outHistoryReady = false;
		if (!m_impl)
			return false;
		Impl& im = *m_impl;
		if (!im.ready)
		{
			im.RecordExecuteFailure("RunFit called while engine not ready");
			return false;
		}
		if (!FlowHasSceneCameraInputs(in.flow))
		{
			im.RecordExecuteFailure("RunFit missing NVIDIA flow inputs");
			return false;
		}

		ComputeStateScopeGuard unbind(im.ctx);
		UnbindComputeState(im.ctx.Get());

		if (im.gpuResetPending)
			im.ClearGpuTemporalState();

		if (im.overlayMaskDirty)
		{
			im.overlayMaskDirty = false;
			if (im.overlayMaskActive && im.pendingOverlayMask.size() == static_cast<size_t>(kBlockCount))
				im.ctx->UpdateSubresource(im.overlayMaskBuf.Get(), 0, nullptr, im.pendingOverlayMask.data(), 0, 0);
		}

		const int pairIndex = im.pairCursor;
		const int slot = pairIndex % kRingSlots;
		const int slotA = pairIndex % kRingSlots;
		const int slotB = (pairIndex + 1) % kRingSlots;
		const int lagMax = ComputeLagMax(in.filmRateHz);
		const int lag = (std::min)(lagMax, pairIndex + 1);
		const bool historyReady = lag >= (std::min)(lagMax, 3);
		if (historyReady)
			im.afterCut = false;

		// Step 0: upload & preprocess each new 960 x 540 8-bit luma picture at most once.
		const uint8_t* const lumaA = in.flow->lumaFrom->data(); // PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 960x540 8-bit half-picture contract
		const uint8_t* const lumaB = in.flow->lumaTo->data();   // PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 960x540 8-bit half-picture contract
		auto uploadAndPreprocess = [&](int picSlot, uint64_t seq, const uint8_t* lumaPtr) -> bool { // PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 half-luma upload
			if (!im.lumaTracker.NeedsUpload(picSlot, seq, lumaPtr))
				return true;
			im.ctx->UpdateSubresource(im.pic[picSlot].t.Get(), 0, nullptr, lumaPtr, static_cast<UINT>(kHalfWidth), 0);
			ID3D11Buffer* cbs[2] = { im.cb0.Get(), im.cb1.Get() };
			ID3D11SamplerState* samplers[1] = { im.sampler.Get() };
			im.ctx->CSSetConstantBuffers(0, 2, cbs);
			im.ctx->CSSetSamplers(0, 1, samplers);
			if (!im.DispatchConv(im.pic[picSlot], im.tmp, kBlurX, 16u)) return false;
			if (!im.DispatchConv(im.tmp, im.soft[picSlot], kBlurY, 16u)) return false;
			if (!im.DispatchConv(im.pic[picSlot], im.sl[picSlot], kSlope, 17u)) return false;
			im.lumaTracker.MarkUploaded(picSlot, seq, lumaPtr);
			return true;
		};
		if (!uploadAndPreprocess(slotA, in.fromSeq, lumaA))
			return false;
		if (!uploadAndPreprocess(slotB, in.toSeq, lumaB))
			return false;

		// Populate constant buffers C0 (card.hlsl exact) and C1 (crop / overlay mask / trust / silent).
		im.cb0Data.W = static_cast<float>(kRefWidth);
		im.cb0Data.H = static_cast<float>(kRefHeight);
		im.cb0Data.slot = slot;
		im.cb0Data.lag = lag;
		im.cb0Data.P0 = 0;
		im.cb0Data.P1 = 0;
		im.cb0Data.P2 = 0;
		im.cb0Data.P3 = 0;
		im.cb0Data.useP = 1.0f;   // Spec Section 4: useP = 1
		im.cb0Data.chain = 0.0f;  // Spec Section 4: chain = 0, KQ = 0.15
		im.cb0Data.hasPrev = im.hasPrev ? 1.0f : 0.0f;
		im.cb0Data.dummy = 0.0f;

		im.cb1Data.picX0 = im.cropState.activeRect.x0;
		im.cb1Data.picY0 = im.cropState.activeRect.y0;
		im.cb1Data.picX1 = im.cropState.activeRect.x1;
		im.cb1Data.picY1 = im.cropState.activeRect.y1;
		im.cb1Data.hasPicRect = im.cropState.activeRect.cropped ? 1 : 0;
		im.cb1Data.useMask = im.overlayMaskActive ? 1 : 0;
		im.cb1Data.trustMode = static_cast<int32_t>(im.trustOption);
		im.cb1Data.silentOut = historyReady ? 0 : 1;
		if (!im.UploadCB1())
			return false;

		// Load NVIDIA vectors (240 x 135 S10.5 -> 1080p px) directly on GPU when shared textures exist.
		if (in.nvofFwdTex && in.nvofBwdTex && im.EnsureNvofSrvs(in.nvofFwdTex, in.nvofBwdTex))
		{
			im.BindPairResources(pairIndex, lag);
			ID3D11ShaderResourceView* nvofSrvs[2] = { im.cachedNvofSrv[0].Get(), im.cachedNvofSrv[1].Get() };
			im.ctx->CSSetShaderResources(8, 2, nvofSrvs);
			const bool okLoad = im.DispatchPass(kLoadVec, (kNvofCols + 7) / 8, (kNvofRows + 7) / 8);
			if (!okLoad)
				return false;
			ID3D11ShaderResourceView* nullNvof[2] = {};
			im.ctx->CSSetShaderResources(8, 2, nullNvof);
		}
		else
		{
			im.cpuVecScratch.resize(static_cast<size_t>(kNvofCellCount) * 4u);
			if (!ConvertNvofS105PairToRefPx(in.flow->forward.data(), in.flow->backward.data(), kNvofCellCount, im.cpuVecScratch.data()))
			{
				im.RecordExecuteFailure("RunFit failed converting NVIDIA S10.5 vectors");
				return false;
			}
			const UINT byteStart = static_cast<UINT>(slot * kNvofCellCount * 16);
			const UINT byteEnd = static_cast<UINT>((slot + 1) * kNvofCellCount * 16);
			const D3D11_BOX box{ byteStart, 0u, 0u, byteEnd, 1u, 1u };
			im.ctx->UpdateSubresource(im.bufs[0].b.Get(), 0, &box, im.cpuVecScratch.data(), 0, 0);
			im.BindPairResources(pairIndex, lag);
		}

		// Steps 1 & 2: both-ways check, block means, robust local motion.
		if (!im.DispatchPass(kMeans, 15, 9)) return false;
		if (!im.DispatchPass(kLocal, 15, 9)) return false;

		if (historyReady)
		{
			// Step 3: solid test over lag pairs.
			if (!im.DispatchPass(kHold, 15, 9)) return false;
			for (int i = 0; i < lag - 1; ++i)
			{
				if (!im.DispatchPass(kClear, 15, 9, 1 - (i & 1))) return false;
				if (!im.DispatchPass(kCarry, 15, 9, i)) return false;
			}
			if (!im.DispatchPass(kNeigh, 15, 9)) return false;
			if (!im.DispatchPass(kDense, 15, 9, 0)) return false;
			if (!im.DispatchPass(kDense, 15, 9, 1)) return false;
			if (!im.DispatchPass(kRows, 1, 67)) return false;
			if (!im.DispatchPass(kList, 1, 67)) return false;

			// Step 4: 128 tries + previous camera, then 8 weighted rounds.
			if (!im.DispatchPass(kTries, 129, 1)) return false;
			if (!im.DispatchPass(kBest, 1, 1)) return false;
			for (int i = 0; i < 8; ++i)
			{
				if (!im.DispatchPass(kFitSum, 15, 9, i)) return false;
				if (!im.DispatchRed(15, 9)) return false;
				if (!im.DispatchPass(kFitSolve, 1, 1, i)) return false;
			}

			// Step 5: sharpen on half pictures (3 updates + 1 final evaluation).
			if (!im.DispatchPass(kUse, 15, 9)) return false;
			for (int i = 0; i < 4; ++i)
			{
				if (!im.DispatchPass(kShSum, 30, 17)) return false;
				if (!im.DispatchRed(30, 17)) return false;
				if (!im.DispatchPass(kShSolve, 1, 1, 0, i == 3 ? 1 : 0)) return false;
			}
		}

		// [NEW] Check: validate finite camera & inverse, clear summary counters (preserves previous Hs[40..49] for Meas).
		ID3D11UnorderedAccessView* sumUav = im.summaryUav.Get();
		im.ctx->CSSetUnorderedAccessViews(20, 1, &sumUav, nullptr);
		if (!im.DispatchPass(kCheck, 1, 1))
			return false;

		im.lastFitPairIndex = pairIndex;
		im.lastFitLag = lag;
		im.lastFitHistoryReady = historyReady;
		outHistoryReady = historyReady;
		return true;
	}

	bool SceneCameraEngine::RunCorrection(
		const PairInput& in,
		bool historyReady,
		CorrectionMode mode,
		TrustOption trust,
		PairOutput& out)
	{
		out = PairOutput{};
		if (!m_impl)
			return false;
		Impl& im = *m_impl;
		if (!im.ready)
		{
			im.RecordExecuteFailure("RunCorrection called while engine not ready");
			return false;
		}
		if (im.lastFitPairIndex != im.pairCursor)
		{
			im.RecordExecuteFailure("RunCorrection called without matching RunFit");
			return false;
		}

		ComputeStateScopeGuard unbind(im.ctx);
		UnbindComputeState(im.ctx.Get());

		im.cb1Data.trustMode = static_cast<int32_t>(trust);
		im.cb1Data.silentOut = historyReady ? 0 : 1;
		if (!im.UploadCB1())
			return false;

		im.BindPairResources(im.lastFitPairIndex, im.lastFitLag);

		if (mode == CorrectionMode::CameraRule)
		{
			if (historyReady)
			{
				// [NEW] LoadMatcher: copy matcher field (120x68 -> rows 0..66) into Ui; row 68 left alone.
				ID3D11ShaderResourceView* mSrv = im.fieldIn.s.Get();
				im.ctx->CSSetShaderResources(10, 1, &mSrv);
				if (!im.DispatchPass(kLoadMatcher, 15, 9)) return false;
				ID3D11ShaderResourceView* nullSrv = nullptr;
				im.ctx->CSSetShaderResources(10, 1, &nullSrv);

				// Step 6: structure tensor, costs, fused measurement per block.
				if (!im.DispatchPass(kStruct, 15, 9)) return false;
				if (!im.DispatchPass(kCosts, 15, 9)) return false;
				if (!im.DispatchPass(kMeas, 15, 9)) return false;

				// Step 7: 2 rounds of multi-scale rings + self-check.
				for (int i = 0; i < 2; ++i)
				{
					if (!im.DispatchPass(kLev0, 15, 9)) return false;
					if (!im.DispatchPass(kLev, 15, 9, 1, 1)) return false;
					if (!im.DispatchPass(kLev, 15, 9, 2, 3)) return false;
					if (!im.DispatchPass(kLev, 15, 9, 3, 9)) return false;
					if (!im.DispatchPass(kGlob, 15, 9, 1)) return false;
					if (!im.DispatchRed(15, 9)) return false;
					if (!im.DispatchPass(kGlobEnd, 1, 1, 1)) return false;
					int d = 1;
					for (int j = 0; j < 4; ++j, d *= 3)
					{
						if (!im.DispatchPass(kRing, 15, 9, j, d)) return false;
						if (!im.DispatchPass(kGlob, 15, 9, 0, j)) return false;
						if (!im.DispatchRed(15, 9)) return false;
						if (!im.DispatchPass(kGlobEnd, 1, 1, 0, j)) return false;
					}
					if (!im.DispatchPass(kPrior, 15, 9)) return false;
				}
				if (!im.DispatchPass(kGlob, 15, 9, 2)) return false;
				if (!im.DispatchRed(15, 9)) return false;
				if (!im.DispatchPass(kGlobEnd, 1, 1, 2)) return false;

				// Step 8: final per-block decision.
				if (!im.DispatchPass(kFinal, 15, 9)) return false;
			}
			else
			{
				if (!im.DispatchPass(kThrough, 15, 9)) return false;
			}
		}

		// Step 9: commit camera state & inverse, and write/zero past backward residuals for the next pair
		// (runs for BOTH CameraRule and None so the kSceneCamera product and temporal memory stay valid).
		if (!im.DispatchPass(kEndPair, 1, 1)) return false;
		if (!im.DispatchPass(kPast, 15, 9)) return false;

		// [NEW] Write: output corrected field (row 68 untouched), auxiliary error + marks (1|2|4|8), and summary counts.
		ID3D11ShaderResourceView* mSrv = im.fieldIn.s.Get();
		ID3D11UnorderedAccessView* writeUavs[3] = { im.fieldOut.u.Get(), im.auxOut.u.Get(), im.summaryUav.Get() };
		im.ctx->CSSetShaderResources(10, 1, &mSrv);
		im.ctx->CSSetUnorderedAccessViews(18, 3, writeUavs, nullptr);
		const int applyCorrection = (mode == CorrectionMode::CameraRule) ? 1 : 0;
		if (!im.DispatchPass(kWrite, 15, 9, applyCorrection, 0))
			return false;

		// Unbind all compute shader slots BEFORE CopyResource readback and before returning to libplacebo.
		UnbindComputeState(im.ctx.Get());

		// Enqueue non-blocking async readback (zero CPU wait on the drawing thread).
		im.EnqueueReadback(in.fromSeq, in.toSeq, in.streamEra, historyReady, mode == CorrectionMode::CameraRule);

		im.pairCursor = im.lastFitPairIndex + 1;
		im.hasPrev = historyReady;
		im.lastFromSeq = in.fromSeq;
		im.lastToSeq = in.toSeq;
		im.lastEra = in.streamEra;
		im.lastEraValid = true;
		im.lastFieldModified = historyReady && (mode == CorrectionMode::CameraRule);
		im.lastPairActive = historyReady && (mode == CorrectionMode::CameraRule);
		im.lastAuxIntact = true;
		im.lastExecutedCorrectionMode = mode;
		im.lastExecutedTrustOption = trust;
		im.lastExecutedActiveRect = im.cropState.activeRect;

		out.fieldModified = im.lastFieldModified;
		out.auxValid = true;
		out.samePairReused = false;
		return true;
	}

	bool SceneCameraEngine::ExecutePreparedPair(const PairInput& in, PairOutput& out)
	{
		out = PairOutput{};
		if (!m_impl)
			return false;
		if (!m_impl->ready)
		{
			m_impl->RecordExecuteFailure("ExecutePreparedPair called while engine not ready");
			return false;
		}
		const auto execStart = std::chrono::steady_clock::now();
		bool historyReady = false;
		bool ok = false;
		if (RunFit(in, historyReady))
		{
			// Exactly ONE correction mode runs (Order item b: never two in a row).
			ok = RunCorrection(in, historyReady, m_impl->correctionMode, m_impl->trustOption, out);
		}
		if (!ok)
		{
			m_impl->lastPairActive = false;
			m_impl->lastAuxIntact = false;
		}
		const double execMs = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - execStart).count();
		{
			std::lock_guard<std::mutex> lock(m_impl->stateMutex);
			if (execMs > m_impl->timing.maxExecuteMs)
				m_impl->timing.maxExecuteMs = execMs;
			const double totalMs = m_impl->lastPrepareMs + execMs;
			if (totalMs > m_impl->timing.maxTotalStepMs)
				m_impl->timing.maxTotalStepMs = totalMs;
		}
		m_impl->lastPrepareMs = 0.0;
		return ok;
	}

	bool SceneCameraEngine::RecordOf(uint64_t toSeq, uint64_t streamEra, SceneCameraRecord& out) const
	{
		out = SceneCameraRecord{};
		if (!m_impl || toSeq == 0)
			return false;
		m_impl->PollReadbacks(false);
		std::lock_guard<std::mutex> lock(m_impl->stateMutex);
		for (size_t i = 0; i < kRecordRingSize; ++i)
		{
			const SceneCameraRecord& rec = m_impl->records[i];
			if (rec.toFrame == static_cast<int64_t>(toSeq) &&
				(streamEra == 0 || rec.streamEra == streamEra))
			{
				out = rec;
				return rec.valid;
			}
		}
		return false;
	}

	pl_tex SceneCameraEngine::FieldInTex() const noexcept
	{
		return (m_impl && m_impl->ready) ? m_impl->fieldInPl : nullptr;
	}

	pl_tex SceneCameraEngine::FieldOutTex() const noexcept
	{
		return (m_impl && m_impl->ready) ? m_impl->fieldOutPl : nullptr;
	}

	pl_tex SceneCameraEngine::AuxTex() const noexcept
	{
		return (m_impl && m_impl->ready) ? m_impl->auxOutPl : nullptr;
	}

	bool SceneCameraEngine::LastFieldModified() const noexcept
	{
		return m_impl && m_impl->ready && m_impl->lastFieldModified;
	}

	bool SceneCameraEngine::LastPairActive() const noexcept
	{
		return m_impl && m_impl->ready && m_impl->lastPairActive;
	}

	void SceneCameraEngine::SetCorrectionMode(CorrectionMode mode) noexcept
	{
		if (m_impl)
			m_impl->correctionMode = mode;
	}

	CorrectionMode SceneCameraEngine::GetCorrectionMode() const noexcept
	{
		return m_impl ? m_impl->correctionMode : CorrectionMode::CameraRule;
	}

	void SceneCameraEngine::SetTrustOption(TrustOption opt) noexcept
	{
		if (m_impl)
			m_impl->trustOption = opt;
	}

	TrustOption SceneCameraEngine::GetTrustOption() const noexcept
	{
		return m_impl ? m_impl->trustOption : TrustOption::A_KeepMatcher;
	}

	void SceneCameraEngine::SetOverlayMask(const uint32_t* mask8040)
	{
		if (!m_impl)
			return;
		if (!mask8040)
		{
			m_impl->overlayMaskActive = false;
			m_impl->overlayMaskDirty = false;
			m_impl->pendingOverlayMask.clear();
			return;
		}
		m_impl->pendingOverlayMask.assign(mask8040, mask8040 + kBlockCount);
		m_impl->overlayMaskActive = true;
		m_impl->overlayMaskDirty = true;
	}

	void SceneCameraEngine::NoteExternalFailure(const std::string& reason, bool fatal)
	{
		if (!m_impl)
			return;
		Impl& im = *m_impl;
		im.RecordExecuteFailure(reason, S_OK, fatal);
		if (!fatal && !im.sessionDisabled.load(std::memory_order_acquire))
		{
			// Clear temporal state without clobbering the visible execution-failed status text.
			im.pairCursor = 0;
			im.hasPrev = false;
			im.lastFromSeq = 0;
			im.lastToSeq = 0;
			im.lastFieldModified = false;
			im.lastPairActive = false;
			im.lastAuxIntact = false;
			im.cropState = CropHysteresisState{};
			im.lumaTracker.Reset();
			im.gpuResetPending = true;
			++im.clearEpoch;
			{
				std::lock_guard<std::mutex> lock(im.stateMutex);
				im.skippedUnknownSeqs.fill(Impl::SkippedUnknownEntry{});
				im.skippedUnknownWriteIdx = 0;
			}
		}
	}

	void SceneCameraEngine::SetPreferAsyncOrSpreadInit(bool on) noexcept
	{
		if (m_impl)
			m_impl->preferAsyncOrSpreadInit = on;
	}

	bool SceneCameraEngine::GetPreferAsyncOrSpreadInit() const noexcept
	{
		return m_impl && m_impl->preferAsyncOrSpreadInit;
	}

	std::string SceneCameraEngine::StatusText() const
	{
		if (!m_impl)
			return std::string();
		std::lock_guard<std::mutex> lock(m_impl->stateMutex);
		return m_impl->statusText;
	}

	bool SceneCameraEngine::SessionDisabled() const noexcept
	{
		return m_impl && m_impl->sessionDisabled.load(std::memory_order_acquire);
	}

	std::string SceneCameraEngine::SessionDisabledReason() const
	{
		if (!m_impl)
			return std::string();
		std::lock_guard<std::mutex> lock(m_impl->stateMutex);
		return m_impl->sessionDisabledReason;
	}

	uint64_t SceneCameraEngine::AllocatedVramBytes() const noexcept
	{
		return m_impl ? m_impl->allocatedBytes : 0u;
	}

	uint64_t SceneCameraEngine::ReadbackDropCount() const noexcept
	{
		return m_impl ? m_impl->readbackDropCount.load(std::memory_order_relaxed) : 0u;
	}

	uint64_t SceneCameraEngine::ReadbackErrorCount() const noexcept
	{
		return m_impl ? m_impl->readbackErrorCount.load(std::memory_order_relaxed) : 0u;
	}

	uint64_t SceneCameraEngine::ExecuteFailureCount() const noexcept
	{
		return m_impl ? m_impl->executeFailureCount.load(std::memory_order_relaxed) : 0u;
	}

	std::string SceneCameraEngine::LastExecuteError() const
	{
		if (!m_impl)
			return std::string();
		std::lock_guard<std::mutex> lock(m_impl->stateMutex);
		return m_impl->lastExecuteError;
	}

	SilentReasonCounts SceneCameraEngine::GetSilentReasonCounts() const
	{
		if (!m_impl)
			return SilentReasonCounts{};
		std::lock_guard<std::mutex> lock(m_impl->stateMutex);
		return m_impl->silentCounts;
	}

	uint64_t SceneCameraEngine::UnknownSceneVerdictCount() const noexcept
	{
		return m_impl ? m_impl->unknownSceneVerdictCount.load(std::memory_order_relaxed) : 0u;
	}

	TimingTelemetry SceneCameraEngine::GetTimingTelemetry() const
	{
		if (!m_impl)
			return TimingTelemetry{};
		std::lock_guard<std::mutex> lock(m_impl->stateMutex);
		return m_impl->timing;
	}

	void SceneCameraEngine::ResetTimingTelemetryForTest()
	{
		if (!m_impl)
			return;
		std::lock_guard<std::mutex> lock(m_impl->stateMutex);
		m_impl->timing = TimingTelemetry{};
		m_impl->lastPrepareMs = 0.0;
	}

	void SceneCameraEngine::FlushReadbacksForTest()
	{
		if (m_impl)
			m_impl->PollReadbacks(true);
	}
} // namespace VpSceneCamera
