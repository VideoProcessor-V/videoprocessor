// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Independent Adversarial Red-Team Tests for Scene Camera Step 5 (GPU / WARP Acceptance Suite).
// Strictly separate from the Steps 2-4 production author (Rule 8).
//
// Implements CAMERA-BUILD-SPEC-2 Section 9 Acceptance Tests 1-7 and Claude's 2026-12-28 Camera Order (a-d):
//   - Acceptance5_BackgroundWarmupAndZeroWaitAsyncReadbackRing:
//     Proves silent "none: warming up" + 0 MB VRAM before warm-up, MotionWarmupJob::Controller::Prepare
//     precompiling all 37 HLSL shaders off the render thread even on a satisfied libplacebo disk-cache hit,
//     8 rapid non-blocking pairs over the 4-slot async readback ring, and visible NoteExternalFailure /
//     session-off latch behavior.
//   - Acceptance1_OnVsOffVsOriginalAndJointCorrectionPrep:
//     Proves ON alters ONLY (x, y) of mark-1 blocks (leaving .z trust under TrustOption A, .w match error,
//     row 68, non-mark-1 blocks including mark-2-alone, Forward/Backward raw searches, FrameTrust, and
//     Occlusion 0.0 ULP bit-identical to OFF), OFF/live-toggle-off allocates 0 MB kUserCameraModel,
//     standalone RunFit never reads matcher output, and CorrectionMode::None serves valid kSceneCamera
//     while leaving matcher field 0.0 ULP untouched (with CameraRule positive control).
//   - Acceptance2_FourKLowResAllEnlargementDoublesVectorsAndActiveErrorOnly:
//     Proves 3840x2160 lowRes=all (120x68 inner -> 240x135 outer) doubles vectors and active stated error
//     (v.g > 0) while leaving silent 9.0 (v.g == 0) exact 9.0, plus ScaleHomographyFor4K accuracy and
//     3840x2160 lowRes=search unsupported-size negative control.
//   - Acceptance3_ParityWithStep1CardHlslAndBlackBarPictureGating:
//     Proves exact parity between SceneCameraEngine (scene_camera.hlsl) and Step 1 CardCameraRunner
//     (card.hlsl) on full picture area, letterbox Identity.picture gating excluding adversarial moving
//     black-bar texture (with ungated negative control), and mid-stream picture-area change clearing memory.
//   - Acceptance4_SamePairDeduplicationReusesOutputWithoutAdvancingMemory:
//     Proves repeated Estimate/PrepareForPair for the exact same (from, to, era) returns ReuseSamePair
//     and leaves Hs/Rg temporal memory 0.0 ULP identical to a clean single-pass baseline on the next pair.
//   - Acceptance6_AllSpecSection7SilentForgettingTriggersAndStatusFormat:
//     Proves every Spec Section 7 silent & forgetting trigger: exact "Camera:" active status format,
//     repeated frame skipping while keeping memory, gap/seek/era clearing memory, cut & late-cut
//     WithdrawFromCut/SweepLateCuts (with pre-cut and other-era survival negative controls), fade,
//     rate > 36 Hz, unsupported size, estSplit, missing vs late NVOF, degenerate all-black/constant
//     zero-NaN/Inf handling, and < D3D_FEATURE_LEVEL_11_1 session-disabled latch + FallbackCatalog "camera_model".
//   - Acceptance7_EndToEndSyntheticPanAndMovingForegroundObject:
//     Proves 1920x1080 6-frame synthetic fractional pan + moving foreground object: background blocks
//     receive mark 1 & mark 8 matching ground-truth homography, moving foreground retains object motion
//     without mark 8 and stays non-mark-1 on smooth-interior moving patch, kSceneCamera via SkeletonMemo
//     serves accurate h/hInv, and next-pair raw Forward/Backward searches are 0.0 ULP bit-identical
//     between CameraRule and None (proving next-pair search never reads back corrected field).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/WarmCacheMarker.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/estimation/EstimateState.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/MotionValidity.h>
#include <VP-V/modules/motion/estimation/MotionWarmupJob.h>
#include <VP-V/modules/motion/estimation/SceneCameraFill.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/motion/estimation/scene_camera/CardCameraRunner.h>
#include <VP-V/modules/motion/estimation/scene_camera/SceneCameraEngine.h>
#include <VP-V/modules/motion/estimation/scene_camera/SceneCameraInput.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <libplacebo/cache.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/gpu.h>
#include <libplacebo/log.h>
#include <libplacebo/renderer.h>

#include <d3d11_1.h>
#include <dxgi.h>
#include <wrl/client.h>

#include "CppUnitTest.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		constexpr float kStep5PanDx1080 = 6.375f;  // Exact S10.5 = 102; fractional 3/8 px between matcher quarter-pel steps
		constexpr float kStep5PanDy1080 = -2.25f;  // Exact S10.5 = -36
		constexpr float kStep5ObjDx1080 = -8.0f;   // Exact S10.5 = -128
		constexpr float kStep5ObjDy1080 = 4.0f;    // Exact S10.5 = +64

		std::wstring Step5GpuToWide(const std::string& text)
		{
			return std::wstring(text.begin(), text.end());
		}

		uint32_t Step5GpuFloatBits(float v) noexcept
		{
			uint32_t bits = 0;
			std::memcpy(&bits, &v, sizeof(bits));
			return bits;
		}

		struct Step5GpuVramResetGuard
		{
			Step5GpuVramResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
			~Step5GpuVramResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
			Step5GpuVramResetGuard(const Step5GpuVramResetGuard&) = delete;
			Step5GpuVramResetGuard& operator=(const Step5GpuVramResetGuard&) = delete;
		};

		uint64_t Step5GpuCameraModelVramBytes()
		{
			const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
			for (const std::pair<uint16_t, uint64_t>& kv : snap.heldById)
				if (kv.first == VpSkeleton::kUserCameraModel)
					return kv.second;
			return 0u;
		}

		struct Step5GpuDevice
		{
			pl_log log = nullptr;
			pl_d3d11 d3d = nullptr;
			std::string adapterName;

			bool Create(bool forceFl11_0 = false)
			{
				pl_log_params lp = pl_log_default_params;
				lp.log_level = PL_LOG_WARN;
				log = pl_log_create(PL_API_VER, &lp);
				if (!log)
					return false;
				pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams(&adapterName);
				if (forceFl11_0)
				{
					dp.min_feature_level = D3D_FEATURE_LEVEL_11_0;
					dp.max_feature_level = D3D_FEATURE_LEVEL_11_0;
				}
				d3d = pl_d3d11_create(log, &dp);
				return d3d != nullptr && d3d->gpu != nullptr;
			}

			~Step5GpuDevice()
			{
				if (d3d) pl_d3d11_destroy(&d3d);
				if (log) pl_log_destroy(&log);
			}

			pl_gpu Gpu() const noexcept { return d3d ? d3d->gpu : nullptr; }
			ID3D11Device* D3dDevice() const noexcept { return d3d ? d3d->device : nullptr; }

			Step5GpuDevice() = default;
			Step5GpuDevice(const Step5GpuDevice&) = delete;
			Step5GpuDevice& operator=(const Step5GpuDevice&) = delete;
		};

		void Step5GpuEnsureShadersWarmedUp()
		{
			if (!VpSceneCamera::AreSceneCameraShadersReady())
			{
				std::string err;
				const bool ok = VpSceneCamera::PrecompileAllSceneCameraShaders(&err);
				Assert::IsTrue(ok, Step5GpuToWide("PrecompileAllSceneCameraShaders failed: " + err).c_str());
			}
			Assert::IsTrue(VpSceneCamera::AreSceneCameraShadersReady(), L"scene camera shaders must be ready");
			Assert::IsFalse(VpSceneCamera::DidSceneCameraShaderCompileFail(), L"scene camera shader compile must not have failed");
		}

		// Fast deterministic multi-octave continuous 2D texture field in [36, 218] (8-bit luma units).
		// Non-periodic with strong isotropic 2D gradients everywhere -> thousands of solid blocks & sharp homography fit.
		class Step5GpuProceduralField
		{
		public:
			Step5GpuProceduralField()
			{
				uint32_t s = 0x12345678u;
				for (size_t i = 0; i < table_.size(); ++i)
				{
					s = s * 1664525u + 1013904223u;
					table_[i] = static_cast<float>((s >> 8) & 0xFFFFu) / 65535.0f;
				}
			}

			float SampleBilinear(float u, float v) const noexcept
			{
				const int ix = static_cast<int>(std::floor(u));
				const int iy = static_cast<int>(std::floor(v));
				const float fx = u - static_cast<float>(ix);
				const float fy = v - static_cast<float>(iy);
				const int x0 = ix & 255;
				const int y0 = iy & 255;
				const int x1 = (x0 + 1) & 255;
				const int y1 = (y0 + 1) & 255;
				const float a = table_[static_cast<size_t>(y0) * 256u + static_cast<size_t>(x0)];
				const float b = table_[static_cast<size_t>(y0) * 256u + static_cast<size_t>(x1)];
				const float c = table_[static_cast<size_t>(y1) * 256u + static_cast<size_t>(x0)];
				const float d = table_[static_cast<size_t>(y1) * 256u + static_cast<size_t>(x1)];
				const float ab = a + (b - a) * fx;
				const float cd = c + (d - c) * fx;
				return ab + (cd - ab) * fy;
			}

			// Evaluates continuous background luma in 1080p coordinates (x, y) in [36, 218].
			float EvalBackground1080(float x, float y) const noexcept
			{
				const float o1 = SampleBilinear(x * 0.13f + 13.2f, y * 0.13f + 7.4f);
				const float o2 = SampleBilinear(x * 0.29f + 71.7f, y * 0.29f + 41.3f);
				const float o3 = SampleBilinear(x * 0.057f + 119.1f, y * 0.057f + 193.5f);
				const float val = 36.0f + 182.0f * (0.45f * o1 + 0.35f * o2 + 0.20f * o3);
				return val < 32.0f ? 32.0f : (val > 224.0f ? 224.0f : val);
			}

		private:
			std::array<float, 256u * 256u> table_{};
		};

		struct Step5GpuSyntheticOptions
		{
			float panDx1080 = kStep5PanDx1080;
			float panDy1080 = kStep5PanDy1080;
			bool hasMovingObject = false;
			float objCenterX0 = 960.0f;  // 1080p px at frameIndex == 0
			float objCenterY0 = 540.0f;
			float objHalfSize = 32.0f;   // 64x64 px (4x4 blocks) smooth-dome moving foreground patch
			float objDx1080 = kStep5ObjDx1080;
			float objDy1080 = kStep5ObjDy1080;
			bool hasAdversarialBars = false;
			int activeTop1080 = 144;     // 9 * 16
			int activeBottom1080 = 936;  // 58 * 16
			float barDx1080 = -14.0f;
			float barDy1080 = 8.0f;
		};

		float Step5GpuEvalSceneLuma1080(
			const Step5GpuProceduralField& field,
			const Step5GpuSyntheticOptions& opt,
			int frameIndex,
			float x1080,
			float y1080) noexcept
		{
			const float t = static_cast<float>(frameIndex);
			if (opt.hasAdversarialBars &&
				(y1080 < static_cast<float>(opt.activeTop1080) || y1080 >= static_cast<float>(opt.activeBottom1080)))
			{
				return field.EvalBackground1080(
					x1080 - t * opt.barDx1080 + 503.0f,
					y1080 - t * opt.barDy1080 + 211.0f);
			}
			if (opt.hasMovingObject)
			{
				const float cx = opt.objCenterX0 + t * opt.objDx1080;
				const float cy = opt.objCenterY0 + t * opt.objDy1080;
				const float ox = x1080 - cx;
				const float oy = y1080 - cy;
				if (std::fabs(ox) <= opt.objHalfSize && std::fabs(oy) <= opt.objHalfSize)
				{
					// Smooth bright dome (high contrast vs background border, gentle interior slope):
					// matcher tracks crisp border accurately at (objDx, objDy), while rings see background
					// so scene camera rejects camera replacement on moving object (non-mark-1, non-mark-8).
					const float rn2 = (ox * ox + oy * oy) / (opt.objHalfSize * opt.objHalfSize);
					const float dome = 228.0f - 28.0f * (rn2 < 1.0f ? rn2 : 1.0f);
					return dome;
				}
			}
			return field.EvalBackground1080(x1080 - t * opt.panDx1080, y1080 - t * opt.panDy1080);
		}

		// Generates tightly packed 960x540 8-bit half-luma for frameIndex matching continuous 1080p scene.
		std::shared_ptr<std::vector<uint8_t>> Step5GpuMakeHalfLuma960x540( // PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 960x540 8-bit half-picture engine input
			const Step5GpuProceduralField& field,
			const Step5GpuSyntheticOptions& opt,
			int frameIndex)
		{
			constexpr int hw = VpSceneCamera::kHalfWidth;
			constexpr int hh = VpSceneCamera::kHalfHeight;
			auto buf = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(hw) * static_cast<size_t>(hh));
			uint8_t* dst = buf->data();
			for (int y = 0; y < hh; ++y)
			{
				const float y1080 = static_cast<float>(y) * 2.0f + 0.5f;
				uint8_t* row = dst + static_cast<size_t>(y) * static_cast<size_t>(hw);
				for (int x = 0; x < hw; ++x)
				{
					const float x1080 = static_cast<float>(x) * 2.0f + 0.5f;
					const float v = Step5GpuEvalSceneLuma1080(field, opt, frameIndex, x1080, y1080);
					const int iv = static_cast<int>(std::lround(v));
					row[x] = static_cast<uint8_t>(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
				}
			}
			return buf;
		}

		// Generates a shared hinted MotionAhead::Flow (240x135 S10.5 vectors + 960x540 lumaFrom/lumaTo, Flow::camera == nullptr).
		std::shared_ptr<MotionAhead::Flow> Step5GpuMakeFlow(
			const Step5GpuSyntheticOptions& opt,
			int fromFrameIndex,
			std::shared_ptr<const std::vector<uint8_t>> lumaFrom, // PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 960x540 half-picture
			std::shared_ptr<const std::vector<uint8_t>> lumaTo)   // PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 960x540 half-picture
		{
			auto flow = std::make_shared<MotionAhead::Flow>();
			flow->halfW = VpSceneCamera::kHalfWidth;
			flow->halfH = VpSceneCamera::kHalfHeight;
			flow->gridW = VpSceneCamera::kNvofCols;
			flow->gridH = VpSceneCamera::kNvofRows;
			flow->lumaFrom = std::move(lumaFrom);
			flow->lumaTo = std::move(lumaTo);
			flow->camera.reset();

			const size_t cells = static_cast<size_t>(VpSceneCamera::kNvofCellCount);
			flow->forward.resize(cells * 2u);
			flow->backward.resize(cells * 2u);

			auto toS105 = [](float px1080) -> int16_t {
				return static_cast<int16_t>(std::lround(px1080 / VpSceneCamera::kNvofS105ToRefPx));
			};

			const float tFrom = static_cast<float>(fromFrameIndex);
			const float tTo = static_cast<float>(fromFrameIndex + 1);
			for (int cy = 0; cy < flow->gridH; ++cy)
			{
				const float y1080 = (static_cast<float>(cy) + 0.5f) * 8.0f;
				for (int cx = 0; cx < flow->gridW; ++cx)
				{
					const float x1080 = (static_cast<float>(cx) + 0.5f) * 8.0f;
					float fdx = opt.panDx1080;
					float fdy = opt.panDy1080;
					float bdx = -opt.panDx1080;
					float bdy = -opt.panDy1080;
					if (opt.hasAdversarialBars &&
						(y1080 < static_cast<float>(opt.activeTop1080) || y1080 >= static_cast<float>(opt.activeBottom1080)))
					{
						fdx = opt.barDx1080;
						fdy = opt.barDy1080;
						bdx = -opt.barDx1080;
						bdy = -opt.barDy1080;
					}
					else if (opt.hasMovingObject)
					{
						const float fcx = opt.objCenterX0 + tFrom * opt.objDx1080;
						const float fcy = opt.objCenterY0 + tFrom * opt.objDy1080;
						if (std::fabs(x1080 - fcx) <= opt.objHalfSize && std::fabs(y1080 - fcy) <= opt.objHalfSize)
						{
							fdx = opt.objDx1080;
							fdy = opt.objDy1080;
						}
						const float tcx = opt.objCenterX0 + tTo * opt.objDx1080;
						const float tcy = opt.objCenterY0 + tTo * opt.objDy1080;
						if (std::fabs(x1080 - tcx) <= opt.objHalfSize && std::fabs(y1080 - tcy) <= opt.objHalfSize)
						{
							bdx = -opt.objDx1080;
							bdy = -opt.objDy1080;
						}
					}
					const size_t idx = (static_cast<size_t>(cy) * static_cast<size_t>(flow->gridW) + static_cast<size_t>(cx)) * 2u;
					flow->forward[idx + 0u] = toS105(fdx);
					flow->forward[idx + 1u] = toS105(fdy);
					flow->backward[idx + 0u] = toS105(bdx);
					flow->backward[idx + 1u] = toS105(bdy);
				}
			}
			MotionAhead::FlowGlobals(*flow, true);
			return flow;
		}

		struct Step5GpuFrameTextures
		{
			pl_gpu gpu = nullptr;
			pl_tex luma = nullptr;
			pl_tex chroma = nullptr;
			Dejudder::Planes planes{};

			bool Create(pl_gpu g, int w, int h, uint64_t seq,
				const Step5GpuProceduralField& field, const Step5GpuSyntheticOptions& opt, int frameIndex)
			{
				gpu = g;
				const auto sampleCaps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
				const pl_fmt r16 = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, sampleCaps);
				const pl_fmt rg16 = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16, sampleCaps);
				if (!r16 || !rg16)
					return false;

				const float scaleTo1080X = static_cast<float>(VpSceneCamera::kRefWidth) / static_cast<float>(w);
				const float scaleTo1080Y = static_cast<float>(VpSceneCamera::kRefHeight) / static_cast<float>(h);
				std::vector<uint16_t> yData(static_cast<size_t>(w) * static_cast<size_t>(h));
				for (int y = 0; y < h; ++y)
				{
					const float y1080 = (static_cast<float>(y) + 0.5f) * scaleTo1080Y;
					uint16_t* row = yData.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
					for (int x = 0; x < w; ++x)
					{
						const float x1080 = (static_cast<float>(x) + 0.5f) * scaleTo1080X;
						const float v = Step5GpuEvalSceneLuma1080(field, opt, frameIndex, x1080, y1080);
						const int iv = static_cast<int>(std::lround(v * 257.0f));
						row[x] = static_cast<uint16_t>(iv < 0 ? 0 : (iv > 65535 ? 65535 : iv));
					}
				}
				std::vector<uint16_t> uvData(static_cast<size_t>(w / 2) * static_cast<size_t>(h / 2) * 2u, uint16_t(32768u));

				pl_tex_params lp{};
				lp.w = w;
				lp.h = h;
				lp.format = r16;
				lp.sampleable = true;
				lp.initial_data = yData.data();
				luma = pl_tex_create(gpu, &lp);

				pl_tex_params cp{};
				cp.w = w / 2;
				cp.h = h / 2;
				cp.format = rg16;
				cp.sampleable = true;
				cp.initial_data = uvData.data();
				chroma = pl_tex_create(gpu, &cp);

				if (!luma || !chroma)
					return false;

				planes.luma = luma;
				planes.chroma = chroma;
				planes.chromaShiftX = 1;
				planes.chromaShiftY = 1;
				planes.fullRange = false;
				planes.sequence = seq;
				return true;
			}

			~Step5GpuFrameTextures()
			{
				if (gpu)
				{
					if (luma) pl_tex_destroy(gpu, &luma);
					if (chroma) pl_tex_destroy(gpu, &chroma);
				}
			}
			Step5GpuFrameTextures() = default;
			Step5GpuFrameTextures(const Step5GpuFrameTextures&) = delete;
			Step5GpuFrameTextures& operator=(const Step5GpuFrameTextures&) = delete;
		};

		// Exact IEEE 754 binary16 -> binary32 decoder (normals, subnormals, +/-0, +/-Inf, quieted NaN).
		float Step5GpuHalfToFloat(uint16_t h) noexcept
		{
			const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16u;
			const uint32_t exp = (static_cast<uint32_t>(h) >> 10u) & 0x1Fu;
			uint32_t mant = static_cast<uint32_t>(h) & 0x03FFu;
			uint32_t bits = 0u;
			if (exp == 0u)
			{
				if (mant == 0u)
				{
					bits = sign;
				}
				else
				{
					uint32_t e = 127u - 14u;
					while ((mant & 0x0400u) == 0u)
					{
						mant <<= 1u;
						--e;
					}
					mant &= 0x03FFu;
					bits = sign | (e << 23u) | (mant << 13u);
				}
			}
			else if (exp == 0x1Fu)
			{
				bits = (mant == 0u)
					? (sign | 0x7F800000u)
					: (sign | 0x7FC00000u | (mant << 13u));
			}
			else
			{
				bits = sign | ((exp + (127u - 15u)) << 23u) | (mant << 13u);
			}
			float out = 0.0f;
			std::memcpy(&out, &bits, sizeof(out));
			return out;
		}

		std::vector<float> Step5GpuDownloadRgba32f(pl_gpu gpu, pl_tex tex)
		{
			Assert::IsNotNull(tex, L"Step5GpuDownloadRgba32f received null texture");
			Assert::IsNotNull(tex->params.format, L"Step5GpuDownloadRgba32f texture missing format");
			const int w = tex->params.w;
			const int h = tex->params.h;
			const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
			std::vector<float> out(total, 0.0f);
			if (tex->params.host_readable &&
				tex->params.format->type == PL_FMT_FLOAT &&
				tex->params.format->num_components == 4 &&
				tex->params.format->component_depth[0] == 32)
			{
				pl_tex_transfer_params dl{};
				dl.tex = tex;
				dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"direct rgba32f pl_tex_download failed");
				return out;
			}
			if (tex->params.host_readable &&
				tex->params.format->type == PL_FMT_FLOAT &&
				tex->params.format->num_components == 4 &&
				tex->params.format->component_depth[0] == 16)
			{
				std::vector<uint16_t> raw16(total, 0u);
				pl_tex_transfer_params dl{};
				dl.tex = tex;
				dl.ptr = raw16.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"direct rgba16f pl_tex_download failed");
				for (size_t i = 0; i < total; ++i)
					out[i] = Step5GpuHalfToFloat(raw16[i]);
				return out;
			}
			Assert::IsTrue(tex->params.blit_src,
				L"Step5GpuDownloadRgba32f refuses pl_tex_blit on texture with blit_src == false");
			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_BLITTABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt32, L"rgba32f staging format unavailable");
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt32;
			tp.blit_dst = true;
			tp.host_readable = true;
			pl_tex staging = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(staging, L"failed creating rgba32f staging texture");

			pl_tex_blit_params bp{};
			bp.src = tex;
			bp.dst = staging;
			bp.src_rc = { 0, 0, 0, w, h, 1 };
			bp.dst_rc = { 0, 0, 0, w, h, 1 };
			bp.sample_mode = PL_TEX_SAMPLE_NEAREST;
			pl_tex_blit(gpu, &bp);

			pl_tex_transfer_params dl{};
			dl.tex = staging;
			dl.ptr = out.data();
			const bool ok = pl_tex_download(gpu, &dl);
			pl_tex_destroy(gpu, &staging);
			Assert::IsTrue(ok, L"blitted rgba32f pl_tex_download failed");
			return out;
		}

		std::vector<float> Step5GpuDownloadScalarFloat(pl_gpu gpu, pl_tex tex)
		{
			Assert::IsNotNull(tex, L"Step5GpuDownloadScalarFloat received null texture");
			Assert::IsNotNull(tex->params.format, L"Step5GpuDownloadScalarFloat texture missing format");
			const int w = tex->params.w;
			const int h = tex->params.h;
			const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
			std::vector<float> out(total, 0.0f);
			if (tex->params.host_readable &&
				tex->params.format->type == PL_FMT_FLOAT &&
				tex->params.format->num_components == 1 &&
				tex->params.format->component_depth[0] == 32)
			{
				pl_tex_transfer_params dl{};
				dl.tex = tex;
				dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"direct r32f pl_tex_download failed");
				return out;
			}
			if (tex->params.host_readable &&
				tex->params.format->type == PL_FMT_FLOAT &&
				tex->params.format->num_components == 1 &&
				tex->params.format->component_depth[0] == 16)
			{
				std::vector<uint16_t> raw16(total, 0u);
				pl_tex_transfer_params dl{};
				dl.tex = tex;
				dl.ptr = raw16.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"direct r16f pl_tex_download failed");
				for (size_t i = 0; i < total; ++i)
					out[i] = Step5GpuHalfToFloat(raw16[i]);
				return out;
			}
			Assert::IsTrue(tex->params.blit_src,
				L"Step5GpuDownloadScalarFloat refuses pl_tex_blit on texture with blit_src == false");
			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_BLITTABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt32, L"r32f staging format unavailable");
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt32;
			tp.blit_dst = true;
			tp.host_readable = true;
			pl_tex staging = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(staging, L"failed creating r32f staging texture");

			pl_tex_blit_params bp{};
			bp.src = tex;
			bp.dst = staging;
			bp.src_rc = { 0, 0, 0, w, h, 1 };
			bp.dst_rc = { 0, 0, 0, w, h, 1 };
			bp.sample_mode = PL_TEX_SAMPLE_NEAREST;
			pl_tex_blit(gpu, &bp);

			pl_tex_transfer_params dl{};
			dl.tex = staging;
			dl.ptr = out.data();
			const bool ok = pl_tex_download(gpu, &dl);
			pl_tex_destroy(gpu, &staging);
			Assert::IsTrue(ok, L"blitted r32f pl_tex_download failed");
			return out;
		}

		void Step5GpuUploadRgba32f(pl_gpu gpu, pl_tex dst, const std::vector<float>& data)
		{
			Assert::IsNotNull(dst, L"Step5GpuUploadRgba32f received null dst");
			const int w = dst->params.w;
			const int h = dst->params.h;
			Assert::AreEqual(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, data.size());
			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_BLITTABLE | PL_FMT_CAP_SAMPLEABLE));
			Assert::IsNotNull(fmt32, L"rgba32f upload format unavailable");
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt32;
			tp.blit_src = true;
			tp.initial_data = data.data();
			pl_tex src = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(src, L"failed creating rgba32f upload temp texture");

			pl_tex_blit_params bp{};
			bp.src = src;
			bp.dst = dst;
			bp.src_rc = { 0, 0, 0, w, h, 1 };
			bp.dst_rc = { 0, 0, 0, w, h, 1 };
			bp.sample_mode = PL_TEX_SAMPLE_NEAREST;
			pl_tex_blit(gpu, &bp);
			pl_tex_destroy(gpu, &src);
		}

		Dejudder::Settings Step5GpuMakeMatcherSettings(bool sceneCamera, bool lowResAll4K = false)
		{
			Dejudder::Settings s;
			s.hostReadable = true;
			s.opticalFlow = true;
			s.opticalFlowCandidate = true;
			s.opticalFlowSeed = true;
			s.opticalFlowGlobal = true;
			s.globalPrior = true;
			s.vectorSmooth = true;
			s.estCandidates = true;
			s.estQpel = true;
			s.sourceHz = 24.0;
			s.lowRes = lowResAll4K;
			s.lowResAll = lowResAll4K;
			s.sceneCamera = sceneCamera;
			return s;
		}

		VpSceneCamera::PairInput Step5GpuMakePairInput(
			pl_gpu gpu,
			uint64_t fromSeq,
			uint64_t toSeq,
			uint64_t era,
			const MotionAhead::Flow* flow,
			double filmRateHz = 24.0)
		{
			VpSceneCamera::PairInput in{};
			in.gpu = gpu;
			in.fromSeq = fromSeq;
			in.toSeq = toSeq;
			in.streamEra = era;
			in.outerWidth = 1920;
			in.outerHeight = 1080;
			in.outerLowResAll = false;
			in.searchWidth = 1920;
			in.searchHeight = 1080;
			in.filmRateHz = filmRateHz;
			in.opticalFlowEnabled = true;
			in.estSplit = false;
			in.u7Known = true;
			in.u7Cut = false;
			in.u7Fade = false;
			in.isRepeat = false;
			in.flow = flow;
			return in;
		}

		// Plain U7 scene-verdict callback for standalone MotionWarp tests (Entry #40 Must-Fix 2: fail-closed default).
		bool Step5GpuKnownNoCutNoFadeVerdict(uint64_t, bool& cutOut, bool& fadeOut, const char** whyOut)
		{
			cutOut = false;
			fadeOut = false;
			if (whyOut)
				*whyOut = nullptr;
			return true;
		}

		void Step5GpuBindKnownVerdict(Dejudder::MotionWarp& warp, uint64_t seq)
		{
			warp.SetSceneVerdictReader(&Step5GpuKnownNoCutNoFadeVerdict);
			warp.SetSkeletonMemo(nullptr, seq);
		}

		std::atomic<uint64_t> g_step5GpuUnknownVerdictSeq{ 0 };

		bool Step5GpuVerdictWithUnknownSeq(uint64_t seq, bool& cutOut, bool& fadeOut, const char** whyOut)
		{
			cutOut = false;
			fadeOut = false;
			if (g_step5GpuUnknownVerdictSeq.load(std::memory_order_acquire) == seq)
			{
				if (whyOut)
					*whyOut = "test: verdict unknown";
				return false;
			}
			if (whyOut)
				*whyOut = nullptr;
			return true;
		}

		struct Step5GpuScopedUnknownVerdictSeq
		{
			explicit Step5GpuScopedUnknownVerdictSeq(uint64_t seq)
			{
				g_step5GpuUnknownVerdictSeq.store(seq, std::memory_order_release);
			}
			~Step5GpuScopedUnknownVerdictSeq()
			{
				g_step5GpuUnknownVerdictSeq.store(0u, std::memory_order_release);
			}
			Step5GpuScopedUnknownVerdictSeq(const Step5GpuScopedUnknownVerdictSeq&) = delete;
			Step5GpuScopedUnknownVerdictSeq& operator=(const Step5GpuScopedUnknownVerdictSeq&) = delete;
		};

		struct Step5GpuScopedPrebuildCleanup
		{
			ID3D11Device* device = nullptr;
			explicit Step5GpuScopedPrebuildCleanup(ID3D11Device* d) : device(d) {}
			~Step5GpuScopedPrebuildCleanup()
			{
				if (device)
				{
					VpSceneCamera::SetSceneCameraPrebuildInFlight(device, false);
					VpSceneCamera::ReleasePrebuiltSceneCameraDeviceResources(device);
				}
				if (!VpSceneCamera::AreSceneCameraShadersReady())
				{
					std::string ignoreErr;
					(void)VpSceneCamera::PrecompileAllSceneCameraShaders(&ignoreErr);
				}
			}
			Step5GpuScopedPrebuildCleanup(const Step5GpuScopedPrebuildCleanup&) = delete;
			Step5GpuScopedPrebuildCleanup& operator=(const Step5GpuScopedPrebuildCleanup&) = delete;
		};

		struct Step5GpuPlCacheGuard
		{
			pl_cache cache = nullptr;
			~Step5GpuPlCacheGuard()
			{
				if (cache)
					pl_cache_destroy(&cache);
			}
			Step5GpuPlCacheGuard() = default;
			Step5GpuPlCacheGuard(const Step5GpuPlCacheGuard&) = delete;
			Step5GpuPlCacheGuard& operator=(const Step5GpuPlCacheGuard&) = delete;
		};

		// Minimal IVectorEngine adapter forwarding SceneCameraOf to a live MotionWarp for end-to-end SkeletonMemo proof.
		struct Step5GpuWarpVectorEngineAdapter : VpMotion::IVectorEngine
		{
			const Dejudder::MotionWarp* warp = nullptr;
			uint64_t era = 1;
			uint64_t LatestVerifiedFieldSeq() const override { return 0; }
			uint64_t FieldEra() const override { return era; }
			bool FieldOf(uint64_t, VpMotion::VerifiedField&) const override { return false; }
			float FieldScale() const override { return 1.0f; }
			bool GlobalFromEngine() const override { return false; }
			bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
			bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
			bool FlowIsCpuResident() const override { return false; }
			bool FlowOf(uint64_t, VpMotion::FlowView&) const override { return false; }
			void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
			bool SceneCameraOf(uint64_t pairTo, VpSceneCamera::SceneCameraRecord& out) const override
			{
				return warp != nullptr && warp->SceneCameraRecordOf(pairTo, era, out);
			}
		};

		namespace fs = std::filesystem;

		constexpr uint32_t kStep5NvidiaVendorId = 0x10DEu;
		constexpr int kStep5RefClipPairs = 32;
		constexpr int kStep5RefClipHalfFrames = kStep5RefClipPairs + 1;
		constexpr size_t kStep5HalfFrameBytes =
			static_cast<size_t>(VpSceneCamera::kHalfWidth) * static_cast<size_t>(VpSceneCamera::kHalfHeight);
		constexpr size_t kStep5VecPairFloats =
			static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 4u;
		constexpr size_t kStep5FieldPairFloats =
			static_cast<size_t>(VpSceneCamera::kBlockCount) * 4u;
		constexpr size_t kStep5CamPairFloats =
			static_cast<size_t>(VpSceneCamera::kCameraStateFloats);

		constexpr size_t kStep5ExpectedHalfBytes = static_cast<size_t>(kStep5RefClipHalfFrames) * kStep5HalfFrameBytes;
		constexpr size_t kStep5ExpectedVecBytes = static_cast<size_t>(kStep5RefClipPairs) * kStep5VecPairFloats * sizeof(float);
		constexpr size_t kStep5ExpectedFieldBytes = static_cast<size_t>(kStep5RefClipPairs) * kStep5FieldPairFloats * sizeof(float);
		constexpr size_t kStep5ExpectedCamBytes = static_cast<size_t>(kStep5RefClipPairs) * kStep5CamPairFloats * sizeof(float);

		const char* const kStep5DefaultCameraRefRoot = "D:\\codex\\reviews-scratch\\camera-test-11\\reference";

		std::string Step5GpuResolveReferenceRoot()
		{
			char* val = nullptr;
			size_t len = 0;
			std::string root;
			if (_dupenv_s(&val, &len, "VP_CAMERA_REF_ROOT") == 0 && val && val[0] != '\0')
				root = val;
			std::free(val);
			if (root.empty())
				root = kStep5DefaultCameraRefRoot;
			return root;
		}

		void Step5GpuReadExactRawFile(const fs::path& path, void* dst, size_t expectedBytes)
		{
			std::ifstream in(path, std::ios::binary | std::ios::ate);
			if (!in.is_open())
			{
				const std::string msg = "Missing camera reference file: " + path.string();
				Logger::WriteMessage((msg + "\n").c_str());
				Assert::Fail(Step5GpuToWide(msg).c_str());
			}
			const std::streamoff actualBytes = in.tellg();
			if (actualBytes < 0 || static_cast<size_t>(actualBytes) != expectedBytes)
			{
				char msg[320] = {};
				std::snprintf(msg, sizeof(msg),
					"Reference file size mismatch for %s: actual=%lld bytes, expected=%zu bytes",
					path.string().c_str(),
					static_cast<long long>(actualBytes),
					expectedBytes);
				Logger::WriteMessage((std::string(msg) + "\n").c_str());
				Assert::Fail(Step5GpuToWide(msg).c_str());
			}
			in.seekg(0, std::ios::beg);
			in.read(static_cast<char*>(dst), static_cast<std::streamsize>(expectedBytes));
			if (!in.good())
			{
				const std::string msg = "Failed reading reference file: " + path.string();
				Logger::WriteMessage((msg + "\n").c_str());
				Assert::Fail(Step5GpuToWide(msg).c_str());
			}
		}

		struct Step5GpuReferenceClipData
		{
			std::string name;
			std::vector<uint8_t> half;  // PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 33 * 960 * 540 8-bit half-picture reference input
			std::vector<float> vec;     // 32 * 240 * 135 * 4 floats
			std::vector<float> match;   // 32 * 8040 * 4 floats
			std::vector<float> outv;    // 32 * 8040 * 4 floats
			std::vector<float> cam;     // 32 * 128 floats

			const uint8_t* HalfFrame(int frameIndex) const noexcept // PRECISION-OK NVOF-8BIT: 960x540 half-luma reference pointer
			{
				return half.data() + static_cast<size_t>(frameIndex) * kStep5HalfFrameBytes;
			}
			const float* VecPair(int pairIndex) const noexcept
			{
				return vec.data() + static_cast<size_t>(pairIndex) * kStep5VecPairFloats;
			}
			const float* MatchPair(int pairIndex) const noexcept
			{
				return match.data() + static_cast<size_t>(pairIndex) * kStep5FieldPairFloats;
			}
			const float* ExpectedOutvPair(int pairIndex) const noexcept
			{
				return outv.data() + static_cast<size_t>(pairIndex) * kStep5FieldPairFloats;
			}
			const float* ExpectedCamPair(int pairIndex) const noexcept
			{
				return cam.data() + static_cast<size_t>(pairIndex) * kStep5CamPairFloats;
			}
		};

		Step5GpuReferenceClipData Step5GpuLoadReferenceClip(const char* clipName)
		{
			const fs::path clipDir = fs::path(Step5GpuResolveReferenceRoot()) / clipName;
			Step5GpuReferenceClipData data;
			data.name = clipName;
			data.half.resize(kStep5ExpectedHalfBytes);
			data.vec.resize(static_cast<size_t>(kStep5RefClipPairs) * kStep5VecPairFloats);
			data.match.resize(static_cast<size_t>(kStep5RefClipPairs) * kStep5FieldPairFloats);
			data.outv.resize(static_cast<size_t>(kStep5RefClipPairs) * kStep5FieldPairFloats);
			data.cam.resize(static_cast<size_t>(kStep5RefClipPairs) * kStep5CamPairFloats);

			Step5GpuReadExactRawFile(clipDir / "half.raw", data.half.data(), kStep5ExpectedHalfBytes);
			Step5GpuReadExactRawFile(clipDir / "vec.raw", data.vec.data(), kStep5ExpectedVecBytes);
			Step5GpuReadExactRawFile(clipDir / "match.raw", data.match.data(), kStep5ExpectedFieldBytes);
			Step5GpuReadExactRawFile(clipDir / "outv.raw", data.outv.data(), kStep5ExpectedFieldBytes);
			Step5GpuReadExactRawFile(clipDir / "cam.raw", data.cam.data(), kStep5ExpectedCamBytes);
			return data;
		}

		struct Step5GpuNvidiaDevice
		{
			pl_log log = nullptr;
			pl_d3d11 d3d = nullptr;

			bool CreateOrSkip(const char* testName)
			{
				ComPtr<IDXGIFactory1> factory;
				const HRESULT fhr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
				Assert::IsTrue(SUCCEEDED(fhr), L"CreateDXGIFactory1 failed");

				DXGI_ADAPTER_DESC1 nvidiaDesc{};
				bool foundNvidia = false;
				for (UINT idx = 0;; ++idx)
				{
					ComPtr<IDXGIAdapter1> adapter;
					const HRESULT hr = factory->EnumAdapters1(idx, &adapter);
					if (hr == DXGI_ERROR_NOT_FOUND)
						break;
					Assert::IsTrue(SUCCEEDED(hr), L"EnumAdapters1 failed");
					DXGI_ADAPTER_DESC1 desc{};
					if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == kStep5NvidiaVendorId)
					{
						nvidiaDesc = desc;
						foundNvidia = true;
						break;
					}
				}
				if (!foundNvidia)
				{
					return HardwarePrerequisites::RequireOrSkip(
						HardwarePrerequisites::Kind::Gpu,
						testName,
						false,
						"no NVIDIA DXGI adapter (VendorId 0x10DE) found");
				}

				pl_log_params lp = pl_log_default_params;
				lp.log_level = PL_LOG_WARN;
				log = pl_log_create(PL_API_VER, &lp);
				Assert::IsNotNull(log, L"pl_log_create failed");

				pl_d3d11_params dp{};
				dp.adapter_luid = nvidiaDesc.AdapterLuid;
				dp.force_software = false;
				dp.allow_software = false;
				dp.min_feature_level = D3D_FEATURE_LEVEL_11_1;
				d3d = pl_d3d11_create(log, &dp);
				if (!d3d || !d3d->gpu || !d3d->device || d3d->device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_1)
				{
					return HardwarePrerequisites::RequireOrSkip(
						HardwarePrerequisites::Kind::Gpu,
						testName,
						false,
						"NVIDIA D3D11_1 pl_d3d11_create unavailable");
				}
				return true;
			}

			~Step5GpuNvidiaDevice()
			{
				if (d3d) pl_d3d11_destroy(&d3d);
				if (log) pl_log_destroy(&log);
			}

			pl_gpu Gpu() const noexcept { return d3d ? d3d->gpu : nullptr; }
			ID3D11Device* D3dDevice() const noexcept { return d3d ? d3d->device : nullptr; }

			Step5GpuNvidiaDevice() = default;
			Step5GpuNvidiaDevice(const Step5GpuNvidiaDevice&) = delete;
			Step5GpuNvidiaDevice& operator=(const Step5GpuNvidiaDevice&) = delete;
		};

		// Builds shared MotionAhead::Flow for reference pair t, proving every vec.raw float is an exact S10.5 multiple (0.0 ULP).
		std::shared_ptr<MotionAhead::Flow> Step5GpuMakeFlowFromReferencePair(
			const Step5GpuReferenceClipData& clip,
			int pairIndex,
			const std::vector<std::shared_ptr<std::vector<uint8_t>>>& sharedHalfFrames) // PRECISION-OK NVOF-8BIT: 960x540 half-luma
		{
			auto flow = std::make_shared<MotionAhead::Flow>();
			flow->halfW = VpSceneCamera::kHalfWidth;
			flow->halfH = VpSceneCamera::kHalfHeight;
			flow->gridW = VpSceneCamera::kNvofCols;
			flow->gridH = VpSceneCamera::kNvofRows;
			flow->lumaFrom = sharedHalfFrames[static_cast<size_t>(pairIndex)];
			flow->lumaTo = sharedHalfFrames[static_cast<size_t>(pairIndex + 1)];
			flow->camera.reset();

			const size_t cells = static_cast<size_t>(VpSceneCamera::kNvofCellCount);
			flow->forward.resize(cells * 2u);
			flow->backward.resize(cells * 2u);
			const float* vecPair = clip.VecPair(pairIndex);
			for (size_t c = 0; c < cells; ++c)
			{
				const float fx = vecPair[c * 4u + 0u];
				const float fy = vecPair[c * 4u + 1u];
				const float bx = vecPair[c * 4u + 2u];
				const float by = vecPair[c * 4u + 3u];
				auto exactToS105 = [](float v) -> int16_t {
					Assert::IsTrue(std::isfinite(v), L"reference vec.raw value must be finite");
					const long q = std::lround(v / VpSceneCamera::kNvofS105ToRefPx);
					Assert::IsTrue(q >= -32768L && q <= 32767L, L"reference vec.raw fits int16_t S10.5");
					const int16_t s105 = static_cast<int16_t>(q);
					const float roundTrip = static_cast<float>(s105) * VpSceneCamera::kNvofS105ToRefPx;
					Assert::AreEqual(Step5GpuFloatBits(v), Step5GpuFloatBits(roundTrip),
						L"reference vec.raw float must be an exact S10.5 multiple (1/16 ref px)");
					return s105;
				};
				flow->forward[c * 2u + 0u] = exactToS105(fx);
				flow->forward[c * 2u + 1u] = exactToS105(fy);
				flow->backward[c * 2u + 0u] = exactToS105(bx);
				flow->backward[c * 2u + 1u] = exactToS105(by);
			}
			MotionAhead::FlowGlobals(*flow, true);
			return flow;
		}

		struct Step5GpuDummyConvertedPayload {};

		struct Step5GpuExternalDemandAdapter : Vpv::Skeleton::IExternalDemand
		{
			VpSkeleton::SkeletonMemo* memo = nullptr;
			explicit Step5GpuExternalDemandAdapter(VpSkeleton::SkeletonMemo* m) : memo(m) {}
			~Step5GpuExternalDemandAdapter() = default;
			void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
				const std::vector<VpSkeleton::ProductId>&) override {}
			void ClearExternalDemand(const void*, const void*) override {}
			VpSkeleton::SkeletonMemo::Registration RegisterOwnerFill(
				VpSkeleton::ProductId id,
				VpSkeleton::AcquireForm form,
				const std::string& unit,
				VpSkeleton::OwnerFill fill) override
			{
				return memo
					? memo->RegisterOwnerFill(id, form, unit, std::move(fill))
					: VpSkeleton::SkeletonMemo::Registration::NotInCatalog;
			}
		};

		std::atomic<uint64_t> g_step5GpuConfirmedCutSeq{ 0 };

		bool Step5GpuIsConfirmedCutHook(uint64_t seq)
		{
			const uint64_t target = g_step5GpuConfirmedCutSeq.load(std::memory_order_acquire);
			return target != 0u && seq == target;
		}

		struct Step5GpuScopedConfirmedCutReader
		{
			MotionValidity::State::ConfirmedCutFn previous = nullptr;
			explicit Step5GpuScopedConfirmedCutReader(uint64_t cutSeq)
			{
				g_step5GpuConfirmedCutSeq.store(cutSeq, std::memory_order_release);
				previous = MotionValidity::State::ConfirmedCutReader().exchange(
					&Step5GpuIsConfirmedCutHook, std::memory_order_acq_rel);
			}
			~Step5GpuScopedConfirmedCutReader()
			{
				MotionValidity::State::ConfirmedCutReader().store(previous, std::memory_order_release);
				g_step5GpuConfirmedCutSeq.store(0u, std::memory_order_release);
			}
			Step5GpuScopedConfirmedCutReader(const Step5GpuScopedConfirmedCutReader&) = delete;
			Step5GpuScopedConfirmedCutReader& operator=(const Step5GpuScopedConfirmedCutReader&) = delete;
		};

		// Generates 960x540 8-bit half-luma at arbitrary cumulative background shift (cumShiftX1080, cumShiftY1080).
		std::shared_ptr<std::vector<uint8_t>> Step5GpuMakeHalfLumaAtShift( // PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 960x540 half-luma
			const Step5GpuProceduralField& field,
			float cumShiftX1080,
			float cumShiftY1080)
		{
			constexpr int hw = VpSceneCamera::kHalfWidth;
			constexpr int hh = VpSceneCamera::kHalfHeight;
			auto buf = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(hw) * static_cast<size_t>(hh));
			uint8_t* dst = buf->data();
			for (int y = 0; y < hh; ++y)
			{
				const float y1080 = static_cast<float>(y) * 2.0f + 0.5f;
				uint8_t* row = dst + static_cast<size_t>(y) * static_cast<size_t>(hw);
				for (int x = 0; x < hw; ++x)
				{
					const float x1080 = static_cast<float>(x) * 2.0f + 0.5f;
					const float v = field.EvalBackground1080(x1080 - cumShiftX1080, y1080 - cumShiftY1080);
					const int iv = static_cast<int>(std::lround(v));
					row[x] = static_cast<uint8_t>(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
				}
			}
			return buf;
		}

		// Generates shared MotionAhead::Flow for arbitrary per-pair displacement (pairDx1080, pairDy1080).
		std::shared_ptr<MotionAhead::Flow> Step5GpuMakeUniformShiftFlow(
			float pairDx1080,
			float pairDy1080,
			std::shared_ptr<const std::vector<uint8_t>> lumaFrom, // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			std::shared_ptr<const std::vector<uint8_t>> lumaTo)   // PRECISION-OK NVOF-8BIT: 960x540 half-luma
		{
			auto flow = std::make_shared<MotionAhead::Flow>();
			flow->halfW = VpSceneCamera::kHalfWidth;
			flow->halfH = VpSceneCamera::kHalfHeight;
			flow->gridW = VpSceneCamera::kNvofCols;
			flow->gridH = VpSceneCamera::kNvofRows;
			flow->lumaFrom = std::move(lumaFrom);
			flow->lumaTo = std::move(lumaTo);
			flow->camera.reset();

			const size_t cells = static_cast<size_t>(VpSceneCamera::kNvofCellCount);
			flow->forward.resize(cells * 2u);
			flow->backward.resize(cells * 2u);
			const int16_t fx = static_cast<int16_t>(std::lround(pairDx1080 / VpSceneCamera::kNvofS105ToRefPx));
			const int16_t fy = static_cast<int16_t>(std::lround(pairDy1080 / VpSceneCamera::kNvofS105ToRefPx));
			const int16_t bx = static_cast<int16_t>(-fx);
			const int16_t by = static_cast<int16_t>(-fy);
			for (size_t c = 0; c < cells; ++c)
			{
				flow->forward[c * 2u + 0u] = fx;
				flow->forward[c * 2u + 1u] = fy;
				flow->backward[c * 2u + 0u] = bx;
				flow->backward[c * 2u + 1u] = by;
			}
			MotionAhead::FlowGlobals(*flow, true);
			return flow;
		}

		// Creates 16-bit YUV 4:2:0 Step5GpuFrameTextures at arbitrary cumulative background shift (cumShiftX1080, cumShiftY1080).
		bool Step5GpuCreateShiftedFrameTextures(
			Step5GpuFrameTextures& outTex,
			pl_gpu g,
			int w,
			int h,
			uint64_t seq,
			const Step5GpuProceduralField& field,
			float cumShiftX1080,
			float cumShiftY1080)
		{
			outTex.gpu = g;
			const auto sampleCaps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
			const pl_fmt r16 = pl_find_fmt(g, PL_FMT_UNORM, 1, 16, 16, sampleCaps);
			const pl_fmt rg16 = pl_find_fmt(g, PL_FMT_UNORM, 2, 16, 16, sampleCaps);
			if (!r16 || !rg16)
				return false;

			const float scaleTo1080X = static_cast<float>(VpSceneCamera::kRefWidth) / static_cast<float>(w);
			const float scaleTo1080Y = static_cast<float>(VpSceneCamera::kRefHeight) / static_cast<float>(h);
			std::vector<uint16_t> yData(static_cast<size_t>(w) * static_cast<size_t>(h));
			for (int y = 0; y < h; ++y)
			{
				const float y1080 = (static_cast<float>(y) + 0.5f) * scaleTo1080Y;
				uint16_t* row = yData.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
				for (int x = 0; x < w; ++x)
				{
					const float x1080 = (static_cast<float>(x) + 0.5f) * scaleTo1080X;
					const float v = field.EvalBackground1080(x1080 - cumShiftX1080, y1080 - cumShiftY1080);
					const int iv = static_cast<int>(std::lround(v * 257.0f));
					row[x] = static_cast<uint16_t>(iv < 0 ? 0 : (iv > 65535 ? 65535 : iv));
				}
			}
			std::vector<uint16_t> uvData(static_cast<size_t>(w / 2) * static_cast<size_t>(h / 2) * 2u, uint16_t(32768u));

			pl_tex_params lp{};
			lp.w = w;
			lp.h = h;
			lp.format = r16;
			lp.sampleable = true;
			lp.initial_data = yData.data();
			outTex.luma = pl_tex_create(g, &lp);

			pl_tex_params cp{};
			cp.w = w / 2;
			cp.h = h / 2;
			cp.format = rg16;
			cp.sampleable = true;
			cp.initial_data = uvData.data();
			outTex.chroma = pl_tex_create(g, &cp);

			if (!outTex.luma || !outTex.chroma)
				return false;

			outTex.planes.luma = outTex.luma;
			outTex.planes.chroma = outTex.chroma;
			outTex.planes.chromaShiftX = 1;
			outTex.planes.chromaShiftY = 1;
			outTex.planes.fullRange = false;
			outTex.planes.sequence = seq;
			return true;
		}
	}

	TEST_CLASS(SceneCameraStep5GpuTests)
	{
	public:
		// Spec Section 9 Test 5 (declared first so pre-warmup "none: warming up" runs before process-wide blob cache fills):
		// Background warmup off render thread (including disk-cache-hit fast path) + zero-wait 4-slot async readback ring
		// + visible NoteExternalFailure / session-off latch.
		BEGIN_TEST_METHOD_ATTRIBUTE(Acceptance5_BackgroundWarmupAndZeroWaitAsyncReadbackRing)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Acceptance5_BackgroundWarmupAndZeroWaitAsyncReadbackRing)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());

			const Step5GpuProceduralField field;
			const Step5GpuSyntheticOptions opt{};
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs; // PRECISION-OK NVOF-8BIT: 960x540 half-luma engine input
			for (int i = 0; i < 9; ++i)
				halfs.push_back(Step5GpuMakeHalfLuma960x540(field, opt, i));
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < 8; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			// Phase A ([P1-4]): Deterministic cold warm-up test via ResetSceneCameraShaderCacheForTest().
			// Unconditionally resets the process-wide shader blob cache so cold pre-warmup behavior
			// ("none: warming up" + 0 MB VRAM) is verified on every run regardless of test execution order.
			VpSceneCamera::ResetSceneCameraShaderCacheForTest();
			struct Step5GpuRestoreShaderWarmupGuard
			{
				~Step5GpuRestoreShaderWarmupGuard()
				{
					if (!VpSceneCamera::AreSceneCameraShadersReady())
					{
						std::string ignoreErr;
						(void)VpSceneCamera::PrecompileAllSceneCameraShaders(&ignoreErr);
					}
				}
			} restoreWarmupGuard;
			Assert::IsFalse(VpSceneCamera::AreSceneCameraShadersReady(),
				L"ResetSceneCameraShaderCacheForTest must reset shader cache to cold state");
			{
				VpSceneCamera::SceneCameraEngine preEngine(dev.Gpu());
				const VpSceneCamera::PairInput preIn = Step5GpuMakePairInput(dev.Gpu(), 1, 2, 1, flows[0].get());
				Assert::IsTrue(preEngine.PrepareForPair(preIn) == VpSceneCamera::PrepareResult::Silent,
					L"pre-warmup PrepareForPair must stay Silent (never compile HLSL on drawing thread)");
				Assert::AreEqual(std::string("none: warming up"), preEngine.StatusText(),
					L"pre-warmup status must be exact 'none: warming up'");
				Assert::AreEqual(uint64_t(0), preEngine.AllocatedVramBytes(), L"pre-warmup must allocate 0 MB");
				Assert::AreEqual(uint64_t(0), Step5GpuCameraModelVramBytes(),
					L"pre-warmup must declare 0 bytes to kUserCameraModel");
			}

			// Phase B: MotionWarmupJob::Controller::Prepare with a satisfied disk-cache marker STILL triggers
			// off-thread precompilation of all 37 scene_camera.hlsl shaders without running makePlan().
			{
				struct Step5GpuPlCacheGuard
				{
					pl_cache cache = nullptr;
					~Step5GpuPlCacheGuard()
					{
						if (cache)
							pl_cache_destroy(&cache);
					}
					Step5GpuPlCacheGuard() = default;
					Step5GpuPlCacheGuard(const Step5GpuPlCacheGuard&) = delete;
					Step5GpuPlCacheGuard& operator=(const Step5GpuPlCacheGuard&) = delete;
				} cacheGuard;

				pl_cache_params cp = pl_cache_default_params;
				cp.max_object_size = VpWarmCacheMarker::kPlCacheObjectCapBytes;
				cp.max_total_size = VpWarmCacheMarker::kPlCacheTotalCapBytes;
				cacheGuard.cache = pl_cache_create(&cp);
				pl_cache cache = cacheGuard.cache;
				Assert::IsNotNull(cache, L"pl_cache_create failed");

				VpMotionWarmup::Contract contract;
				contract.planeFormats = { "r16" };
				contract.matchWidth = 1920;
				contract.matchHeight = 1080;
				contract.sceneCamera = true;
				const std::string pkey = VpMotionWarmup::PersistentKey(contract, dev.D3dDevice(), false);
				Assert::IsFalse(pkey.empty(), L"PersistentKey must be non-empty");

				// Seed one dummy shader object + persistent warm marker so libplacebo disk-cache fast-path hits.
				uint64_t dummyData = 0xCAFEBABE12345678ULL;
				pl_cache_obj dummyObj{};
				dummyObj.key = 0x1122334455667788ULL;
				dummyObj.data = &dummyData;
				dummyObj.size = sizeof(dummyData);
				Assert::IsTrue(pl_cache_try_set(cache, &dummyObj), L"seed dummy cache object");
				Assert::AreNotEqual(uint64_t(0), VpWarmCacheMarker::WriteMarker(cache, "motion", pkey),
					L"WriteMarker must succeed");
				Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(cache, "motion", pkey),
					L"persistent cache marker must report satisfied before Prepare()");

				pl_frame dummySource{};
				pl_frame dummyTarget{};
				pl_render_params rp = pl_render_default_params;
				VpMotionWarmup::Context ctx{ dummySource, dummyTarget, rp, dev.D3dDevice(), cache, true, false };

				bool makePlanCalled = false;
				VpMotionWarmup::Controller controller;
				(void)controller.Prepare(true, contract, ctx, [&]() {
					makePlanCalled = true;
					return VpMotionWarmup::Plan{};
				});
				Assert::IsFalse(makePlanCalled,
					L"satisfied disk-cache marker must skip libplacebo matcher job while still warming scene camera shaders");

				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
				while (!VpSceneCamera::AreSceneCameraShadersReady() &&
					!VpSceneCamera::DidSceneCameraShaderCompileFail() &&
					std::chrono::steady_clock::now() < deadline)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
				}
				controller.Stop();

				Assert::IsFalse(VpSceneCamera::DidSceneCameraShaderCompileFail(),
					L"background scene camera shader warm-up must not fail");
				Assert::IsTrue(VpSceneCamera::AreSceneCameraShadersReady(),
					L"background warm-up must compile all 37 shaders off render thread even on disk-cache hit");
			}

			// Phase C ([P1-4]): Steady-state zero-drop 4-slot async readback ring across 8 pairs,
			// explicit ring-full overflow drop accounting, in-flight cut cancellation, and failure visibility.
			{
				VpSceneCamera::SceneCameraEngine engine(dev.Gpu());
				const std::vector<float> matcherField(
					static_cast<size_t>(VpSceneCamera::kMatcherFieldCols) * static_cast<size_t>(VpSceneCamera::kMatcherFieldRows) * 4u,
					0.0f);

				// C1. Steady-state 8 pairs: flush & allow GPU completion between pairs (simulating 24-36 Hz frame cadence
				// so non-blocking PollReadbacks(false) inside PrepareForPair recycles completed slots with 0 drops).
				for (int p = 0; p < 8; ++p)
				{
					const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1, flows[static_cast<size_t>(p)].get());
					Assert::IsTrue(engine.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu,
						L"post-warmup valid pair must prepare RunGpu");
					Step5GpuUploadRgba32f(dev.Gpu(), engine.FieldInTex(), matcherField);
					pl_gpu_flush(dev.Gpu());
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(engine.ExecutePreparedPair(in, out), L"ExecutePreparedPair must succeed");
					Assert::IsTrue(out.auxValid, L"auxValid must be true after execute");
					pl_gpu_finish(dev.Gpu());
				}
				Assert::AreEqual(uint64_t(0), engine.ReadbackDropCount(),
					L"steady-state 8 pairs with per-pair GPU completion must have ReadbackDropCount() == 0");
				Assert::AreEqual(uint64_t(0), engine.ReadbackErrorCount(), L"async readback ring must have 0 errors");
				Assert::AreEqual(uint64_t(0), engine.ExecuteFailureCount(), L"0 execute failures expected");
				Assert::IsTrue(engine.AllocatedVramBytes() > 0, L"active engine must report positive VRAM bytes");

				// Synchronous test drain: latest pair's record (and earlier active pair 3->4) must decode cleanly with accurate pan.
				engine.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord rec4{};
				Assert::IsTrue(engine.RecordOf(4, 1, rec4), L"positive control: pair 3->4 record available when no cut occurs");
				VpSceneCamera::SceneCameraRecord rec{};
				Assert::IsTrue(engine.RecordOf(9, 1, rec), L"latest pair 8->9 record must be available after FlushReadbacksForTest");
				float dx = 0.0f, dy = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionForward(rec, 0.0f, 0.0f, dx, dy, false));
				Assert::AreEqual(kStep5PanDx1080, dx, 0.35f, L"fitted dx matches synthetic pan");
				Assert::AreEqual(kStep5PanDy1080, dy, 0.35f, L"fitted dy matches synthetic pan");

				// C2. Explicit ring-full overflow test: submit > kReadbackSlots (7 back-to-back pairs after initial setup)
				// WITHOUT flushing/draining D3D11 between pairs so all 4 event queries remain in-flight (S_FALSE under DONOTFLUSH).
				{
					VpSceneCamera::SceneCameraEngine ringEng(dev.Gpu());
					const VpSceneCamera::PairInput initIn = Step5GpuMakePairInput(dev.Gpu(), 1, 2, 1, flows[0].get());
					Assert::IsTrue(ringEng.PrepareForPair(initIn) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(dev.Gpu(), ringEng.FieldInTex(), matcherField);
					pl_gpu_flush(dev.Gpu());
					VpSceneCamera::PairOutput initOut{};
					Assert::IsTrue(ringEng.ExecutePreparedPair(initIn, initOut));
					ringEng.FlushReadbacksForTest();
					Assert::AreEqual(uint64_t(0), ringEng.ReadbackDropCount(), L"0 drops after drained initial pair");

					for (int p = 1; p < 8; ++p)
					{
						const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
							dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1,
							flows[static_cast<size_t>(p)].get());
						Assert::IsTrue(ringEng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
						VpSceneCamera::PairOutput out{};
						Assert::IsTrue(ringEng.ExecutePreparedPair(in, out));
					}
					Assert::IsTrue(ringEng.ReadbackDropCount() > 0,
						L"submitting > kReadbackSlots (7) back-to-back pairs without draining must increment ReadbackDropCount() > 0");
					Assert::AreEqual(uint64_t(0), ringEng.ReadbackErrorCount(),
						L"ring-full overflow must have ReadbackErrorCount() == 0 and never corrupt staging buffers");
					Assert::AreEqual(uint64_t(0), ringEng.ExecuteFailureCount(), L"ring-full overflow must have 0 execute failures");
					ringEng.FlushReadbacksForTest();
					Assert::AreEqual(uint64_t(0), ringEng.ReadbackErrorCount(),
						L"draining pending slots after ring-full overflow must produce 0 readback errors");
				}

				// C3. Explicit in-flight cut cancellation test: enqueue active pair 3->4 (toSeq=4, era=1), call
				// WithdrawFromCut(4, 1) BEFORE FlushReadbacksForTest(), then drain and prove stale pre-cut readback never resurrects!
				{
					VpSceneCamera::SceneCameraEngine cutEng(dev.Gpu());
					for (int p = 0; p < 3; ++p)
					{
						const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
							dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1,
							flows[static_cast<size_t>(p)].get());
						Assert::IsTrue(cutEng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
						if (p == 0)
						{
							Step5GpuUploadRgba32f(dev.Gpu(), cutEng.FieldInTex(), matcherField);
							pl_gpu_flush(dev.Gpu());
						}
						VpSceneCamera::PairOutput out{};
						Assert::IsTrue(cutEng.ExecutePreparedPair(in, out));
						if (p == 2)
							Assert::IsTrue(out.fieldModified, L"pair 3->4 must be active before in-flight WithdrawFromCut");
					}
					// Withdraw BEFORE async readback completes/drains!
					cutEng.WithdrawFromCut(4, 1);
					cutEng.FlushReadbacksForTest();
					VpSceneCamera::SceneCameraRecord cancelledRec{};
					Assert::IsFalse(cutEng.RecordOf(4, 1, cancelledRec),
						L"in-flight pre-cut async readback must be discarded by clearEpoch and NEVER resurrect after WithdrawFromCut");
					Assert::AreEqual(uint64_t(0), cutEng.ReadbackErrorCount(),
						L"in-flight cut cancellation must produce 0 readback errors");
				}

				// Visible failure accounting (Rule 4: no swallowed errors).
				engine.NoteExternalFailure("synthetic non-fatal copy error", false);
				Assert::AreEqual(uint64_t(1), engine.ExecuteFailureCount(), L"non-fatal failure increments ExecuteFailureCount");
				Assert::IsTrue(engine.LastExecuteError().find("synthetic non-fatal copy error") != std::string::npos);
				Assert::IsTrue(engine.StatusText().find("execution failed") != std::string::npos);
				Assert::IsFalse(engine.SessionDisabled(), L"non-fatal failure must NOT disable session");

				engine.NoteExternalFailure("synthetic fatal device loss", true);
				Assert::AreEqual(uint64_t(2), engine.ExecuteFailureCount(), L"fatal failure increments ExecuteFailureCount");
				Assert::IsTrue(engine.SessionDisabled(), L"fatal failure must latch SessionDisabled()");
				Assert::IsTrue(engine.SessionDisabledReason().find("synthetic fatal device loss") != std::string::npos);
				Assert::IsTrue(engine.StatusText().find("none: not available:") == 0);
				Assert::AreEqual(uint64_t(0), engine.AllocatedVramBytes(), L"session-disabled latch must release all VRAM");
				Assert::AreEqual(uint64_t(0), Step5GpuCameraModelVramBytes(),
					L"session-disabled latch must release kUserCameraModel declaration");
			}
		}

		// Spec Section 9 Test 1 + Order items (a)-(d):
		// ON vs OFF vs live-off VRAM = 0 MB; ON alters ONLY (x, y) of mark-1 blocks; row 68, .z/.w, Forward,
		// Backward, FrameTrust, Occlusion untouched; RunFit never reads matcher; CorrectionMode::None leaves
		// field 0.0 ULP untouched while serving valid kSceneCamera.
		BEGIN_TEST_METHOD_ATTRIBUTE(Acceptance1_OnVsOffVsOriginalAndJointCorrectionPrep)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Acceptance1_OnVsOffVsOriginalAndJointCorrectionPrep)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{}; // Fractional pan (+6.375, -2.25) so CameraRule measurably refines matcher vectors
			constexpr int kFrames = 5;
			std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames(kFrames);
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(kFrames); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < kFrames; ++i)
			{
				frames[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
				Assert::IsTrue(frames[static_cast<size_t>(i)]->Create(
					dev.Gpu(), 1920, 1080, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			}
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < kFrames - 1; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			// 1. OFF / Original baseline: 0 MB VRAM, null aux, empty status.
			Dejudder::MotionWarp warpOff(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(false));
			for (int p = 0; p < kFrames - 1; ++p)
			{
				warpOff.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warpOff.SetSceneCameraMeta(1, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(warpOff, static_cast<uint64_t>(p + 2));
				Assert::IsTrue(warpOff.Estimate(frames[static_cast<size_t>(p)]->planes,
					frames[static_cast<size_t>(p + 1)]->planes, 0, false));
			}
			Assert::AreEqual(uint64_t(0), Step5GpuCameraModelVramBytes(),
				L"OFF/Original must allocate 0 MB to kUserCameraModel");
			Assert::IsNull(warpOff.SceneCameraAux(), L"OFF must expose null SceneCameraAux");
			Assert::IsTrue(warpOff.SceneCameraStatusText().empty(), L"OFF must have empty SceneCameraStatusText");
			VpSceneCamera::SceneCameraRecord offRec{};
			Assert::IsFalse(warpOff.SceneCameraRecordOf(5, 1, offRec), L"OFF must produce no kSceneCamera record");

			const std::vector<float> offField = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.Field());
			const std::vector<float> offFwd = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.Forward());
			const std::vector<float> offBwd = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.Backward());
			const std::vector<float> offTrust = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.FrameTrust());
			const std::vector<float> offOcc = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.Occlusion(0));

			// 2. ON (CorrectionMode::CameraRule, TrustOption::A_KeepMatcher default).
			Dejudder::MotionWarp warpOn(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true));
			for (int p = 0; p < kFrames - 1; ++p)
			{
				warpOn.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warpOn.SetSceneCameraMeta(1, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(warpOn, static_cast<uint64_t>(p + 2));
				Assert::IsTrue(warpOn.Estimate(frames[static_cast<size_t>(p)]->planes,
					frames[static_cast<size_t>(p + 1)]->planes, 0, false));
			}
			warpOn.FlushSceneCameraReadbacksForTest();
			Assert::IsTrue(Step5GpuCameraModelVramBytes() > 0,
				L"ON must declare kUserCameraModel VRAM");
			Assert::IsNotNull(warpOn.SceneCameraAux(), L"ON must publish 120x68 SceneCameraAux");
			Assert::AreEqual(120, warpOn.SceneCameraAux()->params.w);
			Assert::AreEqual(68, warpOn.SceneCameraAux()->params.h);

			const std::vector<float> onField = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.Field());
			const std::vector<float> onAux = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.SceneCameraAux());
			const std::vector<float> onFwd = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.Forward());
			const std::vector<float> onBwd = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.Backward());
			const std::vector<float> onTrust = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.FrameTrust());
			const std::vector<float> onOcc = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.Occlusion(0));

			// Forward, Backward, FrameTrust, Occlusion must be 0.0 ULP bit-identical to OFF.
			Assert::AreEqual(0, std::memcmp(offFwd.data(), onFwd.data(), offFwd.size() * sizeof(float)),
				L"ON must leave raw Forward() search bit-identical to OFF");
			Assert::AreEqual(0, std::memcmp(offBwd.data(), onBwd.data(), offBwd.size() * sizeof(float)),
				L"ON must leave raw Backward() search bit-identical to OFF");
			Assert::AreEqual(0, std::memcmp(offTrust.data(), onTrust.data(), offTrust.size() * sizeof(float)),
				L"ON must leave FrameTrust() bit-identical to OFF");
			Assert::AreEqual(0, std::memcmp(offOcc.data(), onOcc.data(), offOcc.size() * sizeof(float)),
				L"ON must leave Occlusion(0) bit-identical to OFF");

			int mark1Count = 0;
			int mark1ChangedXyCount = 0;
			for (int y = 0; y < 68; ++y)
			{
				for (int x = 0; x < 120; ++x)
				{
					const size_t base = (static_cast<size_t>(y) * 120u + static_cast<size_t>(x)) * 4u;
					const float err = onAux[base + 0u];
					const uint32_t marks = static_cast<uint32_t>(std::lround(onAux[base + 1u]));
					Assert::AreEqual(0.0f, onAux[base + 2u], 0.0f, L"reserved thingId channel must be 0.0");
					Assert::AreEqual(0.0f, onAux[base + 3u], 0.0f, L"reserved repairedMask channel must be 0.0");

					// .z (trust under TrustOption A) and .w (match error) NEVER change on ANY block!
					Assert::AreEqual(Step5GpuFloatBits(offField[base + 2u]), Step5GpuFloatBits(onField[base + 2u]),
						L"TrustOption::A_KeepMatcher must keep field.z 0.0 ULP identical");
					Assert::AreEqual(Step5GpuFloatBits(offField[base + 3u]), Step5GpuFloatBits(onField[base + 3u]),
						L"Scene camera must keep field.w 0.0 ULP identical");

					if (y == 67)
					{
						// Row 68 strictly untouched + silent aux (9.0, 0).
						Assert::AreEqual(Step5GpuFloatBits(offField[base + 0u]), Step5GpuFloatBits(onField[base + 0u]),
							L"row 68 .x must be 0.0 ULP untouched");
						Assert::AreEqual(Step5GpuFloatBits(offField[base + 1u]), Step5GpuFloatBits(onField[base + 1u]),
							L"row 68 .y must be 0.0 ULP untouched");
						Assert::AreEqual(9.0f, err, 0.0f, L"row 68 aux error must be 9.0");
						Assert::AreEqual(0u, marks, L"row 68 aux marks must be 0");
						continue;
					}

					const bool known = (marks & VpSceneCamera::kMarkKnown) != 0u;
					if (!known)
					{
						// Unmarked or mark-2-alone blocks MUST NOT have .x or .y modified!
						Assert::AreEqual(Step5GpuFloatBits(offField[base + 0u]), Step5GpuFloatBits(onField[base + 0u]),
							L"non-mark-1 block (including mark-2-alone) must keep .x 0.0 ULP identical");
						Assert::AreEqual(Step5GpuFloatBits(offField[base + 1u]), Step5GpuFloatBits(onField[base + 1u]),
							L"non-mark-1 block (including mark-2-alone) must keep .y 0.0 ULP identical");
					}
					else
					{
						++mark1Count;
						if (Step5GpuFloatBits(offField[base + 0u]) != Step5GpuFloatBits(onField[base + 0u]) ||
							Step5GpuFloatBits(offField[base + 1u]) != Step5GpuFloatBits(onField[base + 1u]))
						{
							++mark1ChangedXyCount;
						}
					}
				}
			}
			Assert::IsTrue(mark1Count > 1000, L"positive control: synthetic pan must produce >1000 mark-1 blocks");
			Assert::IsTrue(mark1ChangedXyCount > 500,
				L"positive control: CameraRule on fractional pan must measurably modify .xy on >500 mark-1 blocks");

			// Live toggle OFF must immediately free kUserCameraModel VRAM to 0 MB.
			warpOn.SetSettings(Step5GpuMakeMatcherSettings(false));
			Assert::AreEqual(uint64_t(0), Step5GpuCameraModelVramBytes(),
				L"live toggle off must immediately release kUserCameraModel VRAM to 0 MB");
			Assert::IsNull(warpOn.SceneCameraAux(), L"live toggle off must clear SceneCameraAux");

			// 3. Joint-correction prep (Order item b): CorrectionMode::None leaves Field() 0.0 ULP untouched
			//    while still publishing a valid, accurate kSceneCamera record!
			Dejudder::MotionWarp warpNone(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true));
			warpNone.SetSceneCameraCorrectionModeForTest(VpSceneCamera::CorrectionMode::None);
			for (int p = 0; p < kFrames - 1; ++p)
			{
				warpNone.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warpNone.SetSceneCameraMeta(1, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(warpNone, static_cast<uint64_t>(p + 2));
				Assert::IsTrue(warpNone.Estimate(frames[static_cast<size_t>(p)]->planes,
					frames[static_cast<size_t>(p + 1)]->planes, 0, false));
			}
			warpNone.FlushSceneCameraReadbacksForTest();
			const std::vector<float> noneField = Step5GpuDownloadRgba32f(dev.Gpu(), warpNone.Field());
			Assert::AreEqual(0, std::memcmp(offField.data(), noneField.data(), offField.size() * sizeof(float)),
				L"CorrectionMode::None must leave matcher Field() 0.0 ULP bit-identical to OFF");
			VpSceneCamera::SceneCameraRecord noneRec{};
			Assert::IsTrue(warpNone.SceneCameraRecordOf(5, 1, noneRec),
				L"CorrectionMode::None must still serve valid kSceneCamera record");
			float ndx = 0.0f, ndy = 0.0f;
			Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionForward(noneRec, 0.0f, 0.0f, ndx, ndy, false));
			Assert::AreEqual(kStep5PanDx1080, ndx, 0.35f, L"CorrectionMode::None kSceneCamera dx accurate");
			Assert::AreEqual(kStep5PanDy1080, ndy, 0.35f, L"CorrectionMode::None kSceneCamera dy accurate");

			// 4. Joint-correction prep (Order item a): standalone RunFit NEVER reads matcher field (poisoned FieldInTex).
			{
				VpSceneCamera::SceneCameraEngine fitOnly(dev.Gpu());
				const std::vector<float> poison(120u * 68u * 4u, std::numeric_limits<float>::quiet_NaN());
				for (int p = 0; p < 3; ++p)
				{
					const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1, flows[static_cast<size_t>(p)].get());
					Assert::IsTrue(fitOnly.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(dev.Gpu(), fitOnly.FieldInTex(), poison);
					pl_gpu_flush(dev.Gpu());
					bool historyReady = false;
					Assert::IsTrue(fitOnly.RunFit(in, historyReady), L"RunFit must succeed even with NaN-poisoned matcher FieldInTex");
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(fitOnly.RunCorrection(in, historyReady,
						VpSceneCamera::CorrectionMode::None, VpSceneCamera::TrustOption::A_KeepMatcher, out));
					Assert::IsFalse(out.fieldModified);
				}
				fitOnly.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord fitRec{};
				Assert::IsTrue(fitOnly.RecordOf(4, 1, fitRec), L"RunFit must produce valid finite record despite poisoned FieldInTex");
				float fdx = 0.0f, fdy = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionForward(fitRec, 0.0f, 0.0f, fdx, fdy, false));
				Assert::AreEqual(kStep5PanDx1080, fdx, 0.35f);
				Assert::AreEqual(kStep5PanDy1080, fdy, 0.35f);
			}

			// 5. Internal TrustOption A-D promotion rule (Spec Section 6) & prepared unused SetOverlayMask (Spec Section 7).
			{
				auto runTrustOption = [&](VpSceneCamera::TrustOption optTrust) -> std::pair<int, int> {
					VpSceneCamera::SceneCameraEngine te(dev.Gpu());
					te.SetTrustOption(optTrust);
					Assert::IsTrue(te.GetTrustOption() == optTrust);
					// Feed untrusted blocks (field.z == 0.0f) so promotion to 1.0f is directly observable.
					std::vector<float> untrustedField(120u * 68u * 4u, 0.0f);
					for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
					{
						untrustedField[static_cast<size_t>(b) * 4u + 0u] = 6.25f;
						untrustedField[static_cast<size_t>(b) * 4u + 1u] = -2.25f;
						untrustedField[static_cast<size_t>(b) * 4u + 2u] = 0.0f; // matcher untrusted
					}
					for (int p = 0; p < 3; ++p)
					{
						const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
							dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1, flows[static_cast<size_t>(p)].get());
						Assert::IsTrue(te.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
						Step5GpuUploadRgba32f(dev.Gpu(), te.FieldInTex(), untrustedField);
						pl_gpu_flush(dev.Gpu());
						VpSceneCamera::PairOutput out{};
						Assert::IsTrue(te.ExecutePreparedPair(in, out));
					}
					const std::vector<float> outF = Step5GpuDownloadRgba32f(dev.Gpu(), te.FieldOutTex());
					const std::vector<float> outA = Step5GpuDownloadRgba32f(dev.Gpu(), te.AuxTex());
					int promoted = 0;
					int replaced = 0;
					for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
					{
						const size_t base = static_cast<size_t>(b) * 4u;
						const uint32_t m = static_cast<uint32_t>(std::lround(outA[base + 1u]));
						if ((m & VpSceneCamera::kMarkKnown) != 0u)
						{
							++replaced;
							if (outF[base + 2u] > 0.5f)
								++promoted;
						}
					}
					return { promoted, replaced };
				};
				const auto resA = runTrustOption(VpSceneCamera::TrustOption::A_KeepMatcher);
				const auto resB = runTrustOption(VpSceneCamera::TrustOption::B_ErrorAtMost02);
				const auto resC = runTrustOption(VpSceneCamera::TrustOption::C_ErrorAtMost03);
				const auto resD = runTrustOption(VpSceneCamera::TrustOption::D_AllReplaced);
				Assert::AreEqual(0, resA.first, L"TrustOption::A_KeepMatcher must promote 0 untrusted blocks");
				Assert::IsTrue(resD.second > 1000 && resD.first == resD.second,
					L"TrustOption::D_AllReplaced must promote every replaced block");
				Assert::IsTrue(resA.first <= resB.first && resB.first <= resC.first && resC.first <= resD.first,
					L"TrustOption promotion counts must be monotonic A <= B <= C <= D");
				Assert::IsTrue(resC.first > 0, L"TrustOption::C_ErrorAtMost03 must promote low-error replaced blocks");

				// Prepared unused overlay block mask (Spec Section 7): masked 10x10 patch stays untouched & excluded.
				VpSceneCamera::SceneCameraEngine masked(dev.Gpu());
				std::vector<uint32_t> mask(static_cast<size_t>(VpSceneCamera::kBlockCount), 0u);
				for (int y = 20; y < 30; ++y)
					for (int x = 50; x < 60; ++x)
						mask[static_cast<size_t>(y) * 120u + static_cast<size_t>(x)] = 1u;
				masked.SetOverlayMask(mask.data());
				std::vector<float> sentinelField(120u * 68u * 4u, 0.0f);
				for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
				{
					sentinelField[static_cast<size_t>(b) * 4u + 0u] = 6.25f;
					sentinelField[static_cast<size_t>(b) * 4u + 1u] = -2.25f;
					sentinelField[static_cast<size_t>(b) * 4u + 2u] = 1.0f;
				}
				for (int p = 0; p < 3; ++p)
				{
					const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1, flows[static_cast<size_t>(p)].get());
					Assert::IsTrue(masked.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(dev.Gpu(), masked.FieldInTex(), sentinelField);
					pl_gpu_flush(dev.Gpu());
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(masked.ExecutePreparedPair(in, out));
				}
				masked.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord mrec{};
				Assert::IsTrue(masked.RecordOf(4, 1, mrec));
				Assert::AreEqual(VpSceneCamera::kBlockCount - 100, mrec.activeBlocks,
					L"SetOverlayMask excluding 100 blocks must reduce activeBlocks by exact 100");
				const std::vector<float> mField = Step5GpuDownloadRgba32f(dev.Gpu(), masked.FieldOutTex());
				const std::vector<float> mAux = Step5GpuDownloadRgba32f(dev.Gpu(), masked.AuxTex());
				for (int y = 20; y < 30; ++y)
					for (int x = 50; x < 60; ++x)
					{
						const size_t base = (static_cast<size_t>(y) * 120u + static_cast<size_t>(x)) * 4u;
						Assert::AreEqual(Step5GpuFloatBits(6.25f), Step5GpuFloatBits(mField[base + 0u]),
							L"overlay-masked block .x must stay 0.0 ULP untouched");
						Assert::AreEqual(9.0f, mAux[base + 0u], 0.0f, L"overlay-masked block aux error == 9.0");
						Assert::AreEqual(0.0f, mAux[base + 1u], 0.0f, L"overlay-masked block aux marks == 0");
					}
				masked.SetOverlayMask(nullptr);
			}
		}

		// Spec Section 9 Test 2:
		// 1080p outer vs 4K inner (dejudder_low_res = all): 120x68 -> 240x135 enlargement doubles vectors
		// and active stated error (v.g > 0), while silent 9.0 (v.g == 0) stays exact 9.0.
		BEGIN_TEST_METHOD_ATTRIBUTE(Acceptance2_FourKLowResAllEnlargementDoublesVectorsAndActiveErrorOnly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Acceptance2_FourKLowResAllEnlargementDoublesVectorsAndActiveErrorOnly)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{}; // 1080p (+6.375, -2.25) == 4K (+12.75, -4.50)
			constexpr int kFrames = 4;
			std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames1080(kFrames);
			std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames4K(kFrames);
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(kFrames); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < kFrames; ++i)
			{
				frames1080[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
				Assert::IsTrue(frames1080[static_cast<size_t>(i)]->Create(
					dev.Gpu(), 1920, 1080, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				frames4K[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
				Assert::IsTrue(frames4K[static_cast<size_t>(i)]->Create(
					dev.Gpu(), 3840, 2160, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			}
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < kFrames - 1; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			Dejudder::MotionWarp warp1080(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true, false));
			Dejudder::MotionWarp warp4K(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true, true));

			// Pair 0 (lag = 1, silent): verify 4K enlarged aux is 240x135 and silent 9.0 is NOT doubled to 18.0!
			{
				warp1080.SetExternalFlow(flows[0]);
				warp1080.SetSceneCameraMeta(1, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(warp1080, 2);
				Assert::IsTrue(warp1080.Estimate(frames1080[0]->planes, frames1080[1]->planes, -1, false));

				warp4K.SetExternalFlow(flows[0]);
				warp4K.SetSceneCameraMeta(1, 3840, 2160, true, false);
				Step5GpuBindKnownVerdict(warp4K, 2);
				Assert::IsTrue(warp4K.Estimate(frames4K[0]->planes, frames4K[1]->planes, -1, false));

				Assert::IsNotNull(warp4K.SceneCameraAux(), L"4K lowRes=all silent pair still exposes 240x135 aux");
				Assert::AreEqual(240, warp4K.SceneCameraAux()->params.w, L"4K aux width == 240");
				Assert::AreEqual(135, warp4K.SceneCameraAux()->params.h, L"4K aux height == 135");
				const std::vector<float> auxSilent4K = Step5GpuDownloadRgba32f(dev.Gpu(), warp4K.SceneCameraAux());
				for (size_t i = 0; i < 240u * 135u; ++i)
				{
					Assert::AreEqual(0.0f, auxSilent4K[i * 4u + 1u], 0.0f, L"silent pair marks == 0");
					Assert::AreEqual(9.0f, auxSilent4K[i * 4u + 0u], 0.0f,
						L"negative control: silent 9.0 (v.g == 0) must stay exact 9.0 (NEVER doubled to 18.0)");
				}
			}

			// Pairs 1 and 2 (pair 2 has lag = 3 -> active!).
			for (int p = 1; p < kFrames - 1; ++p)
			{
				warp1080.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warp1080.SetSceneCameraMeta(1, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(warp1080, static_cast<uint64_t>(p + 2));
				Assert::IsTrue(warp1080.Estimate(frames1080[static_cast<size_t>(p)]->planes,
					frames1080[static_cast<size_t>(p + 1)]->planes, -1, false));

				warp4K.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warp4K.SetSceneCameraMeta(1, 3840, 2160, true, false);
				Step5GpuBindKnownVerdict(warp4K, static_cast<uint64_t>(p + 2));
				Assert::IsTrue(warp4K.Estimate(frames4K[static_cast<size_t>(p)]->planes,
					frames4K[static_cast<size_t>(p + 1)]->planes, -1, false));
			}
			warp1080.FlushSceneCameraReadbacksForTest();
			warp4K.FlushSceneCameraReadbacksForTest();

			const std::vector<float> field4K = Step5GpuDownloadRgba32f(dev.Gpu(), warp4K.Field());
			const std::vector<float> aux4K = Step5GpuDownloadRgba32f(dev.Gpu(), warp4K.SceneCameraAux());
			const std::vector<float> aux1080 = Step5GpuDownloadRgba32f(dev.Gpu(), warp1080.SceneCameraAux());

			Assert::AreEqual(240, warp4K.Field()->params.w);
			Assert::AreEqual(135, warp4K.Field()->params.h);
			Assert::AreEqual(240, warp4K.SceneCameraAux()->params.w);
			Assert::AreEqual(135, warp4K.SceneCameraAux()->params.h);

			int activeDoubledCount = 0;
			int row134SilentCount = 0;
			for (int qy = 0; qy < 135; ++qy)
			{
				const int iy = (std::min)(qy / 2, 67);
				for (int qx = 0; qx < 240; ++qx)
				{
					const int ix = (std::min)(qx / 2, 119);
					const size_t i4 = (static_cast<size_t>(qy) * 240u + static_cast<size_t>(qx)) * 4u;
					const size_t i1 = (static_cast<size_t>(iy) * 120u + static_cast<size_t>(ix)) * 4u;
					const float err4 = aux4K[i4 + 0u];
					const float mark4 = aux4K[i4 + 1u];
					const float err1 = aux1080[i1 + 0u];
					const float mark1 = aux1080[i1 + 1u];
					if (qy == 134)
					{
						// Maps to inner row 67 (untouched row 68: v.g == 0, v.r == 9.0) -> MUST stay exact 9.0!
						Assert::AreEqual(0.0f, mark4, 0.0f, L"4K row 134 maps to untouched inner row 68 (marks == 0)");
						Assert::AreEqual(9.0f, err4, 0.0f, L"4K row 134 silent 9.0 must stay exact 9.0");
						++row134SilentCount;
					}
					else if (mark4 > 0.0f && mark1 > 0.0f)
					{
						// Both 4K inner and 1080p outer ran on the same 960x540 half-luma & 240x135 flow:
						// verify 4K vectors match doubled 1080p pan (+12.75, -4.50) and active error is doubled.
						if ((static_cast<uint32_t>(std::lround(mark4)) & VpSceneCamera::kMarkKnown) != 0u)
						{
							Assert::AreEqual(kStep5PanDx1080 * 2.0f, field4K[i4 + 0u], 0.75f,
								L"4K mark-1 block vx must be doubled (+12.75)");
							Assert::AreEqual(kStep5PanDy1080 * 2.0f, field4K[i4 + 1u], 0.75f,
								L"4K mark-1 block vy must be doubled (-4.50)");
						}
						Assert::AreEqual(err1 * 2.0f, err4, 0.05f,
							L"4K active aux error (v.g > 0) must be doubled relative to 1080p inner");
						++activeDoubledCount;
					}
				}
			}
			Assert::IsTrue(activeDoubledCount > 2000, L"positive control: >2000 active 4K aux cells verified doubled");
			Assert::AreEqual(240, row134SilentCount, L"all 240 cells on row 134 verified exact 9.0");

			// Verify 4K kSceneCamera record evaluates doubled motion when is4K == true.
			VpSceneCamera::SceneCameraRecord rec4K{};
			Assert::IsTrue(warp4K.SceneCameraRecordOf(4, 1, rec4K), L"4K lowRes=all must store valid kSceneCamera record");
			float dx4k = 0.0f, dy4k = 0.0f;
			Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionForward(rec4K, 0.0f, 0.0f, dx4k, dy4k, true));
			Assert::AreEqual(kStep5PanDx1080 * 2.0f, dx4k, 0.5f, L"4K EvaluateCameraMotionForward dx doubled");
			Assert::AreEqual(kStep5PanDy1080 * 2.0f, dy4k, 0.5f, L"4K EvaluateCameraMotionForward dy doubled");

			// Negative control: 3840x2160 with dejudder_low_res = search (lowRes=true, lowResAll=false) is unsupported & silent.
			{
				Dejudder::Settings sSearch = Step5GpuMakeMatcherSettings(true, false);
				sSearch.lowRes = true;
				sSearch.lowResAll = false;
				Dejudder::MotionWarp warpSearch(dev.log, dev.Gpu(), sSearch);
				warpSearch.SetExternalFlow(flows[0]);
				warpSearch.SetSceneCameraMeta(1, 3840, 2160, false, false);
				Step5GpuBindKnownVerdict(warpSearch, 2);
				Assert::IsTrue(warpSearch.Estimate(frames4K[0]->planes, frames4K[1]->planes, -1, false));
				Assert::IsNull(warpSearch.SceneCameraAux(),
					L"negative control: 4K lowRes=search (searchOnly inner) must stay silent with null SceneCameraAux");
				Assert::AreEqual(std::string("none: not used at this size"), warpSearch.SceneCameraStatusText(),
					L"negative control: 4K lowRes=search must visibly report 'none: not used at this size'");
			}
		}

		// Spec Section 9 Test 3:
		// Exact parity of scene_camera.hlsl vs Step 1 card.hlsl on full picture area + black-bar Identity.picture
		// gating excluding adversarial bars (with ungated negative control) + mid-stream pictureRect change reset.
		BEGIN_TEST_METHOD_ATTRIBUTE(Acceptance3_ParityWithStep1CardHlslAndBlackBarPictureGating)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Acceptance3_ParityWithStep1CardHlslAndBlackBarPictureGating)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions optFull{};
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfsFull; // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < 4; ++i)
				halfsFull.push_back(Step5GpuMakeHalfLuma960x540(fieldGen, optFull, i));
			std::vector<std::shared_ptr<MotionAhead::Flow>> flowsFull;
			for (int i = 0; i < 3; ++i)
				flowsFull.push_back(Step5GpuMakeFlow(optFull, i, halfsFull[static_cast<size_t>(i)], halfsFull[static_cast<size_t>(i + 1)]));

			// Construct a deterministic matcher field (rounded to quarter-pel so scene camera has non-trivial refinement work).
			std::vector<float> matcher8040(static_cast<size_t>(VpSceneCamera::kBlockCount) * 4u, 0.0f);
			std::vector<float> matcher120x68(120u * 68u * 4u, 0.0f);
			for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
			{
				const float vx = 6.25f;
				const float vy = -2.25f;
				matcher8040[static_cast<size_t>(b) * 4u + 0u] = vx;
				matcher8040[static_cast<size_t>(b) * 4u + 1u] = vy;
				matcher120x68[static_cast<size_t>(b) * 4u + 0u] = vx;
				matcher120x68[static_cast<size_t>(b) * 4u + 1u] = vy;
				matcher120x68[static_cast<size_t>(b) * 4u + 2u] = 1.0f;
				matcher120x68[static_cast<size_t>(b) * 4u + 3u] = 0.5f;
			}

			// 1. Run Step 1 CardCameraRunner (card.hlsl) on exact same device & inputs.
			std::array<float, VpSceneCamera::kCameraStateFloats> cardHs{};
			std::vector<float> cardOut;
			{
				ComPtr<ID3D11DeviceContext> ctx;
				dev.D3dDevice()->GetImmediateContext(&ctx);
				Assert::IsNotNull(ctx.Get());

				VpSceneCamera::CardCameraRunner card;
				Assert::IsTrue(card.Init(dev.D3dDevice(), ctx.Get()),
					Step5GpuToWide("CardCameraRunner::Init failed: " + card.LastError()).c_str());
				Assert::IsTrue(card.UploadHalfPictureAndPreprocess(0, halfsFull[0]->data()));
				std::vector<float> vecs(static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 4u);
				for (int p = 0; p < 3; ++p)
				{
					Assert::IsTrue(card.UploadHalfPictureAndPreprocess(p + 1, halfsFull[static_cast<size_t>(p + 1)]->data()));
					Assert::IsTrue(VpSceneCamera::ConvertNvofS105PairToRefPx(
						flowsFull[static_cast<size_t>(p)]->forward.data(),
						flowsFull[static_cast<size_t>(p)]->backward.data(),
						VpSceneCamera::kNvofCellCount,
						vecs.data()));
					Assert::IsTrue(card.RunPair(p, vecs.data(), matcher8040.data(), 3, false, true,
						VpSceneCamera::CorrectionMode::CameraRule));
				}
				Assert::IsTrue(card.ReadbackCameraState(cardHs));
				Assert::IsTrue(card.ReadbackOutputField(cardOut));
				card.Shutdown();
			}

			// 2. Run Step 4 SceneCameraEngine (scene_camera.hlsl) on the exact same inputs (full picture area).
			VpSceneCamera::SceneCameraRecord engRec{};
			std::vector<float> engFieldOut;
			std::vector<float> engAuxOut;
			{
				VpSceneCamera::SceneCameraEngine engine(dev.Gpu());
				for (int p = 0; p < 3; ++p)
				{
					const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1, flowsFull[static_cast<size_t>(p)].get());
					Assert::IsTrue(engine.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(dev.Gpu(), engine.FieldInTex(), matcher120x68);
					pl_gpu_flush(dev.Gpu());
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(engine.ExecutePreparedPair(in, out));
				}
				engine.FlushReadbacksForTest();
				Assert::IsTrue(engine.RecordOf(4, 1, engRec), L"SceneCameraEngine must produce valid record on pair 2");
				engFieldOut = Step5GpuDownloadRgba32f(dev.Gpu(), engine.FieldOutTex());
				engAuxOut = Step5GpuDownloadRgba32f(dev.Gpu(), engine.AuxTex());
			}

			// Exact parity between card.hlsl and full-area scene_camera.hlsl on Hs[0..8] (h), Hs[50..58] (hInv),
			// solidBlocks, and all 8040 output blocks!
			Assert::IsTrue(cardHs[127] > 0.0f && engRec.valid, L"both CardCameraRunner and SceneCameraEngine must be valid");
			for (int i = 0; i < 9; ++i)
			{
				Assert::AreEqual(cardHs[static_cast<size_t>(i)], engRec.h[i], 1e-5f,
					L"scene_camera.hlsl homography Hs[0..8] must match Step 1 card.hlsl on full picture area");
				Assert::AreEqual(cardHs[static_cast<size_t>(50 + i)], engRec.hInv[i], 1e-5f,
					L"scene_camera.hlsl inverse homography Hs[50..58] must match Step 1 card.hlsl on full picture area");
			}
			Assert::AreEqual(static_cast<int32_t>(cardHs[126]), engRec.solidBlocks,
				L"solidBlocks count must match Step 1 card.hlsl exactly");
			for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
			{
				const size_t base = static_cast<size_t>(b) * 4u;
				Assert::AreEqual(cardOut[base + 0u], engFieldOut[base + 0u], 1e-5f, L"FieldOut.x parity vs card.hlsl");
				Assert::AreEqual(cardOut[base + 1u], engFieldOut[base + 1u], 1e-5f, L"FieldOut.y parity vs card.hlsl");
				Assert::AreEqual(cardOut[base + 2u], engAuxOut[base + 0u], 1e-5f, L"Aux.r stated error parity vs card.hlsl");
				const uint32_t cardFlags = static_cast<uint32_t>(std::lround(cardOut[base + 3u]));
				const uint32_t engLowFlags = static_cast<uint32_t>(std::lround(engAuxOut[base + 1u])) & 3u;
				Assert::AreEqual(cardFlags, engLowFlags, L"Aux.g bits 0..1 parity vs card.hlsl");
			}

			// 3. Black-bar Identity.picture gating + ungated negative control + mid-stream area-change reset.
			Step5GpuSyntheticOptions optBars{};
			optBars.hasAdversarialBars = true;
			optBars.activeTop1080 = 144;
			optBars.activeBottom1080 = 936;
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfsBars; // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < 5; ++i)
				halfsBars.push_back(Step5GpuMakeHalfLuma960x540(fieldGen, optBars, i));
			std::vector<std::shared_ptr<MotionAhead::Flow>> flowsBars;
			for (int i = 0; i < 4; ++i)
				flowsBars.push_back(Step5GpuMakeFlow(optBars, i, halfsBars[static_cast<size_t>(i)], halfsBars[static_cast<size_t>(i + 1)]));

			// Gated with pictureRect = [0, 144, 1920, 936) -> block rows [9, 58) active (5880 blocks); bars excluded!
			{
				VpSceneCamera::SceneCameraEngine gated(dev.Gpu());
				for (int p = 0; p < 3; ++p)
				{
					VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1, flowsBars[static_cast<size_t>(p)].get());
					in.pictureRect[0] = 0;
					in.pictureRect[1] = 144;
					in.pictureRect[2] = 1920;
					in.pictureRect[3] = 936;
					Assert::IsTrue(gated.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(dev.Gpu(), gated.FieldInTex(), matcher120x68);
					pl_gpu_flush(dev.Gpu());
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(gated.ExecutePreparedPair(in, out));
				}
				gated.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord rec{};
				Assert::IsTrue(gated.RecordOf(4, 1, rec), L"letterbox-gated sequence must fit valid camera");
				Assert::AreEqual(120 * (58 - 9), rec.activeBlocks, L"activeBlocks must equal exact 120 * 49 = 5880");
				float dx = 0.0f, dy = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionForward(rec, 0.0f, 0.0f, dx, dy, false));
				Assert::AreEqual(kStep5PanDx1080, dx, 0.35f, L"gated camera dx must follow active picture, not adversarial bars");
				Assert::AreEqual(kStep5PanDy1080, dy, 0.35f, L"gated camera dy must follow active picture, not adversarial bars");

				const std::vector<float> gatedField = Step5GpuDownloadRgba32f(dev.Gpu(), gated.FieldOutTex());
				const std::vector<float> gatedAux = Step5GpuDownloadRgba32f(dev.Gpu(), gated.AuxTex());
				for (int y = 0; y < 67; ++y)
				{
					if (y >= 9 && y < 58)
						continue;
					for (int x = 0; x < 120; ++x)
					{
						const size_t base = (static_cast<size_t>(y) * 120u + static_cast<size_t>(x)) * 4u;
						Assert::AreEqual(Step5GpuFloatBits(matcher120x68[base + 0u]), Step5GpuFloatBits(gatedField[base + 0u]),
							L"black-bar block .x must stay 0.0 ULP untouched");
						Assert::AreEqual(Step5GpuFloatBits(matcher120x68[base + 1u]), Step5GpuFloatBits(gatedField[base + 1u]),
							L"black-bar block .y must stay 0.0 ULP untouched");
						Assert::AreEqual(9.0f, gatedAux[base + 0u], 0.0f, L"black-bar block aux error must be 9.0");
						Assert::AreEqual(0.0f, gatedAux[base + 1u], 0.0f, L"black-bar block aux marks must be 0");
					}
				}

				// Mid-stream picture area change clears temporal memory (next pair becomes silent pair 1 after reset).
				VpSceneCamera::PairInput changedIn = Step5GpuMakePairInput(dev.Gpu(), 4, 5, 1, flowsBars[3].get());
				changedIn.pictureRect[0] = 0;
				changedIn.pictureRect[1] = 128;
				changedIn.pictureRect[2] = 1920;
				changedIn.pictureRect[3] = 952;
				Assert::IsTrue(gated.PrepareForPair(changedIn) == VpSceneCamera::PrepareResult::RunGpu);
				Step5GpuUploadRgba32f(dev.Gpu(), gated.FieldInTex(), matcher120x68);
				pl_gpu_flush(dev.Gpu());
				VpSceneCamera::PairOutput changedOut{};
				Assert::IsTrue(gated.ExecutePreparedPair(changedIn, changedOut));
				Assert::IsFalse(changedOut.fieldModified,
					L"mid-stream Identity.picture change must clear temporal memory so next pair is silent");
			}

			// Negative control: UNGATED run on the exact same adversarial-bar inputs includes all 8040 blocks & marks bar rows!
			{
				VpSceneCamera::SceneCameraEngine ungated(dev.Gpu());
				for (int p = 0; p < 3; ++p)
				{
					const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1, flowsBars[static_cast<size_t>(p)].get());
					Assert::IsTrue(ungated.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(dev.Gpu(), ungated.FieldInTex(), matcher120x68);
					pl_gpu_flush(dev.Gpu());
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(ungated.ExecutePreparedPair(in, out));
				}
				ungated.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord rec{};
				Assert::IsTrue(ungated.RecordOf(4, 1, rec));
				Assert::AreEqual(VpSceneCamera::kBlockCount, rec.activeBlocks,
					L"negative control: ungated run must process all 8040 blocks (including bar rows)");
				const std::vector<float> ungatedAux = Step5GpuDownloadRgba32f(dev.Gpu(), ungated.AuxTex());
				int barNonSilent = 0;
				for (int y = 0; y < 9; ++y)
					for (int x = 0; x < 120; ++x)
						if (ungatedAux[(static_cast<size_t>(y) * 120u + static_cast<size_t>(x)) * 4u + 0u] != 9.0f)
							++barNonSilent;
				Assert::IsTrue(barNonSilent > 100,
					L"negative control: ungated run must evaluate bar rows (proving pictureRect gating actively excluded them)");
			}
		}

		// Spec Section 9 Test 4:
		// Same-pair deduplication: repeated Estimate/PrepareForPair for the same (from, to, era) returns
		// ReuseSamePair and leaves Hs/Rg temporal memory 0.0 ULP identical to single-pass baseline on next pair.
		BEGIN_TEST_METHOD_ATTRIBUTE(Acceptance4_SamePairDeduplicationReusesOutputWithoutAdvancingMemory)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Acceptance4_SamePairDeduplicationReusesOutputWithoutAdvancingMemory)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{};
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs; // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < 5; ++i)
				halfs.push_back(Step5GpuMakeHalfLuma960x540(fieldGen, opt, i));
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < 4; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			std::vector<float> matcher120x68(120u * 68u * 4u, 0.0f);
			for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
			{
				matcher120x68[static_cast<size_t>(b) * 4u + 0u] = 6.25f;
				matcher120x68[static_cast<size_t>(b) * 4u + 1u] = -2.25f;
				matcher120x68[static_cast<size_t>(b) * 4u + 2u] = 1.0f;
			}

			auto runPair = [&](VpSceneCamera::SceneCameraEngine& eng, int p) {
				const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
					dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1, flows[static_cast<size_t>(p)].get());
				Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
				Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
				pl_gpu_flush(dev.Gpu());
				VpSceneCamera::PairOutput out{};
				Assert::IsTrue(eng.ExecutePreparedPair(in, out));
			};

			// Baseline engine A: pairs 0, 1, 2, 3 once each.
			VpSceneCamera::SceneCameraEngine engA(dev.Gpu());
			for (int p = 0; p < 4; ++p)
				runPair(engA, p);
			engA.FlushReadbacksForTest();
			VpSceneCamera::SceneCameraRecord recA{};
			Assert::IsTrue(engA.RecordOf(5, 1, recA));
			const std::vector<float> fieldA = Step5GpuDownloadRgba32f(dev.Gpu(), engA.FieldOutTex());

			// Duplicate-pair engine B: pairs 0, 1, 2, then DUPLICATE pair 2 twice, then pair 3.
			VpSceneCamera::SceneCameraEngine engB(dev.Gpu());
			runPair(engB, 0);
			runPair(engB, 1);
			runPair(engB, 2);
			const std::vector<float> pair2FieldBefore = Step5GpuDownloadRgba32f(dev.Gpu(), engB.FieldOutTex());
			const VpSceneCamera::PairInput dupIn = Step5GpuMakePairInput(dev.Gpu(), 3, 4, 1, flows[2].get());
			Assert::IsTrue(engB.PrepareForPair(dupIn) == VpSceneCamera::PrepareResult::ReuseSamePair,
				L"repeated exact same (from=3, to=4, era=1) must return PrepareResult::ReuseSamePair");
			Assert::IsTrue(engB.PrepareForPair(dupIn) == VpSceneCamera::PrepareResult::ReuseSamePair,
				L"second duplicate must also return PrepareResult::ReuseSamePair");
			Assert::IsTrue(engB.LastFieldModified(), L"reused active pair keeps LastFieldModified == true");
			const std::vector<float> pair2FieldAfter = Step5GpuDownloadRgba32f(dev.Gpu(), engB.FieldOutTex());
			Assert::AreEqual(0, std::memcmp(pair2FieldBefore.data(), pair2FieldAfter.data(), pair2FieldBefore.size() * sizeof(float)),
				L"ReuseSamePair must keep stored FieldOutTex bit-identical");

			// Now advance to distinct pair 3 (from=4, to=5): must run GPU and match clean baseline A 0.0 ULP!
			runPair(engB, 3);
			engB.FlushReadbacksForTest();
			VpSceneCamera::SceneCameraRecord recB{};
			Assert::IsTrue(engB.RecordOf(5, 1, recB));
			const std::vector<float> fieldB = Step5GpuDownloadRgba32f(dev.Gpu(), engB.FieldOutTex());

			Assert::AreEqual(0, std::memcmp(recA.h, recB.h, sizeof(recA.h)),
				L"next pair homography h[9] must be 0.0 ULP bit-identical after same-pair dedup");
			Assert::AreEqual(0, std::memcmp(recA.hInv, recB.hInv, sizeof(recA.hInv)),
				L"next pair hInv[9] must be 0.0 ULP bit-identical after same-pair dedup");
			Assert::AreEqual(recA.solidBlocks, recB.solidBlocks);
			Assert::AreEqual(recA.replacedBlocks, recB.replacedBlocks);
			Assert::AreEqual(0, std::memcmp(fieldA.data(), fieldB.data(), fieldA.size() * sizeof(float)),
				L"next pair FieldOut must be 0.0 ULP bit-identical (duplicate pair did not advance Hs/Rg memory)");
		}

		// Spec Section 9 Test 6:
		// All Spec Section 7 silent & forgetting triggers + exact "Camera:" status line format +
		// < D3D_FEATURE_LEVEL_11_1 session-off latch + FallbackCatalog "camera_model".
		BEGIN_TEST_METHOD_ATTRIBUTE(Acceptance6_AllSpecSection7SilentForgettingTriggersAndStatusFormat)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Acceptance6_AllSpecSection7SilentForgettingTriggersAndStatusFormat)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{};
			constexpr int kNumHalfs = 12;
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs; // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < kNumHalfs; ++i)
				halfs.push_back(Step5GpuMakeHalfLuma960x540(fieldGen, opt, i));
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < kNumHalfs - 1; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			std::vector<float> matcher120x68(120u * 68u * 4u, 0.0f);
			for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
			{
				matcher120x68[static_cast<size_t>(b) * 4u + 0u] = 6.25f;
				matcher120x68[static_cast<size_t>(b) * 4u + 1u] = -2.25f;
				matcher120x68[static_cast<size_t>(b) * 4u + 2u] = 1.0f;
			}

			auto execPair = [&](VpSceneCamera::SceneCameraEngine& eng, const VpSceneCamera::PairInput& in, VpSceneCamera::PairOutput& out) {
				Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
				Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
				pl_gpu_flush(dev.Gpu());
				Assert::IsTrue(eng.ExecutePreparedPair(in, out));
			};

			// 1. Prime 3 pairs -> active + exact "on, solid X %, on the plane Y %, replaced Z %" status format.
			VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
			VpSceneCamera::PairOutput out{};
			for (int p = 0; p < 3; ++p)
				execPair(eng, Step5GpuMakePairInput(dev.Gpu(), static_cast<uint64_t>(10 + p), static_cast<uint64_t>(11 + p), 10, flows[static_cast<size_t>(p)].get()), out);
			Assert::IsTrue(out.fieldModified, L"3rd pair (lag=3) must be active");
			eng.FlushReadbacksForTest();
			VpSceneCamera::SceneCameraRecord rec13{};
			Assert::IsTrue(eng.RecordOf(13, 10, rec13));
			Assert::AreEqual(VpSceneCamera::FormatStatusLine(true, rec13, ""), eng.StatusText(),
				L"active StatusText must match exact Spec Section 7 'on, solid X %, on the plane Y %, replaced Z %' format");

			// 2. Repeated frame (isRepeat=true AND fromSeq==toSeq): silent, KEEPS memory -> next real pair active immediately!
			{
				VpSceneCamera::PairInput repFlag = Step5GpuMakePairInput(dev.Gpu(), 13, 14, 10, flows[3].get());
				repFlag.isRepeat = true;
				Assert::IsTrue(eng.PrepareForPair(repFlag) == VpSceneCamera::PrepareResult::Silent, L"isRepeat must be Silent");

				const VpSceneCamera::PairInput sameSeq = Step5GpuMakePairInput(dev.Gpu(), 13, 13, 10, flows[3].get());
				Assert::IsTrue(eng.PrepareForPair(sameSeq) == VpSceneCamera::PrepareResult::Silent, L"from==to repeat must be Silent");

				// Immediately feed real pair 13->14: must STILL be active (memory was KEPT, not cleared!).
				execPair(eng, Step5GpuMakePairInput(dev.Gpu(), 13, 14, 10, flows[3].get()), out);
				Assert::IsTrue(out.fieldModified, L"repeated frame must KEEP temporal memory so next real pair stays active");
				// Also run 14->15 so era 10 holds records 13, 14, 15.
				execPair(eng, Step5GpuMakePairInput(dev.Gpu(), 14, 15, 10, flows[4].get()), out);
				Assert::IsTrue(out.fieldModified);
				eng.FlushReadbacksForTest();
			}

			// 3. New era clears memory + populates record in era 20 for late-cut cross-era survival negative control.
			{
				execPair(eng, Step5GpuMakePairInput(dev.Gpu(), 20, 21, 20, flows[5].get()), out);
				Assert::IsFalse(out.fieldModified, L"new streamEra must clear memory (pair 1 after clear is silent)");
				execPair(eng, Step5GpuMakePairInput(dev.Gpu(), 21, 22, 20, flows[6].get()), out);
				Assert::IsFalse(out.fieldModified, L"pair 2 after era clear is silent");
				execPair(eng, Step5GpuMakePairInput(dev.Gpu(), 22, 23, 20, flows[7].get()), out);
				Assert::IsTrue(out.fieldModified, L"pair 3 in era 20 is active");
				eng.FlushReadbacksForTest();
			}

			// 4. Late-cut withdrawal: SweepLateCuts(era=10, cut at 14) withdraws 14 & 15, keeps pre-cut 13 AND era 20's 23!
			{
				VpSceneCamera::SceneCameraRecord r{};
				Assert::IsTrue(eng.RecordOf(13, 10, r), L"pre-cut 13 exists before sweep");
				Assert::IsTrue(eng.RecordOf(14, 10, r), L"cut-seq 14 exists before sweep");
				Assert::IsTrue(eng.RecordOf(15, 10, r), L"post-cut 15 exists before sweep");
				Assert::IsTrue(eng.RecordOf(23, 20, r), L"other-era 23 exists before sweep");

				eng.SweepLateCuts(10, [](uint64_t seq) { return seq == 14; });
				Assert::IsTrue(eng.RecordOf(13, 10, r), L"negative control: pre-cut record 13 must SURVIVE SweepLateCuts");
				Assert::IsFalse(eng.RecordOf(14, 10, r), L"late-cut record 14 must be WITHDRAWN");
				Assert::IsFalse(eng.RecordOf(15, 10, r), L"post-cut record 15 in same era must be WITHDRAWN");
				Assert::IsTrue(eng.RecordOf(23, 20, r), L"negative control: other-era record 23 must SURVIVE SweepLateCuts");
				Assert::AreEqual(std::string("none: waiting after a cut"), eng.StatusText());
			}

			// 5. Cut across pair, fade, rate > 36 Hz, unsupported size, estSplit, missing vs late NVOF, gap.
			{
				// Cut across pair.
				VpSceneCamera::PairInput cutIn = Step5GpuMakePairInput(dev.Gpu(), 30, 31, 30, flows[0].get());
				cutIn.u7Cut = true;
				Assert::IsTrue(eng.PrepareForPair(cutIn) == VpSceneCamera::PrepareResult::Silent);
				Assert::AreEqual(std::string("none: waiting after a cut"), eng.StatusText());

				// Fade.
				VpSceneCamera::PairInput fadeIn = Step5GpuMakePairInput(dev.Gpu(), 31, 32, 30, flows[1].get());
				fadeIn.u7Fade = true;
				Assert::IsTrue(eng.PrepareForPair(fadeIn) == VpSceneCamera::PrepareResult::Silent);
				Assert::AreEqual(std::string("none: off during a fade"), eng.StatusText());

				// Film rate > 36 Hz (50/60p silent), positive control: 36.0 Hz allowed.
				VpSceneCamera::PairInput rateHi = Step5GpuMakePairInput(dev.Gpu(), 32, 33, 30, flows[2].get(), 59.94);
				Assert::IsTrue(eng.PrepareForPair(rateHi) == VpSceneCamera::PrepareResult::Silent);
				Assert::AreEqual(std::string("none: not used at this frame rate"), eng.StatusText());
				const VpSceneCamera::PairInput rate36 = Step5GpuMakePairInput(dev.Gpu(), 32, 33, 30, flows[2].get(), 36.0);
				Assert::IsTrue(eng.PrepareForPair(rate36) == VpSceneCamera::PrepareResult::RunGpu,
					L"positive control: filmRateHz == 36.0 must be accepted");

				// Unsupported size.
				VpSceneCamera::PairInput badSize = Step5GpuMakePairInput(dev.Gpu(), 33, 34, 30, flows[3].get());
				badSize.outerWidth = 1280;
				badSize.outerHeight = 720;
				badSize.searchWidth = 1280;
				badSize.searchHeight = 720;
				Assert::IsTrue(eng.PrepareForPair(badSize) == VpSceneCamera::PrepareResult::Silent);
				Assert::AreEqual(std::string("none: not used at this size"), eng.StatusText());

				// dejudder_est_split on.
				VpSceneCamera::PairInput splitIn = Step5GpuMakePairInput(dev.Gpu(), 34, 35, 30, flows[4].get());
				splitIn.estSplit = true;
				Assert::IsTrue(eng.PrepareForPair(splitIn) == VpSceneCamera::PrepareResult::Silent);
				Assert::AreEqual(std::string("none: not used with split blocks"), eng.StatusText());

				// Missing NVOF (opticalFlow off) vs late NVOF (opticalFlow on).
				VpSceneCamera::PairInput noOf = Step5GpuMakePairInput(dev.Gpu(), 35, 36, 30, nullptr);
				noOf.opticalFlowEnabled = false;
				Assert::IsTrue(eng.PrepareForPair(noOf) == VpSceneCamera::PrepareResult::Silent);
				Assert::AreEqual(std::string("none: needs NVIDIA motion"), eng.StatusText());

				VpSceneCamera::PairInput lateOf = Step5GpuMakePairInput(dev.Gpu(), 35, 36, 30, nullptr);
				lateOf.opticalFlowEnabled = true;
				Assert::IsTrue(eng.PrepareForPair(lateOf) == VpSceneCamera::PrepareResult::Silent);
				Assert::AreEqual(std::string("none: motion late"), eng.StatusText());

				// Gap pair (from=40, to=42): silent & clears memory.
				execPair(eng, Step5GpuMakePairInput(dev.Gpu(), 38, 39, 30, flows[0].get()), out);
				execPair(eng, Step5GpuMakePairInput(dev.Gpu(), 39, 40, 30, flows[1].get()), out);
				const VpSceneCamera::PairInput gapIn = Step5GpuMakePairInput(dev.Gpu(), 40, 42, 30, flows[2].get());
				Assert::IsTrue(eng.PrepareForPair(gapIn) == VpSceneCamera::PrepareResult::Silent, L"gap pair must be Silent");
				execPair(eng, Step5GpuMakePairInput(dev.Gpu(), 42, 43, 30, flows[3].get()), out);
				Assert::IsFalse(out.fieldModified, L"negative control: gap must clear temporal memory so next pair is silent");

				// Mid-stream resolution change clear (Spec Section 7: size change clears temporal memory;
				// active 1080p -> 720p -> returning to 1080p starts fresh with silent pair 1).
				for (int p = 0; p < 3; ++p)
					execPair(eng, Step5GpuMakePairInput(dev.Gpu(), static_cast<uint64_t>(50 + p), static_cast<uint64_t>(51 + p), 40, flows[static_cast<size_t>(p)].get()), out);
				Assert::IsTrue(out.fieldModified, L"pre-resize 1080p stream must be active");
				VpSceneCamera::PairInput resize720 = Step5GpuMakePairInput(dev.Gpu(), 53, 54, 40, flows[3].get());
				resize720.outerWidth = 1280;
				resize720.outerHeight = 720;
				resize720.searchWidth = 1280;
				resize720.searchHeight = 720;
				Assert::IsTrue(eng.PrepareForPair(resize720) == VpSceneCamera::PrepareResult::Silent);
				Assert::AreEqual(std::string("none: not used at this size"), eng.StatusText());
				execPair(eng, Step5GpuMakePairInput(dev.Gpu(), 54, 55, 40, flows[4].get()), out);
				Assert::IsFalse(out.fieldModified,
					L"mid-stream resolution change must clear temporal memory so returning to 1080p starts silent");
				// Explicit ForgetHistory (format/seek/drop path) also clears memory immediately from active state.
				execPair(eng, Step5GpuMakePairInput(dev.Gpu(), 55, 56, 40, flows[5].get()), out);
				execPair(eng, Step5GpuMakePairInput(dev.Gpu(), 56, 57, 40, flows[6].get()), out);
				Assert::IsTrue(out.fieldModified, L"re-primed 1080p stream must be active before ForgetHistory");
				eng.ForgetHistory("waiting");
				Assert::AreEqual(std::string("none: waiting"), eng.StatusText());
				execPair(eng, Step5GpuMakePairInput(dev.Gpu(), 57, 58, 40, flows[7].get()), out);
				Assert::IsFalse(out.fieldModified, L"ForgetHistory must clear temporal memory so next pair is silent");
			}

			// 6. Degenerate all-black / zero-vector AND all-equal non-zero vector inputs (Spec Section 9.5):
			//    zero NaN/Inf, valid silent handling on flat luma and finite handling on constant non-zero vectors.
			{
				const size_t halfBytes = static_cast<size_t>(VpSceneCamera::kHalfWidth) * static_cast<size_t>(VpSceneCamera::kHalfHeight);
				auto black = std::make_shared<std::vector<uint8_t>>(halfBytes, uint8_t(0)); // PRECISION-OK NVOF-8BIT: 960x540 half-luma test input
				auto zeroFlow = std::make_shared<MotionAhead::Flow>();
				zeroFlow->halfW = VpSceneCamera::kHalfWidth;
				zeroFlow->halfH = VpSceneCamera::kHalfHeight;
				zeroFlow->gridW = VpSceneCamera::kNvofCols;
				zeroFlow->gridH = VpSceneCamera::kNvofRows;
				zeroFlow->forward.assign(static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 2u, int16_t(0));
				zeroFlow->backward.assign(static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 2u, int16_t(0));
				zeroFlow->lumaFrom = black;
				zeroFlow->lumaTo = black;

				VpSceneCamera::SceneCameraEngine degen(dev.Gpu());
				for (int p = 0; p < 3; ++p)
					execPair(degen, Step5GpuMakePairInput(dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 99, zeroFlow.get()), out);
				degen.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord drec{};
				Assert::IsFalse(degen.RecordOf(4, 99, drec), L"all-black zero-texture scene must not publish fake camera");
				Assert::AreEqual(std::string("none: too few solid blocks"), degen.StatusText());

				const std::vector<float> dField = Step5GpuDownloadRgba32f(dev.Gpu(), degen.FieldOutTex());
				const std::vector<float> dAux = Step5GpuDownloadRgba32f(dev.Gpu(), degen.AuxTex());
				for (float v : dField)
					Assert::IsTrue(std::isfinite(v), L"all-black input must produce zero NaN/Inf in FieldOut");
				for (float v : dAux)
					Assert::IsTrue(std::isfinite(v), L"all-black input must produce zero NaN/Inf in AuxOut");

				// All-equal non-zero vectors (Spec Section 9.5): flat mid-grey luma + uniform (+6.375, -2.25) vectors.
				auto flatGrey = std::make_shared<std::vector<uint8_t>>(halfBytes, uint8_t(128)); // PRECISION-OK NVOF-8BIT: 960x540 half-luma test input
				auto equalNonZeroFlow = std::make_shared<MotionAhead::Flow>();
				equalNonZeroFlow->halfW = VpSceneCamera::kHalfWidth;
				equalNonZeroFlow->halfH = VpSceneCamera::kHalfHeight;
				equalNonZeroFlow->gridW = VpSceneCamera::kNvofCols;
				equalNonZeroFlow->gridH = VpSceneCamera::kNvofRows;
				equalNonZeroFlow->forward.resize(static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 2u);
				equalNonZeroFlow->backward.resize(static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 2u);
				for (int c = 0; c < VpSceneCamera::kNvofCellCount; ++c)
				{
					equalNonZeroFlow->forward[static_cast<size_t>(c) * 2u + 0u] = 102;  // +6.375 px
					equalNonZeroFlow->forward[static_cast<size_t>(c) * 2u + 1u] = -36;  // -2.25 px
					equalNonZeroFlow->backward[static_cast<size_t>(c) * 2u + 0u] = -102;
					equalNonZeroFlow->backward[static_cast<size_t>(c) * 2u + 1u] = 36;
				}
				equalNonZeroFlow->lumaFrom = flatGrey;
				equalNonZeroFlow->lumaTo = flatGrey;

				VpSceneCamera::SceneCameraEngine eqEng(dev.Gpu());
				for (int p = 0; p < 3; ++p)
					execPair(eqEng, Step5GpuMakePairInput(dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 100, equalNonZeroFlow.get()), out);
				eqEng.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord eqRec{};
				Assert::IsFalse(eqEng.RecordOf(4, 100, eqRec), L"flat grey luma with all-equal non-zero vectors must stay silent");
				Assert::AreEqual(std::string("none: too few solid blocks"), eqEng.StatusText());
				const std::vector<float> eqField = Step5GpuDownloadRgba32f(dev.Gpu(), eqEng.FieldOutTex());
				const std::vector<float> eqAux = Step5GpuDownloadRgba32f(dev.Gpu(), eqEng.AuxTex());
				for (float v : eqField)
					Assert::IsTrue(std::isfinite(v), L"all-equal non-zero vectors must produce zero NaN/Inf in FieldOut");
				for (float v : eqAux)
					Assert::IsTrue(std::isfinite(v), L"all-equal non-zero vectors must produce zero NaN/Inf in AuxOut");
			}

			// 7. < D3D_FEATURE_LEVEL_11_1 session-disabled latch + FallbackCatalog "camera_model" visibility.
			{
				Step5GpuDevice dev110;
				Assert::IsTrue(dev110.Create(true), L"creating FL 11_0 test device must succeed");
				Assert::IsTrue(dev110.D3dDevice()->GetFeatureLevel() == D3D_FEATURE_LEVEL_11_0,
					L"test device must actually be D3D_FEATURE_LEVEL_11_0");

				VpSceneCamera::SceneCameraEngine eng110(dev110.Gpu());
				const VpSceneCamera::PairInput in110 = Step5GpuMakePairInput(dev110.Gpu(), 1, 2, 1, flows[0].get());
				Assert::IsTrue(eng110.PrepareForPair(in110) == VpSceneCamera::PrepareResult::Silent,
					L"FL 11_0 must refuse cleanly without crash");
				Assert::IsTrue(eng110.SessionDisabled(), L"FL 11_0 must latch SessionDisabled for the session");
				Assert::IsTrue(eng110.SessionDisabledReason().find("11.1") != std::string::npos,
					L"SessionDisabledReason must name Direct3D 11.1 requirement");
				Assert::IsTrue(eng110.StatusText().find("none: not available:") == 0,
					L"FL 11_0 StatusText must start with 'none: not available:'");
				Assert::AreEqual(uint64_t(0), eng110.AllocatedVramBytes(), L"FL 11_0 must allocate 0 MB");

				// Verify FallbackCatalog "camera_model" + plain-English notice carry the real reason visibly.
				FallbackStatus::Registry reg;
				Assert::IsTrue(FallbackCatalog::Sync(reg,
					FallbackCatalog::Engaged("camera_model", eng110.SessionDisabledReason())));
				const std::string heading = reg.Heading();
				Assert::IsTrue(heading.find("camera_model") != std::string::npos && heading.find("11.1") != std::string::npos,
					L"FallbackStatus heading must include camera_model and FL 11.1 reason");
				const std::string notice = FallbackPlainText::FormatHeadingNotice("camera_model", heading);
				Assert::IsTrue(notice.find("scene camera model") != std::string::npos && notice.find("11.1") != std::string::npos,
					L"plain-English fallback notice must explain unavailable scene camera model + reason");
			}
		}

		// Spec Section 9 Test 7:
		// End-to-end synthetic pan + moving foreground object: background blocks get mark 1 & mark 8 matching
		// ground-truth homography, moving object keeps object motion / non-mark-1 / non-mark-8, kSceneCamera via
		// SkeletonMemo serves accurate h/hInv, and next-pair search never reads back corrected field.
		BEGIN_TEST_METHOD_ATTRIBUTE(Acceptance7_EndToEndSyntheticPanAndMovingForegroundObject)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Acceptance7_EndToEndSyntheticPanAndMovingForegroundObject)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			Step5GpuSyntheticOptions opt{};
			opt.panDx1080 = kStep5PanDx1080;  // +6.375 px/frame
			opt.panDy1080 = kStep5PanDy1080;  // -2.25 px/frame
			opt.hasMovingObject = true;
			opt.objCenterX0 = 960.0f;         // Moves to (936, 552) at pair 3->4 (frameIndex=3)
			opt.objCenterY0 = 540.0f;
			opt.objHalfSize = 32.0f;          // 64x64 px (4x4 blocks) moving foreground object
			opt.objDx1080 = kStep5ObjDx1080;  // -8.0 px/frame
			opt.objDy1080 = kStep5ObjDy1080;  // +4.0 px/frame

			constexpr int kFrames = 6; // 5 pairs: 1->2, 2->3, 3->4, 4->5 (active), 5->6 (next pair search isolation)
			std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames(kFrames);
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(kFrames); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < kFrames; ++i)
			{
				frames[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
				Assert::IsTrue(frames[static_cast<size_t>(i)]->Create(
					dev.Gpu(), 1920, 1080, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			}
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < kFrames - 1; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			Dejudder::MotionWarp warpRule(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true, false));
			Dejudder::MotionWarp warpNone(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true, false));
			warpNone.SetSceneCameraCorrectionModeForTest(VpSceneCamera::CorrectionMode::None);

			std::vector<float> pair4RuleField, pair4NoneField, pair4RuleAux;
			for (int p = 0; p < kFrames - 1; ++p)
			{
				warpRule.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warpRule.SetSceneCameraMeta(1, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(warpRule, static_cast<uint64_t>(p + 2));
				Assert::IsTrue(warpRule.Estimate(frames[static_cast<size_t>(p)]->planes,
					frames[static_cast<size_t>(p + 1)]->planes, 0, false));

				warpNone.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warpNone.SetSceneCameraMeta(1, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(warpNone, static_cast<uint64_t>(p + 2));
				Assert::IsTrue(warpNone.Estimate(frames[static_cast<size_t>(p)]->planes,
					frames[static_cast<size_t>(p + 1)]->planes, 0, false));

				if (p == 3) // Active pair 4->5 (frameIndex 3 -> 4, lag = 3)
				{
					warpRule.FlushSceneCameraReadbacksForTest();
					pair4RuleField = Step5GpuDownloadRgba32f(dev.Gpu(), warpRule.Field());
					pair4NoneField = Step5GpuDownloadRgba32f(dev.Gpu(), warpNone.Field());
					pair4RuleAux = Step5GpuDownloadRgba32f(dev.Gpu(), warpRule.SceneCameraAux());

					// Verify kSceneCamera through the real SkeletonMemo owner fill!
					Step5GpuWarpVectorEngineAdapter adapter;
					adapter.warp = &warpRule;
					adapter.era = 1;
					VpSkeleton::SkeletonMemo memo;
					memo.SetRenderThread(std::this_thread::get_id());
					Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kSceneCamera, VpSkeleton::AcquireForm::Cpu,
						VpMotion::kSceneCameraUnit,
						VpMotion::MakeSceneCameraOwnerFill([&adapter](const void*) -> VpMotion::IVectorEngine* { return &adapter; }))
						== VpSkeleton::SkeletonMemo::Registration::Registered);

					VpSceneCamera::SceneCameraRecord rec{};
					Assert::IsTrue(VpMotion::AcquireSceneCamera(memo, 5, rec),
						L"kSceneCamera product must serve valid SceneCameraRecord for active pair 4->5");
					float fdx = 0.0f, fdy = 0.0f, bdx = 0.0f, bdy = 0.0f;
					Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionForward(rec, 0.0f, 0.0f, fdx, fdy, false));
					Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionBackward(rec, 0.0f, 0.0f, bdx, bdy, false));
					Assert::AreEqual(kStep5PanDx1080, fdx, 0.35f, L"kSceneCamera forward dx accurate on pan + foreground object");
					Assert::AreEqual(kStep5PanDy1080, fdy, 0.35f, L"kSceneCamera forward dy accurate on pan + foreground object");
					Assert::AreEqual(-kStep5PanDx1080, bdx, 0.35f, L"kSceneCamera hInv backward dx accurate");
					Assert::AreEqual(-kStep5PanDy1080, bdy, 0.35f, L"kSceneCamera hInv backward dy accurate");

					// Analyze background vs moving foreground blocks on pair 4->5 (frameIndex == 3).
					const float objCx = opt.objCenterX0 + 3.0f * opt.objDx1080;
					const float objCy = opt.objCenterY0 + 3.0f * opt.objDy1080;
					int bgTotal = 0;
					int bgMark1AndOnPlane = 0;
					int bgCorrectedMatchesCam = 0;
					int objTotal = 0;
					int objMark8Count = 0;
					int objNonMark1Count = 0;
					int objKeepsObjectMotion = 0;

					for (int by = 4; by < 63; ++by)
					{
						const float py = (static_cast<float>(by) + 0.5f) * 16.0f;
						for (int bx = 4; bx < 116; ++bx)
						{
							const float px = (static_cast<float>(bx) + 0.5f) * 16.0f;
							const size_t base = (static_cast<size_t>(by) * 120u + static_cast<size_t>(bx)) * 4u;
							const float vx = pair4RuleField[base + 0u];
							const float vy = pair4RuleField[base + 1u];
							const uint32_t marks = static_cast<uint32_t>(std::lround(pair4RuleAux[base + 1u]));

							const bool insideObj = (std::fabs(px - objCx) <= opt.objHalfSize - 8.0f)
								&& (std::fabs(py - objCy) <= opt.objHalfSize - 8.0f);
							const bool farFromObj = (std::fabs(px - objCx) >= opt.objHalfSize + 48.0f)
								|| (std::fabs(py - objCy) >= opt.objHalfSize + 48.0f);

							if (farFromObj)
							{
								++bgTotal;
								if ((marks & (VpSceneCamera::kMarkKnown | VpSceneCamera::kMarkMovesWithCamera))
									== (VpSceneCamera::kMarkKnown | VpSceneCamera::kMarkMovesWithCamera))
								{
									++bgMark1AndOnPlane;
									float cdx = 0.0f, cdy = 0.0f;
									Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionForward(
										rec, px - 960.0f, py - 540.0f, cdx, cdy, false));
									if (std::hypot(vx - cdx, vy - cdy) <= 0.6f)
										++bgCorrectedMatchesCam;
								}
							}
							else if (insideObj)
							{
								++objTotal;
								if ((marks & VpSceneCamera::kMarkMovesWithCamera) != 0u)
									++objMark8Count;
								if ((marks & VpSceneCamera::kMarkKnown) == 0u)
									++objNonMark1Count;
								if (std::hypot(vx - kStep5PanDx1080, vy - kStep5PanDy1080) > 6.0f)
									++objKeepsObjectMotion;
							}
						}
					}

					Assert::IsTrue(bgTotal > 4000, L"sanity: >4000 background blocks evaluated");
					Assert::IsTrue(bgMark1AndOnPlane * 2 > bgTotal,
						L"majority of background blocks must get mark 1 (known) + mark 8 (moves with camera)");
					Assert::IsTrue(bgCorrectedMatchesCam * 10 >= bgMark1AndOnPlane * 9,
						L">=90% of mark-1+8 background blocks must match ground-truth homography within 0.6 px");

					Assert::IsTrue(objTotal >= 4, L"sanity: >=4 interior moving foreground blocks evaluated");
					Assert::AreEqual(0, objMark8Count,
						L"moving foreground object blocks must NEVER receive kMarkMovesWithCamera (bit 8)");
					Assert::IsTrue(objNonMark1Count > 0,
						L"moving foreground object smooth-dome blocks must stay non-mark-1 (not overwritten by camera wall)");
					Assert::AreEqual(objTotal, objKeepsObjectMotion,
						L"every interior moving foreground block must keep object motion far from camera pan");
				}
			}

			// Positive control: pair 4->5 CameraRule actually altered Field().xy compared to None.
			int changedBlocks = 0;
			for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
			{
				const size_t base = static_cast<size_t>(b) * 4u;
				if (Step5GpuFloatBits(pair4RuleField[base + 0u]) != Step5GpuFloatBits(pair4NoneField[base + 0u]) ||
					Step5GpuFloatBits(pair4RuleField[base + 1u]) != Step5GpuFloatBits(pair4NoneField[base + 1u]))
				{
					++changedBlocks;
				}
			}
			Assert::IsTrue(changedBlocks > 500,
				L"positive control: pair 4->5 CameraRule must modify >500 blocks vs CorrectionMode::None");

			// Next-pair isolation (pair 5->6): raw Forward() & Backward() searches must be 0.0 ULP bit-identical
			// between CameraRule and None, proving next-pair previousSearch never reads back corrected field!
			const std::vector<float> nextFwdRule = Step5GpuDownloadRgba32f(dev.Gpu(), warpRule.Forward());
			const std::vector<float> nextFwdNone = Step5GpuDownloadRgba32f(dev.Gpu(), warpNone.Forward());
			const std::vector<float> nextBwdRule = Step5GpuDownloadRgba32f(dev.Gpu(), warpRule.Backward());
			const std::vector<float> nextBwdNone = Step5GpuDownloadRgba32f(dev.Gpu(), warpNone.Backward());
			Assert::AreEqual(0, std::memcmp(nextFwdRule.data(), nextFwdNone.data(), nextFwdRule.size() * sizeof(float)),
				L"next-pair Forward() search must be 0.0 ULP bit-identical (previousSearch never reads back corrected field)");
			Assert::AreEqual(0, std::memcmp(nextBwdRule.data(), nextBwdNone.data(), nextBwdRule.size() * sizeof(float)),
				L"next-pair Backward() search must be 0.0 ULP bit-identical (previousSearch never reads back corrected field)");
		}

		// [P0-3] (GpuHardware):
		// Runs the shipping VpSceneCamera::SceneCameraEngine (scene_camera.hlsl, including LoadVec, LoadMatcher,
		// Tries[128], Best, Check, EndPair, Past, Meas, Write) across all 32 pairs (t = 0..31) on stored S20
		// (filmRateHz = 24.0 -> lagMax = 3) AND skil0 (filmRateHz = 30.0 -> lagMax = 4) on NVIDIA D3D11_1 hardware.
		// Asserts strict memcmp == 0 byte-equality against cam.raw[0..8] and outv.raw on all 15 even pairs t = 2..30,
		// untouched non-mark-1 match.raw.xy and row 68, exact bits 4 (kMarkTrustHint) and 8 (kMarkMovesWithCamera)
		// across all 15 * 8040 blocks per clip, non-vacuous counts of bits 1/2/4/8, and wrong-lagMax negative control.
		BEGIN_TEST_METHOD_ATTRIBUTE(P0_3_ShippingEngineFull32PairByteEqualityS20AndSkil0PlusMarks4And8)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P0_3_ShippingEngineFull32PairByteEqualityS20AndSkil0PlusMarks4And8)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuNvidiaDevice nvDev;
			if (!nvDev.CreateOrSkip("P0_3_ShippingEngineFull32PairByteEqualityS20AndSkil0PlusMarks4And8"))
				return;
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuReferenceClipData s20 = Step5GpuLoadReferenceClip("S20");
			const Step5GpuReferenceClipData skil0 = Step5GpuLoadReferenceClip("skil0");
			Assert::AreEqual(3, VpSceneCamera::ComputeLagMax(24.0), L"S20 24.0 Hz must map to lagMax == 3");
			Assert::AreEqual(4, VpSceneCamera::ComputeLagMax(30.0), L"skil0 30.0 Hz must map to lagMax == 4");

			// Create reusable 240x135 DXGI_FORMAT_R16G16_SINT D3D11 textures so shipping LoadVec CS is exercised directly on GPU.
			ComPtr<ID3D11DeviceContext> ctx;
			nvDev.D3dDevice()->GetImmediateContext(&ctx);
			Assert::IsNotNull(ctx.Get());

			D3D11_TEXTURE2D_DESC nvDesc{};
			nvDesc.Width = static_cast<UINT>(VpSceneCamera::kNvofCols);
			nvDesc.Height = static_cast<UINT>(VpSceneCamera::kNvofRows);
			nvDesc.MipLevels = 1u;
			nvDesc.ArraySize = 1u;
			nvDesc.Format = DXGI_FORMAT_R16G16_SINT;
			nvDesc.SampleDesc.Count = 1u;
			nvDesc.Usage = D3D11_USAGE_DEFAULT;
			nvDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			ComPtr<ID3D11Texture2D> nvofFwdTex;
			ComPtr<ID3D11Texture2D> nvofBwdTex;
			Assert::IsTrue(SUCCEEDED(nvDev.D3dDevice()->CreateTexture2D(&nvDesc, nullptr, &nvofFwdTex)),
				L"CreateTexture2D(nvofFwdTex R16G16_SINT) failed");
			Assert::IsTrue(SUCCEEDED(nvDev.D3dDevice()->CreateTexture2D(&nvDesc, nullptr, &nvofBwdTex)),
				L"CreateTexture2D(nvofBwdTex R16G16_SINT) failed");

			VpSceneCamera::SceneCameraEngine engine(nvDev.Gpu());

			auto verifyFull32PairClip = [&](const Step5GpuReferenceClipData& clip, double filmRateHz, uint64_t era, bool useGpuNvofTex) {
				std::vector<std::shared_ptr<std::vector<uint8_t>>> halfFrames(static_cast<size_t>(kStep5RefClipHalfFrames)); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
				for (int f = 0; f < kStep5RefClipHalfFrames; ++f)
				{
					const uint8_t* src = clip.HalfFrame(f); // PRECISION-OK NVOF-8BIT: 960x540 half-luma reference pointer
					halfFrames[static_cast<size_t>(f)] = std::make_shared<std::vector<uint8_t>>(src, src + kStep5HalfFrameBytes); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
				}

				const uint64_t dropsBefore = engine.ReadbackDropCount();
				int evenPairsVerified = 0;
				uint64_t totalBit1 = 0;
				uint64_t totalBit2 = 0;
				uint64_t totalBit4 = 0;
				uint64_t totalBit8 = 0;

				std::vector<float> fieldIn(120u * 68u * 4u, 0.0f);
				for (int t = 0; t < kStep5RefClipPairs; ++t)
				{
					const auto flow = Step5GpuMakeFlowFromReferencePair(clip, t, halfFrames);
					const float* matchPair = clip.MatchPair(t);

					for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
					{
						const size_t base = static_cast<size_t>(b) * 4u;
						fieldIn[base + 0u] = matchPair[base + 0u];
						fieldIn[base + 1u] = matchPair[base + 1u];
						fieldIn[base + 2u] = 0.75f + 0.001f * static_cast<float>(b % 97);
						fieldIn[base + 3u] = 1.25f + 0.001f * static_cast<float>(b % 89);
					}
					for (int x = 0; x < VpSceneCamera::kBlockCols; ++x)
					{
						const size_t row68Base = (67u * 120u + static_cast<size_t>(x)) * 4u;
						fieldIn[row68Base + 0u] = -77.5f + static_cast<float>(x);
						fieldIn[row68Base + 1u] = 42.25f - static_cast<float>(x);
						fieldIn[row68Base + 2u] = 0.5f;
						fieldIn[row68Base + 3u] = 3.5f;
					}

					const uint64_t fromSeq = static_cast<uint64_t>(t + 1);
					const uint64_t toSeq = static_cast<uint64_t>(t + 2);
					VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						nvDev.Gpu(), fromSeq, toSeq, era, flow.get(), filmRateHz);
					if (useGpuNvofTex)
					{
						const UINT rowPitch = static_cast<UINT>(VpSceneCamera::kNvofCols * 2 * sizeof(int16_t));
						ctx->UpdateSubresource(nvofFwdTex.Get(), 0, nullptr, flow->forward.data(), rowPitch, 0);
						ctx->UpdateSubresource(nvofBwdTex.Get(), 0, nullptr, flow->backward.data(), rowPitch, 0);
						in.nvofFwdTex = nvofFwdTex.Get();
						in.nvofBwdTex = nvofBwdTex.Get();
					}

					Assert::IsTrue(engine.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu,
						L"every reference pair t=0..31 must prepare RunGpu");
					Step5GpuUploadRgba32f(nvDev.Gpu(), engine.FieldInTex(), fieldIn);
					pl_gpu_flush(nvDev.Gpu());
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(engine.ExecutePreparedPair(in, out), L"ExecutePreparedPair failed on reference clip");
					Assert::IsTrue(out.auxValid, L"auxValid must be true on every executed pair");

					// Drain readback each pair so all 32 pairs complete with ReadbackDropCount() == 0.
					engine.FlushReadbacksForTest();
					Assert::AreEqual(dropsBefore, engine.ReadbackDropCount(), L"ReadbackDropCount must remain 0");
					Assert::AreEqual(uint64_t(0), engine.ReadbackErrorCount(), L"ReadbackErrorCount must be 0");
					Assert::AreEqual(uint64_t(0), engine.ExecuteFailureCount(), L"ExecuteFailureCount must be 0");

					if (t < 2)
					{
						Assert::IsFalse(out.fieldModified, L"warmup pairs t=0,1 must leave fieldModified == false");
						VpSceneCamera::SceneCameraRecord warmRec{};
						Assert::IsFalse(engine.RecordOf(toSeq, era, warmRec), L"warmup pairs t=0,1 must publish no record");
						continue;
					}

					if ((t & 1) != 0)
						continue; // Spec Section 9 Test 1 verifies the 15 stored even pairs t = 2, 4, ..., 30

					++evenPairsVerified;
					Assert::IsTrue(out.fieldModified, L"active even pair t=2..30 must modify field under CameraRule");
					VpSceneCamera::SceneCameraRecord rec{};
					Assert::IsTrue(engine.RecordOf(toSeq, era, rec) && rec.valid,
						L"SceneCameraEngine must publish valid record for every even pair t=2..30");
					Assert::AreEqual(VpSceneCamera::kBlockCount, rec.activeBlocks, L"full-frame activeBlocks == 8040");

					const float* expectedCam = clip.ExpectedCamPair(t);
					if (std::memcmp(rec.h, expectedCam, 9u * sizeof(float)) != 0)
					{
						int firstIdx = 0;
						for (int i = 0; i < 9; ++i)
						{
							if (Step5GpuFloatBits(rec.h[i]) != Step5GpuFloatBits(expectedCam[i]))
							{
								firstIdx = i;
								break;
							}
						}
						char msg[320] = {};
						std::snprintf(msg, sizeof(msg),
							"[P0-3] CAM BYTE MISMATCH clip=%s pair=%d idx=%d: got=%.9g (0x%08X) exp=%.9g (0x%08X)",
							clip.name.c_str(), t, firstIdx,
							rec.h[firstIdx], Step5GpuFloatBits(rec.h[firstIdx]),
							expectedCam[firstIdx], Step5GpuFloatBits(expectedCam[firstIdx]));
						Assert::Fail(Step5GpuToWide(msg).c_str());
					}

					const std::vector<float> fieldOut = Step5GpuDownloadRgba32f(nvDev.Gpu(), engine.FieldOutTex());
					const std::vector<float> auxOut = Step5GpuDownloadRgba32f(nvDev.Gpu(), engine.AuxTex());
					const float* expectedOutv = clip.ExpectedOutvPair(t);

					int pairBit1 = 0;
					int pairBit8 = 0;
					for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
					{
						const size_t base = static_cast<size_t>(b) * 4u;
						if (Step5GpuFloatBits(fieldOut[base + 0u]) != Step5GpuFloatBits(expectedOutv[base + 0u]) ||
							Step5GpuFloatBits(fieldOut[base + 1u]) != Step5GpuFloatBits(expectedOutv[base + 1u]) ||
							Step5GpuFloatBits(auxOut[base + 0u]) != Step5GpuFloatBits(expectedOutv[base + 2u]))
						{
							char msg[384] = {};
							std::snprintf(msg, sizeof(msg),
								"[P0-3] OUTV BYTE MISMATCH clip=%s pair=%d block=%d: got=(0x%08X,0x%08X,err=0x%08X) exp=(0x%08X,0x%08X,err=0x%08X)",
								clip.name.c_str(), t, b,
								Step5GpuFloatBits(fieldOut[base + 0u]),
								Step5GpuFloatBits(fieldOut[base + 1u]),
								Step5GpuFloatBits(auxOut[base + 0u]),
								Step5GpuFloatBits(expectedOutv[base + 0u]),
								Step5GpuFloatBits(expectedOutv[base + 1u]),
								Step5GpuFloatBits(expectedOutv[base + 2u]));
							Assert::Fail(Step5GpuToWide(msg).c_str());
						}

						// .z and .w sentinels must stay 0.0 ULP untouched under TrustOption::A_KeepMatcher.
						Assert::AreEqual(Step5GpuFloatBits(fieldIn[base + 2u]), Step5GpuFloatBits(fieldOut[base + 2u]),
							L"FieldOut.z sentinel must stay 0.0 ULP untouched");
						Assert::AreEqual(Step5GpuFloatBits(fieldIn[base + 3u]), Step5GpuFloatBits(fieldOut[base + 3u]),
							L"FieldOut.w sentinel must stay 0.0 ULP untouched");
						Assert::AreEqual(0.0f, auxOut[base + 2u], 0.0f, L"AuxOut.b reserved thingId must be 0.0");
						Assert::AreEqual(0.0f, auxOut[base + 3u], 0.0f, L"AuxOut.a reserved repairedMask must be 0.0");

						const float err = auxOut[base + 0u];
						const uint32_t marks = static_cast<uint32_t>(std::lround(auxOut[base + 1u]));
						const uint32_t expLow = static_cast<uint32_t>(std::lround(expectedOutv[base + 3u]));
						Assert::AreEqual(0u, marks & ~0xFu, L"AuxOut.g marks must only use bits 1|2|4|8");
						Assert::AreEqual(expLow, marks & 3u, L"AuxOut.g low bits 1|2 must match outv.raw.w exactly");

						const bool known = (marks & VpSceneCamera::kMarkKnown) != 0u;
						const bool planeBetter = (marks & VpSceneCamera::kMarkPlaneBetter) != 0u;
						const bool trustHint = (marks & VpSceneCamera::kMarkTrustHint) != 0u;
						const bool movesWithCam = (marks & VpSceneCamera::kMarkMovesWithCamera) != 0u;

						if (!known)
						{
							Assert::AreEqual(Step5GpuFloatBits(matchPair[base + 0u]), Step5GpuFloatBits(fieldOut[base + 0u]),
								L"non-mark-1 block must keep match.raw.x 0.0 ULP untouched");
							Assert::AreEqual(Step5GpuFloatBits(matchPair[base + 1u]), Step5GpuFloatBits(fieldOut[base + 1u]),
								L"non-mark-1 block must keep match.raw.y 0.0 ULP untouched");
						}

						// Exact bit 4 (kMarkTrustHint) verification: known && err <= 0.3f.
						Assert::AreEqual(known && (err <= 0.3f), trustHint,
							L"kMarkTrustHint (bit 4) must hold iff (known && err <= 0.3f)");

						// Exact bit 8 (kMarkMovesWithCamera) verification: known && length(out.xy - camV) <= 1.0f.
						if (!known)
						{
							Assert::IsFalse(movesWithCam, L"non-mark-1 block must never set kMarkMovesWithCamera (bit 8)");
						}
						else
						{
							const int bx = b % VpSceneCamera::kBlockCols;
							const int by = b / VpSceneCamera::kBlockCols;
							const float cx = (static_cast<float>(bx) + 0.5f) * 16.0f - 0.5f * static_cast<float>(VpSceneCamera::kRefWidth);
							const float cy = (static_cast<float>(by) + 0.5f) * 16.0f - 0.5f * static_cast<float>(VpSceneCamera::kRefHeight);
							const float w = rec.h[6] * cx + rec.h[7] * cy + rec.h[8];
							Assert::IsTrue(std::fabs(w) > 1e-30f, L"valid reference homography w > 0");
							const float camVx = (rec.h[0] * cx + rec.h[1] * cy + rec.h[2]) / w - cx;
							const float camVy = (rec.h[3] * cx + rec.h[4] * cy + rec.h[5]) / w - cy;
							const float dx = fieldOut[base + 0u] - camVx;
							const float dy = fieldOut[base + 1u] - camVy;
							const float dist = std::sqrt(dx * dx + dy * dy);
							// D3D11 Functional Spec 22.10.5 allows 1.0 ULP on GPU sqrt; outside 2e-6 boundary check exact <= 1.0f.
							if (std::fabs(dist - 1.0f) > 2e-6f)
							{
								Assert::AreEqual(dist <= 1.0f, movesWithCam,
									L"kMarkMovesWithCamera (bit 8) must hold iff known && length(out.xy - camV) <= 1.0f");
							}
						}

						if (known) { ++pairBit1; ++totalBit1; }
						if (planeBetter) ++totalBit2;
						if (trustHint) ++totalBit4;
						if (movesWithCam) { ++pairBit8; ++totalBit8; }
					}

					// Cross-check shader SummaryOut atomic totals against AuxOut bit 1 & bit 8 counts on every pair!
					Assert::AreEqual(static_cast<int32_t>(pairBit1), rec.replacedBlocks,
						L"rec.replacedBlocks must equal exact count of bit-1 blocks on pair");
					Assert::AreEqual(static_cast<int32_t>(pairBit8), rec.onPlaneBlocks,
						L"rec.onPlaneBlocks must equal exact count of bit-8 blocks on pair");

					// Row 68 (y == 67) strictly 0.0 ULP untouched + silent AuxOut (9.0, 0.0, 0.0, 0.0).
					for (int x = 0; x < VpSceneCamera::kBlockCols; ++x)
					{
						const size_t r68 = (67u * 120u + static_cast<size_t>(x)) * 4u;
						for (int c = 0; c < 4; ++c)
						{
							Assert::AreEqual(Step5GpuFloatBits(fieldIn[r68 + static_cast<size_t>(c)]),
								Step5GpuFloatBits(fieldOut[r68 + static_cast<size_t>(c)]),
								L"row 68 sentinel must stay 0.0 ULP untouched on every reference pair");
						}
						Assert::AreEqual(9.0f, auxOut[r68 + 0u], 0.0f, L"row 68 AuxOut.r == 9.0");
						Assert::AreEqual(0.0f, auxOut[r68 + 1u], 0.0f, L"row 68 AuxOut.g == 0.0");
						Assert::AreEqual(0.0f, auxOut[r68 + 2u], 0.0f, L"row 68 AuxOut.b == 0.0");
						Assert::AreEqual(0.0f, auxOut[r68 + 3u], 0.0f, L"row 68 AuxOut.a == 0.0");
					}
				}

				Assert::AreEqual(15, evenPairsVerified, L"all 15 even pairs t=2,4,...,30 must be verified");
				Assert::IsTrue(totalBit1 > 0u, L"non-vacuous bit 1 (kMarkKnown) count across 15 even pairs");
				Assert::IsTrue(totalBit2 > 0u, L"non-vacuous bit 2 (kMarkPlaneBetter) count across 15 even pairs");
				Assert::IsTrue(totalBit4 > 0u, L"non-vacuous bit 4 (kMarkTrustHint) count across 15 even pairs");
				Assert::IsTrue(totalBit8 > 0u, L"non-vacuous bit 8 (kMarkMovesWithCamera) count across 15 even pairs");
			};

			// 1. S20 (24.0 Hz -> lagMax = 3) via GPU LoadVec (R16G16_SINT nvofFwdTex/nvofBwdTex).
			verifyFull32PairClip(s20, 24.0, 1u, /*useGpuNvofTex=*/true);

			// 2. ForgetHistory() -> skil0 (30.0 Hz -> lagMax = 4) on the SAME SceneCameraEngine instance (CPU S10.5 conversion path,
			//    proving both LoadVec and ConvertNvofS105PairToRefPx paths + cross-clip ForgetHistory state isolation are byte-exact!).
			engine.ForgetHistory("waiting");
			verifyFull32PairClip(skil0, 30.0, 2u, /*useGpuNvofTex=*/false);

			// 3. Same-input negative control: running skil0 with wrong filmRateHz = 24.0 (lagMax = 3 instead of 4)
			//    must diverge from skil0 cam.raw and outv.raw (proving lag-4 solid gating is active in SceneCameraEngine).
			{
				VpSceneCamera::SceneCameraEngine wrongLagEng(nvDev.Gpu());
				std::vector<std::shared_ptr<std::vector<uint8_t>>> halfFrames(static_cast<size_t>(kStep5RefClipHalfFrames)); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
				for (int f = 0; f < kStep5RefClipHalfFrames; ++f)
				{
					const uint8_t* src = skil0.HalfFrame(f); // PRECISION-OK NVOF-8BIT: 960x540 half-luma reference pointer
					halfFrames[static_cast<size_t>(f)] = std::make_shared<std::vector<uint8_t>>(src, src + kStep5HalfFrameBytes); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
				}
				std::vector<float> fieldIn(120u * 68u * 4u, 0.0f);
				bool anyCamDiff = false;
				bool anyOutvDiff = false;
				for (int t = 0; t <= 10; ++t)
				{
					const auto flow = Step5GpuMakeFlowFromReferencePair(skil0, t, halfFrames);
					const float* matchPair = skil0.MatchPair(t);
					for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
					{
						fieldIn[static_cast<size_t>(b) * 4u + 0u] = matchPair[static_cast<size_t>(b) * 4u + 0u];
						fieldIn[static_cast<size_t>(b) * 4u + 1u] = matchPair[static_cast<size_t>(b) * 4u + 1u];
					}
					const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						nvDev.Gpu(), static_cast<uint64_t>(t + 1), static_cast<uint64_t>(t + 2), 3u, flow.get(), /*wrong 24p*/24.0);
					Assert::IsTrue(wrongLagEng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(nvDev.Gpu(), wrongLagEng.FieldInTex(), fieldIn);
					pl_gpu_flush(nvDev.Gpu());
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(wrongLagEng.ExecutePreparedPair(in, out));
					wrongLagEng.FlushReadbacksForTest();
					if (t >= 4 && (t & 1) == 0)
					{
						VpSceneCamera::SceneCameraRecord rec{};
						if (!wrongLagEng.RecordOf(static_cast<uint64_t>(t + 2), 3u, rec) ||
							std::memcmp(rec.h, skil0.ExpectedCamPair(t), 9u * sizeof(float)) != 0)
						{
							anyCamDiff = true;
						}
						const std::vector<float> fOut = Step5GpuDownloadRgba32f(nvDev.Gpu(), wrongLagEng.FieldOutTex());
						const float* expOutv = skil0.ExpectedOutvPair(t);
						for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
						{
							if (Step5GpuFloatBits(fOut[static_cast<size_t>(b) * 4u + 0u]) != Step5GpuFloatBits(expOutv[static_cast<size_t>(b) * 4u + 0u]))
							{
								anyOutvDiff = true;
								break;
							}
						}
					}
				}
				Assert::IsTrue(anyCamDiff && anyOutvDiff,
					L"negative control: wrong filmRateHz=24.0 (lagMax=3) on 30p skil0 must diverge on both cam.raw and outv.raw");
			}
		}

		// [P0-4] (GpuWarp):
		// Real VpMotion::VectorEngine + VpMotion::EstimateState (BindMatcher) + real Dejudder::MotionWarp +
		// real VpSkeleton::SkeletonMemo (TryRegisterSceneCameraFill + AcquireSceneCamera) + real FallbackStatus::Registry:
		//   1. Serves accurate SceneCameraRecord via both VectorEngine::SceneCameraOf and AcquireSceneCamera.
		//   2. Withdraws late cut through real MotionValidity::State::ConfirmedCutReader -> SweepSceneCameraLateCuts
		//      (with pre-cut survival negative control and permanent withdrawal proof).
		//   3. Verifies live FallbackCatalog "camera_model" engage (FL 11_0) and release on toggle-off, Original,
		//      and ReleaseDejudder, plus empty "Camera:" status text when off.
		//   4. Pins 4K lowRes=all live toggle-off (fb9f3a203): kUserCameraModel VRAM drops to exact 0 bytes and
		//      SceneCameraAux() becomes nullptr when sceneCamera is toggled false while lowRes=all stays on.
		BEGIN_TEST_METHOD_ATTRIBUTE(P0_4_RealVectorEngineLiveMatcherSkeletonMemoFallbacksAnd4KToggleOffVramZero)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P0_4_RealVectorEngineLiveMatcherSkeletonMemoFallbacksAnd4KToggleOffVramZero)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{};
			constexpr int kFrames = 5; // Pairs 1->2, 2->3, 3->4 (active, toSeq=4), 4->5 (active, toSeq=5)
			std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames(kFrames);
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(kFrames); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < kFrames; ++i)
			{
				frames[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
				Assert::IsTrue(frames[static_cast<size_t>(i)]->Create(
					dev.Gpu(), 1920, 1080, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			}
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < kFrames - 1; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			// 1. Wire REAL VectorEngine + EstimateState (BindMatcher) + MotionWarp + SkeletonMemo + FallbackStatus::Registry.
			VpMotion::VectorEngine vecEngine;
			VpMotion::EstimateState<Step5GpuDummyConvertedPayload> estState(vecEngine);
			estState.dejudder = std::make_unique<Dejudder::MotionWarp>(
				dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(/*sceneCamera=*/true, /*lowResAll4K=*/false));
			FallbackStatus::Registry reg;

			VpSkeleton::SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());
			Step5GpuExternalDemandAdapter demand(&memo);
			Assert::IsTrue(VpMotion::TryRegisterSceneCameraFill(&demand,
				[&vecEngine](const void*) -> VpMotion::IVectorEngine* { return &vecEngine; }),
				L"TryRegisterSceneCameraFill on real VectorEngine must succeed");

			const uint64_t epoch = vecEngine.FieldEra();
			for (int p = 0; p < kFrames - 1; ++p)
			{
				const uint64_t fromSeq = static_cast<uint64_t>(p + 1);
				const uint64_t toSeq = static_cast<uint64_t>(p + 2);
				Assert::IsTrue(vecEngine.motionValidity.NoteKept(fromSeq) != MotionValidity::Continuity::Break);
				if (p == kFrames - 2)
					Assert::IsTrue(vecEngine.motionValidity.NoteKept(toSeq) != MotionValidity::Continuity::Break);

				estState.dejudder->SetExternalFlow(flows[static_cast<size_t>(p)]);
				estState.dejudder->SetSceneCameraMeta(epoch, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(*estState.dejudder, toSeq);
				const bool ok = vecEngine.Estimate(
					fromSeq, toSeq, /*ahead=*/false, 24.0, epoch, /*hookable=*/true, *estState.dejudder,
					[&]() {
						return estState.dejudder->Estimate(
							frames[static_cast<size_t>(p)]->planes,
							frames[static_cast<size_t>(p + 1)]->planes,
							0, false);
					},
					[&](const FallbackCatalog::Decision& d) { FallbackCatalog::Sync(reg, d); });
				Assert::IsTrue(ok, L"real VectorEngine::Estimate + MotionWarp::Estimate must succeed");
				estState.dejudderLiveFieldFrom = fromSeq;
				estState.dejudderEstimatedSequence = fromSeq;
				estState.dejudderEstimatedNextSequence = toSeq;
				estState.dejudderEstimatedEpoch = epoch;
			}
			estState.dejudder->FlushSceneCameraReadbacksForTest();

			// Verify both active pairs (toSeq = 4 and toSeq = 5) serve accurate records through VectorEngine AND SkeletonMemo.
			VpSceneCamera::SceneCameraRecord vecRec4{}, memoRec4{}, vecRec5{};
			Assert::IsTrue(vecEngine.SceneCameraOf(4, vecRec4) && vecRec4.valid,
				L"real VectorEngine::SceneCameraOf(4) must return valid record");
			Assert::IsTrue(VpMotion::AcquireSceneCamera(memo, 4, memoRec4) && memoRec4.valid,
				L"AcquireSceneCamera(memo, 4) through real EstimateState/VectorEngine must return valid record");
			Assert::AreEqual(0, std::memcmp(vecRec4.h, memoRec4.h, sizeof(vecRec4.h)),
				L"SkeletonMemo record h[9] must match VectorEngine::SceneCameraOf bit-for-bit");
			Assert::AreEqual(0, std::memcmp(vecRec4.hInv, memoRec4.hInv, sizeof(vecRec4.hInv)),
				L"SkeletonMemo record hInv[9] must match VectorEngine::SceneCameraOf bit-for-bit");
			Assert::IsTrue(vecEngine.SceneCameraOf(5, vecRec5) && vecRec5.valid,
				L"real VectorEngine::SceneCameraOf(5) must return valid record before late cut");
			float fdx = 0.0f, fdy = 0.0f;
			Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionForward(memoRec4, 0.0f, 0.0f, fdx, fdy, false));
			Assert::AreEqual(kStep5PanDx1080, fdx, 0.35f, L"real pipeline kSceneCamera dx accurate");
			Assert::AreEqual(kStep5PanDy1080, fdy, 0.35f, L"real pipeline kSceneCamera dy accurate");

			// Verify EstimateState::Live() exposes non-null cameraAux beside field.
			const VpMotion::P3FieldSet liveSet = estState.LiveFor(4, true);
			Assert::IsTrue(liveSet.valid && liveSet.cameraAux != nullptr,
				L"EstimateState::LiveFor must expose non-null cameraAux on active pair");
			Assert::AreEqual(16, liveSet.auxCellSizePx);

			// 2. Late-cut withdrawal through REAL MotionValidity::State::ConfirmedCutReader -> VectorEngine::SceneCameraOf!
			{
				Step5GpuScopedConfirmedCutReader cutGuard(/*cutSeq=*/5u);
				memo.OnSeal(5u);

				VpSceneCamera::SceneCameraRecord withdrawnRec{};
				VpSkeleton::AcquireResult acqRes{};
				Assert::IsFalse(VpMotion::AcquireSceneCamera(memo, 5u, withdrawnRec, &acqRes),
					L"AcquireSceneCamera(memo, 5) must decline once MotionValidity confirms cut at seq 5");
				Assert::IsTrue(acqRes.status == VpSkeleton::AcquireStatus::Unavailable);
				Assert::IsTrue(acqRes.cause == VpSkeleton::AcquireCause::OwnerDeclined);

				Assert::IsFalse(vecEngine.SceneCameraOf(5u, withdrawnRec),
					L"VectorEngine::SceneCameraOf(5) must return false after late-cut sweep");

				// Negative control: pre-cut seq = 4 in the same era MUST survive!
				VpSceneCamera::SceneCameraRecord survivingRec4{};
				Assert::IsTrue(vecEngine.SceneCameraOf(4u, survivingRec4) && survivingRec4.valid,
					L"negative control: pre-cut record seq=4 must survive late cut at seq=5");
				Assert::AreEqual(0, std::memcmp(survivingRec4.h, vecRec4.h, sizeof(vecRec4.h)),
					L"surviving pre-cut record seq=4 h[9] must remain 0.0 ULP bit-identical");

				// On `memo` (already sealed at seq=5), Scope::Frame (keepFrames=0) refuses seq=4 (< lastSeal_) as FrameReleased:
				VpSceneCamera::SceneCameraRecord releasedMemoRec4{};
				VpSkeleton::AcquireResult releasedRes4{};
				Assert::IsFalse(VpMotion::AcquireSceneCamera(memo, 4u, releasedMemoRec4, &releasedRes4),
					L"Scope::Frame memo sealed at seq=5 must refuse older seq=4 with FrameReleased");
				Assert::IsTrue(releasedRes4.status == VpSkeleton::AcquireStatus::Unavailable);
				Assert::IsTrue(releasedRes4.cause == VpSkeleton::AcquireCause::FrameReleased);

				// On a fresh SkeletonMemo sealed at seq=4 and wired to the SAME real VectorEngine, AcquireSceneCamera(4) SUCCEEDS:
				VpSkeleton::SkeletonMemo freshMemo;
				freshMemo.SetRenderThread(std::this_thread::get_id());
				Step5GpuExternalDemandAdapter freshDemand(&freshMemo);
				Assert::IsTrue(VpMotion::TryRegisterSceneCameraFill(&freshDemand,
					[&vecEngine](const void*) -> VpMotion::IVectorEngine* { return &vecEngine; }),
					L"TryRegisterSceneCameraFill on freshMemo must succeed");
				freshMemo.OnSeal(4u);

				VpSceneCamera::SceneCameraRecord memoSurvivingRec4{};
				Assert::IsTrue(VpMotion::AcquireSceneCamera(freshMemo, 4u, memoSurvivingRec4) && memoSurvivingRec4.valid,
					L"negative control: AcquireSceneCamera(freshMemo, 4) must serve surviving pre-cut record through real VectorEngine");
				Assert::AreEqual(0, std::memcmp(memoSurvivingRec4.h, vecRec4.h, sizeof(vecRec4.h)),
					L"AcquireSceneCamera(freshMemo, 4) h[9] must match original pre-cut record 0.0 ULP");
				Assert::AreEqual(0, std::memcmp(memoSurvivingRec4.hInv, vecRec4.hInv, sizeof(vecRec4.hInv)),
					L"AcquireSceneCamera(freshMemo, 4) hInv[9] must match original pre-cut record 0.0 ULP");
			}
			// Even after restoring ConfirmedCutReader to nullptr, seq 5 stays permanently withdrawn in SceneCameraEngine!
			{
				VpSceneCamera::SceneCameraRecord postRestoreRec{};
				Assert::IsFalse(estState.dejudder->SceneCameraRecordOf(5u, epoch, postRestoreRec),
					L"SweepSceneCameraLateCuts must permanently withdraw seq=5 from SceneCameraEngine, not just filter reads");
			}

			// 3. Live production FallbackCatalog "camera_model" engage (FL 11_0) & release on toggle-off / Original / ReleaseDejudder.
			{
				Step5GpuDevice dev110;
				Assert::IsTrue(dev110.Create(true), L"FL 11_0 device creation failed");
				Assert::IsTrue(dev110.D3dDevice()->GetFeatureLevel() == D3D_FEATURE_LEVEL_11_0);

				Step5GpuFrameTextures f110A, f110B;
				Assert::IsTrue(f110A.Create(dev110.Gpu(), 1920, 1080, 1, fieldGen, opt, 0));
				Assert::IsTrue(f110B.Create(dev110.Gpu(), 1920, 1080, 2, fieldGen, opt, 1));

				Dejudder::MotionWarp warp110(dev110.log, dev110.Gpu(), Step5GpuMakeMatcherSettings(true, false));
				warp110.SetExternalFlow(flows[0]);
				warp110.SetSceneCameraMeta(1, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(warp110, 2);
				Assert::IsTrue(warp110.Estimate(f110A.planes, f110B.planes, 0, false));
				Assert::IsTrue(warp110.SceneCameraSessionDisabled(), L"FL 11_0 MotionWarp must latch SceneCameraSessionDisabled");
				Assert::IsTrue(warp110.SceneCameraSessionDisabledReason().find("11.1") != std::string::npos);

				// M-15: exercise the REAL production helper Dejudder::SyncSceneCameraHostFallback (no local lambda duplicate).
				auto syncFallbackCb = [&](const FallbackCatalog::Decision& d) { FallbackCatalog::Sync(reg, d); };

				// Engage on FL 11_0 while scene_camera_model == true on VP-V pathway.
				Dejudder::SyncSceneCameraHostFallback(/*originalPathway=*/false, /*sceneCameraModel=*/true, &warp110, syncFallbackCb);
				Assert::IsTrue(reg.Engaged("camera_model"), L"camera_model fallback must engage when session disabled");
				Assert::IsTrue(reg.Heading().find("camera_model") != std::string::npos);

				// Release on live toggle-off (scene_camera_model = false) + status text empty ("Camera:" line absent).
				warp110.SetSettings(Step5GpuMakeMatcherSettings(false, false));
				Dejudder::SyncSceneCameraHostFallback(/*originalPathway=*/false, /*sceneCameraModel=*/false, &warp110, syncFallbackCb);
				Assert::IsFalse(reg.Engaged("camera_model"), L"camera_model fallback must release on toggle-off");
				Assert::IsFalse(warp110.SceneCameraSessionDisabled(), L"ReleaseSceneCamera clears session-disabled state");
				Assert::IsTrue(warp110.SceneCameraStatusText().empty(), L"'Camera:' status text must be empty when off");
				Assert::AreEqual(std::string("Fallbacks engaged: none"), reg.Heading());

				// Re-engage, then verify Original pathway releases "camera_model" via the real production helper.
				FallbackCatalog::Sync(reg, FallbackCatalog::Engaged("camera_model", "Direct3D 11.1 required"));
				Assert::IsTrue(reg.Engaged("camera_model"));
				Dejudder::SyncSceneCameraHostFallback(/*originalPathway=*/true, /*sceneCameraModel=*/true, &warp110, syncFallbackCb);
				Assert::IsFalse(reg.Engaged("camera_model"), L"Original pathway must release camera_model fallback");

				// Re-engage, then verify ReleaseDejudder teardown (null dejudder) releases both matcher VRAM and "camera_model" fallback.
				FallbackCatalog::Sync(reg, FallbackCatalog::Engaged("camera_model", "Direct3D 11.1 required"));
				Assert::IsTrue(Step5GpuCameraModelVramBytes() > 0, L"estState.dejudder still holds 1080p camera VRAM before reset");
				estState.dejudder.reset();
				Dejudder::SyncSceneCameraHostFallback(/*originalPathway=*/false, /*sceneCameraModel=*/true, estState.dejudder.get(), syncFallbackCb);
				Assert::IsFalse(reg.Engaged("camera_model"), L"ReleaseDejudder must release camera_model fallback");
				Assert::AreEqual(uint64_t(0), Step5GpuCameraModelVramBytes(),
					L"estState.dejudder.reset() must drop kUserCameraModel VRAM to 0 bytes");
			}

			// 4. 4K lowRes=all live toggle-off regression pin (commit fb9f3a203):
			//    Outer MotionWarp at 3840x2160 with lowRes=true, lowResAll=true, sceneCamera=true -> run active pairs ->
			//    toggle sceneCamera=false while keeping lowRes=true, lowResAll=true (so inner stays alive!).
			{
				constexpr int kFrames4K = 4;
				std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames4K(kFrames4K);
				for (int i = 0; i < kFrames4K; ++i)
				{
					frames4K[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
					Assert::IsTrue(frames4K[static_cast<size_t>(i)]->Create(
						dev.Gpu(), 3840, 2160, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				}

				Dejudder::MotionWarp warp4K(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(/*sceneCamera=*/true, /*lowResAll4K=*/true));
				for (int p = 0; p < kFrames4K - 1; ++p)
				{
					warp4K.SetExternalFlow(flows[static_cast<size_t>(p)]);
					warp4K.SetSceneCameraMeta(1, 3840, 2160, true, false);
					Step5GpuBindKnownVerdict(warp4K, static_cast<uint64_t>(p + 2));
					Assert::IsTrue(warp4K.Estimate(frames4K[static_cast<size_t>(p)]->planes,
						frames4K[static_cast<size_t>(p + 1)]->planes, -1, false));
				}
				warp4K.FlushSceneCameraReadbacksForTest();
				Assert::IsTrue(Step5GpuCameraModelVramBytes() > 0,
					L"active 4K lowRes=all sceneCamera=true must declare positive kUserCameraModel VRAM");
				Assert::IsNotNull(warp4K.SceneCameraAux(), L"active 4K lowRes=all must expose 240x135 SceneCameraAux");

				// Live toggle sceneCamera -> false while keeping lowRes=true, lowResAll=true!
				warp4K.SetSettings(Step5GpuMakeMatcherSettings(/*sceneCamera=*/false, /*lowResAll4K=*/true));
				Assert::AreEqual(uint64_t(0), Step5GpuCameraModelVramBytes(),
					L"4K lowRes=all live toggle-off (fb9f3a203) must immediately drop kUserCameraModel VRAM to exact 0 bytes");
				Assert::IsNull(warp4K.SceneCameraAux(),
					L"4K lowRes=all live toggle-off must clear SceneCameraAux to nullptr");
				Assert::IsTrue(warp4K.SceneCameraStatusText().empty(),
					L"4K lowRes=all live toggle-off must clear SceneCameraStatusText");
			}
		}

		// [P1-1] (GpuWarp):
		// 3:2 pulldown (A, A, B, B, B, C, C, D, D, D, E with isRepeat = true on repeated pairs) must produce
		// 0.0 ULP (std::memcmp == 0) bit-identical h, hInv, FieldOut, and AuxOut to pure 24p (A, B, C, D, E)
		// on every active real transition pair, while the same-input negative control (isRepeat = false on repeats)
		// measurably diverges from pure 24p.
		BEGIN_TEST_METHOD_ATTRIBUTE(P1_1_ThreeTwoPulldownBitIdenticalToPure24pWithNegativeControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P1_1_ThreeTwoPulldownBitIdenticalToPure24pWithNegativeControl)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			// 5 film frames A(0), B(1), C(2), D(3), E(4) with time-varying exact-S10.5 fractional camera pan
			// so any corruption or advance of temporal memory on repeated frames alters fit & fusion immediately.
			const std::array<float, 4> stepDx = { 5.375f, 6.125f, 6.875f, 7.625f };
			const std::array<float, 4> stepDy = { -1.75f, -2.125f, -2.375f, -2.75f };
			std::array<float, 5> cumX{};
			std::array<float, 5> cumY{};
			for (size_t i = 0; i < 4; ++i)
			{
				cumX[i + 1u] = cumX[i] + stepDx[i];
				cumY[i + 1u] = cumY[i] + stepDy[i];
			}

			std::array<std::shared_ptr<std::vector<uint8_t>>, 5> filmHalfs; // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (size_t i = 0; i < 5; ++i)
				filmHalfs[i] = Step5GpuMakeHalfLumaAtShift(fieldGen, cumX[i], cumY[i]);

			std::array<std::shared_ptr<MotionAhead::Flow>, 4> realFlows;
			std::array<std::shared_ptr<MotionAhead::Flow>, 5> repeatFlows;
			for (size_t i = 0; i < 4; ++i)
				realFlows[i] = Step5GpuMakeUniformShiftFlow(stepDx[i], stepDy[i], filmHalfs[i], filmHalfs[i + 1u]);
			for (size_t i = 0; i < 5; ++i)
				repeatFlows[i] = Step5GpuMakeUniformShiftFlow(0.0f, 0.0f, filmHalfs[i], filmHalfs[i]);

			auto makeMatcherForStep = [](float dx, float dy, bool isRepeat) {
				std::vector<float> mf(120u * 68u * 4u, 0.0f);
				const float qx = isRepeat ? 0.0f : std::round(dx * 2.0f) * 0.5f;
				const float qy = isRepeat ? 0.0f : std::round(dy * 2.0f) * 0.5f;
				for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
				{
					mf[static_cast<size_t>(b) * 4u + 0u] = qx;
					mf[static_cast<size_t>(b) * 4u + 1u] = qy;
					mf[static_cast<size_t>(b) * 4u + 2u] = 1.0f;
					mf[static_cast<size_t>(b) * 4u + 3u] = 0.5f;
				}
				return mf;
			};

			// 1. Pure 24p: A->B (1->2), B->C (2->3), C->D (3->4, active), D->E (4->5, active with hasPrev=1).
			std::array<VpSceneCamera::SceneCameraRecord, 2> pureRec{};
			std::array<std::vector<float>, 2> pureField{};
			std::array<std::vector<float>, 2> pureAux{};
			{
				VpSceneCamera::SceneCameraEngine engPure(dev.Gpu());
				for (size_t p = 0; p < 4; ++p)
				{
					const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						dev.Gpu(), static_cast<uint64_t>(p + 1u), static_cast<uint64_t>(p + 2u), 1u, realFlows[p].get(), 24.0);
					Assert::IsTrue(engPure.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(dev.Gpu(), engPure.FieldInTex(), makeMatcherForStep(stepDx[p], stepDy[p], false));
					pl_gpu_flush(dev.Gpu());
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(engPure.ExecutePreparedPair(in, out));
					engPure.FlushReadbacksForTest();
					if (p >= 2u)
					{
						const size_t idx = p - 2u;
						Assert::IsTrue(out.fieldModified);
						Assert::IsTrue(engPure.RecordOf(static_cast<uint64_t>(p + 2u), 1u, pureRec[idx]) && pureRec[idx].valid);
						pureField[idx] = Step5GpuDownloadRgba32f(dev.Gpu(), engPure.FieldOutTex());
						pureAux[idx] = Step5GpuDownloadRgba32f(dev.Gpu(), engPure.AuxTex());
					}
				}
			}

			// 3:2 pulldown pair schedule for A, A, B, B, B, C, C, D, D, D, E (10 pairs: 6 repeats + 4 real transitions).
			struct PulldownStep
			{
				size_t filmIdx;   // 0..3 for transition filmIdx -> filmIdx+1, or repeated film frame 0..3
				bool isRepeat;
			};
			const std::array<PulldownStep, 10> schedule = { {
				{ 0u, true },   // A -> A (repeat)
				{ 0u, false },  // A -> B (real 0)
				{ 1u, true },   // B -> B (repeat 1)
				{ 1u, true },   // B -> B (repeat 2)
				{ 1u, false },  // B -> C (real 1)
				{ 2u, true },   // C -> C (repeat)
				{ 2u, false },  // C -> D (real 2 -> active 0)
				{ 3u, true },   // D -> D (repeat 1)
				{ 3u, true },   // D -> D (repeat 2)
				{ 3u, false },  // D -> E (real 3 -> active 1)
			} };

			// 2. 3:2 pulldown with isRepeat = true on repeated pairs: 0.0 ULP bit-identical to pure 24p!
			{
				VpSceneCamera::SceneCameraEngine engPulldown(dev.Gpu());
				for (const PulldownStep& st : schedule)
				{
					const uint64_t fromSeq = static_cast<uint64_t>(st.filmIdx + 1u);
					const uint64_t toSeq = st.isRepeat ? fromSeq : static_cast<uint64_t>(st.filmIdx + 2u);
					const MotionAhead::Flow* fl = st.isRepeat
						? repeatFlows[st.filmIdx].get()
						: realFlows[st.filmIdx].get();
					VpSceneCamera::PairInput in = Step5GpuMakePairInput(dev.Gpu(), fromSeq, toSeq, 1u, fl, 24.0);
					in.isRepeat = st.isRepeat;
					if (st.isRepeat)
					{
						Assert::IsTrue(engPulldown.PrepareForPair(in) == VpSceneCamera::PrepareResult::Silent,
							L"3:2 pulldown repeat pair (isRepeat=true) must return PrepareResult::Silent");
						// Also verify explicit (fromSeq, fromSeq + 1, isRepeat=true) form stays Silent without advancing lastToSeq.
						VpSceneCamera::PairInput nextSeqRepeat = in;
						nextSeqRepeat.toSeq = fromSeq + 1u;
						Assert::IsTrue(engPulldown.PrepareForPair(nextSeqRepeat) == VpSceneCamera::PrepareResult::Silent);
					}
					else
					{
						Assert::IsTrue(engPulldown.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu,
							L"3:2 pulldown real transition must run GPU");
						Step5GpuUploadRgba32f(dev.Gpu(), engPulldown.FieldInTex(),
							makeMatcherForStep(stepDx[st.filmIdx], stepDy[st.filmIdx], false));
						pl_gpu_flush(dev.Gpu());
						VpSceneCamera::PairOutput out{};
						Assert::IsTrue(engPulldown.ExecutePreparedPair(in, out));
						engPulldown.FlushReadbacksForTest();
						if (st.filmIdx >= 2u)
						{
							const size_t idx = st.filmIdx - 2u;
							Assert::IsTrue(out.fieldModified);
							VpSceneCamera::SceneCameraRecord pdRec{};
							Assert::IsTrue(engPulldown.RecordOf(toSeq, 1u, pdRec) && pdRec.valid);
							const std::vector<float> pdField = Step5GpuDownloadRgba32f(dev.Gpu(), engPulldown.FieldOutTex());
							const std::vector<float> pdAux = Step5GpuDownloadRgba32f(dev.Gpu(), engPulldown.AuxTex());

							Assert::AreEqual(0, std::memcmp(pureRec[idx].h, pdRec.h, sizeof(pdRec.h)),
								L"3:2 pulldown h[9] must be 0.0 ULP bit-identical to pure 24p");
							Assert::AreEqual(0, std::memcmp(pureRec[idx].hInv, pdRec.hInv, sizeof(pdRec.hInv)),
								L"3:2 pulldown hInv[9] must be 0.0 ULP bit-identical to pure 24p");
							Assert::AreEqual(0, std::memcmp(pureField[idx].data(), pdField.data(), pdField.size() * sizeof(float)),
								L"3:2 pulldown FieldOut must be 0.0 ULP bit-identical to pure 24p");
							Assert::AreEqual(0, std::memcmp(pureAux[idx].data(), pdAux.data(), pdAux.size() * sizeof(float)),
								L"3:2 pulldown AuxOut must be 0.0 ULP bit-identical to pure 24p");
						}
					}
				}
			}

			// 3. Same-input negative control: exact same 10-step 3:2 pulldown sequence fed with isRepeat = false
			//    (advancing temporal memory on zero-motion repeat pairs) MUST diverge from pure 24p!
			{
				VpSceneCamera::SceneCameraEngine engNeg(dev.Gpu());
				uint64_t seq = 1u;
				bool divergedOnActiveTransitions = false;
				for (const PulldownStep& st : schedule)
				{
					const MotionAhead::Flow* fl = st.isRepeat
						? repeatFlows[st.filmIdx].get()
						: realFlows[st.filmIdx].get();
					VpSceneCamera::PairInput in = Step5GpuMakePairInput(dev.Gpu(), seq, seq + 1u, 1u, fl, 24.0);
					in.isRepeat = false; // Negative control: fail to mark pulldown repeat!
					Assert::IsTrue(engNeg.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(dev.Gpu(), engNeg.FieldInTex(),
						makeMatcherForStep(stepDx[st.filmIdx], stepDy[st.filmIdx], st.isRepeat));
					pl_gpu_flush(dev.Gpu());
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(engNeg.ExecutePreparedPair(in, out));
					engNeg.FlushReadbacksForTest();

					if (!st.isRepeat && st.filmIdx >= 2u)
					{
						const size_t idx = st.filmIdx - 2u;
						VpSceneCamera::SceneCameraRecord negRec{};
						const bool hasRec = engNeg.RecordOf(seq + 1u, 1u, negRec) && negRec.valid;
						const std::vector<float> negField = Step5GpuDownloadRgba32f(dev.Gpu(), engNeg.FieldOutTex());
						if (!hasRec ||
							std::memcmp(pureRec[idx].h, negRec.h, sizeof(negRec.h)) != 0 ||
							std::memcmp(pureField[idx].data(), negField.data(), negField.size() * sizeof(float)) != 0)
						{
							divergedOnActiveTransitions = true;
						}
					}
					++seq;
				}
				Assert::IsTrue(divergedOnActiveTransitions,
					L"negative control: 3:2 pulldown with isRepeat=false must diverge from pure 24p");
			}
		}

		// [P1-2] (GpuWarp):
		// Matcher placement proof: with pixelTrust = true and wantGrainError = true on a sub-quarter-pel fractional
		// pan (+6.25, -2.25 in 1080p px == +3.125, -1.125 half-res px, exact midpoint between matcher 0.25 half-res
		// quarter-pel steps), raw searches Forward(), Backward(), FrameTrust(), and Occlusion(0) stay 0.0 ULP
		// bit-identical between sceneCamera=false and sceneCamera=true, while PixelMask() and GrainError() both
		// measurably change AND improve (higher mean PixelMask trust weight, lower mean GrainError().r residual).
		BEGIN_TEST_METHOD_ATTRIBUTE(P1_2_MatcherPlacementPixelMaskAndGrainErrorImproveWhileRawSearchesBitIdentical)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P1_2_MatcherPlacementPixelMaskAndGrainErrorImproveWhileRawSearchesBitIdentical)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			Step5GpuSyntheticOptions opt{};
			// Exact midpoint between matcher 0.5-source-px (0.25-half-res-px) quarter-pel grid steps:
			// 6.25 = 100 * (1/16) S10.5 (0.25 px from 6.0 and 6.5); -2.25 = -36 * (1/16) S10.5 (0.25 px from -2.0 and -2.5).
			opt.panDx1080 = 6.25f;
			opt.panDy1080 = -2.25f;

			constexpr int kFrames = 4; // 3 pairs: pair 2 (3->4) reaches lag=3 active CameraRule
			std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames(kFrames);
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(kFrames); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < kFrames; ++i)
			{
				frames[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
				Assert::IsTrue(frames[static_cast<size_t>(i)]->Create(
					dev.Gpu(), 1920, 1080, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			}
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < kFrames - 1; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			auto makePlacementSettings = [](bool sceneCamera) {
				Dejudder::Settings s = Step5GpuMakeMatcherSettings(sceneCamera, false);
				s.pixelTrust = true;
				// Derived from matchTolerance == 3.0 codes: [0.05 * 3.0, 1.5 * 3.0] = [0.15, 4.5] 8-bit luma codes,
				// placing the 0.25-source-px quantization residual (~2 codes) inside smoothstep's active (lo, hi) ramp.
				s.pixelTrustLo = 0.05f;
				s.pixelTrustHi = 1.5f;
				return s;
			};

			Dejudder::MotionWarp warpOff(dev.log, dev.Gpu(), makePlacementSettings(false));
			Dejudder::MotionWarp warpOn(dev.log, dev.Gpu(), makePlacementSettings(true));

			for (int p = 0; p < kFrames - 1; ++p)
			{
				warpOff.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warpOff.SetSceneCameraMeta(1, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(warpOff, static_cast<uint64_t>(p + 2));
				Assert::IsTrue(warpOff.Estimate(frames[static_cast<size_t>(p)]->planes,
					frames[static_cast<size_t>(p + 1)]->planes, /*occlusionSlot=*/0, /*grainError=*/true));

				warpOn.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warpOn.SetSceneCameraMeta(1, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(warpOn, static_cast<uint64_t>(p + 2));
				Assert::IsTrue(warpOn.Estimate(frames[static_cast<size_t>(p)]->planes,
					frames[static_cast<size_t>(p + 1)]->planes, /*occlusionSlot=*/0, /*grainError=*/true));
			}
			warpOn.FlushSceneCameraReadbacksForTest();

			// 1. Pre-camera passes (Forward, Backward, FrameTrust) and raw-search Occlusion(0) MUST be 0.0 ULP bit-identical!
			const std::vector<float> offFwd = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.Forward());
			const std::vector<float> onFwd = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.Forward());
			const std::vector<float> offBwd = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.Backward());
			const std::vector<float> onBwd = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.Backward());
			const std::vector<float> offTrust = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.FrameTrust());
			const std::vector<float> onTrust = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.FrameTrust());
			const std::vector<float> offOcc = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.Occlusion(0));
			const std::vector<float> onOcc = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.Occlusion(0));

			Assert::AreEqual(0, std::memcmp(offFwd.data(), onFwd.data(), offFwd.size() * sizeof(float)),
				L"Forward() raw search must stay 0.0 ULP bit-identical");
			Assert::AreEqual(0, std::memcmp(offBwd.data(), onBwd.data(), offBwd.size() * sizeof(float)),
				L"Backward() raw search must stay 0.0 ULP bit-identical");
			Assert::AreEqual(0, std::memcmp(offTrust.data(), onTrust.data(), offTrust.size() * sizeof(float)),
				L"FrameTrust() runs before RunSceneCameraStep and must stay 0.0 ULP bit-identical");
			Assert::AreEqual(0, std::memcmp(offOcc.data(), onOcc.data(), offOcc.size() * sizeof(float)),
				L"Occlusion(0) reads raw fwd/bwd searches and must stay 0.0 ULP bit-identical");

			// 2. Post-camera passes PixelMask() (960x540 R16F) and GrainError() (120x68 RGBA16F) read corrected Field()
			//    and MUST both measurably change AND improve across mark-1 corrected interior blocks!
			Assert::IsNotNull(warpOff.PixelMask(), L"warpOff.PixelMask() must be non-null when pixelTrust=true");
			Assert::IsNotNull(warpOn.PixelMask(), L"warpOn.PixelMask() must be non-null when pixelTrust=true");
			Assert::IsNotNull(warpOff.GrainError(), L"warpOff.GrainError() must be non-null when grainError=true");
			Assert::IsNotNull(warpOn.GrainError(), L"warpOn.GrainError() must be non-null when grainError=true");

			const std::vector<float> offMask = Step5GpuDownloadScalarFloat(dev.Gpu(), warpOff.PixelMask());
			const std::vector<float> onMask = Step5GpuDownloadScalarFloat(dev.Gpu(), warpOn.PixelMask());
			const std::vector<float> offGrain = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.GrainError());
			const std::vector<float> onGrain = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.GrainError());
			const std::vector<float> onAux = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.SceneCameraAux());

			Assert::AreEqual(static_cast<size_t>(960 * 540), offMask.size());
			Assert::AreEqual(offMask.size(), onMask.size());
			Assert::AreEqual(static_cast<size_t>(120 * 68 * 4), offGrain.size());
			Assert::AreEqual(offGrain.size(), onGrain.size());

			Assert::IsTrue(std::memcmp(offMask.data(), onMask.data(), offMask.size() * sizeof(float)) != 0,
				L"PixelMask() runs after RunSceneCameraStep and must measurably change when CameraRule refines Field()");
			Assert::IsTrue(std::memcmp(offGrain.data(), onGrain.data(), offGrain.size() * sizeof(float)) != 0,
				L"GrainError() runs after RunSceneCameraStep and must measurably change when CameraRule refines Field()");

			double sumGrainOff = 0.0;
			double sumGrainOn = 0.0;
			int mark1InteriorBlocks = 0;
			double sumMaskOff = 0.0;
			double sumMaskOn = 0.0;
			size_t maskPixels = 0;

			for (int by = 2; by < 65; ++by)
			{
				for (int bx = 2; bx < 118; ++bx)
				{
					const size_t base = (static_cast<size_t>(by) * 120u + static_cast<size_t>(bx)) * 4u;
					const uint32_t marks = static_cast<uint32_t>(std::lround(onAux[base + 1u]));
					if ((marks & VpSceneCamera::kMarkKnown) == 0u)
						continue;
					++mark1InteriorBlocks;
					sumGrainOff += static_cast<double>(offGrain[base + 0u]);
					sumGrainOn += static_cast<double>(onGrain[base + 0u]);

					for (int py = by * 8; py < by * 8 + 8; ++py)
					{
						for (int px = bx * 8; px < bx * 8 + 8; ++px)
						{
							const size_t pIdx = static_cast<size_t>(py) * 960u + static_cast<size_t>(px);
							sumMaskOff += static_cast<double>(offMask[pIdx]);
							sumMaskOn += static_cast<double>(onMask[pIdx]);
							++maskPixels;
						}
					}
				}
			}

			Assert::IsTrue(mark1InteriorBlocks > 2000 && maskPixels > 100000u,
				L"sanity: >2000 interior mark-1 blocks evaluated for PixelMask and GrainError improvement");
			const double meanGrainOff = sumGrainOff / static_cast<double>(mark1InteriorBlocks);
			const double meanGrainOn = sumGrainOn / static_cast<double>(mark1InteriorBlocks);
			const double meanMaskOff = sumMaskOff / static_cast<double>(maskPixels);
			const double meanMaskOn = sumMaskOn / static_cast<double>(maskPixels);

			Assert::IsTrue(meanGrainOn < meanGrainOff,
				L"GrainError().r motion-compensated residual must strictly DECREASE after CameraRule sub-pixel refinement");
			Assert::IsTrue(meanMaskOn > meanMaskOff,
				L"PixelMask() motion trust weight must strictly INCREASE after CameraRule sub-pixel refinement");
		}

		// [P1-3] (GpuWarp):
		//   A. Non-vacuous mark2AloneCount > 50 (every marks == 2 block keeps FieldOut.xy 0.0 ULP identical to MatcherIn.xy)
		//      and mark4Count > 50 (bit 4 exact iff (marks & 1) && err <= 0.3f across all 8,040 blocks).
		//   B. NaN and +Inf/-Inf injected into MatcherIn under active CorrectionMode::CameraRule: zero NaN/Inf in AuxOut,
		//      zero NaN/Inf in FieldOut on all mark-1 blocks (overwritten with finite camera vectors), and zero lateral
		//      NaN/Inf contamination on any unpoisoned block.
		//   C. Full MotionWarp::Estimate same-pair reuse under accelerating pan dx(t) = 3.0 + 1.5*t: re-estimating pair
		//      3->4 twice returns 0.0 ULP identical Field() & SceneCameraAux() and leaves temporal memory untouched so
		//      pair 4->5 matches single-estimate reference 0.0 ULP (with accelerating-pan evolution negative control).
		BEGIN_TEST_METHOD_ATTRIBUTE(P1_3_NonVacuousMark2AloneMark4NanInfUnderCameraRuleAndAcceleratingPanSamePairReuse)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P1_3_NonVacuousMark2AloneMark4NanInfUnderCameraRuleAndAcceleratingPanSamePairReuse)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;

			// Part A: Non-vacuous mark2AloneCount > 50 and mark4Count > 50.
			// Derived directly from Final (scene_camera.hlsl:346-359):
			//   - Columns [0, 54) (3,618 blocks): rich textured camera pan (+6.375, -2.25) -> solid fit, mark 1 + mark 4 (> 50).
			//   - Columns [54, 90) (2,412 blocks): rich textured foreground moving at (-8.0, +4.0) -> good==true, on==0,
			//     pulling planeShare Hs[65] to ~0.60 < PG0 (0.80) so PMH relaxation does not raise lim above PM4/PM3 (0.30).
			//   - Columns [90, 120) (2,010 blocks): flat constant luma 128 (Gs == 0 -> J.w >= MQ^2, good == false) with
			//     MatcherIn.xy = (6.25, -2.25) -> R ~ 0 -> e1 < e2 (pl == true, bit 2) while sd > 0.30 == lim (take == false),
			//     yielding > 500 interior blocks with marks == 2 (mark-2-alone) whose FieldOut.xy stays 0.0 ULP == (6.25, -2.25)!
			{
				constexpr int hw = VpSceneCamera::kHalfWidth;
				constexpr int hh = VpSceneCamera::kHalfHeight;
				std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(4); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
				for (int f = 0; f < 4; ++f)
				{
					auto buf = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(hw) * static_cast<size_t>(hh)); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
					const float t = static_cast<float>(f);
					for (int y = 0; y < hh; ++y)
					{
						const float y1080 = static_cast<float>(y) * 2.0f + 0.5f;
						uint8_t* row = buf->data() + static_cast<size_t>(y) * static_cast<size_t>(hw); // PRECISION-OK NVOF-8BIT: 960x540 half-luma row
						for (int x = 0; x < hw; ++x)
						{
							const float x1080 = static_cast<float>(x) * 2.0f + 0.5f;
							float val = 128.0f;
							if (x1080 < 54.0f * 16.0f)
								val = fieldGen.EvalBackground1080(x1080 - t * kStep5PanDx1080, y1080 - t * kStep5PanDy1080);
							else if (x1080 < 90.0f * 16.0f)
								val = fieldGen.EvalBackground1080(x1080 - t * kStep5ObjDx1080 + 400.0f, y1080 - t * kStep5ObjDy1080 + 250.0f);
							const int iv = static_cast<int>(std::lround(val));
							row[x] = static_cast<uint8_t>(iv < 0 ? 0 : (iv > 255 ? 255 : iv)); // PRECISION-OK NVOF-8BIT: 960x540 half-luma sample
						}
					}
					halfs[static_cast<size_t>(f)] = std::move(buf);
				}

				auto toS105 = [](float px1080) -> int16_t {
					return static_cast<int16_t>(std::lround(px1080 / VpSceneCamera::kNvofS105ToRefPx));
				};
				std::vector<std::shared_ptr<MotionAhead::Flow>> flows(3);
				for (int p = 0; p < 3; ++p)
				{
					auto fl = std::make_shared<MotionAhead::Flow>();
					fl->halfW = hw;
					fl->halfH = hh;
					fl->gridW = VpSceneCamera::kNvofCols;
					fl->gridH = VpSceneCamera::kNvofRows;
					fl->lumaFrom = halfs[static_cast<size_t>(p)];
					fl->lumaTo = halfs[static_cast<size_t>(p + 1)];
					fl->forward.resize(static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 2u);
					fl->backward.resize(static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 2u);
					for (int cy = 0; cy < fl->gridH; ++cy)
					{
						for (int cx = 0; cx < fl->gridW; ++cx)
						{
							const float x1080 = (static_cast<float>(cx) + 0.5f) * 8.0f;
							const bool isMov = (x1080 >= 54.0f * 16.0f && x1080 < 90.0f * 16.0f);
							const float fdx = isMov ? kStep5ObjDx1080 : kStep5PanDx1080;
							const float fdy = isMov ? kStep5ObjDy1080 : kStep5PanDy1080;
							const size_t idx = (static_cast<size_t>(cy) * static_cast<size_t>(fl->gridW) + static_cast<size_t>(cx)) * 2u;
							fl->forward[idx + 0u] = toS105(fdx);
							fl->forward[idx + 1u] = toS105(fdy);
							fl->backward[idx + 0u] = toS105(-fdx);
							fl->backward[idx + 1u] = toS105(-fdy);
						}
					}
					MotionAhead::FlowGlobals(*fl, true);
					flows[static_cast<size_t>(p)] = std::move(fl);
				}

				std::vector<float> matcherIn(120u * 68u * 4u, 0.0f);
				for (int by = 0; by < VpSceneCamera::kBlockRows; ++by)
				{
					for (int bx = 0; bx < VpSceneCamera::kBlockCols; ++bx)
					{
						const size_t base = (static_cast<size_t>(by) * 120u + static_cast<size_t>(bx)) * 4u;
						if (bx >= 54 && bx < 90)
						{
							matcherIn[base + 0u] = kStep5ObjDx1080;
							matcherIn[base + 1u] = kStep5ObjDy1080;
						}
						else
						{
							// Distinct sentinel (6.25, -2.25) != fitted pan (+6.375, -2.25) so untouched 0.0 ULP is non-trivial!
							matcherIn[base + 0u] = 6.25f;
							matcherIn[base + 1u] = -2.25f;
						}
						matcherIn[base + 2u] = 1.0f;
						matcherIn[base + 3u] = 0.5f;
					}
				}

				VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
				for (int p = 0; p < 3; ++p)
				{
					const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1u, flows[static_cast<size_t>(p)].get());
					Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcherIn);
					pl_gpu_flush(dev.Gpu());
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(eng.ExecutePreparedPair(in, out));
				}
				eng.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord rec{};
				Assert::IsTrue(eng.RecordOf(4u, 1u, rec) && rec.valid);

				const std::vector<float> fieldOut = Step5GpuDownloadRgba32f(dev.Gpu(), eng.FieldOutTex());
				const std::vector<float> auxOut = Step5GpuDownloadRgba32f(dev.Gpu(), eng.AuxTex());

				int mark2AloneCount = 0;
				int mark4Count = 0;
				for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
				{
					const size_t base = static_cast<size_t>(b) * 4u;
					const float err = auxOut[base + 0u];
					const uint32_t marks = static_cast<uint32_t>(std::lround(auxOut[base + 1u]));
					const bool hasBit1 = (marks & VpSceneCamera::kMarkKnown) != 0u;
					const bool hasBit4 = (marks & VpSceneCamera::kMarkTrustHint) != 0u;

					Assert::AreEqual(hasBit1 && (err <= 0.3f), hasBit4,
						L"bit 4 (kMarkTrustHint) must hold iff ((marks & 1) && err <= 0.3f)");
					if (hasBit4)
						++mark4Count;

					if (marks == VpSceneCamera::kMarkPlaneBetter) // mark 2 ALONE (bit 2 == 1, bit 1 == 0)
					{
						++mark2AloneCount;
						Assert::AreEqual(Step5GpuFloatBits(matcherIn[base + 0u]), Step5GpuFloatBits(fieldOut[base + 0u]),
							L"mark-2-alone block must keep FieldOut.x 0.0 ULP identical to MatcherIn.x");
						Assert::AreEqual(Step5GpuFloatBits(matcherIn[base + 1u]), Step5GpuFloatBits(fieldOut[base + 1u]),
							L"mark-2-alone block must keep FieldOut.y 0.0 ULP identical to MatcherIn.y");
					}
				}
				Assert::IsTrue(mark2AloneCount > 50,
					Step5GpuToWide("Expected non-vacuous mark2AloneCount > 50, got " + std::to_string(mark2AloneCount)).c_str());
				Assert::IsTrue(mark4Count > 50,
					Step5GpuToWide("Expected non-vacuous mark4Count > 50, got " + std::to_string(mark4Count)).c_str());
			}

			// Part B: NaN and +Inf/-Inf in MatcherIn under active CorrectionMode::CameraRule (NOT CorrectionMode::None!).
			{
				const Step5GpuSyntheticOptions optPan{};
				std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(4); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
				for (int i = 0; i < 4; ++i)
					halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, optPan, i);
				std::vector<std::shared_ptr<MotionAhead::Flow>> flows(3);
				for (int i = 0; i < 3; ++i)
					flows[static_cast<size_t>(i)] = Step5GpuMakeFlow(optPan, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]);

				const float qNan = std::numeric_limits<float>::quiet_NaN();
				const float pInf = std::numeric_limits<float>::infinity();
				const float nInf = -std::numeric_limits<float>::infinity();

				std::vector<float> poisonedMatcher(120u * 68u * 4u, 0.0f);
				std::vector<uint8_t> blockPoisoned(static_cast<size_t>(VpSceneCamera::kBlockCount), 0u); // non-pixel flag table
				for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
				{
					const size_t base = static_cast<size_t>(b) * 4u;
					if ((b % 3) == 0)
					{
						blockPoisoned[static_cast<size_t>(b)] = 1u;
						const int mode = (b / 3) % 3;
						poisonedMatcher[base + 0u] = (mode == 0) ? qNan : ((mode == 1) ? pInf : nInf);
						poisonedMatcher[base + 1u] = (mode == 0) ? nInf : ((mode == 1) ? qNan : pInf);
					}
					else
					{
						poisonedMatcher[base + 0u] = 6.25f;
						poisonedMatcher[base + 1u] = -2.25f;
					}
					poisonedMatcher[base + 2u] = 1.0f;
					poisonedMatcher[base + 3u] = 0.5f;
				}

				VpSceneCamera::SceneCameraEngine nanEng(dev.Gpu());
				Assert::IsTrue(nanEng.GetCorrectionMode() == VpSceneCamera::CorrectionMode::CameraRule);
				VpSceneCamera::PairOutput lastOut{};
				for (int p = 0; p < 3; ++p)
				{
					const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1u, flows[static_cast<size_t>(p)].get());
					Assert::IsTrue(nanEng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(dev.Gpu(), nanEng.FieldInTex(), poisonedMatcher);
					pl_gpu_flush(dev.Gpu());
					Assert::IsTrue(nanEng.ExecutePreparedPair(in, lastOut));
				}
				Assert::IsTrue(lastOut.fieldModified, L"CameraRule must be active on pair 2 with NaN/Inf MatcherIn");
				nanEng.FlushReadbacksForTest();

				VpSceneCamera::SceneCameraRecord nanRec{};
				Assert::IsTrue(nanEng.RecordOf(4u, 1u, nanRec) && nanRec.valid,
					L"NaN/Inf in MatcherIn must never corrupt camera fit record");
				for (int i = 0; i < 9; ++i)
				{
					Assert::IsTrue(std::isfinite(nanRec.h[i]) && std::isfinite(nanRec.hInv[i]),
						L"record h and hInv must remain 100% finite");
				}

				const std::vector<float> nanAux = Step5GpuDownloadRgba32f(dev.Gpu(), nanEng.AuxTex());
				const std::vector<float> nanField = Step5GpuDownloadRgba32f(dev.Gpu(), nanEng.FieldOutTex());

				// Every single float in AuxOut (all 120 * 68 * 4 = 32,640 floats) must be finite!
				for (float v : nanAux)
					Assert::IsTrue(std::isfinite(v), L"AuxOut must contain ZERO NaN/Inf anywhere under CameraRule");

				int healedPoisonedMark1 = 0;
				for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
				{
					const size_t base = static_cast<size_t>(b) * 4u;
					const uint32_t marks = static_cast<uint32_t>(std::lround(nanAux[base + 1u]));
					const bool known = (marks & VpSceneCamera::kMarkKnown) != 0u;
					if (known)
					{
						for (size_t c = 0; c < 4u; ++c)
							Assert::IsTrue(std::isfinite(nanField[base + c]),
								L"mark-1 block FieldOut must be 100% finite even when MatcherIn.xy was NaN/Inf");
						if (blockPoisoned[static_cast<size_t>(b)] != 0u)
							++healedPoisonedMark1;
					}
					else if (blockPoisoned[static_cast<size_t>(b)] == 0u)
					{
						for (size_t c = 0; c < 4u; ++c)
							Assert::IsTrue(std::isfinite(nanField[base + c]),
								L"unpoisoned block must NEVER receive lateral NaN/Inf contamination from poisoned neighbors");
					}
				}
				for (int x = 0; x < VpSceneCamera::kBlockCols; ++x)
				{
					const size_t r68 = (67u * 120u + static_cast<size_t>(x)) * 4u;
					for (size_t c = 0; c < 4u; ++c)
						Assert::IsTrue(std::isfinite(nanField[r68 + c]), L"row 68 must remain finite");
				}
				Assert::IsTrue(healedPoisonedMark1 > 1000,
					L"CameraRule must actively overwrite >1000 NaN/Inf-poisoned mark-1 blocks with finite camera vectors");
			}

			// Part C: Full MotionWarp::Estimate same-pair reuse under accelerating pan dx(t) = 3.0 + 1.5*t.
			{
				constexpr int kAccelFrames = 6; // 5 pairs t=0..4: dx = 3.0, 4.5, 6.0 (pair 3->4), 7.5 (pair 4->5), 9.0 (pair 5->6)
				std::array<float, kAccelFrames> cumX{};
				std::array<float, kAccelFrames> cumY{};
				std::array<float, kAccelFrames - 1> pairDx{};
				std::array<float, kAccelFrames - 1> pairDy{};
				for (int t = 0; t < kAccelFrames - 1; ++t)
				{
					pairDx[static_cast<size_t>(t)] = 3.0f + 1.5f * static_cast<float>(t);
					pairDy[static_cast<size_t>(t)] = -1.0f - 0.5f * static_cast<float>(t);
					cumX[static_cast<size_t>(t + 1)] = cumX[static_cast<size_t>(t)] + pairDx[static_cast<size_t>(t)];
					cumY[static_cast<size_t>(t + 1)] = cumY[static_cast<size_t>(t)] + pairDy[static_cast<size_t>(t)];
				}

				std::array<std::unique_ptr<Step5GpuFrameTextures>, kAccelFrames> frames;
				std::array<std::shared_ptr<std::vector<uint8_t>>, kAccelFrames> halfs; // PRECISION-OK NVOF-8BIT: 960x540 half-luma
				for (int i = 0; i < kAccelFrames; ++i)
				{
					frames[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
					Assert::IsTrue(Step5GpuCreateShiftedFrameTextures(
						*frames[static_cast<size_t>(i)], dev.Gpu(), 1920, 1080, static_cast<uint64_t>(i + 1),
						fieldGen, cumX[static_cast<size_t>(i)], cumY[static_cast<size_t>(i)]));
					halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLumaAtShift(
						fieldGen, cumX[static_cast<size_t>(i)], cumY[static_cast<size_t>(i)]);
				}
				std::array<std::shared_ptr<MotionAhead::Flow>, kAccelFrames - 1> flows;
				for (int t = 0; t < kAccelFrames - 1; ++t)
				{
					flows[static_cast<size_t>(t)] = Step5GpuMakeUniformShiftFlow(
						pairDx[static_cast<size_t>(t)], pairDy[static_cast<size_t>(t)],
						halfs[static_cast<size_t>(t)], halfs[static_cast<size_t>(t + 1)]);
				}

				auto estimatePair = [](Dejudder::MotionWarp& w,
					const std::shared_ptr<MotionAhead::Flow>& fl,
					const Step5GpuFrameTextures& a,
					const Step5GpuFrameTextures& b) {
					w.SetExternalFlow(fl);
					w.SetSceneCameraMeta(1u, 1920, 1080, false, false);
					Step5GpuBindKnownVerdict(w, b.planes.sequence);
					Assert::IsTrue(w.Estimate(a.planes, b.planes, 0, false));
				};

				// Single-estimate reference: 1->2, 2->3, 3->4, 4->5.
				Dejudder::MotionWarp warpRef(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true, false));
				for (int t = 0; t < 4; ++t)
					estimatePair(warpRef, flows[static_cast<size_t>(t)], *frames[static_cast<size_t>(t)], *frames[static_cast<size_t>(t + 1)]);
				warpRef.FlushSceneCameraReadbacksForTest();
				const std::vector<float> refField45 = Step5GpuDownloadRgba32f(dev.Gpu(), warpRef.Field());
				const std::vector<float> refAux45 = Step5GpuDownloadRgba32f(dev.Gpu(), warpRef.SceneCameraAux());
				VpSceneCamera::SceneCameraRecord refRec45{};
				Assert::IsTrue(warpRef.SceneCameraRecordOf(5u, 1u, refRec45) && refRec45.valid);

				// Same-pair reuse under accelerating pan: 1->2, 2->3, 3->4 ONCE, 3->4 TWICE, then 4->5!
				Dejudder::MotionWarp warpDup(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true, false));
				estimatePair(warpDup, flows[0], *frames[0], *frames[1]);
				estimatePair(warpDup, flows[1], *frames[1], *frames[2]);
				estimatePair(warpDup, flows[2], *frames[2], *frames[3]); // First 3->4
				const std::vector<float> field34First = Step5GpuDownloadRgba32f(dev.Gpu(), warpDup.Field());
				const std::vector<float> aux34First = Step5GpuDownloadRgba32f(dev.Gpu(), warpDup.SceneCameraAux());

				estimatePair(warpDup, flows[2], *frames[2], *frames[3]); // Duplicate 3->4!
				const std::vector<float> field34Second = Step5GpuDownloadRgba32f(dev.Gpu(), warpDup.Field());
				const std::vector<float> aux34Second = Step5GpuDownloadRgba32f(dev.Gpu(), warpDup.SceneCameraAux());

				Assert::AreEqual(0, std::memcmp(field34First.data(), field34Second.data(), field34First.size() * sizeof(float)),
					L"re-estimating pair 3->4 twice through MotionWarp::Estimate must yield 0.0 ULP identical Field()");
				Assert::AreEqual(0, std::memcmp(aux34First.data(), aux34Second.data(), aux34First.size() * sizeof(float)),
					L"re-estimating pair 3->4 twice through MotionWarp::Estimate must yield 0.0 ULP identical SceneCameraAux()");

				// Now estimate 4->5: must match single-estimate reference 0.0 ULP!
				estimatePair(warpDup, flows[3], *frames[3], *frames[4]);
				warpDup.FlushSceneCameraReadbacksForTest();
				const std::vector<float> dupField45 = Step5GpuDownloadRgba32f(dev.Gpu(), warpDup.Field());
				const std::vector<float> dupAux45 = Step5GpuDownloadRgba32f(dev.Gpu(), warpDup.SceneCameraAux());
				VpSceneCamera::SceneCameraRecord dupRec45{};
				Assert::IsTrue(warpDup.SceneCameraRecordOf(5u, 1u, dupRec45) && dupRec45.valid);

				Assert::AreEqual(0, std::memcmp(refField45.data(), dupField45.data(), refField45.size() * sizeof(float)),
					L"pair 4->5 Field() under accelerating pan must match single-estimate baseline 0.0 ULP");
				Assert::AreEqual(0, std::memcmp(refAux45.data(), dupAux45.data(), refAux45.size() * sizeof(float)),
					L"pair 4->5 SceneCameraAux() under accelerating pan must match single-estimate baseline 0.0 ULP");
				Assert::AreEqual(0, std::memcmp(refRec45.h, dupRec45.h, sizeof(refRec45.h)),
					L"pair 4->5 homography h[9] under accelerating pan must match single-estimate baseline 0.0 ULP");
				Assert::AreEqual(0, std::memcmp(refRec45.hInv, dupRec45.hInv, sizeof(refRec45.hInv)),
					L"pair 4->5 hInv[9] under accelerating pan must match single-estimate baseline 0.0 ULP");

				// Negative control: advancing one more accelerating pair (5->6) produces a measurably different record & field.
				estimatePair(warpRef, flows[4], *frames[4], *frames[5]);
				warpRef.FlushSceneCameraReadbacksForTest();
				VpSceneCamera::SceneCameraRecord refRec56{};
				Assert::IsTrue(warpRef.SceneCameraRecordOf(6u, 1u, refRec56) && refRec56.valid);
				Assert::IsTrue(std::memcmp(refRec45.h, refRec56.h, sizeof(refRec45.h)) != 0,
					L"negative control: accelerating pan must evolve homography across distinct pairs");
			}
		}

		// [P2-1] (GpuWarp):
		//   1. D3D11 compute state clean unbind: immediately after ExecutePreparedPair, raw ID3D11DeviceContext has
		//      CS == nullptr, SRVs[0..10] == nullptr, UAVs[0..20] == nullptr, CBs[0..1] == nullptr, Samplers[0] == nullptr.
		//   2. gpuA -> gpuB device recreate zero VRAM leak: running active pairs on gpuA, switching PairInput::gpu to
		//      distinct gpuB (triggering ReleaseResources() + re-init on gpuB), running active pairs on gpuB, and
		//      destroying SceneCameraEngine leaves kUserCameraModel VRAM at exact 0 bytes.
		BEGIN_TEST_METHOD_ATTRIBUTE(P2_1_D3D11ComputeStateCleanUnbindAndGpuSwitchZeroVramLeak)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P2_1_D3D11ComputeStateCleanUnbindAndGpuSwitchZeroVramLeak)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice devA;
			Step5GpuDevice devB;
			Assert::IsTrue(devA.Create(false), Step5GpuToWide("Failed creating devA: " + devA.adapterName).c_str());
			Assert::IsTrue(devB.Create(false), Step5GpuToWide("Failed creating devB: " + devB.adapterName).c_str());
			Assert::IsTrue(devA.Gpu() != devB.Gpu() && devA.D3dDevice() != devB.D3dDevice(),
				L"devA and devB must be two distinct D3D11_1 / libplacebo device instances");
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{};
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(4); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < 4; ++i)
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows(3);
			for (int i = 0; i < 3; ++i)
				flows[static_cast<size_t>(i)] = Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]);

			const std::vector<float> matcher120x68(120u * 68u * 4u, 0.0f);

			{
				VpSceneCamera::SceneCameraEngine engine(devA.Gpu());

				// 1. Run 3 pairs on devA (pair 2 is active FIT + CORRECTION) and inspect raw ID3D11DeviceContext immediately!
				VpSceneCamera::PairOutput outA{};
				for (int p = 0; p < 3; ++p)
				{
					const VpSceneCamera::PairInput inA = Step5GpuMakePairInput(
						devA.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1u, flows[static_cast<size_t>(p)].get());
					Assert::IsTrue(engine.PrepareForPair(inA) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(devA.Gpu(), engine.FieldInTex(), matcher120x68);
					pl_gpu_flush(devA.Gpu());
					Assert::IsTrue(engine.ExecutePreparedPair(inA, outA));
				}
				Assert::IsTrue(outA.fieldModified, L"active pair on devA must run full FIT + CORRECTION CS pipeline");

				{
					ComPtr<ID3D11DeviceContext> ctxA;
					devA.D3dDevice()->GetImmediateContext(&ctxA);
					Assert::IsNotNull(ctxA.Get());

					ID3D11ComputeShader* boundCs = nullptr;
					ctxA->CSGetShader(&boundCs, nullptr, nullptr);
					const bool csClean = (boundCs == nullptr);
					if (boundCs) boundCs->Release();

					ID3D11ShaderResourceView* boundSrvs[11] = {};
					ctxA->CSGetShaderResources(0, 11, boundSrvs);
					int dirtySrvs = 0;
					for (int i = 0; i < 11; ++i)
					{
						if (boundSrvs[i]) { ++dirtySrvs; boundSrvs[i]->Release(); }
					}

					ID3D11UnorderedAccessView* boundUavs[21] = {};
					ctxA->CSGetUnorderedAccessViews(0, 21, boundUavs);
					int dirtyUavs = 0;
					for (int i = 0; i < 21; ++i)
					{
						if (boundUavs[i]) { ++dirtyUavs; boundUavs[i]->Release(); }
					}

					ID3D11Buffer* boundCbs[2] = {};
					ctxA->CSGetConstantBuffers(0, 2, boundCbs);
					int dirtyCbs = 0;
					for (int i = 0; i < 2; ++i)
					{
						if (boundCbs[i]) { ++dirtyCbs; boundCbs[i]->Release(); }
					}

					ID3D11SamplerState* boundSamplers[1] = {};
					ctxA->CSGetSamplers(0, 1, boundSamplers);
					int dirtySamplers = 0;
					if (boundSamplers[0]) { ++dirtySamplers; boundSamplers[0]->Release(); }

					Assert::IsTrue(csClean, L"ExecutePreparedPair must unbind ComputeShader (CSGetShader == nullptr)");
					Assert::AreEqual(0, dirtySrvs, L"ExecutePreparedPair must unbind all CS SRVs 0..10");
					Assert::AreEqual(0, dirtyUavs, L"ExecutePreparedPair must unbind all CS UAVs 0..20");
					Assert::AreEqual(0, dirtyCbs, L"ExecutePreparedPair must unbind all CS ConstantBuffers 0..1");
					Assert::AreEqual(0, dirtySamplers, L"ExecutePreparedPair must unbind CS Sampler 0");
				}

				const uint64_t vramA = engine.AllocatedVramBytes();
				Assert::IsTrue(vramA > 0u, L"devA engine must allocate positive VRAM");
				Assert::AreEqual(vramA, Step5GpuCameraModelVramBytes(),
					L"kUserCameraModel held VRAM on devA must match engine.AllocatedVramBytes() exactly");
				engine.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord recA{};
				Assert::IsTrue(engine.RecordOf(4u, 1u, recA) && recA.valid, L"devA active record must be valid");

				// 2. Switch the SAME SceneCameraEngine instance from devA.Gpu() -> devB.Gpu()!
				VpSceneCamera::PairOutput outB{};
				for (int p = 0; p < 3; ++p)
				{
					const VpSceneCamera::PairInput inB = Step5GpuMakePairInput(
						devB.Gpu(), static_cast<uint64_t>(10 + p), static_cast<uint64_t>(11 + p), 2u, flows[static_cast<size_t>(p)].get());
					Assert::IsTrue(engine.PrepareForPair(inB) == VpSceneCamera::PrepareResult::RunGpu,
						L"PrepareForPair on switched devB.Gpu() must release devA resources and re-init on devB");
					Step5GpuUploadRgba32f(devB.Gpu(), engine.FieldInTex(), matcher120x68);
					pl_gpu_flush(devB.Gpu());
					Assert::IsTrue(engine.ExecutePreparedPair(inB, outB));
					if (p == 0)
						Assert::IsFalse(outB.fieldModified, L"first pair after gpuA->gpuB recreate must start with clean reset memory");
				}
				Assert::IsTrue(outB.fieldModified, L"3rd pair on recreated devB must become active");

				const uint64_t vramB = engine.AllocatedVramBytes();
				Assert::AreEqual(vramA, vramB, L"recreated devB engine must report identical single-instance VRAM footprint");
				Assert::AreEqual(vramB, Step5GpuCameraModelVramBytes(),
					L"gpuA->gpuB switch must release devA VRAM declaration before declaring devB (zero double-count/leak)");

				engine.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord recB{};
				Assert::IsTrue(engine.RecordOf(13u, 2u, recB) && recB.valid, L"devB active record must be valid");
				float dxB = 0.0f, dyB = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionForward(recB, 0.0f, 0.0f, dxB, dyB, false));
				Assert::AreEqual(kStep5PanDx1080, dxB, 0.35f, L"devB fitted pan dx accurate");
				Assert::AreEqual(kStep5PanDy1080, dyB, 0.35f, L"devB fitted pan dy accurate");
			}

			// Destroying SceneCameraEngine after gpuA -> gpuB switch must leave 0 leaked bytes in kUserCameraModel!
			Assert::AreEqual(uint64_t(0), Step5GpuCameraModelVramBytes(),
				L"destroying SceneCameraEngine after gpuA->gpuB device recreate must leave kUserCameraModel at exact 0 bytes");
		}

		// Entry #40 Must-Fix 2 + M-02 + M-09 (GpuWarp):
		//   - Case A (retry SAME pair once U7 arrives): u7Known == false keeps scene camera silent ("none: scene
		//     verdict unknown"), increments counters, and KEEPS temporal memory intact so retrying the SAME pair
		//     with u7Known == true is IMMEDIATELY active with zero warm-up reset.
		//   - Case B (M-02 permanently skipped non-repeat pair followed by next pair): skipping (4->5) with
		//     u7Known == false and advancing to (5->6) triggers discontinuity ForgetHistory("waiting") so Hold
		//     and Meas NEVER bridge across a missing displacement or stale past residuals.
		//   - Case C (M-09 late-confirmed cut on skipped !u7Known frame): SweepLateCuts scans skippedUnknownSeqs
		//     and withdraws/clears temporal state ("none: waiting after a cut") when a late cut is confirmed on
		//     the skipped frame (with a non-matching seq negative control).
		//   - Negative control: real fade clears memory so the next pair is silent.
		// Exercises BOTH direct SceneCameraEngine AND live Dejudder::MotionWarp::Estimate + SetSceneVerdictReader.
		BEGIN_TEST_METHOD_ATTRIBUTE(Entry40_MustFix2_UnknownSceneVerdictSilentKeepsMemory)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Entry40_MustFix2_UnknownSceneVerdictSilentKeepsMemory)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{};
			constexpr int kFrames = 9; // Pairs 1->2..8->9
			std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames(kFrames);
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(kFrames); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < kFrames; ++i)
			{
				frames[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
				Assert::IsTrue(frames[static_cast<size_t>(i)]->Create(
					dev.Gpu(), 1920, 1080, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			}
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < kFrames - 1; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			std::vector<float> matcher120x68(120u * 68u * 4u, 0.0f);
			for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
			{
				matcher120x68[static_cast<size_t>(b) * 4u + 0u] = 6.25f;
				matcher120x68[static_cast<size_t>(b) * 4u + 1u] = -2.25f;
				matcher120x68[static_cast<size_t>(b) * 4u + 2u] = 1.0f;
			}

			auto primeEngine3Pairs = [&](VpSceneCamera::SceneCameraEngine& eng) {
				VpSceneCamera::PairOutput out{};
				// Prime 3 consecutive pairs (1->2, 2->3, 3->4): pair 3->4 (lag 3) is active!
				for (int p = 0; p < 3; ++p)
				{
					const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1u, flows[static_cast<size_t>(p)].get());
					Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
					pl_gpu_flush(dev.Gpu());
					Assert::IsTrue(eng.ExecutePreparedPair(in, out));
				}
				Assert::IsTrue(out.fieldModified, L"precondition: pair 3->4 must be active");
				Assert::IsTrue(eng.LastPairActive(), L"precondition: LastPairActive() must be true after active pair 3->4");
			};

			// Part A1 (Case A): Direct SceneCameraEngine retry SAME pair (4->5) once U7 arrives -> immediately active!
			{
				VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
				primeEngine3Pairs(eng);

				VpSceneCamera::PairInput unknownIn = Step5GpuMakePairInput(dev.Gpu(), 4u, 5u, 1u, flows[3].get());
				unknownIn.u7Known = false;
				unknownIn.u7Cut = false;
				unknownIn.u7Fade = false;
				Assert::IsTrue(eng.PrepareForPair(unknownIn) == VpSceneCamera::PrepareResult::Silent,
					L"Case A: u7Known == false must return PrepareResult::Silent");
				Assert::IsFalse(eng.LastPairActive(), L"Case A: silent unknown-verdict pair must set LastPairActive() == false");
				Assert::AreEqual(std::string("none: scene verdict unknown"), eng.StatusText(),
					L"Case A: unknown verdict must set exact status 'none: scene verdict unknown'");
				Assert::AreEqual(uint64_t(1), eng.UnknownSceneVerdictCount(),
					L"Case A: UnknownSceneVerdictCount() must increment to 1");
				Assert::AreEqual(uint64_t(1), eng.GetSilentReasonCounts().unknownSceneVerdict,
					L"Case A: SilentReasonCounts::unknownSceneVerdict must increment to 1");

				// Retry the EXACT SAME pair (4->5) once U7 arrives (u7Known = true): temporal memory is KEPT!
				const VpSceneCamera::PairInput retrySameIn = Step5GpuMakePairInput(dev.Gpu(), 4u, 5u, 1u, flows[3].get());
				Assert::IsTrue(eng.PrepareForPair(retrySameIn) == VpSceneCamera::PrepareResult::RunGpu,
					L"Case A: retrying same pair (4->5) once u7Known==true must run GPU");
				Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
				pl_gpu_flush(dev.Gpu());
				VpSceneCamera::PairOutput out{};
				Assert::IsTrue(eng.ExecutePreparedPair(retrySameIn, out));
				Assert::IsTrue(out.fieldModified,
					L"Case A: retrying same pair (4->5) once u7Known==true must be IMMEDIATELY active (zero warm-up reset)");
				Assert::IsTrue(eng.LastPairActive(),
					L"Case A: LastPairActive() must immediately return true on retried active pair (4->5)");

				// Negative control (same input stream): real fade (u7Known=true, u7Fade=true) MUST clear memory!
				VpSceneCamera::PairInput fadeIn = Step5GpuMakePairInput(dev.Gpu(), 5u, 6u, 1u, flows[4].get());
				fadeIn.u7Known = true;
				fadeIn.u7Fade = true;
				Assert::IsTrue(eng.PrepareForPair(fadeIn) == VpSceneCamera::PrepareResult::Silent,
					L"negative control: real fade must return Silent");
				Assert::IsFalse(eng.LastPairActive());
				const VpSceneCamera::PairInput afterFadeIn = Step5GpuMakePairInput(dev.Gpu(), 6u, 7u, 1u, flows[5].get());
				Assert::IsTrue(eng.PrepareForPair(afterFadeIn) == VpSceneCamera::PrepareResult::RunGpu);
				Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
				pl_gpu_flush(dev.Gpu());
				Assert::IsTrue(eng.ExecutePreparedPair(afterFadeIn, out));
				Assert::IsFalse(out.fieldModified,
					L"negative control: real fade must CLEAR temporal memory so pair 6->7 is silent");
				Assert::IsFalse(eng.LastPairActive());
			}

			// Part A2 (Case B - M-02): Permanently skipped non-repeat (4->5) with u7Known=false followed by (5->6)
			// MUST fire discontinuity ForgetHistory("waiting") and NEVER bridge stale temporal memory!
			{
				VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
				primeEngine3Pairs(eng);

				VpSceneCamera::PairInput skippedIn = Step5GpuMakePairInput(dev.Gpu(), 4u, 5u, 1u, flows[3].get());
				skippedIn.u7Known = false;
				Assert::IsTrue(eng.PrepareForPair(skippedIn) == VpSceneCamera::PrepareResult::Silent);
				Assert::AreEqual(std::string("none: scene verdict unknown"), eng.StatusText());

				// Advance directly to (5->6) without ever running (4->5): fromSeq(5) != lastToSeq(4) -> discontinuity!
				const VpSceneCamera::PairInput nextPairIn = Step5GpuMakePairInput(dev.Gpu(), 5u, 6u, 1u, flows[4].get());
				Assert::IsTrue(eng.PrepareForPair(nextPairIn) == VpSceneCamera::PrepareResult::RunGpu,
					L"M-02: pair (5->6) after permanently skipped (4->5) starts fresh warm-up pair 1");
				Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
				pl_gpu_flush(dev.Gpu());
				VpSceneCamera::PairOutput out{};
				Assert::IsTrue(eng.ExecutePreparedPair(nextPairIn, out));
				Assert::IsFalse(out.fieldModified,
					L"M-02: pair (5->6) after permanently skipped (4->5) must NOT be active (must fire ForgetHistory)");
				Assert::IsFalse(eng.LastPairActive(),
					L"M-02: LastPairActive() must be false after discontinuity reset on (5->6)");
				Assert::AreEqual(std::string("none: waiting"), eng.StatusText(),
					L"M-02: status after permanently skipped (4->5) -> (5->6) must reset to 'none: waiting'");
			}

			// Part A3 (Case C - M-09): Late-confirmed cut on skipped !u7Known frame triggers SweepLateCuts withdrawal!
			{
				VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
				primeEngine3Pairs(eng);
				eng.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord rec4{};
				Assert::IsTrue(eng.RecordOf(4u, 1u, rec4) && rec4.valid,
					L"M-09 precondition: pair 3->4 record stored before skipped unknown frame");

				VpSceneCamera::PairInput skippedIn = Step5GpuMakePairInput(dev.Gpu(), 4u, 5u, 1u, flows[3].get());
				skippedIn.u7Known = false;
				Assert::IsTrue(eng.PrepareForPair(skippedIn) == VpSceneCamera::PrepareResult::Silent);
				Assert::AreEqual(std::string("none: scene verdict unknown"), eng.StatusText());

				// Negative control: SweepLateCuts with unrelated seq 99 leaves state & records untouched.
				eng.SweepLateCuts(1u, [](uint64_t seq) { return seq == 99u; });
				Assert::AreEqual(std::string("none: scene verdict unknown"), eng.StatusText(),
					L"M-09 negative control: unrelated late cut seq must not disturb skipped unknown state");
				Assert::IsTrue(eng.RecordOf(4u, 1u, rec4) && rec4.valid);

				// Late-confirmed cut on the skipped frame seq == 5!
				eng.SweepLateCuts(1u, [](uint64_t seq) { return seq == 5u; });
				Assert::AreEqual(std::string("none: waiting after a cut"), eng.StatusText(),
					L"M-09: SweepLateCuts on skipped !u7Known seq=5 must withdraw and set 'none: waiting after a cut'");

				// Temporal memory must truly be wiped: retrying (4->5) with u7Known=true is silent (fresh warmup pair 1)!
				const VpSceneCamera::PairInput retryAfterCut = Step5GpuMakePairInput(dev.Gpu(), 4u, 5u, 1u, flows[3].get());
				Assert::IsTrue(eng.PrepareForPair(retryAfterCut) == VpSceneCamera::PrepareResult::RunGpu);
				Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
				pl_gpu_flush(dev.Gpu());
				VpSceneCamera::PairOutput out{};
				Assert::IsTrue(eng.ExecutePreparedPair(retryAfterCut, out));
				Assert::IsFalse(out.fieldModified,
					L"M-09: pair after SweepLateCuts withdrawal on skipped frame must be silent (memory wiped)");
				Assert::IsFalse(eng.LastPairActive());
			}

			// Part B: Real Dejudder::MotionWarp::Estimate + SetSceneVerdictReader (both Case A retry & Case B M-02 skip).
			{
				Dejudder::MotionWarp warpOff(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(false));
				Dejudder::MotionWarp warpOn(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true));
				warpOff.SetSceneVerdictReader(&Step5GpuVerdictWithUnknownSeq);
				warpOn.SetSceneVerdictReader(&Step5GpuVerdictWithUnknownSeq);

				// Prime seq 2..4 (pairs 1->2..3->4) with known verdict (cut=false, fade=false).
				for (int p = 0; p < 3; ++p)
				{
					const uint64_t toSeq = static_cast<uint64_t>(p + 2);
					warpOff.SetExternalFlow(flows[static_cast<size_t>(p)]);
					warpOff.SetSceneCameraMeta(1u, 1920, 1080, false, false);
					warpOff.SetSkeletonMemo(nullptr, toSeq);
					Assert::IsTrue(warpOff.Estimate(frames[static_cast<size_t>(p)]->planes,
						frames[static_cast<size_t>(p + 1)]->planes, 0, false));

					warpOn.SetExternalFlow(flows[static_cast<size_t>(p)]);
					warpOn.SetSceneCameraMeta(1u, 1920, 1080, false, false);
					warpOn.SetSkeletonMemo(nullptr, toSeq);
					Assert::IsTrue(warpOn.Estimate(frames[static_cast<size_t>(p)]->planes,
						frames[static_cast<size_t>(p + 1)]->planes, 0, false));
				}
				warpOn.FlushSceneCameraReadbacksForTest();
				Assert::IsTrue(warpOn.SceneCameraStatusText().rfind("on,", 0) == 0,
					L"primed MotionWarp must report active 'on,' status before unknown verdict");
				const std::vector<float> offField4 = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.Field());
				const std::vector<float> onField4 = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.Field());
				Assert::IsTrue(std::memcmp(offField4.data(), onField4.data(), offField4.size() * sizeof(float)) != 0,
					L"primed MotionWarp Field() must differ from camera-off baseline");

				// Seq 5 (pair 4->5): sceneVerdictReader returns false (u7Known = false).
				{
					Step5GpuScopedUnknownVerdictSeq unknownScope(5u);
					warpOff.SetExternalFlow(flows[3]);
					warpOff.SetSceneCameraMeta(1u, 1920, 1080, false, false);
					warpOff.SetSkeletonMemo(nullptr, 5u);
					Assert::IsTrue(warpOff.Estimate(frames[3]->planes, frames[4]->planes, 0, false));

					warpOn.SetExternalFlow(flows[3]);
					warpOn.SetSceneCameraMeta(1u, 1920, 1080, false, false);
					warpOn.SetSkeletonMemo(nullptr, 5u);
					Assert::IsTrue(warpOn.Estimate(frames[3]->planes, frames[4]->planes, 0, false));
				}
				const std::vector<float> offField5u = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.Field());
				const std::vector<float> onField5u = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.Field());
				Assert::AreEqual(0, std::memcmp(offField5u.data(), onField5u.data(), offField5u.size() * sizeof(float)),
					L"unknown verdict seq 5 must leave MotionWarp Field() 0.0 ULP identical to camera-off baseline");
				Assert::IsNotNull(warpOn.SceneCameraAux(), L"silent pair after prime must still expose cleared SceneCameraAux");
				const std::vector<float> aux5 = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.SceneCameraAux());
				for (size_t i = 0; i < 120u * 68u; ++i)
				{
					Assert::AreEqual(9.0f, aux5[i * 4u + 0u], 0.0f, L"unknown-verdict Aux.r must be silent 9.0");
					Assert::AreEqual(0.0f, aux5[i * 4u + 1u], 0.0f, L"unknown-verdict Aux.g must be 0.0");
					Assert::AreEqual(0.0f, aux5[i * 4u + 2u], 0.0f, L"unknown-verdict Aux.b must be 0.0");
					Assert::AreEqual(0.0f, aux5[i * 4u + 3u], 0.0f, L"unknown-verdict Aux.a must be 0.0");
				}
				Assert::AreEqual(std::string("none: scene verdict unknown"), warpOn.SceneCameraStatusText(),
					L"MotionWarp status must report 'none: scene verdict unknown'");
				Assert::AreEqual(uint64_t(1), warpOn.SceneCameraUnknownSceneVerdictCount(),
					L"MotionWarp unknown-verdict counter must equal 1");

				// Case A on live MotionWarp: retry SAME pair 4->5 once U7 arrives -> immediately active, zero warm-up penalty!
				warpOff.SetExternalFlow(flows[3]);
				warpOff.SetSceneCameraMeta(1u, 1920, 1080, false, false);
				warpOff.SetSkeletonMemo(nullptr, 5u);
				Assert::IsTrue(warpOff.Estimate(frames[3]->planes, frames[4]->planes, 0, false));

				warpOn.SetExternalFlow(flows[3]);
				warpOn.SetSceneCameraMeta(1u, 1920, 1080, false, false);
				warpOn.SetSkeletonMemo(nullptr, 5u);
				Assert::IsTrue(warpOn.Estimate(frames[3]->planes, frames[4]->planes, 0, false));
				warpOn.FlushSceneCameraReadbacksForTest();

				const std::vector<float> offField5r = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.Field());
				const std::vector<float> onField5r = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.Field());
				Assert::IsTrue(std::memcmp(offField5r.data(), onField5r.data(), offField5r.size() * sizeof(float)) != 0,
					L"Case A MotionWarp: retrying same pair 4->5 once U7 arrives must immediately modify Field()");
				VpSceneCamera::SceneCameraRecord rec5{};
				Assert::IsTrue(warpOn.SceneCameraRecordOf(5u, 1u, rec5) && rec5.valid,
					L"Case A MotionWarp: retrying same pair 4->5 must publish valid SceneCameraRecord (zero warm-up penalty)");
				Assert::IsTrue(warpOn.SceneCameraStatusText().rfind("on,", 0) == 0,
					L"Case A MotionWarp: retried pair 4->5 status must immediately return to active 'on,'");

				// Case B (M-02) on live MotionWarp: permanently skip pair 5->6 (u7Known=false), then advance to pair 6->7 ->
				// MUST trigger discontinuity ForgetHistory("waiting") so pair 6->7 is silent (never bridges stale state)!
				{
					Step5GpuScopedUnknownVerdictSeq unknownScope6(6u);
					warpOn.SetExternalFlow(flows[4]);
					warpOn.SetSceneCameraMeta(1u, 1920, 1080, false, false);
					warpOn.SetSkeletonMemo(nullptr, 6u);
					Assert::IsTrue(warpOn.Estimate(frames[4]->planes, frames[5]->planes, 0, false));
				}
				Assert::AreEqual(std::string("none: scene verdict unknown"), warpOn.SceneCameraStatusText());

				warpOff.SetExternalFlow(flows[5]);
				warpOff.SetSceneCameraMeta(1u, 1920, 1080, false, false);
				warpOff.SetSkeletonMemo(nullptr, 7u);
				Assert::IsTrue(warpOff.Estimate(frames[5]->planes, frames[6]->planes, 0, false));

				warpOn.SetExternalFlow(flows[5]);
				warpOn.SetSceneCameraMeta(1u, 1920, 1080, false, false);
				warpOn.SetSkeletonMemo(nullptr, 7u);
				Assert::IsTrue(warpOn.Estimate(frames[5]->planes, frames[6]->planes, 0, false));
				warpOn.FlushSceneCameraReadbacksForTest();

				const std::vector<float> offField7 = Step5GpuDownloadRgba32f(dev.Gpu(), warpOff.Field());
				const std::vector<float> onField7 = Step5GpuDownloadRgba32f(dev.Gpu(), warpOn.Field());
				Assert::AreEqual(0, std::memcmp(offField7.data(), onField7.data(), offField7.size() * sizeof(float)),
					L"M-02 MotionWarp: pair 6->7 after permanently skipped 5->6 must be silent (0.0 ULP equal to camera-off)");
				VpSceneCamera::SceneCameraRecord rec7{};
				Assert::IsFalse(warpOn.SceneCameraRecordOf(7u, 1u, rec7),
					L"M-02 MotionWarp: pair 6->7 after permanently skipped 5->6 must NOT publish active camera record");
				Assert::AreEqual(std::string("none: waiting"), warpOn.SceneCameraStatusText(),
					L"M-02 MotionWarp: pair 6->7 after permanently skipped 5->6 must reset status to 'none: waiting'");
			}
		}

		// Entry #40 Should-Fix 3 & 4 (GpuWarp):
		//   A. Disk pl_cache serialize/reload + off-draw-thread PrebuildSceneCameraDeviceResources adoption
		//      at startup AND after camera off -> on toggle (0 shaders / 0 bytes created on draw thread),
		//      logging exact maxInitStepMs and maxTotalStepMs.
		//   B. Bounded spread-init fallback when prebuild is not staged (<= 4 shaders per step, never ~27 MB
		//      in one call, completes in 10..32 steps, Shutdown() releases kUserCameraModel to 0 bytes).
		//   C. In-flight prebuild hold (stays Silent "none: warming up" with 0 shaders / 0 bytes created).
		BEGIN_TEST_METHOD_ATTRIBUTE(Entry40_ShouldFix3And4_PrebuildAdoptionSpreadFallbackAndOffOnTiming)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Entry40_ShouldFix3And4_PrebuildAdoptionSpreadFallbackAndOffOnTiming)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuScopedPrebuildCleanup prebuildCleanup(dev.D3dDevice());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{};
			constexpr int kFrames = 5;
			std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames(kFrames);
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(kFrames); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < kFrames; ++i)
			{
				frames[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
				Assert::IsTrue(frames[static_cast<size_t>(i)]->Create(
					dev.Gpu(), 1920, 1080, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			}
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < kFrames - 1; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			// Part A: Disk pl_cache load + background prebuild adoption at start AND after off -> on.
			{
				std::vector<uint8_t> plCacheBlob;
				Assert::IsTrue(VpSceneCamera::SerializeSceneCameraShadersToPlCacheBlob(plCacheBlob) && !plCacheBlob.empty(),
					L"SerializeSceneCameraShadersToPlCacheBlob must produce non-empty blob");

				VpSceneCamera::ResetSceneCameraShaderCacheForTest();
				Assert::IsFalse(VpSceneCamera::AreSceneCameraShadersReady(),
					L"ResetSceneCameraShaderCacheForTest must clear shader readiness before pl_cache reload");

				Step5GpuPlCacheGuard cacheGuard;
				pl_cache_params cp = pl_cache_default_params;
				cp.max_object_size = VpWarmCacheMarker::kPlCacheObjectCapBytes;
				cp.max_total_size = VpWarmCacheMarker::kPlCacheTotalCapBytes;
				cacheGuard.cache = pl_cache_create(&cp);
				Assert::IsNotNull(cacheGuard.cache, L"pl_cache_create failed");
				Assert::IsTrue(pl_cache_load(cacheGuard.cache, plCacheBlob.data(), plCacheBlob.size()) >= 0,
					L"pl_cache_load must restore serialized VPVSCAM1 blob");
				Assert::IsTrue(VpSceneCamera::HasSceneCameraShadersInPlCache(cacheGuard.cache),
					L"HasSceneCameraShadersInPlCache must detect reloaded VPVSCAM1 entry");
				std::string loadErr;
				Assert::IsTrue(VpSceneCamera::TryLoadSceneCameraShadersFromPlCache(cacheGuard.cache, &loadErr),
					Step5GpuToWide("TryLoadSceneCameraShadersFromPlCache failed: " + loadErr).c_str());
				Assert::IsTrue(VpSceneCamera::AreSceneCameraShadersReady(),
					L"AreSceneCameraShadersReady() must be true immediately after pl_cache load");

				auto prebuildOnWorker = [&]() {
					bool ok = false;
					std::string err;
					std::thread worker([&]() {
						ok = VpSceneCamera::PrebuildSceneCameraDeviceResources(dev.D3dDevice(), &err);
					});
					worker.join();
					Assert::IsTrue(ok, Step5GpuToWide("PrebuildSceneCameraDeviceResources failed: " + err).c_str());
					Assert::IsTrue(VpSceneCamera::HasPrebuiltSceneCameraDeviceResources(dev.D3dDevice()),
						L"staged prebuilt resources must be present after worker finishes");
					Assert::IsTrue(Step5GpuCameraModelVramBytes() > 0u,
						L"kUserCameraModel VRAM must be positive while prebuilt bundle is staged");
				};

				// Start adoption.
				prebuildOnWorker();
				Dejudder::Settings s = Step5GpuMakeMatcherSettings(true, false);
				Dejudder::MotionWarp warp(dev.log, dev.Gpu(), s);
				warp.SetSceneCameraDeferInit(true);
				warp.SetExternalFlow(flows[0]);
				warp.SetSceneCameraMeta(1u, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(warp, 2u);
				Assert::IsTrue(warp.Estimate(frames[0]->planes, frames[1]->planes, 0, false));

				const VpSceneCamera::TimingTelemetry tStart = warp.SceneCameraTimingTelemetry();
				Assert::AreEqual(uint64_t(1), tStart.prebuiltAdoptions,
					L"startup pair must adopt staged prebuilt bundle");
				Assert::AreEqual(uint64_t(0), tStart.shadersCreatedOnDrawThread,
					L"startup adoption must create 0 shaders on draw thread");
				Assert::AreEqual(uint64_t(0), tStart.bytesCreatedOnDrawThread,
					L"startup adoption must allocate 0 bytes on draw thread");
				Assert::IsFalse(VpSceneCamera::HasPrebuiltSceneCameraDeviceResources(dev.D3dDevice()),
					L"prebuilt bundle must be consumed cleanly on adopt");
				{
					char msg[192] = {};
					std::snprintf(msg, sizeof(msg),
						"[Entry40 SF3/4] Start prebuild adopt: maxInitStepMs=%.3f maxTotalStepMs=%.3f\n",
						tStart.maxInitStepMs, tStart.maxTotalStepMs);
					Logger::WriteMessage(msg);
				}

				// Off -> verify kUserCameraModel drops to exact 0 bytes.
				s.sceneCamera = false;
				warp.SetSettings(s);
				Assert::AreEqual(uint64_t(0), Step5GpuCameraModelVramBytes(),
					L"toggling camera OFF must drop kUserCameraModel VRAM to exact 0 bytes");

				// Off -> On adoption.
				prebuildOnWorker();
				s.sceneCamera = true;
				warp.SetSettings(s);
				warp.SetExternalFlow(flows[1]);
				warp.SetSceneCameraMeta(1u, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(warp, 3u);
				Assert::IsTrue(warp.Estimate(frames[1]->planes, frames[2]->planes, 0, false));

				const VpSceneCamera::TimingTelemetry tReEnable = warp.SceneCameraTimingTelemetry();
				Assert::AreEqual(uint64_t(1), tReEnable.prebuiltAdoptions,
					L"off->on re-enable must adopt staged prebuilt bundle");
				Assert::AreEqual(uint64_t(0), tReEnable.shadersCreatedOnDrawThread,
					L"off->on adoption must create 0 shaders on draw thread");
				Assert::AreEqual(uint64_t(0), tReEnable.bytesCreatedOnDrawThread,
					L"off->on adoption must allocate 0 bytes on draw thread");
				Assert::IsFalse(VpSceneCamera::HasPrebuiltSceneCameraDeviceResources(dev.D3dDevice()),
					L"off->on prebuilt bundle must be consumed cleanly on adopt");
				{
					char msg[192] = {};
					std::snprintf(msg, sizeof(msg),
						"[Entry40 SF3/4] Off->On prebuild adopt: maxInitStepMs=%.3f maxTotalStepMs=%.3f\n",
						tReEnable.maxInitStepMs, tReEnable.maxTotalStepMs);
					Logger::WriteMessage(msg);
				}
			}

			// Part B: Bounded spread-init fallback when prebuild is NOT staged.
			{
				VpSceneCamera::ReleasePrebuiltSceneCameraDeviceResources(dev.D3dDevice());
				Assert::IsFalse(VpSceneCamera::HasPrebuiltSceneCameraDeviceResources(dev.D3dDevice()));

				VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
				eng.SetPreferAsyncOrSpreadInit(true);
				const VpSceneCamera::PairInput in = Step5GpuMakePairInput(dev.Gpu(), 1u, 2u, 1u, flows[0].get());

				uint64_t prevShaders = 0;
				uint64_t prevBytes = 0;
				uint64_t maxStepBytes = 0;
				bool becameReady = false;
				for (int step = 0; step < 40; ++step)
				{
					const VpSceneCamera::PrepareResult res = eng.PrepareForPair(in);
					const VpSceneCamera::TimingTelemetry tt = eng.GetTimingTelemetry();
					const uint64_t dShaders = tt.shadersCreatedOnDrawThread - prevShaders;
					const uint64_t dBytes = tt.bytesCreatedOnDrawThread - prevBytes;
					prevShaders = tt.shadersCreatedOnDrawThread;
					prevBytes = tt.bytesCreatedOnDrawThread;
					if (dBytes > maxStepBytes)
						maxStepBytes = dBytes;

					Assert::IsTrue(dShaders <= 4u,
						L"spread-init step must create strictly <= 4 shaders (never all 37 in one call)");
					Assert::IsTrue(dBytes < 20u * 1024u * 1024u,
						L"spread-init step must never allocate ~27 MB in a single render step");

					if (res == VpSceneCamera::PrepareResult::Silent)
					{
						Assert::AreEqual(std::string("none: warming up"), eng.StatusText(),
							L"spread-init in progress must report 'none: warming up'");
						continue;
					}
					Assert::IsTrue(res == VpSceneCamera::PrepareResult::RunGpu,
						L"spread-init completion must transition directly to RunGpu");
					becameReady = true;
					const std::vector<float> matcher120x68(120u * 68u * 4u, 0.0f);
					Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
					pl_gpu_flush(dev.Gpu());
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(eng.ExecutePreparedPair(in, out), L"first ExecutePreparedPair after spread-init must succeed");
					break;
				}
				Assert::IsTrue(becameReady, L"spread-init must complete within bounded steps");
				const VpSceneCamera::TimingTelemetry tSpread = eng.GetTimingTelemetry();
				Assert::IsTrue(tSpread.spreadInitSteps >= 10u && tSpread.spreadInitSteps <= 32u,
					L"spreadInitSteps must be bounded in [10, 32]");
				Assert::AreEqual(uint64_t(0), tSpread.prebuiltAdoptions);
				Assert::AreEqual(static_cast<uint64_t>(VpSceneCamera::kEngineShaderCount), tSpread.shadersCreatedOnDrawThread);
				Assert::IsTrue(eng.AllocatedVramBytes() > 0u && maxStepBytes < eng.AllocatedVramBytes(),
					L"spread-init must split VRAM allocation across multiple steps");
				eng.Shutdown();
				Assert::AreEqual(uint64_t(0), Step5GpuCameraModelVramBytes(),
					L"Shutdown() after spread-init must release kUserCameraModel to exact 0 bytes");
			}

			// Part C: In-flight prebuild hold (0 shaders / 0 bytes created on draw thread while worker runs).
			{
				VpSceneCamera::ReleasePrebuiltSceneCameraDeviceResources(dev.D3dDevice());
				VpSceneCamera::SetSceneCameraPrebuildInFlight(dev.D3dDevice(), true);
				struct Step5GpuScopedInFlightReset
				{
					ID3D11Device* d = nullptr;
					~Step5GpuScopedInFlightReset()
					{
						if (d)
							VpSceneCamera::SetSceneCameraPrebuildInFlight(d, false);
					}
				} inFlightReset{ dev.D3dDevice() };

				VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
				eng.SetPreferAsyncOrSpreadInit(true);
				const VpSceneCamera::PairInput in = Step5GpuMakePairInput(dev.Gpu(), 1u, 2u, 1u, flows[0].get());
				Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::Silent,
					L"in-flight prebuild must hold PrepareForPair Silent");
				Assert::AreEqual(std::string("none: warming up"), eng.StatusText(),
					L"in-flight prebuild must report 'none: warming up'");
				const VpSceneCamera::TimingTelemetry tHold = eng.GetTimingTelemetry();
				Assert::AreEqual(uint64_t(0), tHold.shadersCreatedOnDrawThread,
					L"in-flight prebuild hold must create 0 shaders on draw thread");
				Assert::AreEqual(uint64_t(0), tHold.bytesCreatedOnDrawThread,
					L"in-flight prebuild hold must allocate 0 bytes on draw thread");
			}
		}

		// Entry #40 Should-Fix 5 (GpuWarp):
		// Letterbox active-picture hysteresis (<= 8 px dead-band across 16-px block boundary keeps
		// camera active with zero memory clear; 16 px > 8 px shift clears memory cleanly) and 4K
		// lowRes=all halving of SetSceneCameraPictureArea(0, 256, 3840, 1904) -> inner [0, 128, 1920, 952].
		BEGIN_TEST_METHOD_ATTRIBUTE(Entry40_ShouldFix5_BlackBarsPairIdentityAndHysteresis)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Entry40_ShouldFix5_BlackBarsPairIdentityAndHysteresis)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{};
			constexpr int kFrames1080 = 12; // Pairs 1->2..11->12
			std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames1080(kFrames1080);
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(kFrames1080); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < kFrames1080; ++i)
			{
				frames1080[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
				Assert::IsTrue(frames1080[static_cast<size_t>(i)]->Create(
					dev.Gpu(), 1920, 1080, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			}
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < kFrames1080 - 1; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			Dejudder::MotionWarp warp(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true, false));
			auto runCropPair = [&](int p, int left, int top, int right, int bottom) {
				warp.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warp.SetSceneCameraMeta(1u, 1920, 1080, false, false);
				warp.SetSceneCameraPictureArea(left, top, right, bottom);
				Step5GpuBindKnownVerdict(warp, static_cast<uint64_t>(p + 2));
				Assert::IsTrue(warp.Estimate(frames1080[static_cast<size_t>(p)]->planes,
					frames1080[static_cast<size_t>(p + 1)]->planes, 0, false));
				warp.FlushSceneCameraReadbacksForTest();
			};

			constexpr int32_t kCommittedBlocks = 120 * (59 - 8); // [0, 128, 1920, 952) -> block rows [8, 59)
			constexpr int32_t kShiftedBlocks = 120 * (58 - 9);   // [0, 144, 1920, 936) -> block rows [9, 58)

			// Prime 4 pairs (1->2..4->5) at committed letterbox rect (0, 128, 1920, 952).
			for (int p = 0; p < 4; ++p)
				runCropPair(p, 0, 128, 1920, 952);
			VpSceneCamera::SceneCameraRecord rec{};
			Assert::IsTrue(warp.SceneCameraStatusText().rfind("on,", 0) == 0);
			Assert::IsTrue(warp.SceneCameraRecordOf(5u, 1u, rec) && rec.valid);
			Assert::AreEqual(kCommittedBlocks, rec.activeBlocks);

			// Jitter top/bottom within <= kCropHysteresisPx (8 px) across the 16-px block boundary: memory KEPT!
			const std::array<std::array<int, 4>, 4> jitterRects = { {
				{ { 0, 130, 1920, 950 } }, // delta = 2 px (crosses row 8->9 edge)
				{ { 0, 126, 1920, 954 } }, // delta = 2 px
				{ { 0, 136, 1920, 944 } }, // delta = 8 px (exact dead-band boundary)
				{ { 0, 120, 1920, 960 } }, // delta = 8 px (exact dead-band boundary)
			} };
			for (size_t j = 0; j < jitterRects.size(); ++j)
			{
				const int p = 4 + static_cast<int>(j);
				const uint64_t toSeq = static_cast<uint64_t>(p + 2);
				runCropPair(p, jitterRects[j][0], jitterRects[j][1], jitterRects[j][2], jitterRects[j][3]);
				Assert::IsTrue(warp.SceneCameraStatusText().rfind("on,", 0) == 0,
					L"<= 8 px crop jitter must keep SceneCamera status active ('on,')");
				Assert::IsTrue(warp.SceneCameraRecordOf(toSeq, 1u, rec) && rec.valid,
					L"<= 8 px crop jitter must keep memory and publish valid record on every pair");
				Assert::AreEqual(kCommittedBlocks, rec.activeBlocks,
					L"<= 8 px crop jitter must keep committed block grid [8, 59) unchanged");
			}

			// Negative control (same stream): real aspect-ratio shift (0, 144, 1920, 936), delta 16 > 8 px -> CLEARS memory!
			runCropPair(8, 0, 144, 1920, 936); // pair 9->10
			Assert::IsFalse(warp.SceneCameraRecordOf(10u, 1u, rec),
				L"negative control: 16 px aspect-ratio shift must clear memory (pair 9->10 silent)");
			Assert::AreEqual(std::string("none: waiting"), warp.SceneCameraStatusText(),
				L"negative control: transition pair after real crop shift must report 'none: waiting'");

			// Re-primes cleanly after 2 pairs with new committed block grid [9, 58).
			runCropPair(9, 0, 144, 1920, 936);  // pair 10->11 (lag = 2, silent)
			Assert::IsFalse(warp.SceneCameraRecordOf(11u, 1u, rec));
			runCropPair(10, 0, 144, 1920, 936); // pair 11->12 (lag = 3, active)
			Assert::IsTrue(warp.SceneCameraStatusText().rfind("on,", 0) == 0);
			Assert::IsTrue(warp.SceneCameraRecordOf(12u, 1u, rec) && rec.valid);
			Assert::AreEqual(kShiftedBlocks, rec.activeBlocks,
				L"re-primed stream after real crop shift must commit new block grid [9, 58)");

			// 4K lowRes=all halving check: (0, 256, 3840, 1904) -> inner 1080p [0, 128, 1920, 952] -> [8, 59) blocks.
			{
				constexpr int kFrames4K = 4;
				std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames4K(kFrames4K);
				for (int i = 0; i < kFrames4K; ++i)
				{
					frames4K[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
					Assert::IsTrue(frames4K[static_cast<size_t>(i)]->Create(
						dev.Gpu(), 3840, 2160, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				}
				Dejudder::MotionWarp warp4K(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true, true));
				for (int p = 0; p < kFrames4K - 1; ++p)
				{
					warp4K.SetExternalFlow(flows[static_cast<size_t>(p)]);
					warp4K.SetSceneCameraMeta(1u, 3840, 2160, true, false);
					warp4K.SetSceneCameraPictureArea(0, 256, 3840, 1904);
					Step5GpuBindKnownVerdict(warp4K, static_cast<uint64_t>(p + 2));
					Assert::IsTrue(warp4K.Estimate(frames4K[static_cast<size_t>(p)]->planes,
						frames4K[static_cast<size_t>(p + 1)]->planes, -1, false));
				}
				warp4K.FlushSceneCameraReadbacksForTest();
				VpSceneCamera::SceneCameraRecord rec4K{};
				Assert::IsTrue(warp4K.SceneCameraRecordOf(4u, 1u, rec4K) && rec4K.valid,
					L"4K lowRes=all with letterbox picture area must fit valid camera record");
				Assert::AreEqual(kCommittedBlocks, rec4K.activeBlocks,
					L"4K lowRes=all must halve (0, 256, 3840, 1904) -> inner (0, 128, 1920, 952) cleanly");
			}
		}

		// Entry #40 Test (d) (GpuWarp):
		// Real-player invalidation proof: Vpv::MotionHost::ApplyMotionInvalidate itself (with ZERO manual
		// ForgetHistory() call in the test) wipes a primed MotionWarp's SceneCameraEngine GPU temporal memory
		// on both a non-releasing Full (LiveQueueReset) and a Gap invalidation, while a steady frame leaves
		// camera memory intact and active on the very next pair.
		BEGIN_TEST_METHOD_ATTRIBUTE(Entry40_TestD_PlayerApplyMotionInvalidateCallsForgetHistory)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Entry40_TestD_PlayerApplyMotionInvalidateCallsForgetHistory)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{};
			constexpr int kFrames = 11; // Pairs 1->2..10->11
			std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames(kFrames);
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(kFrames); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < kFrames; ++i)
			{
				frames[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
				Assert::IsTrue(frames[static_cast<size_t>(i)]->Create(
					dev.Gpu(), 1920, 1080, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			}
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < kFrames - 1; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			struct Step5GpuInvalidateTestHost
			{
				VpResync::Shadow resync;
				VpResync::Drive resyncDrive;
				Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
			};

			Vpv::Resync::ResyncExtension resyncExt;
			Step5GpuInvalidateTestHost host;
			VpMotion::VectorEngine vecEngine(&host);
			{
				RendererExtension::LifecycleFacts lf{};
				lf.host = &host;
				lf.kind = RendererExtension::Lifecycle::SettingsApplied;
				lf.subject = "on";
				resyncExt.OnLifecycle(lf);
			}

			auto sealFrame = [&](int64_t seq) {
				RendererExtension::IngressContext ic{};
				ic.host = &host;
				ic.seq = seq;
				ic.queueGeneration = 1;
				ic.stateKey = 0x1000;
				ic.formatKey = 7;
				ic.frameCounter = seq;
				ic.timestamp = seq * 1000;
				ic.ticksPerSecond = 24000;
				ic.measuredRateHz = 24.0;
				resyncExt.OnIngress(ic);

				RendererExtension::FrameContext fc{};
				fc.host = &host;
				fc.phase = RendererExtension::FramePhase::Begin;
				fc.seq = seq;
				Assert::IsFalse(resyncExt.OnFrame(fc));
				vecEngine.motionValidity.NoteKept(static_cast<uint64_t>(seq));
			};

			std::unique_ptr<Dejudder::MotionWarp> dejudder = std::make_unique<Dejudder::MotionWarp>(
				dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true, false));
			::Dejudder::AheadSchedule dejudderAhead;
			Vpv::Dejudder::ExtrasState dejudderExtras;
			uint64_t estSeq = 0;
			uint64_t estEpoch = 0;
			uint64_t liveFieldFrom = 0;
			bool warmPending = false;
			AdaptiveDownscale::Module adaptiveDownscale;
			VpDebander::Module debander;
			DetailPulse::Module detailPulse;
			TextureRestore::Module textureRestore;
			bool releaseDejudderCalled = false;

			Vpv::MotionHost::MotionInvalidateHost invHost{
				/*originalPathway=*/false,
				host.resync,
				vecEngine,
				dejudder,
				dejudderAhead,
				dejudderExtras,
				estSeq,
				estEpoch,
				liveFieldFrom,
				warmPending,
				adaptiveDownscale,
				debander,
				detailPulse,
				textureRestore,
				/*endSnapshotLease=*/[]() {},
				/*releaseDejudder=*/[&]() { releaseDejudderCalled = true; },
				/*clearAheadPayload=*/[]() {}
			};

			// Seal initial frames 1..5 to bind resync readers and consume any startup seal marks before priming.
			for (int64_t s = 1; s <= 5; ++s)
				sealFrame(s);
			Assert::IsTrue(VpMotion::VectorEngine::ResyncBoundFor(&host), L"VectorEngine must bind to ResyncExtension Indicator");
			Assert::IsTrue(host.resync.Driving(), L"VpResync::Shadow must be in driving mode");
			Assert::IsTrue(vecEngine.motionResyncReaders.Rearms() > 0, L"motionResyncReaders must be armed on seal");
			Vpv::MotionHost::ApplyMotionInvalidate(invHost);

			// Keep a constant streamEra passed to SceneCameraEngine so only ApplyMotionInvalidate -> ForgetHistory()
			// can clear its history (preventing an era-mismatch check from masking a broken ApplyMotionInvalidate!).
			const uint64_t pinnedEra = vecEngine.FieldEra();
			auto runPair = [&](int p) {
				const uint64_t toSeq = static_cast<uint64_t>(p + 2);
				dejudder->SetExternalFlow(flows[static_cast<size_t>(p)]);
				dejudder->SetSceneCameraMeta(pinnedEra, 1920, 1080, false, false);
				Step5GpuBindKnownVerdict(*dejudder, toSeq);
				Assert::IsTrue(dejudder->Estimate(frames[static_cast<size_t>(p)]->planes,
					frames[static_cast<size_t>(p + 1)]->planes, 0, false));
				dejudder->FlushSceneCameraReadbacksForTest();
			};

			// Prime 4 consecutive pairs (1->2..4->5): active with valid record 5.
			for (int p = 0; p < 4; ++p)
				runPair(p);
			VpSceneCamera::SceneCameraRecord rec{};
			Assert::IsTrue(dejudder->SceneCameraStatusText().rfind("on,", 0) == 0,
				L"precondition: SceneCameraEngine must be active before Full invalidation");
			Assert::IsTrue(dejudder->SceneCameraRecordOf(5u, pinnedEra, rec) && rec.valid,
				L"precondition: SceneCameraRecordOf(5) must be valid before Full invalidation");

			// 1. Non-releasing Full invalidation (LiveQueueReset -> Cause::QueueReset) -> real ApplyMotionInvalidate!
			releaseDejudderCalled = false;
			const std::shared_ptr<VpIndicator::Indicator> ind = host.resync.GetIndicator();
			Assert::IsNotNull(ind.get());
			ind->Advance(VpIndicator::kFull, VpResync::Cause::LiveQueueReset, 6u);
			Assert::IsTrue(VpMotion::VectorEngine::RequestInvalidationFor(&host, MotionValidity::Cause::QueueReset, nullptr));
			sealFrame(6);

			Vpv::MotionHost::ApplyMotionInvalidate(invHost);
			Assert::IsFalse(releaseDejudderCalled, L"LiveQueueReset Full must take non-releasing ForgetHistory branch");
			Assert::AreEqual(std::string("none: waiting"), dejudder->SceneCameraStatusText(),
				L"ApplyMotionInvalidate must clear SceneCameraEngine status back to 'none: waiting'");
			runPair(5); // pair 6->7 (same pinnedEra): MUST be silent pair 1 after history clear!
			Assert::IsFalse(dejudder->SceneCameraRecordOf(7u, pinnedEra, rec),
				L"pair 6->7 after ApplyMotionInvalidate(Full) must be silent (GPU temporal memory wiped)");

			// 2. Negative control (same wiring): steady frame with NO pending invalidation keeps camera active!
			runPair(6); // pair 7->8 (lag = 2)
			runPair(7); // pair 8->9 (lag = 3 -> active)
			Assert::IsTrue(dejudder->SceneCameraStatusText().rfind("on,", 0) == 0);
			Assert::IsTrue(dejudder->SceneCameraRecordOf(9u, pinnedEra, rec) && rec.valid);

			sealFrame(9);
			releaseDejudderCalled = false;
			Vpv::MotionHost::ApplyMotionInvalidate(invHost);
			Assert::IsFalse(releaseDejudderCalled);
			Assert::IsTrue(dejudder->SceneCameraStatusText().rfind("on,", 0) == 0,
				L"negative control: ApplyMotionInvalidate on steady frame must keep SceneCameraEngine active");
			runPair(8); // pair 9->10: must remain immediately active!
			Assert::IsTrue(dejudder->SceneCameraRecordOf(10u, pinnedEra, rec) && rec.valid,
				L"negative control: steady-frame ApplyMotionInvalidate must not wipe temporal memory");

			// 3. Gap invalidation (non-releasing) -> real ApplyMotionInvalidate!
			releaseDejudderCalled = false;
			Assert::IsTrue(VpMotion::VectorEngine::RequestInvalidationFor(&host, MotionValidity::Cause::Gap, "missed frames"));
			Vpv::MotionHost::ApplyMotionInvalidate(invHost);
			Assert::IsFalse(releaseDejudderCalled, L"Gap must take non-releasing ForgetHistory branch");
			Assert::AreEqual(std::string("none: waiting"), dejudder->SceneCameraStatusText(),
				L"ApplyMotionInvalidate(Gap) must clear SceneCameraEngine status back to 'none: waiting'");
			runPair(9); // pair 10->11 (same pinnedEra): MUST be silent pair 1 after gap clear!
			Assert::IsFalse(dejudder->SceneCameraRecordOf(11u, pinnedEra, rec),
				L"pair 10->11 after ApplyMotionInvalidate(Gap) must be silent (GPU temporal memory wiped)");
		}

		// M-13 + M-01 + M-17 (GpuWarp):
		//   1. VpMotionWarmup::Controller isolation: EnsureSceneCameraBackgroundWarmup runs on its own
		//      sceneCameraWorker, NEVER stalls or blocks de-judder's motion warm-up job (activeWorker) or
		//      Engage(), and de-judder becomes ready independently while scene camera shaders compile.
		//   2. Self-healing corrupt VPVSCAM1 cache republish: seeding pl_cache with a corrupt VPVSCAM1 entry
		//      is detected by Controller::Prepare, recompiled and republished in background, adopted into
		//      pl_cache with 0 ShaderCompileCounter shader compiles (M-25), and passes Has/TryLoad after reset.
		BEGIN_TEST_METHOD_ATTRIBUTE(M13_M01_M17_ControllerSceneCameraIsolationAndCorruptCacheSelfHeal)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M13_M01_M17_ControllerSceneCameraIsolationAndCorruptCacheSelfHeal)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuScopedPrebuildCleanup prebuildCleanup(dev.D3dDevice());

			auto makePlCache = []() -> pl_cache {
				pl_cache_params cp = pl_cache_default_params;
				cp.max_object_size = VpWarmCacheMarker::kPlCacheObjectCapBytes;
				cp.max_total_size = VpWarmCacheMarker::kPlCacheTotalCapBytes;
				return pl_cache_create(&cp);
			};

			// Build tiny valid YUV source + target textures on dev.Gpu() so Controller::Prepare can drive a real
			// de-judder activeWorker warm-up job concurrently with sceneCameraWorker.
			struct TinyFrames
			{
				pl_gpu gpu = nullptr;
				pl_tex yTex = nullptr;
				pl_tex uvTex = nullptr;
				pl_tex dstTex = nullptr;
				std::string dstFmtName;
				~TinyFrames()
				{
					if (gpu)
					{
						pl_tex_destroy(gpu, &yTex);
						pl_tex_destroy(gpu, &uvTex);
						pl_tex_destroy(gpu, &dstTex);
					}
				}
				bool Create(pl_gpu g)
				{
					gpu = g;
					const pl_fmt yFmt = pl_find_named_fmt(gpu, "r16");
					const pl_fmt uvFmt = pl_find_named_fmt(gpu, "rg16");
					const pl_fmt dFmt = pl_find_named_fmt(gpu, "rgb10a2") ? pl_find_named_fmt(gpu, "rgb10a2") : pl_find_named_fmt(gpu, "rgba8");
					if (!yFmt || !uvFmt || !dFmt)
						return false;
					dstFmtName = dFmt->name;
					pl_tex_params yp{}; yp.w = 128; yp.h = 128; yp.format = yFmt; yp.sampleable = true; yp.blit_src = true; yp.storable = true;
					pl_tex_params uvp{}; uvp.w = 64; uvp.h = 128; uvp.format = uvFmt; uvp.sampleable = true; uvp.blit_src = true; uvp.storable = true;
					pl_tex_params dp{}; dp.w = 128; dp.h = 128; dp.format = dFmt; dp.renderable = true; dp.sampleable = true; dp.blit_dst = true;
					yTex = pl_tex_create(gpu, &yp);
					uvTex = pl_tex_create(gpu, &uvp);
					dstTex = pl_tex_create(gpu, &dp);
					return yTex && uvTex && dstTex;
				}
				pl_frame Source() const
				{
					pl_frame f{};
					f.num_planes = 2;
					f.planes[0].texture = yTex;
					f.planes[0].components = 1;
					f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
					f.planes[1].texture = uvTex;
					f.planes[1].components = 2;
					f.planes[1].component_mapping[0] = PL_CHANNEL_CB;
					f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
					f.repr.sys = PL_COLOR_SYSTEM_BT_709;
					f.repr.levels = PL_COLOR_LEVELS_LIMITED;
					f.color.primaries = PL_COLOR_PRIM_BT_709;
					f.color.transfer = PL_COLOR_TRC_BT_1886;
					pl_frame_set_chroma_location(&f, PL_CHROMA_LEFT);
					return f;
				}
				pl_frame Target() const
				{
					pl_frame f{};
					f.num_planes = 1;
					f.planes[0].texture = dstTex;
					f.planes[0].components = 4;
					for (int i = 0; i < 4; ++i)
						f.planes[0].component_mapping[i] = i;
					f.repr.sys = PL_COLOR_SYSTEM_RGB;
					f.repr.levels = PL_COLOR_LEVELS_LIMITED;
					f.color.primaries = PL_COLOR_PRIM_BT_709;
					f.color.transfer = PL_COLOR_TRC_BT_1886;
					return f;
				}
			} tiny;
			Assert::IsTrue(tiny.Create(dev.Gpu()), L"M-13: failed creating tiny warm-up test textures");

			// Part 1 (M-13): Cold scene camera shaders + cold de-judder cache run concurrently on separate workers.
			{
				VpSceneCamera::ResetSceneCameraShaderCacheForTest();
				VpSceneCamera::ReleasePrebuiltSceneCameraDeviceResources(dev.D3dDevice());
				Assert::IsFalse(VpSceneCamera::AreSceneCameraShadersReady());

				Step5GpuPlCacheGuard cacheGuard;
				cacheGuard.cache = makePlCache();
				Assert::IsNotNull(cacheGuard.cache);

				const pl_frame srcFrame = tiny.Source();
				const pl_frame dstFrame = tiny.Target();
				pl_render_params rp = pl_render_fast_params;
				rp.dither_params = nullptr;
				rp.error_diffusion = nullptr;

				VpMotionWarmup::Contract contract;
				contract.path = VpMotionWarmup::LumaPath::Yuv;
				contract.planeFormats = { "r16", "rg16" };
				contract.chromaShiftX = -0.5;
				contract.chromaShiftY = 0.0;
				contract.matchWidth = 128;
				contract.matchHeight = 128;
				contract.warp = false;
				contract.targetFormat = tiny.dstFmtName;
				contract.revision = 1;
				contract.matcherSignature = 42u;
				contract.sceneCamera = true;
				VpMotionWarmup::DescribeRender(contract, srcFrame, dstFrame);

				VpMotionWarmup::Context ctx{ srcFrame, dstFrame, rp, dev.D3dDevice(), cacheGuard.cache, true, false };
				VpMotionWarmup::Controller controller;
				ShaderCompileCounter counter;
				bool makePlanCalled = false;
				auto makePlan = [&]() {
					makePlanCalled = true;
					VpMotionWarmup::Plan plan;
					plan.luma = { "r16", 128, 128 };
					plan.chroma = { "rg16", 64, 128 };
					plan.fullRange = false;
					plan.matcher = Step5GpuMakeMatcherSettings(true, false);
					return plan;
				};

				// First Prepare submits BOTH sceneCameraWorker and activeWorker immediately without blocking.
				(void)controller.Prepare(true, contract, ctx, makePlan);
				Assert::IsTrue(makePlanCalled,
					L"M-13: cold scene-camera warmup must NOT block activeWorker de-judder job submission");

				bool dejudderReady = false;
				bool sceneCamCacheReady = false;
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
				while ((!dejudderReady || !sceneCamCacheReady || !VpSceneCamera::AreSceneCameraShadersReady()) &&
					std::chrono::steady_clock::now() < deadline)
				{
					(void)controller.Adopt(counter, cacheGuard.cache);
					(void)controller.Prepare(true, contract, ctx, makePlan);
					const VpMotionWarmup::Controller::Outcome engOut = controller.Engage();
					if (!engOut.hold)
						dejudderReady = true;
					if (VpSceneCamera::HasSceneCameraShadersInPlCache(cacheGuard.cache, dev.D3dDevice()))
						sceneCamCacheReady = true;
					std::this_thread::sleep_for(std::chrono::milliseconds(15));
				}
				controller.Stop();

				Assert::IsTrue(dejudderReady,
					L"M-13: de-judder activeWorker must finish and Engage() must become ready independently");
				Assert::IsTrue(VpSceneCamera::AreSceneCameraShadersReady(),
					L"M-13: sceneCameraWorker must compile all 37 shaders independently");
				Assert::IsTrue(sceneCamCacheReady,
					L"M-13: sceneCameraWorker must publish valid device-scoped VPVSCAM1 bundle into shared pl_cache");
			}

			// Part 2 (M-01 + M-17): Seed pl_cache with a CORRUPT VPVSCAM1 object (valid magic, bad checksum),
			// verify HasSceneCameraShadersInPlCache == false, drive Controller::Prepare + Adopt, and verify
			// Controller self-heals by recompiling, republishing, and replacing the corrupt entry in pl_cache!
			{
				Step5GpuEnsureShadersWarmedUp();
				std::vector<uint8_t> goodBlob;
				Assert::IsTrue(VpSceneCamera::SerializeSceneCameraShadersToPlCacheBlob(goodBlob, dev.D3dDevice()) && !goodBlob.empty());

				Step5GpuPlCacheGuard tmpCache;
				tmpCache.cache = makePlCache();
				Assert::IsNotNull(tmpCache.cache);
				Assert::IsTrue(pl_cache_load(tmpCache.cache, goodBlob.data(), goodBlob.size()) > 0);
				const uint64_t devKey = VpSceneCamera::SceneCameraShaderCacheKey(dev.D3dDevice());

				struct ExtractCtx { uint64_t key; std::vector<uint8_t> raw; } ex{ devKey, {} };
				pl_cache_iterate(tmpCache.cache, [](void* priv, pl_cache_obj obj) {
					ExtractCtx* c = static_cast<ExtractCtx*>(priv);
					if (c->raw.empty() && obj.key == c->key && obj.data && obj.size > 0)
					{
						const uint8_t* p = static_cast<const uint8_t*>(obj.data);
						c->raw.assign(p, p + obj.size);
					}
				}, &ex);
				Assert::IsTrue(ex.raw.size() > 180u);
				// Flip last payload byte: valid 8-byte "VPVSCAM1" magic, corrupt FNV-1a checksum!
				ex.raw[ex.raw.size() - 1u] ^= 0xA5u;

				Step5GpuPlCacheGuard corruptCache;
				corruptCache.cache = makePlCache();
				Assert::IsNotNull(corruptCache.cache);

				// Seed a satisfied motion warm marker so ONLY sceneCameraWorker runs (and verify Engage() is IMMEDIATELY unheld!).
				VpMotionWarmup::Contract contract;
				contract.planeFormats = { "r16" };
				contract.matchWidth = 1920;
				contract.matchHeight = 1080;
				contract.sceneCamera = true;
				const std::string pkey = VpMotionWarmup::PersistentKey(contract, dev.D3dDevice(), false);
				uint64_t dummyVal = 0xDEADBEEF12345678ULL;
				pl_cache_obj dummyObj{};
				dummyObj.key = 0x2233445566778899ULL;
				dummyObj.data = &dummyVal;
				dummyObj.size = sizeof(dummyVal);
				Assert::IsTrue(pl_cache_try_set(corruptCache.cache, &dummyObj));
				Assert::AreNotEqual(uint64_t(0), VpWarmCacheMarker::WriteMarker(corruptCache.cache, "motion", pkey));

				pl_cache_obj corruptObj{};
				corruptObj.key = devKey;
				corruptObj.data = ex.raw.data();
				corruptObj.size = ex.raw.size();
				corruptObj.free = nullptr;
				Assert::IsTrue(pl_cache_try_set(corruptCache.cache, &corruptObj));

				Assert::IsFalse(VpSceneCamera::HasSceneCameraShadersInPlCache(corruptCache.cache, dev.D3dDevice()),
					L"M-01 precondition: corrupt VPVSCAM1 entry must fail HasSceneCameraShadersInPlCache");

				VpSceneCamera::ResetSceneCameraShaderCacheForTest();
				VpSceneCamera::ReleasePrebuiltSceneCameraDeviceResources(dev.D3dDevice());
				Assert::IsFalse(VpSceneCamera::AreSceneCameraShadersReady());

				pl_frame dummySrc{};
				pl_frame dummyDst{};
				pl_render_params rp = pl_render_default_params;
				VpMotionWarmup::Context ctx{ dummySrc, dummyDst, rp, dev.D3dDevice(), corruptCache.cache, true, false };
				VpMotionWarmup::Controller healCtrl;
				ShaderCompileCounter counter;
				bool makePlanCalled = false;
				auto neverPlan = [&]() { makePlanCalled = true; return VpMotionWarmup::Plan{}; };

				// Frame 1: Controller detects corrupt cache, schedules background recompile+republish on sceneCameraWorker,
				// AND de-judder Engage() is IMMEDIATELY unheld (M-13 isolation)!
				(void)healCtrl.Prepare(true, contract, ctx, neverPlan);
				Assert::IsFalse(makePlanCalled, L"satisfied motion marker must skip matcher warm-up job");
				const VpMotionWarmup::Controller::Outcome firstEngage = healCtrl.Engage();
				Assert::IsFalse(firstEngage.hold,
					L"M-13: de-judder Engage() must be IMMEDIATELY unheld even while scene camera recompiles a corrupt cache");

				int totalAdoptedCompiles = 0;
				bool healed = false;
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
				while (!healed && std::chrono::steady_clock::now() < deadline)
				{
					totalAdoptedCompiles += healCtrl.Adopt(counter, corruptCache.cache);
					(void)healCtrl.Prepare(true, contract, ctx, neverPlan);
					if (VpSceneCamera::AreSceneCameraShadersReady() &&
						VpSceneCamera::HasSceneCameraShadersInPlCache(corruptCache.cache, dev.D3dDevice()))
					{
						healed = true;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(15));
				}
				healCtrl.Stop();

				Assert::IsTrue(healed,
					L"M-01/M-17: Controller must self-heal corrupt VPVSCAM1 cache by recompiling and republishing valid bundle");
				Assert::AreEqual(0, totalAdoptedCompiles,
					L"M-25: adopting republished VPVSCAM1 bundle must count as 0 compiled shaders");

				// Prove the self-healed pl_cache entry actually reloads cleanly after resetting in-memory cache!
				VpSceneCamera::ResetSceneCameraShaderCacheForTest();
				Assert::IsFalse(VpSceneCamera::AreSceneCameraShadersReady());
				std::string reloadErr;
				Assert::IsTrue(VpSceneCamera::TryLoadSceneCameraShadersFromPlCache(corruptCache.cache, &reloadErr, dev.D3dDevice()),
					Step5GpuToWide("M-01/M-17: TryLoad from self-healed cache failed: " + reloadErr).c_str());
				Assert::IsTrue(VpSceneCamera::AreSceneCameraShadersReady(),
					L"M-01/M-17: self-healed pl_cache must restore shader readiness cleanly");
			}
		}

		// M-06 (GpuWarp):
		// On 4K lowRes=all with letterbox crop + moving foreground object:
		//   - Active UNMARKED blocks inside crop (v.g == 0.0 && v.r != 9.0) have stated error scaled 2.0x to 4K units.
		//   - Out-of-crop black-bar blocks and silent pairs keep exact 9.0f (NEVER doubled to 18.0f).
		//   - SceneCameraEngine::LastPairActive() is true on active pairs and false on silent pairs.
		BEGIN_TEST_METHOD_ATTRIBUTE(M06_FourKLowResAllScalesUnmarkedActiveAuxErrorAndKeepsSilentAndBarsNine)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M06_FourKLowResAllScalesUnmarkedActiveAuxErrorAndKeepsSilentAndBarsNine)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			Step5GpuSyntheticOptions opt{};
			opt.hasMovingObject = true; // Produces unmarked active blocks (v.g == 0.0, v.r != 9.0) inside active crop!
			constexpr int kFrames = 4;
			std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames1080(kFrames);
			std::vector<std::unique_ptr<Step5GpuFrameTextures>> frames4K(kFrames);
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(kFrames); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < kFrames; ++i)
			{
				frames1080[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
				Assert::IsTrue(frames1080[static_cast<size_t>(i)]->Create(
					dev.Gpu(), 1920, 1080, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				frames4K[static_cast<size_t>(i)] = std::make_unique<Step5GpuFrameTextures>();
				Assert::IsTrue(frames4K[static_cast<size_t>(i)]->Create(
					dev.Gpu(), 3840, 2160, static_cast<uint64_t>(i + 1), fieldGen, opt, i));
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			}
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < kFrames - 1; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			// Direct SceneCameraEngine LastPairActive() check on silent vs active pairs.
			{
				std::vector<float> matcher(120u * 68u * 4u, 0.0f);
				VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
				Assert::IsFalse(eng.LastPairActive(), L"M-06: freshly created engine must have LastPairActive() == false");
				for (int p = 0; p < 3; ++p)
				{
					const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1u, flows[static_cast<size_t>(p)].get());
					Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher);
					pl_gpu_flush(dev.Gpu());
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(eng.ExecutePreparedPair(in, out));
					if (p < 2)
						Assert::IsFalse(eng.LastPairActive(), L"M-06: warm-up silent pairs 0..1 must have LastPairActive() == false");
					else
						Assert::IsTrue(eng.LastPairActive(), L"M-06: active pair 2 (lag=3) must have LastPairActive() == true");
				}
				VpSceneCamera::PairInput rep = Step5GpuMakePairInput(dev.Gpu(), 4u, 4u, 1u, flows[2].get());
				rep.isRepeat = true;
				Assert::IsTrue(eng.PrepareForPair(rep) == VpSceneCamera::PrepareResult::Silent);
				Assert::IsFalse(eng.LastPairActive(), L"M-06: silent repeat pair must set LastPairActive() == false");
			}

			Dejudder::MotionWarp warp1080(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true, false));
			Dejudder::MotionWarp warp4K(dev.log, dev.Gpu(), Step5GpuMakeMatcherSettings(true, true));

			// Letterbox crop: 4K [0, 256, 3840, 1904) -> 1080p [0, 128, 1920, 952) -> active 1080p block rows [8, 59)
			// -> active 4K aux rows [16, 118); black-bar 4K aux rows [0, 16) and [118, 135).
			for (int p = 0; p < kFrames - 1; ++p)
			{
				warp1080.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warp1080.SetSceneCameraMeta(1u, 1920, 1080, false, false);
				warp1080.SetSceneCameraPictureArea(0, 128, 1920, 952);
				Step5GpuBindKnownVerdict(warp1080, static_cast<uint64_t>(p + 2));
				Assert::IsTrue(warp1080.Estimate(frames1080[static_cast<size_t>(p)]->planes,
					frames1080[static_cast<size_t>(p + 1)]->planes, -1, false));

				warp4K.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warp4K.SetSceneCameraMeta(1u, 3840, 2160, true, false);
				warp4K.SetSceneCameraPictureArea(0, 256, 3840, 1904);
				Step5GpuBindKnownVerdict(warp4K, static_cast<uint64_t>(p + 2));
				Assert::IsTrue(warp4K.Estimate(frames4K[static_cast<size_t>(p)]->planes,
					frames4K[static_cast<size_t>(p + 1)]->planes, -1, false));

				if (p == 0)
				{
					// Silent warm-up pair: EVERY 4K aux cell must be exact 9.0f (NEVER 18.0f).
					const std::vector<float> auxSilent4K = Step5GpuDownloadRgba32f(dev.Gpu(), warp4K.SceneCameraAux());
					for (size_t i = 0; i < 240u * 135u; ++i)
					{
						Assert::AreEqual(9.0f, auxSilent4K[i * 4u + 0u], 0.0f,
							L"M-06: silent pair 4K aux error must stay exact 9.0 (never 18.0)");
						Assert::AreEqual(0.0f, auxSilent4K[i * 4u + 1u], 0.0f);
					}
				}
			}
			warp1080.FlushSceneCameraReadbacksForTest();
			warp4K.FlushSceneCameraReadbacksForTest();

			const std::vector<float> aux1080 = Step5GpuDownloadRgba32f(dev.Gpu(), warp1080.SceneCameraAux());
			const std::vector<float> aux4K = Step5GpuDownloadRgba32f(dev.Gpu(), warp4K.SceneCameraAux());
			Assert::AreEqual(240, warp4K.SceneCameraAux()->params.w);
			Assert::AreEqual(135, warp4K.SceneCameraAux()->params.h);

			int unmarkedActiveDoubled = 0;
			int markedActiveDoubled = 0;
			int barCellsExactNine = 0;
			for (int qy = 0; qy < 135; ++qy)
			{
				const int iy = (std::min)(qy / 2, 67);
				const bool inBar = (qy < 16 || qy >= 118);
				for (int qx = 0; qx < 240; ++qx)
				{
					const int ix = (std::min)(qx / 2, 119);
					const size_t i4 = (static_cast<size_t>(qy) * 240u + static_cast<size_t>(qx)) * 4u;
					const size_t i1 = (static_cast<size_t>(iy) * 120u + static_cast<size_t>(ix)) * 4u;
					const float err4 = aux4K[i4 + 0u];
					const float mark4 = aux4K[i4 + 1u];
					const float err1 = aux1080[i1 + 0u];
					const float mark1 = aux1080[i1 + 1u];

					if (inBar)
					{
						Assert::AreEqual(0.0f, mark4, 0.0f, L"M-06: black-bar/row-134 marks must be 0.0");
						Assert::AreEqual(9.0f, err4, 0.0f, L"M-06: out-of-crop black-bar cell must stay exact 9.0 (NEVER 18.0)");
						++barCellsExactNine;
					}
					else if (mark1 == 0.0f && err1 != 9.0f)
					{
						// M-06 target: active UNMARKED block (v.g == 0.0, v.r != 9.0) MUST scale by 2.0x to 4K units!
						Assert::AreEqual(0.0f, mark4, 0.0f);
						Assert::AreEqual(err1 * 2.0f, err4, 0.05f,
							L"M-06: active unmarked block (v.g == 0.0, v.r != 9.0) must double stated error to 4K units");
						++unmarkedActiveDoubled;
					}
					else if (mark1 > 0.0f)
					{
						Assert::AreEqual(err1 * 2.0f, err4, 0.05f,
							L"M-06: active marked block must double stated error to 4K units");
						++markedActiveDoubled;
					}
				}
			}
			Assert::IsTrue(unmarkedActiveDoubled > 0,
				L"M-06 non-vacuity: moving foreground object must yield > 0 unmarked active blocks verified doubled");
			Assert::IsTrue(markedActiveDoubled > 1000,
				L"M-06 non-vacuity: > 1000 marked active blocks verified doubled");
			Assert::AreEqual(240 * (16 + (135 - 118)), barCellsExactNine,
				L"M-06: every out-of-crop black-bar and row-134 cell must remain exact 9.0");
		}

		// M-08 (GpuWarp):
		// Degenerate / collinear / singular rank-deficient motion inputs MUST produce strictly finite FieldOut
		// and AuxOut (zero NaN / zero Inf) and NEVER emit a valid record with a singular homography (|detH| <= 1e-12).
		BEGIN_TEST_METHOD_ATTRIBUTE(M08_DegenerateCollinearSingularMotionProducesFiniteOutputAndRejectsSingularH)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M08_DegenerateCollinearSingularMotionProducesFiniteOutputAndRejectsSingularH)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			// Build degenerate 1D horizontal-stripe half-luma + singular rank-1 flow collapsing all x -> 0, dy = 0.
			constexpr int hw = VpSceneCamera::kHalfWidth;
			constexpr int hh = VpSceneCamera::kHalfHeight;
			auto makeStripeLuma = [](int phase) {
				auto buf = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(hw) * static_cast<size_t>(hh));
				for (int y = 0; y < hh; ++y)
				{
					const uint8_t v = static_cast<uint8_t>(64 + ((y + phase * 3) & 127));
					std::memset(buf->data() + static_cast<size_t>(y) * static_cast<size_t>(hw), v, static_cast<size_t>(hw));
				}
				return buf;
			};

			auto makeSingularFlow = [&](int idx, bool extreme) {
				auto fl = std::make_shared<MotionAhead::Flow>();
				fl->halfW = hw;
				fl->halfH = hh;
				fl->gridW = VpSceneCamera::kNvofCols;
				fl->gridH = VpSceneCamera::kNvofRows;
				fl->lumaFrom = makeStripeLuma(idx);
				fl->lumaTo = makeStripeLuma(idx + 1);
				fl->forward.resize(static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 2u);
				fl->backward.resize(static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 2u);
				for (int gy = 0; gy < VpSceneCamera::kNvofRows; ++gy)
				{
					for (int gx = 0; gx < VpSceneCamera::kNvofCols; ++gx)
					{
						const size_t i = (static_cast<size_t>(gy) * static_cast<size_t>(VpSceneCamera::kNvofCols) + static_cast<size_t>(gx)) * 2u;
						if (extreme)
						{
							const int16_t s = ((gx + gy) & 1) ? int16_t(32767) : int16_t(-32768);
							fl->forward[i + 0u] = s;
							fl->forward[i + 1u] = int16_t(0);
							fl->backward[i + 0u] = static_cast<int16_t>(-s);
							fl->backward[i + 1u] = int16_t(0);
						}
						else
						{
							// Collapses every x coordinate to the center column -> singular rank-1 homography (detH == 0)!
							const float xRef = static_cast<float>(gx) * 8.0f - 960.0f;
							const int32_t rawDx = static_cast<int32_t>(std::lround((-xRef) / VpSceneCamera::kNvofS105ToRefPx));
							const int16_t clamped = static_cast<int16_t>((std::max)(-32767, (std::min)(32767, rawDx)));
							fl->forward[i + 0u] = clamped;
							fl->forward[i + 1u] = int16_t(0);
							fl->backward[i + 0u] = static_cast<int16_t>(-clamped);
							fl->backward[i + 1u] = int16_t(0);
						}
					}
				}
				return fl;
			};

			const std::vector<float> matcher(120u * 68u * 4u, 0.0f);
			for (int mode = 0; mode < 2; ++mode)
			{
				VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
				for (int p = 0; p < 4; ++p)
				{
					const auto fl = makeSingularFlow(p, mode == 1);
					const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
						dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1u, fl.get());
					Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
					Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher);
					pl_gpu_flush(dev.Gpu());
					VpSceneCamera::PairOutput out{};
					Assert::IsTrue(eng.ExecutePreparedPair(in, out));
				}
				eng.FlushReadbacksForTest();
				Assert::IsFalse(eng.SessionDisabled(), L"M-08: degenerate motion must never disable session");
				Assert::AreEqual(uint64_t(0), eng.ExecuteFailureCount());
				Assert::AreEqual(uint64_t(0), eng.ReadbackErrorCount());

				const std::vector<float> fieldOut = Step5GpuDownloadRgba32f(dev.Gpu(), eng.FieldOutTex());
				const std::vector<float> auxOut = Step5GpuDownloadRgba32f(dev.Gpu(), eng.AuxTex());
				for (float v : fieldOut)
					Assert::IsTrue(std::isfinite(v), L"M-08: FieldOut must contain zero NaN/Inf on singular/collinear motion");
				for (float v : auxOut)
					Assert::IsTrue(std::isfinite(v), L"M-08: AuxOut must contain zero NaN/Inf on singular/collinear motion");

				for (uint64_t seq = 2u; seq <= 5u; ++seq)
				{
					VpSceneCamera::SceneCameraRecord rec{};
					if (eng.RecordOf(seq, 1u, rec) && rec.valid)
					{
						for (int i = 0; i < 9; ++i)
						{
							Assert::IsTrue(std::isfinite(rec.h[i]), L"M-08: valid record h[] must be finite");
							Assert::IsTrue(std::isfinite(rec.hInv[i]), L"M-08: valid record hInv[] must be finite");
						}
						const double a = rec.h[0], b = rec.h[1], c = rec.h[2];
						const double d = rec.h[3], e = rec.h[4], f = rec.h[5];
						const double g = rec.h[6], h = rec.h[7], k = rec.h[8];
						const double detH = a * (e * k - f * h) - b * (d * k - f * g) + c * (d * h - e * g);
						Assert::IsTrue(std::isfinite(detH) && std::fabs(detH) > 1e-12,
							L"M-08: valid SceneCameraRecord must never pass a singular homography (|detH| <= 1e-12)");
					}
				}
			}
		}

		// M-11 + M-12 (GpuWarp):
		//   - M-11: LatchSessionDisabled (fatal device/external failure) drops any staged prebuilt resources
		//     for the device and leaks 0 bytes of kUserCameraModel VRAM.
		//   - M-12: SceneCameraShaderCacheKey(dev) is deterministic and distinct from SceneCameraShaderCacheKey(nullptr),
		//     and device-scoped VPVSCAM1 blobs match dev lookups while missing nullptr lookups.
		BEGIN_TEST_METHOD_ATTRIBUTE(M11_M12_SessionDisabledDropsPrebuiltResourcesAndDeviceScopedCacheKey)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M11_M12_SessionDisabledDropsPrebuiltResourcesAndDeviceScopedCacheKey)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuScopedPrebuildCleanup prebuildCleanup(dev.D3dDevice());
			Step5GpuEnsureShadersWarmedUp();

			// Part A (M-11): LatchSessionDisabled drops staged prebuilt bundle for this device and leaves 0 VRAM leaked.
			{
				const Step5GpuProceduralField fieldGen;
				const Step5GpuSyntheticOptions opt{};
				const auto h0 = Step5GpuMakeHalfLuma960x540(fieldGen, opt, 0);
				const auto h1 = Step5GpuMakeHalfLuma960x540(fieldGen, opt, 1);
				const auto flow0 = Step5GpuMakeFlow(opt, 0, h0, h1);

				VpSceneCamera::ReleasePrebuiltSceneCameraDeviceResources(dev.D3dDevice());
				VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
				const VpSceneCamera::PairInput in = Step5GpuMakePairInput(dev.Gpu(), 1u, 2u, 1u, flow0.get());
				Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu,
					L"M-11 precondition: initialize engine on dev.Gpu() so m_impl->device is bound");

				// Now stage a prebuilt bundle for the same D3D11 device while eng is alive.
				std::string preErr;
				Assert::IsTrue(VpSceneCamera::PrebuildSceneCameraDeviceResources(dev.D3dDevice(), &preErr),
					Step5GpuToWide("M-11: PrebuildSceneCameraDeviceResources failed: " + preErr).c_str());
				Assert::IsTrue(VpSceneCamera::HasPrebuiltSceneCameraDeviceResources(dev.D3dDevice()),
					L"M-11 precondition: staged prebuilt bundle must exist before fatal failure");
				Assert::IsTrue(Step5GpuCameraModelVramBytes() > 0u);

				// Fatal external failure -> LatchSessionDisabled MUST drop both live resources AND staged prebuilt bundle!
				eng.NoteExternalFailure("M-11 synthetic fatal device reset", true);
				Assert::IsTrue(eng.SessionDisabled(), L"M-11: fatal failure must latch SessionDisabled()");
				Assert::IsFalse(VpSceneCamera::HasPrebuiltSceneCameraDeviceResources(dev.D3dDevice()),
					L"M-11: LatchSessionDisabled must release staged prebuilt device resources");
				Assert::AreEqual(uint64_t(0), eng.AllocatedVramBytes());
				Assert::AreEqual(uint64_t(0), Step5GpuCameraModelVramBytes(),
					L"M-11: 0 bytes of kUserCameraModel VRAM may remain after LatchSessionDisabled");
			}

			// Part B (M-12): Device-scoped cache key mixes adapter/feature-level env tag and round-trips cleanly.
			{
				const uint64_t keyNull = VpSceneCamera::SceneCameraShaderCacheKey(nullptr);
				const uint64_t keyDev1 = VpSceneCamera::SceneCameraShaderCacheKey(dev.D3dDevice());
				const uint64_t keyDev2 = VpSceneCamera::SceneCameraShaderCacheKey(dev.D3dDevice());
				Assert::AreNotEqual(uint64_t(0), keyNull);
				Assert::AreNotEqual(uint64_t(0), keyDev1);
				Assert::AreEqual(keyDev1, keyDev2,
					L"M-12: SceneCameraShaderCacheKey(dev) must be deterministic for the same device");
				Assert::AreNotEqual(keyNull, keyDev1,
					L"M-12: SceneCameraShaderCacheKey(dev) must differ from SceneCameraShaderCacheKey(nullptr)");

				std::vector<uint8_t> devBlob;
				Assert::IsTrue(VpSceneCamera::SerializeSceneCameraShadersToPlCacheBlob(devBlob, dev.D3dDevice()) && !devBlob.empty(),
					L"M-12: SerializeSceneCameraShadersToPlCacheBlob(dev) must succeed");

				Step5GpuPlCacheGuard devCache;
				pl_cache_params cp = pl_cache_default_params;
				cp.max_object_size = VpWarmCacheMarker::kPlCacheObjectCapBytes;
				cp.max_total_size = VpWarmCacheMarker::kPlCacheTotalCapBytes;
				devCache.cache = pl_cache_create(&cp);
				Assert::IsNotNull(devCache.cache);
				Assert::IsTrue(pl_cache_load(devCache.cache, devBlob.data(), devBlob.size()) > 0);

				Assert::IsTrue(VpSceneCamera::HasSceneCameraShadersInPlCache(devCache.cache, dev.D3dDevice()),
					L"M-12: HasSceneCameraShadersInPlCache(cache, dev) must hit device-scoped bundle");
				Assert::IsFalse(VpSceneCamera::HasSceneCameraShadersInPlCache(devCache.cache, nullptr),
					L"M-12: HasSceneCameraShadersInPlCache(cache, nullptr) must miss device-scoped bundle");

				VpSceneCamera::ResetSceneCameraShaderCacheForTest();
				Assert::IsFalse(VpSceneCamera::AreSceneCameraShadersReady());
				std::string err;
				Assert::IsFalse(VpSceneCamera::TryLoadSceneCameraShadersFromPlCache(devCache.cache, &err, nullptr),
					L"M-12: TryLoad(cache, nullptr) must miss device-scoped bundle");
				Assert::IsFalse(VpSceneCamera::AreSceneCameraShadersReady());
				Assert::IsTrue(VpSceneCamera::TryLoadSceneCameraShadersFromPlCache(devCache.cache, &err, dev.D3dDevice()),
					Step5GpuToWide("M-12: TryLoad(cache, dev) failed: " + err).c_str());
				Assert::IsTrue(VpSceneCamera::AreSceneCameraShadersReady(),
					L"M-12: TryLoad(cache, dev) must restore shader readiness cleanly");
			}
		}

		// BH3-1 (GpuWarp): ReuseSamePair must NEVER bypass cut/fade/unknown/size/rate/split/flow guards
		// OR reuse stale FieldOutTex() when correctionMode, trustOption, or active crop changes.
		BEGIN_TEST_METHOD_ATTRIBUTE(BH3_1_ReuseSamePairRespectsAllGuardsModesAndCropChanges)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BH3_1_ReuseSamePairRespectsAllGuardsModesAndCropChanges)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{};
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(4); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < 4; ++i)
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows(3);
			for (int i = 0; i < 3; ++i)
				flows[static_cast<size_t>(i)] = Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]);

			std::vector<float> matcher120x68(120u * 68u * 4u, 0.0f);
			for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
			{
				matcher120x68[static_cast<size_t>(b) * 4u + 0u] = 6.25f;
				matcher120x68[static_cast<size_t>(b) * 4u + 1u] = -2.25f;
				matcher120x68[static_cast<size_t>(b) * 4u + 2u] = 1.0f;
			}

			auto makeFullFrameIn = [&](uint64_t fromSeq, uint64_t toSeq, const MotionAhead::Flow* fl) -> VpSceneCamera::PairInput {
				VpSceneCamera::PairInput in = Step5GpuMakePairInput(dev.Gpu(), fromSeq, toSeq, 1u, fl);
				in.pictureRect[0] = 0;
				in.pictureRect[1] = 0;
				in.pictureRect[2] = 1920;
				in.pictureRect[3] = 1080;
				in.pictureStatus = VpSceneCamera::PairPictureStatus::Known;
				return in;
			};

			VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
			auto prime34 = [&]() {
				eng.ForgetHistory("waiting");
				eng.SetCorrectionMode(VpSceneCamera::CorrectionMode::CameraRule);
				eng.SetTrustOption(VpSceneCamera::TrustOption::A_KeepMatcher);
				VpSceneCamera::PairOutput out{};
				for (int p = 0; p < 3; ++p)
				{
					const VpSceneCamera::PairInput in = makeFullFrameIn(
						static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), flows[static_cast<size_t>(p)].get());
					Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu,
						L"BH3-1 prime precondition: PrepareForPair must return RunGpu");
					Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
					pl_gpu_flush(dev.Gpu());
					Assert::IsTrue(eng.ExecutePreparedPair(in, out),
						L"BH3-1 prime precondition: ExecutePreparedPair must succeed");
				}
				Assert::IsTrue(out.fieldModified, L"BH3-1 prime precondition: pair 3->4 must be active");
				Assert::IsTrue(eng.LastPairActive(), L"BH3-1 prime precondition: LastPairActive() must be true");
			};

			const VpSceneCamera::PairInput base34 = makeFullFrameIn(3u, 4u, flows[2].get());

			// Positive control: identical (3, 4, era=1) MUST return ReuseSamePair and increment samePairReused.
			prime34();
			const uint64_t reused0 = eng.GetSilentReasonCounts().samePairReused;
			Assert::IsTrue(eng.PrepareForPair(base34) == VpSceneCamera::PrepareResult::ReuseSamePair,
				L"BH3-1 positive control: identical (3,4,era=1) must return ReuseSamePair");
			Assert::AreEqual(reused0 + 1u, eng.GetSilentReasonCounts().samePairReused,
				L"BH3-1 positive control: samePairReused must increment by 1");
			Assert::IsTrue(eng.LastPairActive(), L"BH3-1 positive control: ReuseSamePair keeps LastPairActive() true");

			// Case 1: u7Known = false on exact same (3, 4, era=1) -> Silent, NOT ReuseSamePair.
			{
				const uint64_t reusedBefore = eng.GetSilentReasonCounts().samePairReused;
				const uint64_t unknownBefore = eng.GetSilentReasonCounts().unknownSceneVerdict;
				VpSceneCamera::PairInput in = base34;
				in.u7Known = false;
				Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::Silent,
					L"BH3-1: u7Known=false on same pair (3,4) must return Silent, never ReuseSamePair");
				Assert::AreEqual(std::string("none: scene verdict unknown"), eng.StatusText());
				Assert::IsFalse(eng.LastPairActive());
				Assert::AreEqual(reusedBefore, eng.GetSilentReasonCounts().samePairReused);
				Assert::AreEqual(unknownBefore + 1u, eng.GetSilentReasonCounts().unknownSceneVerdict);
			}

			// Case 2: u7Cut = true on exact same (3, 4, era=1) -> Silent + WithdrawFromCut, NOT ReuseSamePair.
			{
				prime34();
				eng.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord rec4{};
				Assert::IsTrue(eng.RecordOf(4u, 1u, rec4) && rec4.valid,
					L"BH3-1 Case 2 precondition: valid record for seq 4 before cut");
				const uint64_t reusedBefore = eng.GetSilentReasonCounts().samePairReused;
				const uint64_t cutBefore = eng.GetSilentReasonCounts().cut;
				VpSceneCamera::PairInput in = base34;
				in.u7Cut = true;
				Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::Silent,
					L"BH3-1: u7Cut=true on same pair (3,4) must return Silent, never ReuseSamePair");
				Assert::AreEqual(std::string("none: waiting after a cut"), eng.StatusText());
				Assert::IsFalse(eng.RecordOf(4u, 1u, rec4),
					L"BH3-1: u7Cut=true on same pair (3,4) must withdraw record 4 via WithdrawFromCut");
				Assert::AreEqual(reusedBefore, eng.GetSilentReasonCounts().samePairReused);
				Assert::AreEqual(cutBefore + 1u, eng.GetSilentReasonCounts().cut);
			}

			// Case 3: u7Fade = true on exact same (3, 4, era=1) -> Silent, NOT ReuseSamePair.
			{
				prime34();
				const uint64_t reusedBefore = eng.GetSilentReasonCounts().samePairReused;
				const uint64_t fadeBefore = eng.GetSilentReasonCounts().fade;
				VpSceneCamera::PairInput in = base34;
				in.u7Fade = true;
				Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::Silent,
					L"BH3-1: u7Fade=true on same pair (3,4) must return Silent, never ReuseSamePair");
				Assert::AreEqual(std::string("none: off during a fade"), eng.StatusText());
				Assert::AreEqual(reusedBefore, eng.GetSilentReasonCounts().samePairReused);
				Assert::AreEqual(fadeBefore + 1u, eng.GetSilentReasonCounts().fade);
			}

			// Case 4a: filmRateHz = 60.0 on exact same (3, 4, era=1) -> Silent, NOT ReuseSamePair.
			{
				prime34();
				const uint64_t reusedBefore = eng.GetSilentReasonCounts().samePairReused;
				const uint64_t rateBefore = eng.GetSilentReasonCounts().unsupportedRate;
				VpSceneCamera::PairInput in = base34;
				in.filmRateHz = 60.0;
				Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::Silent,
					L"BH3-1: 60 Hz rate on same pair (3,4) must return Silent, never ReuseSamePair");
				Assert::AreEqual(std::string("none: not used at this frame rate"), eng.StatusText());
				Assert::AreEqual(reusedBefore, eng.GetSilentReasonCounts().samePairReused);
				Assert::AreEqual(rateBefore + 1u, eng.GetSilentReasonCounts().unsupportedRate);
			}

			// Case 4b: estSplit = true on exact same (3, 4, era=1) -> Silent, NOT ReuseSamePair.
			{
				prime34();
				const uint64_t reusedBefore = eng.GetSilentReasonCounts().samePairReused;
				const uint64_t splitBefore = eng.GetSilentReasonCounts().estSplit;
				VpSceneCamera::PairInput in = base34;
				in.estSplit = true;
				Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::Silent,
					L"BH3-1: estSplit=true on same pair (3,4) must return Silent, never ReuseSamePair");
				Assert::AreEqual(std::string("none: not used with split blocks"), eng.StatusText());
				Assert::AreEqual(reusedBefore, eng.GetSilentReasonCounts().samePairReused);
				Assert::AreEqual(splitBefore + 1u, eng.GetSilentReasonCounts().estSplit);
			}

			// Case 4c: flow = nullptr on exact same (3, 4, era=1) -> Silent, NOT ReuseSamePair.
			{
				prime34();
				const uint64_t reusedBefore = eng.GetSilentReasonCounts().samePairReused;
				const uint64_t lateBefore = eng.GetSilentReasonCounts().motionLate;
				VpSceneCamera::PairInput in = base34;
				in.flow = nullptr;
				Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::Silent,
					L"BH3-1: flow=nullptr on same pair (3,4) must return Silent, never ReuseSamePair");
				Assert::AreEqual(std::string("none: motion late"), eng.StatusText());
				Assert::AreEqual(reusedBefore, eng.GetSilentReasonCounts().samePairReused);
				Assert::AreEqual(lateBefore + 1u, eng.GetSilentReasonCounts().motionLate);
			}

			// Case 4d: unsupported size (1280x720) on exact same (3, 4, era=1) -> Silent, NOT ReuseSamePair.
			{
				prime34();
				const uint64_t reusedBefore = eng.GetSilentReasonCounts().samePairReused;
				const uint64_t sizeBefore = eng.GetSilentReasonCounts().unsupportedSize;
				VpSceneCamera::PairInput in = base34;
				in.outerWidth = 1280;
				in.outerHeight = 720;
				Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::Silent,
					L"BH3-1: unsupported 1280x720 size on same pair (3,4) must return Silent, never ReuseSamePair");
				Assert::AreEqual(std::string("none: not used at this size"), eng.StatusText());
				Assert::AreEqual(reusedBefore, eng.GetSilentReasonCounts().samePairReused);
				Assert::AreEqual(sizeBefore + 1u, eng.GetSilentReasonCounts().unsupportedSize);
			}

			// Case 5a: Changing correctionMode (CameraRule -> None) on exact same (3, 4, era=1) MUST NOT ReuseSamePair.
			{
				prime34();
				const uint64_t reusedBefore = eng.GetSilentReasonCounts().samePairReused;
				eng.SetCorrectionMode(VpSceneCamera::CorrectionMode::None);
				Assert::IsTrue(eng.PrepareForPair(base34) == VpSceneCamera::PrepareResult::RunGpu,
					L"BH3-1: changing correctionMode on same pair (3,4) must return RunGpu, never ReuseSamePair");
				Assert::AreEqual(reusedBefore, eng.GetSilentReasonCounts().samePairReused);
				Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
				pl_gpu_flush(dev.Gpu());
				VpSceneCamera::PairOutput out{};
				Assert::IsTrue(eng.ExecutePreparedPair(base34, out));
				Assert::IsFalse(out.fieldModified,
					L"BH3-1: CorrectionMode::None re-run must not report fieldModified");
				Assert::IsFalse(eng.LastPairActive());
			}

			// Case 5b: Changing trustOption (A_KeepMatcher -> B_ErrorAtMost02) on exact same (3, 4, era=1) MUST NOT ReuseSamePair.
			{
				prime34();
				const uint64_t reusedBefore = eng.GetSilentReasonCounts().samePairReused;
				eng.SetTrustOption(VpSceneCamera::TrustOption::B_ErrorAtMost02);
				Assert::IsTrue(eng.PrepareForPair(base34) == VpSceneCamera::PrepareResult::RunGpu,
					L"BH3-1: changing trustOption on same pair (3,4) must return RunGpu, never ReuseSamePair");
				Assert::AreEqual(reusedBefore, eng.GetSilentReasonCounts().samePairReused);
				Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
				pl_gpu_flush(dev.Gpu());
				VpSceneCamera::PairOutput out{};
				Assert::IsTrue(eng.ExecutePreparedPair(base34, out));
				Assert::IsTrue(out.auxValid, L"BH3-1 Case 5b: trustOption change execute must mark auxValid");
				Assert::IsFalse(out.samePairReused, L"BH3-1 Case 5b: trustOption change execute must not report samePairReused");
				Assert::AreEqual(eng.LastFieldModified(), out.fieldModified);
				Assert::IsTrue(eng.LastPairActive() == out.fieldModified,
					L"BH3-1 Case 5b: LastPairActive must match dispatched fieldModified");
			}

			// Case 6: Crop hysteresis check on exact same (3, 4, era=1):
			//   - <= 8 px jitter ({0, 4, 1920, 1080}) keeps activeRect unchanged -> ReuseSamePair.
			//   - > 8 px shift (letterbox {0, 140, 1920, 940}) changes activeRect -> RunGpu (NEVER ReuseSamePair).
			//   - EmptyDisjoint ({0, 0, 0, 0}) -> Silent (NEVER ReuseSamePair).
			{
				prime34();
				const uint64_t reusedBeforeJitter = eng.GetSilentReasonCounts().samePairReused;
				VpSceneCamera::PairInput jitterIn = base34;
				jitterIn.pictureRect[1] = 4; // within ±8 px dead-band -> activeRect unchanged
				Assert::IsTrue(eng.PrepareForPair(jitterIn) == VpSceneCamera::PrepareResult::ReuseSamePair,
					L"BH3-1 control: <= 8 px crop jitter leaves activeRect identical and reuses pair");
				Assert::AreEqual(reusedBeforeJitter + 1u, eng.GetSilentReasonCounts().samePairReused);

				const uint64_t reusedBeforeShift = eng.GetSilentReasonCounts().samePairReused;
				VpSceneCamera::PairInput cropShiftedIn = base34;
				cropShiftedIn.pictureRect[0] = 0;
				cropShiftedIn.pictureRect[1] = 140;
				cropShiftedIn.pictureRect[2] = 1920;
				cropShiftedIn.pictureRect[3] = 940;
				cropShiftedIn.pictureStatus = VpSceneCamera::PairPictureStatus::Known;
				Assert::IsTrue(eng.PrepareForPair(cropShiftedIn) == VpSceneCamera::PrepareResult::RunGpu,
					L"BH3-1: > 8 px crop shift on same pair (3,4) must return RunGpu, never ReuseSamePair");
				Assert::AreEqual(reusedBeforeShift, eng.GetSilentReasonCounts().samePairReused);
				Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
				pl_gpu_flush(dev.Gpu());
				VpSceneCamera::PairOutput out{};
				Assert::IsTrue(eng.ExecutePreparedPair(cropShiftedIn, out));
				Assert::IsFalse(out.fieldModified,
					L"BH3-1: > 8 px crop shift must reset temporal history instead of reusing stale FieldOutTex()");

				prime34();
				const uint64_t reusedBeforeDisjoint = eng.GetSilentReasonCounts().samePairReused;
				const uint64_t emptyBefore = eng.GetSilentReasonCounts().emptyPictureArea;
				VpSceneCamera::PairInput disjointIn = base34;
				disjointIn.pictureRect[0] = 0;
				disjointIn.pictureRect[1] = 0;
				disjointIn.pictureRect[2] = 0;
				disjointIn.pictureRect[3] = 0;
				disjointIn.pictureStatus = VpSceneCamera::PairPictureStatus::EmptyDisjoint;
				Assert::IsTrue(eng.PrepareForPair(disjointIn) == VpSceneCamera::PrepareResult::Silent,
					L"BH3-1: EmptyDisjoint crop on same pair (3,4) must return Silent, never ReuseSamePair");
				Assert::AreEqual(reusedBeforeDisjoint, eng.GetSilentReasonCounts().samePairReused);
				Assert::AreEqual(emptyBefore + 1u, eng.GetSilentReasonCounts().emptyPictureArea);
			}
		}

		// BH3-2 (GpuWarp): Prebuild completing during StepSpreadInit OR after SceneCameraEngine is already
		// ready must immediately drop the orphaned ~27 MB staged bundle so VRAM is never doubled (~54 MB).
		BEGIN_TEST_METHOD_ATTRIBUTE(BH3_2_PrebuildCompletingDuringOrAfterSpreadInitNeverLeaksVram)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BH3_2_PrebuildCompletingDuringOrAfterSpreadInitNeverLeaksVram)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuScopedPrebuildCleanup prebuildCleanup(dev.D3dDevice());
			Step5GpuEnsureShadersWarmedUp();

			VpSceneCamera::ReleasePrebuiltSceneCameraDeviceResources(dev.D3dDevice());
			Assert::IsFalse(VpSceneCamera::HasPrebuiltSceneCameraDeviceResources(dev.D3dDevice()));
			Assert::AreEqual(uint64_t(0), Step5GpuCameraModelVramBytes());

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{};
			const auto h0 = Step5GpuMakeHalfLuma960x540(fieldGen, opt, 0);
			const auto h1 = Step5GpuMakeHalfLuma960x540(fieldGen, opt, 1);
			const auto h2 = Step5GpuMakeHalfLuma960x540(fieldGen, opt, 2);
			const auto flow01 = Step5GpuMakeFlow(opt, 0, h0, h1);
			const auto flow12 = Step5GpuMakeFlow(opt, 1, h1, h2);
			const std::vector<float> matcher120x68(120u * 68u * 4u, 0.0f);

			{
				VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
				eng.SetPreferAsyncOrSpreadInit(true);
				const VpSceneCamera::PairInput in12 = Step5GpuMakePairInput(dev.Gpu(), 1u, 2u, 1u, flow01.get());
				const VpSceneCamera::PairInput in23 = Step5GpuMakePairInput(dev.Gpu(), 2u, 3u, 1u, flow12.get());

				// Part A: Drive partial StepSpreadInit (5 steps -> spreadActive == true, ready == false).
				for (int step = 0; step < 5; ++step)
				{
					Assert::IsTrue(eng.PrepareForPair(in12) == VpSceneCamera::PrepareResult::Silent,
						L"BH3-2 precondition: partial StepSpreadInit must remain Silent");
					Assert::AreEqual(std::string("none: warming up"), eng.StatusText());
				}
				Assert::AreEqual(uint64_t(5), eng.GetTimingTelemetry().spreadInitSteps,
					L"BH3-2 precondition: exactly 5 spread-init steps must have run");

				// Background prebuild finishes WHILE StepSpreadInit is still in progress!
				std::string preErr;
				Assert::IsTrue(VpSceneCamera::PrebuildSceneCameraDeviceResources(dev.D3dDevice(), &preErr),
					Step5GpuToWide("BH3-2 Part A Prebuild failed: " + preErr).c_str());
				Assert::IsTrue(VpSceneCamera::HasPrebuiltSceneCameraDeviceResources(dev.D3dDevice()),
					L"BH3-2 Part A precondition: staged bundle must exist mid-StepSpreadInit");
				Assert::IsTrue(Step5GpuCameraModelVramBytes() > 0u,
					L"BH3-2 Part A precondition: staged bundle must declare kUserCameraModel VRAM");

				// Complete remaining StepSpreadInit steps.
				bool becameReady = false;
				for (int step = 0; step < 64; ++step)
				{
					const VpSceneCamera::PrepareResult res = eng.PrepareForPair(in12);
					if (res == VpSceneCamera::PrepareResult::RunGpu)
					{
						becameReady = true;
						break;
					}
					Assert::IsTrue(res == VpSceneCamera::PrepareResult::Silent);
				}
				Assert::IsTrue(becameReady, L"BH3-2 Part A: StepSpreadInit must finish within 64 steps");
				Assert::AreEqual(uint64_t(0), eng.GetTimingTelemetry().prebuiltAdoptions,
					L"BH3-2 Part A: engine must finish its active StepSpreadInit (not Path 1 adopt)");
				Assert::IsFalse(VpSceneCamera::HasPrebuiltSceneCameraDeviceResources(dev.D3dDevice()),
					L"BH3-2 Part A: completing StepSpreadInit must immediately drop the orphaned prebuilt bundle");
				Assert::IsTrue(eng.AllocatedVramBytes() > 0u);
				Assert::AreEqual(eng.AllocatedVramBytes(), Step5GpuCameraModelVramBytes(),
					L"BH3-2 Part A: kUserCameraModel VRAM must equal single ~27 MB engine footprint (never ~54 MB)");

				// Execute pair 1->2 so engine is running and ready == true.
				Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
				pl_gpu_flush(dev.Gpu());
				VpSceneCamera::PairOutput out{};
				Assert::IsTrue(eng.ExecutePreparedPair(in12, out));

				// Part B: Background prebuild completes AFTER engine is already ready == true!
				Assert::IsTrue(VpSceneCamera::PrebuildSceneCameraDeviceResources(dev.D3dDevice(), &preErr),
					Step5GpuToWide("BH3-2 Part B Prebuild failed: " + preErr).c_str());
				Assert::IsTrue(VpSceneCamera::HasPrebuiltSceneCameraDeviceResources(dev.D3dDevice()),
					L"BH3-2 Part B precondition: post-ready staged bundle must exist before next PrepareForPair");
				Assert::IsTrue(Step5GpuCameraModelVramBytes() > eng.AllocatedVramBytes(),
					L"BH3-2 Part B negative proof: staged bundle temporarily raises VRAM above single engine allocation");

				// Next PrepareForPair hits EnsureInitialized fast path (ready && gpu == activeGpu) -> drops orphan!
				Assert::IsTrue(eng.PrepareForPair(in23) == VpSceneCamera::PrepareResult::RunGpu,
					L"BH3-2 Part B: EnsureInitialized fast path must return RunGpu");
				Assert::IsFalse(VpSceneCamera::HasPrebuiltSceneCameraDeviceResources(dev.D3dDevice()),
					L"BH3-2 Part B: EnsureInitialized fast path must immediately drop the orphaned prebuilt bundle");
				Assert::AreEqual(eng.AllocatedVramBytes(), Step5GpuCameraModelVramBytes(),
					L"BH3-2 Part B: kUserCameraModel VRAM must drop back to exact single ~27 MB engine footprint");
			}

			Assert::AreEqual(uint64_t(0), Step5GpuCameraModelVramBytes(),
				L"BH3-2: destroying SceneCameraEngine must leave kUserCameraModel VRAM at exact 0 bytes");
		}

		// BH3-4 (GpuWarp): A delayed async readback from an earlier pair must NEVER overwrite a newer
		// silent status ("none: scene verdict unknown" / "none: warming up") set after EnqueueReadback,
		// while subsequent active/warmup pairs with matching statusSeq DO update StatusText() normally.
		BEGIN_TEST_METHOD_ATTRIBUTE(BH3_4_DelayedAsyncReadbackNeverClobbersNewerSilentStatus)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BH3_4_DelayedAsyncReadbackNeverClobbersNewerSilentStatus)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{};
			constexpr int kFrames = 7; // Pairs 1->2 .. 6->7
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(kFrames); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < kFrames; ++i)
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < kFrames - 1; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			std::vector<float> matcher120x68(120u * 68u * 4u, 0.0f);
			for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
			{
				matcher120x68[static_cast<size_t>(b) * 4u + 0u] = 6.25f;
				matcher120x68[static_cast<size_t>(b) * 4u + 1u] = -2.25f;
				matcher120x68[static_cast<size_t>(b) * 4u + 2u] = 1.0f;
			}

			VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
			auto runPairNoFlush = [&](uint64_t fromSeq, uint64_t toSeq, const MotionAhead::Flow* fl, VpSceneCamera::PairOutput& out) {
				const VpSceneCamera::PairInput in = Step5GpuMakePairInput(dev.Gpu(), fromSeq, toSeq, 1u, fl);
				Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
				Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
				pl_gpu_flush(dev.Gpu());
				Assert::IsTrue(eng.ExecutePreparedPair(in, out));
			};

			// Part A: Warmup pair (1->2, expectedActive == false) readback pending -> pair (2->3) u7Known == false
			// sets "none: scene verdict unknown" -> FlushReadbacksForTest() must NOT clobber back to "none: waiting"!
			VpSceneCamera::PairOutput out12{};
			runPairNoFlush(1u, 2u, flows[0].get(), out12);
			Assert::IsFalse(out12.fieldModified, L"BH3-4 Part A precondition: pair 1->2 is warmup (expectedActive == false)");

			VpSceneCamera::PairInput unknown23 = Step5GpuMakePairInput(dev.Gpu(), 2u, 3u, 1u, flows[1].get());
			unknown23.u7Known = false;
			Assert::IsTrue(eng.PrepareForPair(unknown23) == VpSceneCamera::PrepareResult::Silent);
			Assert::AreEqual(std::string("none: scene verdict unknown"), eng.StatusText());

			eng.FlushReadbacksForTest();
			Assert::AreEqual(std::string("none: scene verdict unknown"), eng.StatusText(),
				L"BH3-4 Part A: delayed warmup readback from (1->2) must NEVER clobber 'none: scene verdict unknown'");

			// Part B (Negative control): retrying (2->3) and advancing (3->4) with u7Known == true DOES update StatusText!
			VpSceneCamera::PairOutput out23{};
			runPairNoFlush(2u, 3u, flows[1].get(), out23);
			Assert::IsFalse(out23.fieldModified, L"BH3-4 Part B: pair 2->3 is warmup pair 2");
			eng.FlushReadbacksForTest();
			Assert::AreEqual(std::string("none: waiting"), eng.StatusText(),
				L"BH3-4 negative control: current-statusSeq warmup readback must update status to 'none: waiting'");

			VpSceneCamera::PairOutput out34{};
			runPairNoFlush(3u, 4u, flows[2].get(), out34);
			Assert::IsTrue(out34.fieldModified, L"BH3-4 Part B: pair 3->4 must be active");
			eng.FlushReadbacksForTest();
			Assert::IsTrue(eng.StatusText().rfind("on, solid ", 0) == 0,
				Step5GpuToWide("BH3-4 negative control: active pair 3->4 flush must report 'on, solid ...', got: " + eng.StatusText()).c_str());
			Assert::AreEqual(uint64_t(1), eng.GetSilentReasonCounts().activePairs);

			// Part C: Active pair (4->5, expectedActive == true) readback pending -> pair (5->6) u7Known == false
			// -> FlushReadbacksForTest() completes record 5 (activePairs == 2) yet preserves "none: scene verdict unknown"!
			VpSceneCamera::PairOutput out45{};
			runPairNoFlush(4u, 5u, flows[3].get(), out45);
			Assert::IsTrue(out45.fieldModified, L"BH3-4 Part C precondition: pair 4->5 is active");

			VpSceneCamera::PairInput unknown56 = Step5GpuMakePairInput(dev.Gpu(), 5u, 6u, 1u, flows[4].get());
			unknown56.u7Known = false;
			Assert::IsTrue(eng.PrepareForPair(unknown56) == VpSceneCamera::PrepareResult::Silent);
			Assert::AreEqual(std::string("none: scene verdict unknown"), eng.StatusText());

			eng.FlushReadbacksForTest();
			VpSceneCamera::SceneCameraRecord rec5{};
			Assert::IsTrue(eng.RecordOf(5u, 1u, rec5) && rec5.valid,
				L"BH3-4 Part C: FlushReadbacksForTest must still commit pair 4->5 record");
			Assert::AreEqual(uint64_t(2), eng.GetSilentReasonCounts().activePairs);
			Assert::AreEqual(std::string("none: scene verdict unknown"), eng.StatusText(),
				L"BH3-4 Part C: delayed active readback from (4->5) must NEVER clobber 'none: scene verdict unknown'");

			// Part D: Active pair (5->6) readback pending -> newer "none: warming up" status -> FlushReadbacksForTest()
			// must NOT clobber "none: warming up" back to "on, solid ...".
			{
				VpSceneCamera::PairOutput out56{};
				runPairNoFlush(5u, 6u, flows[4].get(), out56);
				Assert::IsTrue(out56.fieldModified, L"BH3-4 Part D precondition: retried pair 5->6 is active");

				struct ScopedShaderRestore
				{
					~ScopedShaderRestore() { Step5GpuEnsureShadersWarmedUp(); }
				} shaderRestore;
				VpSceneCamera::ResetSceneCameraShaderCacheForTest();
				const VpSceneCamera::PairInput in67 = Step5GpuMakePairInput(dev.Gpu(), 6u, 7u, 1u, flows[5].get());
				Assert::IsTrue(eng.PrepareForPair(in67) == VpSceneCamera::PrepareResult::Silent);
				Assert::AreEqual(std::string("none: warming up"), eng.StatusText());

				eng.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord rec6{};
				Assert::IsTrue(eng.RecordOf(6u, 1u, rec6) && rec6.valid,
					L"BH3-4 Part D: FlushReadbacksForTest must still commit pair 5->6 record");
				Assert::AreEqual(uint64_t(3), eng.GetSilentReasonCounts().activePairs);
				Assert::AreEqual(std::string("none: warming up"), eng.StatusText(),
					L"BH3-4 Part D: delayed active readback from (5->6) must NEVER clobber 'none: warming up'");
			}
		}

		// BH3-5 (GpuWarp): On a primed active GPU SceneCameraEngine, receiving a Flow with valid NVOF
		// forward/backward vectors but missing lumaFrom/lumaTo reports "none: camera luma pending"
		// (cameraLumaPending == 1, motionLate == 0) and clears active temporal history, whereas flow == nullptr
		// reports "none: motion late" (motionLate == 1).
		BEGIN_TEST_METHOD_ATTRIBUTE(BH3_5_MissingCameraLumaOnLiveGpuEngineReportsPendingAndClearsHistory)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BH3_5_MissingCameraLumaOnLiveGpuEngineReportsPendingAndClearsHistory)
		{
			Step5GpuVramResetGuard vramGuard;
			Step5GpuDevice dev;
			Assert::IsTrue(dev.Create(false), Step5GpuToWide("Failed creating D3D11_1 device: " + dev.adapterName).c_str());
			Step5GpuEnsureShadersWarmedUp();

			const Step5GpuProceduralField fieldGen;
			const Step5GpuSyntheticOptions opt{};
			constexpr int kFrames = 7;
			std::vector<std::shared_ptr<std::vector<uint8_t>>> halfs(kFrames); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			for (int i = 0; i < kFrames; ++i)
				halfs[static_cast<size_t>(i)] = Step5GpuMakeHalfLuma960x540(fieldGen, opt, i);
			std::vector<std::shared_ptr<MotionAhead::Flow>> flows;
			for (int i = 0; i < kFrames - 1; ++i)
				flows.push_back(Step5GpuMakeFlow(opt, i, halfs[static_cast<size_t>(i)], halfs[static_cast<size_t>(i + 1)]));

			std::vector<float> matcher120x68(120u * 68u * 4u, 0.0f);
			for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
			{
				matcher120x68[static_cast<size_t>(b) * 4u + 0u] = 6.25f;
				matcher120x68[static_cast<size_t>(b) * 4u + 1u] = -2.25f;
				matcher120x68[static_cast<size_t>(b) * 4u + 2u] = 1.0f;
			}

			VpSceneCamera::SceneCameraEngine eng(dev.Gpu());
			VpSceneCamera::PairOutput out{};
			for (int p = 0; p < 3; ++p)
			{
				const VpSceneCamera::PairInput in = Step5GpuMakePairInput(
					dev.Gpu(), static_cast<uint64_t>(p + 1), static_cast<uint64_t>(p + 2), 1u, flows[static_cast<size_t>(p)].get());
				Assert::IsTrue(eng.PrepareForPair(in) == VpSceneCamera::PrepareResult::RunGpu);
				Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
				pl_gpu_flush(dev.Gpu());
				Assert::IsTrue(eng.ExecutePreparedPair(in, out));
			}
			Assert::IsTrue(out.fieldModified && eng.LastPairActive(), L"BH3-5 GPU precondition: pair 3->4 active");
			eng.FlushReadbacksForTest();
			Assert::IsTrue(eng.StatusText().rfind("on, solid ", 0) == 0);

			// Pair 4->5: valid forward/backward NVOF vectors but missing shared lumaFrom/lumaTo.
			MotionAhead::Flow noLumaFlow = *flows[3];
			noLumaFlow.lumaFrom.reset();
			noLumaFlow.lumaTo.reset();
			const VpSceneCamera::PairInput pendingIn = Step5GpuMakePairInput(dev.Gpu(), 4u, 5u, 1u, &noLumaFlow);
			Assert::IsTrue(eng.PrepareForPair(pendingIn) == VpSceneCamera::PrepareResult::Silent,
				L"BH3-5 GPU: missing shared luma must return Silent");
			Assert::AreEqual(std::string("none: camera luma pending"), eng.StatusText(),
				L"BH3-5 GPU: status must be 'none: camera luma pending', not 'none: motion late'");
			Assert::AreEqual(uint64_t(1), eng.GetSilentReasonCounts().cameraLumaPending);
			Assert::AreEqual(uint64_t(0), eng.GetSilentReasonCounts().motionLate);
			Assert::IsFalse(eng.LastPairActive());

			// Next complete pair 5->6 starts fresh warmup pair 1 because camera luma pending clears temporal history.
			const VpSceneCamera::PairInput recoverIn = Step5GpuMakePairInput(dev.Gpu(), 5u, 6u, 1u, flows[4].get());
			Assert::IsTrue(eng.PrepareForPair(recoverIn) == VpSceneCamera::PrepareResult::RunGpu);
			Step5GpuUploadRgba32f(dev.Gpu(), eng.FieldInTex(), matcher120x68);
			pl_gpu_flush(dev.Gpu());
			Assert::IsTrue(eng.ExecutePreparedPair(recoverIn, out));
			Assert::IsFalse(out.fieldModified,
				L"BH3-5 GPU: pair after camera luma pending must start fresh warmup (history cleared)");

			// Negative control: flow == nullptr with opticalFlowEnabled == true reports "none: motion late" (motionLate == 1).
			const VpSceneCamera::PairInput lateIn = Step5GpuMakePairInput(dev.Gpu(), 6u, 7u, 1u, nullptr);
			Assert::IsTrue(eng.PrepareForPair(lateIn) == VpSceneCamera::PrepareResult::Silent);
			Assert::AreEqual(std::string("none: motion late"), eng.StatusText(),
				L"BH3-5 GPU negative control: null flow must report 'none: motion late'");
			Assert::AreEqual(uint64_t(1), eng.GetSilentReasonCounts().motionLate);
			Assert::AreEqual(uint64_t(1), eng.GetSilentReasonCounts().cameraLumaPending);
		}
	};
}
