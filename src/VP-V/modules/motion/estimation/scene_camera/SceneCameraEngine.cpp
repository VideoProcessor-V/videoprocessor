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

#include <libplacebo/d3d11.h>

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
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
		constexpr size_t kRecordRingSize = 16;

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
			bool expectedActive = false;
			bool correctionApplied = false;
		};

		void UnbindComputeState(ID3D11DeviceContext* ctx) noexcept
		{
			if (!ctx)
				return;
			ID3D11ShaderResourceView* nullSrvs[kNumSrvSlots] = {};
			ID3D11UnorderedAccessView* nullUavs[kNumUavSlots] = {};
			ID3D11Buffer* nullCbs[2] = {};
			ID3D11SamplerState* nullSamplers[1] = {};
			ctx->CSSetShader(nullptr, nullptr, 0);
			ctx->CSSetShaderResources(0, static_cast<UINT>(kNumSrvSlots), nullSrvs);
			ctx->CSSetUnorderedAccessViews(0, static_cast<UINT>(kNumUavSlots), nullUavs, nullptr);
			ctx->CSSetConstantBuffers(0, 2, nullCbs);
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
				D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS,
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
		bool hasActiveRect = false;
		ActiveBlockRect activeRect{};
		uint64_t clearEpoch = 1;
		int lastFitPairIndex = -1;
		int lastFitLag = 0;
		bool lastFitHistoryReady = false;

		CorrectionMode correctionMode = CorrectionMode::CameraRule;
		TrustOption trustOption = TrustOption::A_KeepMatcher;

		mutable std::mutex stateMutex;
		std::array<SceneCameraRecord, kRecordRingSize> records{};
		size_t recordWriteIdx = 0;
		std::string statusText = "none: waiting";
		std::atomic<bool> sessionDisabled{ false };
		std::string sessionDisabledReason;
		std::string lastExecuteError;
		std::atomic<uint64_t> readbackDropCount{ 0 };
		std::atomic<uint64_t> readbackErrorCount{ 0 };
		std::atomic<uint64_t> executeFailureCount{ 0 };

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

		void SetStatusLocked(const std::string& text)
		{
			statusText = text;
		}

		void SetSilentStatus(const char* reason)
		{
			std::lock_guard<std::mutex> lock(stateMutex);
			if (sessionDisabled.load(std::memory_order_acquire))
				return;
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
			allocatedBytes = 0;
			lastFieldModified = false;
			lastFromSeq = 0;
			lastToSeq = 0;
			pairCursor = 0;
			hasPrev = false;
			lumaTracker.Reset();
		}

		bool CreateTex(int w, int h, DXGI_FORMAT fmt, UINT bytesPerTexel, UINT extraBind, const void* zeroInit, Tex2D& out, std::string& err, const char* label)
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

			HRESULT hr = device->CreateTexture2D(&d, zeroInit ? &initData : nullptr, &out.t);
			if (FAILED(hr))
			{
				err = FormatHr(std::string("CreateTexture2D failed for ").append(label).c_str(), hr);
				return false;
			}
			hr = device->CreateShaderResourceView(out.t.Get(), nullptr, &out.s);
			if (FAILED(hr))
			{
				err = FormatHr(std::string("CreateShaderResourceView failed for ").append(label).c_str(), hr);
				return false;
			}
			hr = device->CreateUnorderedAccessView(out.t.Get(), nullptr, &out.u);
			if (FAILED(hr))
			{
				err = FormatHr(std::string("CreateUnorderedAccessView failed for ").append(label).c_str(), hr);
				return false;
			}
			out.bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * static_cast<uint64_t>(bytesPerTexel);
			return true;
		}

		bool CreateStructuredBuf(int count, int stride, const void* zeroInit, StructBuf& out, std::string& err, const char* label)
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

			HRESULT hr = device->CreateBuffer(&d, zeroInit ? &initData : nullptr, &out.b);
			if (FAILED(hr))
			{
				err = FormatHr(std::string("CreateBuffer failed for ").append(label).c_str(), hr);
				return false;
			}
			hr = device->CreateUnorderedAccessView(out.b.Get(), nullptr, &out.u);
			if (FAILED(hr))
			{
				err = FormatHr(std::string("CreateUnorderedAccessView failed for ").append(label).c_str(), hr);
				return false;
			}
			out.bytes = byteWidth;
			return true;
		}

		bool EnsureInitialized(pl_gpu activeGpu)
		{
			if (sessionDisabled.load(std::memory_order_acquire))
				return false;
			if (ready && gpu == activeGpu)
				return true;
			if (ready && gpu != activeGpu)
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
			if (d3d->device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_1)
			{
				LatchSessionDisabled("requires Direct3D 11.1");
				return false;
			}
			if (!AreSceneCameraShadersReady())
				return false;

			device = d3d->device;
			device->GetImmediateContext(&ctx);
			if (!ctx)
			{
				LatchSessionDisabled("no Direct3D 11 immediate context");
				return false;
			}

			// Create all 37 compute shaders strictly from the precompiled warm-up cache (never D3DCompile on draw thread).
			{
				EngineBlobCache& cache = SharedEngineBlobCache();
				std::lock_guard<std::mutex> lock(cache.mutex);
				if (!cache.ready.load(std::memory_order_relaxed))
				{
					device.Reset();
					ctx.Reset();
					return false;
				}
				for (int i = 0; i < kEngineShaderCount; ++i)
				{
					const HRESULT hr = device->CreateComputeShader(
						cache.blobs[i]->GetBufferPointer(),
						cache.blobs[i]->GetBufferSize(),
						nullptr,
						&shaders[i]);
					if (FAILED(hr))
					{
						LatchSessionDisabled(FormatHr("shader creation failed", hr));
						return false;
					}
				}
			}

			uint32_t maxInitBytes = static_cast<uint32_t>(kHalfWidth) * static_cast<uint32_t>(kHalfHeight) * 4u;
			for (int i = 0; i < kNumBuffers; ++i)
			{
				const uint32_t bytes = static_cast<uint32_t>(kBufCounts[i]) * static_cast<uint32_t>(kBufStrides[i]);
				if (bytes > maxInitBytes)
					maxInitBytes = bytes;
			}
			std::vector<uint32_t> zeroWords;
			try
			{
				zeroWords.assign((maxInitBytes + 3u) / 4u, 0u);
			}
			catch (...)
			{
				LatchSessionDisabled("out of system memory");
				return false;
			}

			std::string err;
			uint64_t totalBytes = 0;
			for (int i = 0; i < kNumBuffers; ++i)
			{
				char label[16] = {};
				std::snprintf(label, sizeof(label), "B[%d]", i);
				if (!CreateStructuredBuf(kBufCounts[i], kBufStrides[i], zeroWords.data(), bufs[i], err, label))
				{
					LatchSessionDisabled(err);
					return false;
				}
				uavTable[i] = bufs[i].u.Get();
				totalBytes += bufs[i].bytes;
			}

			// PRECISION-OK CAMERA-SPEC-2: half-picture scratch texture (R16_FLOAT, card.cpp:33 contract)
			if (!CreateTex(kHalfWidth, kHalfHeight, DXGI_FORMAT_R16_FLOAT, 2u, 0u, zeroWords.data(), tmp, err, "tmp"))
			{
				LatchSessionDisabled(err);
				return false;
			}
			totalBytes += tmp.bytes;

			for (int i = 0; i < kRingSlots; ++i)
			{
				char label[24] = {};
				std::snprintf(label, sizeof(label), "pic[%d]", i);
				// PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 960x540 8-bit half-picture contract
				if (!CreateTex(kHalfWidth, kHalfHeight, DXGI_FORMAT_R8_UNORM, 1u, 0u, zeroWords.data(), pic[i], err, label))
				{
					LatchSessionDisabled(err);
					return false;
				}
				totalBytes += pic[i].bytes;

				std::snprintf(label, sizeof(label), "soft[%d]", i);
				// PRECISION-OK CAMERA-SPEC-2: solid-test blurred half-picture texture (card.cpp:33)
				if (!CreateTex(kHalfWidth, kHalfHeight, DXGI_FORMAT_R16_FLOAT, 2u, 0u, zeroWords.data(), soft[i], err, label))
				{
					LatchSessionDisabled(err);
					return false;
				}
				totalBytes += soft[i].bytes;

				std::snprintf(label, sizeof(label), "sl[%d]", i);
				// PRECISION-OK CAMERA-SPEC-2: Scharr slope half-picture texture (card.cpp:33)
				if (!CreateTex(kHalfWidth, kHalfHeight, DXGI_FORMAT_R16G16_FLOAT, 4u, 0u, zeroWords.data(), sl[i], err, label))
				{
					LatchSessionDisabled(err);
					return false;
				}
				totalBytes += sl[i].bytes;
			}

			// Native D3D11 textures wrapped for libplacebo (120 x 68 RGBA32F: fieldIn, fieldOut, auxOut).
			if (!CreateTex(kMatcherFieldCols, kMatcherFieldRows, DXGI_FORMAT_R32G32B32A32_FLOAT, 16u, D3D11_BIND_RENDER_TARGET, zeroWords.data(), fieldIn, err, "fieldIn") ||
				!CreateTex(kMatcherFieldCols, kMatcherFieldRows, DXGI_FORMAT_R32G32B32A32_FLOAT, 16u, D3D11_BIND_RENDER_TARGET, zeroWords.data(), fieldOut, err, "fieldOut") ||
				!CreateTex(kMatcherFieldCols, kMatcherFieldRows, DXGI_FORMAT_R32G32B32A32_FLOAT, 16u, D3D11_BIND_RENDER_TARGET, zeroWords.data(), auxOut, err, "auxOut"))
			{
				LatchSessionDisabled(err);
				return false;
			}
			totalBytes += fieldIn.bytes + fieldOut.bytes + auxOut.bytes;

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

			// Summary raw byte-address UAV (16 bytes = 4 uint32s: active, replaced, onPlane, pad).
			{
				D3D11_BUFFER_DESC sd{};
				sd.ByteWidth = 16u;
				sd.Usage = D3D11_USAGE_DEFAULT;
				sd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
				sd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
				D3D11_SUBRESOURCE_DATA init{};
				init.pSysMem = zeroWords.data();
				HRESULT hr = device->CreateBuffer(&sd, &init, &summaryBuf);
				if (FAILED(hr))
				{
					LatchSessionDisabled(FormatHr("CreateBuffer(summary) failed", hr));
					return false;
				}
				D3D11_UNORDERED_ACCESS_VIEW_DESC uvd{};
				uvd.Format = DXGI_FORMAT_R32_TYPELESS;
				uvd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				uvd.Buffer.FirstElement = 0;
				uvd.Buffer.NumElements = 4;
				uvd.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
				hr = device->CreateUnorderedAccessView(summaryBuf.Get(), &uvd, &summaryUav);
				if (FAILED(hr))
				{
					LatchSessionDisabled(FormatHr("CreateUnorderedAccessView(summary) failed", hr));
					return false;
				}
				totalBytes += 16u;
			}

			// Prepared unused overlay block mask (8040 uints, all 0 in V1; Spec Section 7).
			{
				const uint32_t maskBytes = static_cast<uint32_t>(kBlockCount) * sizeof(uint32_t);
				D3D11_BUFFER_DESC md{};
				md.ByteWidth = maskBytes;
				md.Usage = D3D11_USAGE_DEFAULT;
				md.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				md.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				md.StructureByteStride = sizeof(uint32_t);
				D3D11_SUBRESOURCE_DATA init{};
				init.pSysMem = zeroWords.data();
				HRESULT hr = device->CreateBuffer(&md, &init, &overlayMaskBuf);
				if (FAILED(hr))
				{
					LatchSessionDisabled(FormatHr("CreateBuffer(overlayMask) failed", hr));
					return false;
				}
				hr = device->CreateShaderResourceView(overlayMaskBuf.Get(), nullptr, &overlayMaskSrv);
				if (FAILED(hr))
				{
					LatchSessionDisabled(FormatHr("CreateShaderResourceView(overlayMask) failed", hr));
					return false;
				}
				totalBytes += maskBytes;
			}

			D3D11_SAMPLER_DESC samp{};
			samp.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
			samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
			samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
			samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			samp.MaxAnisotropy = 1;
			samp.ComparisonFunc = D3D11_COMPARISON_NEVER;
			HRESULT hr = device->CreateSamplerState(&samp, &sampler);
			if (FAILED(hr))
			{
				LatchSessionDisabled(FormatHr("CreateSamplerState failed", hr));
				return false;
			}

			D3D11_BUFFER_DESC cbd{};
			cbd.ByteWidth = sizeof(CardCameraCB);
			cbd.Usage = D3D11_USAGE_DYNAMIC;
			cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			hr = device->CreateBuffer(&cbd, nullptr, &cb0);
			if (FAILED(hr))
			{
				LatchSessionDisabled(FormatHr("CreateBuffer(CB0) failed", hr));
				return false;
			}
			cbd.ByteWidth = sizeof(SceneCameraCB1);
			hr = device->CreateBuffer(&cbd, nullptr, &cb1);
			if (FAILED(hr))
			{
				LatchSessionDisabled(FormatHr("CreateBuffer(CB1) failed", hr));
				return false;
			}
			totalBytes += sizeof(CardCameraCB) + sizeof(SceneCameraCB1);

			// Non-blocking async readback ring (zero CPU waits on the render thread).
			for (int i = 0; i < kReadbackSlots; ++i)
			{
				D3D11_BUFFER_DESC stHs{};
				stHs.ByteWidth = static_cast<UINT>(kCameraStateFloats * sizeof(float));
				stHs.Usage = D3D11_USAGE_STAGING;
				stHs.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				hr = device->CreateBuffer(&stHs, nullptr, &readbacks[i].stagingHs);
				if (FAILED(hr))
				{
					LatchSessionDisabled(FormatHr("CreateBuffer(stagingHs) failed", hr));
					return false;
				}
				D3D11_BUFFER_DESC stSum{};
				stSum.ByteWidth = 16u;
				stSum.Usage = D3D11_USAGE_STAGING;
				stSum.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				hr = device->CreateBuffer(&stSum, nullptr, &readbacks[i].stagingSummary);
				if (FAILED(hr))
				{
					LatchSessionDisabled(FormatHr("CreateBuffer(stagingSummary) failed", hr));
					return false;
				}
				D3D11_QUERY_DESC qd{};
				qd.Query = D3D11_QUERY_EVENT;
				hr = device->CreateQuery(&qd, &readbacks[i].eventQuery);
				if (FAILED(hr))
				{
					LatchSessionDisabled(FormatHr("CreateQuery(event) failed", hr));
					return false;
				}
				readbacks[i].pending = false;
			}

			allocatedBytes = totalBytes;
			ready = true;
			gpuResetPending = false;
			VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserCameraModel, true);
			VpSkeleton::VramUsers::Instance().DeclareFixed(this, VpSkeleton::kUserCameraModel, totalBytes);
			vramDeclared = true;
			return true;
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
					if (!sessionDisabled.load(std::memory_order_acquire))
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
		im.hasActiveRect = false;
		im.lumaTracker.Reset();
		im.gpuResetPending = true;
		++im.clearEpoch;
		im.afterCut = (reason != nullptr && std::strcmp(reason, "waiting after a cut") == 0);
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
		uint64_t earliestCut = 0;
		{
			std::lock_guard<std::mutex> lock(im.stateMutex);
			for (size_t i = 0; i < kRecordRingSize; ++i)
			{
				const SceneCameraRecord& rec = im.records[i];
				if (rec.toFrame <= 0)
					continue;
				if (streamEra != 0 && rec.streamEra != streamEra)
					continue;
				const uint64_t seq = static_cast<uint64_t>(rec.toFrame);
				if (isConfirmedCut(seq))
				{
					if (earliestCut == 0 || seq < earliestCut)
						earliestCut = seq;
				}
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
		im.PollReadbacks(false);

		if (im.sessionDisabled.load(std::memory_order_acquire))
			return PrepareResult::Silent;

		std::string compileErr;
		if (DidSceneCameraShaderCompileFail(&compileErr))
		{
			const std::string detail = TrimErrorForReason(compileErr);
			const std::string reason = detail.empty()
				? std::string("shader compile failed")
				: (std::string("shader compile failed: ") + detail);
			im.LatchSessionDisabled(reason);
			return PrepareResult::Silent;
		}
		if (!AreSceneCameraShadersReady())
		{
			im.SetSilentStatus("warming up");
			return PrepareResult::Silent;
		}

		// Spec Section 7: Repeated frame -> skip the pair, KEEP all memory; next real pair continues.
		if (in.isRepeat || (in.fromSeq != 0 && in.fromSeq == in.toSeq))
			return PrepareResult::Silent;

		// Spec Section 5: Same pair estimated twice -> reuse stored result, never advance memory twice.
		if (im.ready &&
			in.fromSeq != 0 && in.toSeq != 0 &&
			in.fromSeq == im.lastFromSeq && in.toSeq == im.lastToSeq &&
			im.lastEraValid && in.streamEra == im.lastEra)
		{
			return PrepareResult::ReuseSamePair;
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
			ForgetHistory("not used at this size");
			return PrepareResult::Silent;
		}

		// Spec Section 7: Film rate above 36 Hz (50/60p) -> silent.
		if (in.filmRateHz > kMaxFilmRateHz)
		{
			ForgetHistory("not used at this frame rate");
			return PrepareResult::Silent;
		}

		// Spec Section 5: dejudder_est_split on -> silent, shown.
		if (in.estSplit)
		{
			ForgetHistory("not used with split blocks");
			return PrepareResult::Silent;
		}

		// Spec Section 7: Cut -> pair across it silent, clear; withdraw from cut on.
		if (in.u7Cut)
		{
			WithdrawFromCut(in.toSeq, in.streamEra);
			return PrepareResult::Silent;
		}

		// Spec Section 7: Fade -> silent, clear.
		if (in.u7Fade)
		{
			ForgetHistory("off during a fade");
			return PrepareResult::Silent;
		}

		// Spec Section 7: Missing or late NVIDIA pair -> silent, clear, no replacement fit.
		if (!FlowHasSceneCameraInputs(in.flow))
		{
			ForgetHistory(!in.opticalFlowEnabled ? "needs NVIDIA motion" : "motion late");
			return PrepareResult::Silent;
		}

		// Spec Section 7: Gap pair or discontinuity -> clear.
		if (in.fromSeq != 0 && in.toSeq != 0)
		{
			if (in.toSeq != in.fromSeq + 1u)
			{
				ForgetHistory("waiting");
				return PrepareResult::Silent;
			}
			if (im.lastToSeq != 0 && in.fromSeq != im.lastToSeq)
			{
				ForgetHistory("waiting");
			}
		}

		// Spec Section 7: Active picture area (black bars) -> area changed: clear.
		const ActiveBlockRect rect = ComputeActiveBlockRect(
			in.pictureRect[0], in.pictureRect[1], in.pictureRect[2], in.pictureRect[3]);
		if (im.hasActiveRect && rect != im.activeRect)
			ForgetHistory("waiting");
		im.activeRect = rect;
		im.hasActiveRect = true;
		if (rect.Empty())
		{
			ForgetHistory("waiting");
			return PrepareResult::Silent;
		}

		// Lazy D3D11_1 resource allocation ONLY once eligible to run (off / warming / unsupported = 0 MB).
		if (!im.EnsureInitialized(in.gpu ? in.gpu : im.gpu))
			return PrepareResult::Silent;

		return PrepareResult::RunGpu;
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

		im.cb1Data.picX0 = im.activeRect.x0;
		im.cb1Data.picY0 = im.activeRect.y0;
		im.cb1Data.picX1 = im.activeRect.x1;
		im.cb1Data.picY1 = im.activeRect.y1;
		im.cb1Data.hasPicRect = im.activeRect.cropped ? 1 : 0;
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
		bool historyReady = false;
		if (!RunFit(in, historyReady))
			return false;
		// Exactly ONE correction mode runs (Order item b: never two in a row).
		return RunCorrection(in, historyReady, m_impl->correctionMode, m_impl->trustOption, out);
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
			im.hasActiveRect = false;
			im.lumaTracker.Reset();
			im.gpuResetPending = true;
			++im.clearEpoch;
		}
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
		return (m_impl && m_impl->ready) ? m_impl->allocatedBytes : 0u;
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

	void SceneCameraEngine::FlushReadbacksForTest()
	{
		if (m_impl)
			m_impl->PollReadbacks(true);
	}
} // namespace VpSceneCamera
