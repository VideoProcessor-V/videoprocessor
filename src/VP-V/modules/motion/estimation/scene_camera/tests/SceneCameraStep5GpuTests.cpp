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
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/MotionWarmupJob.h>
#include <VP-V/modules/motion/estimation/SceneCameraFill.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/motion/estimation/scene_camera/CardCameraRunner.h>
#include <VP-V/modules/motion/estimation/scene_camera/SceneCameraEngine.h>
#include <VP-V/modules/motion/estimation/scene_camera/SceneCameraInput.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/cache.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/gpu.h>
#include <libplacebo/log.h>
#include <libplacebo/renderer.h>

#include <d3d11_1.h>
#include <wrl/client.h>

#include "CppUnitTest.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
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

		std::vector<float> Step5GpuDownloadRgba32f(pl_gpu gpu, pl_tex tex)
		{
			Assert::IsNotNull(tex, L"Step5GpuDownloadRgba32f received null texture");
			const int w = tex->params.w;
			const int h = tex->params.h;
			std::vector<float> out(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0.0f);
			if (tex->params.host_readable && tex->params.format &&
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
			in.u7Cut = false;
			in.u7Fade = false;
			in.isRepeat = false;
			in.flow = flow;
			return in;
		}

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

			// Phase A: Before warm-up (when process-wide blob cache is cold), engine stays silent with 0 MB VRAM.
			if (!VpSceneCamera::AreSceneCameraShadersReady())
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

			// Phase C: Zero-wait 4-slot async readback ring across 8 rapid back-to-back pairs + failure visibility.
			{
				VpSceneCamera::SceneCameraEngine engine(dev.Gpu());
				const std::vector<float> matcherField(
					static_cast<size_t>(VpSceneCamera::kMatcherFieldCols) * static_cast<size_t>(VpSceneCamera::kMatcherFieldRows) * 4u,
					0.0f);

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
				}
				Assert::AreEqual(uint64_t(0), engine.ReadbackErrorCount(), L"async readback ring must have 0 errors");
				Assert::AreEqual(uint64_t(0), engine.ExecuteFailureCount(), L"0 execute failures expected");
				Assert::IsTrue(engine.AllocatedVramBytes() > 0, L"active engine must report positive VRAM bytes");

				// Synchronous test drain: latest pair's record must decode cleanly with accurate pan.
				engine.FlushReadbacksForTest();
				VpSceneCamera::SceneCameraRecord rec{};
				Assert::IsTrue(engine.RecordOf(9, 1, rec), L"latest pair 8->9 record must be available after FlushReadbacksForTest");
				float dx = 0.0f, dy = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionForward(rec, 0.0f, 0.0f, dx, dy, false));
				Assert::AreEqual(kStep5PanDx1080, dx, 0.35f, L"fitted dx matches synthetic pan");
				Assert::AreEqual(kStep5PanDy1080, dy, 0.35f, L"fitted dy matches synthetic pan");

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
				Assert::IsTrue(warp1080.Estimate(frames1080[0]->planes, frames1080[1]->planes, -1, false));

				warp4K.SetExternalFlow(flows[0]);
				warp4K.SetSceneCameraMeta(1, 3840, 2160, true, false);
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
				Assert::IsTrue(warp1080.Estimate(frames1080[static_cast<size_t>(p)]->planes,
					frames1080[static_cast<size_t>(p + 1)]->planes, -1, false));

				warp4K.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warp4K.SetSceneCameraMeta(1, 3840, 2160, true, false);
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
				Assert::IsTrue(warpRule.Estimate(frames[static_cast<size_t>(p)]->planes,
					frames[static_cast<size_t>(p + 1)]->planes, 0, false));

				warpNone.SetExternalFlow(flows[static_cast<size_t>(p)]);
				warpNone.SetSceneCameraMeta(1, 1920, 1080, false, false);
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
	};
}
