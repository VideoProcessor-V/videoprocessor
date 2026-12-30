// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Scene camera (CAMERA-BUILD-SPEC-2, Step 4): live D3D11_1 compute engine integrated inside
// MotionWarp::Estimate with native D3D11 <-> libplacebo texture sharing, zero CPU waits,
// background shader warm-up, kUserCameraModel VRAM accounting, all Section 7 silent & forgetting
// rules, and clean FIT vs CORRECTION separation prepared for the future joint-correction pass.
//
// Spec Section 6 semantics (mandatory contract for all future readers):
// "Moves with camera" is a hint, never "behind"; no mark means nothing. On moving things the block
// vector is the thing's motion, not the wall's. The error is a decision number, not an error map.
#pragma once

#include <VP-V/modules/motion/estimation/scene_camera/CardCameraRunner.h>
#include <VP-V/modules/motion/estimation/scene_camera/SceneCameraInput.h>

#include <libplacebo/cache.h>
#include <libplacebo/gpu.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11Texture2D;

namespace VpSceneCamera
{
	static constexpr int kEngineShaderCount = 37;      // 33 from card.hlsl + 4 [NEW] (LoadVec, LoadMatcher, Check, Write)
	static constexpr uint32_t kUnitVersion = 1u;       // kSceneCamera unit version (ProductCatalog.h)
	static constexpr double kMaxFilmRateHz = 36.0;     // GENERAL-REF: CAMERA-BUILD-SPEC-2 s7 film rate above 36 Hz silent (50/60p)
	static constexpr int kSupportedWidth1080 = 1920;   // GENERAL-REF: CAMERA-BUILD-SPEC-2 s7 1920x1080 supported size
	static constexpr int kSupportedHeight1080 = 1080;  // GENERAL-REF: CAMERA-BUILD-SPEC-2 s7 1920x1080 supported size
	static constexpr int kSupportedWidth4K = 3840;     // GENERAL-REF: CAMERA-BUILD-SPEC-2 s7 3840x2160 lowRes=all supported size
	static constexpr int kSupportedHeight4K = 2160;    // GENERAL-REF: CAMERA-BUILD-SPEC-2 s7 3840x2160 lowRes=all supported size

	// Trust promotion rule for replaced blocks (Spec Section 6, lines 81-90).
	// Built behind ONE internal test value, NOT in Config. Version 1 default is A_KeepMatcher.
	enum class TrustOption : int32_t
	{
		A_KeepMatcher = 0,     // Version 1 default: matcher's trust stays unchanged
		B_ErrorAtMost02 = 1,   // Promote replaced block trust to 1.0 when stated error <= 0.2 px
		C_ErrorAtMost03 = 2,   // Promote replaced block trust to 1.0 when stated error <= 0.3 px
		D_AllReplaced = 3      // Promote all replaced blocks' trust to 1.0 (test-only reference)
	};

	// Scales a 1080p-reference homography to 4K source pixels (Spec Section 6 line 78: h2, h5 * 2; h6, h7 / 2).
	inline void ScaleHomographyFor4K(const float h1080[9], float out4K[9]) noexcept
	{
		if (!h1080 || !out4K)
			return;
		for (int i = 0; i < 9; ++i)
			out4K[i] = h1080[i];
		out4K[2] *= 2.0f;
		out4K[5] *= 2.0f;
		out4K[6] *= 0.5f;
		out4K[7] *= 0.5f;
	}

	// Shared camera motion evaluator (forward A -> B; Spec Section 6).
	// Origin = centre of the frame, x right, y down. For 4K coordinates set is4K = true.
	inline bool EvaluateCameraMotionForward(
		const SceneCameraRecord& rec,
		float x,
		float y,
		float& outDx,
		float& outDy,
		bool is4K = false) noexcept
	{
		outDx = 0.0f;
		outDy = 0.0f;
		if (!rec.valid)
			return false;
		if (is4K)
		{
			float h4k[9];
			ScaleHomographyFor4K(rec.h, h4k);
			return EvaluateCameraMotion(h4k, x, y, outDx, outDy);
		}
		return EvaluateCameraMotion(rec.h, x, y, outDx, outDy);
	}

	// Shared camera motion evaluator (backward B -> A via hInv; Spec Section 6).
	inline bool EvaluateCameraMotionBackward(
		const SceneCameraRecord& rec,
		float x,
		float y,
		float& outDx,
		float& outDy,
		bool is4K = false) noexcept
	{
		outDx = 0.0f;
		outDy = 0.0f;
		if (!rec.valid)
			return false;
		if (is4K)
		{
			float h4k[9];
			ScaleHomographyFor4K(rec.hInv, h4k);
			return EvaluateCameraMotion(h4k, x, y, outDx, outDy);
		}
		return EvaluateCameraMotion(rec.hInv, x, y, outDx, outDy);
	}

	// Active block rectangle inside [0, 120) x [0, 67) wholly contained in Identity.picture (Spec Section 7).
	struct ActiveBlockRect
	{
		int32_t x0 = 0;
		int32_t y0 = 0;
		int32_t x1 = kBlockCols;
		int32_t y1 = kBlockRows;
		bool cropped = false;

		bool operator==(const ActiveBlockRect& o) const noexcept
		{
			return x0 == o.x0 && y0 == o.y0 && x1 == o.x1 && y1 == o.y1 && cropped == o.cropped;
		}
		bool operator!=(const ActiveBlockRect& o) const noexcept { return !(*this == o); }
		bool Empty() const noexcept { return x1 <= x0 || y1 <= y0; }
	};

	// Converts a 1080p active-picture rectangle [left, top, right, bottom) into the rectangle of
	// 16 x 16 blocks wholly inside it. Empty or full-frame input keeps cropped = false so full-area
	// frames execute the exact byte-equal card.hlsl boundary checks.
	inline ActiveBlockRect ComputeActiveBlockRect(int left, int top, int right, int bottom) noexcept
	{
		ActiveBlockRect r;
		if (right <= left || bottom <= top)
			return r;
		const int cl = (std::max)(0, left);
		const int ct = (std::max)(0, top);
		const int cr = (std::max)(0, right);
		const int cb = (std::max)(0, bottom);
		r.x0 = (std::min)(kBlockCols, (cl + kBlockSizePx - 1) / kBlockSizePx);
		r.y0 = (std::min)(kBlockRows, (ct + kBlockSizePx - 1) / kBlockSizePx);
		r.x1 = (std::min)(kBlockCols, cr / kBlockSizePx);
		r.y1 = (std::min)(kBlockRows, cb / kBlockSizePx);
		r.cropped = !(r.x0 == 0 && r.y0 == 0 && r.x1 == kBlockCols && r.y1 == kBlockRows);
		return r;
	}

	// Derived from camera block grid geometry (Rule 1): half of one 16 x 16 reference block
	// (8 px at 1080p, equivalent to 16 source px at 4K) is the exact half-quantum dead-band
	// that prevents few-line active-picture jitter around a 16 px block edge from clearing
	// temporal camera memory every frame, while genuine aspect-ratio changes (> half a block)
	// immediately commit the new crop and clear history when the active block grid changes.
	static constexpr int kCropHysteresisPx = kBlockSizePx / 2;

	// Resolves a pair's active picture rectangle [left, top, right, bottom) in source raster pixels
	// from the pair's own frames A and B (FrameAnalysis Identity.picture), falling back to the
	// host's latest trusted picture only when neither frame carries a valid area (or when A and B
	// are disjoint). Returns true when a non-empty rect was resolved; false writes {0,0,0,0} (whole raster).
	inline bool ResolvePairPictureRect(
		bool hasA, const int rectA[4], int wA, int hA,
		bool hasB, const int rectB[4], int wB, int hB,
		int rasterW, int rasterH,
		bool hasFallback, const int fallback[4],
		int outRect[4]) noexcept
	{
		if (!outRect)
			return false;
		outRect[0] = outRect[1] = outRect[2] = outRect[3] = 0;
		if (rasterW <= 0 || rasterH <= 0)
			return false;

		auto clampValid = [rasterW, rasterH](bool has, const int r[4], int w, int h, int clamped[4]) noexcept -> bool {
			if (!has || !r || w != rasterW || h != rasterH)
				return false;
			clamped[0] = (std::max)(0, (std::min)(rasterW, r[0]));
			clamped[1] = (std::max)(0, (std::min)(rasterH, r[1]));
			clamped[2] = (std::max)(0, (std::min)(rasterW, r[2]));
			clamped[3] = (std::max)(0, (std::min)(rasterH, r[3]));
			return clamped[2] > clamped[0] && clamped[3] > clamped[1];
		};

		int cA[4] = { 0, 0, 0, 0 };
		int cB[4] = { 0, 0, 0, 0 };
		const bool okA = clampValid(hasA, rectA, wA, hA, cA);
		const bool okB = clampValid(hasB, rectB, wB, hB, cB);

		if (okA && okB)
		{
			const int inter[4] = {
				(std::max)(cA[0], cB[0]),
				(std::max)(cA[1], cB[1]),
				(std::min)(cA[2], cB[2]),
				(std::min)(cA[3], cB[3])
			};
			if (inter[2] > inter[0] && inter[3] > inter[1])
			{
				for (int i = 0; i < 4; ++i)
					outRect[i] = inter[i];
				return true;
			}
		}
		else if (okA)
		{
			for (int i = 0; i < 4; ++i)
				outRect[i] = cA[i];
			return true;
		}
		else if (okB)
		{
			for (int i = 0; i < 4; ++i)
				outRect[i] = cB[i];
			return true;
		}

		int cFb[4] = { 0, 0, 0, 0 };
		if (clampValid(hasFallback, fallback, rasterW, rasterH, cFb))
		{
			for (int i = 0; i < 4; ++i)
				outRect[i] = cFb[i];
			return true;
		}
		return false;
	}

	// Stateful half-block crop hysteresis (Entry #40 Should-Fix 5).
	struct CropHysteresisState
	{
		bool hasCommitted = false;
		int committedPx[4] = { 0, 0, kRefWidth, kRefHeight };
		ActiveBlockRect activeRect{};
	};

	// Updates committed active-picture bounds in 1080p reference pixels [left, top, right, bottom)
	// with half-block dead-band hysteresis (kCropHysteresisPx = 8 px). Empty/invalid input normalizes
	// to the full 1920x1080 reference frame. Returns true when state.activeRect is non-empty; sets
	// outClearedHistory = true iff the edge moved by more than kCropHysteresisPx AND changed activeRect.
	inline bool UpdateCropWithHysteresis(
		CropHysteresisState& state,
		const int inPx[4],
		bool& outClearedHistory) noexcept
	{
		outClearedHistory = false;
		int normPx[4] = { 0, 0, kRefWidth, kRefHeight };
		if (inPx && inPx[2] > inPx[0] && inPx[3] > inPx[1])
		{
			normPx[0] = (std::max)(0, (std::min)(kRefWidth, inPx[0]));
			normPx[1] = (std::max)(0, (std::min)(kRefHeight, inPx[1]));
			normPx[2] = (std::max)(0, (std::min)(kRefWidth, inPx[2]));
			normPx[3] = (std::max)(0, (std::min)(kRefHeight, inPx[3]));
			if (normPx[2] <= normPx[0] || normPx[3] <= normPx[1])
			{
				normPx[0] = 0;
				normPx[1] = 0;
				normPx[2] = kRefWidth;
				normPx[3] = kRefHeight;
			}
		}

		if (!state.hasCommitted)
		{
			for (int i = 0; i < 4; ++i)
				state.committedPx[i] = normPx[i];
			state.activeRect = ComputeActiveBlockRect(normPx[0], normPx[1], normPx[2], normPx[3]);
			state.hasCommitted = true;
			return !state.activeRect.Empty();
		}

		int maxDelta = 0;
		for (int i = 0; i < 4; ++i)
		{
			const int d = std::abs(normPx[i] - state.committedPx[i]);
			if (d > maxDelta)
				maxDelta = d;
		}
		if (maxDelta <= kCropHysteresisPx)
			return !state.activeRect.Empty();

		const ActiveBlockRect nextRect = ComputeActiveBlockRect(normPx[0], normPx[1], normPx[2], normPx[3]);
		outClearedHistory = (nextRect != state.activeRect);
		for (int i = 0; i < 4; ++i)
			state.committedPx[i] = normPx[i];
		state.activeRect = nextRect;
		return !state.activeRect.Empty();
	}

	// Solid-test lag n = clamp(round(filmRateHz / 8), 3, 4) (Spec Section 4).
	inline int ComputeLagMax(double filmRateHz) noexcept
	{
		if (!(filmRateHz > 0.0) || !std::isfinite(filmRateHz))
			return 3;
		const int n = static_cast<int>(std::lround(filmRateHz / 8.0));
		return n < 3 ? 3 : (n > 4 ? 4 : n);
	}

	// Supported size check (Spec Section 7): 1920x1080, or 3840x2160 with dejudder_low_res = all,
	// searching instance at 1920x1080 (engine half-picture 960x540).
	inline bool IsSupportedSize(int outerW, int outerH, bool outerLowResAll, int searchW, int searchH) noexcept
	{
		if (searchW != kSupportedWidth1080 || searchH != kSupportedHeight1080)
			return false;
		const bool is1080 = (outerW == kSupportedWidth1080 && outerH == kSupportedHeight1080);
		const bool is4kAll = (outerW == kSupportedWidth4K && outerH == kSupportedHeight4K && outerLowResAll);
		return is1080 || is4kAll;
	}

	// Formats the Spec Section 7 "Camera:" status line:
	//   active: "on, solid 35 %, on the plane 59 %, replaced 78 %"
	//   silent: "none: <reason>"
	inline std::string FormatStatusLine(bool active, const SceneCameraRecord& rec, const std::string& silentReason)
	{
		if (active && rec.valid)
		{
			const double denom = rec.activeBlocks > 0 ? static_cast<double>(rec.activeBlocks) : static_cast<double>(kBlockCount);
			const auto pct = [](double ratio) -> int {
				const double clamped = ratio < 0.0 ? 0.0 : (ratio > 1.0 ? 1.0 : ratio);
				return static_cast<int>(std::lround(clamped * 100.0));
			};
			const int solidPct = pct(static_cast<double>(rec.solidBlocks) / denom);
			const int planePct = pct(static_cast<double>(rec.planeShare));
			const int replacedPct = pct(static_cast<double>(rec.replacedBlocks) / denom);
			char buf[128] = {};
			std::snprintf(buf, sizeof(buf), "on, solid %d %%, on the plane %d %%, replaced %d %%",
				solidPct, planePct, replacedPct);
			return std::string(buf);
		}
		if (silentReason.empty())
			return std::string();
		return std::string("none: ") + silentReason;
	}

	// Background shader warm-up cache (called ONLY from MotionWarmupJob.h on its worker thread,
	// NEVER from the drawing/render thread!). Compiles all 37 entry points with cs_5_0, /O3, /Gis.
	bool PrecompileAllSceneCameraShaders(std::string* outError = nullptr);
	bool AreSceneCameraShadersReady() noexcept;
	bool DidSceneCameraShaderCompileFail(std::string* outError = nullptr);
	// Test-only reset of the process-wide precompiled shader blob cache (NEVER called in production).
	void ResetSceneCameraShaderCacheForTest();

	// Disk shader cache in existing libplacebo pl_cache (Entry #40 Should-Fix 4):
	// content-addressed 37-shader DXBC bundle ("VPVSCAM1") verified by HLSL hash and FNV-1a checksum.
	uint64_t SceneCameraShaderCacheKey() noexcept;
	bool HasSceneCameraShadersInPlCache(pl_cache cache) noexcept;
	bool TryLoadSceneCameraShadersFromPlCache(pl_cache cache, std::string* outError = nullptr);
	bool SerializeSceneCameraShadersToPlCacheBlob(std::vector<uint8_t>& outPlCacheBlob);

	// Off-draw-thread D3D11_1 device resource prebuild stage (Entry #40 Should-Fix 3):
	// creates all 37 ID3D11ComputeShaders + ~27 MB buffers/textures on the warm-up worker thread
	// (strictly ID3D11Device::Create*, never touching ID3D11DeviceContext or pl_d3d11_wrap) so first
	// use and off->on re-enables adopt in O(1) with 0 shaders / 0 bytes created on the drawing thread.
	bool PrebuildSceneCameraDeviceResources(
		ID3D11Device* device,
		std::string* outError = nullptr,
		const std::atomic<bool>* cancel = nullptr);
	bool HasPrebuiltSceneCameraDeviceResources(ID3D11Device* device) noexcept;
	bool IsSceneCameraPrebuildInFlight(ID3D11Device* device) noexcept;
	void SetSceneCameraPrebuildInFlight(ID3D11Device* device, bool inFlight) noexcept;
	void ReleasePrebuiltSceneCameraDeviceResources(ID3D11Device* device = nullptr);

	// Exact per-reason silent and active pair counters (Entry #40 Must-Fix 2; Spec Section 9).
	struct SilentReasonCounts
	{
		uint64_t totalPairs = 0;
		uint64_t activePairs = 0;
		uint64_t warmingUp = 0;
		uint64_t repeat = 0;
		uint64_t unknownSceneVerdict = 0;
		uint64_t cut = 0;
		uint64_t fade = 0;
		uint64_t unsupportedSize = 0;
		uint64_t unsupportedRate = 0;
		uint64_t estSplit = 0;
		uint64_t noOpticalFlow = 0;
		uint64_t motionLate = 0;
		uint64_t gap = 0;
		uint64_t emptyPictureArea = 0;
		uint64_t tooFewSolidBlocks = 0;
		uint64_t sessionDisabled = 0;
		uint64_t samePairReused = 0;
	};

	// Render-thread initialization and per-step timing telemetry (Entry #40 Should-Fix 3).
	struct TimingTelemetry
	{
		uint64_t shadersCreatedOnDrawThread = 0;
		uint64_t bytesCreatedOnDrawThread = 0;
		uint64_t prebuiltAdoptions = 0;
		uint64_t spreadInitSteps = 0;
		double maxInitStepMs = 0.0;
		double maxPrepareMs = 0.0;
		double maxExecuteMs = 0.0;
		double maxTotalStepMs = 0.0;
	};

	struct PairInput
	{
		pl_gpu gpu = nullptr;
		uint64_t fromSeq = 0;
		uint64_t toSeq = 0;
		uint64_t streamEra = 0;
		int outerWidth = 0;
		int outerHeight = 0;
		bool outerLowResAll = false;
		int searchWidth = 0;
		int searchHeight = 0;
		double filmRateHz = 0.0;
		bool opticalFlowEnabled = true;
		bool estSplit = false;
		bool u7Known = false;                // Entry #40 Must-Fix 2: fail-closed when U7 scene verdict is unknown
		bool u7Cut = false;
		bool u7Fade = false;
		bool isRepeat = false;
		int pictureRect[4] = { 0, 0, 0, 0 }; // 1080p input px [left, top, right, bottom); empty = full area
		const MotionAhead::Flow* flow = nullptr;
		ID3D11Texture2D* nvofFwdTex = nullptr;
		ID3D11Texture2D* nvofBwdTex = nullptr;
	};

	enum class PrepareResult : uint8_t
	{
		Silent = 0,        // field untouched; caller skips copy/flush/execute
		ReuseSamePair = 1, // exact same (from, to, era) estimated twice; reuse stored FieldOut & Aux without advancing memory
		RunGpu = 2         // caller copies matcher field -> FieldInTex(), calls pl_gpu_flush, then ExecutePreparedPair()
	};

	struct PairOutput
	{
		bool fieldModified = false;  // true -> caller copies FieldOutTex() -> matcher field
		bool auxValid = false;       // true -> AuxTex() holds 120x68 statedError + marks for this pair
		bool samePairReused = false;
	};

	// Live scene-camera compute engine owned lazily by the searching MotionWarp instance.
	// Off = never constructed (0 passes, 0 MB, 0 shaders).
	class SceneCameraEngine
	{
	public:
		explicit SceneCameraEngine(pl_gpu gpu);
		~SceneCameraEngine();
		SceneCameraEngine(const SceneCameraEngine&) = delete;
		SceneCameraEngine& operator=(const SceneCameraEngine&) = delete;

		void Shutdown();

		// Phase 1 (before libplacebo copy & flush): evaluates Section 7 silent/forgetting rules,
		// checks warm-up readiness, lazily creates D3D11_1 resources only when eligible to run.
		PrepareResult PrepareForPair(const PairInput& in);

		// Phase 2 (after caller copied field -> FieldInTex() and called pl_gpu_flush):
		// executes FIT (steps 0..5 + Check) and CORRECTION (behind ONE internal CorrectionMode),
		// unbinds all D3D11 CS state, and enqueues non-blocking async readback.
		bool ExecutePreparedPair(const PairInput& in, PairOutput& out);

		// Separate FIT and CORRECTION entry points (Order items a & b) for direct testing / future V2 / joint pass.
		// RunFit NEVER reads matcher output (FieldInTex / Ui).
		bool RunFit(const PairInput& in, bool& outHistoryReady);
		bool RunCorrection(const PairInput& in, bool historyReady, CorrectionMode mode, TrustOption trust, PairOutput& out);

		// Clears temporal memory (pairs 1 & 2 after clear are silent). Safe to call outside D3D11 flush scope.
		void ForgetHistory(const char* reason = "waiting");

		// Late-cut withdrawal (Spec Section 7): withdraws stored records in streamEra with toFrame >= cutSeq and clears memory.
		void WithdrawFromCut(uint64_t cutSeq, uint64_t streamEra);

		// Scans stored records in streamEra with a read-only confirmed-cut predicate and withdraws from the earliest cut on.
		void SweepLateCuts(uint64_t streamEra, const std::function<bool(uint64_t)>& isConfirmedCut);

		// Non-blocking poll of completed async readbacks + lookup of stored record for `toSeq` in `streamEra` (0 = any era).
		bool RecordOf(uint64_t toSeq, uint64_t streamEra, SceneCameraRecord& out) const;

		// Libplacebo-wrapped native D3D11 textures (120 x 68 RGBA32F; null when uninitialized or session-disabled).
		pl_tex FieldInTex() const noexcept;
		pl_tex FieldOutTex() const noexcept;
		pl_tex AuxTex() const noexcept;
		bool LastFieldModified() const noexcept;

		// Internal test-only switches (NOT exposed in Config; Spec Section 6 & Order item b).
		void SetCorrectionMode(CorrectionMode mode) noexcept;
		CorrectionMode GetCorrectionMode() const noexcept;
		void SetTrustOption(TrustOption opt) noexcept;
		TrustOption GetTrustOption() const noexcept;

		// Prepared unused overlay block mask (Spec Section 7; 8040 uints, nonzero = excluded; null = off).
		void SetOverlayMask(const uint32_t* mask8040);

		// Records an external interop/copy/execute failure from MotionWarp so it is never swallowed silently.
		void NoteExternalFailure(const std::string& reason, bool fatal = false);

		// When true (real player), EnsureInitialized prefers prebuilt off-thread adoption, waits while
		// prebuild is in flight, or spreads draw-thread creation across bounded slices (never 37 shaders
		// + 27 MB in a single render step). Default false keeps direct unit tests running on pair 0.
		void SetPreferAsyncOrSpreadInit(bool on) noexcept;
		bool GetPreferAsyncOrSpreadInit() const noexcept;

		// Thread-safe status, session-availability, silent-reason, timing & diagnostic counters.
		std::string StatusText() const;
		bool SessionDisabled() const noexcept;
		std::string SessionDisabledReason() const;
		uint64_t AllocatedVramBytes() const noexcept;
		uint64_t ReadbackDropCount() const noexcept;
		uint64_t ReadbackErrorCount() const noexcept;
		uint64_t ExecuteFailureCount() const noexcept;
		std::string LastExecuteError() const;
		SilentReasonCounts GetSilentReasonCounts() const;
		uint64_t UnknownSceneVerdictCount() const noexcept;
		TimingTelemetry GetTimingTelemetry() const;
		void ResetTimingTelemetryForTest();

		// Test-only synchronous drain for deterministic readback verification (NEVER called in production).
		void FlushReadbacksForTest();

	private:
		struct Impl;
		std::unique_ptr<Impl> m_impl;
	};
} // namespace VpSceneCamera
