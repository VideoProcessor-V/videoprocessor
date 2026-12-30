// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Scene camera (CAMERA-BUILD-SPEC-2, Step 1): verbatim D3D11_1 port of card.cpp + card.hlsl
// inside its own module folder, split cleanly into FIT (steps 0..5) and CORRECTION (steps 6..9)
// without altering any shader compilation flag, buffer layout, texture format, arithmetic, or pass order.
//
// Spec Section 6 semantics (mandatory contract for all future readers):
// "Moves with camera" is a hint, never "behind"; no mark means nothing. On moving things the block
// vector is the thing's motion, not the wall's. The error is a decision number, not an error map.
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace VpSceneCamera
{
	// Geometry and table dimensions derived directly from card.hlsl / card.cpp (1080p reference coordinates).
	static constexpr int kRefWidth = 1920;
	static constexpr int kRefHeight = 1080; // GENERAL-REF: CAMERA-BUILD-SPEC-2 s3 1080p reference coordinate space
	static constexpr int kHalfWidth = 960;
	static constexpr int kHalfHeight = 540;
	static constexpr int kBlockSizePx = 16;
	static constexpr int kBlockCols = 120;         // BW in card.hlsl
	static constexpr int kBlockRows = 67;          // BH in card.hlsl
	static constexpr int kBlockCount = 8040;       // NB = BW * BH in card.hlsl
	static constexpr int kNvofCols = 240;          // CWD in card.hlsl
	static constexpr int kNvofRows = 135;          // CHT in card.hlsl
	static constexpr int kNvofCellCount = 32400;   // NC = CWD * CHT in card.cpp
	static constexpr int kRingSlots = 5;           // 5-frame / 5-pair ring in card.cpp & card.hlsl
	static constexpr int kMinLagMax = 1;
	static constexpr int kMaxLagMax = kRingSlots - 1; // 5-slot ring supports lag up to 4 without slot aliasing
	static constexpr int kCameraStateFloats = 128; // B[5] (Hs) length in card.cpp
	static constexpr int kShaderCount = 33;        // exact number of compute shader entry points in card.hlsl

	// Constant buffer layout matching card.cpp CB (line 20) and card.hlsl cbuffer C0 (line 8) byte-for-byte.
	struct CardCameraCB
	{
		float W = 1920.0f;
		float H = 1080.0f;
		int32_t slot = 0;
		int32_t lag = 0;
		int32_t P0 = 0;
		int32_t P1 = 0;
		int32_t P2 = 0;
		int32_t P3 = 0;
		float useP = 1.0f;
		float chain = 0.0f;
		float hasPrev = 0.0f;
		float dummy = 0.0f;
	};
	static_assert(sizeof(CardCameraCB) == 48, "CardCameraCB must match card.cpp CB layout (48 bytes)");

	// Internal correction switch (order item b; NOT exposed in Config).
	// Prepared for the future joint-correction pass: exactly one correction runs, never two in a row.
	enum class CorrectionMode : uint8_t
	{
		None = 0,       // Fit only: leave output field untouched, still run EndPair so camera record stays valid
		CameraRule = 1  // Version 1 block rule (steps 6..9 of card.hlsl)
	};

	// Output mark bits per block (Spec Section 6). Bit 1 alone (value 2) means NOT replaced.
	enum OutputMarkBits : uint8_t
	{
		kMarkKnown = 1u,            // bit 0: block vector replaced by correction
		kMarkPlaneBetter = 2u,      // bit 1: camera plane had smaller expected error than rings (alone => NOT replaced)
		kMarkTrustHint = 4u,        // bit 2: reserved for Step 4 (known && stated error <= 0.3 px)
		kMarkMovesWithCamera = 8u   // bit 3: reserved for Step 4 (known && within 1 px of camera plane)
	};

	// Forward-compatible camera record POD (Spec Section 6; published as product in Step 4).
	// Units: 1080p px, centre origin, x right, y down. Maps frame A -> frame B; hInv maps B -> A.
	struct SceneCameraRecord
	{
		int64_t fromFrame = 0;
		int64_t toFrame = 0;
		uint64_t streamEra = 0;
		bool valid = false;
		float h[9] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f };
		float hInv[9] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f };
		int32_t solidBlocks = 0;
		int32_t measuredBlocks = 0;
		int32_t activeBlocks = 0;
		int32_t replacedBlocks = 0;
		int32_t onPlaneBlocks = 0;
		float planeShare = 0.0f;
		float pictureSpread = 0.0f;
		float shiftPx = 0.0f;
	};

	// Shared camera motion evaluator (Spec Section 6 line 78):
	//   w = h6*X + h7*Y + h8
	//   motion = ((h0*X + h1*Y + h2)/w - X, (h3*X + h4*Y + h5)/w - Y)
	// For a 4K source, scale h2, h5 by 2 and divide h6, h7 by 2 before calling, or scale coordinates to 1080p and double output.
	// Returns false and zeroes outDx/outDy if w is zero/non-finite or the result is non-finite.
	inline bool EvaluateCameraMotion(const float h[9], float x, float y, float& outDx, float& outDy) noexcept
	{
		outDx = 0.0f;
		outDy = 0.0f;
		if (!h)
			return false;
		const float w = h[6] * x + h[7] * y + h[8];
		if (!std::isfinite(w) || w == 0.0f)
			return false;
		const float dx = (h[0] * x + h[1] * y + h[2]) / w - x;
		const float dy = (h[3] * x + h[4] * y + h[5]) / w - y;
		if (!std::isfinite(dx) || !std::isfinite(dy))
			return false;
		outDx = dx;
		outDy = dy;
		return true;
	}

	// Builds a SceneCameraRecord snapshot from the raw 128-float Hs readback buffer without mutating hs.
	inline SceneCameraRecord MakeCameraRecordFromState(const std::array<float, kCameraStateFloats>& hs) noexcept
	{
		SceneCameraRecord rec;
		rec.valid = hs[127] > 0.0f;
		if (rec.valid)
		{
			for (int i = 0; i < 9; ++i)
			{
				rec.h[i] = hs[static_cast<std::size_t>(i)];
				rec.hInv[i] = hs[static_cast<std::size_t>(50 + i)];
			}
			rec.solidBlocks = static_cast<int32_t>(hs[126]);
			rec.planeShare = hs[65];
			rec.pictureSpread = hs[64];
			rec.shiftPx = std::hypot(rec.h[2], rec.h[5]);
		}
		return rec;
	}

	// Forward-compatible auxiliary per-cell metadata beside the finished vector field (Order item c, Spec Section 6).
	// "Moves with camera" is a hint, never "behind"; no mark means nothing. On moving things the block
	// vector is the thing's motion, not the wall's. The error is a decision number, not an error map.
	// Note: cellSizePx, thingId, and repairedMask reserve room for the future joint-correction pass
	// (e.g. 8 px cells, per-cell thing id, repaired mark) and remain unused/default in Step 1.
	struct SceneCameraFieldAux
	{
		int32_t gridWidth = 0;
		int32_t gridHeight = 0;
		int32_t cellSizePx = kBlockSizePx;
		std::vector<float> statedErrorPx;
		std::vector<uint8_t> marks;
		std::vector<uint16_t> thingId;     // reserved for future joint pass (unused in Step 1)
		std::vector<uint8_t> repairedMask; // reserved for future joint pass (unused in Step 1)
	};

	// Result returned by CardCameraRunner::RunFit (steps 1..5).
	struct FitResult
	{
		int pairIndex = -1;
		int slot = 0;
		int lag = 0;
		bool historyReady = false; // exact `ok = lag >= min(lagMax, 3)` from card.cpp:49
	};

	// Standalone NVIDIA D3D11_1 device creation helper matching card.cpp:29-30 (VendorId == 0x10DE, FL 11_1).
	// On success, transfers one COM reference each to *outDevice and *outContext (caller owns Release()).
	// On failure, leaves outputs null and populates *outError when non-null.
	bool CreateNvidiaD3D11_1Device(
		ID3D11Device** outDevice,
		ID3D11DeviceContext** outContext,
		std::string* outError = nullptr);

	// Step 1 D3D11_1 compute runner for unchanged card.hlsl.
	// Thread-safety: NOT thread-safe; call on the thread owning the D3D11 immediate context.
	class CardCameraRunner
	{
	public:
		CardCameraRunner();
		~CardCameraRunner();
		CardCameraRunner(const CardCameraRunner&) = delete;
		CardCameraRunner& operator=(const CardCameraRunner&) = delete;
		CardCameraRunner(CardCameraRunner&&) noexcept;
		CardCameraRunner& operator=(CardCameraRunner&&) noexcept;

		// Initializes all 33 compute shaders (CS 5.0, O3 | IEEE_STRICTNESS) and GPU resources on an existing
		// D3D11_1 device/context. Requires device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 (18 UAV slots).
		bool Init(ID3D11Device* device, ID3D11DeviceContext* context);
		void Shutdown();
		bool IsInitialized() const noexcept;
		const std::string& LastError() const noexcept;
		uint64_t AllocatedVramBytes() const noexcept;

		// Resets sequence state (lastResetPair = -1, hasPrev = false) and zeroes all GPU buffers and textures
		// so a new sequence begins with zero cross-clip state leakage.
		bool ResetState();

		// Step 0: uploads pic[frameIndex % 5] (960x540 R8_UNORM) and dispatches BlurX, BlurY, Slope.
		// Mirrors card.cpp:45-47 for frameIndex = t + 1 (starting at frameIndex = 0 before pair 0).
		bool UploadHalfPictureAndPreprocess(
			int frameIndex,
			const uint8_t* halfLuma960x540, // PRECISION-OK CAMERA-SPEC-2: 8-bit 960x540 half-luma engine input (CAMERA-BUILD-SPEC-2 s3, card.cpp:33)
			int srcStrideBytes = kHalfWidth);

		// Steps 1..5 (FIT): uploads NVOF vectors (240x135x4 floats: fwd.xy, bwd.xy in 1080p px) into B[0]
		// slot (pairIndex % 5), binds SRVs [pic[a], pic[q], soft[s0], soft[q], sl[q], sl[a]], and runs
		// Means, Local, and when lag >= min(lagMax, 3): Hold, (Clear, Carry) x (lag-1), Neigh, Dense x2,
		// Rows, List, Tries, Best, 8x(FitSum + Red + FitSolve), Use, 4x(ShSum + Red + ShSolve).
		// Never reads matcher vectors.
		bool RunFit(
			int pairIndex,
			const float* nvofVecs240x135x4,
			int lagMax,
			bool hasPrev,
			bool chain,
			bool useP,
			FitResult& outFit);

		// Steps 6..9 (CORRECTION): sits behind the single internal CorrectionMode switch.
		// - CameraRule: uploads matcherField8040x4 into B[9]; if ok runs Struct, Costs, Meas,
		//               2 rounds of rings + self-check, Final, EndPair, Past; else runs Through.
		// - None:       does not upload B[9] or touch output field B[14]; if ok still runs EndPair
		//               so the camera record (Hs[0..8], Hs[40..49], Hs[50..58], Hs[126]) stays valid.
		bool RunCorrection(
			int pairIndex,
			const float* matcherField8040x4,
			bool ok,
			CorrectionMode mode);

		// Convenience wrapper executing RunFit -> RunCorrection in exact card.cpp order,
		// propagating hasPrev automatically across pairs.
		bool RunPair(
			int pairIndex,
			const float* nvofVecs240x135x4,
			const float* matcherField8040x4,
			int lagMax,
			bool chain,
			bool useP,
			CorrectionMode mode = CorrectionMode::CameraRule);

		// Reads back B[5] (128 floats) with outHs[127] = lastOk ? outHs[49] : 0.f (exact card.cpp:57 behavior).
		bool ReadbackCameraState(std::array<float, kCameraStateFloats>& outHs);

		// Reads back B[14] (8040 * 4 floats: fused.x, fused.y, statedError, takenFlags).
		bool ReadbackOutputField(std::vector<float>& outVec4x8040);

		bool HasPreviousPair() const noexcept;
		FitResult LastFitResult() const noexcept;

	private:
		struct Impl;
		std::unique_ptr<Impl> m_impl;
	};
} // namespace VpSceneCamera
