// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// PlayerUpsampleUndoGpu.h (CR-3c / CR-3d / CR-3e)
// Complete C++14 D3D11/libplacebo compute interface matching PlayerUpsampleUndo.h CPU reference.
// Uses DISTINCT VRAM user ID VpSkeleton::kUserChromaUndo (NEVER kUserBasicChroma).
// Uses 16-bit integer texture (PL_FMT_UNORM 16-bit, NOT half float) per 2026-12-26 RELEASE.
// ZERO LAW-0 / LAW-1b / LAW-2 code.

#include "PlayerUpsampleUndo.h"
#include <cstdint>
#include <string>

struct pl_gpu_t;
typedef const struct pl_gpu_t* pl_gpu;
struct pl_dispatch_t;
typedef struct pl_dispatch_t* pl_dispatch;
struct pl_tex_t;
typedef const struct pl_tex_t* pl_tex;

namespace Vpv
{
	namespace Chroma
	{
		// Exact 16-byte aligned D3D11 constant buffer matching HLSL cbuffer UndoParamsCB : register(b0).
		// Total: 16 scalar 4-byte fields = 64 bytes (1 CBV slot <= D3D11 limit 14).
		struct alignas(16) UndoGpuConstants
		{
			uint32_t deliveredW = 0;
			uint32_t deliveredH = 0;
			uint32_t codedW = 0;
			uint32_t codedH = 0;

			int32_t activeDelivLoX = 0;
			int32_t activeDelivLoY = 0;
			int32_t activeDelivHiX = 0;
			int32_t activeDelivHiY = 0;

			int32_t activeCodedLoX = 0;
			int32_t activeCodedLoY = 0;
			int32_t activeCodedHiX = 0;
			int32_t activeCodedHiY = 0;

			uint32_t filterKind = 0;     // SourceGeometry::PlayerChromaFilter
			uint32_t sitingKind = 1;     // SourceGeometry::ChromaSitingKind (ResolveChromaSiting)
			float roundingBound = 1.0f;  // DerivedRoundingBoundCodes(bitDepth, regLambda)
			float regLambda = 1e-6f;     // Numerical Tikhonov singularity guard
		};
		static_assert(sizeof(UndoGpuConstants) == 64, "UndoGpuConstants must remain 64 bytes");
		static_assert(sizeof(UndoGpuConstants) % 16 == 0, "D3D11 CBV must be 16-byte aligned");

		class PlayerUpsampleUndoGpu
		{
		public:
			PlayerUpsampleUndoGpu() = default;
			~PlayerUpsampleUndoGpu();

			PlayerUpsampleUndoGpu(const PlayerUpsampleUndoGpu&) = delete;
			PlayerUpsampleUndoGpu& operator=(const PlayerUpsampleUndoGpu&) = delete;

			// Allocates/reuses codedCb, codedCr (16-bit integer UNORM, NOT half float), and revertedMask textures,
			// validates bounds, and dispatches the libplacebo compute undo + round-trip check passes.
			bool DispatchSamplePickAndCheck(
				pl_gpu gpu,
				pl_dispatch dispatch,
				pl_tex deliveredCb,
				pl_tex deliveredCr,
				const UndoGpuConstants& cb,
				pl_tex& outCodedCb,
				pl_tex& outCodedCr,
				pl_tex& outRevertedMask);

			// Teardown guard matching CflModule::Release (ownerGpu check).
			// Safe across device recreate and stale pl_gpu pointers.
			void Release(pl_gpu gpu);

			const std::string& LastError() const { return m_lastError; }
			uint64_t DeclaredVramBytes() const { return m_declaredBytes; }
			bool UsedInteger16Texture() const { return m_usedUnorm16; }

			static UndoGpuConstants BuildConstants(const UndoParams& params, int deliveredW, int deliveredH, int codedW, int codedH);

		private:
			struct Impl;
			Impl* m_impl = nullptr;
			std::string m_lastError;
			uint64_t m_declaredBytes = 0;
			bool m_usedUnorm16 = false;
		};
	} // namespace Chroma
} // namespace Vpv
