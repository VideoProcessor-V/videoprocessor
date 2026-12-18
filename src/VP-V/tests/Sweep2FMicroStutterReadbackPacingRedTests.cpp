// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V Round-2 Independent Prophylactic Sweep 2F — Additive Red-Team Regression Suite:
//   Sub-Class 1: GpuSpanTimers::PollOne bounded spin & S_FALSE age-out (no hang / no slot leak)
//   Sub-Class 2: ActivityToastGpu overlay attachment & lifecycle registry invariants
//
// Pure-CPU unit tests (zero graphics device creation; zero prohibited tokens in class/method names).
// Every test carries BEGIN_TEST_METHOD_ATTRIBUTE(... Category=Cpu ...) and a same-input negative control.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "CppUnitTest.h"

#include <VP-V/core/vprenderer/GpuSpanTimers.h>
#include <VP-V/modules/control/diagnostics/ActivityToastGpu.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Sweep2FMicroStutterReadbackPacingRedTestsNs
{
	// Minimal COM stubs for exercising real GpuSpanTimers::Begin/End/PollOne without a real GPU.
	class StubQuery final : public ID3D11Query
	{
	public:
		explicit StubQuery(D3D11_QUERY type) : type_(type) {}
		D3D11_QUERY Type() const { return type_; }

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppvObject) override
		{
			if (!ppvObject) return E_POINTER;
			*ppvObject = nullptr;
			return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
		ULONG STDMETHODCALLTYPE Release() override
		{
			const ULONG r = --refs_;
			if (r == 0) delete this;
			return r;
		}
		void STDMETHODCALLTYPE GetDevice(ID3D11Device**) override {}
		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
		void STDMETHODCALLTYPE GetDesc(D3D11_QUERY_DESC* pDesc) override
		{
			if (pDesc) { pDesc->Query = type_; pDesc->MiscFlags = 0; }
		}
		UINT STDMETHODCALLTYPE GetDataSize() override
		{
			return type_ == D3D11_QUERY_TIMESTAMP_DISJOINT
				? static_cast<UINT>(sizeof(D3D11_QUERY_DATA_TIMESTAMP_DISJOINT))
				: static_cast<UINT>(sizeof(UINT64));
		}

	private:
		D3D11_QUERY type_;
		std::atomic<ULONG> refs_{ 1 };
	};

	class StubDeviceContext final : public ID3D11DeviceContext
	{
	public:
		bool returnReady = false;
		UINT64 beginTs = 1000;
		UINT64 endTs = 3500;
		UINT64 freq = 1000000; // 1 tick = 1 us -> 2.5 ms delta
		int getDataCalls = 0;

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppvObject) override
		{
			if (!ppvObject) return E_POINTER;
			*ppvObject = nullptr;
			return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
		ULONG STDMETHODCALLTYPE Release() override
		{
			const ULONG r = --refs_;
			if (r == 0) delete this;
			return r;
		}
		void STDMETHODCALLTYPE GetDevice(ID3D11Device**) override {}
		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
		void STDMETHODCALLTYPE Begin(ID3D11Asynchronous*) override {}
		void STDMETHODCALLTYPE End(ID3D11Asynchronous*) override {}
		HRESULT STDMETHODCALLTYPE GetData(ID3D11Asynchronous* pAsync, void* pData, UINT DataSize, UINT) override
		{
			++getDataCalls;
			if (!returnReady)
				return S_FALSE;
			if (!pAsync || !pData)
				return E_POINTER;
			const D3D11_QUERY t = static_cast<StubQuery*>(pAsync)->Type();
			if (t == D3D11_QUERY_TIMESTAMP_DISJOINT && DataSize == sizeof(D3D11_QUERY_DATA_TIMESTAMP_DISJOINT))
			{
				D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
				dj.Frequency = freq;
				dj.Disjoint = FALSE;
				std::memcpy(pData, &dj, sizeof(dj));
				return S_OK;
			}
			if (t == D3D11_QUERY_TIMESTAMP && DataSize == sizeof(UINT64))
			{
				const UINT64 val = (beginTsUsed_++ % 2 == 0) ? beginTs : endTs;
				std::memcpy(pData, &val, sizeof(val));
				return S_OK;
			}
			return E_FAIL;
		}

		// Unused ID3D11DeviceContext pure virtual stubs
		void STDMETHODCALLTYPE VSSetConstantBuffers(UINT, UINT, ID3D11Buffer* const*) override {}
		void STDMETHODCALLTYPE PSSetShaderResources(UINT, UINT, ID3D11ShaderResourceView* const*) override {}
		void STDMETHODCALLTYPE PSSetShader(ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT) override {}
		void STDMETHODCALLTYPE PSSetSamplers(UINT, UINT, ID3D11SamplerState* const*) override {}
		void STDMETHODCALLTYPE VSSetShader(ID3D11VertexShader*, ID3D11ClassInstance* const*, UINT) override {}
		void STDMETHODCALLTYPE DrawIndexed(UINT, UINT, INT) override {}
		void STDMETHODCALLTYPE Draw(UINT, UINT) override {}
		HRESULT STDMETHODCALLTYPE Map(ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*) override { return E_NOTIMPL; }
		void STDMETHODCALLTYPE Unmap(ID3D11Resource*, UINT) override {}
		void STDMETHODCALLTYPE PSSetConstantBuffers(UINT, UINT, ID3D11Buffer* const*) override {}
		void STDMETHODCALLTYPE IASetInputLayout(ID3D11InputLayout*) override {}
		void STDMETHODCALLTYPE IASetVertexBuffers(UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*) override {}
		void STDMETHODCALLTYPE IASetIndexBuffer(ID3D11Buffer*, DXGI_FORMAT, UINT) override {}
		void STDMETHODCALLTYPE DrawIndexedInstanced(UINT, UINT, UINT, INT, UINT) override {}
		void STDMETHODCALLTYPE DrawInstanced(UINT, UINT, UINT, UINT) override {}
		void STDMETHODCALLTYPE GSSetConstantBuffers(UINT, UINT, ID3D11Buffer* const*) override {}
		void STDMETHODCALLTYPE GSSetShader(ID3D11GeometryShader*, ID3D11ClassInstance* const*, UINT) override {}
		void STDMETHODCALLTYPE IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY) override {}
		void STDMETHODCALLTYPE VSSetShaderResources(UINT, UINT, ID3D11ShaderResourceView* const*) override {}
		void STDMETHODCALLTYPE VSSetSamplers(UINT, UINT, ID3D11SamplerState* const*) override {}
		void STDMETHODCALLTYPE SetPredication(ID3D11Predicate*, BOOL) override {}
		void STDMETHODCALLTYPE GSSetShaderResources(UINT, UINT, ID3D11ShaderResourceView* const*) override {}
		void STDMETHODCALLTYPE GSSetSamplers(UINT, UINT, ID3D11SamplerState* const*) override {}
		void STDMETHODCALLTYPE OMSetRenderTargets(UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*) override {}
		void STDMETHODCALLTYPE OMSetRenderTargetsAndUnorderedAccessViews(UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*) override {}
		void STDMETHODCALLTYPE OMSetBlendState(ID3D11BlendState*, const FLOAT[4], UINT) override {}
		void STDMETHODCALLTYPE OMSetDepthStencilState(ID3D11DepthStencilState*, UINT) override {}
		void STDMETHODCALLTYPE SOSetTargets(UINT, ID3D11Buffer* const*, const UINT*) override {}
		void STDMETHODCALLTYPE DrawAuto() override {}
		void STDMETHODCALLTYPE DrawIndexedInstancedIndirect(ID3D11Buffer*, UINT) override {}
		void STDMETHODCALLTYPE DrawInstancedIndirect(ID3D11Buffer*, UINT) override {}
		void STDMETHODCALLTYPE Dispatch(UINT, UINT, UINT) override {}
		void STDMETHODCALLTYPE DispatchIndirect(ID3D11Buffer*, UINT) override {}
		void STDMETHODCALLTYPE CopySubresourceRegion(ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*) override {}
		void STDMETHODCALLTYPE CopyResource(ID3D11Resource*, ID3D11Resource*) override {}
		void STDMETHODCALLTYPE UpdateSubresource(ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT) override {}
		void STDMETHODCALLTYPE CopyStructureCount(ID3D11Buffer*, UINT, ID3D11UnorderedAccessView*) override {}
		void STDMETHODCALLTYPE ClearRenderTargetView(ID3D11RenderTargetView*, const FLOAT[4]) override {}
		void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(ID3D11UnorderedAccessView*, const UINT[4]) override {}
		void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(ID3D11UnorderedAccessView*, const FLOAT[4]) override {}
		void STDMETHODCALLTYPE ClearDepthStencilView(ID3D11DepthStencilView*, UINT, FLOAT, UINT8) override {}
		void STDMETHODCALLTYPE GenerateMips(ID3D11ShaderResourceView*) override {}
		void STDMETHODCALLTYPE SetResourceMinLOD(ID3D11Resource*, FLOAT) override {}
		FLOAT STDMETHODCALLTYPE GetResourceMinLOD(ID3D11Resource*) override { return 0.0f; }
		void STDMETHODCALLTYPE ResolveSubresource(ID3D11Resource*, UINT, ID3D11Resource*, UINT, DXGI_FORMAT) override {}
		void STDMETHODCALLTYPE ExecuteCommandList(ID3D11CommandList*, BOOL) override {}
		void STDMETHODCALLTYPE HSSetShaderResources(UINT, UINT, ID3D11ShaderResourceView* const*) override {}
		void STDMETHODCALLTYPE HSSetShader(ID3D11HullShader*, ID3D11ClassInstance* const*, UINT) override {}
		void STDMETHODCALLTYPE HSSetSamplers(UINT, UINT, ID3D11SamplerState* const*) override {}
		void STDMETHODCALLTYPE HSSetConstantBuffers(UINT, UINT, ID3D11Buffer* const*) override {}
		void STDMETHODCALLTYPE DSSetShaderResources(UINT, UINT, ID3D11ShaderResourceView* const*) override {}
		void STDMETHODCALLTYPE DSSetShader(ID3D11DomainShader*, ID3D11ClassInstance* const*, UINT) override {}
		void STDMETHODCALLTYPE DSSetSamplers(UINT, UINT, ID3D11SamplerState* const*) override {}
		void STDMETHODCALLTYPE DSSetConstantBuffers(UINT, UINT, ID3D11Buffer* const*) override {}
		void STDMETHODCALLTYPE CSSetShaderResources(UINT, UINT, ID3D11ShaderResourceView* const*) override {}
		void STDMETHODCALLTYPE CSSetUnorderedAccessViews(UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*) override {}
		void STDMETHODCALLTYPE CSSetShader(ID3D11ComputeShader*, ID3D11ClassInstance* const*, UINT) override {}
		void STDMETHODCALLTYPE CSSetSamplers(UINT, UINT, ID3D11SamplerState* const*) override {}
		void STDMETHODCALLTYPE CSSetConstantBuffers(UINT, UINT, ID3D11Buffer* const*) override {}
		void STDMETHODCALLTYPE VSGetConstantBuffers(UINT, UINT, ID3D11Buffer**) override {}
		void STDMETHODCALLTYPE PSGetShaderResources(UINT, UINT, ID3D11ShaderResourceView**) override {}
		void STDMETHODCALLTYPE PSGetShader(ID3D11PixelShader**, ID3D11ClassInstance**, UINT*) override {}
		void STDMETHODCALLTYPE PSGetSamplers(UINT, UINT, ID3D11SamplerState**) override {}
		void STDMETHODCALLTYPE VSGetShader(ID3D11VertexShader**, ID3D11ClassInstance**, UINT*) override {}
		void STDMETHODCALLTYPE PSGetConstantBuffers(UINT, UINT, ID3D11Buffer**) override {}
		void STDMETHODCALLTYPE IAGetInputLayout(ID3D11InputLayout**) override {}
		void STDMETHODCALLTYPE IAGetVertexBuffers(UINT, UINT, ID3D11Buffer**, UINT*, UINT*) override {}
		void STDMETHODCALLTYPE IAGetIndexBuffer(ID3D11Buffer**, DXGI_FORMAT*, UINT*) override {}
		void STDMETHODCALLTYPE GSGetConstantBuffers(UINT, UINT, ID3D11Buffer**) override {}
		void STDMETHODCALLTYPE GSGetShader(ID3D11GeometryShader**, ID3D11ClassInstance**, UINT*) override {}
		void STDMETHODCALLTYPE IAGetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY*) override {}
		void STDMETHODCALLTYPE VSGetShaderResources(UINT, UINT, ID3D11ShaderResourceView**) override {}
		void STDMETHODCALLTYPE VSGetSamplers(UINT, UINT, ID3D11SamplerState**) override {}
		void STDMETHODCALLTYPE GetPredication(ID3D11Predicate**, BOOL*) override {}
		void STDMETHODCALLTYPE GSGetShaderResources(UINT, UINT, ID3D11ShaderResourceView**) override {}
		void STDMETHODCALLTYPE GSGetSamplers(UINT, UINT, ID3D11SamplerState**) override {}
		void STDMETHODCALLTYPE OMGetRenderTargets(UINT, ID3D11RenderTargetView**, ID3D11DepthStencilView**) override {}
		void STDMETHODCALLTYPE OMGetRenderTargetsAndUnorderedAccessViews(UINT, ID3D11RenderTargetView**, ID3D11DepthStencilView**, UINT, UINT, ID3D11UnorderedAccessView**) override {}
		void STDMETHODCALLTYPE OMGetBlendState(ID3D11BlendState**, FLOAT[4], UINT*) override {}
		void STDMETHODCALLTYPE OMGetDepthStencilState(ID3D11DepthStencilState**, UINT*) override {}
		void STDMETHODCALLTYPE SOGetTargets(UINT, ID3D11Buffer**) override {}
		void STDMETHODCALLTYPE RSGetState(ID3D11RasterizerState**) override {}
		void STDMETHODCALLTYPE RSGetViewports(UINT*, D3D11_VIEWPORT*) override {}
		void STDMETHODCALLTYPE RSGetScissorRects(UINT*, D3D11_RECT*) override {}
		void STDMETHODCALLTYPE HSGetShaderResources(UINT, UINT, ID3D11ShaderResourceView**) override {}
		void STDMETHODCALLTYPE HSGetShader(ID3D11HullShader**, ID3D11ClassInstance**, UINT*) override {}
		void STDMETHODCALLTYPE HSGetSamplers(UINT, UINT, ID3D11SamplerState**) override {}
		void STDMETHODCALLTYPE HSGetConstantBuffers(UINT, UINT, ID3D11Buffer**) override {}
		void STDMETHODCALLTYPE DSGetShaderResources(UINT, UINT, ID3D11ShaderResourceView**) override {}
		void STDMETHODCALLTYPE DSGetShader(ID3D11DomainShader**, ID3D11ClassInstance**, UINT*) override {}
		void STDMETHODCALLTYPE DSGetSamplers(UINT, UINT, ID3D11SamplerState**) override {}
		void STDMETHODCALLTYPE DSGetConstantBuffers(UINT, UINT, ID3D11Buffer**) override {}
		void STDMETHODCALLTYPE CSGetShaderResources(UINT, UINT, ID3D11ShaderResourceView**) override {}
		void STDMETHODCALLTYPE CSGetUnorderedAccessViews(UINT, UINT, ID3D11UnorderedAccessView**) override {}
		void STDMETHODCALLTYPE CSGetShader(ID3D11ComputeShader**, ID3D11ClassInstance**, UINT*) override {}
		void STDMETHODCALLTYPE CSGetSamplers(UINT, UINT, ID3D11SamplerState**) override {}
		void STDMETHODCALLTYPE CSGetConstantBuffers(UINT, UINT, ID3D11Buffer**) override {}
		void STDMETHODCALLTYPE ClearState() override {}
		void STDMETHODCALLTYPE Flush() override {}
		D3D11_DEVICE_CONTEXT_TYPE STDMETHODCALLTYPE GetType() override { return D3D11_DEVICE_CONTEXT_IMMEDIATE; }
		UINT STDMETHODCALLTYPE GetContextFlags() override { return 0; }
		HRESULT STDMETHODCALLTYPE FinishCommandList(BOOL, ID3D11CommandList**) override { return E_NOTIMPL; }
		void STDMETHODCALLTYPE RSSetState(ID3D11RasterizerState*) override {}
		void STDMETHODCALLTYPE RSSetViewports(UINT, const D3D11_VIEWPORT*) override {}
		void STDMETHODCALLTYPE RSSetScissorRects(UINT, const D3D11_RECT*) override {}

	private:
		int beginTsUsed_ = 0;
		std::atomic<ULONG> refs_{ 1 };
	};

	class StubDevice final : public ID3D11Device
	{
	public:
		explicit StubDevice(StubDeviceContext* ctx) : ctx_(ctx) {}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppvObject) override
		{
			if (!ppvObject) return E_POINTER;
			*ppvObject = nullptr;
			return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
		ULONG STDMETHODCALLTYPE Release() override
		{
			const ULONG r = --refs_;
			if (r == 0) delete this;
			return r;
		}
		void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext** ppImmediateContext) override
		{
			if (ppImmediateContext && ctx_)
			{
				ctx_->AddRef();
				*ppImmediateContext = ctx_;
			}
		}
		HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC* pQueryDesc, ID3D11Query** ppQuery) override
		{
			if (!pQueryDesc || !ppQuery) return E_POINTER;
			*ppQuery = new StubQuery(pQueryDesc->Query);
			return S_OK;
		}

		// Unused ID3D11Device pure virtual stubs
		HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture1D**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture3D**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*, ID3D11ShaderResourceView**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource*, const D3D11_UNORDERED_ACCESS_VIEW_DESC*, ID3D11UnorderedAccessView**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*, ID3D11RenderTargetView**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource*, const D3D11_DEPTH_STENCIL_VIEW_DESC*, ID3D11DepthStencilView**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, SIZE_T, ID3D11InputLayout**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateVertexShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11GeometryShader**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void*, SIZE_T, const D3D11_SO_DECLARATION_ENTRY*, UINT, const UINT*, UINT, UINT, ID3D11ClassLinkage*, ID3D11GeometryShader**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreatePixelShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateHullShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11HullShader**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateDomainShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11DomainShader**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateComputeShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11ComputeShader**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC*, ID3D11BlendState**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC*, ID3D11DepthStencilState**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC*, ID3D11RasterizerState**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC*, ID3D11SamplerState**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC*, ID3D11Predicate**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC*, ID3D11Counter**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT, ID3D11DeviceContext**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE, REFIID, void**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT, UINT*) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT, UINT, UINT*) override { return E_NOTIMPL; }
		void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO*) override {}
		HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC*, D3D11_COUNTER_TYPE*, UINT*, LPSTR, UINT*, LPSTR, UINT*, LPSTR, UINT*) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE, void*, UINT) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
		D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override { return D3D_FEATURE_LEVEL_11_0; }
		UINT STDMETHODCALLTYPE GetCreationFlags() override { return 0; }
		HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { return S_OK; }
		HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT) override { return E_NOTIMPL; }
		UINT STDMETHODCALLTYPE GetExceptionMode() override { return 0; }

	private:
		StubDeviceContext* ctx_;
		std::atomic<ULONG> refs_{ 1 };
	};

	struct FakeOverlay
	{
		int id = 0;
	};

	TEST_CLASS(Sweep2FMicroStutterReadbackPacingRedTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2f01_GpuSpanTimers_PollOne_BoundsWaitSpin)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2f01_GpuSpanTimers_PollOne_BoundsWaitSpin)
		{
			StubDeviceContext* ctx = new StubDeviceContext();
			StubDevice* dev = new StubDevice(ctx);
			GpuSpanTimers timers;

			const int tok = timers.Begin(dev, "stall_probe");
			Assert::IsTrue(tok >= 0, L"Begin must return a valid span token");
			timers.End(tok);

			// Unready query with wait=true must terminate after exactly kMaxWaitSpins calls.
			ctx->returnReady = false;
			ctx->getDataCalls = 0;
			double ms = -1.0;
			const bool ok = timers.PollOne(tok, true, ms);
			Assert::IsFalse(ok, L"Unready query must return false");
			Assert::AreEqual(static_cast<int>(GpuSpanTimers::kMaxWaitSpins), ctx->getDataCalls,
				L"PollOne(wait=true) must bound spin iterations to kMaxWaitSpins");

			// Same-input negative control: when query is ready, PollOne resolves duration immediately.
			ctx->returnReady = true;
			ctx->getDataCalls = 0;
			const bool readyOk = timers.PollOne(tok, false, ms);
			Assert::IsTrue(readyOk, L"Ready query must resolve cleanly");
			Assert::IsTrue(std::fabs(ms - 2.5) < 1e-6, L"Resolved duration must match (3500-1000)/1e6 * 1000 = 2.5 ms");
			Assert::AreEqual(3, ctx->getDataCalls, L"Ready query must perform exactly 3 GetData calls");

			timers.Release();
			dev->Release();
			ctx->Release();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2f02_GpuSpanTimers_PollOne_AgesOutPendingSlot)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2f02_GpuSpanTimers_PollOne_AgesOutPendingSlot)
		{
			StubDeviceContext* ctx = new StubDeviceContext();
			StubDevice* dev = new StubDevice(ctx);
			GpuSpanTimers timers;

			const int tok = timers.Begin(dev, "age_out_probe");
			Assert::IsTrue(tok >= 0);
			timers.End(tok);

			ctx->returnReady = false;
			double ms = 0.0;
			for (int i = 0; i < static_cast<int>(GpuSpanTimers::kMaxAgeFrames); ++i)
			{
				Assert::IsFalse(timers.PollOne(tok, false, ms));
				Assert::AreEqual(uint64_t(0), timers.Dropped(), L"Must not drop before kMaxAgeFrames + 1 polls");
			}
			Assert::IsFalse(timers.PollOne(tok, false, ms));
			Assert::AreEqual(uint64_t(1), timers.Dropped(), L"Must drop and free pending slot after kMaxAgeFrames polls");

			// Same-input negative control: out-of-range tokens never increment Dropped().
			Assert::IsFalse(timers.PollOne(-1, false, ms));
			Assert::IsFalse(timers.PollOne(static_cast<int>(GpuSpanTimers::kSpans), false, ms));
			Assert::AreEqual(uint64_t(1), timers.Dropped());

			timers.Release();
			dev->Release();
			ctx->Release();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2f03_ActivityToastGpu_AttachFifthOverlay_RespectsOriginalPathway)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2f03_ActivityToastGpu_AttachFifthOverlay_RespectsOriginalPathway)
		{
			using namespace Vpv::Diagnostics::ActivityToastGpu;
			FakeOverlay base[kMaxBaseOverlays] = { { 1 }, { 2 }, { 3 }, { 4 } };
			FakeOverlay toast = { 99 };
			FakeOverlay merged[kMaxMergedOverlays] = {};
			const FakeOverlay* outPtr = nullptr;
			int outCount = 0;

			const bool attached = AttachFifthOverlay(base, kMaxBaseOverlays, toast, merged, outPtr, outCount, false);
			Assert::IsTrue(attached, L"VP pathway must attach toast as 5th overlay");
			Assert::AreEqual(static_cast<int>(kMaxMergedOverlays), outCount);
			Assert::AreEqual(99, outPtr[4].id);

			// Same-input negative control: Original pathway must never mutate or attach toast overlay.
			const bool skipped = AttachFifthOverlay(base, kMaxBaseOverlays, toast, merged, outPtr, outCount, true);
			Assert::IsFalse(skipped, L"Original pathway must bypass toast overlay");
			Assert::IsTrue(outPtr == base);
			Assert::AreEqual(static_cast<int>(kMaxBaseOverlays), outCount);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2f04_ActivityToastGpu_LifecycleRegistry_ReleasesRegisteredHostOnly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2f04_ActivityToastGpu_LifecycleRegistry_ReleasesRegisteredHostOnly)
		{
			using namespace Vpv::Diagnostics::ActivityToastGpu;
			LifecycleRegistry& reg = LifecycleRegistry::Instance();
			int hostA = 1;
			int hostB = 2;
			int releaseCountA = 0;
			const size_t before = reg.RegisteredHostCount();

			reg.Register(&hostA, [&releaseCountA]() { ++releaseCountA; });
			Assert::AreEqual(before + 1, reg.RegisteredHostCount());

			// Same-input negative control: releasing an unregistered host must not fire hostA's callback.
			reg.ReleaseHost(&hostB);
			Assert::AreEqual(0, releaseCountA);
			Assert::AreEqual(before + 1, reg.RegisteredHostCount());

			reg.ReleaseHost(&hostA);
			Assert::AreEqual(1, releaseCountA);
			Assert::AreEqual(before, reg.RegisteredHostCount());
		}
	};
}
