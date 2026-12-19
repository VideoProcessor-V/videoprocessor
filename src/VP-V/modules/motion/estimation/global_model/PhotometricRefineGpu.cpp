// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Global camera model: the GPU form of the direct photometric refinement (see PhotometricRefineGpu.h). The kernels
// (PhotometricRefineGpuShaders.inl) follow PhotometricRefine.cpp step by step; the CPU side here prepares the
// per-call tables (picture margin and inlier-block lookups per column / row, the inlier cells), dispatches every
// pass up front and, after the one readback, takes the final decisions with the CPU reference's own functions.
#include "PhotometricRefineGpu.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <VP-V/core/GpuAttribution.h>
#include <VP-V/core/vprenderer/GpuSpanTimers.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "GlobalModelGeometry.h"
#include <VP-V/core/RobustStatsShaders.h>

#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxguid.lib")   // IID_ID3D11ShaderReflection

namespace CameraModel
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

#include "PhotometricRefineGpuShaders.inl"

		enum Kernel
		{
			kClear, kCand, kThr, kRowCount, kRowPrefix, kCompact, kResid, kMedian, kNormal, kSolve, kVerify, kFinal, kGate, kPre,
			kStratCellCount, kStratQuota, kStratPhaseA, kStratGlobThr, kKernels
		};
		const char* const kEntry[kKernels] = {
			"CSClear", "CSCand", "CSThr", "CSRowCount", "CSRowPrefix", "CSCompact", "CSResid", "CSMedian", "CSNormal", "CSSolve", "CSVerify", "CSFinal",
			"CSGate", "CSPre",
			"CSStratCellCount", "CSStratQuota", "CSStratPhaseA", "CSStratGlobThr"
		};

		// State slots (uint2 each), as the HLSL.
		const int kStop = 0, kFlags = 1, kCounts = 2, kPass = 4, kP = 5, kGain = 14, kOffset = 15, kSigma = 16, kLast = 17, kBefore = 18,
			kAfter = 19, kBoth = 20, kP0 = 22, kFilt = 31, kStrat = 32, kStrat2 = 33, kStateSlots = 34;
		const int kMaxWidth = 8191, kMaxHeight = 2304;   // 13-bit packed column; the row-prefix kernel's groupshared rows

		// Exact 2D central-difference white-noise SD attenuation of [1 2 1]/4 (x) [1 2 1]/4 (matches PhotometricRefine.cpp).
		inline double BinomialGradientAttenuation()
		{
			return std::sqrt(15.0 / 128.0);
		}
		constexpr double kBinomialWhiteNoiseSd = 3.0 / 8.0;
		constexpr double kBinomialWhiteNoiseInvSd = 8.0 / 3.0;
		constexpr double kBinomialWhiteNoiseInvVar = kBinomialWhiteNoiseInvSd * kBinomialWhiteNoiseInvSd;

		// Indirect dispatch argument buffer slot indices (each slot = 3 x uint32_t = 12 bytes).
		enum IndirectFiltSlot
		{
			kIndFiltPre = 0,
			kIndFiltClear = 1,
			kIndFiltCand = 2,
			kIndFiltOne = 3,
			kIndFiltCells = 4,
			kIndFiltRows = 5,
			kIndFiltResid = 6,
			kIndFiltCount = 7
		};
		enum IndirectGnSlot
		{
			kIndGnNormal = 0,
			kIndGnResid = 1,
			kIndGnCount = 2
		};

		// Active-picture integer luma tap bounds [xLo, xHi] x [yLo, yHi] (inclusive), matching PhotometricRefine.cpp.
		inline bool ActivePictureTapBounds(const Rect& pic, double s, int w, int h,
			int& xLo, int& yLo, int& xHi, int& yHi)
		{
			xLo = (std::max)(0, static_cast<int>(std::ceil(pic.left / s - 0.5)));
			yLo = (std::max)(0, static_cast<int>(std::ceil(pic.top / s - 0.5)));
			xHi = (std::min)(w - 1, static_cast<int>(std::floor(std::nextafter(pic.right / s - 0.5, -HUGE_VAL))));
			yHi = (std::min)(h - 1, static_cast<int>(std::floor(std::nextafter(pic.bottom / s - 0.5, -HUGE_VAL))));
			return (xHi - xLo + 1) >= 4 && (yHi - yLo + 1) >= 4;
		}

		struct CB
		{
			uint32_t w, h, useMask, gridW;
			uint32_t bicubic, nGeo, nPar, fade;
			uint32_t target, minPixels, maxIter, onlyIfFilt;
			uint32_t numGroups, candUntiled, tukeyBiweight, nCells;
			uint32_t cellsX, cellsY, satRaw, satFilt;
			uint32_t writeIndirect, pad0, pad1, pad2;
			uint32_t picXLo, picYLo, picXHi, picYHi;
			double s, invS;
			double inv2S, k;
			double cx, cy;
			double L, invL;
			double diag, invDiagPic;
			double minGrad, huberK;
			double minScale, convThr;
			double hw, hh;
			double minGradFilt, minScaleFilt;
		};
		static_assert(sizeof(CB) == 256 && sizeof(CB) % 16 == 0, "constant buffer size");
		static_assert(offsetof(CB, s) == 112, "CB 16-byte HLSL alignment");

		// The compiled kernels, once per process (D3DCompile of the double kernels takes seconds).
		struct Blobs
		{
			std::mutex lock;
			bool done = false;
			bool ok = false;
			std::string why;
			ComPtr<ID3DBlob> blob[kKernels];
		};
		// The one compile source: RobustStats::kMadToSigmaHlsl (VP_MAD_TO_SIGMA, the GPU twin of RobustStats::kMadToSigma,
		// core/RobustStatsShaders.h, C6-2 U24) followed by the kernel pieces.
		std::string RefineHlslSource()
		{
			std::string src = RobustStats::kMadToSigmaHlsl;
			for (size_t i = 0; i < sizeof(kRefineHlsl) / sizeof(kRefineHlsl[0]); ++i)
				src += kRefineHlsl[i];
			return src;
		}

		Blobs& SharedBlobs()
		{
			static Blobs b;
			return b;
		}

		bool CompileAll(std::string* why)
		{
			Blobs& b = SharedBlobs();
			std::lock_guard<std::mutex> guard(b.lock);
			if (!b.done)
			{
				b.done = true;
				b.ok = true;
				const std::string src = RefineHlslSource();
				const std::string preSrc = kPreHlsl;   // the pre-filter pass: its own source (UAV registers of its own)
				const std::string stratSrc = kStratHlsl;   // Mechanism 3C spatial stratification passes (u0 = uCellInfo)
				for (int e = 0; e < kKernels && b.ok; ++e)
				{
					ComPtr<ID3DBlob> err;
					const std::string& kernelSrc = (e == kPre) ? preSrc : ((e >= kStratCellCount) ? stratSrc : src);
					const HRESULT hr = D3DCompile(kernelSrc.data(), kernelSrc.size(), "PhotometricRefineGpu", nullptr, nullptr, kEntry[e], "cs_5_0",
						D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b.blob[e], &err);
					if (FAILED(hr))
					{
						b.ok = false;
						b.why = std::string("kernel ") + kEntry[e] + " did not compile";
						if (err)
							b.why += std::string(": ") + std::string(static_cast<const char*>(err->GetBufferPointer()), err->GetBufferSize());
						break;
					}
					ComPtr<ID3D11ShaderReflection> refl;
					if (SUCCEEDED(D3DReflect(b.blob[e]->GetBufferPointer(), b.blob[e]->GetBufferSize(), IID_ID3D11ShaderReflection,
						reinterpret_cast<void**>(refl.GetAddressOf()))))
					{
						if (refl->GetRequiresFlags() & D3D_SHADER_REQUIRES_11_1_DOUBLE_EXTENSIONS)
						{
							b.ok = false;
							b.why = std::string("kernel ") + kEntry[e] + " needs the 11.1 double extensions";
						}
					}
				}
			}
			if (!b.ok && why)
				*why = b.why;
			return b.ok;
		}

		double MsSince(std::chrono::steady_clock::time_point t0)
		{
			return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		}

		bool ParamsFiniteGpu(const Params& p)
		{
			for (int i = 0; i < 9; ++i)
				if (!IsFiniteBits(p.h[i]))
					return false;
			return true;
		}

		double LoadD(const uint32_t* slot)
		{
			uint64_t bits = static_cast<uint64_t>(slot[0]) | (static_cast<uint64_t>(slot[1]) << 32);
			double d;
			std::memcpy(&d, &bits, sizeof(d));
			return d;
		}
		void StoreD(uint32_t* slot, double d)
		{
			uint64_t bits;
			std::memcpy(&bits, &d, sizeof(bits));
			slot[0] = static_cast<uint32_t>(bits);
			slot[1] = static_cast<uint32_t>(bits >> 32);
		}
	}

	std::string RefineHlslSourceForTest()
	{
		return RefineHlslSource();
	}

	// ---- input: CPU upload --------------------------------------------------------------------------------------

	struct RefineUploadInput::Tex
	{
		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11Texture2D> tex[2];
		ComPtr<ID3D11ShaderResourceView> srv[2];
		uint64_t id[2] = { 0, 0 };
		int w = 0, h = 0;
		bool r16 = false;
	};

	RefineUploadInput::RefineUploadInput() : m_tex(new Tex()) {}
	RefineUploadInput::~RefineUploadInput() { delete m_tex; }

	uint64_t RefineUploadInput::AllocatedVramBytes() const
	{
		if (!m_tex || m_tex->w <= 0 || m_tex->h <= 0)
			return 0;
		const uint64_t plane = static_cast<uint64_t>(m_tex->w) * static_cast<uint64_t>(m_tex->h) * (m_tex->r16 ? 2u : 1u);
		uint64_t total = 0;
		for (int i = 0; i < 2; ++i)
			if (m_tex->tex[i])
				total += plane;
		return total;
	}

	void RefineUploadInput::InvalidateCache()
	{
		m_tex->id[0] = 0;
		m_tex->id[1] = 0;
	}

	bool RefineUploadInput::Init(ID3D11Device* device, std::string* why)
	{
		if (!device)
		{
			if (why) *why = "no device";
			return false;
		}
		m_tex->device = device;
		InvalidateCache();
		return true;
	}

	bool RefineUploadInput::Prepare(ID3D11DeviceContext* context, RefineGpuLuma* out, std::string* why)
	{
		m_uploadMs = 0;
		m_lastUploadedPlanes = 0;
		const LumaPlane& a = m_view.from;
		const LumaPlane& b = m_view.to;
		if (!m_tex->device || !context || !out || !a.Valid() || !b.Valid() || (a.data8 != nullptr) != (b.data8 != nullptr)
			|| a.width != b.width || a.height != b.height)
		{
			if (why) *why = "no luma pair";
			return false;
		}
		const bool r16 = a.data16 != nullptr;
		if (!m_tex->tex[0] || m_tex->w != a.width || m_tex->h != a.height || m_tex->r16 != r16)
		{
			for (int i = 0; i < 2; ++i)
			{
				m_tex->srv[i].Reset();
				m_tex->tex[i].Reset();
				m_tex->id[i] = 0;
			}
			m_tex->w = 0;
			m_tex->h = 0;
			m_tex->r16 = false;
			D3D11_TEXTURE2D_DESC td = {};
			td.Width = static_cast<UINT>(a.width);
			td.Height = static_cast<UINT>(a.height);
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = r16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R8_UINT;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			for (int i = 0; i < 2; ++i)
			{
				if (FAILED(m_tex->device->CreateTexture2D(&td, nullptr, &m_tex->tex[i]))
					|| FAILED(m_tex->device->CreateShaderResourceView(m_tex->tex[i].Get(), nullptr, &m_tex->srv[i])))
				{
					for (int k = 0; k < 2; ++k)
					{
						m_tex->srv[k].Reset();
						m_tex->tex[k].Reset();
						m_tex->id[k] = 0;
					}
					if (why) *why = "luma texture creation failed";
					return false;
				}
			}
			m_tex->w = a.width;
			m_tex->h = a.height;
			m_tex->r16 = r16;
		}
		const auto t0 = std::chrono::steady_clock::now();
		const UINT elem = r16 ? 2u : 1u;
		// GEM-142 (MC-PHOTO / P0-5): swap tex[0] <-> tex[1] ONLY on a verified consecutive frame-id pair
		// (m_fromId != 0 && m_toId != 0 && m_fromId != m_toId); unverified calls always upload both planes.
		const bool verified = m_fromId != 0 && m_toId != 0 && m_fromId != m_toId;
		if (verified && m_tex->id[0] == m_fromId && m_tex->id[1] == m_toId)
		{
			m_lastUploadedPlanes = 0;
		}
		else if (verified && m_tex->id[1] == m_fromId)
		{
			std::swap(m_tex->tex[0], m_tex->tex[1]);
			std::swap(m_tex->srv[0], m_tex->srv[1]);
			std::swap(m_tex->id[0], m_tex->id[1]);
			context->UpdateSubresource(m_tex->tex[1].Get(), 0, nullptr, r16 ? static_cast<const void*>(b.data16) : b.data8,
				static_cast<UINT>(b.stride) * elem, 0);
			m_tex->id[1] = m_toId;
			m_lastUploadedPlanes = 1;
		}
		else
		{
			context->UpdateSubresource(m_tex->tex[0].Get(), 0, nullptr, r16 ? static_cast<const void*>(a.data16) : a.data8,
				static_cast<UINT>(a.stride) * elem, 0);
			context->UpdateSubresource(m_tex->tex[1].Get(), 0, nullptr, r16 ? static_cast<const void*>(b.data16) : b.data8,
				static_cast<UINT>(b.stride) * elem, 0);
			m_tex->id[0] = verified ? m_fromId : 0;
			m_tex->id[1] = verified ? m_toId : 0;
			m_lastUploadedPlanes = 2;
		}
		m_uploadMs = MsSince(t0);
		out->from = m_tex->srv[0].Get();
		out->to = m_tex->srv[1].Get();
		out->width = a.width;
		out->height = a.height;
		out->r16 = r16;
		out->sourcePxPerPixel = m_view.sourcePxPerPixel;
		out->codeScale = m_view.codeScale;
		return true;
	}

	// ---- the refiner --------------------------------------------------------------------------------------------

	struct PhotometricRefinerGpu::Impl
	{
		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11ComputeShader> cs[kKernels];
		ComPtr<ID3D11Buffer> cb, cbFilt;

		struct Buf
		{
			ComPtr<ID3D11Buffer> buf;
			ComPtr<ID3D11UnorderedAccessView> uav;
			ComPtr<ID3D11ShaderResourceView> srv;
			UINT count = 0, stride = 0;
		};
		Buf bin, hist, row, pts, res, part, state, ptGeom;   // u0..u7 (bin also t5 SRV)
		Buf filtA, filtB;                                    // pre-filtered planes: u0 / u1 of CSPre, then t6 / t7
		Buf colBx, rowBy, cell;                              // t2..t4
		Buf colCell, rowCell, cellRect, cellInfo;            // Mechanism 3C (allocated only when nCells > 1): t8..t10 / u0 in kStratHlsl
		Buf indirectFilt, indirectGn;                        // DRAWINDIRECT_ARGS buffers: skip S_FILT==0 passes & post-convergence GN passes
		ComPtr<ID3D11Buffer> staging;
		ComPtr<ID3D11Query> done;
		GpuSpanTimers gpuTimers;
		int timingToken = -1;

		// GEM-220 (MISS-motion-5): colTab/rowTab cache key covering EVERY input that determines them.
		struct TabKey
		{
			bool valid = false;
			int w = 0, h = 0;
			double s = 0, left = 0, top = 0, right = 0, bottom = 0, margin = 0;
			bool useMask = false;
			double blockSize = 0;
			int gridW = 0, gridH = 0;
			ID3D11Buffer* colBuf = nullptr;
			ID3D11Buffer* rowBuf = nullptr;
			bool operator==(const TabKey& o) const
			{
				return valid && o.valid && w == o.w && h == o.h && s == o.s
					&& left == o.left && top == o.top && right == o.right && bottom == o.bottom
					&& margin == o.margin && useMask == o.useMask
					&& (!useMask || (blockSize == o.blockSize && gridW == o.gridW && gridH == o.gridH))
					&& colBuf == o.colBuf && rowBuf == o.rowBuf;
			}
		} tabKey;

		// Cache key for Mechanism 3C spatial cell tables (colCell, rowCell, cellRect); unused when nCells <= 1.
		struct StratTabKey
		{
			bool valid = false;
			int w = 0, h = 0;
			double s = 0, left = 0, top = 0, right = 0, bottom = 0, margin = 0;
			bool useMask = false;
			double blockSize = 0;
			int gridW = 0, gridH = 0;
			int cellsX = 0, cellsY = 0;
			ID3D11Buffer* colCellBuf = nullptr;
			ID3D11Buffer* rowCellBuf = nullptr;
			ID3D11Buffer* cellRectBuf = nullptr;
			bool operator==(const StratTabKey& o) const
			{
				return valid && o.valid && w == o.w && h == o.h && s == o.s
					&& left == o.left && top == o.top && right == o.right && bottom == o.bottom
					&& margin == o.margin && useMask == o.useMask
					&& (!useMask || (blockSize == o.blockSize && gridW == o.gridW && gridH == o.gridH))
					&& cellsX == o.cellsX && cellsY == o.cellsY
					&& colCellBuf == o.colCellBuf && rowCellBuf == o.rowCellBuf && cellRectBuf == o.cellRectBuf;
			}
		} stratTabKey;

		// The pending call.
		bool pending = false;       // a submission is in flight
		bool isFinal = false;       // the result is already final (nothing queued)
		bool timed = false;
		RefineResult result;
		Params model;
		Rect picture;
		double s = 0, diag = 0;
		bool fade = false;
		std::vector<int32_t> colTab, rowTab;
		std::vector<uint32_t> cellTab;
		std::vector<uint32_t> colCellTab, rowCellTab, cellRectTab;
		std::vector<uint32_t> stateInit;

		// GEM-142: 16-bit typed R16_UINT buffer with both UAV (CSCand write) and SRV (CSRowCount/CSCompact read).
		bool EnsureTypedR16(Buf& b, UINT count, std::string* why)
		{
			if (count == 0)
				count = 1;
			if (b.buf && b.count >= count && b.stride == 2u)
				return true;
			b.buf.Reset();
			b.uav.Reset();
			b.srv.Reset();
			D3D11_BUFFER_DESC bd = {};
			bd.ByteWidth = count * 2u;
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			if (FAILED(device->CreateBuffer(&bd, nullptr, &b.buf)))
			{
				if (why) *why = "bin buffer creation failed";
				return false;
			}
			D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
			ud.Format = DXGI_FORMAT_R16_UINT;
			ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			ud.Buffer.NumElements = count;
			D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
			sd.Format = DXGI_FORMAT_R16_UINT;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = count;
			if (FAILED(device->CreateUnorderedAccessView(b.buf.Get(), &ud, &b.uav))
				|| FAILED(device->CreateShaderResourceView(b.buf.Get(), &sd, &b.srv)))
			{
				b.buf.Reset();
				b.uav.Reset();
				b.srv.Reset();
				if (why) *why = "bin view creation failed";
				return false;
			}
			b.count = count;
			b.stride = 2u;
			return true;
		}

		// A float plane written by CSPre (UAV) and read by every later kernel (SRV).
		bool EnsureFloatPlane(Buf& b, UINT count, std::string* why)
		{
			if (count == 0)
				count = 1;
			if (b.buf && b.count >= count && b.stride == 4u)
				return true;
			b.buf.Reset();
			b.uav.Reset();
			b.srv.Reset();
			D3D11_BUFFER_DESC bd = {};
			bd.ByteWidth = count * 4u;
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = 4u;
			D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
			ud.Format = DXGI_FORMAT_UNKNOWN;
			ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			ud.Buffer.NumElements = count;
			D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = count;
			if (FAILED(device->CreateBuffer(&bd, nullptr, &b.buf)) || FAILED(device->CreateUnorderedAccessView(b.buf.Get(), &ud, &b.uav))
				|| FAILED(device->CreateShaderResourceView(b.buf.Get(), &sd, &b.srv)))
			{
				b.buf.Reset();
				b.uav.Reset();
				b.srv.Reset();
				if (why) *why = "filtered plane creation failed";
				return false;
			}
			b.count = count;
			b.stride = 4u;
			return true;
		}

		// Structured buffer with both UAV and SRV (used for Mechanism 3C per-cell thresholds: u0 in kStratHlsl, t10 in CSRowCount/CSCompact).
		bool EnsureRwSrv(Buf& b, UINT count, UINT stride, std::string* why)
		{
			if (count == 0)
				count = 1;
			if (b.buf && b.count >= count && b.stride == stride)
				return true;
			b.buf.Reset();
			b.uav.Reset();
			b.srv.Reset();
			D3D11_BUFFER_DESC bd = {};
			bd.ByteWidth = count * stride;
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = stride;
			D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
			ud.Format = DXGI_FORMAT_UNKNOWN;
			ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			ud.Buffer.NumElements = count;
			D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = count;
			if (FAILED(device->CreateBuffer(&bd, nullptr, &b.buf)) || FAILED(device->CreateUnorderedAccessView(b.buf.Get(), &ud, &b.uav))
				|| FAILED(device->CreateShaderResourceView(b.buf.Get(), &sd, &b.srv)))
			{
				b.buf.Reset();
				b.uav.Reset();
				b.srv.Reset();
				if (why) *why = "rw-srv buffer creation failed";
				return false;
			}
			b.count = count;
			b.stride = stride;
			return true;
		}

		bool Ensure(Buf& b, UINT count, UINT stride, bool uav, std::string* why)
		{
			if (count == 0)
				count = 1;
			if (b.buf && b.count >= count && b.stride == stride)
				return true;
			b.buf.Reset();
			b.uav.Reset();
			b.srv.Reset();
			D3D11_BUFFER_DESC bd = {};
			bd.ByteWidth = count * stride;
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = uav ? D3D11_BIND_UNORDERED_ACCESS : D3D11_BIND_SHADER_RESOURCE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = stride;
			if (FAILED(device->CreateBuffer(&bd, nullptr, &b.buf)))
			{
				if (why) *why = "buffer creation failed";
				return false;
			}
			HRESULT hr;
			if (uav)
			{
				D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
				ud.Format = DXGI_FORMAT_UNKNOWN;
				ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				ud.Buffer.NumElements = count;
				hr = device->CreateUnorderedAccessView(b.buf.Get(), &ud, &b.uav);
			}
			else
			{
				D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
				sd.Format = DXGI_FORMAT_UNKNOWN;
				sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				sd.Buffer.NumElements = count;
				hr = device->CreateShaderResourceView(b.buf.Get(), &sd, &b.srv);
			}
			if (FAILED(hr))
			{
				b.buf.Reset();
				if (why) *why = "buffer view creation failed";
				return false;
			}
			b.count = count;
			b.stride = stride;
			return true;
		}

		bool EnsureIndirectArgs(Buf& b, UINT uintCount, std::string* why)
		{
			if (uintCount == 0)
				uintCount = 3;
			if (b.buf && b.count >= uintCount && b.stride == 4u)
				return true;
			b.buf.Reset();
			b.uav.Reset();
			b.srv.Reset();
			D3D11_BUFFER_DESC bd = {};
			bd.ByteWidth = uintCount * 4u;
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
			if (FAILED(device->CreateBuffer(&bd, nullptr, &b.buf)))
			{
				if (why) *why = "indirect dispatch buffer creation failed";
				return false;
			}
			D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
			ud.Format = DXGI_FORMAT_R32_UINT;
			ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			ud.Buffer.NumElements = uintCount;
			if (FAILED(device->CreateUnorderedAccessView(b.buf.Get(), &ud, &b.uav)))
			{
				b.buf.Reset();
				if (why) *why = "indirect dispatch view creation failed";
				return false;
			}
			b.count = uintCount;
			b.stride = 4u;
			return true;
		}

		void ReleaseResources()
		{
			for (int e = 0; e < kKernels; ++e)
				cs[e].Reset();
			cb.Reset();
			cbFilt.Reset();
			staging.Reset();
			done.Reset();
			bin = Buf();
			hist = Buf();
			row = Buf();
			pts = Buf();
			res = Buf();
			part = Buf();
			state = Buf();
			ptGeom = Buf();
			filtA = Buf();
			filtB = Buf();
			colBx = Buf();
			rowBy = Buf();
			cell = Buf();
			colCell = Buf();
			rowCell = Buf();
			cellRect = Buf();
			cellInfo = Buf();
			indirectFilt = Buf();
			indirectGn = Buf();
			gpuTimers.Release();
			timingToken = -1;
			tabKey = TabKey();
			stratTabKey = StratTabKey();
			pending = false;
			isFinal = false;
			timed = false;
			device.Reset();
		}
	};

	PhotometricRefinerGpu::PhotometricRefinerGpu(const RefineOptions& options) : m_impl(new Impl()), m_options(options) {}
	PhotometricRefinerGpu::~PhotometricRefinerGpu() { delete m_impl; }

	uint64_t PhotometricRefinerGpu::AllocatedVramBytes() const
	{
		if (!m_impl)
			return 0;
		const Impl& im = *m_impl;
		uint64_t total = 0;
		auto addBuf = [&total](const Impl::Buf& b) {
			if (b.buf)
				total += static_cast<uint64_t>(b.count) * static_cast<uint64_t>(b.stride);
		};
		if (im.cb) total += sizeof(CB);
		if (im.cbFilt) total += sizeof(CB);
		if (im.staging) total += static_cast<uint64_t>(kStateSlots) * 8u;
		addBuf(im.bin);
		addBuf(im.hist);
		addBuf(im.row);
		addBuf(im.pts);
		addBuf(im.res);
		addBuf(im.part);
		addBuf(im.state);
		addBuf(im.ptGeom);
		addBuf(im.filtA);
		addBuf(im.filtB);
		addBuf(im.colBx);
		addBuf(im.rowBy);
		addBuf(im.cell);
		addBuf(im.colCell);
		addBuf(im.rowCell);
		addBuf(im.cellRect);
		addBuf(im.cellInfo);
		addBuf(im.indirectFilt);
		addBuf(im.indirectGn);
		return total;
	}

	bool PhotometricRefinerGpu::Init(ID3D11Device* device, std::string* why)
	{
		m_ready = false;
		m_why.clear();
		Impl& im = *m_impl;
		im.ReleaseResources();
		if (!device)
			m_why = "no device";
		else if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0)
			m_why = "feature level below 11_0";
		else
		{
			D3D11_FEATURE_DATA_DOUBLES dbl = {};
			if (FAILED(device->CheckFeatureSupport(D3D11_FEATURE_DOUBLES, &dbl, sizeof(dbl))) || !dbl.DoublePrecisionFloatShaderOps)
				m_why = "no double-precision shader ops";
		}
		if (m_why.empty())
			CompileAll(&m_why);
		if (m_why.empty())
		{
			im.device = device;
			Blobs& b = SharedBlobs();
			for (int e = 0; e < kKernels && m_why.empty(); ++e)
				if (FAILED(device->CreateComputeShader(b.blob[e]->GetBufferPointer(), b.blob[e]->GetBufferSize(), nullptr, &im.cs[e])))
					m_why = std::string("kernel ") + kEntry[e] + " creation failed";
		}
		if (m_why.empty())
		{
			D3D11_BUFFER_DESC bd = {};
			bd.ByteWidth = sizeof(CB);
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			D3D11_BUFFER_DESC sd = {};
			sd.ByteWidth = kStateSlots * 8;
			sd.Usage = D3D11_USAGE_STAGING;
			sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			D3D11_QUERY_DESC qd = {};
			qd.Query = D3D11_QUERY_EVENT;
			if (FAILED(device->CreateBuffer(&bd, nullptr, &im.cb)) || FAILED(device->CreateBuffer(&bd, nullptr, &im.cbFilt))
				|| FAILED(device->CreateBuffer(&sd, nullptr, &im.staging))
				|| FAILED(device->CreateQuery(&qd, &im.done)))
				m_why = "buffer / query creation failed";
		}
		if (m_why.empty())
		{
			std::string e;
			if (!im.Ensure(im.hist, 4096, 4, true, &e) || !im.Ensure(im.state, kStateSlots, 8, true, &e)
				|| !im.EnsureIndirectArgs(im.indirectFilt, kIndFiltCount * 3u, &e)
				|| !im.EnsureIndirectArgs(im.indirectGn, kIndGnCount * 3u, &e))
				m_why = e;
		}
		m_ready = m_why.empty();
		if (!m_ready)
			im.ReleaseResources();
		if (why)
			*why = m_why;
		return m_ready;
	}

	bool PhotometricRefinerGpu::Submit(ID3D11DeviceContext* context, const Params& model, const RefineGpuLuma& luma, const Rect& picture,
		const InlierMask& mask)
	{
		Impl& im = *m_impl;
		const RefineOptions& o = m_options;
		if (im.pending)
			++m_failures.droppedPending;
		if (im.timingToken >= 0)
		{
			double droppedMs = 0.0;
			im.gpuTimers.PollOne(im.timingToken, false, droppedMs);
			im.timingToken = -1;
		}
		m_lastFailure = RefineGpuFailure::None;
		m_lastSubmittedDispatches = 0;
		m_lastFilterEngaged = false;
		im.pending = false;
		im.isFinal = true;
		im.timed = false;
		m_lastError.clear();
		m_lastTiming = RefineGpuTiming();
		RefineResult& res = im.result;
		res = RefineResult();
		res.model = model;
		res.inFade = o.knownInFade;
		im.model = model;
		im.picture = picture;

		// The CPU reference's precheck (PhotometricRefiner::Refine), then the GPU's own limits (reported as no luma).
		const double s = luma.sourcePxPerPixel;
		const bool lumaOk = luma.from != nullptr && luma.to != nullptr
			&& luma.width >= 8 && luma.height >= 8 && luma.width <= 65535 && luma.height <= 65535 && s > 0 && IsFiniteBits(s)
			&& luma.codeScale > 0 && IsFiniteBits(luma.codeScale) && !picture.Empty() && picture.left >= 0 && picture.top >= 0
			&& picture.right <= luma.width * s + s && picture.bottom <= luma.height * s + s;
		if (!m_ready || !context)
		{
			res.status = RefineStatus::SkippedNoLuma;
			Fail(RefineGpuFailure::Unavailable);
			m_lastError = m_ready ? "no device context" : (m_why.empty() ? std::string("not initialised") : m_why);
			return false;
		}
		if (!lumaOk)
		{
			res.status = RefineStatus::SkippedNoLuma;
			return false;
		}
		if (model.type == ModelType::None || !ParamsFiniteGpu(model) || IsDegenerate(model, picture))
		{
			res.status = RefineStatus::SkippedModel;
			return false;
		}
		if (luma.width > kMaxWidth || luma.height > kMaxHeight)
		{
			res.status = RefineStatus::SkippedNoLuma;
			Fail(RefineGpuFailure::Limit);
			m_lastError = "luma larger than the GPU limits (8191 x 2304)";
			return false;
		}

		const int w = luma.width, h = luma.height;
		int xPicLo = 0, yPicLo = 0, xPicHi = 0, yPicHi = 0;
		if (!ActivePictureTapBounds(picture, s, w, h, xPicLo, yPicLo, xPicHi, yPicHi))
		{
			res.status = RefineStatus::SkippedFewPixels;
			return false;
		}
		const double cx = picture.CentreX(), cy = picture.CentreY();
		const double margin = (std::max)(0.0, o.borderLumaPx) * s;
		const bool useMask = mask.label != nullptr && mask.gridW > 0 && mask.gridH > 0 && mask.blockSize > 0;
		res.maskUsed = useMask;

		const size_t cells = useMask ? static_cast<size_t>(mask.gridW) * static_cast<size_t>(mask.gridH) : 1u;
		im.cellTab.assign(cells, 1u);
		if (useMask)
			for (size_t c = 0; c < cells; ++c)
				im.cellTab[c] = (mask.label[c] == static_cast<uint8_t>(Label::Camera) && !(mask.excluded && mask.excluded[c])) ? 1u : 0u;

		const uint32_t target = static_cast<uint32_t>((std::max)(1, (std::max)(o.minPixels, o.targetPixels)));
		const uint32_t minPixels = static_cast<uint32_t>((std::max)(1, o.minPixels));
		const uint32_t maxIter = static_cast<uint32_t>((std::max)(1, o.maxIterations));
		const uint32_t numGroups = (target + 1023u) / 1024u;
		const double L = 0.5 * std::sqrt(static_cast<double>(picture.Width()) * picture.Width() + static_cast<double>(picture.Height()) * picture.Height());
		const int nGeo = (o.translationOnly || model.type == ModelType::Translation) ? 2 : 4;
		const int nPar = nGeo + (o.fadeTerms ? 2 : 0);
		im.s = s;
		im.diag = 2.0 * L;
		im.fade = o.fadeTerms;

		// Mechanism 3C: exact aspect-matched spatial stratification grid matching PhotometricRefine.cpp::SelectCandidates.
		const double vLeft = picture.left + margin, vRight = picture.right - margin;
		const double vTop = picture.top + margin, vBottom = picture.bottom - margin;
		const double vW = vRight - vLeft, vH = vBottom - vTop;
		int cellsX = 1, cellsY = 1;
		if (o.quadrantMinShare > 0.0 && IsFiniteBits(o.quadrantMinShare) && vW > 0.0 && vH > 0.0 && w > 2 && h > 2)
		{
			const double qShare = (std::min)(1.0, (std::max)(1e-4, o.quadrantMinShare));
			const int totalCells = (std::max)(1, static_cast<int>(std::lround(1.0 / qShare)) * 4);
			cellsX = (std::max)(1, static_cast<int>(std::floor(std::sqrt(static_cast<double>(totalCells) * vW / vH) + 0.5)));
			cellsX = (std::min)(cellsX, w - 2);
			cellsY = (std::max)(1, static_cast<int>(std::lround(static_cast<double>(totalCells) / static_cast<double>(cellsX))));
			cellsY = (std::min)(cellsY, h - 2);
		}
		const uint32_t nCells = static_cast<uint32_t>(cellsX) * static_cast<uint32_t>(cellsY);
		const bool useStrat = nCells > 1u;
		const bool canEngageFilter = (o.minGradientCodes > 0.0) && IsFiniteBits(o.minGradientCodes);

		std::string e;
		const UINT planeCount = static_cast<UINT>(w) * static_cast<UINT>(h);
		if (!im.EnsureTypedR16(im.bin, planeCount, &e)
			|| (canEngageFilter && (!im.EnsureFloatPlane(im.filtA, planeCount, &e) || !im.EnsureFloatPlane(im.filtB, planeCount, &e)))
			|| !im.Ensure(im.row, static_cast<UINT>(h), 16, true, &e)
			|| !im.Ensure(im.pts, target, 4, true, &e) || !im.Ensure(im.res, target, 16, true, &e) || !im.Ensure(im.part, numGroups * 32u, 8, true, &e)
			|| !im.Ensure(im.ptGeom, target, 40, true, &e)
			|| !im.Ensure(im.colBx, static_cast<UINT>(w), 4, false, &e) || !im.Ensure(im.rowBy, static_cast<UINT>(h), 4, false, &e)
			|| !im.Ensure(im.cell, static_cast<UINT>(cells), 4, false, &e)
			|| (useStrat && (!im.Ensure(im.colCell, static_cast<UINT>(w), 4, false, &e)
				|| !im.Ensure(im.rowCell, static_cast<UINT>(h), 4, false, &e)
				|| !im.Ensure(im.cellRect, static_cast<UINT>(nCells), 16, false, &e)
				|| !im.EnsureRwSrv(im.cellInfo, static_cast<UINT>(nCells), 16, &e))))
		{
			res.status = RefineStatus::SkippedNoLuma;
			Fail(RefineGpuFailure::Ensure);
			m_lastError = e;
			return false;
		}

		// GEM-220 (MISS-motion-5): rebuild and upload colTab/rowTab only when any input in TabKey changed.
		Impl::TabKey wantKey;
		wantKey.valid = true;
		wantKey.w = w;
		wantKey.h = h;
		wantKey.s = s;
		wantKey.left = picture.left;
		wantKey.top = picture.top;
		wantKey.right = picture.right;
		wantKey.bottom = picture.bottom;
		wantKey.margin = margin;
		wantKey.useMask = useMask;
		wantKey.blockSize = useMask ? mask.blockSize : 0.0;
		wantKey.gridW = useMask ? mask.gridW : 0;
		wantKey.gridH = useMask ? mask.gridH : 0;
		wantKey.colBuf = im.colBx.buf.Get();
		wantKey.rowBuf = im.rowBy.buf.Get();
		const bool uploadTabs = !(im.tabKey == wantKey);
		if (uploadTabs)
		{
			const int iStart = (std::max)(1, xPicLo + 1), iEnd = (std::min)(w - 2, xPicHi - 1);
			const int jStart = (std::max)(1, yPicLo + 1), jEnd = (std::min)(h - 2, yPicHi - 1);
			im.colTab.assign(static_cast<size_t>(w), -1);
			im.rowTab.assign(static_cast<size_t>(h), -1);
			for (int i = iStart; i <= iEnd; ++i)
			{
				const double fx = s * (i + 0.5);
				if (fx < picture.left + margin || fx > picture.right - margin)
					continue;
				int bx = 0;
				if (useMask)
				{
					bx = static_cast<int>(fx / mask.blockSize);
					if (bx >= mask.gridW)
						continue;
				}
				im.colTab[static_cast<size_t>(i)] = bx;
			}
			for (int j = jStart; j <= jEnd; ++j)
			{
				const double fy = s * (j + 0.5);
				if (fy < picture.top + margin || fy > picture.bottom - margin)
					continue;
				int by = 0;
				if (useMask)
				{
					by = static_cast<int>(fy / mask.blockSize);
					if (by >= mask.gridH)
						continue;
				}
				im.rowTab[static_cast<size_t>(j)] = by;
			}
		}

		CB cb = {};
		cb.w = static_cast<uint32_t>(w);
		cb.h = static_cast<uint32_t>(h);
		cb.useMask = useMask ? 1u : 0u;
		cb.gridW = useMask ? static_cast<uint32_t>(mask.gridW) : 1u;
		cb.bicubic = o.interp == RefineInterp::Bicubic ? 1u : 0u;
		cb.nGeo = static_cast<uint32_t>(nGeo);
		cb.nPar = static_cast<uint32_t>(nPar);
		cb.fade = o.fadeTerms ? 1u : 0u;
		cb.target = target;
		cb.minPixels = minPixels;
		cb.maxIter = maxIter;
		cb.onlyIfFilt = 0u;
		cb.numGroups = numGroups;
		cb.candUntiled = m_candTiled ? 0u : 1u;
		cb.tukeyBiweight = o.tukeyBiweight ? 1u : 0u;
		cb.nCells = nCells;
		cb.cellsX = static_cast<uint32_t>(cellsX);
		cb.cellsY = static_cast<uint32_t>(cellsY);
		cb.satRaw = ClippedCodeCeiling(!luma.r16, luma.codeScale);
		cb.satFilt = 16u * cb.satRaw;
		cb.writeIndirect = 1u;
		cb.pad0 = 0u;
		cb.pad1 = 0u;
		cb.pad2 = 0u;
		cb.picXLo = static_cast<uint32_t>(xPicLo);
		cb.picYLo = static_cast<uint32_t>(yPicLo);
		cb.picXHi = static_cast<uint32_t>(xPicHi);
		cb.picYHi = static_cast<uint32_t>(yPicHi);
		cb.s = s;
		cb.invS = 1.0 / s;
		cb.inv2S = 1.0 / (2.0 * s);
		cb.k = luma.codeScale;   // raw plane scale; filtered kernels scale by exact power-of-two 0.0625 when S_FILT is set
		cb.cx = cx;
		cb.cy = cy;
		cb.L = L;
		cb.invL = 1.0 / L;
		cb.diag = im.diag;
		cb.invDiagPic = 1.0 / std::sqrt(static_cast<double>(picture.Width()) * picture.Width() + static_cast<double>(picture.Height()) * picture.Height());
		cb.minGrad = o.minGradientCodes;
		cb.huberK = o.huberK;
		cb.minScale = o.minScaleCodes;
		cb.convThr = o.convergeLumaPx * s;
		cb.hw = 0.5 * picture.Width();
		cb.hh = 0.5 * picture.Height();
		cb.minGradFilt = o.minGradientCodes * BinomialGradientAttenuation();
		cb.minScaleFilt = o.minScaleCodes * kBinomialWhiteNoiseSd;
		CB cbFilt = cb;
		cbFilt.onlyIfFilt = 1u;
		cbFilt.writeIndirect = 0u;

		im.stateInit.assign(kStateSlots * 2, 0u);
		for (int q = 0; q < 9; ++q)
		{
			StoreD(&im.stateInit[(kP + q) * 2], model.h[q]);
			StoreD(&im.stateInit[(kP0 + q) * 2], model.h[q]);
		}
		double initG = 1.0, initO = 0.0; InitialFadePrior(o, initG, initO);
		StoreD(&im.stateInit[kGain * 2], initG);
		StoreD(&im.stateInit[kOffset * 2], initO);
		StoreD(&im.stateInit[kSigma * 2], o.minScaleCodes);

		ID3D11DeviceContext* ctx = context;
		ctx->UpdateSubresource(im.cb.Get(), 0, nullptr, &cb, 0, 0);
		if (canEngageFilter)
		{
			ctx->UpdateSubresource(im.cbFilt.Get(), 0, nullptr, &cbFilt, 0, 0);
			const uint32_t filtIndirectZero[kIndFiltCount * 3u] = {};
			ctx->UpdateSubresource(im.indirectFilt.buf.Get(), 0, nullptr, filtIndirectZero, 0, 0);
		}
		const uint32_t gnIndirectInit[kIndGnCount * 3u] = {
			numGroups, 1u, 1u,
			(target + 63u) / 64u, 1u, 1u
		};
		ctx->UpdateSubresource(im.indirectGn.buf.Get(), 0, nullptr, gnIndirectInit, 0, 0);
		ctx->UpdateSubresource(im.state.buf.Get(), 0, nullptr, im.stateInit.data(), 0, 0);
		D3D11_BOX box = {};
		box.bottom = 1;
		box.back = 1;
		if (uploadTabs)
		{
			box.right = static_cast<UINT>(w) * 4u;
			ctx->UpdateSubresource(im.colBx.buf.Get(), 0, &box, im.colTab.data(), 0, 0);
			box.right = static_cast<UINT>(h) * 4u;
			ctx->UpdateSubresource(im.rowBy.buf.Get(), 0, &box, im.rowTab.data(), 0, 0);
			im.tabKey = wantKey;
			++m_tabUploads;
		}
		box.right = static_cast<UINT>(cells) * 4u;
		ctx->UpdateSubresource(im.cell.buf.Get(), 0, &box, im.cellTab.data(), 0, 0);

		if (useStrat)
		{
			Impl::StratTabKey wantStrat;
			wantStrat.valid = true;
			wantStrat.w = w;
			wantStrat.h = h;
			wantStrat.s = s;
			wantStrat.left = picture.left;
			wantStrat.top = picture.top;
			wantStrat.right = picture.right;
			wantStrat.bottom = picture.bottom;
			wantStrat.margin = margin;
			wantStrat.useMask = useMask;
			wantStrat.blockSize = useMask ? mask.blockSize : 0.0;
			wantStrat.gridW = useMask ? mask.gridW : 0;
			wantStrat.gridH = useMask ? mask.gridH : 0;
			wantStrat.cellsX = cellsX;
			wantStrat.cellsY = cellsY;
			wantStrat.colCellBuf = im.colCell.buf.Get();
			wantStrat.rowCellBuf = im.rowCell.buf.Get();
			wantStrat.cellRectBuf = im.cellRect.buf.Get();
			if (!(im.stratTabKey == wantStrat))
			{
				const double invVW = (vW > 0.0) ? static_cast<double>(cellsX) / vW : 0.0;
				const double invVH = (vH > 0.0) ? static_cast<double>(cellsY) / vH : 0.0;
				im.colCellTab.assign(static_cast<size_t>(w), 0u);
				im.rowCellTab.assign(static_cast<size_t>(h), 0u);
				std::vector<uint32_t> x0(static_cast<size_t>(cellsX), static_cast<uint32_t>(w));
				std::vector<uint32_t> x1(static_cast<size_t>(cellsX), 0u);
				std::vector<uint32_t> y0(static_cast<size_t>(cellsY), static_cast<uint32_t>(h));
				std::vector<uint32_t> y1(static_cast<size_t>(cellsY), 0u);
				for (int i = 1; i < w - 1; ++i)
				{
					if (im.colTab[static_cast<size_t>(i)] < 0)
						continue;
					const double fx = s * (i + 0.5);
					const int cxIdx = (cellsX > 1) ? (std::min)(cellsX - 1, (std::max)(0, static_cast<int>(std::floor((fx - vLeft) * invVW)))) : 0;
					const uint32_t ux = static_cast<uint32_t>(cxIdx);
					im.colCellTab[static_cast<size_t>(i)] = ux;
					x0[ux] = (std::min)(x0[ux], static_cast<uint32_t>(i));
					x1[ux] = (std::max)(x1[ux], static_cast<uint32_t>(i + 1));
				}
				for (int j = 1; j < h - 1; ++j)
				{
					if (im.rowTab[static_cast<size_t>(j)] < 0)
						continue;
					const double fy = s * (j + 0.5);
					const int cyIdx = (cellsY > 1) ? (std::min)(cellsY - 1, (std::max)(0, static_cast<int>(std::floor((fy - vTop) * invVH)))) : 0;
					const uint32_t uy = static_cast<uint32_t>(cyIdx);
					im.rowCellTab[static_cast<size_t>(j)] = uy;
					y0[uy] = (std::min)(y0[uy], static_cast<uint32_t>(j));
					y1[uy] = (std::max)(y1[uy], static_cast<uint32_t>(j + 1));
				}
				im.cellRectTab.assign(static_cast<size_t>(nCells) * 4u, 0u);
				for (int cyIdx = 0; cyIdx < cellsY; ++cyIdx)
				{
					for (int cxIdx = 0; cxIdx < cellsX; ++cxIdx)
					{
						const size_t cid = static_cast<size_t>(cyIdx) * static_cast<size_t>(cellsX) + static_cast<size_t>(cxIdx);
						if (x0[cxIdx] < x1[cxIdx] && y0[cyIdx] < y1[cyIdx])
						{
							im.cellRectTab[cid * 4u + 0u] = x0[cxIdx];
							im.cellRectTab[cid * 4u + 1u] = x1[cxIdx];
							im.cellRectTab[cid * 4u + 2u] = y0[cyIdx];
							im.cellRectTab[cid * 4u + 3u] = y1[cyIdx];
						}
					}
				}
				box.right = static_cast<UINT>(w) * 4u;
				ctx->UpdateSubresource(im.colCell.buf.Get(), 0, &box, im.colCellTab.data(), 0, 0);
				box.right = static_cast<UINT>(h) * 4u;
				ctx->UpdateSubresource(im.rowCell.buf.Get(), 0, &box, im.rowCellTab.data(), 0, 0);
				box.right = static_cast<UINT>(nCells) * 16u;
				ctx->UpdateSubresource(im.cellRect.buf.Get(), 0, &box, im.cellRectTab.data(), 0, 0);
				im.stratTabKey = wantStrat;
			}
		}

		if (m_timing || ComputeOnce::Enabled())
		{
			im.timingToken = im.gpuTimers.Begin(im.device.Get(), "photometric_refine");
			im.timed = im.timingToken >= 0;
		}
		ID3D11Buffer* cbsBase[1] = { im.cb.Get() };
		ID3D11Buffer* cbsFilt[1] = { im.cbFilt.Get() };
		ID3D11ShaderResourceView* srvsRaw[11] = { luma.from, luma.to, im.colBx.srv.Get(), im.rowBy.srv.Get(), im.cell.srv.Get(), nullptr,
			nullptr, nullptr, nullptr, nullptr, nullptr };
		ID3D11ShaderResourceView* srvsFilt[11] = { luma.from, luma.to, im.colBx.srv.Get(), im.rowBy.srv.Get(), im.cell.srv.Get(), nullptr,
			im.filtA.srv.Get(), im.filtB.srv.Get(), nullptr, nullptr, nullptr };
		ID3D11UnorderedAccessView* uavs[8] = { im.bin.uav.Get(), im.hist.uav.Get(), im.row.uav.Get(), im.pts.uav.Get(), im.res.uav.Get(),
			im.part.uav.Get(), im.state.uav.Get(), im.ptGeom.uav.Get() };
		ID3D11UnorderedAccessView* nullBinUav = nullptr;
		ID3D11UnorderedAccessView* indFiltUav = im.indirectFilt.uav.Get();
		ID3D11UnorderedAccessView* indGnUav = im.indirectGn.uav.Get();
		ID3D11ShaderResourceView* binSrv = im.bin.srv.Get();
		ID3D11UnorderedAccessView* cellInfoUav = useStrat ? im.cellInfo.uav.Get() : nullptr;
		ID3D11ShaderResourceView* cellRectSrv = useStrat ? im.cellRect.srv.Get() : nullptr;
		ID3D11ShaderResourceView* stratCompactSrvs[3] = {
			useStrat ? im.colCell.srv.Get() : nullptr,
			useStrat ? im.rowCell.srv.Get() : nullptr,
			useStrat ? im.cellInfo.srv.Get() : nullptr
		};
		auto run = [&](Kernel k, UINT x, UINT y) {
			ctx->CSSetShader(im.cs[k].Get(), nullptr, 0);
			ctx->Dispatch(x, y, 1);
			++m_lastSubmittedDispatches;
			GpuAttribution::NoteExternal(kEntry[k], "photometric_refine");   // compute-once detector 3: raw D3D11 pass
		};
		auto runIndirect = [&](Kernel k, ID3D11Buffer* argsBuf, UINT slotIdx) {
			ctx->CSSetShader(im.cs[k].Get(), nullptr, 0);
			ctx->DispatchIndirect(argsBuf, slotIdx * 12u);
			++m_lastSubmittedDispatches;
			GpuAttribution::NoteExternal(kEntry[k], "photometric_refine");
		};
		auto runSelectAndResidRaw = [&]() {
			run(kClear, 64, 1);
			run(kCand, static_cast<UINT>((w + 63) / 64), static_cast<UINT>((h + 63) / 64));
			if (!useStrat)
			{
				// Transition im.bin from UAV u0 to SRV t5; bind indirectGn UAV at u0 so CSThr zeroes GN indirect args if cand < gMinPixels.
				ctx->CSSetUnorderedAccessViews(0, 1, &indGnUav, nullptr);
				ctx->CSSetShaderResources(5, 1, &binSrv);
				run(kThr, 1, 1);
				ctx->CSSetUnorderedAccessViews(0, 1, &nullBinUav, nullptr);
			}
			else
			{
				// Transition im.bin u0 -> t5, bind u0 = cellInfo UAV and t8 = cellRect SRV for Mechanism 3C passes.
				ctx->CSSetUnorderedAccessViews(0, 1, &cellInfoUav, nullptr);
				ctx->CSSetShaderResources(5, 1, &binSrv);
				ctx->CSSetShaderResources(8, 1, &cellRectSrv);
				run(kStratCellCount, nCells, 1);
				run(kStratQuota, 1, 1);
				run(kStratPhaseA, nCells, 1);
				run(kStratGlobThr, 1, 1);
				// Transition im.cellInfo u0 -> t10 and bind t8 = colCell, t9 = rowCell for CSRowCount / CSCompact.
				ctx->CSSetUnorderedAccessViews(0, 1, &nullBinUav, nullptr);
				ctx->CSSetShaderResources(8, 3, stratCompactSrvs);
			}
			run(kRowCount, static_cast<UINT>(h), 1);
			run(kRowPrefix, 1, 1);
			run(kCompact, static_cast<UINT>(h), 1);
			run(kResid, (target + 63u) / 64u, 1);
			ctx->CSSetUnorderedAccessViews(0, 1, &indGnUav, nullptr);
			run(kMedian, 1, 1);
			ctx->CSSetUnorderedAccessViews(0, 1, &nullBinUav, nullptr);
		};
		auto runSelectAndResidFilteredIndirect = [&]() {
			ID3D11Buffer* const filtArgs = im.indirectFilt.buf.Get();
			runIndirect(kClear, filtArgs, kIndFiltClear);
			runIndirect(kCand, filtArgs, kIndFiltCand);
			if (!useStrat)
			{
				ctx->CSSetUnorderedAccessViews(0, 1, &indGnUav, nullptr);
				ctx->CSSetShaderResources(5, 1, &binSrv);
				runIndirect(kThr, filtArgs, kIndFiltOne);
				ctx->CSSetUnorderedAccessViews(0, 1, &nullBinUav, nullptr);
			}
			else
			{
				ctx->CSSetUnorderedAccessViews(0, 1, &cellInfoUav, nullptr);
				ctx->CSSetShaderResources(5, 1, &binSrv);
				ctx->CSSetShaderResources(8, 1, &cellRectSrv);
				runIndirect(kStratCellCount, filtArgs, kIndFiltCells);
				runIndirect(kStratQuota, filtArgs, kIndFiltOne);
				runIndirect(kStratPhaseA, filtArgs, kIndFiltCells);
				runIndirect(kStratGlobThr, filtArgs, kIndFiltOne);
				ctx->CSSetUnorderedAccessViews(0, 1, &nullBinUav, nullptr);
				ctx->CSSetShaderResources(8, 3, stratCompactSrvs);
			}
			runIndirect(kRowCount, filtArgs, kIndFiltRows);
			runIndirect(kRowPrefix, filtArgs, kIndFiltOne);
			runIndirect(kCompact, filtArgs, kIndFiltRows);
			runIndirect(kResid, filtArgs, kIndFiltResid);
			ctx->CSSetUnorderedAccessViews(0, 1, &indGnUav, nullptr);
			runIndirect(kMedian, filtArgs, kIndFiltOne);
			ctx->CSSetUnorderedAccessViews(0, 1, &nullBinUav, nullptr);
		};
		// Phase 0: measure candidates and initial robustSigma on UNBLURRED raw planes first.
		ctx->CSSetConstantBuffers(0, 1, cbsBase);
		ctx->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		ctx->CSSetShaderResources(0, 11, srvsRaw);
		runSelectAndResidRaw();

		// Physics-derived noise-activation gate: skip submitting the entire filtered sub-pipeline on CPU when
		// minGradientCodes <= 0 (CSGate can never engage S_FILT); otherwise CSGate populates indirectFilt only when
		// S_FILT == 1, leaving indirectFilt at (0, 0, 0) so S_FILT == 0 launches zero filtered threadgroups on GPU.
		if (canEngageFilter)
		{
			ctx->CSSetUnorderedAccessViews(0, 1, &indFiltUav, nullptr);
			run(kGate, 1, 1);
			ctx->CSSetUnorderedAccessViews(0, 1, &nullBinUav, nullptr);

			ID3D11ShaderResourceView* preSrvs[11] = { luma.from, luma.to, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
			ID3D11UnorderedAccessView* preUavs[8] = { im.filtA.uav.Get(), im.filtB.uav.Get(), im.state.uav.Get(),
				nullptr, nullptr, nullptr, nullptr, nullptr };
			ctx->CSSetConstantBuffers(0, 1, cbsFilt);
			ctx->CSSetShaderResources(0, 11, preSrvs);
			ctx->CSSetUnorderedAccessViews(0, 8, preUavs, nullptr);
			runIndirect(kPre, im.indirectFilt.buf.Get(), kIndFiltPre);
			ctx->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
			ctx->CSSetShaderResources(0, 11, srvsFilt);
			runSelectAndResidFilteredIndirect();
		}

		// Shared Gauss-Newton loop (runs on raw planes when S_FILT == 0, filtered planes when S_FILT == 1;
		// multi-group kNormal and kResid skip threadgroup launch via indirectGn once S_STOP.x != 0).
		ctx->CSSetConstantBuffers(0, 1, cbsBase);
		ID3D11Buffer* const gnArgs = im.indirectGn.buf.Get();
		for (uint32_t iter = 0; iter < maxIter; ++iter)
		{
			runIndirect(kNormal, gnArgs, kIndGnNormal);
			ctx->CSSetUnorderedAccessViews(0, 1, &indGnUav, nullptr);
			run(kSolve, 1, 1);
			ctx->CSSetUnorderedAccessViews(0, 1, &nullBinUav, nullptr);
			runIndirect(kResid, gnArgs, kIndGnResid);
			ctx->CSSetUnorderedAccessViews(0, 1, &indGnUav, nullptr);
			run(kMedian, 1, 1);
			ctx->CSSetUnorderedAccessViews(0, 1, &nullBinUav, nullptr);
		}

		// Final Huber verification runs on the active planes (filtered when S_FILT == 1) and rescales by exact 2D binomial
		// white-noise factors (8/3, 64/9) on readback to match PhotometricRefine.cpp bit-for-bit.
		run(kVerify, numGroups, 1);
		run(kFinal, 1, 1);
		ID3D11UnorderedAccessView* nullUav[8] = {};
		ID3D11ShaderResourceView* nullSrv[11] = {};
		ctx->CSSetUnorderedAccessViews(0, 8, nullUav, nullptr);
		ctx->CSSetShaderResources(0, 11, nullSrv);
		ctx->CSSetShader(nullptr, nullptr, 0);
		if (im.timed)
			im.gpuTimers.End(im.timingToken);
		ctx->CopyResource(im.staging.Get(), im.state.buf.Get());
		ctx->End(im.done.Get());
		ctx->Flush();
		im.pending = true;
		im.isFinal = false;
		return true;
	}

	bool PhotometricRefinerGpu::Collect(ID3D11DeviceContext* context, bool wait, RefineResult* out)
	{
		Impl& im = *m_impl;
		if (im.isFinal)
		{
			// Nothing was queued: the precheck's status, the input model unchanged (as the CPU reference).
			RefineResult& res = im.result;
			res.model = im.model;
			res.gain = 1;
			res.offset = 0;
			m_counters.Add(res.status);
			im.isFinal = false;
		}
		if (!im.pending)
		{
			if (out)
				*out = im.result;
			return true;
		}
		if (!context)
			return false;
		bool queryOk = true;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		Microsoft::WRL::ComPtr<ID3D11Device> dev;
		if (wait)
			context->GetDevice(&dev);
		for (;;)
		{
			const HRESULT hr = context->GetData(im.done.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (hr == S_OK)
				break;
			if (FAILED(hr))
			{
				queryOk = false;
				m_lastError = "event query failed";
				break;
			}
			if (!wait)
				return false;
			if (dev && FAILED(dev->GetDeviceRemovedReason()))
			{
				queryOk = false;
				m_lastError = "device removed during event query";
				break;
			}
			if (std::chrono::steady_clock::now() >= deadline)
			{
				queryOk = false;
				m_lastError = "event query timed out";
				break;
			}
			std::this_thread::sleep_for(std::chrono::microseconds(200));
		}
		im.pending = false;
		RefineResult& res = im.result;
		const RefineOptions& o = m_options;
		uint32_t st[kStateSlots * 2] = {};
		D3D11_MAPPED_SUBRESOURCE map = {};
		const HRESULT mapHr = queryOk ? context->Map(im.staging.Get(), 0, D3D11_MAP_READ, 0, &map) : E_FAIL;
		bool read = SUCCEEDED(mapHr) && map.pData != nullptr;
		if (read)
			std::memcpy(st, map.pData, sizeof(st));
		if (SUCCEEDED(mapHr))
			context->Unmap(im.staging.Get(), 0);
		if (im.timed)
		{
			double gpuMs = 0.0;
			if (im.gpuTimers.PollOne(im.timingToken, true, gpuMs))
			{
				if (m_timing)
				{
					m_lastTiming.valid = true;
					m_lastTiming.gpuMs = gpuMs;
				}
				GpuAttribution::NoteExternalTimed("photometric_refine", "photometric_refine",
					static_cast<uint64_t>(gpuMs * 1e6 + 0.5));
			}
			im.timingToken = -1;
			im.timed = false;
		}

		const Params& model = im.model;
		const Rect& pic = im.picture;
		if (!read)
		{
			res.status = RefineStatus::SkippedNoLuma;
			Fail(RefineGpuFailure::Readback);
			if (queryOk)
				m_lastError = "readback failed";
		}
		else
		{
			m_lastFilterEngaged = (st[kFilt * 2] != 0u);
			res.candidates = st[kCounts * 2];
			res.pixels = st[kCounts * 2 + 1];
			const bool fewPixels = st[kFlags * 2] != 0;
			const bool degenerate = st[kFlags * 2 + 1] != 0;
			if (fewPixels)
			{
				res.pixels = 0;
				res.status = RefineStatus::SkippedFewPixels;
			}
			else
			{
				Params p = model;
				for (int q = 0; q < 9; ++q)
					p.h[q] = LoadD(&st[(kP + q) * 2]);
				const double gain = LoadD(&st[kGain * 2]);
				const double offset = LoadD(&st[kOffset * 2]);
				const bool filtered = st[kFilt * 2] != 0u;
				res.iterations = static_cast<int>(st[kPass * 2 + 1]);
				res.lastStepPx = LoadD(&st[kLast * 2]);
				res.robustSigma = LoadD(&st[kSigma * 2]) * (filtered ? kBinomialWhiteNoiseInvSd : 1.0);
				if (degenerate || IsDegenerate(p, pic) || !IsFiniteBits(gain) || !IsFiniteBits(offset))
					res.status = RefineStatus::FellBackDegenerate;
				else
				{
					res.correctionPx = MaxCornerDifference(p, model, pic) * im.diag;
					const double before = LoadD(&st[kBefore * 2]);
					const double after = LoadD(&st[kAfter * 2]);
					const double both = LoadD(&st[kBoth * 2]);
					if (!(both >= static_cast<double>((std::max)(1, o.minPixels))))
						res.status = RefineStatus::FellBackDegenerate;
					else
					{
						const double varScale = filtered ? kBinomialWhiteNoiseInvVar : 1.0;
						res.residualBefore = (before / both) * varScale;
						res.residualAfter = (after / both) * varScale;
						if (o.fadeTerms && !(gain >= o.minGain && gain <= o.maxGain))
							res.status = RefineStatus::FellBackPhotometric;
						else if (res.correctionPx > o.maxCorrectionLumaPx * im.s)
							res.status = RefineStatus::FellBackTooFar;
						else if (!(res.residualAfter < res.residualBefore * (1.0 - o.minImprovement)))
							res.status = RefineStatus::FellBackNoImprovement;
						else
						{
							res.status = RefineStatus::Refined;
							res.model = p;
							res.gain = gain;
							res.offset = offset;
						}
					}
				}
			}
		}
		if (res.status != RefineStatus::Refined)
		{
			res.model = model;
			res.gain = 1;
			res.offset = 0;
		}
		res.model.type = model.type;
		m_counters.Add(res.status);
		if (out)
			*out = res;
		return true;
	}

	bool PhotometricRefinerGpu::Pending() const
	{
		return m_impl != nullptr && m_impl->pending;
	}

	RefineResult PhotometricRefinerGpu::Refine(ID3D11DeviceContext* context, const Params& model, const RefineGpuLuma& luma, const Rect& picture,
		const InlierMask& mask)
	{
		Submit(context, model, luma, picture, mask);
		RefineResult r;
		Collect(context, true, &r);
		return r;
	}
}
