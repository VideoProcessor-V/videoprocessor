// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

// Milestone 2 Independent Red-Team Adversarial & D3D11 CS 5.0 GPU Parity Test Suite:
//  1. Default-OFF & OriginalPathway 0 B VRAM / 0 dispatches invariance + 16.39 KiB (<= 32 KiB) 4K VRAM budget.
//  2. CPU vs D3D11 CS 5.0 GPU parity (WARP + Hardware GPU) across all 6 synthetic sports scenes + causal two-back
//     + P4 fade normalization + 3-slot async ring + all 5 negative controls (0 false locks).
//  3. Multi-ball simultaneous tracking (>= 3 distinct simultaneous balls: Ballistic lob + opposite dark LinearGlide
//     ground pass + colored diagonal ball) across CPU & GPU without mutual suppression or ID collapse.
//  4. Targeted Red-Team traps for audit findings:
//      - HIGH-1: Grainy frame with !hasGrain && uniformGrainSigma < 0 (GPU stratified Camera-block MAD vs sigma=0 control).
//      - HIGH-2: Isoluminant colored ball (|Delta Y| == 0) waking csResidualDormantChroma vs luma-only negative control.
//      - HIGH-3: Multi-cell (5-cell) hysteresis BFS across 4 halo boundaries + workspace cleanliness after CPU DetectFastObjectBlobs.
//      - LOW-1:  Normal sceneDiscontinuity / !camPrevUsable abstentions keep GpuFailure::None.
//      - Speedup #3/#4: 8-DOF perspective broadcast homography exercising widened fitsSharedTile + 2.39:1 bar early-outs.
//  5. Non-flaky Hardware GPU (RTX 3050 Ti) D3D11 timestamp diagnostic benchmark (4K60 Active/Dormant, 1080p60 Active/Dormant,
//     4K60 2-Ball Active, and exact allocated VRAM bytes).
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectFallbacks.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectGpu.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectOverlay.h>
#include <VP-V/modules/motion/estimation/fast_objects/tests/FastObjectSynthScenes.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		struct D3D11Backend
		{
			ComPtr<ID3D11Device> device;
			ComPtr<ID3D11DeviceContext> context;
			std::string name;
			std::string reason;
			bool isHardware = false;
			bool available = false;
		};

		struct GpuTestRig
		{
			D3D11Backend warp;
			D3D11Backend hardware;
			bool warpInitialized = false;
			bool hardwareInitialized = false;
		};

		bool HardwareGpuOptedIn()
		{
			return ExtendedRangeGpuProbe::OnHardwareGpu();
		}

		// Released explicitly in TEST_CLASS_CLEANUP (never under the DLL unload loader lock).
		std::unique_ptr<GpuTestRig>& GlobalRigSlot()
		{
			static std::unique_ptr<GpuTestRig> sRig;
			return sRig;
		}

		const GpuTestRig& EnsureGpuTestRig(bool needHardware = false)
		{
			std::unique_ptr<GpuTestRig>& slot = GlobalRigSlot();
			if (!slot)
				slot.reset(new GpuTestRig());

			const bool onHw = ExtendedRangeGpuProbe::OnHardwareGpu();
			const bool wantHardware = needHardware || HardwareGpuOptedIn();
			if (slot->warpInitialized && (!wantHardware || slot->hardwareInitialized))
				return *slot;

			const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };

			// 1. Create hardware D3D11 CS 5.0 device via CreateTestD3d11Device when OnHardwareGpu() is true
			//    (or SelectHardwareAdapter + D3D11CreateDevice when needHardware is forced under VP_TEST_GPU=warp).
			if (wantHardware && !slot->hardwareInitialized)
			{
				D3D_FEATURE_LEVEL gotLevel = D3D_FEATURE_LEVEL_11_0;
				std::string devName;
				HRESULT hr = E_FAIL;
				if (onHw)
				{
					hr = ExtendedRangeGpuProbe::CreateTestD3d11Device(
						0, levels, 2, &slot->hardware.device, &gotLevel, &slot->hardware.context, &devName);
					if (FAILED(hr) && hr != DXGI_ERROR_NOT_FOUND)
					{
						hr = ExtendedRangeGpuProbe::CreateTestD3d11Device(
							0, levels + 1, 1, &slot->hardware.device, &gotLevel, &slot->hardware.context, &devName);
					}
				}
				else
				{
					IDXGIAdapter1* adapter = nullptr;
					if (ExtendedRangeGpuProbe::SelectHardwareAdapter(&adapter, nullptr, &devName))
					{
						hr = D3D11CreateDevice(
							adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
							levels, 2, D3D11_SDK_VERSION,
							&slot->hardware.device, &gotLevel, &slot->hardware.context);
						if (FAILED(hr))
						{
							hr = D3D11CreateDevice(
								adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
								levels + 1, 1, D3D11_SDK_VERSION,
								&slot->hardware.device, &gotLevel, &slot->hardware.context);
						}
						adapter->Release();
					}
					else if (!ExtendedRangeGpuProbe::ReadTestAdapterFilter().empty())
					{
						hr = DXGI_ERROR_NOT_FOUND;
					}
					else
					{
						devName = "default hardware adapter";
						hr = D3D11CreateDevice(
							nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
							levels, 2, D3D11_SDK_VERSION,
							&slot->hardware.device, &gotLevel, &slot->hardware.context);
						if (FAILED(hr))
						{
							hr = D3D11CreateDevice(
								nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
								levels + 1, 1, D3D11_SDK_VERSION,
								&slot->hardware.device, &gotLevel, &slot->hardware.context);
						}
					}
				}
				if (SUCCEEDED(hr) && slot->hardware.device && slot->hardware.context)
				{
					slot->hardware.name = devName;
					slot->hardware.isHardware = true;
					slot->hardware.available = true;
				}
				else
				{
					char hrBuf[32] = {};
					std::snprintf(hrBuf, sizeof(hrBuf), "0x%08lX", static_cast<unsigned long>(hr));
					slot->hardware.reason = "D3D11 hardware device unavailable: "
						+ (devName.empty() ? std::string("<unknown>") : devName)
						+ " (hr=" + hrBuf + ")";
				}
				slot->hardwareInitialized = true;
			}

			// 2. When OnHardwareGpu() is true, do NOT create a duplicate hardware device inside slot->warp;
			//    alias slot->warp to slot->hardware so existing rig.warp.available checks share the single device.
			//    When OnHardwareGpu() is false, create the WARP software CS 5.0 device via CreateTestD3d11Device.
			if (!slot->warpInitialized)
			{
				if (onHw)
				{
					slot->warp = slot->hardware;
				}
				else
				{
					D3D_FEATURE_LEVEL gotLevel = D3D_FEATURE_LEVEL_11_0;
					std::string devName;
					HRESULT hr = ExtendedRangeGpuProbe::CreateTestD3d11Device(
						0, levels, 2, &slot->warp.device, &gotLevel, &slot->warp.context, &devName);
					if (FAILED(hr))
					{
						hr = ExtendedRangeGpuProbe::CreateTestD3d11Device(
							0, levels + 1, 1, &slot->warp.device, &gotLevel, &slot->warp.context, &devName);
					}
					if (SUCCEEDED(hr) && slot->warp.device && slot->warp.context)
					{
						slot->warp.name = "WARP";
						slot->warp.isHardware = false;
						slot->warp.available = true;
					}
					else
					{
						char hrBuf[32] = {};
						std::snprintf(hrBuf, sizeof(hrBuf), "0x%08lX", static_cast<unsigned long>(hr));
						slot->warp.reason = "D3D11 WARP CS 5.0 device unavailable: "
							+ (devName.empty() ? std::string("<unknown>") : devName)
							+ " (hr=" + hrBuf + ")";
					}
				}
				slot->warpInitialized = true;
			}

			return *slot;
		}

		std::vector<const D3D11Backend*> ActiveBackends(const GpuTestRig& rig)
		{
			std::vector<const D3D11Backend*> list;
			if (ExtendedRangeGpuProbe::OnHardwareGpu())
			{
				if (rig.hardware.available)
					list.push_back(&rig.hardware);
				return list;
			}
			if (rig.warp.available)
				list.push_back(&rig.warp);
			if (HardwareGpuOptedIn() && rig.hardware.available)
				list.push_back(&rig.hardware);
			return list;
		}

		// Run Stage B TrajectoryTracker + Stage B.5 masked ZNCC refinement fed strictly by GPU Stage A blobs.
		std::vector<FastObjects::FastObjectTrackSet> RunGpuFedTrackerWithLookAhead(
			const D3D11Backend& backend,
			const FastObjectSynth::SynthSequence& seq,
			const FastObjects::Config& cfg,
			int aheadFrames,
			bool passRefinePlanes,
			FastObjects::TrajectoryTracker* externalTraj = nullptr)
		{
			using namespace FastObjects;
			FastObjectGpu gpu;
			std::string why;
			Assert::IsTrue(gpu.Init(backend.device.Get(), &why), L"FastObjectGpu::Init must succeed");
			FastObjectGpuUploader uploader;
			Assert::IsTrue(uploader.Init(backend.device.Get(), &why), L"FastObjectGpuUploader::Init must succeed");

			ResidualWorkspace gpuWs;
			RefineWorkspace refineWs;
			TrajectoryTracker localTraj;
			TrajectoryTracker& traj = externalTraj ? *externalTraj : localTraj;

			const int numTriplets = static_cast<int>(seq.frames.size()) - 2;
			std::vector<FastObjectTrackSet> resolved(static_cast<size_t>(std::max(0, numTriplets)));
			if (numTriplets <= 0)
				return resolved;

			int nextPushIdx = 0;
			for (int t = 0; t < numTriplets; ++t)
			{
				const int targetMaxPush = std::min(numTriplets - 1, t + std::max(0, aheadFrames));
				while (nextPushIdx <= targetMaxPush)
				{
					const int synthFi = nextPushIdx + 1;
					const FastObjectSynth::SynthFrame& cur = seq.frames[static_cast<size_t>(synthFi)];
					const ResidualInput cpuIn = FastObjectSynth::BuildBidirectionalInput(seq, synthFi, true);

					GpuResidualInput gpuIn;
					Assert::IsTrue(uploader.Upload(backend.context.Get(), cfg, cpuIn, gpuIn, &why));
					GpuReadbackResult rb;
					Assert::IsTrue(gpu.RunSync(backend.context.Get(), cfg, gpuIn, rb, static_cast<uint64_t>(nextPushIdx)));

					ResidualOutput stageA;
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, cpuIn, rb, gpuWs, stageA));

					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(nextPushIdx);
					obs.timestampSec = cur.timestampSec;
					obs.dtFromPrevSec = cur.dtFromPrevSec;
					obs.camPrevToCur = cpuIn.camPrevToCur;
					obs.camPrevUsable = cpuIn.camPrevUsable;
					obs.camSigmaPx = cpuIn.camSigmaPx;
					obs.picture = cpuIn.picture;
					obs.blobCount = stageA.blobCount;
					for (uint32_t bi = 0; bi < stageA.blobCount; ++bi)
						obs.blobs[bi] = stageA.blobs[bi];
					obs.causalMode = stageA.causalMode;
					obs.chromaUsed = stageA.chromaUsed;
					obs.valid = true;
					traj.PushFrame(cfg, obs);

					++nextPushIdx;
				}

				FastObjectTrackSet& ts = resolved[static_cast<size_t>(t)];
				ts.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				traj.ResolveAt(cfg, static_cast<uint64_t>(t), ts);

				if (passRefinePlanes && cfg.enableMaskedRefine)
				{
					const int synthFi = t + 1;
					const TrackerRefinePlanes rp = FastObjectSynth::BuildRefinePlanes(seq, synthFi);
					ts.diag.validTracks = 0;
					ts.diag.uncertainTracks = 0;
					ts.diag.coastingTracks = 0;
					ts.diag.ballisticTracks = 0;
					ts.diag.linearGlideTracks = 0;
					ts.diag.impulseTracks = 0;
					ts.diag.centroidFallbackTracks = 0;

					for (uint32_t i = 0; i < ts.count; ++i)
					{
						FastObjectTrack& trk = ts.tracks[i];
						if (trk.state == ValidityState::Valid)
						{
							if ((trk.flags & (TrackFlags::kIsoLumaChroma | TrackFlags::kImpulsePair)) != 0u)
							{
								trk.flags |= TrackFlags::kCentroidVector;
								trk.confidence = std::min(std::max(trk.confidence * 0.75f, 0.0f), 1.0f);
								++ts.diag.centroidFallbackTracks;
							}
							else
							{
								RefineInput rin;
								rin.lumaA = rp.lumaA;
								rin.lumaB = rp.lumaB;
								rin.width = rp.width;
								rin.height = rp.height;
								rin.planeScale = rp.planeScale;
								rin.camAToB = rp.camAToB;
								rin.camUsable = rp.camUsable;
								rin.picture = rp.picture;
								rin.cx = trk.cx;
								rin.cy = trk.cy;
								rin.predVx = trk.vx;
								rin.predVy = trk.vy;
								rin.radiusPx = trk.radiusPx;
								rin.streakLenPx = trk.streakLenPx;
								rin.streakAngleRad = trk.streakAngleRad;
								const float sigmaPred = std::max(1.0f, std::sqrt(std::max(trk.nis, 1.0f)) * std::max(0.5f, 0.25f * trk.radiusPx));
								rin.searchRadiusPx = std::ceil(3.0f * sigmaPred) + std::ceil(trk.radiusPx);
								rin.maskBox = trk.maskBox;
								for (int mb = 0; mb < 4; ++mb)
									rin.maskBits[mb] = trk.maskBits[mb];
								rin.hasMaskBits = trk.hasMaskBits;

								RefineOutput rout;
								RefineFastObjectVector(rin, refineWs, rout);
								const float gNis = std::exp(-std::max(0.0f, trk.nis - 2.0f) * 0.25f);
								const float gAge = std::min(1.0f, static_cast<float>(trk.ageFrames) / 3.0f);
								if (rout.usedCentroidFallback)
								{
									trk.flags |= TrackFlags::kCentroidVector;
									trk.confidence = std::min(std::max(trk.confidence * 0.75f, 0.0f), 1.0f);
									++ts.diag.centroidFallbackTracks;
								}
								else
								{
									const float predDiff = std::hypot(rout.vx - rin.predVx, rout.vy - rin.predVy);
									const float hAgree = (predDiff > 2.0f * std::max(sigmaPred, 1.0f)) ? 0.5f : 1.0f;
									const float refinedConf = std::min(std::max(rout.matchMargin * gNis * trk.blurAlignFactor * gAge * hAgree, 0.0f), 1.0f);
									if (((trk.flags & TrackFlags::kBlurStretched) != 0u && hAgree < 1.0f) ||
										(refinedConf < cfg.minConfidence && rout.bestZncc >= 0.25f && trk.confidence * 0.75f >= cfg.minConfidence))
									{
										trk.flags |= TrackFlags::kCentroidVector;
										trk.confidence = std::min(std::max(trk.confidence * 0.75f, 0.0f), 1.0f);
										++ts.diag.centroidFallbackTracks;
									}
									else
									{
										trk.vx = rout.vx;
										trk.vy = rout.vy;
										trk.disocclusionCapsule.x1 = trk.cx + trk.vx;
										trk.disocclusionCapsule.y1 = trk.cy + trk.vy;
										trk.confidence = refinedConf;
									}
								}
							}
							if (trk.confidence < cfg.minConfidence)
							{
								trk.state = ValidityState::Uncertain;
								trk.vx = 0.0f;
								trk.vy = 0.0f;
								trk.disocclusionCapsule = Capsule{};
							}
						}

						if (trk.state == ValidityState::Valid)
						{
							++ts.diag.validTracks;
							if (trk.type == TrajectoryType::Ballistic) ++ts.diag.ballisticTracks;
							else if (trk.type == TrajectoryType::LinearGlide) ++ts.diag.linearGlideTracks;
							else if (trk.type == TrajectoryType::Impulse) ++ts.diag.impulseTracks;
						}
						else if (trk.state == ValidityState::Coasting) ++ts.diag.coastingTracks;
						else if (trk.state == ValidityState::Uncertain) ++ts.diag.uncertainTracks;
					}
				}
			}
			return resolved;
		}

		// Fast direct half-resolution synthetic triplet generator for 4K60 (1920x1080 half-res) & 1080p60 (960x540 half-res)
		// hardware GPU benchmark diagnostics (renders textured turf + white lines + camera pan + anti-aliased balls directly
		// at half-res in a few milliseconds without allocating 3x 3840x2160 16x-oversampled full-res canvases).
		struct DirectHalfResBenchmarkTriplet
		{
			int hw = 0;
			int hh = 0;
			std::vector<float> yPrev, yCur, yNext;
			std::vector<float> cbPrev, cbCur, cbNext;
			std::vector<float> crPrev, crCur, crNext;
			std::vector<float> grainVar;
			std::vector<uint8_t> labels;
			std::vector<uint8_t> excluded;
			std::vector<float> water;
			int guardW = 0;
			int guardH = 0;
			CameraModel::Params camPrevToCur;
			CameraModel::Params camCurToNext;
			CameraModel::Rect picture;

			void Build(int halfWidth, int halfHeight, int ballCount)
			{
				hw = halfWidth;
				hh = halfHeight;
				const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
				yPrev.resize(n); yCur.resize(n); yNext.resize(n);
				cbPrev.resize(n); cbCur.resize(n); cbNext.resize(n);
				crPrev.resize(n); crCur.resize(n); crNext.resize(n);

				picture.left = 0;
				picture.top = 0;
				picture.right = hw * 2;
				picture.bottom = hh * 2;

				// 6.0 source px/frame broadcast camera pan (+3.0 half-px/frame).
				camPrevToCur = FastObjectSynth::MakePanZoomHomography(6.0, 1.0, 1.0);
				camCurToNext = FastObjectSynth::MakePanZoomHomography(6.0, 1.0, 1.0);

				auto evalBg = [&](double wx, double wy, float& oy, float& ocb, float& ocr)
				{
					const double turf = 0.06 * std::sin(wx * 0.085) * std::cos(wy * 0.095) +
						0.03 * std::sin((wx + wy) * 0.21);
					double l = 0.31 + turf;
					double b = -0.09;
					double r = -0.07;
					const double lineDist = std::fmin(
						std::fabs(wy - 0.5 * static_cast<double>(picture.bottom)),
						std::fabs(wx - 0.5 * static_cast<double>(picture.right)));
					if (lineDist < 2.5)
					{
						const double a = std::fmin(1.0, 2.5 - lineDist);
						l = l * (1.0 - a) + 0.90 * a;
						b *= (1.0 - a);
						r *= (1.0 - a);
					}
					oy = static_cast<float>(l);
					ocb = static_cast<float>(b);
					ocr = static_cast<float>(r);
				};

				auto renderFrame = [&](int tStep, std::vector<float>& outY, std::vector<float>& outCb, std::vector<float>& outCr)
				{
					const double panX = 6.0 * static_cast<double>(tStep);
					const double panY = 1.0 * static_cast<double>(tStep);
					for (int y = 0; y < hh; ++y)
					{
						const double sy = (static_cast<double>(y) + 0.5) * 2.0;
						const size_t row = static_cast<size_t>(y) * static_cast<size_t>(hw);
						for (int x = 0; x < hw; ++x)
						{
							const double sx = (static_cast<double>(x) + 0.5) * 2.0;
							evalBg(sx + panX, sy + panY, outY[row + static_cast<size_t>(x)],
								outCb[row + static_cast<size_t>(x)], outCr[row + static_cast<size_t>(x)]);
						}
					}

					auto stampBall = [&](double bxSrc, double bySrc, double radSrc, float by, float bcb, float bcr)
					{
						const int x0 = std::max(0, static_cast<int>(std::floor((bxSrc - radSrc - 2.0) * 0.5)));
						const int x1 = std::min(hw - 1, static_cast<int>(std::ceil((bxSrc + radSrc + 2.0) * 0.5)));
						const int y0 = std::max(0, static_cast<int>(std::floor((bySrc - radSrc - 2.0) * 0.5)));
						const int y1 = std::min(hh - 1, static_cast<int>(std::ceil((bySrc + radSrc + 2.0) * 0.5)));
						for (int y = y0; y <= y1; ++y)
						{
							const double sy = (static_cast<double>(y) + 0.5) * 2.0;
							for (int x = x0; x <= x1; ++x)
							{
								const double sx = (static_cast<double>(x) + 0.5) * 2.0;
								const double d = std::hypot(sx - bxSrc, sy - bySrc);
								const float a = static_cast<float>(std::fmin(1.0, std::fmax(0.0, (radSrc + 1.0 - d) * 0.5)));
								if (a > 0.0f)
								{
									const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x);
									outY[idx] = outY[idx] * (1.0f - a) + by * a;
									outCb[idx] = outCb[idx] * (1.0f - a) + bcb * a;
									outCr[idx] = outCr[idx] * (1.0f - a) + bcr * a;
								}
							}
						}
					};

					if (ballCount >= 1)
					{
						// Ball 1: fast bright ballistic lob (+44, -18 src px/frame).
						const double b1x = 0.35 * picture.right + 44.0 * tStep;
						const double b1y = 0.34 * picture.bottom - 18.0 * tStep + 3.0 * tStep * tStep;
						stampBall(b1x, b1y, 9.0, 0.94f, -0.02f, 0.02f);
					}
					if (ballCount >= 2)
					{
						// Ball 2: crossing opposite-direction optic-yellow linear pass (-52, +10 src px/frame).
						const double b2x = 0.68 * picture.right - 52.0 * tStep;
						const double b2y = 0.70 * picture.bottom + 10.0 * tStep;
						stampBall(b2x, b2y, 8.0, 0.88f, -0.20f, 0.16f);
					}
				};

				renderFrame(-1, yPrev, cbPrev, crPrev);
				renderFrame(0, yCur, cbCur, crCur);
				renderFrame(1, yNext, cbNext, crNext);

				guardW = (picture.right + 15) / 16;
				guardH = (picture.bottom + 15) / 16;
				const size_t gn = static_cast<size_t>(guardW) * static_cast<size_t>(guardH);
				grainVar.assign(gn, static_cast<float>(0.25 * 0.004 * 0.004));
				labels.assign(gn, static_cast<uint8_t>(CameraModel::Label::Camera));
				excluded.assign(gn, 0u);
				water.assign(gn, 0.0f);
			}

			FastObjects::ResidualInput ToResidualInput() const
			{
				FastObjects::ResidualInput in;
				in.lumaPrev = yPrev.data();
				in.lumaCur = yCur.data();
				in.lumaNext = yNext.data();
				in.cbPrev = cbPrev.data();
				in.cbCur = cbCur.data();
				in.cbNext = cbNext.data();
				in.crPrev = crPrev.data();
				in.crCur = crCur.data();
				in.crNext = crNext.data();
				in.width = hw;
				in.height = hh;
				in.sourceScale = 2.0f;
				in.camPrevToCur = camPrevToCur;
				in.camCurToNext = camCurToNext;
				in.camPrevUsable = true;
				in.camNextUsable = true;
				in.camSigmaPx = 0.20;
				in.picture = picture;
				in.grainVarMap = grainVar.data();
				in.grainGridW = guardW;
				in.grainGridH = guardH;
				in.grainBlockSrcPx = 16.0;
				in.blockLabels = labels.data();
				in.blockExcluded = excluded.data();
				in.waterProb = water.data();
				in.guardGridW = guardW;
				in.guardGridH = guardH;
				in.guardBlockSrcPx = 16.0;
				return in;
			}
		};
	}

	TEST_CLASS(FastObjectGpuParityTests)
	{
	public:
		TEST_CLASS_CLEANUP(CleanupGpuDevices)
		{
			std::unique_ptr<GpuTestRig>& slot = GlobalRigSlot();
			if (slot)
			{
				slot->hardware.context.Reset();
				slot->hardware.device.Reset();
				slot->warp.context.Reset();
				slot->warp.device.Reset();
				slot.reset();
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OffAndOriginalPathwayZeroVramZeroDispatchAndVramBudget4K)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OffAndOriginalPathwayZeroVramZeroDispatchAndVramBudget4K)
		{
			using namespace FastObjects;

			// Exact derived structural VRAM formula for default sparse mode (writeZMap=false, writeCellGrid=false):
			//   compactBuf = (256 + 2) * 16 B = 4,128 B
			//   stagingRing = 3 * 4,128 B = 12,384 B
			//   noiseBuf = 16 B, cbParams = 304 B (includes chromaCfg[4], dirCfg[4], grainOriginCfg[4])
			//   total = 16,832 B (16.4375 KiB <= 32 KiB) at ANY resolution including 4K60!
			constexpr size_t kExpectedCompactBytes = static_cast<size_t>(kMaxActiveCells + 2u) * sizeof(GpuActiveCell);
			constexpr size_t kExpectedTotalSparseVramBytes =
				kExpectedCompactBytes * static_cast<size_t>(1 + FastObjectGpu::kStagingRingSlots) + 16u + 304u;
			constexpr size_t kVramBudgetCapBytes = 32u * 1024u; // 32 KiB ceiling

			Assert::AreEqual(static_cast<size_t>(16832u), kExpectedTotalSparseVramBytes);
			Assert::AreEqual(static_cast<size_t>(0u), FastObjectGpu::EstimatedVramBytes(1920, 1080, false, false, false),
				L"EstimatedVramBytes must be strictly 0 when enabled == false");
			Assert::AreEqual(static_cast<size_t>(0u), FastObjectGpu::EstimatedVramBytes(0, 0, false, true, false),
				L"EstimatedVramBytes must be strictly 0 for non-positive dimensions");
			Assert::AreEqual(kExpectedTotalSparseVramBytes, FastObjectGpu::EstimatedVramBytes(1920, 1080, false, true, false),
				L"4K half-res (1920x1080) default sparse VRAM must equal 16,800 B (16.41 KiB)");

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"WARP CS 5.0 backend must be available");
			const auto backends = ActiveBackends(rig);

			DirectHalfResBenchmarkTriplet bench4k;
			bench4k.Build(1920, 1080, 1);
			const ResidualInput cpuIn = bench4k.ToResidualInput();

			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why), L"FastObjectGpu::Init must compile all CS 5.0 kernels cleanly");
				Assert::AreEqual(static_cast<size_t>(0u), gpu.AllocatedVramBytes(),
					L"Init alone must allocate 0 frame/staging VRAM bytes while feature is OFF");

				FastObjectGpuUploader uploader;
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));
				Config uploadCfg;
				uploadCfg.enabled = true;
				GpuResidualInput gpuIn;
				Assert::IsTrue(uploader.Upload(be->context.Get(), uploadCfg, cpuIn, gpuIn, &why));
				Assert::IsFalse(gpuIn.writeZMap, L"GpuResidualInput::writeZMap must default to false");
				Assert::IsFalse(gpuIn.writeCellGrid, L"GpuResidualInput::writeCellGrid must default to false");

				// 1. Default Config (enabled == false): 0 B VRAM, 0 dispatches, explicit AbstainReason::Disabled.
				Config offCfg;
				Assert::IsFalse(offCfg.enabled);
				Assert::IsFalse(gpu.Submit(be->context.Get(), offCfg, gpuIn, 0));
				Assert::AreEqual(0, gpu.PendingCount());
				Assert::AreEqual(static_cast<size_t>(0u), gpu.AllocatedVramBytes(),
					L"Disabled Submit must allocate 0 VRAM bytes and enqueue 0 dispatches");
				Assert::AreEqual(static_cast<int>(GpuFailure::None), static_cast<int>(gpu.LastFailure()));

				GpuReadbackResult offOut;
				Assert::IsFalse(gpu.RunSync(be->context.Get(), offCfg, gpuIn, offOut, 1));
				Assert::AreEqual(AbstainReason::Disabled, offOut.abstainReason);
				Assert::AreEqual(static_cast<size_t>(0u), gpu.AllocatedVramBytes());
				Assert::AreEqual(static_cast<int>(GpuFailure::None), static_cast<int>(gpu.LastFailure()));

				// 2. OriginalPathway (enabled == true, originalPathway == true): 0 B VRAM, 0 dispatches, OriginalPathway reason.
				Config origCfg;
				origCfg.enabled = true;
				origCfg.originalPathway = true;
				Assert::IsFalse(gpu.Submit(be->context.Get(), origCfg, gpuIn, 2));
				Assert::AreEqual(0, gpu.PendingCount());
				Assert::AreEqual(static_cast<size_t>(0u), gpu.AllocatedVramBytes(),
					L"OriginalPathway Submit must allocate 0 VRAM bytes and enqueue 0 dispatches");

				GpuReadbackResult origOut;
				Assert::IsFalse(gpu.RunSync(be->context.Get(), origCfg, gpuIn, origOut, 3));
				Assert::AreEqual(AbstainReason::OriginalPathway, origOut.abstainReason);
				Assert::AreEqual(static_cast<size_t>(0u), gpu.AllocatedVramBytes());

				// 3. Enabled 4K60 Active Run: allocates exactly 16,784 B (16.39 KiB <= 32 KiB) and 0 transient textures!
				Config onCfg;
				onCfg.enabled = true;
				GpuReadbackResult activeOut;
				Assert::IsTrue(gpu.RunSync(be->context.Get(), onCfg, gpuIn, activeOut, 4));
				Assert::AreEqual(kExpectedTotalSparseVramBytes, gpu.AllocatedVramBytes(),
					L"Enabled 4K60 FastObjectGpu must allocate exactly 16,784 B (16.39 KiB)");
				Assert::IsTrue(gpu.AllocatedVramBytes() <= kVramBudgetCapBytes,
					L"4K60 VRAM must stay well within <= 32 KiB budget");
				Assert::IsNull(gpu.ZMapSrv(), L"Default sparse mode must NOT allocate half-res zMap texture");
				Assert::IsNull(gpu.CellGridSrv(), L"Default sparse mode must NOT allocate cellGrid texture");
				Assert::IsTrue(activeOut.totalActiveCells >= 1u, L"4K60 ball must trigger active GPU cell(s)");

				// 4. Resize (4K -> 1080p -> Release): zero VRAM leaks.
				DirectHalfResBenchmarkTriplet bench1080;
				bench1080.Build(960, 540, 1);
				GpuResidualInput gpuIn1080;
				Assert::IsTrue(uploader.Upload(be->context.Get(), onCfg, bench1080.ToResidualInput(), gpuIn1080, &why));
				Assert::IsTrue(gpu.RunSync(be->context.Get(), onCfg, gpuIn1080, activeOut, 5));
				Assert::AreEqual(kExpectedTotalSparseVramBytes, gpu.AllocatedVramBytes());

				gpu.Release();
				Assert::IsFalse(gpu.Available());
				Assert::AreEqual(static_cast<size_t>(0u), gpu.AllocatedVramBytes(),
					L"FastObjectGpu::Release must free all COM buffers/shaders and reset AllocatedVramBytes to 0");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CpuVsGpuParityAcrossAllSixSportsScenesAndFiveNegativeControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CpuVsGpuParityAcrossAllSixSportsScenesAndFiveNegativeControls)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"WARP CS 5.0 backend must be available");
			const auto backends = ActiveBackends(rig);

			// Render all 6 synthetic sports scenarios once (deterministic 16x sub-frame physics).
			const SynthSequence sportsScenes[6] = {
				MakeSoccerParabolicLobScene(60.0, 7),
				MakeTennisServeBounceScene(8),
				MakeHockeySlapshotGlideScene(7),
				MakePerspectiveApproachingBallScene(7),
				MakeChromaOnlyIsoLumaBallScene(7, 0.005),
				MakeBasketballOcclusionScene()
			};

			// Render negative-control sequences once.
			const SynthSequence confettiSeq = MakeCrowdConfettiClutterScene(12);
			const SynthSequence waterSeq = MakeRipplingWaterGlintsScene(12);
			const SynthSequence ledSeq = MakeScoreboardAndLedClutterScene(14);
			const SynthSequence grainSeq = MakeHeavyGrainPanningLinesScene(12);

			Config cfg;
			cfg.enabled = true;

			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				FastObjectGpuUploader uploader;
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));

				ResidualWorkspace cpuWs;
				ResidualWorkspace gpuWs;

				// -----------------------------------------------------------------
				// A. All 6 Synthetic Sports Scenarios: CPU vs GPU Stage A Parity
				// -----------------------------------------------------------------
				for (int si = 0; si < 6; ++si)
				{
					const SynthSequence& seq = sportsScenes[si];
					const int maxFramesToCheck = std::min(static_cast<int>(seq.frames.size()) - 1, 8);
					for (int fi = 1; fi < maxFramesToCheck; ++fi)
					{
						const ResidualInput cpuIn = BuildBidirectionalInput(seq, fi, true);
						ResidualOutput cpuOut;
						const bool cpuOk = DetectFastObjectBlobs(cfg, cpuIn, cpuWs, cpuOut);

						GpuResidualInput gpuIn;
						Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, cpuIn, gpuIn, &why));

						GpuReadbackResult rb1, rb2;
						const bool gpuOk1 = gpu.RunSync(be->context.Get(), cfg, gpuIn, rb1, static_cast<uint64_t>(fi));
						const bool gpuOk2 = gpu.RunSync(be->context.Get(), cfg, gpuIn, rb2, static_cast<uint64_t>(fi));
						Assert::AreEqual(cpuOk, gpuOk1, L"CPU and GPU RunSync return status must agree");
						Assert::AreEqual(gpuOk1, gpuOk2, L"Repeated GPU RunSync must agree");

						// Exact byte-equal deterministic GPU repeatability check on active cells.
						Assert::AreEqual(rb1.totalActiveCells, rb2.totalActiveCells);
						Assert::AreEqual(rb1.cellCount, rb2.cellCount);
						if (rb1.cellCount > 0)
						{
							Assert::AreEqual(0, std::memcmp(
								rb1.cells, rb2.cells, static_cast<size_t>(rb1.cellCount) * sizeof(GpuActiveCell)),
								L"Repeated GPU RunSync must produce byte-identical sorted GpuActiveCell records");
						}

						// Active-cell parity between CPU reference and D3D11 CS 5.0 kernel.
						Assert::AreEqual(cpuOut.activeCells, rb1.totalActiveCells,
							L"GPU CS 5.0 totalActiveCells must match CPU DetectFastObjectBlobs exactly");
						Assert::AreEqual(static_cast<size_t>(rb1.cellCount), cpuWs.activeCellIndices.size());
						const uint32_t cellW = static_cast<uint32_t>((cpuIn.width + kCellSizeHalfPx - 1) / kCellSizeHalfPx);
						for (uint32_t ci = 0; ci < rb1.cellCount; ++ci)
						{
							const uint32_t gpuLinearIdx = rb1.cells[ci].CellY() * cellW + rb1.cells[ci].CellX();
							Assert::AreEqual(cpuWs.activeCellIndices[ci], gpuLinearIdx,
								L"Every compacted GPU active (cellX, cellY) coordinate must match CPU raster order");
						}

						// Sparse blob extraction parity (<= 0.05 px centroid tolerance).
						ResidualOutput gpuOut;
						Assert::AreEqual(cpuOk, ExtractBlobsFromGpuCells(cfg, cpuIn, rb1, gpuWs, gpuOut));
						Assert::AreEqual(cpuOut.blobCount, gpuOut.blobCount,
							L"ExtractBlobsFromGpuCells blobCount must match CPU DetectFastObjectBlobs");
						for (uint32_t bi = 0; bi < cpuOut.blobCount; ++bi)
						{
							const BlobCandidate& cb = cpuOut.blobs[bi];
							const BlobCandidate& gb = gpuOut.blobs[bi];
							const double centDiff = std::hypot(cb.cx - gb.cx, cb.cy - gb.cy);
							Assert::IsTrue(centDiff <= 0.05,
								L"GPU-extracted blob centroid must match CPU within <= 0.05 px");
							Assert::AreEqual(cb.areaHalfPx, gb.areaHalfPx, 0.01f);
							Assert::AreEqual(cb.radiusPx, gb.radiusPx, 0.01f);
							Assert::AreEqual(cb.streakLenPx, gb.streakLenPx, 0.02f);
							Assert::AreEqual(static_cast<int>(cb.polarity), static_cast<int>(gb.polarity));
						}
					}
				}

				// Also verify 3-slot async staging ring FIFO ordering + CausalTwoBack + P4 Fade parity on GPU!
				{
					const SynthSequence& soc = sportsScenes[0];
					for (int k = 0; k < 3; ++k)
					{
						const ResidualInput inK = BuildBidirectionalInput(soc, 1 + k, true);
						GpuResidualInput gInK;
						Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, inK, gInK, &why));
						Assert::IsTrue(gpu.Submit(be->context.Get(), cfg, gInK, static_cast<uint64_t>(100 + k)));
					}
					Assert::AreEqual(3, gpu.PendingCount(), L"3-slot async staging ring must hold all 3 in-flight frames");
					for (int k = 0; k < 3; ++k)
					{
						const ResidualInput inK = BuildBidirectionalInput(soc, 1 + k, true);
						ResidualOutput cpuK;
						Assert::IsTrue(DetectFastObjectBlobs(cfg, inK, cpuWs, cpuK));
						GpuReadbackResult rbK;
						Assert::IsTrue(gpu.Collect(be->context.Get(), true, rbK));
						Assert::AreEqual(static_cast<uint64_t>(100 + k), rbK.frameIndex);
						Assert::AreEqual(cpuK.activeCells, rbK.totalActiveCells);
					}
					Assert::AreEqual(0, gpu.PendingCount());

					// Causal two-back parity
					const ResidualInput causalCpu = BuildCausalTwoBackInput(soc, 3);
					ResidualOutput causalCpuOut, causalGpuOut;
					Assert::IsTrue(DetectFastObjectBlobs(cfg, causalCpu, cpuWs, causalCpuOut));
					GpuResidualInput causalGpuIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, causalCpu, causalGpuIn, &why));
					GpuReadbackResult causalRb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, causalGpuIn, causalRb, 200));
					Assert::IsTrue(causalRb.causalMode);
					Assert::IsTrue((causalRb.abstainReason & AbstainReason::CausalNoLookAhead) != 0u);
					Assert::AreEqual(causalCpuOut.activeCells, causalRb.totalActiveCells);
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, causalCpu, causalRb, gpuWs, causalGpuOut));
					Assert::AreEqual(causalCpuOut.blobCount, causalGpuOut.blobCount);
				}

				// -----------------------------------------------------------------
				// B. All 5 Negative Controls on GPU: 0 False Locks + Hazard Proof
				// -----------------------------------------------------------------
				// NC-1: Crowd hands & falling confetti (in-test check: Stage A sees moving clutter blobs, Stage B emits 0 Valid locks!)
				{
					const auto res = RunGpuFedTrackerWithLookAhead(*be, confettiSeq, cfg, 4, true);
					uint32_t falseLocks = 0;
					uint32_t clutterRejected = 0;
					for (const auto& ts : res)
					{
						falseLocks += ts.diag.validTracks;
						clutterRejected += ts.diag.clutterRejected;
					}
					Assert::AreEqual(0u, falseLocks, L"GPU-fed confetti & crowd hands negative control MUST produce 0 false locks");
					Assert::IsTrue(clutterRejected > 0u, L"Confetti input must genuinely spawn candidate clutter rejected by Stage B");
				}

				// NC-2: Rippling water + specular sun glints
				{
					const auto res = RunGpuFedTrackerWithLookAhead(*be, waterSeq, cfg, 4, true);
					uint32_t falseLocks = 0;
					for (const auto& ts : res)
						falseLocks += ts.diag.validTracks;
					Assert::AreEqual(0u, falseLocks, L"GPU-fed rippling water + sun glints MUST produce 0 false locks");
				}

				// NC-3: Scrolling scoreboard ticker (P8 Overlay) + flashing stationary LED ad boards (hotspot auto-mask)
				{
					TrajectoryTracker ledTraj;
					const auto res = RunGpuFedTrackerWithLookAhead(*be, ledSeq, cfg, 2, true, &ledTraj);
					uint32_t falseLocks = 0;
					uint32_t hotspotSuppressed = 0;
					for (const auto& ts : res)
					{
						falseLocks += ts.diag.validTracks;
						hotspotSuppressed += ts.diag.hotspotSuppressedBlobs;
					}
					Assert::AreEqual(0u, falseLocks, L"GPU-fed scoreboard ticker & LED boards MUST produce 0 false locks");
					Assert::IsTrue(hotspotSuppressed > 0u, L"GPU-fed LED clutter must trigger 64x36 hotspot auto-mask suppression");
				}

				// NC-4: Heavy panning film grain (sigma_g = 0.03) + crisp white pitch lines
				{
					const auto res = RunGpuFedTrackerWithLookAhead(*be, grainSeq, cfg, 4, true);
					uint32_t falseLocks = 0;
					for (const auto& ts : res)
						falseLocks += ts.diag.validTracks;
					Assert::AreEqual(0u, falseLocks, L"GPU-fed heavy panning film grain + crisp lines MUST produce 0 false locks");
				}

				// NC-5: Unflagged flash ClutterOverflow (> kMaxActiveCells = 256) on GPU -> explicit ClutterOverflow abstention!
				{
					const int hw = 160, hh = 120;
					std::vector<float> bg(static_cast<size_t>(hw) * static_cast<size_t>(hh), 0.20f);
					std::vector<float> flash = bg;
					int count = 0;
					for (int cy = 1; cy < 29 && count < 300; ++cy)
					{
						for (int cx = 1; cx < 39 && count < 300; ++cx)
						{
							flash[static_cast<size_t>(cy * kCellSizeHalfPx + 1) * static_cast<size_t>(hw) +
								static_cast<size_t>(cx * kCellSizeHalfPx + 1)] = 0.92f;
							++count;
						}
					}
					ResidualInput ovfCpu;
					ovfCpu.lumaPrev = bg.data();
					ovfCpu.lumaCur = flash.data();
					ovfCpu.lumaNext = bg.data();
					ovfCpu.width = hw;
					ovfCpu.height = hh;
					ovfCpu.sourceScale = 2.0f;
					ovfCpu.camPrevToCur = IdentityHomography();
					ovfCpu.camCurToNext = IdentityHomography();
					ovfCpu.camPrevUsable = true;
					ovfCpu.camNextUsable = true;
					ovfCpu.uniformGrainSigma = 0.005;

					Config lumaCfg = cfg;
					lumaCfg.enableChromaResidual = false;
					GpuResidualInput ovfGpuIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), lumaCfg, ovfCpu, ovfGpuIn, &why));
					GpuReadbackResult ovfRb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), lumaCfg, ovfGpuIn, ovfRb, 500));
					Assert::IsTrue(ovfRb.clutterOverflow, L"GPU must flag clutterOverflow when active cells exceed kMaxActiveCells");
					Assert::AreEqual(300u, ovfRb.totalActiveCells, L"GPU header must report exact uncapped totalActiveCells == 300");
					Assert::AreEqual(0u, ovfRb.cellCount, L"GPU Collect must zero cellCount on overflow (zero silent truncation)");
					Assert::IsTrue((ovfRb.abstainReason & AbstainReason::ClutterOverflow) != 0u);

					ResidualOutput ovfOut;
					Assert::IsFalse(ExtractBlobsFromGpuCells(lumaCfg, ovfCpu, ovfRb, gpuWs, ovfOut));
					Assert::AreEqual(0u, ovfOut.blobCount);
					Assert::IsTrue(ovfOut.clutterOverflow);
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(MultiBallSimultaneousTrackingBallisticLobPlusLinearPassCpuAndGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MultiBallSimultaneousTrackingBallisticLobPlusLinearPassCpuAndGpu)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			// Owner Multi-Ball Invariant (Spec C.4.1):
			// Build a 1080p60 panning court scene with 3 simultaneous, physically distinct balls on every frame:
			//  * Ball 1 (id=1): Bright textured ball (r=6.5 px, polarity=+1) on a high Ballistic parabolic lob!
			//  * Ball 2 (id=2): Dark fast training ball (r=5.0 px, polarity=-1) on an opposite-direction LinearGlide ground pass!
			//  * Ball 3 (id=3): Colored optic-yellow/orange ball (r=5.5 px, strong Cb/Cr) moving diagonally on LinearGlide!
			SceneRecipe rec;
			rec.srcW = 1920;
			rec.srcH = 1080;
			rec.numFrames = 11;
			rec.fps = 60.0;
			rec.shutterFraction = 0.25;
			rec.surface = SurfaceKind::HardwoodCourt; // Mid-tone court (Y ~ 0.46) gives strong symmetric contrast to both bright (+1) and dark (-1) balls
			rec.camPanVxPxFrame = 5.0;
			rec.camPanVyPxFrame = 0.0;
			rec.grainSigma = 0.004;
			rec.seed = 20261127ull;

			BallSpec b1;
			b1.id = 1;
			b1.expectedType = TrajectoryType::Ballistic;
			b1.radiusPx = 6.5;
			b1.x0 = 380.0;
			b1.y0 = 290.0;
			b1.vx0 = 1860.0;  // +31 px/frame X
			b1.vy0 = -780.0;  // Initial upward launch
			b1.ax = 0.0;
			b1.ay = 4500.0;   // Strong downward gravity arc -> Ballistic!
			b1.baseY = 0.94f;
			b1.textured = true;

			BallSpec b2;
			b2.id = 2;
			b2.expectedType = TrajectoryType::LinearGlide;
			b2.radiusPx = 5.0;
			b2.x0 = 1480.0;
			b2.y0 = 720.0;
			b2.vx0 = -2160.0; // -36 px/frame opposite X (crosses X of Ball 1 while > 400 px separated in Y!)
			b2.vy0 = -120.0;
			b2.ax = 0.0;
			b2.ay = 0.0;
			b2.baseY = 0.03f; // Opposite dark polarity (-1) against Y ~ 0.46 court!
			b2.baseCb = 0.14f;
			b2.baseCr = -0.12f;
			b2.textured = true;

			BallSpec b3;
			b3.id = 3;
			b3.expectedType = TrajectoryType::LinearGlide;
			b3.radiusPx = 5.5;
			b3.x0 = 460.0;
			b3.y0 = 880.0;
			b3.vx0 = 1680.0;  // +28 px/frame X
			b3.vy0 = -480.0;  // -8 px/frame Y
			b3.ax = 0.0;
			b3.ay = 0.0;
			b3.baseY = 0.90f;
			b3.baseCb = -0.22f;
			b3.baseCr = 0.20f;
			b3.textured = true;

			rec.balls.push_back(b1);
			rec.balls.push_back(b2);
			rec.balls.push_back(b3);
			const SynthSequence seq = RenderSequence(rec);

			// 1. Mandatory In-Test Negative Control: Unprotected 16x16 SAD block matcher suffers > 15 px EPE across the multi-ball scene!
			const double naiveMultiBallEpe = MeasureNaive16x16BlockMatcherBallEpe(seq.frames[4], seq.frames[5], 48);
			Assert::IsTrue(naiveMultiBallEpe > 15.0,
				L"Unprotected 16x16 block matcher negative control must suffer > 15 px EPE on multi-ball sports frame");

			Config cfg;
			cfg.enabled = true; // Default maxTracks = 8 >= 3!

			// 2. Mandatory Cap-Collapse Negative Control: setting maxTracks = 1 drops 2 of the 3 simultaneous balls!
			{
				Config cap1Cfg = cfg;
				cap1Cfg.maxTracks = 1u;
				FastObjectTracker cap1Tracker;
				int tPush = 0;
				const int numTrip = static_cast<int>(seq.frames.size()) - 2;
				FastObjectTrackSet cap1Out;
				for (int t = 0; t <= 4; ++t)
				{
					while (tPush <= std::min(numTrip - 1, t + 4))
					{
						cap1Tracker.PushFrame(cap1Cfg, BuildTrackerFrameInput(seq, tPush + 1, true), nullptr);
						++tPush;
					}
					const TrackerRefinePlanes rp = BuildRefinePlanes(seq, t + 1);
					cap1Tracker.ResolveAt(cap1Cfg, static_cast<uint64_t>(t), &rp, cap1Out);
				}
				Assert::AreEqual(1u, cap1Out.count, L"maxTracks=1 control must cap output to 1 track (proving multi-slot need)");
			}

			// 3. Verify CPU FastObjectTracker (even with SessionBallPrior pre-warmed on bright Ball 1!) AND all GPU backends
			// detect and track ALL 3 simultaneous balls cleanly with persistent distinct IDs, accurate velocities, and BIC types!
			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available);
			const auto backends = ActiveBackends(rig);

			auto verifyThreeBallRun = [&](const std::vector<FastObjectTrackSet>& results, const wchar_t* tag)
			{
				int framesWithAllThreeValid = 0;
				bool sawBall1Ballistic = false;
				bool sawBall2Linear = false;
				bool sawBall3Linear = false;
				uint32_t lockedId[3] = { 0u, 0u, 0u };

				for (size_t t = 1; t + 1 < results.size(); ++t)
				{
					const FastObjectTrackSet& ts = results[t];
					const SynthFrame& curFr = seq.frames[t + 1];
					Assert::AreEqual(static_cast<size_t>(3u), curFr.gtBalls.size());

					uint32_t matchedIds[3] = { 0u, 0u, 0u };
					for (size_t gi = 0; gi < 3; ++gi)
					{
						const GroundTruthBall& gt = curFr.gtBalls[gi];
						for (uint32_t ti = 0; ti < ts.count; ++ti)
						{
							const FastObjectTrack& trk = ts.tracks[ti];
							if (trk.state != ValidityState::Valid)
								continue;
							if (std::hypot(trk.cx - gt.cx, trk.cy - gt.cy) < 4.5)
							{
								matchedIds[gi] = trk.id;
								const double velEpe = std::hypot(trk.vx - gt.vx, trk.vy - gt.vy);
								Assert::IsTrue(velEpe < 1.8, L"Simultaneous ball velocity EPE must stay < 1.8 px");
								if (gi == 0 && trk.type == TrajectoryType::Ballistic)
									sawBall1Ballistic = true;
								if (gi == 1 && trk.type == TrajectoryType::LinearGlide)
									sawBall2Linear = true;
								if (gi == 2 && trk.type == TrajectoryType::LinearGlide)
									sawBall3Linear = true;
							}
						}
					}

					if (matchedIds[0] != 0u && matchedIds[1] != 0u && matchedIds[2] != 0u)
					{
						Assert::IsTrue(matchedIds[0] != matchedIds[1] &&
							matchedIds[0] != matchedIds[2] &&
							matchedIds[1] != matchedIds[2],
							L"All 3 simultaneous balls must maintain strictly distinct track IDs");
						for (int gi = 0; gi < 3; ++gi)
						{
							if (lockedId[gi] == 0u)
								lockedId[gi] = matchedIds[gi];
							else
								Assert::AreEqual(lockedId[gi], matchedIds[gi], L"Zero track ID swaps across frames");
						}
						++framesWithAllThreeValid;

						// Per-pixel small-fast EPE across all 3 balls must drop from > 15 px down to < 3.5 px!
						const double trackedPixelEpe = MeasureTrackedSmallFastPixelEpe(seq.frames[t + 1], seq.frames[t + 2], ts);
						Assert::IsTrue(trackedPixelEpe < 3.5,
							L"Multi-ball per-pixel small-fast EPE must beat naive block matcher (>15 px) and stay < 3.5 px");
					}
				}

				Assert::IsTrue(framesWithAllThreeValid >= 5, tag);
				Assert::IsTrue(sawBall1Ballistic, L"Simultaneous Ball 1 must classify as Ballistic");
				Assert::IsTrue(sawBall2Linear, L"Simultaneous dark Ball 2 must classify as LinearGlide without polarity suppression");
				Assert::IsTrue(sawBall3Linear, L"Simultaneous colored Ball 3 must classify as LinearGlide");
			};

			// CPU run (after pre-warming SessionBallPrior on single bright soccer ball to prove prior never suppresses Ball 2 or 3!)
			{
				FastObjectTracker cpuTracker;
				const SynthSequence warmSoccer = MakeSoccerParabolicLobScene(60.0, 7);
				const int warmTrip = static_cast<int>(warmSoccer.frames.size()) - 2;
				for (int i = 0; i < warmTrip; ++i)
					cpuTracker.PushFrame(cfg, BuildTrackerFrameInput(warmSoccer, i + 1, true), nullptr);
				FastObjectTrackSet warmTs;
				cpuTracker.ResolveAt(cfg, 2, nullptr, warmTs);
				Assert::IsTrue(cpuTracker.Trajectory().Prior().updates > 0u);
				cpuTracker.ResetScene(); // Cut to 3-ball play with bright-ball prior active!

				std::vector<FastObjectTrackSet> cpuRes(seq.frames.size() - 2);
				int nextPush = 0;
				const int numTrip = static_cast<int>(cpuRes.size());
				for (int t = 0; t < numTrip; ++t)
				{
					while (nextPush <= std::min(numTrip - 1, t + 4))
					{
						cpuTracker.PushFrame(cfg, BuildTrackerFrameInput(seq, nextPush + 1, true), nullptr);
						++nextPush;
					}
					const TrackerRefinePlanes rp = BuildRefinePlanes(seq, t + 1);
					cpuTracker.ResolveAt(cfg, static_cast<uint64_t>(t), &rp, cpuRes[static_cast<size_t>(t)]);
				}
				verifyThreeBallRun(cpuRes, L"CPU multi-ball simultaneous tracking must sustain all 3 valid tracks");
			}

			// GPU runs (WARP + Hardware GPU)
			for (const D3D11Backend* be : backends)
			{
				const auto gpuRes = RunGpuFedTrackerWithLookAhead(*be, seq, cfg, 4, true);
				verifyThreeBallRun(gpuRes, L"GPU CS 5.0 multi-ball simultaneous tracking must sustain all 3 valid tracks");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RedTeamAuditTrapsMadNoiseIsoLumaDormantAbstainAnd8DofTileFast)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RedTeamAuditTrapsMadNoiseIsoLumaDormantAbstainAnd8DofTileFast)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available);
			const auto backends = ActiveBackends(rig);

			const SynthSequence grainSeq = MakeHeavyGrainPanningLinesScene(6);
			const SynthSequence isoSeq = MakeChromaOnlyIsoLumaBallScene(6, 0.004);

			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				FastObjectGpuUploader uploader;
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));
				ResidualWorkspace ws;

				// -----------------------------------------------------------------
				// 1. HIGH-1 Trap: Grainy frame with !hasGrain && uniformGrainSigma < 0
				// -----------------------------------------------------------------
				{
					Config cfg;
					cfg.enabled = true;

					// Build grainy input WITHOUT P10g grainVarMap (uniformGrainSigma = -1.0 default)
					// AND mark a sub-region as non-Camera (Label::Object) with synthetic high-contrast motion
					// to prove kNonCamera (bit 4) excludes moving objects from background MAD!
					SynthFrame prevMod = grainSeq.frames[1];
					SynthFrame curMod = grainSeq.frames[2];
					SynthFrame nextMod = grainSeq.frames[3];
					for (int by = 2; by < 8 && by < curMod.guardGridH; ++by)
					{
						for (int bx = 2; bx < 10 && bx < curMod.guardGridW; ++bx)
						{
							curMod.blockLabels[static_cast<size_t>(by) * static_cast<size_t>(curMod.guardGridW) + static_cast<size_t>(bx)] =
								static_cast<uint8_t>(CameraModel::Label::Object);
						}
					}

					ResidualInput madCpuIn = BuildBidirectionalInput(grainSeq, 2, false);
					madCpuIn.blockLabels = curMod.blockLabels.data();
					Assert::IsNull(madCpuIn.grainVarMap);
					Assert::IsTrue(madCpuIn.uniformGrainSigma < 0.0);
					Assert::IsTrue(madCpuIn.uniformChromaGrainSigma < 0.0);

					GpuResidualInput madGpuIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, madCpuIn, madGpuIn, &why));
					Assert::IsNull(madGpuIn.grainVarSrv);
					Assert::IsTrue(madGpuIn.uniformGrainSigma < 0.0,
						L"FastObjectGpuUploader::Upload MUST preserve negative uniformGrainSigma sentinel (< 0.0)");

					// Mandatory In-Test Negative Control: forcing sigma = 0.0 on the exact same grainy frame explodes active cells!
					GpuResidualInput zeroSigmaGpuIn = madGpuIn;
					zeroSigmaGpuIn.uniformGrainSigma = 0.0;
					zeroSigmaGpuIn.uniformChromaGrainSigma = 0.0;
					GpuReadbackResult zeroSigmaRb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, zeroSigmaGpuIn, zeroSigmaRb, 10));
					Assert::IsTrue(zeroSigmaRb.clutterOverflow || zeroSigmaRb.totalActiveCells > 25u,
						L"HIGH-1 negative control: forcing sigma=0 on grainy panning frame must trigger false-positive explosion");

					// Protected GPU Camera-block MAD fallback (both active and dormantCoarseMode): 0 false blobs, no overflow!
					GpuReadbackResult madRb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, madGpuIn, madRb, 11));
					Assert::IsFalse(madRb.clutterOverflow, L"GPU MAD noise fallback must prevent clutter overflow on heavy grain");
					Assert::IsTrue(madRb.noiseSigmaEst > 0.012f,
						L"GPU MAD noiseSigmaEst must capture ~sqrt(2)*sigma_half heavy film grain (> 0.012)");
					Assert::IsTrue(madRb.noiseSigmaCbEst > 0.004f && madRb.noiseSigmaCrEst > 0.004f,
						L"GPU chroma MAD noise estimates must be populated (> quantization floor)");

					ResidualOutput madBlobs;
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, madCpuIn, madRb, ws, madBlobs));
					Assert::AreEqual(0u, madBlobs.blobCount,
						L"GPU MAD fallback + ExtractBlobsFromGpuCells must produce 0 false blobs on heavy grain");

					// Also verify Dormant coarse mode does NOT falsely wake up under heavy grain with MAD fallback!
					GpuResidualInput madDormantIn = madGpuIn;
					madDormantIn.dormantCoarseMode = true;
					GpuReadbackResult madDormantRb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, madDormantIn, madDormantRb, 12));
					Assert::AreEqual(0u, madDormantRb.totalActiveCells,
						L"Dormant coarse scan with GPU MAD fallback must NOT suffer false wake-ups on heavy grain");
				}

				// -----------------------------------------------------------------
				// 2. HIGH-2 Trap: Isoluminant ball (|Delta Y| == 0) waking csResidualDormantChroma
				// -----------------------------------------------------------------
				{
					const ResidualInput isoCpuIn = BuildBidirectionalInput(isoSeq, 2, true);
					const GroundTruthBall& gt = isoSeq.frames[2].gtBalls[0];

					// Mandatory Luma-Only Dormant Negative Control: |Delta Y| == 0 leaves csResidualDormant blind!
					Config lumaCfg;
					lumaCfg.enabled = true;
					lumaCfg.enableChromaResidual = false;
					GpuResidualInput lumaDormantIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), lumaCfg, isoCpuIn, lumaDormantIn, &why));
					lumaDormantIn.dormantCoarseMode = true;
					GpuReadbackResult lumaDormantRb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), lumaCfg, lumaDormantIn, lumaDormantRb, 20));
					Assert::IsFalse(lumaDormantRb.chromaUsed);
					Assert::AreEqual(0u, lumaDormantRb.totalActiveCells,
						L"HIGH-2 negative control: luma-only dormant scan must see 0 active cells on |Delta Y|==0 ball");

					// Chroma-enabled Dormant wake-up (csResidualDormantChroma): wakes cleanly and extracts the ball!
					Config chromaCfg;
					chromaCfg.enabled = true;
					chromaCfg.enableChromaResidual = true;
					GpuResidualInput chromaDormantIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), chromaCfg, isoCpuIn, chromaDormantIn, &why));
					chromaDormantIn.dormantCoarseMode = true;
					GpuReadbackResult chromaDormantRb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), chromaCfg, chromaDormantIn, chromaDormantRb, 21));
					Assert::IsTrue(chromaDormantRb.dormantCoarse);
					Assert::IsTrue(chromaDormantRb.chromaUsed, L"csResidualDormantChroma must report chromaUsed == true");
					Assert::IsTrue(chromaDormantRb.totalActiveCells >= 1u,
						L"HIGH-2: isoluminant optic-yellow ball MUST wake csResidualDormantChroma with >= 1 active cell");

					ResidualOutput isoWakeOut;
					Assert::IsTrue(ExtractBlobsFromGpuCells(chromaCfg, isoCpuIn, chromaDormantRb, ws, isoWakeOut));
					Assert::AreEqual(1u, isoWakeOut.blobCount);
					Assert::IsTrue(std::hypot(isoWakeOut.blobs[0].cx - gt.cx, isoWakeOut.blobs[0].cy - gt.cy) < 1.5,
						L"Blob extracted from dormant coarse wake-up cell must lock onto isoluminant ball centroid");
				}

				// -----------------------------------------------------------------
				// 3. LOW-1 Trap: Normal sceneDiscontinuity / !camPrevUsable abstention != GpuFailure::InvalidInput
				// -----------------------------------------------------------------
				{
					Config cfg;
					cfg.enabled = true;
					const ResidualInput validCpuIn = BuildBidirectionalInput(isoSeq, 2, true);
					GpuResidualInput validGpuIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, validCpuIn, validGpuIn, &why));

					// Negative control: genuinely invalid input (missing lumaPrevSrv) MUST set GpuFailure::InvalidInput.
					GpuResidualInput badIn = validGpuIn;
					badIn.lumaPrevSrv = nullptr;
					Assert::IsFalse(gpu.Submit(be->context.Get(), cfg, badIn, 30));
					Assert::AreEqual(static_cast<int>(GpuFailure::InvalidInput), static_cast<int>(gpu.LastFailure()));
					Assert::IsFalse(gpu.LastError().empty());

					// Subsequent normal sceneDiscontinuity abstention MUST clear lastFailure_ to GpuFailure::None!
					GpuResidualInput cutIn = validGpuIn;
					cutIn.sceneDiscontinuity = true;
					Assert::IsFalse(gpu.Submit(be->context.Get(), cfg, cutIn, 31));
					Assert::AreEqual(static_cast<int>(GpuFailure::None), static_cast<int>(gpu.LastFailure()),
						L"LOW-1: normal sceneDiscontinuity abstention in Submit must NOT report GpuFailure::InvalidInput");
					Assert::IsTrue(gpu.LastError().empty());

					GpuReadbackResult cutRb;
					Assert::IsFalse(gpu.RunSync(be->context.Get(), cfg, cutIn, cutRb, 32));
					Assert::AreEqual(AbstainReason::SceneDiscontinuity, cutRb.abstainReason);
					Assert::AreEqual(static_cast<int>(GpuFailure::None), static_cast<int>(gpu.LastFailure()));

					// Re-arm InvalidInput, then check !camPrevUsable and !camNextUsable abstentions!
					Assert::IsFalse(gpu.Submit(be->context.Get(), cfg, badIn, 33));
					Assert::AreEqual(static_cast<int>(GpuFailure::InvalidInput), static_cast<int>(gpu.LastFailure()));

					GpuResidualInput noCamIn = validGpuIn;
					noCamIn.camPrevUsable = false;
					GpuReadbackResult noCamRb;
					Assert::IsFalse(gpu.Submit(be->context.Get(), cfg, noCamIn, 34));
					Assert::AreEqual(static_cast<int>(GpuFailure::None), static_cast<int>(gpu.LastFailure()),
						L"LOW-1: !camPrevUsable abstention must keep GpuFailure::None");
					Assert::IsFalse(gpu.RunSync(be->context.Get(), cfg, noCamIn, noCamRb, 35));
					Assert::AreEqual(AbstainReason::NoUsableCamera, noCamRb.abstainReason);
					Assert::AreEqual(static_cast<int>(GpuFailure::None), static_cast<int>(gpu.LastFailure()));
				}

				// -----------------------------------------------------------------
				// 4. Widened 8-DOF Perspective Broadcast Homography (fitsSharedTile) + 2.39:1 Letterbox Early-Out Parity
				// -----------------------------------------------------------------
				{
					const int hw = 480, hh = 270; // 960x540 source
					const double scale = 2.0;
					CameraModel::Rect scopePic;
					scopePic.left = 0;
					scopePic.top = 68;    // 2.39:1 letterbox bars (top 68 src px, bottom 68 src px -> exercises Speedup #3a!)
					scopePic.right = hw * 2;
					scopePic.bottom = hh * 2 - 68;
					const double picCx = scopePic.CentreX();
					const double picCy = scopePic.CentreY();

					// True 8-DOF perspective broadcast pan/tilt/zoom homography:
					// Non-zero perspective terms h[6]=1.8e-5, h[7]=-1.2e-5 (> 1e-8 so pre-6eac49ffb affine gate rejected it!),
					// while max 16x8 tile drift is ~0.35 half-px (< 0.95 half-px so widened fitsSharedTile selects csResidualLumaTile!).
					CameraModel::Params hPrevToCur;
					hPrevToCur.type = CameraModel::ModelType::Homography;
					hPrevToCur.h[0] = 1.004;  hPrevToCur.h[1] = -0.003; hPrevToCur.h[2] = -5.5;
					hPrevToCur.h[3] = 0.002;  hPrevToCur.h[4] = 0.998;  hPrevToCur.h[5] = 1.75;
					hPrevToCur.h[6] = 1.8e-5; hPrevToCur.h[7] = -1.2e-5; hPrevToCur.h[8] = 1.0;

					CameraModel::Params hCurToNext = hPrevToCur;
					const CameraModel::Params mapToPrev = InvertHomography(hPrevToCur);
					const CameraModel::Params mapToNext = hCurToNext;

					const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
					std::vector<float> yPrev(n), yCur(n), yNext(n);
					std::vector<float> zeroChroma(n, 0.0f);

					auto evalWorld = [&](double wx, double wy) -> float
					{
						const double v = 0.35 + 0.10 * std::sin(wx * 0.07) * std::cos(wy * 0.09) +
							0.06 * std::cos((wx - wy) * 0.19);
						const double line = std::fmax(0.0, 2.2 - std::fabs(wy - picCy));
						return static_cast<float>(std::fmin(1.0, v * (1.0 - 0.4 * line) + 0.36 * line));
					};

					// Populate prev and next on their native grids, and warp cur consistently + stamp ball in cur + clutter in bars!
					for (int y = 0; y < hh; ++y)
					{
						const double sy = (y + 0.5) * scale;
						for (int x = 0; x < hw; ++x)
						{
							const double sx = (x + 0.5) * scale;
							const size_t idx = static_cast<size_t>(y) * hw + x;
							yPrev[idx] = evalWorld(sx, sy);

							// Map cur -> prev to synthesize exact 8-DOF background correspondence:
							double pxC = 0.0, pyC = 0.0;
							CameraModel::Apply(mapToPrev, sx - picCx, sy - picCy, &pxC, &pyC);
							yCur[idx] = evalWorld(pxC + picCx, pyC + picCy);

							// Map next -> cur -> prev:
							const CameraModel::Params invNext = InvertHomography(mapToNext);
							double cxC = 0.0, cyC = 0.0, p2x = 0.0, p2y = 0.0;
							CameraModel::Apply(invNext, sx - picCx, sy - picCy, &cxC, &cyC);
							CameraModel::Apply(mapToPrev, cxC, cyC, &p2x, &p2y);
							yNext[idx] = evalWorld(p2x + picCx, p2y + picCy);

							// Put bright transient bar artifacts inside top/bottom letterbox bars (must be skipped by picRect early-out!):
							if (sy < scopePic.top - 4.0 || sy >= scopePic.bottom + 4.0)
								yCur[idx] = 0.98f;
						}
					}

					// Stamp a compact fast ball inside active scope picture at cur (510, 260 src px) and far away in prev/next!
					auto stampSrcDisc = [&](std::vector<float>& plane, double cxSrc, double cySrc, double radSrc, float val)
					{
						for (int y = 0; y < hh; ++y)
						{
							const double sy = (y + 0.5) * scale;
							for (int x = 0; x < hw; ++x)
							{
								const double sx = (x + 0.5) * scale;
								const double d = std::hypot(sx - cxSrc, sy - cySrc);
								const float a = static_cast<float>(std::fmin(1.0, std::fmax(0.0, (radSrc + 1.0 - d) * 0.5)));
								if (a > 0.0f)
								{
									const size_t idx = static_cast<size_t>(y) * hw + x;
									plane[idx] = plane[idx] * (1.0f - a) + val * a;
								}
							}
						}
					};
					stampSrcDisc(yPrev, 430.0, 230.0, 6.0, 0.95f);
					stampSrcDisc(yCur, 510.0, 260.0, 6.0, 0.95f);
					stampSrcDisc(yNext, 590.0, 290.0, 6.0, 0.95f);

					ResidualInput in8;
					in8.lumaPrev = yPrev.data();
					in8.lumaCur = yCur.data();
					in8.lumaNext = yNext.data();
					in8.cbPrev = zeroChroma.data();
					in8.cbCur = zeroChroma.data();
					in8.cbNext = zeroChroma.data();
					in8.crPrev = zeroChroma.data();
					in8.crCur = zeroChroma.data();
					in8.crNext = zeroChroma.data();
					in8.width = hw;
					in8.height = hh;
					in8.sourceScale = static_cast<float>(scale);
					in8.camPrevToCur = hPrevToCur;
					in8.camCurToNext = hCurToNext;
					in8.camPrevUsable = true;
					in8.camNextUsable = true;
					in8.camSigmaPx = 0.25;
					in8.picture = scopePic;
					in8.uniformGrainSigma = 0.004;
					in8.uniformChromaGrainSigma = 0.004;

					// 1) CPU Luma-only reference
					Config lumaCfg;
					lumaCfg.enabled = true;
					lumaCfg.enableChromaResidual = false;
					ResidualWorkspace cpuWs;
					ResidualOutput cpuOut;
					Assert::IsTrue(DetectFastObjectBlobs(lumaCfg, in8, cpuWs, cpuOut));
					Assert::AreEqual(1u, cpuOut.blobCount, L"8-DOF homography + 2.39:1 scope bars must detect only the true ball");

					// 2) GPU csResidualLumaTile (useTileFast == true, fastSparseOut == true)
					GpuResidualInput gpuTileIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), lumaCfg, in8, gpuTileIn, &why));
					GpuReadbackResult rbTile;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), lumaCfg, gpuTileIn, rbTile, 40));

					// 3) GPU full-write mode (writeZMap = true, writeCellGrid = true -> fastSparseOut == false, bypasses upper-bound gate & bar early-out)
					GpuResidualInput gpuDenseIn = gpuTileIn;
					gpuDenseIn.writeZMap = true;
					gpuDenseIn.writeCellGrid = true;
					GpuReadbackResult rbDense;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), lumaCfg, gpuDenseIn, rbDense, 41));
					Assert::IsNotNull(gpu.ZMapSrv());
					Assert::IsNotNull(gpu.CellGridSrv());

					// Verify exact cell-for-cell parity across CPU == csResidualLumaTile (fastSparseOut) == Dense (writeZMap+writeCellGrid)!
					Assert::AreEqual(cpuOut.activeCells, rbTile.totalActiveCells,
						L"Widened 8-DOF csResidualLumaTile + Speedup #2/#3 must match CPU activeCells identically");
					Assert::AreEqual(rbDense.totalActiveCells, rbTile.totalActiveCells,
						L"Speedup #2 upper-bound gate & Speedup #3 bar early-out must be 100% lossless vs dense evaluation");
					for (uint32_t ci = 0; ci < rbTile.cellCount; ++ci)
					{
						Assert::AreEqual(rbDense.cells[ci].cellXY, rbTile.cells[ci].cellXY);
						Assert::AreEqual(rbDense.cells[ci].GrowCount(), rbTile.cells[ci].GrowCount());
						Assert::AreEqual(rbDense.cells[ci].maxAbsZ, rbTile.cells[ci].maxAbsZ, 1e-4f);
						Assert::AreEqual(rbDense.cells[ci].zCell, rbTile.cells[ci].zCell, 1e-4f);
					}

					ResidualOutput gpuTileBlobs;
					Assert::IsTrue(ExtractBlobsFromGpuCells(lumaCfg, in8, rbTile, ws, gpuTileBlobs));
					Assert::AreEqual(1u, gpuTileBlobs.blobCount);
					Assert::IsTrue(std::hypot(gpuTileBlobs.blobs[0].cx - cpuOut.blobs[0].cx,
						gpuTileBlobs.blobs[0].cy - cpuOut.blobs[0].cy) <= 0.01);
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RedTeamHigh3MultiCellHysteresisBfsAndWorkspaceCleanlinessAfterCpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RedTeamHigh3MultiCellHysteresisBfsAndWorkspaceCleanlinessAfterCpu)
		{
			using namespace FastObjects;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available);
			const auto backends = ActiveBackends(rig);

			const int hw = 240, hh = 136; // 480x272 source (d_max = 0.03 * 272 = 8.16 px > minor axis of 2-row tail)
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			std::vector<float> bg(n, 0.25f);
			std::vector<float> cur = bg;

			// Noise floor: uniformGrainSigma = 0.01, quantization override = 1e-6 -> sigma_diff = sqrt(2)*0.01 = 0.0141421356.
			//  * Seed cell (cx=10, cy=10 -> hx in [40..43], hy in [40..41]): residual = +0.070 -> z = 4.95 >= 4.0 (ACTIVE SEED CELL!).
			//  * Connected hysteresis tail spanning 4 additional 4x4 cells (cx=11, 12, 13, 14 -> hx in [44..59], hy = 40):
			//    1 row of 4 pixels per cell at residual = +0.046 -> per-pixel z = 3.25 in [grow=3.0, seed=4.0),
			//    while cell maxAbsZ = 3.25 < 4.0 and cell zCell = (4 * 3.25) / sqrt(16) = 3.25 < 4.0!
			//    Thus GPU Pass 1 emits ONLY 1 active cell (10, 10), and BFS MUST lazily populate 4 halo cells (11..14, 10)
			//    well beyond a 1-cell border!
			for (int hy = 40; hy <= 41; ++hy)
				for (int hx = 40; hx <= 43; ++hx)
					cur[static_cast<size_t>(hy) * static_cast<size_t>(hw) + static_cast<size_t>(hx)] = 0.25f + 0.070f;
			for (int hx = 44; hx <= 59; ++hx)
				cur[static_cast<size_t>(40) * static_cast<size_t>(hw) + static_cast<size_t>(hx)] = 0.25f + 0.046f;

			Config cfg;
			cfg.enabled = true;
			cfg.enableChromaResidual = false;
			cfg.enableDirectionalStreakFilter = false; // Isolate pure 1-active-cell + 4-halo-cell hysteresis BFS
			cfg.quantizationStepOverride = 1e-6;

			ResidualInput tailIn;
			tailIn.lumaPrev = bg.data();
			tailIn.lumaCur = cur.data();
			tailIn.lumaNext = bg.data();
			tailIn.width = hw;
			tailIn.height = hh;
			tailIn.sourceScale = 2.0f;
			tailIn.camPrevToCur = IdentityHomography();
			tailIn.camCurToNext = IdentityHomography();
			tailIn.camPrevUsable = true;
			tailIn.camNextUsable = true;
			tailIn.camSigmaPx = 0.0; // Isolate pure hysteresis connectivity across 5 cells!
			tailIn.uniformGrainSigma = 0.01;

			ResidualWorkspace cpuWs;
			ResidualOutput cpuTailOut;
			Assert::IsTrue(DetectFastObjectBlobs(cfg, tailIn, cpuWs, cpuTailOut));
			Assert::AreEqual(1u, cpuTailOut.activeCells,
				L"Test setup invariant: only seed cell (10,10) triggers >= 4 sigma, while 4 neighbor cells hold 3.25-sigma grow tail");
			Assert::AreEqual(1u, cpuTailOut.blobCount);
			Assert::AreEqual(24.0f, cpuTailOut.blobs[0].areaHalfPx, 0.01f,
				L"CPU reference BFS must connect 8 seed pixels + 16 grow pixels across all 5 cells (area == 24 half-px)");

			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				FastObjectGpuUploader uploader;
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));

				GpuResidualInput gpuTailIn;
				Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, tailIn, gpuTailIn, &why));
				GpuReadbackResult tailRb;
				Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuTailIn, tailRb, 60));
				Assert::AreEqual(1u, tailRb.totalActiveCells);

				// 1. Verify 5-cell lazy BFS connectivity across 4 halo boundaries!
				ResidualWorkspace sharedWs;
				ResidualOutput gpuTailOut;
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, tailIn, tailRb, sharedWs, gpuTailOut));
				Assert::AreEqual(1u, gpuTailOut.blobCount);
				Assert::AreEqual(24.0f, gpuTailOut.blobs[0].areaHalfPx, 0.01f,
					L"HIGH-3: ExtractBlobsFromGpuCells lazy populateCell MUST connect all 5 cells (24 half-px, zero 1-cell halo truncation)");
				Assert::AreEqual(cpuTailOut.blobs[0].cx, gpuTailOut.blobs[0].cx, 1e-4f);
				Assert::AreEqual(cpuTailOut.blobs[0].streakLenPx, gpuTailOut.blobs[0].streakLenPx, 1e-3f);
				Assert::IsTrue(sharedWs.populatedCells.empty(), L"populatedCells list must be cleaned at end of frame");

				// 2. Verify active-frame CPU DetectFastObjectBlobs -> GPU ExtractBlobsFromGpuCells workspace sanitization!
				std::vector<float> otherCur = bg;
				for (int hy = 80; hy < 86; ++hy)
					for (int hx = 100; hx < 106; ++hx)
						otherCur[static_cast<size_t>(hy) * static_cast<size_t>(hw) + static_cast<size_t>(hx)] = 0.90f;
				// Also place dirty pixels right adjacent to cell (10,10) in CPU run to prove stale sampleMask/visited cannot leak!
				for (int hy = 36; hy < 40; ++hy)
					for (int hx = 40; hx < 44; ++hx)
						otherCur[static_cast<size_t>(hy) * static_cast<size_t>(hw) + static_cast<size_t>(hx)] = 0.85f;

				ResidualInput dirtyCpuIn = tailIn;
				dirtyCpuIn.lumaCur = otherCur.data();
				ResidualOutput dirtyCpuOut;
				Assert::IsTrue(DetectFastObjectBlobs(cfg, dirtyCpuIn, sharedWs, dirtyCpuOut));
				Assert::IsFalse(sharedWs.gpuSparseClean, L"DetectFastObjectBlobs must mark ws.gpuSparseClean = false");

				ResidualOutput afterDirtyGpuOut;
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, tailIn, tailRb, sharedWs, afterDirtyGpuOut));
				Assert::IsTrue(sharedWs.gpuSparseClean);
				Assert::AreEqual(24.0f, afterDirtyGpuOut.blobs[0].areaHalfPx, 0.01f,
					L"Workspace dirtied by prior active CPU DetectFastObjectBlobs must NOT leak stale mask bits into GPU extraction");

				// 3. Adversarial Red-Team Trap (HIGH-NEW-1):
				//    Prior CPU DetectFastObjectBlobs on a QUIET frame with blockLabels != nullptr:
				//    BuildLargeObjectMasks shrinks ws.visited.size() to gcount = guardGridW * guardGridH (<< width * height),
				//    while ws.sampleMask.size() == width * height and DetectFastObjectBlobs returns early on totalActiveCells == 0!
				//    Then ExtractBlobsFromGpuCells runs on the SAME workspace with active GPU cells:
				//    ws.visited MUST be resized back to >= width * height BEFORE std::fill(ws.visited.begin(), begin() + n, 0)
				//    and ws.visited[0..n-1] indexing (otherwise unreserved workspaces suffer a 64x heap buffer overflow!).
				ResidualWorkspace quietThenGpuWs;
				const int guardW = (hw * 2 + 15) / 16; // 30
				const int guardH = (hh * 2 + 15) / 16; // 17 -> gcount = 510 << n = 32,640!
				// Reserve capacity >= n so the test catches the exact size/bounds violation via Assert without corrupting the test runner heap!
				quietThenGpuWs.Reserve(hw, hh, guardW, guardH);

				std::vector<uint8_t> camLabels(static_cast<size_t>(guardW) * static_cast<size_t>(guardH),
					static_cast<uint8_t>(CameraModel::Label::Camera));
				ResidualInput quietCpuWithLabels = tailIn;
				quietCpuWithLabels.lumaCur = bg.data(); // Quiet frame: 0 active cells!
				quietCpuWithLabels.blockLabels = camLabels.data();
				quietCpuWithLabels.guardGridW = guardW;
				quietCpuWithLabels.guardGridH = guardH;
				quietCpuWithLabels.guardBlockSrcPx = 16.0;

				ResidualOutput quietCpuOut;
				Assert::IsTrue(DetectFastObjectBlobs(cfg, quietCpuWithLabels, quietThenGpuWs, quietCpuOut));
				Assert::AreEqual(0u, quietCpuOut.activeCells);

				ResidualInput activeWithLabels = tailIn;
				activeWithLabels.blockLabels = camLabels.data();
				activeWithLabels.guardGridW = guardW;
				activeWithLabels.guardGridH = guardH;
				activeWithLabels.guardBlockSrcPx = 16.0;

				ResidualOutput postQuietGpuOut;
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, activeWithLabels, tailRb, quietThenGpuWs, postQuietGpuOut));
				Assert::IsTrue(quietThenGpuWs.visited.size() >= n,
					L"HIGH-NEW-1: ExtractBlobsFromGpuCells must ensure ws.visited.size() >= width*height when ws.sampleMask.size() == n "
					L"after CPU BuildLargeObjectMasks shrank ws.visited to gcount (prevents 64x heap buffer overflow on unreserved ws!)");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(HardwareGpuBenchmarkDiagnostics4K60And1080p60)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HardwareGpuBenchmarkDiagnostics4K60And1080p60)
		{
			using namespace FastObjects;

			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Bench,
				"HardwareGpuBenchmarkDiagnostics4K60And1080p60",
				HardwarePrerequisites::BenchOptedIn(),
				"set VP_TEST_BENCH=1"))
			{
				return;
			}

			const GpuTestRig& rig = EnsureGpuTestRig(true);
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"HardwareGpuBenchmarkDiagnostics4K60And1080p60",
				rig.hardware.available,
				rig.hardware.reason))
			{
				return;
			}

			const D3D11Backend& hw = rig.hardware;
			ID3D11Device* dev = hw.device.Get();
			ID3D11DeviceContext* ctx = hw.context.Get();

			FastObjectGpu gpu;
			std::string why;
			Assert::IsTrue(gpu.Init(dev, &why));
			gpu.EnableTiming(true);
			Assert::IsTrue(gpu.TimingEnabled());

			FastObjectGpuUploader uploader;
			Assert::IsTrue(uploader.Init(dev, &why));

			struct BenchCase
			{
				const char* label;
				int halfW;
				int halfH;
				int balls;
				bool dormant;
				bool chroma;
			};

			const BenchCase cases[9] = {
				{ "4K60 Active (Chroma 3-DOF)",      1920, 1080, 1, false, true  },
				{ "4K60 Active (Luma TileFast)",     1920, 1080, 1, false, false },
				{ "4K60 Dormant (Chroma 3-DOF)",     1920, 1080, 0, true,  true  },
				{ "4K60 Dormant (Luma Coarse)",      1920, 1080, 0, true,  false },
				{ "1080p60 Active (Chroma 3-DOF)",    960,  540, 1, false, true  },
				{ "1080p60 Active (Luma TileFast)",   960,  540, 1, false, false },
				{ "1080p60 Dormant (Chroma 3-DOF)",   960,  540, 0, true,  true  },
				{ "1080p60 Dormant (Luma Coarse)",    960,  540, 0, true,  false },
				{ "4K60 2-Ball Active (Chroma)",     1920, 1080, 2, false, true  }
			};

			constexpr int kWarmupRuns = 8;
			constexpr int kTimedRuns = 41;

			std::string report = "\n=== FastObjectGpu D3D11 CS 5.0 Hardware Diagnostic Benchmark (" + hw.name + ") ===\n";
			char hdrLine[192];
			std::snprintf(hdrLine, sizeof(hdrLine),
				"%-32s | %8s | %8s | %8s | %7s | %10s\n",
				"Scenario", "Median", "P95", "Min", "Cells", "VRAM (B)");
			report += hdrLine;
			report += "-----------------------------------------------------------------------------------------\n";

			ResidualWorkspace blobWs;

			for (int ci = 0; ci < 9; ++ci)
			{
				const BenchCase& bc = cases[ci];
				DirectHalfResBenchmarkTriplet scene;
				scene.Build(bc.halfW, bc.halfH, bc.balls);
				const ResidualInput cpuIn = scene.ToResidualInput();

				Config cfg;
				cfg.enabled = true;
				cfg.enableChromaResidual = bc.chroma;

				GpuResidualInput gpuIn;
				Assert::IsTrue(uploader.Upload(ctx, cfg, cpuIn, gpuIn, &why));
				gpuIn.dormantCoarseMode = bc.dormant;

				for (int w = 0; w < kWarmupRuns; ++w)
				{
					GpuReadbackResult wrb;
					Assert::IsTrue(gpu.RunSync(ctx, cfg, gpuIn, wrb, static_cast<uint64_t>(w)));
				}

				std::vector<double> samplesMs;
				samplesMs.reserve(kTimedRuns);
				GpuReadbackResult lastRb;
				for (int it = 0; it < kTimedRuns; ++it)
				{
					ctx->Flush();
					Assert::IsTrue(gpu.RunSync(ctx, cfg, gpuIn, lastRb, static_cast<uint64_t>(100 + it)));
					if (lastRb.timing.valid && std::isfinite(lastRb.timing.gpuMs) && lastRb.timing.gpuMs > 0.0)
						samplesMs.push_back(lastRb.timing.gpuMs);
				}

				Assert::IsTrue(samplesMs.size() >= 30u, L"Hardware D3D11 timestamp queries must yield valid positive GPU ms samples");
				std::sort(samplesMs.begin(), samplesMs.end());
				const double minMs = samplesMs.front();
				const double medMs = samplesMs[samplesMs.size() / 2u];
				const size_t p95Idx = std::min(samplesMs.size() - 1u, (samplesMs.size() * 95u) / 100u);
				const double p95Ms = samplesMs[p95Idx];
				const size_t vramBytes = gpu.AllocatedVramBytes();

				// Functional & VRAM invariants (zero flaky wall-clock thresholds!).
				Assert::AreEqual(FastObjectGpu::EstimatedVramBytes(1920, 1080, false, true, false), vramBytes,
					L"Hardware GPU AllocatedVramBytes must equal exact EstimatedVramBytes (16,800 B)");
				if (bc.balls == 0)
				{
					Assert::AreEqual(0u, lastRb.totalActiveCells, L"Quiet Dormant benchmark scene must produce 0 active cells");
				}
				else if (bc.balls == 1)
				{
					Assert::IsTrue(lastRb.totalActiveCells >= 1u, L"1-ball Active benchmark scene must detect >= 1 active cell");
				}
				else if (bc.balls == 2)
				{
					ResidualOutput twoBallOut;
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, cpuIn, lastRb, blobWs, twoBallOut));
					Assert::AreEqual(2u, twoBallOut.blobCount, L"4K60 2-Ball Active benchmark scene must extract both balls cleanly");
				}

				char row[192];
				std::snprintf(row, sizeof(row),
					"%-32s | %6.4fms | %6.4fms | %6.4fms | %7u | %10zu\n",
					bc.label, medMs, p95Ms, minMs, lastRb.totalActiveCells, vramBytes);
				report += row;
			}

			report += "=========================================================================================\n";
			Logger::WriteMessage(report.c_str());
		}

		// =====================================================================
		// Milestone 4 Independent Carbon High Synthetic Red-Team Test Suite
		// =====================================================================

		BEGIN_TEST_METHOD_ATTRIBUTE(M4RedTeamPSkipImmuneMadParityQuantFallbackAndCollapseControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M4RedTeamPSkipImmuneMadParityQuantFallbackAndCollapseControl)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"WARP CS 5.0 backend must be available");
			const auto backends = ActiveBackends(rig);

			const int hw = 960;
			const int hh = 540; // 1920x1080 source (scale = 2.0)
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const double scale = 2.0;

			Config cfg;
			cfg.enabled = true;
			cfg.enableChromaResidual = false;
			cfg.lumaBitDepth = 10;
			cfg.lumaFullScale = 1.0;

			const double sigmaQ = cfg.QuantizationSigma(); // (1/1023) / sqrt(12)
			const double quantDiffFloor = std::sqrt(2.0) * sigmaQ;
			const double trueGrainSigma = 0.020;
			const double trueDiffSigma = std::sqrt(2.0 * trueGrainSigma * trueGrainSigma + 2.0 * sigmaQ * sigmaQ);

			// 4.0 src px/frame (+2.0 half-px/frame) integer camera pan so P_SKIP CTUs have exact |d| == 0.0
			// after camera compensation while still exercising homography warping on CPU & GPU.
			const CameraModel::Params camStep = MakePanZoomHomography(4.0, 0.0, 1.0);

			auto evalStaticPitch = [&](double wx, double wy) -> float
			{
				const double v = 0.24 + 0.03 * std::sin(wx * 0.05) * std::cos(wy * 0.06);
				return static_cast<float>(v);
			};

			std::vector<float> yPrev(n), yCur(n), yNext(n);
			std::vector<float> flatPrev(n), flatCur(n), flatNext(n);

			// Build an exact 512-point zero-mean, unit-variance Gaussian quantile table via Newton solve of
			// 0.5 * erfc(-z / sqrt(2)) = (i + 0.5) / 512 so both CPU's 2x2 grid and GPU's 64x16 stratified grid
			// sample true N(0, sigma_g^2) noise without 256-sample Monte Carlo median luck.
			double unitGauss[512];
			for (int qi = 0; qi < 512; ++qi)
			{
				const double p = (static_cast<double>(qi) + 0.5) / 512.0;
				double z = 0.0;
				for (int it = 0; it < 14; ++it)
				{
					const double cdf = 0.5 * std::erfc(-z / kSqrt2);
					const double pdf = (1.0 / std::sqrt(2.0 * kPi)) * std::exp(-0.5 * z * z);
					z -= (cdf - p) / std::fmax(pdf, 1e-30);
				}
				unitGauss[qi] = z;
			}
			auto hashNoise = [&](int wxInt, int wyInt, int salt) -> double
			{
				uint64_t h = static_cast<uint64_t>(static_cast<uint32_t>(wxInt)) * 0x9E3779B97F4A7C15ull ^
					(static_cast<uint64_t>(static_cast<uint32_t>(wyInt)) * 0xBF58476D1CE4E5B9ull) ^
					(static_cast<uint64_t>(static_cast<uint32_t>(salt)) * 0x94D049BB133111EBull);
				h ^= (h >> 30);
				h *= 0xBF58476D1CE4E5B9ull;
				h ^= (h >> 27);
				return unitGauss[h & 511ull];
			};

			auto evalFramePixel = [&](int tStep, double sx, double sy, size_t* skipCounter) -> float
			{
				// camStep = MakePanZoomHomography(+4.0, 0.0, 1.0) shifts world->image by -4.0*tStep,
				// so wx = sx + 4.0 * tStep aligns prev (tStep=-1), cur (tStep=0), next (tStep=+1) identically!
				const double wx = sx + 4.0 * static_cast<double>(tStep);
				const double wy = sy;
				const float bg = evalStaticPitch(wx, wy);

				// World-aligned 32x32 source-px HEVC CTUs: exact 75% P_SKIP (|d| == 0.0) and 25% active noisy CTUs.
				const int ctuX = static_cast<int>(std::floor(wx / 32.0));
				const int ctuY = static_cast<int>(std::floor(wy / 32.0));
				const bool isActiveCtu = (((ctuX + ctuY) & 3) == 0);
				if (!isActiveCtu)
				{
					if (skipCounter)
						++(*skipCounter);
					return bg;
				}
				const double nVal = hashNoise(static_cast<int>(std::lround(wx)), static_cast<int>(std::lround(wy)), tStep + 17) * trueGrainSigma;
				return static_cast<float>(std::fmin(1.0, std::fmax(0.0, static_cast<double>(bg) + nVal)));
			};

			size_t skipPixels = 0;
			for (int y = 0; y < hh; ++y)
			{
				const double sy = (static_cast<double>(y) + 0.5) * scale;
				for (int x = 0; x < hw; ++x)
				{
					const double sx = (static_cast<double>(x) + 0.5) * scale;
					const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x);

					flatPrev[idx] = evalStaticPitch(sx - 4.0, sy);
					flatCur[idx] = evalStaticPitch(sx, sy);
					flatNext[idx] = evalStaticPitch(sx + 4.0, sy);

					yPrev[idx] = evalFramePixel(-1, sx, sy, nullptr);
					yCur[idx] = evalFramePixel(0, sx, sy, &skipPixels);
					yNext[idx] = evalFramePixel(1, sx, sy, nullptr);
				}
			}

			// Verify synthetic stream genuinely has ~75% P_SKIP background.
			const double skipFrac = static_cast<double>(skipPixels) / static_cast<double>(n);
			Assert::IsTrue(skipFrac >= 0.74 && skipFrac <= 0.76,
				L"Synthetic stream must contain ~75% exact-zero P_SKIP background macroblocks");

			// Stamp a fast bright flying ball into both streams (r=6.0 src px on P_SKIP+noise stream;
			// r=3.5 src px tennis ball on truly flat zero-noise stream so even-grid ball footprint < 16 MAD samples!).
			auto stampBallTriplet = [&](std::vector<float>& p, std::vector<float>& c, std::vector<float>& nx, double radSrc)
			{
				auto stampOne = [&](std::vector<float>& img, double cxSrc, double cySrc)
				{
					for (int y = 0; y < hh; ++y)
					{
						const double sy = (static_cast<double>(y) + 0.5) * scale;
						if (std::fabs(sy - cySrc) > radSrc + 3.0) continue;
						for (int x = 0; x < hw; ++x)
						{
							const double sx = (static_cast<double>(x) + 0.5) * scale;
							const double d = std::hypot(sx - cxSrc, sy - cySrc);
							const float a = static_cast<float>(std::fmin(1.0, std::fmax(0.0, (radSrc + 1.0 - d) * 0.5)));
							if (a > 0.0f)
							{
								const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x);
								img[idx] = img[idx] * (1.0f - a) + 0.92f * a;
							}
						}
					}
				};
				stampOne(p, 880.0, 520.0);
				stampOne(c, 920.0, 508.0);
				stampOne(nx, 960.0, 496.0);
			};
			stampBallTriplet(yPrev, yCur, yNext, 6.0);
			stampBallTriplet(flatPrev, flatCur, flatNext, 3.5);

			ResidualInput pskipIn;
			pskipIn.lumaPrev = yPrev.data();
			pskipIn.lumaCur = yCur.data();
			pskipIn.lumaNext = yNext.data();
			pskipIn.width = hw;
			pskipIn.height = hh;
			pskipIn.sourceScale = static_cast<float>(scale);
			pskipIn.camPrevToCur = camStep;
			pskipIn.camCurToNext = camStep;
			pskipIn.camPrevUsable = true;
			pskipIn.camNextUsable = true;
			pskipIn.camSigmaPx = 0.0;
			pskipIn.uniformGrainSigma = -1.0; // Trigger MAD noise floor!

			// 1. Mandatory In-Test Negative Control A: Naive un-immune MAD over all Camera samples (75% zeros) collapses to 0!
			{
				std::vector<float> allDiffs;
				allDiffs.reserve(n / 4);
				for (int y = 0; y < hh; y += 2)
				{
					for (int x = 0; x + 2 < hw; x += 2)
					{
						// mapToPrev = InvertHomography(camStep) maps cur(x) -> prev(x + 2)!
						const float d = std::fabs(yCur[static_cast<size_t>(y) * hw + x] - yPrev[static_cast<size_t>(y) * hw + (x + 2)]);
						allDiffs.push_back(d);
					}
				}
				std::nth_element(allDiffs.begin(), allDiffs.begin() + static_cast<std::ptrdiff_t>(allDiffs.size() / 2), allDiffs.end());
				const double naiveUnimmuneSigma = kMadToSigma * static_cast<double>(allDiffs[allDiffs.size() / 2]);
				Assert::AreEqual(0.0, naiveUnimmuneSigma, 1e-7,
					L"Naive un-immune MAD negative control on 75% P_SKIP stream must collapse to 0.0");
			}

			// 2. Mandatory In-Test Negative Control B: Collapsed un-immune diff sigma = 0.0016 explodes into ClutterOverflow!
			ResidualWorkspace cpuWs;
			{
				ResidualInput collapsedCpuIn = pskipIn;
				collapsedCpuIn.uniformGrainSigma = 0.0016 / kSqrt2; // diffSigma = 0.0016
				ResidualOutput collapsedCpuOut;
				Assert::IsFalse(DetectFastObjectBlobs(cfg, collapsedCpuIn, cpuWs, collapsedCpuOut),
					L"Collapsed sigma = 0.0016 negative control on 75% P_SKIP + 25% noisy stream must explode into ClutterOverflow");
				Assert::IsTrue(collapsedCpuOut.clutterOverflow);
				Assert::IsTrue(collapsedCpuOut.activeCells > collapsedCpuOut.effectiveMaxActiveCells);
			}

			// 3. CPU P_SKIP-Immune MAD Verification: within <= 2% of trueDiffSigma and detects ONLY the flying ball!
			ResidualOutput cpuOut;
			Assert::IsTrue(DetectFastObjectBlobs(cfg, pskipIn, cpuWs, cpuOut));
			Assert::IsFalse(cpuOut.clutterOverflow);
			Assert::IsFalse(cpuOut.madFellBackToQuant);
			Assert::IsTrue(cpuOut.madNonZeroSamples >= 16u);
			const double cpuRelErr = std::fabs(static_cast<double>(cpuOut.noiseSigmaEst) - trueDiffSigma) / trueDiffSigma;
			Assert::IsTrue(cpuRelErr <= 0.02,
				L"CPU P_SKIP-immune MAD noiseSigmaEst must stay within <= 2% of true non-skip diff sigma");
			Assert::AreEqual(1u, cpuOut.blobCount, L"CPU P_SKIP-immune MAD must suppress 25% noisy CTUs and detect only the ball");
			Assert::IsTrue(std::hypot(cpuOut.blobs[0].cx - 920.0, cpuOut.blobs[0].cy - 508.0) < 1.2);

			// 4. Truly Flat Zero-Noise Synthetic Frame on CPU: < 16 non-zero samples -> madFellBackToQuant == true!
			ResidualInput flatIn = pskipIn;
			flatIn.lumaPrev = flatPrev.data();
			flatIn.lumaCur = flatCur.data();
			flatIn.lumaNext = flatNext.data();
			ResidualOutput flatCpuOut;
			Assert::IsTrue(DetectFastObjectBlobs(cfg, flatIn, cpuWs, flatCpuOut));
			Assert::IsTrue(flatCpuOut.madNonZeroSamples < kMinMadNonZeroSamples);
			Assert::IsTrue(flatCpuOut.madFellBackToQuant,
				L"CPU truly flat noise-free frame (< 16 non-zero MAD samples) must set madFellBackToQuant == true (Rule 4)");
			Assert::AreEqual(static_cast<float>(quantDiffFloor), flatCpuOut.noiseSigmaEst, 1e-6f);
			Assert::AreEqual(1u, flatCpuOut.blobCount);

			// 5. GPU CSComputeMadAndClear Parity across WARP + Hardware GPU:
			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				FastObjectGpuUploader uploader;
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));

				GpuResidualInput gpuPskipIn;
				Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, pskipIn, gpuPskipIn, &why));

				// GPU Negative Control: collapsed diff sigma = 0.0016 explodes into ClutterOverflow!
				GpuResidualInput gpuCollapsedIn = gpuPskipIn;
				gpuCollapsedIn.uniformGrainSigma = 0.0016 / kSqrt2;
				GpuReadbackResult collapsedRb;
				Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuCollapsedIn, collapsedRb, 1));
				Assert::IsTrue(collapsedRb.clutterOverflow,
					L"GPU collapsed sigma = 0.0016 negative control must explode into ClutterOverflow");
				Assert::AreEqual(0u, collapsedRb.cellCount);

				// GPU Protected P_SKIP-Immune MAD: <= 2% of trueDiffSigma + clean ball detection!
				GpuReadbackResult gpuRb;
				Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuPskipIn, gpuRb, 2));
				Assert::IsFalse(gpuRb.clutterOverflow);
				Assert::IsFalse(gpuRb.madFellBackToQuant);
				Assert::IsTrue(gpuRb.madNonZeroSamples >= 200u && gpuRb.madNonZeroSamples <= 320u,
					L"GPU 64x16 stratified probes must retain ~256 non-P_SKIP samples on 75%-skip stream");
				const double gpuRelErr = std::fabs(static_cast<double>(gpuRb.noiseSigmaEst) - trueDiffSigma) / trueDiffSigma;
				Assert::IsTrue(gpuRelErr <= 0.02,
					L"GPU CSComputeMadAndClear P_SKIP-immune MAD must stay within <= 2% of true non-skip diff sigma");

				ResidualWorkspace gpuWs;
				ResidualOutput gpuOut;
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, pskipIn, gpuRb, gpuWs, gpuOut));
				Assert::IsFalse(gpuOut.madFellBackToQuant);
				Assert::AreEqual(gpuRb.madNonZeroSamples, gpuOut.madNonZeroSamples);
				Assert::AreEqual(1u, gpuOut.blobCount, L"GPU P_SKIP-immune MAD must detect the single flying ball cleanly");
				Assert::IsTrue(std::hypot(gpuOut.blobs[0].cx - 920.0, gpuOut.blobs[0].cy - 508.0) < 1.2);

				// GPU Truly Flat Zero-Noise Frame: madFellBackToQuant == true & quantDiffFloor!
				GpuResidualInput gpuFlatIn;
				Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, flatIn, gpuFlatIn, &why));
				GpuReadbackResult flatRb;
				Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuFlatIn, flatRb, 3));
				Assert::IsTrue(flatRb.madNonZeroSamples < kMinMadNonZeroSamples);
				Assert::IsTrue(flatRb.madFellBackToQuant,
					L"GPU truly flat noise-free frame (< 16 non-zero probes) must set madFellBackToQuant == true (Rule 4)");
				Assert::AreEqual(static_cast<float>(quantDiffFloor), flatRb.noiseSigmaEst, 1e-6f);

				ResidualOutput flatGpuOut;
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, flatIn, flatRb, gpuWs, flatGpuOut));
				Assert::IsTrue(flatGpuOut.madFellBackToQuant);
				Assert::AreEqual(1u, flatGpuOut.blobCount);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M4RedTeam4K15MovingPlayersLazyUpgradeTo2048AndOverflowCapControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M4RedTeam4K15MovingPlayersLazyUpgradeTo2048AndOverflowCapControl)
		{
			using namespace FastObjects;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available);
			const auto backends = ActiveBackends(rig);

			// 4K UHD stream: 3840x2160 source -> 1920x1080 half-res -> 480x270 = 129,600 cells.
			// Area-scaled cap: clamp(ceil(129600 * 0.02), 256, 2048) = 2048!
			// Expanded VRAM: (2048 + 2) * 16 B * (1 + 3) + 16 B + 304 B = 131,520 B (128.44 KiB <= 140 KiB)!
			const int hw = 1920;
			const int hh = 1080;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			constexpr size_t kBaseVramBytes = 16832u;
			constexpr size_t kExpandedVramBytes = 131520u;
			constexpr size_t kMaxExpandedBudgetBytes = 140u * 1024u; // 140 KiB ceiling

			Assert::AreEqual(kExpandedVramBytes, FastObjectGpu::EstimatedVramBytes(hw, hh, false, true, false, kMaxActiveCellsCeiling));
			Assert::IsTrue(kExpandedVramBytes <= kMaxExpandedBudgetBytes);

			std::vector<float> bg(n, 0.25f);
			std::vector<float> cur400 = bg;

			// Stamp 15 moving players + 1 compact flying soccer ball = EXACTLY 400 active 4x4 cells:
			//  * 14 outfield players: 8x7-cell outer (64x56 src px) minus 6x5-cell inner jersey core = 26 active cells each (14 * 26 = 364 cells).
			//  * 1 goalkeeper:        9x9-cell outer (72x72 src px) minus 7x7-cell inner jersey core = 32 active cells (1 * 32 = 32 cells).
			//    Every player silhouette is 8-connected with deconvolved minor axis 2*r_est >= 80.9 src px > d_max (0.03 * 2160 = 64.8 src px),
			//    so Stage A cleanly rejects all 15 large players at the minor-axis gate without wasting blob slots!
			//  * 1 flying soccer ball: 2x2 active cells = 4 cells (r_est ~ 8 src px <= 64.8 src px) -> detected cleanly!
			//  Total active cells = 364 + 32 + 4 = 400!
			auto stampHollowPlayerCells = [&](int cellX0, int cellY0, int cellsW, int cellsH)
			{
				for (int dy = 0; dy < cellsH; ++dy)
				{
					for (int dx = 0; dx < cellsW; ++dx)
					{
						const bool isPerimeter = (dx == 0 || dx == cellsW - 1 || dy == 0 || dy == cellsH - 1);
						if (!isPerimeter)
							continue;
						const int px0 = (cellX0 + dx) * kCellSizeHalfPx;
						const int py0 = (cellY0 + dy) * kCellSizeHalfPx;
						for (int py = py0; py < py0 + kCellSizeHalfPx; ++py)
							for (int px = px0; px < px0 + kCellSizeHalfPx; ++px)
								cur400[static_cast<size_t>(py) * static_cast<size_t>(hw) + static_cast<size_t>(px)] = 0.85f;
					}
				}
			};

			// Place 14 outfield players (5 columns x 3 rows minus 1 slot) well separated by >= 6 cells:
			int placedOutfield = 0;
			for (int ry = 0; ry < 3 && placedOutfield < 14; ++ry)
			{
				for (int rx = 0; rx < 5 && placedOutfield < 14; ++rx)
				{
					stampHollowPlayerCells(20 + rx * 70, 20 + ry * 70, 8, 7);
					++placedOutfield;
				}
			}
			Assert::AreEqual(14, placedOutfield);
			// Place 15th player (goalkeeper, 9x9 hollow = 32 cells):
			stampHollowPlayerCells(380, 160, 9, 9);

			// Place 1 compact flying soccer ball across 2x2 cells at cell (430, 60) -> center (3448.0, 488.0) src px (4 cells):
			for (int py = 60 * kCellSizeHalfPx + 1; py <= 61 * kCellSizeHalfPx + 2; ++py)
				for (int px = 430 * kCellSizeHalfPx + 1; px <= 431 * kCellSizeHalfPx + 2; ++px)
					cur400[static_cast<size_t>(py) * static_cast<size_t>(hw) + static_cast<size_t>(px)] = 0.95f;

			// Also build > 2% (> 2048 cells -> 2,200 active cells) unflagged stadium flash negative-control frame:
			std::vector<float> cur2200 = bg;
			int flashCells = 0;
			for (int cy = 2; cy < 260 && flashCells < 2200; cy += 2)
			{
				for (int cx = 2; cx < 476 && flashCells < 2200; cx += 2)
				{
					cur2200[static_cast<size_t>(cy * kCellSizeHalfPx + 1) * static_cast<size_t>(hw) +
						static_cast<size_t>(cx * kCellSizeHalfPx + 1)] = 0.94f;
					++flashCells;
				}
			}
			Assert::AreEqual(2200, flashCells);

			// Also build a 1-ball quiet frame (4 active cells <= 256) to verify base 16,784 B VRAM before lazy upgrade:
			std::vector<float> curBallOnly = bg;
			for (int py = 60 * kCellSizeHalfPx + 1; py <= 61 * kCellSizeHalfPx + 2; ++py)
				for (int px = 430 * kCellSizeHalfPx + 1; px <= 431 * kCellSizeHalfPx + 2; ++px)
					curBallOnly[static_cast<size_t>(py) * static_cast<size_t>(hw) + static_cast<size_t>(px)] = 0.95f;

			Config cfg;
			cfg.enabled = true;
			cfg.enableChromaResidual = false;

			ResidualInput in400;
			in400.lumaPrev = bg.data();
			in400.lumaCur = cur400.data();
			in400.lumaNext = bg.data();
			in400.width = hw;
			in400.height = hh;
			in400.sourceScale = 2.0f;
			in400.camPrevToCur = IdentityHomography();
			in400.camCurToNext = IdentityHomography();
			in400.camPrevUsable = true;
			in400.camNextUsable = true;
			in400.camSigmaPx = 0.0;
			in400.uniformGrainSigma = 0.005;

			// 1. Mandatory In-Test Negative Control A: Fixed 256 cap (enableAreaScaledClutterCap = false) overflows on 400 cells!
			ResidualWorkspace cpuWs;
			{
				Config legacyCapCfg = cfg;
				legacyCapCfg.enableAreaScaledClutterCap = false;
				ResidualOutput legacyCpuOut;
				Assert::IsFalse(DetectFastObjectBlobs(legacyCapCfg, in400, cpuWs, legacyCpuOut),
					L"Fixed 256-cap negative control must fail with ClutterOverflow on 400-cell 15-player 4K frame");
				Assert::AreEqual(256u, legacyCpuOut.effectiveMaxActiveCells);
				Assert::AreEqual(400u, legacyCpuOut.activeCells);
				Assert::IsTrue(legacyCpuOut.clutterOverflow);
				Assert::AreEqual(0u, legacyCpuOut.blobCount);
			}

			// 2. CPU Area-Scaled Cap Verification: 400 active cells <= 2048 -> 15 players rejected by minor axis, ball detected!
			ResidualOutput cpuOut400;
			Assert::IsTrue(DetectFastObjectBlobs(cfg, in400, cpuWs, cpuOut400));
			Assert::AreEqual(2048u, cpuOut400.effectiveMaxActiveCells);
			Assert::AreEqual(400u, cpuOut400.activeCells);
			Assert::IsFalse(cpuOut400.clutterOverflow);
			Assert::AreEqual(1u, cpuOut400.blobCount, L"All 15 moving players must be rejected by minor-axis gate while flying ball survives");
			Assert::AreEqual(3448.0f, cpuOut400.blobs[0].cx, 0.2f);
			Assert::AreEqual(488.0f, cpuOut400.blobs[0].cy, 0.2f);

			// 3. CPU > 2% (2,200 > 2,048 cells) Clutter-Overflow Negative Control:
			ResidualInput in2200 = in400;
			in2200.lumaCur = cur2200.data();
			ResidualOutput cpuOut2200;
			Assert::IsFalse(DetectFastObjectBlobs(cfg, in2200, cpuWs, cpuOut2200),
				L"> 2% active picture clutter (2,200 > 2,048 cells) must still cleanly trigger ClutterOverflow");
			Assert::AreEqual(2200u, cpuOut2200.activeCells);
			Assert::IsTrue(cpuOut2200.clutterOverflow);
			Assert::AreEqual(0u, cpuOut2200.blobCount);

			ResidualInput inBallOnly = in400;
			inBallOnly.lumaCur = curBallOnly.data();

			// 4. GPU Lazy 256 -> 2048 Tier Upgrade, VRAM Accounting, > 2% Overflow Control, RunSync & Async Ring Checks:
			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				FastObjectGpuUploader uploader;
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));

				// Step A: Quiet/1-ball 4K frame stays on base 256-cell tier (16,784 B VRAM).
				GpuResidualInput gpuBallOnly;
				Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, inBallOnly, gpuBallOnly, &why));
				GpuReadbackResult rbBase;
				Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuBallOnly, rbBase, 10));
				Assert::AreEqual(256u, gpu.CompactCapacity());
				Assert::AreEqual(0u, gpu.CapacityUpgradeCount());
				Assert::AreEqual(kBaseVramBytes, gpu.AllocatedVramBytes());
				Assert::AreEqual(4u, rbBase.totalActiveCells);
				Assert::IsFalse(rbBase.capacityUpgraded);

				// Step B: 15-player + ball 400-cell 4K frame lazily upgrades 256 -> 2048 (131,472 B <= 140 KiB)!
				GpuResidualInput gpuIn400;
				Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, in400, gpuIn400, &why));
				GpuReadbackResult rb400;
				Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuIn400, rb400, 11));
				Assert::AreEqual(2048u, rb400.effectiveMaxActiveCells);
				Assert::AreEqual(400u, rb400.totalActiveCells);
				Assert::AreEqual(400u, rb400.cellCount, L"RunSync zero-loss retry must return all 400 compacted cells");
				Assert::IsFalse(rb400.clutterOverflow);
				Assert::AreEqual(2048u, gpu.CompactCapacity());
				Assert::AreEqual(1u, gpu.CapacityUpgradeCount());
				Assert::AreEqual(kExpandedVramBytes, gpu.AllocatedVramBytes());
				Assert::IsTrue(gpu.AllocatedVramBytes() <= kMaxExpandedBudgetBytes);

				ResidualWorkspace gpuWs;
				ResidualOutput gpuOut400;
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, in400, rb400, gpuWs, gpuOut400));
				Assert::AreEqual(1u, gpuOut400.blobCount, L"GPU 400-cell 4K frame must detect the flying ball alongside 15 moving players");
				Assert::AreEqual(cpuOut400.blobs[0].cx, gpuOut400.blobs[0].cx, 0.05f);
				Assert::AreEqual(cpuOut400.blobs[0].cy, gpuOut400.blobs[0].cy, 0.05f);

				// Step C: > 2% (2,200 > 2,048 cells) Clutter-Overflow Negative Control on expanded 2048-tier GPU!
				GpuResidualInput gpuIn2200;
				Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, in2200, gpuIn2200, &why));
				GpuReadbackResult rb2200;
				Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuIn2200, rb2200, 12));
				Assert::AreEqual(2200u, rb2200.totalActiveCells);
				Assert::IsTrue(rb2200.clutterOverflow, L"GPU > 2% clutter (2,200 > 2,048 cells) must cleanly flag clutterOverflow");
				Assert::AreEqual(0u, rb2200.cellCount, L"GPU Collect must zero cellCount on > 2048 clutter overflow");
				Assert::IsTrue((rb2200.abstainReason & AbstainReason::ClutterOverflow) != 0u);
				ResidualOutput gpuOut2200;
				Assert::IsFalse(ExtractBlobsFromGpuCells(cfg, in2200, rb2200, gpuWs, gpuOut2200));
				Assert::AreEqual(0u, gpuOut2200.blobCount);

				// Step D (Rule 4 Contract Check -- exposes PROD-H2 if retry Collect wipes capacityUpgraded):
				// FastObjectGpu.h:160 requires capacityUpgraded == true on the transition frame that triggered 256 -> 2048!
				Assert::IsTrue(rb400.capacityUpgraded,
					L"Rule 4 (PROD-H2): RunSync transition frame triggering 256 -> 2048 upgrade MUST preserve rb400.capacityUpgraded == true");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M4RedTeam4KAsyncSubmitCollectPipelinedLazyUpgradeTo2048)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M4RedTeam4KAsyncSubmitCollectPipelinedLazyUpgradeTo2048)
		{
			using namespace FastObjects;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available);
			const auto backends = ActiveBackends(rig);

			const int hw = 1920;
			const int hh = 1080;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			std::vector<float> bg(n, 0.25f);
			std::vector<float> cur400 = bg;

			// Stamp exactly 400 active 4x4 cells across the 4K frame (within effectiveMaxActiveCells = 2048, > base 256):
			int stamped = 0;
			for (int cy = 4; cy < 260 && stamped < 400; cy += 4)
			{
				for (int cx = 4; cx < 470 && stamped < 400; cx += 4)
				{
					cur400[static_cast<size_t>(cy * kCellSizeHalfPx + 1) * static_cast<size_t>(hw) +
						static_cast<size_t>(cx * kCellSizeHalfPx + 1)] = 0.92f;
					++stamped;
				}
			}
			Assert::AreEqual(400, stamped);

			Config cfg;
			cfg.enabled = true;
			cfg.enableChromaResidual = false;

			ResidualInput in400;
			in400.lumaPrev = bg.data();
			in400.lumaCur = cur400.data();
			in400.lumaNext = bg.data();
			in400.width = hw;
			in400.height = hh;
			in400.sourceScale = 2.0f;
			in400.camPrevToCur = IdentityHomography();
			in400.camCurToNext = IdentityHomography();
			in400.camPrevUsable = true;
			in400.camNextUsable = true;
			in400.uniformGrainSigma = 0.005;

			for (const D3D11Backend* be : backends)
			{
				// Rule 2 & Rule 4 Async Ring Check (exposes PROD-H1 if pending == 0 gate deadlocks pipelined Submit/Collect):
				// In steady-state 2-in-flight async Submit/Collect pipelining on the 3-slot staging ring (Spec sA.4 FieldReadbackRing pattern),
				// pending stays >= 1 every tick; lazy 256 -> 2048 upgrade MUST still complete so subsequent frames deliver all 400 cells!
				FastObjectGpu asyncGpu;
				std::string why;
				Assert::IsTrue(asyncGpu.Init(be->device.Get(), &why));
				FastObjectGpuUploader uploader;
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));
				GpuResidualInput gpuIn400;
				Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, in400, gpuIn400, &why));

				Assert::IsTrue(asyncGpu.Submit(be->context.Get(), cfg, gpuIn400, 100));
				Assert::IsTrue(asyncGpu.Submit(be->context.Get(), cfg, gpuIn400, 101));
				Assert::AreEqual(2, asyncGpu.PendingCount());

				GpuReadbackResult asyncRb;
				bool sawAsyncUpgraded400 = false;
				for (uint64_t f = 102; f <= 106; ++f)
				{
					Assert::IsTrue(asyncGpu.Collect(be->context.Get(), true, asyncRb));
					if (!asyncRb.clutterOverflow && asyncRb.cellCount == 400u)
						sawAsyncUpgraded400 = true;
					Assert::IsTrue(asyncGpu.Submit(be->context.Get(), cfg, gpuIn400, f));
				}
				while (asyncGpu.PendingCount() > 0)
				{
					Assert::IsTrue(asyncGpu.Collect(be->context.Get(), true, asyncRb));
					if (!asyncRb.clutterOverflow && asyncRb.cellCount == 400u)
						sawAsyncUpgraded400 = true;
				}
				Assert::AreEqual(2048u, asyncGpu.CompactCapacity(),
					L"Rule 2 (PROD-H1): Steady-state pipelined async Submit/Collect ring must upgrade CompactCapacity 256 -> 2048 without stalling");
				Assert::AreEqual(1u, asyncGpu.CapacityUpgradeCount(),
					L"Rule 4 (PROD-H1): Single 256 -> 2048 upgrade must increment CapacityUpgradeCount exactly once (never per overflowing slot)");
				Assert::IsTrue(sawAsyncUpgraded400,
					L"Rule 2 (PROD-H1): Steady-state async Submit/Collect must deliver 400 active cells after lazy tier upgrade");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M4RedTeamCircularP8ObjectMaskStrikeClearanceFadeAndResTransition)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M4RedTeamCircularP8ObjectMaskStrikeClearanceFadeAndResTransition)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available);
			const auto backends = ActiveBackends(rig);

			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				FastObjectGpuUploader uploader;
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));

				// -----------------------------------------------------------------
				// 1. Circular P8 Label::Object Masking ((pi/4)*d_max^2) + 1-Block Strike Clearance
				// -----------------------------------------------------------------
				{
					// 1080p: picH = 1080 -> d_max = 32.4 src px.
					// Old square threshold d_max^2 = 1,049.76 px^2 missed a 4-block (2x2 * 256 = 1,024 px^2) player!
					// Circular threshold (pi/4)*d_max^2 = 824.48 px^2 masks >= 4 blocks (1,024 px^2) while keeping <= 3 blocks (768 px^2)
					// AND keeping a flying ball in the 1-block strike clearance ring (with nearLargeObject == true)!
					const int hw = 960, hh = 540;
					const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
					const int gw = 120, gh = 68;
					std::vector<float> bg(n, 0.28f);
					std::vector<float> cur = bg;
					std::vector<uint8_t> labels(static_cast<size_t>(gw) * static_cast<size_t>(gh),
						static_cast<uint8_t>(CameraModel::Label::Camera));

					// A) 4-block (2x2 = 1,024 src px^2 > 824.48) P8 Label::Object player at guard blocks [30..31] x [20..21]
					//    -> source [480..512) x [320..352) -> half-res [240..256) x [160..176):
					for (int by = 20; by <= 21; ++by)
						for (int bx = 30; bx <= 31; ++bx)
							labels[static_cast<size_t>(by) * gw + bx] = static_cast<uint8_t>(CameraModel::Label::Object);
					for (int hy = 162; hy < 174; ++hy)
						for (int hx = 242; hx < 254; ++hx)
							cur[static_cast<size_t>(hy) * hw + hx] = 0.88f;

					// B) Flying soccer ball right inside the 1-block strike clearance ring at guard block (32, 20)
					//    -> source center (520.0, 336.0) -> half-res [258..262) x [166..170):
					for (int hy = 166; hy < 170; ++hy)
						for (int hx = 258; hx < 262; ++hx)
							cur[static_cast<size_t>(hy) * hw + hx] = 0.94f;

					// C) Small 2-block (512 src px^2 < 824.48) mover tagged Label::Object at guard blocks [70..71] x [40]
					//    -> source center (1128.0, 648.0) -> half-res [562..566) x [322..326):
					labels[40u * gw + 70u] = static_cast<uint8_t>(CameraModel::Label::Object);
					labels[40u * gw + 71u] = static_cast<uint8_t>(CameraModel::Label::Object);
					for (int hy = 322; hy < 326; ++hy)
						for (int hx = 562; hx < 566; ++hx)
							cur[static_cast<size_t>(hy) * hw + hx] = 0.91f;

					Config cfg;
					cfg.enabled = true;
					cfg.enableChromaResidual = false;

					ResidualInput maskIn;
					maskIn.lumaPrev = bg.data();
					maskIn.lumaCur = cur.data();
					maskIn.lumaNext = bg.data();
					maskIn.width = hw;
					maskIn.height = hh;
					maskIn.sourceScale = 2.0f;
					maskIn.camPrevToCur = IdentityHomography();
					maskIn.camCurToNext = IdentityHomography();
					maskIn.camPrevUsable = true;
					maskIn.camNextUsable = true;
					maskIn.uniformGrainSigma = 0.005;
					maskIn.blockLabels = labels.data();
					maskIn.guardGridW = gw;
					maskIn.guardGridH = gh;
					maskIn.guardBlockSrcPx = 16.0;

					// Mandatory Unmasked Negative Control (blockLabels = nullptr): 4-block player leaks as a 3rd false blob!
					ResidualWorkspace cpuWs;
					ResidualInput unmaskedIn = maskIn;
					unmaskedIn.blockLabels = nullptr;
					ResidualOutput unmaskedOut;
					Assert::IsTrue(DetectFastObjectBlobs(cfg, unmaskedIn, cpuWs, unmaskedOut));
					Assert::AreEqual(3u, unmaskedOut.blobCount,
						L"Unmasked negative control must leak the 4-block player (24 px minor axis < 32.4 px) as a false blob");

					// Protected Circular P8 Masking on CPU & GPU: 4-block player masked, adjacent strike ball + 2-block small mover preserved!
					ResidualOutput cpuOut;
					Assert::IsTrue(DetectFastObjectBlobs(cfg, maskIn, cpuWs, cpuOut));
					Assert::AreEqual(2u, cpuOut.blobCount,
						L"Circular P8 Label::Object mask ((pi/4)*d_max^2 = 824.5 px^2) must exclude 1,024 px^2 player while keeping adjacent ball & 512 px^2 mover");

					GpuResidualInput gpuIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, maskIn, gpuIn, &why));
					GpuReadbackResult rb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuIn, rb, 200));
					Assert::AreEqual(cpuOut.activeCells, rb.totalActiveCells);

					ResidualWorkspace gpuWs;
					ResidualOutput gpuOut;
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, maskIn, rb, gpuWs, gpuOut));
					Assert::AreEqual(2u, gpuOut.blobCount);

					bool foundAdjacentStrikeBall = false;
					bool foundSmallTaggedMover = false;
					for (uint32_t i = 0; i < gpuOut.blobCount; ++i)
					{
						Assert::AreEqual(cpuOut.blobs[i].cx, gpuOut.blobs[i].cx, 0.02f);
						Assert::AreEqual(cpuOut.blobs[i].cy, gpuOut.blobs[i].cy, 0.02f);
						Assert::AreEqual(cpuOut.blobs[i].nearLargeObject, gpuOut.blobs[i].nearLargeObject);
						if (std::hypot(gpuOut.blobs[i].cx - 520.0f, gpuOut.blobs[i].cy - 336.0f) < 1.0f)
						{
							Assert::IsTrue(gpuOut.blobs[i].nearLargeObject,
								L"Ball in 1-block clearance ring next to masked player must survive AND set nearLargeObject == true");
							foundAdjacentStrikeBall = true;
						}
						if (std::hypot(gpuOut.blobs[i].cx - 1128.0f, gpuOut.blobs[i].cy - 648.0f) < 1.0f)
						{
							Assert::IsFalse(gpuOut.blobs[i].nearLargeObject);
							foundSmallTaggedMover = true;
						}
					}
					Assert::IsTrue(foundAdjacentStrikeBall && foundSmallTaggedMover);
				}

				// -----------------------------------------------------------------
				// 2. M2 Seal L1: P4 fadePrev / fadeNext Normalization CPU vs GPU Parity (ChromaTile + MAD)
				// -----------------------------------------------------------------
				{
					DirectHalfResBenchmarkTriplet baseScene;
					baseScene.Build(960, 540, 1);
					const size_t n = static_cast<size_t>(baseScene.hw) * static_cast<size_t>(baseScene.hh);

					// Add deterministic camera sensor noise (sigma = 0.005) before applying P4 fade gain/offset
					// so CSComputeMadAndClear and CPU EstimateDiffSigmaFromMad measure real faded background noise!
					DetRng fadeRng(2026112799ull);
					for (size_t i = 0; i < n; ++i)
					{
						baseScene.yPrev[i] += static_cast<float>(fadeRng.Normal01() * 0.005);
						baseScene.yCur[i] += static_cast<float>(fadeRng.Normal01() * 0.005);
						baseScene.yNext[i] += static_cast<float>(fadeRng.Normal01() * 0.005);
						baseScene.cbPrev[i] += static_cast<float>(fadeRng.Normal01() * 0.003);
						baseScene.cbCur[i] += static_cast<float>(fadeRng.Normal01() * 0.003);
						baseScene.cbNext[i] += static_cast<float>(fadeRng.Normal01() * 0.003);
						baseScene.crPrev[i] += static_cast<float>(fadeRng.Normal01() * 0.003);
						baseScene.crCur[i] += static_cast<float>(fadeRng.Normal01() * 0.003);
						baseScene.crNext[i] += static_cast<float>(fadeRng.Normal01() * 0.003);
					}

					const double gPrev = 0.78, oPrev = -0.02;
					const double gNext = 0.80, oNext = -0.02;
					// D3 (P-MOTION 2026-12-05; re-expected): a fade moves luma by g * Y + o but neutral-centred chroma by g * C only (a fade
					// to black / grey scales colour difference toward neutral, it never adds the luma offset to it). The planar chroma here is
					// zero-centred, so the faded chroma is g * C (was g * C + o: the luma offset applied to chroma, the defect D3 removes).
					std::vector<float> fYPrev(n), fYNext(n), fCbPrev(n), fCbNext(n), fCrPrev(n), fCrNext(n);
					for (size_t i = 0; i < n; ++i)
					{
						fYPrev[i] = static_cast<float>(gPrev * baseScene.yPrev[i] + oPrev);
						fYNext[i] = static_cast<float>(gNext * baseScene.yNext[i] + oNext);
						fCbPrev[i] = static_cast<float>(gPrev * baseScene.cbPrev[i]);
						fCbNext[i] = static_cast<float>(gNext * baseScene.cbNext[i]);
						fCrPrev[i] = static_cast<float>(gPrev * baseScene.crPrev[i]);
						fCrNext[i] = static_cast<float>(gNext * baseScene.crNext[i]);
					}

					ResidualInput fadeIn = baseScene.ToResidualInput();
					fadeIn.lumaPrev = fYPrev.data();
					fadeIn.lumaNext = fYNext.data();
					fadeIn.cbPrev = fCbPrev.data();
					fadeIn.cbNext = fCbNext.data();
					fadeIn.crPrev = fCrPrev.data();
					fadeIn.crNext = fCrNext.data();
					fadeIn.grainVarMap = nullptr;
					fadeIn.uniformGrainSigma = -1.0; // Exercise CSComputeMadAndClear with fadePrev!
					fadeIn.uniformChromaGrainSigma = -1.0;

					Config chromaCfg;
					chromaCfg.enabled = true;
					chromaCfg.enableChromaResidual = true;

					// Mandatory Un-Normalized Fade Negative Control (fadePrev=false, fadeNext=false): global fade step overflows!
					GpuResidualInput unnormGpuIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), chromaCfg, fadeIn, unnormGpuIn, &why));
					GpuReadbackResult unnormRb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), chromaCfg, unnormGpuIn, unnormRb, 210));

					// Enabled P4 Fade Normalization on CPU & GPU (csResidualChromaTile + CSComputeMadAndClear):
					fadeIn.fadePrev = true;
					fadeIn.fadeGainPrev = gPrev;
					fadeIn.fadeOffsetPrev = oPrev;
					fadeIn.fadeNext = true;
					fadeIn.fadeGainNext = gNext;
					fadeIn.fadeOffsetNext = oNext;

					ResidualWorkspace cpuWs, gpuWs;
					ResidualOutput fadeCpuOut, fadeGpuOut;
					Assert::IsTrue(DetectFastObjectBlobs(chromaCfg, fadeIn, cpuWs, fadeCpuOut));
					Assert::AreEqual(1u, fadeCpuOut.blobCount);

					GpuResidualInput fadeGpuIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), chromaCfg, fadeIn, fadeGpuIn, &why));
					GpuReadbackResult fadeRb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), chromaCfg, fadeGpuIn, fadeRb, 211));
					Assert::IsFalse(fadeRb.clutterOverflow);
					// The un-normalized negative control, judged after the normalized run (D3 re-expectation: with physically faded,
					// neutral-centred chroma the global step no longer floods the chroma cells). The hazard is still real: the fade step
					// either floods the residual or, absorbed by the MAD noise estimate, inflates it more than 3-fold over the normalized
					// estimate of the same frames (a detector 3x less sensitive).
					Assert::IsTrue(unnormRb.clutterOverflow || unnormRb.totalActiveCells > 200u
						|| unnormRb.noiseSigmaEst > 3.0f * fadeRb.noiseSigmaEst,
						L"L1 negative control: an un-normalized fade floods the residual or blows up the noise estimate");
					Assert::AreEqual(fadeCpuOut.activeCells, fadeRb.totalActiveCells,
						L"L1: P4 fadePrev/fadeNext GPU activeCells must match CPU exactly");
					Assert::IsTrue(ExtractBlobsFromGpuCells(chromaCfg, fadeIn, fadeRb, gpuWs, fadeGpuOut));
					Assert::AreEqual(1u, fadeGpuOut.blobCount);
					Assert::IsTrue(std::hypot(fadeCpuOut.blobs[0].cx - fadeGpuOut.blobs[0].cx,
						fadeCpuOut.blobs[0].cy - fadeGpuOut.blobs[0].cy) <= 0.05,
						L"L1: P4 fade + MAD GPU-extracted centroid must match CPU within <= 0.05 px");

					// Also verify bit-tight <= 0.005 px centroid parity with matched fixed uniformGrainSigma!
					ResidualInput fadeFixedIn = fadeIn;
					fadeFixedIn.uniformGrainSigma = 0.004;
					fadeFixedIn.uniformChromaGrainSigma = 0.004;
					ResidualOutput fadeFixedCpu, fadeFixedGpu;
					Assert::IsTrue(DetectFastObjectBlobs(chromaCfg, fadeFixedIn, cpuWs, fadeFixedCpu));
					GpuResidualInput fadeFixedGpuIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), chromaCfg, fadeFixedIn, fadeFixedGpuIn, &why));
					GpuReadbackResult fadeFixedRb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), chromaCfg, fadeFixedGpuIn, fadeFixedRb, 212));
					Assert::AreEqual(fadeFixedCpu.activeCells, fadeFixedRb.totalActiveCells);
					Assert::IsTrue(ExtractBlobsFromGpuCells(chromaCfg, fadeFixedIn, fadeFixedRb, gpuWs, fadeFixedGpu));
					Assert::AreEqual(fadeFixedCpu.blobs[0].cx, fadeFixedGpu.blobs[0].cx, 0.005f);
					Assert::AreEqual(fadeFixedCpu.blobs[0].cy, fadeFixedGpu.blobs[0].cy, 0.005f);
				}

				// -----------------------------------------------------------------
				// 3. M2 Seal L2: LARGE -> SMALL -> LARGE ExtractBlobsFromGpuCells Stress on Shared Workspace
				// -----------------------------------------------------------------
				{
					Config lumaCfg;
					lumaCfg.enabled = true;
					lumaCfg.enableChromaResidual = false;

					auto runStep = [&](int hw, int hh, int ballHx, int ballHy, bool interleaveCpu,
						ResidualWorkspace& sharedWs, uint64_t fidx)
					{
						const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
						std::vector<float> bg(n, 0.22f);
						std::vector<float> cur = bg;
						// Stamp seed + 2-cell grow tail to stress sparse halo population & cleanup across res changes!
						for (int dy = 0; dy < 3; ++dy)
							for (int dx = 0; dx < 3; ++dx)
								cur[static_cast<size_t>(ballHy + dy) * hw + (ballHx + dx)] = 0.92f;
						for (int dx = 3; dx < 9 && (ballHx + dx) < hw; ++dx)
							cur[static_cast<size_t>(ballHy + 1) * hw + (ballHx + dx)] = 0.22f + 0.048f;

						ResidualInput in;
						in.lumaPrev = bg.data();
						in.lumaCur = cur.data();
						in.lumaNext = bg.data();
						in.width = hw;
						in.height = hh;
						in.sourceScale = 2.0f;
						in.camPrevToCur = IdentityHomography();
						in.camCurToNext = IdentityHomography();
						in.camPrevUsable = true;
						in.camNextUsable = true;
						in.camSigmaPx = 0.0;
						in.uniformGrainSigma = 0.01;

						ResidualWorkspace cleanCpuWs;
						ResidualOutput refOut;
						Assert::IsTrue(DetectFastObjectBlobs(lumaCfg, in, cleanCpuWs, refOut));
						Assert::AreEqual(1u, refOut.blobCount);

						if (interleaveCpu)
						{
							ResidualOutput tmpCpu;
							Assert::IsTrue(DetectFastObjectBlobs(lumaCfg, in, sharedWs, tmpCpu));
						}

						GpuResidualInput gpuIn;
						Assert::IsTrue(uploader.Upload(be->context.Get(), lumaCfg, in, gpuIn, &why));
						GpuReadbackResult rb;
						Assert::IsTrue(gpu.RunSync(be->context.Get(), lumaCfg, gpuIn, rb, fidx));
						Assert::AreEqual(refOut.activeCells, rb.totalActiveCells);

						ResidualOutput sparseOut;
						Assert::IsTrue(ExtractBlobsFromGpuCells(lumaCfg, in, rb, sharedWs, sparseOut));
						Assert::AreEqual(1u, sparseOut.blobCount,
							L"L2: LARGE -> SMALL -> LARGE shared workspace must emit 0 stale ghost blobs");
						Assert::AreEqual(refOut.blobs[0].areaHalfPx, sparseOut.blobs[0].areaHalfPx, 0.01f);
						Assert::AreEqual(refOut.blobs[0].cx, sparseOut.blobs[0].cx, 1e-4f);
						Assert::AreEqual(refOut.blobs[0].cy, sparseOut.blobs[0].cy, 1e-4f);
					};

					ResidualWorkspace sharedWs;
					// LARGE (960x540) -> SMALL (240x136) -> SMALL w/ CPU interleave -> LARGE (960x540) -> SMALL (320x180) -> LARGE (960x540)
					runStep(960, 540, 880, 500, false, sharedWs, 300);
					runStep(240, 136, 180, 100, false, sharedWs, 301);
					runStep(240, 136, 60,  40,  true,  sharedWs, 302);
					runStep(960, 540, 210, 130, false, sharedWs, 303);
					runStep(320, 180, 110, 50,  false, sharedWs, 304);
					runStep(960, 540, 740, 420, false, sharedWs, 305);
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M4RedTeamChromaTileParityDirectPackedR8R16UnormAndMultiBall8Dof)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M4RedTeamChromaTileParityDirectPackedR8R16UnormAndMultiBall8Dof)
		{
			using namespace FastObjects;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available);
			const auto backends = ActiveBackends(rig);

			const int hw = 640;
			const int hh = 360; // 1280x720 source (scale = 2.0)
			const double scale = 2.0;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);

			CameraModel::Rect pic;
			pic.left = 0;
			pic.top = 0;
			pic.right = hw * 2;
			pic.bottom = hh * 2;
			const double picCx = pic.CentreX();
			const double picCy = pic.CentreY();

			// True 8-DOF perspective broadcast homography (fitsSharedTile == true -> exercises csResidualChromaTile!):
			CameraModel::Params hTile8Dof;
			hTile8Dof.type = CameraModel::ModelType::Homography;
			hTile8Dof.h[0] = 1.003;  hTile8Dof.h[1] = -0.0025; hTile8Dof.h[2] = -5.25;
			hTile8Dof.h[3] = 0.0018; hTile8Dof.h[4] = 0.9985;  hTile8Dof.h[5] = 1.65;
			hTile8Dof.h[6] = 1.4e-5; hTile8Dof.h[7] = -1.0e-5; hTile8Dof.h[8] = 1.0;

			// Large 8% zoom-in 8-DOF homography (16 * 0.08 = 1.28 > 0.95 -> fitsSharedTile == false -> exercises non-tile csResidualChroma!):
			CameraModel::Params hNonTile8Dof = hTile8Dof;
			hNonTile8Dof.h[0] = 1.085;
			hNonTile8Dof.h[4] = 1.085;

			auto buildThreeBall8DofTriplet = [&](
				const CameraModel::Params& hStep,
				std::vector<float>& yP, std::vector<float>& yC, std::vector<float>& yN,
				std::vector<float>& cbP, std::vector<float>& cbC, std::vector<float>& cbN,
				std::vector<float>& crP, std::vector<float>& crC, std::vector<float>& crN)
			{
				yP.resize(n); yC.resize(n); yN.resize(n);
				cbP.resize(n); cbC.resize(n); cbN.resize(n);
				crP.resize(n); crC.resize(n); crN.resize(n);

				const CameraModel::Params mapToPrev = InvertHomography(hStep);
				const CameraModel::Params invNext = InvertHomography(hStep);

				auto evalWorld = [&](double wx, double wy, float& oy, float& ocb, float& ocr)
				{
					// Smooth continuous iso-luma (Y == 0.50) + textured chroma court (zero artificial luma step edges)
					// so Ball 2 at (1040, 360) has exact |Delta Y| == 0.0 while Balls 1 & 3 contrast strongly in luma!
					oy = 0.50f;
					ocb = static_cast<float>(0.06 + 0.02 * std::sin(wx * 0.08) * std::cos(wy * 0.07));
					ocr = static_cast<float>(-0.05 + 0.02 * std::cos(wy * 0.08) * std::sin(wx * 0.06));
				};

				for (int y = 0; y < hh; ++y)
				{
					const double sy = (static_cast<double>(y) + 0.5) * scale;
					for (int x = 0; x < hw; ++x)
					{
						const double sx = (static_cast<double>(x) + 0.5) * scale;
						const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x);
						evalWorld(sx, sy, yP[idx], cbP[idx], crP[idx]);

						double pxC = 0.0, pyC = 0.0;
						CameraModel::Apply(mapToPrev, sx - picCx, sy - picCy, &pxC, &pyC);
						evalWorld(pxC + picCx, pyC + picCy, yC[idx], cbC[idx], crC[idx]);

						double cxC = 0.0, cyC = 0.0, p2x = 0.0, p2y = 0.0;
						CameraModel::Apply(invNext, sx - picCx, sy - picCy, &cxC, &cyC);
						CameraModel::Apply(mapToPrev, cxC, cyC, &p2x, &p2y);
						evalWorld(p2x + picCx, p2y + picCy, yN[idx], cbN[idx], crN[idx]);
					}
				}

				auto stampColorBall = [&](
					std::vector<float>& py, std::vector<float>& pcb, std::vector<float>& pcr,
					double bxSrc, double bySrc, double radSrc, float by, float bcb, float bcr)
				{
					for (int y = 0; y < hh; ++y)
					{
						const double sy = (static_cast<double>(y) + 0.5) * scale;
						if (std::fabs(sy - bySrc) > radSrc + 3.0) continue;
						for (int x = 0; x < hw; ++x)
						{
							const double sx = (static_cast<double>(x) + 0.5) * scale;
							const double d = std::hypot(sx - bxSrc, sy - bySrc);
							const float a = static_cast<float>(std::fmin(1.0, std::fmax(0.0, (radSrc + 1.0 - d) * 0.5)));
							if (a > 0.0f)
							{
								const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x);
								py[idx] = py[idx] * (1.0f - a) + by * a;
								pcb[idx] = pcb[idx] * (1.0f - a) + bcb * a;
								pcr[idx] = pcr[idx] * (1.0f - a) + bcr * a;
							}
						}
					}
				};

				// 3 simultaneous balls across far corners of the screen (full-screen watch, zero screen lockout!):
				//  * Ball 1 (top-left): bright white/cyan ball at cur (220, 150)
				stampColorBall(yP, cbP, crP, 170.0, 130.0, 6.5, 0.93f, -0.10f, 0.04f);
				stampColorBall(yC, cbC, crC, 220.0, 150.0, 6.5, 0.93f, -0.10f, 0.04f);
				stampColorBall(yN, cbN, crN, 270.0, 170.0, 6.5, 0.93f, -0.10f, 0.04f);

				//  * Ball 2 (rightiso-luma zone): EXACT ISO-LUMA (Y == 0.50 == court!) optic-yellow ball at cur (1040, 360)
				stampColorBall(yP, cbP, crP, 990.0,  340.0, 6.5, 0.50f, -0.24f, 0.20f);
				stampColorBall(yC, cbC, crC, 1040.0, 360.0, 6.5, 0.50f, -0.24f, 0.20f);
				stampColorBall(yN, cbN, crN, 1090.0, 380.0, 6.5, 0.50f, -0.24f, 0.20f);

				//  * Ball 3 (bottom-left): dark crimson ball at cur (310, 560)
				stampColorBall(yP, cbP, crP, 260.0, 580.0, 6.0, 0.06f, -0.08f, 0.24f);
				stampColorBall(yC, cbC, crC, 310.0, 560.0, 6.0, 0.06f, -0.08f, 0.24f);
				stampColorBall(yN, cbN, crN, 360.0, 540.0, 6.0, 0.06f, -0.08f, 0.24f);
			};

			std::vector<float> yP, yC, yN, cbP, cbC, cbN, crP, crC, crN;
			buildThreeBall8DofTriplet(hTile8Dof, yP, yC, yN, cbP, cbC, cbN, crP, crC, crN);

			ResidualInput inTile;
			inTile.lumaPrev = yP.data(); inTile.lumaCur = yC.data(); inTile.lumaNext = yN.data();
			inTile.cbPrev = cbP.data();  inTile.cbCur = cbC.data();  inTile.cbNext = cbN.data();
			inTile.crPrev = crP.data();  inTile.crCur = crC.data();  inTile.crNext = crN.data();
			inTile.width = hw;
			inTile.height = hh;
			inTile.sourceScale = static_cast<float>(scale);
			inTile.camPrevToCur = hTile8Dof;
			inTile.camCurToNext = hTile8Dof;
			inTile.camPrevUsable = true;
			inTile.camNextUsable = true;
			inTile.camSigmaPx = 0.25; // Exercises both CurvFromTile*Cb/Cr and shared-tile chroma Sobel!
			inTile.picture = pic;
			inTile.uniformGrainSigma = 0.005;
			inTile.uniformChromaGrainSigma = 0.005;

			// 1. Mandatory Luma-Only Negative Control: misses Ball 2 (|Delta Y| == 0) completely!
			Config lumaOnlyCfg;
			lumaOnlyCfg.enabled = true;
			lumaOnlyCfg.enableChromaResidual = false;
			ResidualWorkspace cpuWs;
			ResidualOutput lumaOnlyOut;
			Assert::IsTrue(DetectFastObjectBlobs(lumaOnlyCfg, inTile, cpuWs, lumaOnlyOut));
			Assert::AreEqual(2u, lumaOnlyOut.blobCount,
				L"Luma-only negative control must miss the iso-luma colored ball (detecting only 2 of 3 balls)");

			// 2. CPU 3-DOF Chroma Reference: detects ALL 3 simultaneous balls across the full screen!
			Config chromaCfg;
			chromaCfg.enabled = true;
			chromaCfg.enableChromaResidual = true;
			ResidualOutput cpuChromaOut;
			Assert::IsTrue(DetectFastObjectBlobs(chromaCfg, inTile, cpuWs, cpuChromaOut));
			Assert::AreEqual(3u, cpuChromaOut.blobCount,
				L"3-DOF Chroma must detect all 3 simultaneous balls (bright + iso-luma colored + dark) with zero screen lockout");

			// Also build non-tile 8-DOF large-zoom triplet to verify csResidualChroma == CPU parity alongside csResidualChromaTile!
			std::vector<float> nyP, nyC, nyN, ncbP, ncbC, ncbN, ncrP, ncrC, ncrN;
			buildThreeBall8DofTriplet(hNonTile8Dof, nyP, nyC, nyN, ncbP, ncbC, ncbN, ncrP, ncrC, ncrN);
			ResidualInput inNonTile = inTile;
			inNonTile.lumaPrev = nyP.data(); inNonTile.lumaCur = nyC.data(); inNonTile.lumaNext = nyN.data();
			inNonTile.cbPrev = ncbP.data();  inNonTile.cbCur = ncbC.data();  inNonTile.cbNext = ncbN.data();
			inNonTile.crPrev = ncrP.data();  inNonTile.crCur = ncrC.data();  inNonTile.crNext = ncrN.data();
			inNonTile.camPrevToCur = hNonTile8Dof;
			inNonTile.camCurToNext = hNonTile8Dof;
			ResidualOutput cpuNonTileOut;
			Assert::IsTrue(DetectFastObjectBlobs(chromaCfg, inNonTile, cpuWs, cpuNonTileOut));
			Assert::AreEqual(3u, cpuNonTileOut.blobCount);

			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				FastObjectGpuUploader uploader;
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));
				ResidualWorkspace gpuWs;

				// A. Verify csResidualChromaTile (fastSparseOut) == csResidualChromaTile (dense writeZMap+writeCellGrid) == CPU!
				GpuResidualInput gpuTileIn;
				Assert::IsTrue(uploader.Upload(be->context.Get(), chromaCfg, inTile, gpuTileIn, &why));
				GpuReadbackResult rbTileSparse;
				Assert::IsTrue(gpu.RunSync(be->context.Get(), chromaCfg, gpuTileIn, rbTileSparse, 400));

				GpuResidualInput gpuTileDenseIn = gpuTileIn;
				gpuTileDenseIn.writeZMap = true;
				gpuTileDenseIn.writeCellGrid = true;
				GpuReadbackResult rbTileDense;
				Assert::IsTrue(gpu.RunSync(be->context.Get(), chromaCfg, gpuTileDenseIn, rbTileDense, 401));

				Assert::AreEqual(cpuChromaOut.activeCells, rbTileSparse.totalActiveCells,
					L"csResidualChromaTile activeCells must match CPU DetectFastObjectBlobs identically");
				Assert::AreEqual(rbTileDense.totalActiveCells, rbTileSparse.totalActiveCells,
					L"csResidualChromaTile 3-DOF upper-bound gate must be 100% lossless vs dense evaluation");
				for (uint32_t ci = 0; ci < rbTileSparse.cellCount; ++ci)
				{
					Assert::AreEqual(rbTileDense.cells[ci].cellXY, rbTileSparse.cells[ci].cellXY);
					Assert::AreEqual(rbTileDense.cells[ci].GrowCount(), rbTileSparse.cells[ci].GrowCount());
					Assert::AreEqual(rbTileDense.cells[ci].maxAbsZ, rbTileSparse.cells[ci].maxAbsZ, 1e-4f);
					Assert::AreEqual(rbTileDense.cells[ci].zCell, rbTileSparse.cells[ci].zCell, 1e-4f);
				}

				ResidualOutput gpuTileOut;
				Assert::IsTrue(ExtractBlobsFromGpuCells(chromaCfg, inTile, rbTileSparse, gpuWs, gpuTileOut));
				Assert::AreEqual(3u, gpuTileOut.blobCount);
				for (uint32_t bi = 0; bi < 3u; ++bi)
				{
					Assert::AreEqual(cpuChromaOut.blobs[bi].cx, gpuTileOut.blobs[bi].cx, 0.02f);
					Assert::AreEqual(cpuChromaOut.blobs[bi].cy, gpuTileOut.blobs[bi].cy, 0.02f);
				}

				// B. Verify non-tile csResidualChroma (fitsSharedTile == false) == CPU parity!
				GpuResidualInput gpuNonTileIn;
				Assert::IsTrue(uploader.Upload(be->context.Get(), chromaCfg, inNonTile, gpuNonTileIn, &why));
				GpuReadbackResult rbNonTile;
				Assert::IsTrue(gpu.RunSync(be->context.Get(), chromaCfg, gpuNonTileIn, rbNonTile, 402));
				Assert::AreEqual(cpuNonTileOut.activeCells, rbNonTile.totalActiveCells,
					L"Non-tile csResidualChroma activeCells must match CPU on large-zoom 8-DOF homography");

				// C. Direct Zero-Copy Packed DXGI_FORMAT_R8_UNORM and DXGI_FORMAT_R16_UNORM SRV Binding!
				//    Binds native uint8 / uint16 UNORM textures (with Cb/Cr biased by +0.5 into unsigned [0,1]) directly to
				//    FastObjectGpu without R32_FLOAT conversion, verifying csResidualChromaTile + CSComputeMadAndClear!
				auto verifyDirectUnormFormat = [&](DXGI_FORMAT fmt, int bitDepth)
				{
					const double maxCode = (fmt == DXGI_FORMAT_R8_UNORM) ? 255.0 : 65535.0;
					const size_t elemBytes = (fmt == DXGI_FORMAT_R8_UNORM) ? sizeof(uint8_t) : sizeof(uint16_t);

					auto makePlaneTexAndMirror = [&](
						const std::vector<float>& srcFloat,
						double bias,
						std::vector<float>& outCpuMirror,
						ComPtr<ID3D11Texture2D>& outTex,
						ComPtr<ID3D11ShaderResourceView>& outSrv)
					{
						outCpuMirror.resize(n);
						std::vector<uint8_t> rawBytes(n * elemBytes);
						uint8_t* p8 = rawBytes.data();
						uint16_t* p16 = reinterpret_cast<uint16_t*>(rawBytes.data());
						for (size_t i = 0; i < n; ++i)
						{
							const double u = std::fmin(1.0, std::fmax(0.0, static_cast<double>(srcFloat[i]) + bias));
							const uint32_t q = static_cast<uint32_t>(std::lround(u * maxCode));
							if (fmt == DXGI_FORMAT_R8_UNORM)
								p8[i] = static_cast<uint8_t>(q);
							else
								p16[i] = static_cast<uint16_t>(q);
							outCpuMirror[i] = static_cast<float>(static_cast<double>(q) / maxCode);
						}

						D3D11_TEXTURE2D_DESC td = {};
						td.Width = static_cast<UINT>(hw);
						td.Height = static_cast<UINT>(hh);
						td.MipLevels = 1;
						td.ArraySize = 1;
						td.Format = fmt;
						td.SampleDesc.Count = 1;
						td.Usage = D3D11_USAGE_IMMUTABLE;
						td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
						D3D11_SUBRESOURCE_DATA initData = {};
						initData.pSysMem = rawBytes.data();
						initData.SysMemPitch = static_cast<UINT>(static_cast<size_t>(hw) * elemBytes);
						Assert::IsTrue(SUCCEEDED(be->device->CreateTexture2D(&td, &initData, &outTex)),
							L"CreateTexture2D for packed R8_UNORM / R16_UNORM plane must succeed");
						Assert::IsTrue(SUCCEEDED(be->device->CreateShaderResourceView(outTex.Get(), nullptr, &outSrv)),
							L"CreateShaderResourceView for packed R8_UNORM / R16_UNORM plane must succeed");
					};

					std::vector<float> myP, myC, myN, mcbP, mcbC, mcbN, mcrP, mcrC, mcrN;
					ComPtr<ID3D11Texture2D> tLP, tLC, tLN, tCbP, tCbC, tCbN, tCrP, tCrC, tCrN;
					ComPtr<ID3D11ShaderResourceView> sLP, sLC, sLN, sCbP, sCbC, sCbN, sCrP, sCrC, sCrN;

					makePlaneTexAndMirror(yP,  0.0, myP,  tLP,  sLP);
					makePlaneTexAndMirror(yC,  0.0, myC,  tLC,  sLC);
					makePlaneTexAndMirror(yN,  0.0, myN,  tLN,  sLN);
					makePlaneTexAndMirror(cbP, 0.5, mcbP, tCbP, sCbP);
					makePlaneTexAndMirror(cbC, 0.5, mcbC, tCbC, sCbC);
					makePlaneTexAndMirror(cbN, 0.5, mcbN, tCbN, sCbN);
					makePlaneTexAndMirror(crP, 0.5, mcrP, tCrP, sCrP);
					makePlaneTexAndMirror(crC, 0.5, mcrC, tCrC, sCrC);
					makePlaneTexAndMirror(crN, 0.5, mcrN, tCrN, sCrN);

					Config unormCfg = chromaCfg;
					unormCfg.lumaBitDepth = bitDepth;

					ResidualInput cpuUnormIn = inTile;
					cpuUnormIn.lumaPrev = myP.data(); cpuUnormIn.lumaCur = myC.data(); cpuUnormIn.lumaNext = myN.data();
					cpuUnormIn.cbPrev = mcbP.data();  cpuUnormIn.cbCur = mcbC.data();  cpuUnormIn.cbNext = mcbN.data();
					cpuUnormIn.crPrev = mcrP.data();  cpuUnormIn.crCur = mcrC.data();  cpuUnormIn.crNext = mcrN.data();

					ResidualOutput cpuUnormOut;
					Assert::IsTrue(DetectFastObjectBlobs(unormCfg, cpuUnormIn, cpuWs, cpuUnormOut));
					Assert::AreEqual(3u, cpuUnormOut.blobCount);

					GpuResidualInput directGpuIn;
					directGpuIn.lumaPrevSrv = sLP.Get(); directGpuIn.lumaCurSrv = sLC.Get(); directGpuIn.lumaNextSrv = sLN.Get();
					directGpuIn.cbPrevSrv = sCbP.Get();  directGpuIn.cbCurSrv = sCbC.Get();  directGpuIn.cbNextSrv = sCbN.Get();
					directGpuIn.crPrevSrv = sCrP.Get();  directGpuIn.crCurSrv = sCrC.Get();  directGpuIn.crNextSrv = sCrN.Get();
					directGpuIn.width = hw;
					directGpuIn.height = hh;
					directGpuIn.sourceScale = static_cast<float>(scale);
					directGpuIn.camPrevToCur = hTile8Dof;
					directGpuIn.camCurToNext = hTile8Dof;
					directGpuIn.camPrevUsable = true;
					directGpuIn.camNextUsable = true;
					directGpuIn.camSigmaPx = 0.25;
					directGpuIn.picture = pic;
					directGpuIn.uniformGrainSigma = 0.005;
					directGpuIn.uniformChromaGrainSigma = 0.005;

					GpuReadbackResult rbUnorm;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), unormCfg, directGpuIn, rbUnorm, 410));
					Assert::AreEqual( static_cast<int>(GpuFailure::None), static_cast<int>(gpu.LastFailure()) );
					Assert::AreEqual(cpuUnormOut.activeCells, rbUnorm.totalActiveCells,
						L"Direct packed R8_UNORM / R16_UNORM SRV binding into csResidualChromaTile must match CPU activeCells");

					ResidualOutput gpuUnormOut;
					Assert::IsTrue(ExtractBlobsFromGpuCells(unormCfg, cpuUnormIn, rbUnorm, gpuWs, gpuUnormOut));
					Assert::AreEqual(3u, gpuUnormOut.blobCount,
						L"Direct packed UNORM SRVs (with +0.5 chroma bias) must detect all 3 balls including iso-luma ball");
					for (uint32_t bi = 0; bi < 3u; ++bi)
					{
						Assert::AreEqual(cpuUnormOut.blobs[bi].cx, gpuUnormOut.blobs[bi].cx, 0.03f);
						Assert::AreEqual(cpuUnormOut.blobs[bi].cy, gpuUnormOut.blobs[bi].cy, 0.03f);
					}
				};

				verifyDirectUnormFormat(DXGI_FORMAT_R8_UNORM, 8);
				verifyDirectUnormFormat(DXGI_FORMAT_R16_UNORM, 10);
			}
		}

		// =====================================================================
		// Milestone 5 Independent Carbon High Synthetic Red-Team Test Suite
		// =====================================================================

		BEGIN_TEST_METHOD_ATTRIBUTE(M5RedTeamQ4And420SubsampledChromaTile16AndFallbackParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M5RedTeamQ4And420SubsampledChromaTile16AndFallbackParity)
		{
			using namespace FastObjects;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"WARP CS 5.0 backend must be available");
			const auto backends = ActiveBackends(rig);

			// Synthetic 4K UHD (3840x2160) at quarter-res Q4 (960x540 luma, sourceScale = 4.0f)
			// with native 4:2:0 subsampled chroma (480x270) AND 4:2:2 fallback (480x540).
			const int qw = 960;
			const int qh = 540;
			const double scale = 4.0;
			const size_t nY = static_cast<size_t>(qw) * static_cast<size_t>(qh);
			const size_t kExpected4kSparseVramBytes = FastObjectGpu::EstimatedVramBytes(qw, qh, false, true, false);

			CameraModel::Rect pic;
			pic.left = 0;
			pic.top = 0;
			pic.right = 3840;
			pic.bottom = 2160;
			const double picCx = pic.CentreX();
			const double picCy = pic.CentreY();

			// 1) Broadcast 8-DOF subpixel camera pan/perspective (fitsSharedTileDim(16,16) == true -> csResidualChroma420Tile16):
			CameraModel::Params hTile8Dof;
			hTile8Dof.type = CameraModel::ModelType::Homography;
			hTile8Dof.h[0] = 1.002;  hTile8Dof.h[1] = -0.0015; hTile8Dof.h[2] = -6.50;
			hTile8Dof.h[3] = 0.0012; hTile8Dof.h[4] = 0.9990;  hTile8Dof.h[5] = 2.20;
			hTile8Dof.h[6] = 4.0e-6; hTile8Dof.h[7] = -3.0e-6; hTile8Dof.h[8] = 1.0;

			// 2) Large-pan / 8.5% zoom 8-DOF homography (16 * 0.085 = 1.36 > 0.95 -> fitsSharedTileDim == false -> csResidualChroma):
			CameraModel::Params hFallback8Dof = hTile8Dof;
			hFallback8Dof.h[0] = 1.085;
			hFallback8Dof.h[4] = 1.085;

			struct FourBallSubsampledScene
			{
				std::vector<float> yP, yC, yN;
				std::vector<float> cbP, cbC, cbN;
				std::vector<float> crP, crC, crN;
			};

			auto buildSubsampledFourBallTriplet = [&](
				int cw, int ch, const CameraModel::Params& hStep, bool onlyIsoLumaBall, FourBallSubsampledScene& out)
			{
				const size_t nC = static_cast<size_t>(cw) * static_cast<size_t>(ch);
				out.yP.resize(nY); out.yC.resize(nY); out.yN.resize(nY);
				out.cbP.resize(nC); out.cbC.resize(nC); out.cbN.resize(nC);
				out.crP.resize(nC); out.crC.resize(nC); out.crN.resize(nC);

				const double cScaleX = scale * static_cast<double>(qw) / static_cast<double>(cw);
				const double cScaleY = scale * static_cast<double>(qh) / static_cast<double>(ch);
				const CameraModel::Params mapToPrev = InvertHomography(hStep);
				const CameraModel::Params invNext = InvertHomography(hStep);

				auto evalWorldY = [&](double, double) -> float
				{
					// Exact uniform Y == 0.50f court luma so Ball 1 (Y == 0.50f) has strictly 0.0 luma contrast!
					return 0.50f;
				};
				auto evalWorldChroma = [&](double wx, double wy, float& ocb, float& ocr)
				{
					ocb = static_cast<float>(0.05 + 0.025 * std::sin(wx * 0.035) * std::cos(wy * 0.040));
					ocr = static_cast<float>(-0.04 + 0.025 * std::cos(wy * 0.038) * std::sin(wx * 0.032));
				};

				for (int hy = 0; hy < qh; ++hy)
				{
					const double sy = (static_cast<double>(hy) + 0.5) * scale;
					for (int hx = 0; hx < qw; ++hx)
					{
						const double sx = (static_cast<double>(hx) + 0.5) * scale;
						const size_t idx = static_cast<size_t>(hy) * static_cast<size_t>(qw) + static_cast<size_t>(hx);
						out.yP[idx] = evalWorldY(sx, sy);
						double pxC = 0.0, pyC = 0.0;
						CameraModel::Apply(mapToPrev, sx - picCx, sy - picCy, &pxC, &pyC);
						out.yC[idx] = evalWorldY(pxC + picCx, pyC + picCy);
						double cxC = 0.0, cyC = 0.0, p2x = 0.0, p2y = 0.0;
						CameraModel::Apply(invNext, sx - picCx, sy - picCy, &cxC, &cyC);
						CameraModel::Apply(mapToPrev, cxC, cyC, &p2x, &p2y);
						out.yN[idx] = evalWorldY(p2x + picCx, p2y + picCy);
					}
				}

				for (int chy = 0; chy < ch; ++chy)
				{
					const double csy = (static_cast<double>(chy) + 0.5) * cScaleY;
					for (int chx = 0; chx < cw; ++chx)
					{
						const double csx = (static_cast<double>(chx) + 0.5) * cScaleX;
						const size_t cidx = static_cast<size_t>(chy) * static_cast<size_t>(cw) + static_cast<size_t>(chx);
						evalWorldChroma(csx, csy, out.cbP[cidx], out.crP[cidx]);
						double pxC = 0.0, pyC = 0.0;
						CameraModel::Apply(mapToPrev, csx - picCx, csy - picCy, &pxC, &pyC);
						evalWorldChroma(pxC + picCx, pyC + picCy, out.cbC[cidx], out.crC[cidx]);
						double cxC = 0.0, cyC = 0.0, p2x = 0.0, p2y = 0.0;
						CameraModel::Apply(invNext, csx - picCx, csy - picCy, &cxC, &cyC);
						CameraModel::Apply(mapToPrev, cxC, cyC, &p2x, &p2y);
						evalWorldChroma(p2x + picCx, p2y + picCy, out.cbN[cidx], out.crN[cidx]);
					}
				}

				auto stampBall = [&](
					std::vector<float>& py, std::vector<float>& pcb, std::vector<float>& pcr,
					double bxSrc, double bySrc, double radSrc, float by, float bcb, float bcr, bool stampChroma = true)
				{
					const double featherSrc = stampChroma ? 2.0 : 1.6;
					for (int hy = 0; hy < qh; ++hy)
					{
						const double sy = (static_cast<double>(hy) + 0.5) * scale;
						if (std::fabs(sy - bySrc) > radSrc + 5.0) continue;
						for (int hx = 0; hx < qw; ++hx)
						{
							const double sx = (static_cast<double>(hx) + 0.5) * scale;
							const double d = std::hypot(sx - bxSrc, sy - bySrc);
							const float a = static_cast<float>(std::fmin(1.0, std::fmax(0.0, (radSrc + featherSrc - d) / scale)));
							if (a > 0.0f)
							{
								const size_t idx = static_cast<size_t>(hy) * static_cast<size_t>(qw) + static_cast<size_t>(hx);
								py[idx] = py[idx] * (1.0f - a) + by * a;
							}
						}
					}
					if (!stampChroma)
						return;
					const double cRadPad = std::fmax(cScaleX, cScaleY);
					for (int chy = 0; chy < ch; ++chy)
					{
						const double csy = (static_cast<double>(chy) + 0.5) * cScaleY;
						if (std::fabs(csy - bySrc) > radSrc + cRadPad + 2.0) continue;
						for (int chx = 0; chx < cw; ++chx)
						{
							const double csx = (static_cast<double>(chx) + 0.5) * cScaleX;
							const double d = std::hypot(csx - bxSrc, csy - bySrc);
							const float a = static_cast<float>(std::fmin(1.0, std::fmax(0.0, (radSrc + 0.5 * cRadPad - d) / cRadPad)));
							if (a > 0.0f)
							{
								const size_t cidx = static_cast<size_t>(chy) * static_cast<size_t>(cw) + static_cast<size_t>(chx);
								pcb[cidx] = pcb[cidx] * (1.0f - a) + bcb * a;
								pcr[cidx] = pcr[cidx] * (1.0f - a) + bcr * a;
							}
						}
					}
				};

				// Ball 1 (Top-Left): EXACT ISO-LUMA (Y == 0.50f, |Delta Y| == 0) colored ball at cur (560, 320)
				stampBall(out.yP, out.cbP, out.crP, 480.0, 296.0, 11.0, 0.50f, -0.28f, 0.24f);
				stampBall(out.yC, out.cbC, out.crC, 560.0, 320.0, 11.0, 0.50f, -0.28f, 0.24f);
				stampBall(out.yN, out.cbN, out.crN, 640.0, 344.0, 11.0, 0.50f, -0.28f, 0.24f);

				if (!onlyIsoLumaBall)
				{
					// Ball 2 (Top-Right): Small white golf ball (r = 2.4 src px -> exactly 2 connected Q4 samples:
					// >= EffectiveMinBlobAreaSamples(4.0, 4.0) == 2, < unscaled 4-sample Q4 floor!) at cur (3288, 366)
					stampBall(out.yP, out.cbP, out.crP, 3200.0, 346.0, 2.4, 0.96f, 0.0f, 0.0f, false);
					stampBall(out.yC, out.cbC, out.crC, 3288.0, 366.0, 2.4, 0.96f, 0.0f, 0.0f, false);
					stampBall(out.yN, out.cbN, out.crN, 3376.0, 386.0, 2.4, 0.96f, 0.0f, 0.0f, false);

					// Ball 3 (Bottom-Left): Bright white soccer ball at cur (620, 1820)
					stampBall(out.yP, out.cbP, out.crP, 548.0, 1848.0, 10.5, 0.94f, -0.04f, 0.04f);
					stampBall(out.yC, out.cbC, out.crC, 620.0, 1820.0, 10.5, 0.94f, -0.04f, 0.04f);
					stampBall(out.yN, out.cbN, out.crN, 692.0, 1792.0, 10.5, 0.94f, -0.04f, 0.04f);

					// Ball 4 (Bottom-Right): Dark crimson puck/ball at cur (3320, 1860)
					stampBall(out.yP, out.cbP, out.crP, 3400.0, 1884.0, 10.0, 0.06f, -0.10f, 0.24f);
					stampBall(out.yC, out.cbC, out.crC, 3320.0, 1860.0, 10.0, 0.06f, -0.10f, 0.24f);
					stampBall(out.yN, out.cbN, out.crN, 3240.0, 1836.0, 10.0, 0.06f, -0.10f, 0.24f);
				}
			};

			auto makeInput = [&](const FourBallSubsampledScene& sc, int cw, int ch, const CameraModel::Params& hStep)
			{
				ResidualInput in;
				in.lumaPrev = sc.yP.data(); in.lumaCur = sc.yC.data(); in.lumaNext = sc.yN.data();
				in.cbPrev = sc.cbP.data();  in.cbCur = sc.cbC.data();  in.cbNext = sc.cbN.data();
				in.crPrev = sc.crP.data();  in.crCur = sc.crC.data();  in.crNext = sc.crN.data();
				in.width = qw;
				in.height = qh;
				in.chromaWidth = cw;
				in.chromaHeight = ch;
				in.sourceScale = static_cast<float>(scale);
				in.camPrevToCur = hStep;
				in.camCurToNext = hStep;
				in.camPrevUsable = true;
				in.camNextUsable = true;
				in.camSigmaPx = 0.25;
				in.picture = pic;
				in.uniformGrainSigma = 0.005;
				in.uniformChromaGrainSigma = 0.005;
				return in;
			};

			FourBallSubsampledScene sc420Tile, sc420LargePan, sc422Fallback, sc420IsoOnly;
			buildSubsampledFourBallTriplet(480, 270, hTile8Dof, false, sc420Tile);
			buildSubsampledFourBallTriplet(480, 270, hFallback8Dof, false, sc420LargePan);
			buildSubsampledFourBallTriplet(480, 540, hTile8Dof, false, sc422Fallback);
			buildSubsampledFourBallTriplet(480, 270, hTile8Dof, true, sc420IsoOnly);

			const ResidualInput in420Tile = makeInput(sc420Tile, 480, 270, hTile8Dof);
			const ResidualInput in420LargePan = makeInput(sc420LargePan, 480, 270, hFallback8Dof);
			const ResidualInput in422Fallback = makeInput(sc422Fallback, 480, 540, hTile8Dof);
			const ResidualInput in420IsoOnly = makeInput(sc420IsoOnly, 480, 270, hTile8Dof);

			ResidualWorkspace cpuWs;

			// 1. Mandatory In-Test Negative Control A (Luma-Only on 4K Q4 + 4:2:0): misses Ball 1 (|Delta Y| == 0) completely!
			Config lumaOnlyCfg;
			lumaOnlyCfg.enabled = true;
			lumaOnlyCfg.enableChromaResidual = false;
			ResidualOutput lumaOnlyOut;
			Assert::IsTrue(DetectFastObjectBlobs(lumaOnlyCfg, in420Tile, cpuWs, lumaOnlyOut));
			Assert::AreEqual(3u, lumaOnlyOut.blobCount,
				L"Luma-only negative control must miss the iso-luma colored ball (detecting only 3 of 4 balls)");
			for (uint32_t bi = 0; bi < lumaOnlyOut.blobCount; ++bi)
			{
				Assert::IsTrue(std::hypot(lumaOnlyOut.blobs[bi].cx - 560.0f, lumaOnlyOut.blobs[bi].cy - 320.0f) > 100.0,
					L"Luma-only negative control must produce zero detections near iso-luma Ball 1 (560, 320)");
			}

			// 2. Mandatory In-Test Negative Control B (Unscaled minBlobAreaSamples = 4 on Q4): misses small r=4.2 px Ball 2!
			Config chromaCfg;
			chromaCfg.enabled = true;
			chromaCfg.enableChromaResidual = true;
			{
				Config unscaledAreaCfg = chromaCfg;
				unscaledAreaCfg.minBlobAreaHalfPx = 16.0; // EffectiveMinBlobAreaSamples(16.0, 4.0) == 4.0 unscaled Q4 samples
				ResidualOutput unscaledAreaOut;
				Assert::IsTrue(DetectFastObjectBlobs(unscaledAreaCfg, in420Tile, cpuWs, unscaledAreaOut));
				Assert::AreEqual(3u, unscaledAreaOut.blobCount,
					L"Unscaled 4-sample Q4 area floor negative control must drop the small r=4.2 src px ball");
			}

			// 3. CPU 4K Q4 + 4:2:0 Reference: detects all 4 simultaneous balls across all 4 screen quadrants!
			ResidualOutput cpu420TileOut, cpu420PanOut, cpu422Out;
			Assert::IsTrue(DetectFastObjectBlobs(chromaCfg, in420Tile, cpuWs, cpu420TileOut));
			Assert::AreEqual(4u, cpu420TileOut.blobCount,
				L"4K Q4 + 4:2:0 chroma must detect all 4 simultaneous quadrant balls (iso-luma, small golf, bright, dark)");
			Assert::IsTrue(DetectFastObjectBlobs(chromaCfg, in420LargePan, cpuWs, cpu420PanOut));
			Assert::AreEqual(4u, cpu420PanOut.blobCount);
			Assert::IsTrue(DetectFastObjectBlobs(chromaCfg, in422Fallback, cpuWs, cpu422Out));
			Assert::AreEqual(4u, cpu422Out.blobCount);

			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				FastObjectGpuUploader uploader;
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));
				ResidualWorkspace gpuWs;

				auto verifyCpuGpuParityCase = [&](
					const ResidualInput& caseIn,
					const ResidualOutput& refCpuOut,
					uint64_t fidx,
					const wchar_t* caseTag)
				{
					GpuResidualInput gpuIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), chromaCfg, caseIn, gpuIn, &why));
					Assert::AreEqual(caseIn.chromaWidth, gpuIn.chromaWidth);
					Assert::AreEqual(caseIn.chromaHeight, gpuIn.chromaHeight);

					GpuReadbackResult rb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), chromaCfg, gpuIn, rb, fidx));
					Assert::AreEqual(kExpected4kSparseVramBytes, gpu.AllocatedVramBytes(),
						L"M5 4K Q4 + 4:2:0 sparse fast path must preserve exact 16,784 B VRAM ceiling");
					Assert::AreEqual(refCpuOut.activeCells, rb.totalActiveCells, caseTag);

					ResidualOutput gpuOut;
					Assert::IsTrue(ExtractBlobsFromGpuCells(chromaCfg, caseIn, rb, gpuWs, gpuOut));
					Assert::AreEqual(4u, gpuOut.blobCount, caseTag);
					for (uint32_t bi = 0; bi < 4u; ++bi)
					{
						const double centDiff = std::hypot(
							refCpuOut.blobs[bi].cx - gpuOut.blobs[bi].cx,
							refCpuOut.blobs[bi].cy - gpuOut.blobs[bi].cy);
						Assert::IsTrue(centDiff <= 0.01,
							L"M5 4:2:0 / 4:2:2 GPU vs CPU blob centroid difference must be <= 0.01 px");
						Assert::AreEqual(refCpuOut.blobs[bi].areaHalfPx, gpuOut.blobs[bi].areaHalfPx, 0.01f);
					}
				};

				// A) Native 4:2:0 Tile16 fast path (csResidualChroma420Tile16):
				verifyCpuGpuParityCase(in420Tile, cpu420TileOut, 500, L"csResidualChroma420Tile16 activeCells parity");

				// Also verify GPU luma-only negative control on the exact same 4:2:0 SRVs misses Ball 1:
				{
					GpuResidualInput gpuLumaOnlyIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), lumaOnlyCfg, in420Tile, gpuLumaOnlyIn, &why));
					GpuReadbackResult rbLuma;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), lumaOnlyCfg, gpuLumaOnlyIn, rbLuma, 501));
					Assert::AreEqual(lumaOnlyOut.activeCells, rbLuma.totalActiveCells);
					ResidualOutput gpuLumaOut;
					Assert::IsTrue(ExtractBlobsFromGpuCells(lumaOnlyCfg, in420Tile, rbLuma, gpuWs, gpuLumaOut));
					Assert::AreEqual(3u, gpuLumaOut.blobCount);
				}

				// Also verify dense writeZMap + writeCellGrid fallback matches sparse csResidualChroma420Tile16 identically:
				{
					GpuResidualInput gpuDense420;
					Assert::IsTrue(uploader.Upload(be->context.Get(), chromaCfg, in420Tile, gpuDense420, &why));
					gpuDense420.writeZMap = true;
					gpuDense420.writeCellGrid = true;
					GpuReadbackResult rbDense;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), chromaCfg, gpuDense420, rbDense, 502));
					Assert::AreEqual(cpu420TileOut.activeCells, rbDense.totalActiveCells,
						L"csResidualChroma420Tile16 64-thread quad upper-bound gate must be 100% lossless vs dense evaluation");
					// Release transient dense textures by switching back to sparse mode and verify 16,784 B restored:
					GpuResidualInput gpuSparseAgain = gpuDense420;
					gpuSparseAgain.writeZMap = false;
					gpuSparseAgain.writeCellGrid = false;
					GpuReadbackResult rbSparseAgain;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), chromaCfg, gpuSparseAgain, rbSparseAgain, 503));
					Assert::AreEqual(kExpected4kSparseVramBytes, gpu.AllocatedVramBytes());
				}

				// B) Large-pan / large-zoom 8-DOF 4:2:0 fallback (fitsSharedTileDim == false -> csResidualChroma):
				verifyCpuGpuParityCase(in420LargePan, cpu420PanOut, 504, L"4:2:0 large-pan fallback activeCells parity");

				// C) Non-2x 4:2:2 subsampled chroma fallback (480x540 -> exactHalfChroma420 == false -> csResidualChroma):
				verifyCpuGpuParityCase(in422Fallback, cpu422Out, 505, L"4:2:2 subsampled fallback activeCells parity");

				// D) Dormant coarse 4:2:0 wake-up on iso-luma colored ball (csResidualDormantChroma vs luma-only control):
				{
					GpuResidualInput dormChromaIn, dormLumaIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), chromaCfg, in420IsoOnly, dormChromaIn, &why));
					dormChromaIn.dormantCoarseMode = true;
					GpuReadbackResult rbDormChroma;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), chromaCfg, dormChromaIn, rbDormChroma, 506));
					Assert::IsTrue(rbDormChroma.totalActiveCells >= 1u,
						L"csResidualDormantChroma must wake on native 4:2:0 iso-luma colored ball");

					Assert::IsTrue(uploader.Upload(be->context.Get(), lumaOnlyCfg, in420IsoOnly, dormLumaIn, &why));
					dormLumaIn.dormantCoarseMode = true;
					GpuReadbackResult rbDormLuma;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), lumaOnlyCfg, dormLumaIn, rbDormLuma, 507));
					Assert::AreEqual(0u, rbDormLuma.totalActiveCells,
						L"Dormant luma-only negative control must see 0 active cells on iso-luma 4:2:0 ball");
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M5RedTeamSteadyFrameMadReuseInvalidationAndGrainJumpRecovery)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M5RedTeamSteadyFrameMadReuseInvalidationAndGrainJumpRecovery)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available);
			const auto backends = ActiveBackends(rig);

			// Verify default Config & GpuResidualInput keep steady MAD reuse strictly OFF.
			Config defaultCfg;
			Assert::IsFalse(defaultCfg.enableSteadyMadReuse, L"Config::enableSteadyMadReuse must default strictly to false");
			GpuResidualInput defaultGpuIn;
			Assert::IsFalse(defaultGpuIn.allowSteadyMadReuse, L"GpuResidualInput::allowSteadyMadReuse must default strictly to false");

			struct NoisyTriplet420
			{
				int w = 0, h = 0, cw = 0, ch = 0;
				std::vector<float> yP, yC, yN;
				std::vector<float> cbP, cbC, cbN;
				std::vector<float> crP, crC, crN;

				void Build(int lumaW, int lumaH, double grainSig, uint64_t seed)
				{
					w = lumaW; h = lumaH; cw = lumaW / 2; ch = lumaH / 2;
					const size_t nY = static_cast<size_t>(w) * static_cast<size_t>(h);
					const size_t nC = static_cast<size_t>(cw) * static_cast<size_t>(ch);
					yP.resize(nY); yC.resize(nY); yN.resize(nY);
					cbP.resize(nC); cbC.resize(nC); cbN.resize(nC);
					crP.resize(nC); crC.resize(nC); crN.resize(nC);

					DetRng rng(seed);
					const double kUnitVarUniformScale = std::sqrt(12.0); // Exact unit variance: (1/12) * 12 == 1.0
					auto sampleSensorGrain = [&]() -> double
					{
						return (rng.Uniform01() - 0.5) * kUnitVarUniformScale;
					};
					for (size_t i = 0; i < nY; ++i)
					{
						yP[i] = static_cast<float>(0.22 + sampleSensorGrain() * grainSig);
						yC[i] = static_cast<float>(0.22 + sampleSensorGrain() * grainSig);
						yN[i] = static_cast<float>(0.22 + sampleSensorGrain() * grainSig);
					}
					for (size_t i = 0; i < nC; ++i)
					{
						cbP[i] = static_cast<float>(0.02 + sampleSensorGrain() * (0.6 * grainSig));
						cbC[i] = static_cast<float>(0.02 + sampleSensorGrain() * (0.6 * grainSig));
						cbN[i] = static_cast<float>(0.02 + sampleSensorGrain() * (0.6 * grainSig));
						crP[i] = static_cast<float>(-0.02 + sampleSensorGrain() * (0.6 * grainSig));
						crC[i] = static_cast<float>(-0.02 + sampleSensorGrain() * (0.6 * grainSig));
						crN[i] = static_cast<float>(-0.02 + sampleSensorGrain() * (0.6 * grainSig));
					}

					// Stamp a high-contrast flying ball in cur so valid ball detection is verified alongside MAD!
					const int bx = w / 2, by = h / 2;
					for (int dy = -2; dy <= 2; ++dy)
						for (int dx = -2; dx <= 2; ++dx)
							yC[static_cast<size_t>(by + dy) * static_cast<size_t>(w) + static_cast<size_t>(bx + dx)] = 0.96f;
				}

				ResidualInput ToInput() const
				{
					ResidualInput in;
					in.dtFromPrevSec = 1.0 / 60.0;   // audit M4: the steady-MAD refresh needs the measured duration (60p synthetic)
					in.lumaPrev = yP.data(); in.lumaCur = yC.data(); in.lumaNext = yN.data();
					in.cbPrev = cbP.data();  in.cbCur = cbC.data();  in.cbNext = cbN.data();
					in.crPrev = crP.data();  in.crCur = crC.data();  in.crNext = crN.data();
					in.width = w;
					in.height = h;
					in.chromaWidth = cw;
					in.chromaHeight = ch;
					in.sourceScale = 2.0f;
					in.camPrevToCur = IdentityHomography();
					in.camCurToNext = IdentityHomography();
					in.camPrevUsable = true;
					in.camNextUsable = true;
					in.uniformGrainSigma = -1.0; // Trigger 3-SM GPU Camera-block MAD!
					in.uniformChromaGrainSigma = -1.0;
					return in;
				}
			};

			NoisyTriplet420 steady960, steady640, heavyGrain960;
			steady960.Build(960, 540, 0.004, 2026112701ull);
			steady640.Build(640, 360, 0.004, 2026112702ull);
			heavyGrain960.Build(960, 540, 0.026, 2026112703ull); // 6.5x sudden grain jump!

			const ResidualInput inSteady960 = steady960.ToInput();
			const ResidualInput inSteady640 = steady640.ToInput();
			const ResidualInput inHeavy960 = heavyGrain960.ToInput();

			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				FastObjectGpuUploader uploader;
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));
				ResidualWorkspace gpuWs;

				// 1. Mandatory Same-Input Negative Control: enableSteadyMadReuse == false NEVER reuses MAD!
				Config disabledReuseCfg;
				disabledReuseCfg.enabled = true;
				disabledReuseCfg.enableChromaResidual = true;
				disabledReuseCfg.enableSteadyMadReuse = false;

				GpuResidualInput gpuSteadyIn;
				Assert::IsTrue(uploader.Upload(be->context.Get(), disabledReuseCfg, inSteady960, gpuSteadyIn, &why));
				for (uint64_t f = 0; f < 5; ++f)
				{
					GpuReadbackResult rb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), disabledReuseCfg, gpuSteadyIn, rb, f));
					Assert::IsFalse(rb.madReusedFromPrev,
						L"Negative control: enableSteadyMadReuse == false must NEVER reuse prior-frame MAD");
				}
				Assert::AreEqual(0u, gpu.MadReuseCount(),
					L"Negative control: MadReuseCount() must remain strictly 0 when enableSteadyMadReuse == false");

				// 2. Opt-In Steady MAD Reuse + Periodic kWindowAheadMax (6-frame) Refresh Cadence:
				gpu.ResetMadState();
				Config reuseCfg = disabledReuseCfg;
				reuseCfg.enableSteadyMadReuse = true;

				GpuReadbackResult rb10;
				Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rb10, 10));
				Assert::IsFalse(rb10.madReusedFromPrev, L"Cold frame 10 must compute fresh GPU MAD");
				Assert::AreEqual(0u, gpu.MadReuseCount());

				for (uint64_t step = 1; step <= static_cast<uint64_t>(kWindowAheadMax); ++step)
				{
					GpuReadbackResult rbReuse;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rbReuse, 10 + step));
					Assert::IsTrue(rbReuse.madReusedFromPrev,
						L"Steady frames within kWindowAheadMax window must elide MAD and set madReusedFromPrev == true");
					Assert::AreEqual(static_cast<uint32_t>(step), gpu.MadReuseCount());
					Assert::AreEqual(rb10.totalActiveCells, rbReuse.totalActiveCells,
						L"Steady MAD reuse must preserve exact active cell count vs fresh GPU MAD");
					ResidualOutput outReuse;
					Assert::IsTrue(ExtractBlobsFromGpuCells(reuseCfg, inSteady960, rbReuse, gpuWs, outReuse));
					Assert::AreEqual(1u, outReuse.blobCount);
				}

				// Frame 10 + kWindowAheadMax + 1 (= 17) must automatically refresh MAD, then Frame 18 resumes reuse!
				GpuReadbackResult rb17, rb18;
				Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rb17, 17));
				Assert::IsFalse(rb17.madReusedFromPrev,
					L"Cadence boundary (kWindowAheadMax reused frames) must trigger automatic fresh GPU MAD");
				Assert::AreEqual(static_cast<uint32_t>(kWindowAheadMax), gpu.MadReuseCount());
				Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rb18, 18));
				Assert::IsTrue(rb18.madReusedFromPrev);
				Assert::AreEqual(static_cast<uint32_t>(kWindowAheadMax) + 1u, gpu.MadReuseCount());

				// 3. Immediate Invalidation Checks:
				// 3a. Idle Submit(sceneDiscontinuity == true) -> resets MAD state so next frame refreshes immediately!
				{
					GpuResidualInput cutIn = gpuSteadyIn;
					cutIn.sceneDiscontinuity = true;
					Assert::IsFalse(gpu.Submit(be->context.Get(), reuseCfg, cutIn, 19));
					Assert::IsTrue(gpu.LastFailure() == GpuFailure::None);

					GpuReadbackResult rbPostCut, rbPostCut2;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rbPostCut, 20));
					Assert::IsFalse(rbPostCut.madReusedFromPrev, L"Post-cut frame after Submit(sceneDiscontinuity) must immediately recompute GPU MAD");
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rbPostCut2, 21));
					Assert::IsTrue(rbPostCut2.madReusedFromPrev);
				}

				// 3b. Explicit ResetMadState():
				{
					gpu.ResetMadState();
					GpuReadbackResult rbReset, rbReset2;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rbReset, 22));
					Assert::IsFalse(rbReset.madReusedFromPrev, L"ResetMadState() must force immediate MAD refresh");
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rbReset2, 23));
					Assert::IsTrue(rbReset2.madReusedFromPrev);
				}

				// 3c. Resolution change (960x540 -> 640x360 -> 960x540):
				{
					GpuResidualInput gpu640In;
					Assert::IsTrue(uploader.Upload(be->context.Get(), reuseCfg, inSteady640, gpu640In, &why));
					GpuReadbackResult rbRes1, rbRes2;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpu640In, rbRes1, 24));
					Assert::IsFalse(rbRes1.madReusedFromPrev, L"Resolution change must immediately invalidate cached MAD");
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpu640In, rbRes2, 25));
					Assert::IsTrue(rbRes2.madReusedFromPrev);

					Assert::IsTrue(uploader.Upload(be->context.Get(), reuseCfg, inSteady960, gpuSteadyIn, &why));
					GpuReadbackResult rbResBack, rbResBack2;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rbResBack, 26));
					Assert::IsFalse(rbResBack.madReusedFromPrev);
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rbResBack2, 27));
					Assert::IsTrue(rbResBack2.madReusedFromPrev);
				}

				// 3d. Bit-depth change (10-bit -> 8-bit -> 10-bit):
				{
					Config cfg8Bit = reuseCfg;
					cfg8Bit.lumaBitDepth = 8;
					GpuReadbackResult rbBit1, rbBit2, rbBitRestore, rbBitRestore2;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg8Bit, gpuSteadyIn, rbBit1, 28));
					Assert::IsFalse(rbBit1.madReusedFromPrev, L"lumaBitDepth change must immediately invalidate cached MAD");
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg8Bit, gpuSteadyIn, rbBit2, 29));
					Assert::IsTrue(rbBit2.madReusedFromPrev);

					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rbBitRestore, 30));
					Assert::IsFalse(rbBitRestore.madReusedFromPrev);
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rbBitRestore2, 31));
					Assert::IsTrue(rbBitRestore2.madReusedFromPrev);
				}

				// 3e. Non-monotonic frameIndex (duplicate 31 -> 31 and backward 33 -> 20):
				{
					GpuReadbackResult rbDup, rbWarm, rbBack;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rbDup, 31));
					Assert::IsFalse(rbDup.madReusedFromPrev, L"Duplicate non-monotonic frameIndex must force MAD refresh");
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rbWarm, 32));
					Assert::IsTrue(rbWarm.madReusedFromPrev);
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rbBack, 20));
					Assert::IsFalse(rbBack.madReusedFromPrev, L"Backward non-monotonic frameIndex must force MAD refresh");
				}

				// 4. Sudden Unflagged Grain Jump (sigma_g: 0.004 -> 0.026 without sceneDiscontinuity):
				//    Prove stale low-grain MAD overflows on frame 51, AND bounded automatic MAD refresh recovers
				//    cleanly within <= kWindowAheadMax reused frames!
				{
					gpu.ResetMadState();
					Assert::IsTrue(uploader.Upload(be->context.Get(), reuseCfg, inSteady960, gpuSteadyIn, &why));
					GpuReadbackResult rbLow50;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSteadyIn, rbLow50, 50));
					Assert::IsFalse(rbLow50.madReusedFromPrev);

					GpuResidualInput gpuHeavyIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), reuseCfg, inHeavy960, gpuHeavyIn, &why));

					// Frame 51: first unflagged heavy-grain frame reuses low-grain MAD -> proves hazard is real (overflows)!
					GpuReadbackResult rbHeavy51;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuHeavyIn, rbHeavy51, 51));
					Assert::IsTrue(rbHeavy51.madReusedFromPrev);
					Assert::IsTrue(rbHeavy51.clutterOverflow,
						L"Unflagged 6.5x grain jump must overflow on frame 1 while reusing prior low-grain MAD (hazard is real)");

					int framesUntilRecovery = -1;
					GpuReadbackResult rbRec;
					for (int step = 1; step <= kWindowAheadMax; ++step)
					{
						Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuHeavyIn, rbRec, static_cast<uint64_t>(51 + step)));
						if (!rbRec.madReusedFromPrev && !rbRec.clutterOverflow)
						{
							framesUntilRecovery = step;
							break;
						}
					}
					Assert::IsTrue(framesUntilRecovery >= 1 && framesUntilRecovery <= kWindowAheadMax,
						L"Sudden unflagged grain jump must refresh MAD and recover within <= kWindowAheadMax frames");
					Assert::IsTrue(rbRec.noiseSigmaEst > 4.0f * rbLow50.noiseSigmaEst,
						L"Refreshed MAD sigma after unflagged 6.5x grain jump must scale up to heavy-grain regime");
					ResidualOutput recOut;
					Assert::IsTrue(ExtractBlobsFromGpuCells(reuseCfg, inHeavy960, rbRec, gpuWs, recOut));
					Assert::AreEqual(1u, recOut.blobCount, L"Recovered frame must cleanly extract the flying ball under heavy grain");

					// Verify recovered MAD matches a cold fresh-MAD run on the exact same heavy-grain input:
					gpu.ResetMadState();
					GpuReadbackResult rbColdHeavy;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuHeavyIn, rbColdHeavy, 59));
					const double relColdDiff = std::fabs(static_cast<double>(rbRec.noiseSigmaEst - rbColdHeavy.noiseSigmaEst)) /
						static_cast<double>(rbColdHeavy.noiseSigmaEst);
					Assert::IsTrue(relColdDiff <= 0.10,
						L"Recovered MAD sigma must match cold fresh GPU MAD on the exact same heavy-grain frame");
				}
			}

			// 5. Cut-Boundary Stale-MAD Corruption Traps (M5-AUD-H1a RunSync & M5-AUD-H1b Async 3-Slot Ring):
			//    Verify low-to-heavy grain cut with sceneDiscontinuity == true NEVER leaks pre-cut low-grain MAD
			//    into the post-cut heavy-grain frame on either RunSync or pipelined Submit/Collect!
			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				FastObjectGpuUploader upSteady, upHeavy;
				Assert::IsTrue(upSteady.Init(be->device.Get(), &why));
				Assert::IsTrue(upHeavy.Init(be->device.Get(), &why));

				Config reuseCfg;
				reuseCfg.enabled = true;
				reuseCfg.enableChromaResidual = true;
				reuseCfg.enableSteadyMadReuse = true;

				GpuResidualInput gpuLowIn, gpuHeavyIn;
				Assert::IsTrue(upSteady.Upload(be->context.Get(), reuseCfg, inSteady960, gpuLowIn, &why));
				Assert::IsTrue(upHeavy.Upload(be->context.Get(), reuseCfg, inHeavy960, gpuHeavyIn, &why));

				// 5a. Synchronous RunSync(sceneDiscontinuity == true) across low-to-heavy grain cut:
				{
					GpuReadbackResult rbPreCut, rbCut, rbPostCut;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuLowIn, rbPreCut, 60));
					Assert::IsFalse(rbPreCut.madReusedFromPrev);

					GpuResidualInput cutIn = gpuHeavyIn;
					cutIn.sceneDiscontinuity = true;
					Assert::IsFalse(gpu.RunSync(be->context.Get(), reuseCfg, cutIn, rbCut, 61));
					Assert::AreEqual(AbstainReason::SceneDiscontinuity, rbCut.abstainReason);

					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuHeavyIn, rbPostCut, 62));
					Assert::IsFalse(rbPostCut.madReusedFromPrev,
						L"M5-AUD-H1a: Post-cut frame after RunSync(sceneDiscontinuity) must immediately recompute GPU MAD");
					Assert::IsFalse(rbPostCut.clutterOverflow,
						L"M5-AUD-H1a: Post-cut heavy-grain frame must not overflow from stale pre-cut MAD");
				}

				// 5b. Pipelined 3-slot ring Submit(preCut) -> Submit(sceneDiscontinuity) -> Collect(preCut) -> post-cut frame:
				{
					gpu.ResetMadState();
					Assert::IsTrue(gpu.Submit(be->context.Get(), reuseCfg, gpuLowIn, 70)); // In-flight pre-cut MAD slot!

					GpuResidualInput cutIn = gpuHeavyIn;
					cutIn.sceneDiscontinuity = true;
					Assert::IsFalse(gpu.Submit(be->context.Get(), reuseCfg, cutIn, 71));

					GpuReadbackResult rbPreCutDrain;
					Assert::IsTrue(gpu.Collect(be->context.Get(), true, rbPreCutDrain));
					Assert::AreEqual(static_cast<uint64_t>(70), rbPreCutDrain.frameIndex);

					GpuReadbackResult rbPostAsyncCut;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuHeavyIn, rbPostAsyncCut, 72));
					Assert::IsFalse(rbPostAsyncCut.madReusedFromPrev,
						L"M5-AUD-H1b: Draining in-flight pre-cut MAD slot after sceneDiscontinuity must not resurrect stale pre-cut MAD");
					Assert::IsFalse(rbPostAsyncCut.clutterOverflow,
						L"M5-AUD-H1b: Post-cut heavy-grain frame must not overflow after draining pre-cut slot");
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M5RedTeamCachedP8GuardInvalidationAndLosslessFilterBitExactParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M5RedTeamCachedP8GuardInvalidationAndLosslessFilterBitExactParity)
		{
			using namespace FastObjects;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available);
			const auto backends = ActiveBackends(rig);

			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				FastObjectGpuUploader uploader;
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));

				// -----------------------------------------------------------------
				// Part A: In-Place P8 Player Guard Mask Mutation at Identical Dims & Pointer Address
				// -----------------------------------------------------------------
				{
					const int hw = 960, hh = 540;
					const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
					const int gw = 120, gh = 68;
					const size_t gn = static_cast<size_t>(gw) * static_cast<size_t>(gh);

					std::vector<float> bg(n, 0.26f);
					std::vector<float> cur1 = bg;
					std::vector<float> cur2 = bg;
					std::vector<uint8_t> labels(gn, static_cast<uint8_t>(CameraModel::Label::Camera));
					std::vector<uint8_t> excluded(gn, 0u);
					std::vector<float> water(gn, 0.0f);

					// Frame 1: Large 2x2-block player at guard [30..31] x [20..21] (half-res [240..256) x [160..176))
					//          + ball far away at half-res [448..452) x [248..252) -> src (900, 500):
					for (int by = 20; by <= 21; ++by)
						for (int bx = 30; bx <= 31; ++bx)
							labels[static_cast<size_t>(by) * gw + bx] = static_cast<uint8_t>(CameraModel::Label::Object);
					for (int y = 162; y < 174; ++y)
						for (int x = 242; x < 254; ++x)
							cur1[static_cast<size_t>(y) * hw + x] = 0.88f;
					for (int y = 248; y < 252; ++y)
						for (int x = 448; x < 452; ++x)
							cur1[static_cast<size_t>(y) * hw + x] = 0.94f;

					Config cfg;
					cfg.enabled = true;
					cfg.enableChromaResidual = false;

					ResidualInput in1;
					in1.lumaPrev = bg.data(); in1.lumaCur = cur1.data(); in1.lumaNext = bg.data();
					in1.width = hw; in1.height = hh; in1.sourceScale = 2.0f;
					in1.camPrevToCur = IdentityHomography();
					in1.camCurToNext = IdentityHomography();
					in1.camPrevUsable = true; in1.camNextUsable = true;
					in1.uniformGrainSigma = 0.005;
					in1.blockLabels = labels.data();
					in1.blockExcluded = excluded.data();
					in1.waterProb = water.data();
					in1.guardGridW = gw; in1.guardGridH = gh; in1.guardBlockSrcPx = 16.0;

					std::vector<uint32_t> staleFrame1Guard;
					BuildGpuGuardGrid(in1, cfg.maxMinorAxisFrac, staleFrame1Guard);

					ResidualWorkspace sharedWs;
					GpuResidualInput gpuIn1;
					Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, in1, gpuIn1, &why));
					GpuReadbackResult rb1;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuIn1, rb1, 600));
					ResidualOutput out1;
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, in1, rb1, sharedWs, out1));
					Assert::IsTrue(sharedWs.cachedGuardValid, L"Frame 1 must populate sharedWs.cachedGuardGrid");
					Assert::AreEqual(1u, out1.blobCount);
					Assert::AreEqual(900.0f, out1.blobs[0].cx, 0.1f);

					// Frame 2: Mutate `labels` IN-PLACE at the EXACT SAME pointer address & dimensions!
					// Player moves to [60..61] x [35..36], and ball moves INTO old player cell [30..31] x [20..21] -> src (496, 336)!
					std::fill(labels.begin(), labels.end(), static_cast<uint8_t>(CameraModel::Label::Camera));
					for (int by = 35; by <= 36; ++by)
						for (int bx = 60; bx <= 61; ++bx)
							labels[static_cast<size_t>(by) * gw + bx] = static_cast<uint8_t>(CameraModel::Label::Object);
					for (int y = 282; y < 294; ++y)
						for (int x = 482; x < 494; ++x)
							cur2[static_cast<size_t>(y) * hw + x] = 0.88f; // New player silhouette
					for (int y = 166; y < 170; ++y)
						for (int x = 246; x < 250; ++x)
							cur2[static_cast<size_t>(y) * hw + x] = 0.95f; // Ball inside old player region!

					ResidualInput in2 = in1;
					in2.lumaCur = cur2.data();
					Assert::IsTrue(in2.blockLabels == in1.blockLabels,
						L"In-place mutation must reuse identical blockLabels pointer address to stress content memcmp");

					GpuResidualInput gpuIn2;
					Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, in2, gpuIn2, &why));
					GpuReadbackResult rb2;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuIn2, rb2, 601));
					Assert::IsTrue(rb2.totalActiveCells >= 1u);

					// Mandatory Negative Control: Stale un-invalidated Frame 1 guard grid suppresses the ball completely!
					{
						ResidualInput staleGuardIn = in2;
						staleGuardIn.prebuiltGuardGrid = staleFrame1Guard.data();
						ResidualWorkspace staleWs;
						ResidualOutput staleOut;
						Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, staleGuardIn, rb2, staleWs, staleOut));
						Assert::AreEqual(0u, staleOut.blobCount,
							L"Negative control: stale un-invalidated Frame 1 P8 guard mask leaks exclusion onto Frame 2's ball");
					}

					// Protected Cached Workspace Path: sharedWs invalidates cleanly and matches fresh uncached ws bit-for-bit!
					ResidualOutput cachedOut2, uncachedOut2, refCpuOut2;
					ResidualWorkspace freshUncachedWs, refCpuWs;
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, in2, rb2, sharedWs, cachedOut2));
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, in2, rb2, freshUncachedWs, uncachedOut2));
					Assert::IsTrue(DetectFastObjectBlobs(cfg, in2, refCpuWs, refCpuOut2));

					Assert::AreEqual(1u, cachedOut2.blobCount,
						L"Cached P8 guard grid must invalidate on in-place mask mutation and detect ball in vacated cell");
					Assert::AreEqual(uncachedOut2.blobCount, cachedOut2.blobCount);
					Assert::AreEqual(uncachedOut2.blobs[0].cx, cachedOut2.blobs[0].cx, 0.0f,
						L"Bit-exact 0.0000 px cx parity vs uncached guard grid");
					Assert::AreEqual(uncachedOut2.blobs[0].cy, cachedOut2.blobs[0].cy, 0.0f,
						L"Bit-exact 0.0000 px cy parity vs uncached guard grid");
					Assert::AreEqual(uncachedOut2.blobs[0].areaHalfPx, cachedOut2.blobs[0].areaHalfPx, 0.0f);
					Assert::AreEqual(refCpuOut2.blobs[0].cx, cachedOut2.blobs[0].cx, 1e-4f);
					Assert::AreEqual(refCpuOut2.blobs[0].cy, cachedOut2.blobs[0].cy, 1e-4f);

					// Frame 3: In-place waterProb mutation (>= 0.5) over (496, 336) invalidates cache and suppresses water glint!
					water[20u * gw + 31u] = 0.85f;
					water[21u * gw + 31u] = 0.85f;
					water[20u * gw + 30u] = 0.85f;
					water[21u * gw + 30u] = 0.85f;
					GpuResidualInput gpuIn3;
					Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, in2, gpuIn3, &why));
					GpuReadbackResult rb3;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuIn3, rb3, 602));
					ResidualOutput cachedOut3;
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, in2, rb3, sharedWs, cachedOut3));
					Assert::AreEqual(0u, cachedOut3.blobCount,
						L"In-place CE-WATER waterProb mutation must invalidate cachedGuardGrid and exclude water block");
				}

				// -----------------------------------------------------------------
				// Part B: Lossless 2-Stage FP32 Pixel Filter Parity Across Subpixel Pan,
				//         Integer Pan, 4:2:0 Chroma, Diluted Streak, and Odd Dimensions
				// -----------------------------------------------------------------
				auto runFilterParityCase = [&](
					int w, int h, int cw, int ch, double panDxSrc, double panDySrc, bool dilutedStreak, uint64_t fidx)
				{
					const double scale = 2.0;
					const size_t nY = static_cast<size_t>(w) * static_cast<size_t>(h);
					const size_t nC = static_cast<size_t>(cw) * static_cast<size_t>(ch);
					const double cScaleX = scale * static_cast<double>(w) / static_cast<double>(cw);
					const double cScaleY = scale * static_cast<double>(h) / static_cast<double>(ch);

					std::vector<float> yP(nY), yC(nY), yN(nY);
					std::vector<float> cbP(nC), cbC(nC), cbN(nC);
					std::vector<float> crP(nC), crC(nC), crN(nC);

					auto evalBgY = [&](double wx, double wy) -> float
					{
						return static_cast<float>(0.30 + 0.05 * std::sin(wx * 0.09) * std::cos(wy * 0.08));
					};
					auto evalBgC = [&](double wx, double wy, float& ocb, float& ocr)
					{
						ocb = static_cast<float>(-0.07 + 0.02 * std::sin(wx * 0.06));
						ocr = static_cast<float>(0.05 + 0.02 * std::cos(wy * 0.06));
					};

					for (int hy = 0; hy < h; ++hy)
					{
						const double sy = (static_cast<double>(hy) + 0.5) * scale;
						for (int hx = 0; hx < w; ++hx)
						{
							const double sx = (static_cast<double>(hx) + 0.5) * scale;
							const size_t idx = static_cast<size_t>(hy) * static_cast<size_t>(w) + static_cast<size_t>(hx);
							yP[idx] = evalBgY(sx - panDxSrc, sy - panDySrc);
							yC[idx] = evalBgY(sx, sy);
							yN[idx] = evalBgY(sx + panDxSrc, sy + panDySrc);
						}
					}
					for (int chy = 0; chy < ch; ++chy)
					{
						const double csy = (static_cast<double>(chy) + 0.5) * cScaleY;
						for (int chx = 0; chx < cw; ++chx)
						{
							const double csx = (static_cast<double>(chx) + 0.5) * cScaleX;
							const size_t cidx = static_cast<size_t>(chy) * static_cast<size_t>(cw) + static_cast<size_t>(chx);
							evalBgC(csx - panDxSrc, csy - panDySrc, cbP[cidx], crP[cidx]);
							evalBgC(csx, csy, cbC[cidx], crC[cidx]);
							evalBgC(csx + panDxSrc, csy + panDySrc, cbN[cidx], crN[cidx]);
						}
					}

					const int cx0 = (w / 2) & ~3;
					const int cy0 = (h / 2) & ~3;
					if (dilutedStreak)
					{
						// Pure matched-filter diluted streak cell: 16 pixels at ~1.6 sigma (maxAbsZ < 4.0, zCell ~ 6.4 >= 4.0)
						for (int dy = 0; dy < 4; ++dy)
							for (int dx = 0; dx < 4; ++dx)
								yC[static_cast<size_t>(cy0 + dy) * static_cast<size_t>(w) + static_cast<size_t>(cx0 + dx)] += 0.024f;
					}
					else
					{
						// Bright colored seed core + 1-cell halo grow tail to exercise both active & halo populateCell!
						for (int dy = 0; dy < 3; ++dy)
							for (int dx = 0; dx < 6; ++dx)
								yC[static_cast<size_t>(cy0 + dy) * static_cast<size_t>(w) + static_cast<size_t>(cx0 + dx)] += (dx < 3) ? 0.45f : 0.055f;
						const int ccx = static_cast<int>(((cx0 + 1.5) * scale) / cScaleX);
						const int ccy = static_cast<int>(((cy0 + 1.5) * scale) / cScaleY);
						if (ccx >= 0 && ccx + 1 < cw && ccy >= 0 && ccy + 1 < ch)
						{
							cbC[static_cast<size_t>(ccy) * static_cast<size_t>(cw) + static_cast<size_t>(ccx)] -= 0.18f;
							crC[static_cast<size_t>(ccy) * static_cast<size_t>(cw) + static_cast<size_t>(ccx)] += 0.16f;
						}
					}

					Config cfg;
					cfg.enabled = true;
					cfg.enableChromaResidual = true;

					ResidualInput in;
					in.lumaPrev = yP.data(); in.lumaCur = yC.data(); in.lumaNext = yN.data();
					in.cbPrev = cbP.data();  in.cbCur = cbC.data();  in.cbNext = cbN.data();
					in.crPrev = crP.data();  in.crCur = crC.data();  in.crNext = crN.data();
					in.width = w; in.height = h;
					in.chromaWidth = cw; in.chromaHeight = ch;
					in.sourceScale = static_cast<float>(scale);
					in.camPrevToCur = FastObjectSynth::MakePanZoomHomography(panDxSrc, panDySrc, 1.0);
					in.camCurToNext = FastObjectSynth::MakePanZoomHomography(panDxSrc, panDySrc, 1.0);
					in.camPrevUsable = true; in.camNextUsable = true;
					in.camSigmaPx = 0.20;
					in.uniformGrainSigma = 0.010;
					in.uniformChromaGrainSigma = 0.010;

					ResidualWorkspace cpuRefWs, gpuSparseWs1, gpuSparseWs2;
					ResidualOutput cpuRefOut, gpuOut1, gpuOut2;
					Assert::IsTrue(DetectFastObjectBlobs(cfg, in, cpuRefWs, cpuRefOut));
					Assert::AreEqual(1u, cpuRefOut.blobCount);

					GpuResidualInput gpuIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, in, gpuIn, &why));
					GpuReadbackResult rb;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuIn, rb, fidx));
					Assert::AreEqual(cpuRefOut.activeCells, rb.totalActiveCells);

					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, in, rb, gpuSparseWs1, gpuOut1));
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, in, rb, gpuSparseWs2, gpuOut2));
					Assert::AreEqual(1u, gpuOut1.blobCount);
					// Cached repeat run vs fresh workspace: exact 0.0000f bit-identical centroid/area!
					Assert::AreEqual(gpuOut2.blobs[0].cx, gpuOut1.blobs[0].cx, 0.0f);
					Assert::AreEqual(gpuOut2.blobs[0].cy, gpuOut1.blobs[0].cy, 0.0f);
					Assert::AreEqual(gpuOut2.blobs[0].areaHalfPx, gpuOut1.blobs[0].areaHalfPx, 0.0f);
					// Lossless 2-stage FP32 filter vs unfiltered full-frame CPU reference: <= 0.001 px centroid diff!
					const double refDiff = std::hypot(cpuRefOut.blobs[0].cx - gpuOut1.blobs[0].cx,
						cpuRefOut.blobs[0].cy - gpuOut1.blobs[0].cy);
					Assert::IsTrue(refDiff <= 0.001,
						L"Lossless 2-stage pixel filter centroid must match unfiltered reference within <= 0.001 px");
					Assert::AreEqual(cpuRefOut.blobs[0].areaHalfPx, gpuOut1.blobs[0].areaHalfPx, 0.001f);
				};

				// 1) Subpixel pan + 4:2:0 chroma + halo grow tail
				runFilterParityCase(480, 270, 240, 135, 5.35, -1.70, false, 610);
				// 2) Exact integer pan (+4.0, -2.0 src px -> exactInt fast path) + 4:2:0 chroma
				runFilterParityCase(480, 270, 240, 135, 4.00, -2.00, false, 611);
				// 3) Pure matched-filter diluted streak cell (upperStreakTrig == true)
				runFilterParityCase(480, 270, 240, 135, 3.25, 1.15, true, 612);
				// 4) Odd non-multiple-of-4 dimensions (483x271 luma, 241x135 subsampled chroma)
				runFilterParityCase(483, 271, 241, 135, 4.60, -1.30, false, 613);
			}
		}

		// =====================================================================
		// Milestone 6 Independent Carbon High Synthetic Red-Team Test Suite
		// =====================================================================

		BEGIN_TEST_METHOD_ATTRIBUTE(M6RedTeamSteadyMadSpikeAutoInvalidatesInOneFrameAndKeyTracksFadeAndRect)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M6RedTeamSteadyMadSpikeAutoInvalidatesInOneFrameAndKeyTracksFadeAndRect)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"WARP CS 5.0 backend must be available");
			const auto backends = ActiveBackends(rig);

			struct SynthNoiseTriplet
			{
				int w = 0, h = 0;
				std::vector<float> yP, yC, yN;

				void Build(int lumaW, int lumaH, double grainSig, bool gaussianGrain, float ballDeltaY, uint64_t seed)
				{
					w = lumaW;
					h = lumaH;
					const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
					yP.resize(n);
					yC.resize(n);
					yN.resize(n);

					DetRng rng(seed);
					const double kUnitVarUniformScale = std::sqrt(12.0);
					auto sampleNoise = [&]() -> double
					{
						return gaussianGrain ? rng.Normal01() : ((rng.Uniform01() - 0.5) * kUnitVarUniformScale);
					};
					for (size_t i = 0; i < n; ++i)
					{
						yP[i] = static_cast<float>(0.22 + sampleNoise() * grainSig);
						yC[i] = static_cast<float>(0.22 + sampleNoise() * grainSig);
						yN[i] = static_cast<float>(0.22 + sampleNoise() * grainSig);
					}
					if (ballDeltaY > 0.0f)
					{
						// Compact 2x2 half-res ball inside a single 4x4 cell [120, 67] -> (480..481, 268..269).
						for (int dy = 0; dy < 2; ++dy)
							for (int dx = 0; dx < 2; ++dx)
								yC[static_cast<size_t>(268 + dy) * static_cast<size_t>(w) + static_cast<size_t>(480 + dx)] = 0.22f + ballDeltaY;
					}
				}

				ResidualInput ToInput() const
				{
					ResidualInput in;
					in.dtFromPrevSec = 1.0 / 60.0;   // audit M4: the steady-MAD refresh needs the measured duration (60p synthetic)
					in.lumaPrev = yP.data();
					in.lumaCur = yC.data();
					in.lumaNext = yN.data();
					in.width = w;
					in.height = h;
					in.sourceScale = 2.0f;
					in.camPrevToCur = IdentityHomography();
					in.camCurToNext = IdentityHomography();
					in.camPrevUsable = true;
					in.camNextUsable = true;
					in.uniformGrainSigma = -1.0; // Trigger GPU Camera-block MAD
					return in;
				}
			};

			SynthNoiseTriplet quietLow, ballLow, subOverflowSpike, heavyOverflowSpike, modContrastBallLow;
			quietLow.Build(960, 540, 0.004, false, 0.0f, 20261127601ull);
			ballLow.Build(960, 540, 0.004, false, 0.72f, 20261127602ull);
			// Sub-overflow unflagged Gaussian noise burst: produces ~60..140 active cells under ballLow's 0.004 MAD (> 8 and > 2x, < 256!)
			subOverflowSpike.Build(960, 540, 0.0052, true, 0.72f, 20261127603ull);
			// Overflowing unflagged 6.5x grain jump:
			heavyOverflowSpike.Build(960, 540, 0.026, false, 0.72f, 20261127604ull);
			// Moderate-contrast 2x2 ball (DeltaY = +0.050): ~8.3 sigma on true 0.004 grain (strictly tighter detection bar),
			// ~1.79 sigma/px (zQ = 3.57 < 4.235 Det-M1 2x2 matched-filter threshold) under lagged 1/2-EMA heavy grain!
			modContrastBallLow.Build(960, 540, 0.004, false, 0.050f, 20261127605ull);

			const ResidualInput inQuietLow = quietLow.ToInput();
			const ResidualInput inBallLow = ballLow.ToInput();
			const ResidualInput inSubSpike = subOverflowSpike.ToInput();
			const ResidualInput inHeavySpike = heavyOverflowSpike.ToInput();
			const ResidualInput inModBallLow = modContrastBallLow.ToInput();

			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				FastObjectGpuUploader upQuiet, upBallLow, upSubSpike, upHeavy, upModBall;
				Assert::IsTrue(upQuiet.Init(be->device.Get(), &why));
				Assert::IsTrue(upBallLow.Init(be->device.Get(), &why));
				Assert::IsTrue(upSubSpike.Init(be->device.Get(), &why));
				Assert::IsTrue(upHeavy.Init(be->device.Get(), &why));
				Assert::IsTrue(upModBall.Init(be->device.Get(), &why));

				Config reuseCfg;
				reuseCfg.enabled = true;
				reuseCfg.enableChromaResidual = false;
				reuseCfg.enableSteadyMadReuse = true;

				GpuResidualInput gpuQuiet, gpuBallLow, gpuSubSpike, gpuHeavy, gpuModBall;
				Assert::IsTrue(upQuiet.Upload(be->context.Get(), reuseCfg, inQuietLow, gpuQuiet, &why));
				Assert::IsTrue(upBallLow.Upload(be->context.Get(), reuseCfg, inBallLow, gpuBallLow, &why));
				Assert::IsTrue(upSubSpike.Upload(be->context.Get(), reuseCfg, inSubSpike, gpuSubSpike, &why));
				Assert::IsTrue(upHeavy.Upload(be->context.Get(), reuseCfg, inHeavySpike, gpuHeavy, &why));
				Assert::IsTrue(upModBall.Upload(be->context.Get(), reuseCfg, inModBallLow, gpuModBall, &why));
				ResidualWorkspace gpuWs;

				// -----------------------------------------------------------------
				// 1A. Quiet-Floor Protection (<= 8 cells): a single ball entering a 0-cell quiet scene
				//     (0 -> 1 active cell, <= 2 * kCellSizeHalfPx = 8) MUST NOT falsely invalidate steady MAD!
				// -----------------------------------------------------------------
				{
					gpu.ResetMadState();
					GpuReadbackResult rb90, rb91, rb92;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuQuiet, rb90, 90));
					Assert::IsFalse(rb90.madReusedFromPrev);
					Assert::AreEqual(0u, rb90.totalActiveCells);

					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuBallLow, rb91, 91));
					Assert::IsTrue(rb91.madReusedFromPrev);
					Assert::IsTrue(rb91.totalActiveCells >= 1u && rb91.totalActiveCells <= 8u);

					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuBallLow, rb92, 92));
					Assert::IsTrue(rb92.madReusedFromPrev,
						L"M6-1 quiet-floor guard: <= 8 active cells from a single entering ball must keep steady MAD warm");
				}

				// -----------------------------------------------------------------
				// 1B. Sub-Overflow > 2x Active-Cell Spike (> 8 cells, < 256 cap) Auto-Invalidates in 1 Frame:
				// -----------------------------------------------------------------
				{
					gpu.ResetMadState();
					GpuReadbackResult rb100, rb101, rb102;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuBallLow, rb100, 100));
					Assert::IsFalse(rb100.madReusedFromPrev);
					Assert::AreEqual(1u, rb100.totalActiveCells);

					// Frame 101: unflagged moderate noise spike (> 8 cells and > 2 * 1, without clutterOverflow):
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSubSpike, rb101, 101));
					Assert::IsTrue(rb101.madReusedFromPrev);
					Assert::IsFalse(rb101.clutterOverflow, L"Sub-overflow spike must stay below maxActiveCells");
					Assert::IsTrue(rb101.totalActiveCells > 8u && rb101.totalActiveCells > 2u * rb100.totalActiveCells,
						L"Sub-overflow spike must exceed both 8-cell floor and 2x prior active cells");

					// Mandatory Same-Input Negative Control (pre-M6 stale MAD without spike reset):
					// Keeping frame 100's stale noise floor across frames 102..105 continues producing the elevated cell spike!
					{
						const double sigmaQ = reuseCfg.QuantizationSigma();
						const double staleVar = static_cast<double>(rb100.noiseSigmaEst) * static_cast<double>(rb100.noiseSigmaEst);
						GpuResidualInput pinnedStaleIn = gpuSubSpike;
						pinnedStaleIn.uniformGrainSigma = std::sqrt(std::fmax(0.0, 0.5 * (staleVar - 2.0 * sigmaQ * sigmaQ)));
						Config noReuseCfg = reuseCfg;
						noReuseCfg.enableSteadyMadReuse = false;
						GpuReadbackResult rbStaleCtrl;
						Assert::IsTrue(gpu.RunSync(be->context.Get(), noReuseCfg, pinnedStaleIn, rbStaleCtrl, 1010));
						Assert::AreEqual(rb101.totalActiveCells, rbStaleCtrl.totalActiveCells,
							L"Negative control: without M6-1 spike invalidation, stale MAD keeps elevated false active cells on t+1");
					}

					// Frame 102 (t+1): M6-1 immediately refreshes GPU MAD in 1 frame!
					const uint32_t reuseBefore102 = gpu.MadReuseCount();
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuSubSpike, rb102, 102));
					Assert::IsFalse(rb102.madReusedFromPrev,
						L"M6-1: > 2x active-cell spike (> 8 cells) must auto-invalidate madWarm so frame t+1 immediately refreshes MAD");
					Assert::AreEqual(reuseBefore102, gpu.MadReuseCount(),
						L"M6-1: refreshed frame t+1 must not increment MadReuseCount()");
					Assert::IsTrue(rb102.totalActiveCells * 3u < rb101.totalActiveCells,
						L"Refreshed MAD on t+1 must immediately suppress false noise cells");
					ResidualOutput subRecOut;
					Assert::IsTrue(ExtractBlobsFromGpuCells(reuseCfg, inSubSpike, rb102, gpuWs, subRecOut));
					Assert::AreEqual(1u, subRecOut.blobCount);
				}

				// -----------------------------------------------------------------
				// 1C. Overflowing Unflagged 6.5x Grain Spike Recovers in EXACTLY 1 Frame (vs <= 6 old lag):
				// -----------------------------------------------------------------
				{
					gpu.ResetMadState();
					GpuReadbackResult rb110, rb111, rb112, rb113;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuBallLow, rb110, 110));
					Assert::IsFalse(rb110.madReusedFromPrev);

					// Frame 111: reuses low-grain MAD and overflows (proving hazard is real):
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuHeavy, rb111, 111));
					Assert::IsTrue(rb111.madReusedFromPrev);
					Assert::IsTrue(rb111.clutterOverflow);
					Assert::IsTrue((rb111.abstainReason & AbstainReason::ClutterOverflow) != 0u);

					// Mandatory Same-Input Negative Control: stale low-grain MAD without M6-1 stays in ClutterOverflow on frame 112!
					{
						const double sigmaQ = reuseCfg.QuantizationSigma();
						const double staleVar = static_cast<double>(rb110.noiseSigmaEst) * static_cast<double>(rb110.noiseSigmaEst);
						GpuResidualInput staleHeavyIn = gpuHeavy;
						staleHeavyIn.uniformGrainSigma = std::sqrt(std::fmax(0.0, 0.5 * (staleVar - 2.0 * sigmaQ * sigmaQ)));
						Config noReuseCfg = reuseCfg;
						noReuseCfg.enableSteadyMadReuse = false;
						GpuReadbackResult rbStaleOverflow;
						Assert::IsTrue(gpu.RunSync(be->context.Get(), noReuseCfg, staleHeavyIn, rbStaleOverflow, 1110));
						Assert::IsTrue(rbStaleOverflow.clutterOverflow,
							L"Negative control: un-invalidated stale MAD remains stuck in ClutterOverflow across subsequent frames");
					}

					// Frame 112 (exact 1-frame recovery, cutting old 5-frame lag to 1 frame!):
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuHeavy, rb112, 112));
					Assert::IsFalse(rb112.madReusedFromPrev,
						L"M6-1: ClutterOverflow during steady MAD reuse must force immediate fresh MAD on frame t+1");
					Assert::IsFalse(rb112.clutterOverflow,
						L"M6-1: frame t+1 must recover cleanly from ClutterOverflow in 1 frame");
					ResidualOutput heavyRecOut;
					Assert::IsTrue(ExtractBlobsFromGpuCells(reuseCfg, inHeavySpike, rb112, gpuWs, heavyRecOut));
					Assert::AreEqual(1u, heavyRecOut.blobCount);

					// Frame 113: steady heavy-grain stream resumes MAD reuse cleanly!
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuHeavy, rb113, 113));
					Assert::IsTrue(rb113.madReusedFromPrev);
					Assert::IsFalse(rb113.clutterOverflow);
				}

				// -----------------------------------------------------------------
				// 2. Tightened Steady-MAD Cache Key (M5-AUD-L1 / M6-3):
				//    Continuous fadeGainPrev/fadeOffsetPrev ramp, active-picture Rect crop,
				//    quantizationStepOverride (sigmaQ), and out-of-order async Submit monotonicity!
				// -----------------------------------------------------------------
				{
					gpu.ResetMadState();
					GpuResidualInput fadeIn = gpuBallLow;
					fadeIn.fadePrev = true;
					fadeIn.fadeGainPrev = 0.92;
					fadeIn.fadeOffsetPrev = 0.01;

					GpuReadbackResult rbF0, rbF1, rbF2, rbF3, rbF4;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, fadeIn, rbF0, 120));
					Assert::IsFalse(rbF0.madReusedFromPrev);
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, fadeIn, rbF1, 121));
					Assert::IsTrue(rbF1.madReusedFromPrev, L"Identical fadePrev gain/offset must reuse steady MAD");

					fadeIn.fadeGainPrev = 0.84; // Continuous fade ramp mutates gain while fadePrev stays true!
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, fadeIn, rbF2, 122));
					Assert::IsFalse(rbF2.madReusedFromPrev, L"fadeGainPrev mutation during active fade must invalidate steady MAD");
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, fadeIn, rbF3, 123));
					Assert::IsTrue(rbF3.madReusedFromPrev);

					fadeIn.fadeOffsetPrev = 0.035; // Mutate fade offset while fadePrev & gain stay constant!
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, fadeIn, rbF4, 124));
					Assert::IsFalse(rbF4.madReusedFromPrev, L"fadeOffsetPrev mutation during active fade must invalidate steady MAD");

					// Active-picture CameraModel::Rect mutation (16:9 full -> 2.39:1 letterbox crop):
					GpuReadbackResult rbPicSteady, rbPicCrop, rbPicCropReuse;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuBallLow, rbPicSteady, 125));
					Assert::IsFalse(rbPicSteady.madReusedFromPrev); // fadePrev true -> false transition
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuBallLow, rbPicSteady, 126));
					Assert::IsTrue(rbPicSteady.madReusedFromPrev);

					GpuResidualInput cropIn = gpuBallLow;
					cropIn.picture.left = 0;
					cropIn.picture.top = 138;
					cropIn.picture.right = 1920;
					cropIn.picture.bottom = 942;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, cropIn, rbPicCrop, 127));
					Assert::IsFalse(rbPicCrop.madReusedFromPrev, L"Active-picture Rect mutation must immediately invalidate steady MAD");
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, cropIn, rbPicCropReuse, 128));
					Assert::IsTrue(rbPicCropReuse.madReusedFromPrev);

					// Quantization step override mutation at identical lumaBitDepth = 10:
					Config qOverrideCfg = reuseCfg;
					qOverrideCfg.quantizationStepOverride = 0.004;
					GpuReadbackResult rbQuant;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), qOverrideCfg, cropIn, rbQuant, 129));
					Assert::IsFalse(rbQuant.madReusedFromPrev, L"sigmaQ change at same lumaBitDepth must invalidate steady MAD");

					// Async out-of-order Submit(132) then Submit(131) before Collect (monotonicSubmit key):
					GpuReadbackResult rbWarmAsync, rbAsync132, rbAsync131;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuBallLow, rbWarmAsync, 130));
					Assert::IsTrue(gpu.Submit(be->context.Get(), reuseCfg, gpuBallLow, 132));
					Assert::IsTrue(gpu.Submit(be->context.Get(), reuseCfg, gpuBallLow, 131));
					Assert::IsTrue(gpu.Collect(be->context.Get(), true, rbAsync132));
					Assert::IsTrue(gpu.Collect(be->context.Get(), true, rbAsync131));
					Assert::IsTrue(rbAsync132.madReusedFromPrev);
					Assert::IsFalse(rbAsync131.madReusedFromPrev,
						L"Out-of-order pipelined Submit(132) -> Submit(131) must reject reuse on non-monotonic Submit");
				}

				// -----------------------------------------------------------------
				// 3. M5-AUD-M1: FastObjectGpuUploader::Upload clears guardScratch on wantGuard: true -> false
				// -----------------------------------------------------------------
				{
					const int gw = 120, gh = 68;
					const size_t gn = static_cast<size_t>(gw) * static_cast<size_t>(gh);
					std::vector<uint8_t> labels(gn, static_cast<uint8_t>(CameraModel::Label::Camera));
					// Large 2x2-block player covering ball cell (480..481, 268..269) -> src (962, 538) -> guard block (60, 33):
					for (int by = 33; by <= 34; ++by)
						for (int bx = 60; bx <= 61; ++bx)
							labels[static_cast<size_t>(by) * gw + bx] = static_cast<uint8_t>(CameraModel::Label::Object);

					ResidualInput guardedIn = inBallLow;
					guardedIn.blockLabels = labels.data();
					guardedIn.guardGridW = gw;
					guardedIn.guardGridH = gh;
					guardedIn.guardBlockSrcPx = 16.0;

					FastObjectGpuUploader guardUploader;
					Assert::IsTrue(guardUploader.Init(be->device.Get(), &why));
					GpuResidualInput gpuGuarded;
					Assert::IsTrue(guardUploader.Upload(be->context.Get(), reuseCfg, guardedIn, gpuGuarded, &why));
					Assert::IsNotNull(guardUploader.LastGuardGrid());
					Assert::AreEqual(gn, guardUploader.LastGuardGridSize());
					const std::vector<uint32_t> staleGuardCopy(
						guardUploader.LastGuardGrid(), guardUploader.LastGuardGrid() + guardUploader.LastGuardGridSize());

					// Transition wantGuard: true -> false while keeping guardGridW/H populated on cpuIn!
					ResidualInput unguardedIn = inBallLow;
					unguardedIn.blockLabels = nullptr;
					unguardedIn.guardGridW = gw;
					unguardedIn.guardGridH = gh;
					unguardedIn.guardBlockSrcPx = 16.0;

					GpuResidualInput gpuUnguarded;
					Assert::IsTrue(guardUploader.Upload(be->context.Get(), reuseCfg, unguardedIn, gpuUnguarded, &why));
					Assert::IsNull(guardUploader.LastGuardGrid(),
						L"M5-AUD-M1: LastGuardGrid() must return nullptr after wantGuard transitions true -> false");
					Assert::AreEqual(static_cast<size_t>(0u), guardUploader.LastGuardGridSize(),
						L"M5-AUD-M1: guardScratch must clear to size 0 on !wantGuard");

					GpuReadbackResult rbUnguarded;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuUnguarded, rbUnguarded, 150));

					// Mandatory Same-Input Negative Control: un-cleared stale guardScratch suppresses the ball!
					{
						ResidualInput stalePrebuiltIn = unguardedIn;
						stalePrebuiltIn.prebuiltGuardGrid = staleGuardCopy.data();
						ResidualWorkspace staleWs;
						ResidualOutput staleOut;
						Assert::IsTrue(ExtractBlobsFromGpuCells(reuseCfg, stalePrebuiltIn, rbUnguarded, staleWs, staleOut));
						Assert::AreEqual(0u, staleOut.blobCount,
							L"Negative control: un-cleared stale LastGuardGrid() masks out Frame 2's ball");
					}

					unguardedIn.prebuiltGuardGrid = guardUploader.LastGuardGrid();
					ResidualWorkspace cleanWs;
					ResidualOutput cleanOut;
					Assert::IsTrue(ExtractBlobsFromGpuCells(reuseCfg, unguardedIn, rbUnguarded, cleanWs, cleanOut));
					Assert::AreEqual(1u, cleanOut.blobCount,
						L"M5-AUD-M1: cleared LastGuardGrid() must detect Frame 2's ball cleanly");
				}

				// -----------------------------------------------------------------
				// 4. M5-AUD-M2: Stationary [0.25x, 4.0x] Variance EMA Gate Snaps Immediately on Large Noise Steps
				// -----------------------------------------------------------------
				{
					gpu.ResetMadState();
					GpuReadbackResult rbLow0;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuBallLow, rbLow0, 160));
					for (uint64_t step = 1; step <= static_cast<uint64_t>(kWindowAheadMax); ++step)
					{
						GpuReadbackResult rbTmp;
						Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuBallLow, rbTmp, 160 + step));
						Assert::IsTrue(rbTmp.madReusedFromPrev);
					}

					// Cadence refresh frame 167 (sameStream == true): upward 6.5x grain step (> 4.0x variance) must SNAP!
					GpuReadbackResult rbUpRefresh, rbUpReuse;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuHeavy, rbUpRefresh, 167));
					Assert::IsFalse(rbUpRefresh.madReusedFromPrev);
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuHeavy, rbUpReuse, 168));
					Assert::IsTrue(rbUpReuse.madReusedFromPrev);
					Assert::AreEqual(rbUpRefresh.noiseSigmaEst, rbUpReuse.noiseSigmaEst, 1e-6f,
						L"M5-AUD-M2 upward step: > 4x variance jump must snap cached MAD immediately without 1/2 EMA lag");

					// Advance to next cadence refresh (frame 174) and test downward 6.5x grain drop (< 0.25x variance) onto modContrastBallLow!
					for (uint64_t f = 169; f <= 173; ++f)
					{
						GpuReadbackResult rbTmp;
						Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuHeavy, rbTmp, f));
						Assert::IsTrue(rbTmp.madReusedFromPrev);
					}
					GpuReadbackResult rbDownRefresh, rbDownReuse;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuModBall, rbDownRefresh, 174));
					Assert::IsFalse(rbDownRefresh.madReusedFromPrev);
					Assert::IsTrue(gpu.RunSync(be->context.Get(), reuseCfg, gpuModBall, rbDownReuse, 175));
					Assert::IsTrue(rbDownReuse.madReusedFromPrev);
					Assert::AreEqual(rbDownRefresh.noiseSigmaEst, rbDownReuse.noiseSigmaEst, 1e-6f,
						L"M5-AUD-M2 downward step: < 0.25x variance drop must snap cached MAD immediately without 1/2 EMA lag");

					// Mandatory Same-Input Negative Control: un-snapped 1/2 variance EMA (0.5*var_heavy + 0.5*var_low)
					// inflates sigma ~4.6x and completely erases the moderate-contrast 2x2 ball on frame 175!
					{
						const double sigmaQ = reuseCfg.QuantizationSigma();
						const double vHigh = static_cast<double>(rbUpRefresh.noiseSigmaEst) * static_cast<double>(rbUpRefresh.noiseSigmaEst);
						const double vLow = static_cast<double>(rbDownRefresh.noiseSigmaEst) * static_cast<double>(rbDownRefresh.noiseSigmaEst);
						const double vLaggedEma = 0.5 * vHigh + 0.5 * vLow;
						GpuResidualInput laggedEmaIn = gpuModBall;
						laggedEmaIn.uniformGrainSigma = std::sqrt(std::fmax(0.0, 0.5 * (vLaggedEma - 2.0 * sigmaQ * sigmaQ)));
						Config noReuseCfg = reuseCfg;
						noReuseCfg.enableSteadyMadReuse = false;
						GpuReadbackResult rbLaggedCtrl;
						Assert::IsTrue(gpu.RunSync(be->context.Get(), noReuseCfg, laggedEmaIn, rbLaggedCtrl, 1750));
						Assert::AreEqual(0u, rbLaggedCtrl.totalActiveCells,
							L"Negative control: un-snapped 1/2 variance EMA after heavy-to-low noise drop erases moderate-contrast ball");
					}

					ResidualOutput snappedModOut;
					Assert::IsTrue(ExtractBlobsFromGpuCells(reuseCfg, inModBallLow, rbDownReuse, gpuWs, snappedModOut));
					Assert::AreEqual(1u, snappedModOut.blobCount,
						L"M5-AUD-M2: snapped downward MAD must preserve moderate-contrast ball on the very first reused frame");
				}

				// -----------------------------------------------------------------
				// 5. M6-3 GPU/CPU Q4 (scale = 4.0) vs P1 (scale = 2.0) (scale/2)^2 Flux & ChromaFlux Parity:
				// -----------------------------------------------------------------
				{
					auto runPyramidScaleCase = [&](int w, int h, float scaleVal, ResidualOutput& outCpu, ResidualOutput& outGpu, uint64_t fidx)
					{
						const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
						std::vector<float> bgY(n, 0.30f), curY(n, 0.30f);
						std::vector<float> bgCb(n, 0.02f), curCb(n, 0.02f);
						std::vector<float> bgCr(n, -0.02f), curCr(n, -0.02f);
						// Exact 16x16 source-pixel uniform square ball at [960, 976) x [512, 528) (divisible by both 2 and 4!):
						for (int iy = 0; iy < h; ++iy)
						{
							const double sy = (static_cast<double>(iy) + 0.5) * static_cast<double>(scaleVal);
							if (sy < 512.0 || sy >= 528.0) continue;
							for (int ix = 0; ix < w; ++ix)
							{
								const double sx = (static_cast<double>(ix) + 0.5) * static_cast<double>(scaleVal);
								if (sx >= 960.0 && sx < 976.0)
								{
									const size_t idx = static_cast<size_t>(iy) * static_cast<size_t>(w) + static_cast<size_t>(ix);
									curY[idx] = 0.70f;   // +0.40 luma contrast
									curCb[idx] = -0.14f; // -0.16 Cb contrast
									curCr[idx] = 0.10f;  // +0.12 Cr contrast -> hypot = 0.20
								}
							}
						}
						Config scCfg;
						scCfg.enabled = true;
						scCfg.enableChromaResidual = true;

						ResidualInput scIn;
						scIn.lumaPrev = bgY.data(); scIn.lumaCur = curY.data(); scIn.lumaNext = bgY.data();
						scIn.cbPrev = bgCb.data();  scIn.cbCur = curCb.data();  scIn.cbNext = bgCb.data();
						scIn.crPrev = bgCr.data();  scIn.crCur = curCr.data();  scIn.crNext = bgCr.data();
						scIn.width = w; scIn.height = h;
						scIn.sourceScale = scaleVal;
						scIn.camPrevToCur = IdentityHomography();
						scIn.camCurToNext = IdentityHomography();
						scIn.camPrevUsable = true; scIn.camNextUsable = true;
						scIn.uniformGrainSigma = 0.005;
						scIn.uniformChromaGrainSigma = 0.005;

						ResidualWorkspace cWs, gWs;
						Assert::IsTrue(DetectFastObjectBlobs(scCfg, scIn, cWs, outCpu));
						FastObjectGpuUploader scUp;
						Assert::IsTrue(scUp.Init(be->device.Get(), &why));
						GpuResidualInput gIn;
						Assert::IsTrue(scUp.Upload(be->context.Get(), scCfg, scIn, gIn, &why));
						GpuReadbackResult rb;
						Assert::IsTrue(gpu.RunSync(be->context.Get(), scCfg, gIn, rb, fidx));
						Assert::IsTrue(ExtractBlobsFromGpuCells(scCfg, scIn, rb, gWs, outGpu));
					};

					ResidualOutput p1Cpu, p1Gpu, q4Cpu, q4Gpu;
					runPyramidScaleCase(960, 540, 2.0f, p1Cpu, p1Gpu, 180);
					runPyramidScaleCase(480, 270, 4.0f, q4Cpu, q4Gpu, 181);
					Assert::AreEqual(1u, p1Gpu.blobCount);
					Assert::AreEqual(1u, q4Gpu.blobCount);
					// Exact 64 half-res px * 0.40 = 25.6 luma flux and 64 * 0.20 = 12.8 chroma flux across P1 & Q4 CPU/GPU!
					Assert::AreEqual(p1Cpu.blobs[0].flux, q4Cpu.blobs[0].flux, 1e-4f);
					Assert::AreEqual(p1Gpu.blobs[0].flux, q4Gpu.blobs[0].flux, 1e-4f);
					Assert::AreEqual(p1Cpu.blobs[0].flux, q4Gpu.blobs[0].flux, 1e-4f);
					Assert::AreEqual(p1Cpu.blobs[0].chromaFlux, q4Gpu.blobs[0].chromaFlux, 1e-4f);
				}
			}
		}

		// =====================================================================
		// Milestone 7 Independent Carbon High Synthetic Red-Team Test Suite
		// =====================================================================

		BEGIN_TEST_METHOD_ATTRIBUTE(M7RedTeamFastPanCameraFallbackRecoversWhipPanAndRejectsWaterfallGrainZoom)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M7RedTeamFastPanCameraFallbackRecoversWhipPanAndRejectsWaterfallGrainZoom)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"WARP CS 5.0 backend must be available");
			const auto backends = ActiveBackends(rig);

			// -----------------------------------------------------------------
			// 1. 58 px/f Whip-Pan With P7 Dropped (!camPrevUsable, !camNextUsable):
			//    Recovers < 0.05 px (Bidirectional & Causal), Locks Valid With kCameraFallback2Dof
			//    Across CPU & GPU (16,784 B VRAM Intact!), vs Opt-Out & Identity Negative Controls!
			// -----------------------------------------------------------------
			{
				SceneRecipe whipRec;
				whipRec.srcW = 1920;
				whipRec.srcH = 1080;
				whipRec.numFrames = 7;
				whipRec.fps = 60.0;
				whipRec.shutterFraction = 0.15;
				whipRec.surface = SurfaceKind::SoccerGrass;
				whipRec.camPanVxPxFrame = 58.0; // Exact 58.0 px/frame X whip-pan (+ -8.0 Y diagonal pan)!
				whipRec.camPanVyPxFrame = -8.0;
				whipRec.grainSigma = 0.0015;
				whipRec.seed = 20261127701ull;

				BallSpec pass;
				pass.id = 1;
				pass.expectedType = TrajectoryType::Ballistic;
				pass.radiusPx = 6.0;
				pass.x0 = 960.0;
				pass.y0 = 443.0;
				pass.vx0 = 2700.0; // +45 px/f world (-13 px/f image under +58 px/f pan -> stays centered!)
				pass.vy0 = -120.0;
				pass.ay = 2400.0;
				pass.baseY = 0.94f;
				pass.baseCb = -0.10f;
				pass.baseCr = 0.14f;
				pass.textured = true;
				whipRec.balls.push_back(pass);

				const SynthSequence whipSeq = RenderSequence(whipRec);

				Config cfg;
				cfg.enabled = true;
				cfg.enableMaskedRefine = false;
				cfg.evaluationCameraStandIn = true;   // audit H2: the 2-DOF search is an EVALUATION stand-in, opt-in only
				cfg.evaluationNoiseStandIn = true;    // shared-unit U1: these inputs carry no P10g, the MAD floor is the evaluation stand-in
				Config optOutCfg = cfg;
				optOutCfg.evaluationCameraStandIn = false;

				ResidualWorkspace fbWs;

				// 1A. Sub-0.05 px registration accuracy check (both Bidirectional and Causal Two-Back) + partial-P7 preservation:
				{
					ResidualInput dropBi = BuildBidirectionalInput(whipSeq, 2, false);
					dropBi.uniformGrainSigma = -1.0;
					dropBi.camPrevToCur = IdentityHomography();
					dropBi.camCurToNext = IdentityHomography();
					dropBi.camPrevUsable = false;
					dropBi.camNextUsable = false;

					FastPanCameraFallbackResult optOutFb;
					Assert::IsFalse(EstimateFastPanCameraFallback(optOutCfg, dropBi, fbWs, optOutFb),
						L"Negative control: evaluationCameraStandIn=false (the production default) must abstain cleanly");

					FastPanCameraFallbackResult fbBi;
					Assert::IsTrue(EstimateFastPanCameraFallback(cfg, dropBi, fbWs, fbBi),
						L"M7-1 must recover 58 px/f coherent sports whip-pan when P7 drops");
					Assert::IsTrue(fbBi.prevRecovered && fbBi.nextRecovered);
					Assert::IsTrue(fbBi.prevMadRatio <= 0.25 && fbBi.nextMadRatio <= 0.25);
					Assert::IsTrue(fbBi.camSigmaPx >= 1.0);
					const double errPrevPx = std::hypot(fbBi.camPrevToCur.h[2] - (-58.0), fbBi.camPrevToCur.h[5] - 8.0);
					const double errNextPx = std::hypot(fbBi.camCurToNext.h[2] - (-58.0), fbBi.camCurToNext.h[5] - 8.0);
					wchar_t panErrMsg[160];
					swprintf_s(panErrMsg, L"M7-1 bidirectional prev->cur 58 px/f pan error must be < 0.05 px (got %.5f: dx=%.5f dy=%.5f, next=%.5f)",
						errPrevPx, fbBi.camPrevToCur.h[2], fbBi.camPrevToCur.h[5], errNextPx);
					Assert::IsTrue(errPrevPx < 0.05, panErrMsg);
					Assert::IsTrue(errNextPx < 0.05, L"M7-1 bidirectional cur->next 58 px/f pan error must be < 0.05 px");

					// Causal two-back (Y_{t-2} -> Y_{t-1} and Y_{t-1} -> Y_t on frames 1, 2, 3):
					ResidualInput dropCausal = BuildCausalTwoBackInput(whipSeq, 3);
					dropCausal.grainVarMap = nullptr;
					dropCausal.uniformGrainSigma = -1.0;
					dropCausal.camPrevToCur = IdentityHomography();
					dropCausal.camCurToNext = IdentityHomography();
					dropCausal.camPrevUsable = false;
					dropCausal.camNextUsable = false;
					FastPanCameraFallbackResult fbCausal;
					Assert::IsTrue(EstimateFastPanCameraFallback(cfg, dropCausal, fbWs, fbCausal));
					Assert::IsTrue(std::hypot(fbCausal.camPrevToCur.h[2] - (-58.0), fbCausal.camPrevToCur.h[5] - 8.0) < 0.05,
						L"M7-1 causal two-back prev->cur 58 px/f pan error must be < 0.05 px");
					Assert::IsTrue(std::hypot(fbCausal.camCurToNext.h[2] - (-58.0), fbCausal.camCurToNext.h[5] - 8.0) < 0.05,
						L"M7-1 causal two-back prev2->prev1 58 px/f pan error must be < 0.05 px");

					// Partial P7 preservation: usable P7 camPrevToCur MUST NOT be overwritten!
					ResidualInput halfUsable = dropBi;
					halfUsable.camPrevUsable = true;
					halfUsable.camPrevToCur = MakePanZoomHomography(57.91, 0.0, 1.0);
					bool usedPartial = false;
					Assert::IsTrue(ApplyFastPanCameraFallback(cfg, halfUsable, fbWs, &usedPartial));
					Assert::IsTrue(usedPartial);
					Assert::AreEqual(-57.91, halfUsable.camPrevToCur.h[2], 1e-12,
						L"ApplyFastPanCameraFallback must preserve already-usable P7 homography untouched");
					Assert::IsTrue(halfUsable.camNextUsable);

					// Uncompensated Identity camera negative control on 58 px/f pan: Stage A overflows!
					ResidualInput uncompId = dropBi;
					uncompId.camPrevUsable = true;
					uncompId.camNextUsable = true;
					ResidualOutput uncompOut;
					Assert::IsFalse(DetectFastObjectBlobs(cfg, uncompId, fbWs, uncompOut));
					Assert::IsTrue(uncompOut.clutterOverflow,
						L"Negative control: uncompensated Identity camera on 58 px/f whip-pan triggers ClutterOverflow");
				}

				// 1B. End-to-End CPU FastObjectTracker + Opt-Out Negative Control:
				const int numTrip = static_cast<int>(whipSeq.frames.size()) - 2;
				FastObjectTracker cpuTracker;
				FastObjectTracker optOutTracker;
				for (int t = 0; t < numTrip; ++t)
				{
					TrackerFrameInput tfi = BuildTrackerFrameInput(whipSeq, t + 1, false);
					tfi.residual.uniformGrainSigma = -1.0;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = false;
					tfi.residual.camNextUsable = false;

					ResidualOutput optStageA;
					Assert::IsFalse(optOutTracker.PushFrame(optOutCfg, tfi, &optStageA));
					Assert::IsTrue((optStageA.abstainReason & AbstainReason::NoUsableCamera) != 0u);

					ResidualOutput m7StageA;
					Assert::IsTrue(cpuTracker.PushFrame(cfg, tfi, &m7StageA));
					Assert::IsTrue(m7StageA.usedCameraFallback);
				}

				for (int t = 0; t < numTrip; ++t)
				{
					FastObjectTrackSet optTs;
					Assert::IsFalse(optOutTracker.ResolveAt(optOutCfg, static_cast<uint64_t>(t), nullptr, optTs));
					Assert::AreEqual(0u, optTs.count, L"Negative control: opt-out must emit 0 tracks across whip-pan");
				}

				FastObjectTrackSet cpuTs;
				Assert::IsTrue(cpuTracker.ResolveAt(cfg, 2, nullptr, cpuTs));
				Assert::AreEqual(1u, cpuTs.diag.validTracks,
					L"M7-1 CPU FastObjectTracker must lock Valid during 58 px/f whip-pan with P7 dropped");
				Assert::IsTrue(cpuTs.diag.usedCameraFallback);
				Assert::IsTrue((cpuTs.tracks[0].flags & TrackFlags::kCameraFallback2Dof) != 0u,
					L"M7-1 must visibly tag TrackFlags::kCameraFallback2Dof (Rule 4)");
				Assert::IsTrue(cpuTs.FormatStatus().find("EVALUATION camera stand-in") != std::string::npos,
					L"FormatStatus() must visibly surface the evaluation camera stand-in (Rule 4, audit H2)");
				const GroundTruthBall& gt2 = whipSeq.frames[3].gtBalls[0];
				Assert::IsTrue(std::hypot(cpuTs.tracks[0].vx - gt2.vx, cpuTs.tracks[0].vy - gt2.vy) < 1.8,
					L"58 px/f whip-pan recovered ball velocity EPE must stay < 1.8 px");

				// 1C. End-to-End GPU Pipeline (ApplyFastPanCameraFallback -> Upload -> FastObjectGpu -> Stage B)
				//     on WARP + Live RTX 3050 Ti, verifying exact 16,784 B base VRAM invariance!
				for (const D3D11Backend* be : backends)
				{
					FastObjectGpu gpu;
					std::string why;
					Assert::IsTrue(gpu.Init(be->device.Get(), &why));
					FastObjectGpuUploader uploader;
					Assert::IsTrue(uploader.Init(be->device.Get(), &why));
					ResidualWorkspace gpuWs;
					TrajectoryTracker gpuTraj;

					for (int t = 0; t < numTrip; ++t)
					{
						ResidualInput cpuIn = BuildBidirectionalInput(whipSeq, t + 1, false);
						cpuIn.uniformGrainSigma = -1.0;
						cpuIn.camPrevToCur = IdentityHomography();
						cpuIn.camCurToNext = IdentityHomography();
						cpuIn.camPrevUsable = false;
						cpuIn.camNextUsable = false;

						bool usedFb = false;
						Assert::IsTrue(ApplyFastPanCameraFallback(cfg, cpuIn, gpuWs, &usedFb));
						Assert::IsTrue(usedFb);

						GpuResidualInput gpuIn;
						Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, cpuIn, gpuIn, &why));
						GpuReadbackResult rb;
						Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuIn, rb, static_cast<uint64_t>(t)));
						Assert::AreEqual(FastObjectGpu::EstimatedVramBytes(cpuIn.width, cpuIn.height, false, true, false), gpu.AllocatedVramBytes(),
							L"M7-1 must preserve exact base VRAM ceiling on GPU (16,800 B)");

						ResidualOutput stageA;
						Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, cpuIn, rb, gpuWs, stageA));

						const SynthFrame& cur = whipSeq.frames[static_cast<size_t>(t + 1)];
						FrameObservation obs;
						obs.frameIndex = static_cast<uint64_t>(t);
						obs.timestampSec = cur.timestampSec;
						obs.dtFromPrevSec = cur.dtFromPrevSec;
						obs.camPrevToCur = cpuIn.camPrevToCur;
						obs.camPrevUsable = cpuIn.camPrevUsable;
						obs.camSigmaPx = cpuIn.camSigmaPx;
						obs.picture = cpuIn.picture;
						obs.blobCount = stageA.blobCount;
						for (uint32_t bi = 0; bi < stageA.blobCount; ++bi)
							obs.blobs[bi] = stageA.blobs[bi];
						obs.usedCameraFallback = usedFb;
						obs.valid = true;
						gpuTraj.PushFrame(cfg, obs);
					}

					FastObjectTrackSet gpuTs;
					gpuTs.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
					Assert::IsTrue(gpuTraj.ResolveAt(cfg, 2, gpuTs));
					Assert::AreEqual(1u, gpuTs.diag.validTracks,
						L"M7-1 GPU-fed tracker must lock Valid during 58 px/f whip-pan on WARP + RTX 3050 Ti");
					Assert::IsTrue((gpuTs.tracks[0].flags & TrackFlags::kCameraFallback2Dof) != 0u);
				}
			}

			// -----------------------------------------------------------------
			// 2. Four Mandatory Non-Coherent / Non-Translational Negative Scenes:
			//    Uncorrelated Waterfall, Heavy Grain, Flat Frame, and Strong Zoom (+ Roll)
			//    MUST ALL Reject Cleanly (EstimateFastPanCameraFallback == false, 0 Valid Tracks)!
			// -----------------------------------------------------------------
			{
				const int hw = 960, hh = 540;
				const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
				Config cfg;
				cfg.enabled = true;
				cfg.evaluationCameraStandIn = true;   // audit H2: the rejections under test are the stand-in's own
				ResidualWorkspace ws;

				auto verifyCleanRejection = [&](const std::vector<float>& yP, const std::vector<float>& yC,
					const std::vector<float>& yN, const wchar_t* label)
				{
					TrackerFrameInput tfi;
					tfi.frameIndex = 0;
					tfi.timestampSec = 0.0;
					tfi.dtFromPrevSec = 1.0 / 60.0;
					tfi.residual.lumaPrev = yP.data();
					tfi.residual.lumaCur = yC.data();
					tfi.residual.lumaNext = yN.data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = false;
					tfi.residual.camNextUsable = false;
					tfi.residual.uniformGrainSigma = -1.0;

					FastPanCameraFallbackResult fb;
					Assert::IsFalse(EstimateFastPanCameraFallback(cfg, tfi.residual, ws, fb), label);

					FastObjectTracker trk;
					for (uint64_t f = 0; f < 3; ++f)
					{
						tfi.frameIndex = f;
						tfi.timestampSec = static_cast<double>(f) / 60.0;
						ResidualOutput stA;
						Assert::IsFalse(trk.PushFrame(cfg, tfi, &stA), label);
						Assert::IsTrue((stA.abstainReason & AbstainReason::NoUsableCamera) != 0u, label);
						Assert::AreEqual(0u, stA.blobCount, label);
					}
					FastObjectTrackSet ts;
					Assert::IsFalse(trk.ResolveAt(cfg, 2, nullptr, ts), label);
					Assert::AreEqual(0u, ts.count, label);
					Assert::AreEqual(0u, ts.diag.validTracks, label);
				};

				// 2A. Synthetic Uncorrelated Waterfall (chaotic independent vertical foam streaks per frame):
				{
					std::vector<float> wf[3];
					for (int f = 0; f < 3; ++f)
					{
						wf[f].resize(n);
						DetRng rng(20261127810ull + static_cast<uint64_t>(f) * 997ull);
						std::vector<float> raw(n);
						for (size_t i = 0; i < n; ++i)
							raw[i] = static_cast<float>(0.35 + 0.28 * rng.Normal01());
						for (int y = 0; y < hh; ++y)
						{
							for (int x = 0; x < hw; ++x)
							{
								float acc = 0.0f;
								for (int dy = -2; dy <= 2; ++dy)
								{
									const int sy = std::min(std::max(y + dy, 0), hh - 1);
									acc += raw[static_cast<size_t>(sy) * static_cast<size_t>(hw) + static_cast<size_t>(x)];
								}
								wf[f][static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x)] =
									std::min(1.0f, std::max(0.0f, acc * 0.2f));
							}
						}
					}
					verifyCleanRejection(wf[0], wf[1], wf[2],
						L"M7-1 must reject uncorrelated chaotic waterfall (0 valid tracks)");
				}

				// 2B. Heavy Film Grain Dominating Scene (sigma_g = 0.09 uncorrelated grain):
				{
					std::vector<float> gr[3];
					for (int f = 0; f < 3; ++f)
					{
						gr[f].resize(n);
						DetRng rng(20261127820ull + static_cast<uint64_t>(f) * 131ull);
						for (int y = 0; y < hh; ++y)
						{
							const double gradBg = 0.40 + 0.03 * (static_cast<double>(y) / static_cast<double>(hh));
							for (int x = 0; x < hw; ++x)
							{
								gr[f][static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x)] =
									static_cast<float>(std::min(1.0, std::max(0.0, gradBg + 0.09 * rng.Normal01())));
							}
						}
					}
					verifyCleanRejection(gr[0], gr[1], gr[2],
						L"M7-1 must reject heavy uncorrelated film grain (0 valid tracks)");
				}

				// 2C. Flat / Blank Uniform Frame (texture below 4 * sigma_q floor):
				{
					const std::vector<float> flatP(n, 0.42f);
					const std::vector<float> flatC(n, 0.42f);
					const std::vector<float> flatN(n, 0.42f);
					verifyCleanRejection(flatP, flatC, flatN,
						L"M7-1 must reject flat uniform scene via 4*sigma_q texture floor (0 valid tracks)");
				}

				// 2D. Strong Camera Zoom (+ Roll) on Textured Sports Pitch WITH Moving Ball Present:
				//     14% per-frame crash-zoom + 6-deg roll cannot be cancelled by any 2-DOF translation,
				//     so M7-1 MUST reject rather than emit corrupted 2-DOF periphery residuals!
				{
					WorldBackdrop pitch;
					pitch.Build(2400, 1400, -240.0, -160.0, SurfaceKind::SoccerGrass, 20261127840ull, 0.5f, false, 0.0, 0.0);
					std::vector<float> zm[3];
					const double zooms[3] = { 1.0 / 1.14, 1.0, 1.14 };
					const double rolls[3] = { -6.0 * (kPi / 180.0), 0.0, 6.0 * (kPi / 180.0) };
					for (int f = 0; f < 3; ++f)
					{
						zm[f].resize(n);
						const double invZ = 1.0 / zooms[f];
						const double cs = std::cos(-rolls[f]) * invZ;
						const double sn = std::sin(-rolls[f]) * invZ;
						for (int hy = 0; hy < hh; ++hy)
						{
							const double dy = (static_cast<double>(hy) + 0.5) * 2.0 - 540.0;
							for (int hx = 0; hx < hw; ++hx)
							{
								const double dx = (static_cast<double>(hx) + 0.5) * 2.0 - 960.0;
								const double wx = 960.0 + cs * dx - sn * dy;
								const double wy = 540.0 + sn * dx + cs * dy;
								float sy = 0.0f, scb = 0.0f, scr = 0.0f;
								pitch.SampleRawBilinear(wx, wy, sy, scb, scr);
								// Stamp bright moving ball so an erroneously accepted 2-DOF fit would spawn false tracks!
								if (std::hypot((hx * 2.0) - (780.0 + 42.0 * f), (hy * 2.0) - 500.0) <= 6.0)
									sy = 0.96f;
								zm[f][static_cast<size_t>(hy) * static_cast<size_t>(hw) + static_cast<size_t>(hx)] = sy;
							}
						}
					}
					verifyCleanRejection(zm[0], zm[1], zm[2],
						L"M7-1 must reject strong 14% zoom + 6-deg roll rather than emitting bad 2-DOF residuals");
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M8PanFallbackDynamicTextureStaticVetoFineTextureStep1AndGpuParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M8PanFallbackDynamicTextureStaticVetoFineTextureStep1AndGpuParity)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"WARP CS 5.0 backend must be available");
			const auto backends = ActiveBackends(rig);

			Config cfg;
			cfg.enabled = true;
			cfg.enableDormantScheduler = false;
			cfg.evaluationCameraStandIn = true;   // audit H2: evaluation stand-in, opt-in only
			cfg.evaluationNoiseStandIn = true;    // shared-unit U1: no P10g in these inputs (MAD floor = evaluation stand-in)

			// -----------------------------------------------------------------
			// 1. P0 Static-Camera Waterfall/Cliffs Gate (shiftMag < 1.0 working px):
			//    Static textured cliffs + bottom chaotic waterfall has madComp/madSpatial <= 0.25 at shift==0,
			//    so pre-M8 accepted it (causing real-clip Waterfall/FilmGrain false locks!).
			//    M8 requires shiftMag >= 1.0 working px AND madComp <= 0.5*madZero -> clean rejection!
			// -----------------------------------------------------------------
			{
				const int w = 480, h = 270;
				const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
				std::vector<float> a(n), b(n), c(n);
				DetRng rng0(2026112810ull), rng1(2026112811ull), rng2(2026112812ull);
				double sumVal = 0.0, sumDiff = 0.0;
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x);
						const double cliff = 0.40 + 0.22 * std::sin(x * 0.08) * std::cos(y * 0.07) + 0.12 * std::cos((x - y) * 0.05);
						const double amp = (y > 210) ? 0.08 : 0.004;
						a[idx] = static_cast<float>(std::min(0.95, std::max(0.05, cliff + amp * rng0.Normal01())));
						b[idx] = static_cast<float>(std::min(0.95, std::max(0.05, cliff + amp * rng1.Normal01())));
						c[idx] = static_cast<float>(std::min(0.95, std::max(0.05, cliff + amp * rng2.Normal01())));
						sumVal += a[idx];
						sumDiff += std::fabs(b[idx] - a[idx]);
					}
				}
				const double meanA = sumVal / static_cast<double>(n);
				double sumSpatial = 0.0;
				for (size_t i = 0; i < n; ++i) sumSpatial += std::fabs(a[i] - meanA);
				const double ratioZero = (sumDiff / static_cast<double>(n)) / (sumSpatial / static_cast<double>(n));
				// Same-input negative control proving the hazard is real: static cliffs pass madComp/madSpatial <= 0.25!
				Assert::IsTrue(ratioZero <= 0.25,
					L"Negative control: static cliffs+waterfall scene satisfies madComp/madSpatial <= 0.25 at shift=0");

				ResidualInput rin;
				rin.lumaPrev = a.data();
				rin.lumaCur = b.data();
				rin.lumaNext = c.data();
				rin.width = w;
				rin.height = h;
				rin.sourceScale = 2.0f;
				rin.picture = CameraModel::Rect{ 0, 0, w * 2, h * 2 };
				rin.camPrevUsable = false;
				rin.camNextUsable = false;
				ResidualWorkspace ws;
				ws.Reserve(w, h);
				FastPanCameraFallbackResult fb;
				Assert::IsFalse(EstimateFastPanCameraFallback(cfg, rin, ws, fb),
					L"M8 P0: static camera (shiftMag < 1.0) must NEVER override P7 via pan fallback");
			}

			// -----------------------------------------------------------------
			// 2. P0 ResidualInput::dynamicTextureVeto Gate + Live GPU Parity:
			//    Genuine -58 px/f sports whip-pan recovers < 0.1 px and locks Valid on CPU & GPU
			//    when dynamicTextureVeto == false, and cleanly abstains (0 valid tracks) when true!
			// -----------------------------------------------------------------
			{
				SceneRecipe panRec;
				panRec.srcW = 960;
				panRec.srcH = 540;
				panRec.numFrames = 8;
				panRec.fps = 60.0;
				panRec.shutterFraction = 0.25;
				panRec.surface = SurfaceKind::SoccerGrass;
				panRec.camPanVxPxFrame = 58.0; // Camera pans right (+58 world px/f -> H.h[2] = -58 src px/f); ball flies right (+18 px/f)
				panRec.camPanVyPxFrame = -12.0;
				panRec.grainSigma = 0.004;
				panRec.seed = 2026112820ull;
				BallSpec ball;
				ball.id = 1;
				ball.expectedType = TrajectoryType::LinearGlide;
				ball.radiusPx = 5.0;
				ball.x0 = 640.0; // Image x starts at 640 and moves 640 - 40*t = 640..360 across all 8 frames!
				ball.y0 = 280.0;
				ball.vx0 = 1080.0;
				ball.vy0 = -240.0;
				ball.baseY = 0.96f;
				panRec.balls.push_back(ball);
				const SynthSequence seq = RenderSequence(panRec);

				const int seqHalfW = seq.frames[0].halfW;
				const int seqHalfH = seq.frames[0].halfH;
				ResidualWorkspace ws;
				ws.Reserve(seqHalfW, seqHalfH);
				TrackerFrameInput tfi = BuildTrackerFrameInput(seq, 2, true);
				tfi.residual.camPrevUsable = false;
				tfi.residual.camNextUsable = false;

				// Positive control: dynamicTextureVeto == false recovers exact whip-pan!
				// Note: RenderSequence applies camPanVxPxFrame = -58 as H.h[2] = -camPanVxPxFrame = +58!
				const double trueDx = seq.frames[2].camPrevToCur.h[2];
				const double trueDy = seq.frames[2].camPrevToCur.h[5];
				FastPanCameraFallbackResult fbClean;
				Assert::IsTrue(EstimateFastPanCameraFallback(cfg, tfi.residual, ws, fbClean),
					L"Genuine 58 px/f whip-pan with dynamicTextureVeto=false must recover cleanly");
				Assert::IsTrue(std::hypot(fbClean.camPrevToCur.h[2] - trueDx, fbClean.camPrevToCur.h[5] - trueDy) < 0.25);

				// Protected path: dynamicTextureVeto == true cleanly vetoes pan fallback -> 0 tracks!
				tfi.residual.dynamicTextureVeto = true;
				FastPanCameraFallbackResult fbVeto;
				Assert::IsFalse(EstimateFastPanCameraFallback(cfg, tfi.residual, ws, fbVeto),
					L"M8 P0: dynamicTextureVeto=true must veto pan fallback even on panning scenes");

				FastObjectTracker vetoTracker;
				vetoTracker.Reserve(seqHalfW, seqHalfH);
				for (int t = 0; t < static_cast<int>(seq.frames.size()) - 2; ++t)
				{
					TrackerFrameInput vt = BuildTrackerFrameInput(seq, t + 1, true);
					vt.frameIndex = static_cast<uint64_t>(t);
					vt.residual.camPrevUsable = false;
					vt.residual.camNextUsable = false;
					vt.residual.dynamicTextureVeto = true;
					FastObjectTrackSet ts;
					Assert::IsFalse(vetoTracker.ProcessFrame(cfg, vt, nullptr, ts));
					Assert::AreEqual(0u, ts.diag.validTracks);
				}

				// End-to-end GPU parity (WARP + RTX 3050 Ti) with dynamicTextureVeto=false -> locks Valid with kCameraFallback2Dof!
				for (const D3D11Backend* be : backends)
				{
					FastObjectGpu gpu;
					FastObjectGpuUploader uploader;
					Assert::IsTrue(gpu.Init(be->device.Get()));
					Assert::IsTrue(uploader.Init(be->device.Get()));
					TrajectoryTracker gpuTraj;
					uint32_t gpuValidFb = 0;
					for (int t = 0; t < static_cast<int>(seq.frames.size()) - 2; ++t)
					{
						TrackerFrameInput gt = BuildTrackerFrameInput(seq, t + 1, true);
						gt.residual.camPrevUsable = false;
						gt.residual.camNextUsable = false;
						gt.residual.dynamicTextureVeto = false;
						bool usedFb = false;
						Assert::IsTrue(ApplyFastPanCameraFallback(cfg, gt.residual, ws, &usedFb));
						Assert::IsTrue(usedFb);
						GpuResidualInput gpuIn;
						Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, gt.residual, gpuIn));
						gt.residual.prebuiltGuardGrid = uploader.LastGuardGrid();
						GpuReadbackResult rb;
						Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, gpuIn, rb, static_cast<uint64_t>(t)));
						ResidualOutput stA;
						Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, gt.residual, rb, ws, stA));
						FrameObservation obs;
						obs.frameIndex = static_cast<uint64_t>(t);
						obs.timestampSec = static_cast<double>(t) / 60.0;
						obs.dtFromPrevSec = 1.0 / 60.0;
						obs.camPrevToCur = gt.residual.camPrevToCur;
						obs.camPrevUsable = true;
						obs.camSigmaPx = gt.residual.camSigmaPx;
						obs.picture = gt.residual.picture;
						obs.blobCount = stA.blobCount;
						for (uint32_t bi = 0; bi < stA.blobCount; ++bi) obs.blobs[bi] = stA.blobs[bi];
						obs.usedCameraFallback = usedFb;
						obs.valid = true;
						gpuTraj.PushFrame(cfg, obs);
						FastObjectTrackSet ts;
						ts.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
						// Audit H1: resolving the newest frame (no look-ahead) gives Predicted, not Valid: count either as the lock.
						if (gpuTraj.ResolveAt(cfg, static_cast<uint64_t>(t), ts) &&
							(ts.diag.validTracks + ts.diag.predictedTracks) == 1u && (ts.tracks[0].flags & TrackFlags::kCameraFallback2Dof) != 0u)
						{
							++gpuValidFb;
						}
					}
					Assert::IsTrue(gpuValidFb >= 3u, L"GPU M8 pan fallback must lock >= 3 Valid frames with kCameraFallback2Dof");
				}
			}

			// -----------------------------------------------------------------
			// 3. M7-AUD-M4: Exhaustive dx+=1, dy+=1 Coarse Sweep Catches Fine-Texture (-4,-3) Pan
			//    (Exact Coarse Parity Skipped by Pre-M8 Step-2 Loop!)
			// -----------------------------------------------------------------
			{
				const int w = 960, h = 540; // 1080p half-res -> coarseStride=8, cw=120, ch=67, maxShiftX=15, maxShiftY=8
				const int panWx = -32;      // dx = -4 (even; skipped by pre-M8 odd-start dx=-15,-13,...)
				const int panWy = -24;      // dy = -3 (odd; skipped by pre-M8 even-start dy=-8,-6,...)
				const int fw = w + 96, fh = h + 96;
				std::vector<float> tex(static_cast<size_t>(fw) * static_cast<size_t>(fh));
				DetRng rng(2026112830ull);
				for (size_t i = 0; i < tex.size(); ++i)
					tex[i] = static_cast<float>(std::min(0.95, std::max(0.05, 0.50 + 0.25 * rng.Normal01())));
				std::vector<float> p0(static_cast<size_t>(w) * static_cast<size_t>(h));
				std::vector<float> p1(static_cast<size_t>(w) * static_cast<size_t>(h));
				std::vector<float> p2(static_cast<size_t>(w) * static_cast<size_t>(h));
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const size_t dst = static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x);
						p0[dst] = tex[static_cast<size_t>(y + 10) * static_cast<size_t>(fw) + static_cast<size_t>(x + 10)];
						p1[dst] = tex[static_cast<size_t>(y + 10 - panWy) * static_cast<size_t>(fw) + static_cast<size_t>(x + 10 - panWx)];
						p2[dst] = tex[static_cast<size_t>(y + 10 - 2 * panWy) * static_cast<size_t>(fw) + static_cast<size_t>(x + 10 - 2 * panWx)];
					}
				}
				ResidualInput rin;
				rin.lumaPrev = p0.data();
				rin.lumaCur = p1.data();
				rin.lumaNext = p2.data();
				rin.width = w;
				rin.height = h;
				rin.sourceScale = 2.0f;
				rin.picture = CameraModel::Rect{ 0, 0, 1920, 1080 };
				rin.camPrevUsable = false;
				rin.camNextUsable = false;
				ResidualWorkspace ws;
				ws.Reserve(w, h);
				FastPanCameraFallbackResult fb;
				Assert::IsTrue(EstimateFastPanCameraFallback(cfg, rin, ws, fb),
					L"M7-AUD-M4: exhaustive dx+=1, dy+=1 coarse sweep must recover fine-texture (-4,-3) coarse pan");
				const double errPrev = std::hypot(fb.camPrevToCur.h[2] - (panWx * 2.0), fb.camPrevToCur.h[5] - (panWy * 2.0));
				const double errNext = std::hypot(fb.camCurToNext.h[2] - (panWx * 2.0), fb.camCurToNext.h[5] - (panWy * 2.0));
				Assert::IsTrue(errPrev < 0.25 && errNext < 0.25,
					L"M7-AUD-M4: fine-texture (-64,-48 src px) pan recovery error must be < 0.25 px");
			}
		}

		// =========================================================================
		// M9 Deliverable 1 + 4(a): Per-Pass GPU Timestamps, 64x64 Tile-Only ACTIVE
		// Dispatch Parity (Luma + Active-Tile 4:2:0 Chroma vs Luma-Only Dormant),
		// and Priority-Sorted tileCap Saturation with Naive FIFO Negative Control.
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(M9PerPassGpuTimestampsTileOnlyActiveParityAndPriorityCap)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M9PerPassGpuTimestampsTileOnlyActiveParityAndPriorityCap)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			Microsoft::WRL::ComPtr<ID3D11Device> device;
			Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
			const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
			std::string devName;
			Assert::IsTrue(SUCCEEDED(ExtendedRangeGpuProbe::CreateTestD3d11Device(
				0, &level, 1, &device, nullptr, &context, &devName)), L"D3D11 device creation");

			FastObjectGpu gpu;
			FastObjectGpuUploader uploader;
			std::string why;
			Assert::IsTrue(gpu.Init(device.Get(), &why), L"FastObjectGpu Init on WARP");
			Assert::IsTrue(uploader.Init(device.Get(), &why), L"FastObjectGpuUploader Init on WARP");
			gpu.EnableTiming(true);

			Config cfg;
			cfg.enabled = true;
			cfg.enableMaskedRefine = false;
			cfg.enableChromaResidual = true;
			cfg.enableTileOnlyActiveGpu = true;

			// -----------------------------------------------------------------
			// Part A: Per-Pass GPU Timestamps + Active Tile-Only Parity vs Full-Frame
			// -----------------------------------------------------------------
			const double kSeqRate = 60.0;
			const SynthSequence soccerSeq = MakeSoccerParabolicLobScene(kSeqRate, 9);
			auto trackerPtr = std::make_unique<FastObjectTracker>();
			FastObjectTracker& tracker = *trackerPtr;
			for (int fi = 1; fi <= 3; ++fi)
			{
				const TrackerFrameInput tfi = BuildTrackerFrameInput(soccerSeq, fi, true);
				Assert::IsTrue(tracker.PushFrame(cfg, tfi, nullptr));
			}

			const TrackerFrameInput in4 = BuildTrackerFrameInput(soccerSeq, 4, true);
			GpuResidualInput ginFull;
			Assert::IsTrue(uploader.Upload(context.Get(), cfg, in4.residual, ginFull, &why));
			ginFull.dtFromPrevSec = in4.dtFromPrevSec;

			std::unique_ptr<GpuReadbackResult> rbFull(new GpuReadbackResult());
			Assert::IsTrue(gpu.RunSync(context.Get(), cfg, ginFull, *rbFull, in4.frameIndex));
			Assert::IsFalse(rbFull->tileOnlyActive, L"Full-frame dispatch must not flag tileOnlyActive");
			Assert::IsTrue(rbFull->timing.valid, L"Per-pass GPU timing must be valid when EnableTiming(true)");
			Assert::IsTrue(rbFull->timing.gpuMs >= 0.0 && rbFull->timing.clearMadMs >= 0.0 &&
				rbFull->timing.warpResidualMs >= 0.0 && rbFull->timing.blobSeedMs >= 0.0 &&
				rbFull->timing.readbackMs >= 0.0, L"All per-pass GPU durations must be non-negative");
			Assert::IsTrue(rbFull->timing.blobSeedFusedInPass1 && rbFull->timing.blobSeedMs == 0.0,
				L"Fused Pass-1 blob/seed compaction must be flagged transparently");
			const double sumPassesMs = rbFull->timing.clearMadMs + rbFull->timing.warpResidualMs +
				rbFull->timing.blobSeedMs + rbFull->timing.readbackMs;
			Assert::IsTrue(std::fabs(sumPassesMs - rbFull->timing.gpuMs) <= 0.05,
				L"Per-pass GPU timestamp sum must match total gpuMs");

			const size_t vramFullOnly = gpu.AllocatedVramBytes();
			Assert::AreEqual(FastObjectGpu::EstimatedVramBytes(in4.residual.width, in4.residual.height, false, true, false),
				vramFullOnly, L"Full-frame default VRAM must remain unchanged before tile-only use");

			ResidualWorkspace ws;
			ResidualOutput fullBlobs;
			Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, in4.residual, *rbFull, ws, fullBlobs));
			Assert::AreEqual(1u, fullBlobs.blobCount, L"Full-frame GPU must detect the soccer ball");

			// Plan compact 64x64 Active tiles from tracker state (confirmed track -> Priority 0).
			GpuResidualInput ginTile = ginFull;
			GpuDispatchPlan plan;
			const GpuDispatchAction act = tracker.ConfigureGpuInput(cfg, in4, ginTile, plan);
			Assert::AreEqual(static_cast<int>(GpuDispatchAction::ActiveTileOnly), static_cast<int>(act),
				L"Locked tracker in Active mode must plan ActiveTileOnly dispatch");
			Assert::IsTrue(plan.tileCount >= 1u && plan.tileCount <= 6u, L"Compact 64x64 tiles around single ball");
			Assert::AreEqual(0u, plan.tiles[0].priority, L"Confirmed track tile must carry highest priority (0)");
			Assert::IsFalse(ginTile.dormantCoarseMode);
			Assert::IsFalse(ginTile.forceLumaOnly);

			std::unique_ptr<GpuReadbackResult> rbTile(new GpuReadbackResult());
			Assert::IsTrue(gpu.RunSync(context.Get(), cfg, ginTile, *rbTile, in4.frameIndex));
			Assert::IsTrue(rbTile->tileOnlyActive, L"Tile-only ACTIVE dispatch must set tileOnlyActive");
			Assert::AreEqual(plan.tileCount, rbTile->dispatchedTileCount);
			Assert::IsFalse(rbTile->activeTilesCapped);
			Assert::IsTrue(rbTile->timing.valid);
			Assert::AreEqual(
				FastObjectGpu::EstimatedVramBytes(in4.residual.width, in4.residual.height, false, true, false, kMaxActiveCells, kMaxActiveTilesHardCap),
				gpu.AllocatedVramBytes(), L"Lazy activeTileBuf allocation must match EstimatedVramBytes exactly");

			ResidualOutput tileBlobs;
			Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, in4.residual, *rbTile, ws, tileBlobs));
			Assert::AreEqual(1u, tileBlobs.blobCount, L"Tile-only ACTIVE dispatch must detect the locked ball");
			const double tileVsFullErr = std::hypot(tileBlobs.blobs[0].cx - fullBlobs.blobs[0].cx,
				tileBlobs.blobs[0].cy - fullBlobs.blobs[0].cy);
			Assert::IsTrue(tileVsFullErr < 0.05,
				L"Tile-only ACTIVE centroid must match full-frame GPU within 0.05 px");

			// H6: Also exercise non-Tile16 general ActiveTiles shader (csResidualChromaActiveTiles, dispatch 4x8xN) via writeZMap=true!
			{
				GpuResidualInput ginTileGen = ginTile;
				ginTileGen.writeZMap = true;
				std::unique_ptr<GpuReadbackResult> rbTileGen(new GpuReadbackResult());
				Assert::IsTrue(gpu.RunSync(context.Get(), cfg, ginTileGen, *rbTileGen, 5u));
				Assert::IsTrue(rbTileGen->tileOnlyActive);
				ResidualOutput genBlobs;
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, in4.residual, *rbTileGen, ws, genBlobs));
				Assert::AreEqual(1u, genBlobs.blobCount, L"General non-Tile16 ActiveTiles shader must detect locked ball");
				Assert::IsTrue(std::hypot(genBlobs.blobs[0].cx - fullBlobs.blobs[0].cx,
					genBlobs.blobs[0].cy - fullBlobs.blobs[0].cy) < 0.05,
					L"Non-Tile16 ActiveTiles centroid must match full-frame GPU within 0.05 px");
			}

			// -----------------------------------------------------------------
			// Part B: Active-Tile 1:1 & Native 4:2:0 Chroma vs Luma-Only Dormant
			// -----------------------------------------------------------------
			const SynthSequence isoSeq = MakeChromaOnlyIsoLumaBallScene(6, 0.005);
			const TrackerFrameInput isoIn = BuildTrackerFrameInput(isoSeq, 2, true);
			const GroundTruthBall& isoGt = isoSeq.frames[2].gtBalls[0];
			GpuResidualInput ginIso;
			Assert::IsTrue(uploader.Upload(context.Get(), cfg, isoIn.residual, ginIso, &why));
			ginIso.dtFromPrevSec = isoIn.dtFromPrevSec;

			// Negative Control: Dormant forces luma-only (forceLumaOnly = true) -> isoluminant ball is invisible in Dormant!
			GpuResidualInput ginIsoDormant = ginIso;
			ginIsoDormant.dormantCoarseMode = true;
			ginIsoDormant.forceLumaOnly = true;
			std::unique_ptr<GpuReadbackResult> rbIsoDormant(new GpuReadbackResult());
			Assert::IsTrue(gpu.RunSync(context.Get(), cfg, ginIsoDormant, *rbIsoDormant, 20u));
			Assert::IsFalse(rbIsoDormant->chromaUsed, L"Dormant forceLumaOnly must keep Dormant strictly luma-only");
			Assert::AreEqual(0u, rbIsoDormant->totalActiveCells, L"Luma-only Dormant sees 0 cells on iso-luma ball");

			// Active 64x64 tile with chroma enabled (tile.flags = 1u) detects the isoluminant yellow ball!
			const float isoWx = static_cast<float>(isoGt.cx / static_cast<double>(isoIn.residual.sourceScale));
			const float isoWy = static_cast<float>(isoGt.cy / static_cast<double>(isoIn.residual.sourceScale));
			GpuActiveTile isoTile;
			isoTile.originX = static_cast<uint32_t>(std::max(0, (static_cast<int>(std::floor(isoWx)) / kActiveTileSamples) * kActiveTileSamples));
			isoTile.originY = static_cast<uint32_t>(std::max(0, (static_cast<int>(std::floor(isoWy)) / kActiveTileSamples) * kActiveTileSamples));
			isoTile.flags = 1u;
			isoTile.priority = 0u;
			GpuResidualInput ginIsoActiveTile = ginIso;
			ginIsoActiveTile.dormantCoarseMode = false;
			ginIsoActiveTile.forceLumaOnly = false;
			ginIsoActiveTile.activeTiles = &isoTile;
			ginIsoActiveTile.activeTileCount = 1u;
			ginIsoActiveTile.activeTileCap = 4u;
			ginIsoActiveTile.totalRequestedTiles = 1u;
			std::unique_ptr<GpuReadbackResult> rbIsoTile(new GpuReadbackResult());
			Assert::IsTrue(gpu.RunSync(context.Get(), cfg, ginIsoActiveTile, *rbIsoTile, 21u));
			Assert::IsTrue(rbIsoTile->tileOnlyActive && rbIsoTile->chromaUsed,
				L"Active 64x64 tile must run chroma on compact active tile");
			ResidualOutput isoBlobs;
			Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, isoIn.residual, *rbIsoTile, ws, isoBlobs));
			Assert::AreEqual(1u, isoBlobs.blobCount, L"Active-tile chroma must detect the isoluminant ball");
			Assert::IsTrue(std::hypot(isoBlobs.blobs[0].cx - isoGt.cx, isoBlobs.blobs[0].cy - isoGt.cy) < 1.5);

			// H6: Native 4:2:0 Active-Tile Chroma (chroma = W/2 x H/2 -> exercises csResidualChroma420Tile16ActiveTiles)!
			{
				const int yw = 960;
				const int yh = 540;
				const int cw = yw / 2;
				const int ch = yh / 2;
				const std::vector<float> flatY(static_cast<size_t>(yw) * static_cast<size_t>(yh), 0.50f);
				const std::vector<float> zeroC(static_cast<size_t>(cw) * static_cast<size_t>(ch), 0.0f);
				std::vector<float> cbCur = zeroC;
				std::vector<float> crCur = zeroC;
				// Place iso-luma optic-yellow ball at chroma (110, 110) -> luma working (220, 220) -> inside tile (192, 192).
				for (int y = 107; y <= 113; ++y)
				{
					for (int x = 107; x <= 113; ++x)
					{
						if ((x - 110) * (x - 110) + (y - 110) * (y - 110) <= 9)
						{
							const size_t ci = static_cast<size_t>(y) * static_cast<size_t>(cw) + static_cast<size_t>(x);
							cbCur[ci] = -0.25f;
							crCur[ci] = 0.20f;
						}
					}
				}
				ResidualInput r420;
				r420.lumaPrev = flatY.data();
				r420.lumaCur = flatY.data();
				r420.lumaNext = flatY.data();
				r420.cbPrev = zeroC.data();
				r420.cbCur = cbCur.data();
				r420.cbNext = zeroC.data();
				r420.crPrev = zeroC.data();
				r420.crCur = crCur.data();
				r420.crNext = zeroC.data();
				r420.width = yw;
				r420.height = yh;
				r420.chromaWidth = cw;
				r420.chromaHeight = ch;
				r420.sourceScale = 2.0f;
				r420.camPrevToCur = IdentityHomography();
				r420.camCurToNext = IdentityHomography();
				r420.camPrevUsable = true;
				r420.camNextUsable = true;
				r420.uniformGrainSigma = 0.005;
				r420.uniformChromaGrainSigma = 0.005;

				ResidualOutput cpu420;
				Assert::IsTrue(DetectFastObjectBlobs(cfg, r420, ws, cpu420));
				Assert::AreEqual(1u, cpu420.blobCount);

				GpuResidualInput gin420;
				Assert::IsTrue(uploader.Upload(context.Get(), cfg, r420, gin420, &why));
				gin420.dtFromPrevSec = 1.0 / kSeqRate;

				// Dormant luma-only negative control on 4:2:0 plane:
				GpuResidualInput gin420Dormant = gin420;
				gin420Dormant.dormantCoarseMode = true;
				gin420Dormant.forceLumaOnly = true;
				std::unique_ptr<GpuReadbackResult> rb420Dormant(new GpuReadbackResult());
				Assert::IsTrue(gpu.RunSync(context.Get(), cfg, gin420Dormant, *rb420Dormant, 22u));
				Assert::IsFalse(rb420Dormant->chromaUsed);
				Assert::AreEqual(0u, rb420Dormant->totalActiveCells);

				// Compact 64x64 Active tile running native 4:2:0 csResidualChroma420Tile16ActiveTiles:
				GpuActiveTile tile420{ 192u, 192u, 1u, 0u };
				GpuResidualInput gin420Tile = gin420;
				gin420Tile.activeTiles = &tile420;
				gin420Tile.activeTileCount = 1u;
				gin420Tile.activeTileCap = 4u;
				gin420Tile.totalRequestedTiles = 1u;
				std::unique_ptr<GpuReadbackResult> rb420Tile(new GpuReadbackResult());
				Assert::IsTrue(gpu.RunSync(context.Get(), cfg, gin420Tile, *rb420Tile, 23u));
				Assert::IsTrue(rb420Tile->tileOnlyActive && rb420Tile->chromaUsed);
				ResidualOutput gpu420;
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, r420, *rb420Tile, ws, gpu420));
				Assert::AreEqual(1u, gpu420.blobCount, L"Native 4:2:0 ActiveTiles shader must detect iso-luma ball");
				Assert::IsTrue(std::hypot(gpu420.blobs[0].cx - cpu420.blobs[0].cx,
					gpu420.blobs[0].cy - cpu420.blobs[0].cy) < 0.5,
					L"Native 4:2:0 ActiveTiles centroid must match CPU reference within 0.5 px");
			}

			// -----------------------------------------------------------------
			// Part C: tileCap Saturation Priority (Locked Balls Survive Clutter)
			//         + Mandatory Naive Unprioritized FIFO Negative Control
			// -----------------------------------------------------------------
			const int wHalf = 960;
			const int hHalf = 540;
			const size_t nHalf = static_cast<size_t>(wHalf) * static_cast<size_t>(hHalf);
			std::vector<float> bgPlane(nHalf, 0.25f);
			std::vector<float> dualBallCur = bgPlane;
			auto stampDisc = [&](std::vector<float>& img, float cxH, float cyH, float radH, float val)
			{
				const int x0 = std::max(0, static_cast<int>(std::floor(cxH - radH - 1.0f)));
				const int x1 = std::min(wHalf - 1, static_cast<int>(std::ceil(cxH + radH + 1.0f)));
				const int y0 = std::max(0, static_cast<int>(std::floor(cyH - radH - 1.0f)));
				const int y1 = std::min(hHalf - 1, static_cast<int>(std::ceil(cyH + radH + 1.0f)));
				for (int y = y0; y <= y1; ++y)
				{
					for (int x = x0; x <= x1; ++x)
					{
						const float dx = (static_cast<float>(x) + 0.5f) - cxH;
						const float dy = (static_cast<float>(y) + 0.5f) - cyH;
						if (dx * dx + dy * dy <= radH * radH)
							img[static_cast<size_t>(y) * static_cast<size_t>(wHalf) + static_cast<size_t>(x)] = val;
					}
				}
			};
			// Ball A inside tile (1, 1) -> working (96, 96); Ball B inside tile (11, 6) -> working (736, 416).
			stampDisc(dualBallCur, 96.0f, 96.0f, 4.0f, 0.85f);
			stampDisc(dualBallCur, 736.0f, 416.0f, 4.0f, 0.85f);

			TrackerFrameInput capTfi;
			capTfi.frameIndex = 40u;
			capTfi.timestampSec = 40.0 / kSeqRate;
			capTfi.dtFromPrevSec = 1.0 / kSeqRate;
			capTfi.residual.lumaPrev = bgPlane.data();
			capTfi.residual.lumaCur = dualBallCur.data();
			capTfi.residual.lumaNext = bgPlane.data();
			capTfi.residual.width = wHalf;
			capTfi.residual.height = hHalf;
			capTfi.residual.sourceScale = 2.0f;
			capTfi.residual.camPrevToCur = IdentityHomography();
			capTfi.residual.camCurToNext = IdentityHomography();
			capTfi.residual.camPrevUsable = true;
			capTfi.residual.camNextUsable = true;
			capTfi.residual.uniformGrainSigma = 0.005;

			Config lumaCapCfg = cfg;
			lumaCapCfg.enableChromaResidual = false;
			lumaCapCfg.activeTileCap = 4u;

			GpuResidualInput ginDual;
			Assert::IsTrue(uploader.Upload(context.Get(), lumaCapCfg, capTfi.residual, ginDual, &why));
			ginDual.dtFromPrevSec = capTfi.dtFromPrevSec;

			// Put 20 clutter scout tiles (priority 2) BEFORE the 2 locked ball tiles (priority 0)!
			std::vector<GpuActiveTile> tiles;
			for (uint32_t tx = 0u; tx < 15u; ++tx)
			{
				GpuActiveTile sc;
				sc.originX = tx * static_cast<uint32_t>(kActiveTileSamples);
				sc.originY = 0u;
				sc.flags = 0u;
				sc.priority = 2u;
				tiles.push_back(sc);
			}
			for (uint32_t tx = 0u; tx < 5u; ++tx)
			{
				GpuActiveTile sc;
				sc.originX = tx * static_cast<uint32_t>(kActiveTileSamples);
				sc.originY = 8u * static_cast<uint32_t>(kActiveTileSamples);
				sc.flags = 0u;
				sc.priority = 2u;
				tiles.push_back(sc);
			}
			GpuActiveTile ballATile{ 64u, 64u, 0u, 0u };
			GpuActiveTile ballBTile{ 704u, 384u, 0u, 0u };
			tiles.push_back(ballATile);
			tiles.push_back(ballBTile);

			// Mandatory Naive Negative Control: unprioritized FIFO cap taking first 4 tiles drops BOTH locked balls!
			GpuResidualInput ginNaive = ginDual;
			ginNaive.activeTiles = tiles.data();
			ginNaive.activeTileCount = 4u;
			ginNaive.activeTileCap = 4u;
			ginNaive.totalRequestedTiles = static_cast<uint32_t>(tiles.size());
			std::unique_ptr<GpuReadbackResult> rbNaive(new GpuReadbackResult());
			Assert::IsTrue(gpu.RunSync(context.Get(), lumaCapCfg, ginNaive, *rbNaive, 39u));
			Assert::AreEqual(0u, rbNaive->totalActiveCells,
				L"Negative control: unprioritized FIFO tile cap evicts both locked balls under scout saturation");

			// Protected M9 Priority-Sorted Tile Cap: locked balls (priority 0) ALWAYS survive!
			GpuResidualInput ginCap = ginDual;
			ginCap.activeTiles = tiles.data();
			ginCap.activeTileCount = static_cast<uint32_t>(tiles.size());
			ginCap.activeTileCap = 4u;
			ginCap.totalRequestedTiles = static_cast<uint32_t>(tiles.size());
			std::unique_ptr<GpuReadbackResult> rbCap(new GpuReadbackResult());
			Assert::IsTrue(gpu.RunSync(context.Get(), lumaCapCfg, ginCap, *rbCap, capTfi.frameIndex));
			Assert::IsTrue(rbCap->tileOnlyActive);
			Assert::AreEqual(4u, rbCap->dispatchedTileCount);
			Assert::AreEqual(4u, rbCap->activeTileCap);
			Assert::AreEqual(18u, rbCap->tilesDroppedCap);
			Assert::IsTrue(rbCap->activeTilesCapped, L"Visible activeTilesCapped flag must be set when capped");

			ResidualOutput capBlobs;
			Assert::IsTrue(ExtractBlobsFromGpuCells(lumaCapCfg, capTfi.residual, *rbCap, ws, capBlobs));
			Assert::AreEqual(2u, capBlobs.blobCount,
				L"Priority-sorted tileCap must retain BOTH locked balls despite 20 leading scout tiles");

			// Verify visible status string and FallbackCatalog StandIn visibility through FastObjectTracker!
			auto capTrackerPtr = std::make_unique<FastObjectTracker>();
			FastObjectTracker& capTracker = *capTrackerPtr;
			Assert::IsTrue(capTracker.PushFrameFromGpu(lumaCapCfg, capTfi, *rbCap, capTfi.frameIndex, nullptr));
			FastObjectTrackSet capTs;
			Assert::IsTrue(capTracker.ResolveAt(lumaCapCfg, capTfi.frameIndex, nullptr, capTs));
			Assert::IsTrue(capTs.diag.tileOnlyActiveUsed);
			Assert::IsTrue(capTs.diag.activeTilesCapped);
			Assert::AreEqual(18u, capTs.diag.tilesDroppedCap);
			Assert::IsTrue(capTs.FormatStatus().find("active tile cap") != std::string::npos,
				L"FormatStatus must visibly report active tile cap saturation");
			const auto decs = FallbackDecisions(lumaCapCfg, capTs);
			bool foundTileCap = false;
			for (const auto& d : decs)
			{
				if (d.id == kFallbackTileCapId)
				{
					foundTileCap = true;
					Assert::IsTrue(d.engaged, L"FallbackTileCap StandIn must be engaged when tile cap drops scouts");
					Assert::IsTrue(std::string(FallbackSentence(d.id)).size() > 0u);
				}
			}
			Assert::IsTrue(foundTileCap, L"FallbackDecisions must include kFallbackTileCapId");

			// L3 check: duplicate merged tiles must NOT be miscounted as tilesDroppedCap!
			{
				GpuActiveTile dupTiles[2] = { { 64u, 64u, 0u, 2u }, { 64u, 64u, 0u, 0u } };
				GpuResidualInput ginDup = ginDual;
				ginDup.activeTiles = dupTiles;
				ginDup.activeTileCount = 2u;
				ginDup.activeTileCap = 4u;
				ginDup.totalRequestedTiles = 2u;
				std::unique_ptr<GpuReadbackResult> rbDup(new GpuReadbackResult());
				Assert::IsTrue(gpu.RunSync(context.Get(), lumaCapCfg, ginDup, *rbDup, 41u));
				Assert::AreEqual(1u, rbDup->dispatchedTileCount);
				Assert::AreEqual(0u, rbDup->tilesDroppedCap, L"L3: merged duplicate tiles must report 0 tilesDroppedCap");
				Assert::IsFalse(rbDup->activeTilesCapped);
			}

			// -----------------------------------------------------------------
			// Part D (H6): WARP GPU Parity for P8 NVOF Split & 1-Block High-SNR
			//              Outer-Border Recovery (with Swallowed Negative Controls)
			// -----------------------------------------------------------------
			{
				const int gw = 120;
				const int gh = 68;
				const size_t gn = static_cast<size_t>(gw) * static_cast<size_t>(gh);
				std::vector<uint8_t> labels(gn, static_cast<uint8_t>(CameraModel::Label::Camera));
				std::vector<float> p7Rx(gn, 0.0f);
				std::vector<float> p7Ry(gn, 0.0f);
				for (int by = 20; by <= 23; ++by)
				{
					for (int bx = 30; bx <= 33; ++bx)
					{
						const size_t gi = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
						labels[gi] = static_cast<uint8_t>(CameraModel::Label::Object);
						p7Rx[gi] = 2.0f;
					}
				}
				for (int bx = 34; bx <= 35; ++bx)
				{
					const size_t gi = static_cast<size_t>(21 * gw + bx);
					labels[gi] = static_cast<uint8_t>(CameraModel::Label::Object);
					p7Rx[gi] = 22.0f;
					p7Ry[gi] = -14.0f;
				}
				std::vector<float> splitCur = bgPlane;
				stampDisc(splitCur, 276.0f, 172.0f, 3.0f, 0.85f);

				ResidualInput splitIn;
				splitIn.lumaPrev = bgPlane.data();
				splitIn.lumaCur = splitCur.data();
				splitIn.lumaNext = bgPlane.data();
				splitIn.width = wHalf;
				splitIn.height = hHalf;
				splitIn.sourceScale = 2.0f;
				splitIn.camPrevToCur = IdentityHomography();
				splitIn.camCurToNext = IdentityHomography();
				splitIn.camPrevUsable = true;
				splitIn.camNextUsable = true;
				splitIn.uniformGrainSigma = 0.005;
				splitIn.blockLabels = labels.data();
				splitIn.guardGridW = gw;
				splitIn.guardGridH = gh;
				splitIn.guardBlockSrcPx = 16.0;
				splitIn.p7BlockResX = p7Rx.data();
				splitIn.p7BlockResY = p7Ry.data();
				splitIn.p7BlockLabels = labels.data();
				splitIn.p7GridW = gw;
				splitIn.p7GridH = gh;
				splitIn.p7BlockSrcPx = 16.0;
				splitIn.p7AbsThresholdPx = 2.0f;

				Config splitOff = lumaCapCfg;
				splitOff.enableP8NvofSplit = false;
				Config splitOn = lumaCapCfg;
				splitOn.enableP8NvofSplit = true;

				// 1. P8 NVOF Split: CPU vs WARP GPU parity + negative control (splitOff -> 0 blobs on both).
				ResidualOutput cpuSplitOff, cpuSplitOn, gpuSplitOff, gpuSplitOn;
				Assert::IsTrue(DetectFastObjectBlobs(splitOff, splitIn, ws, cpuSplitOff));
				Assert::AreEqual(0u, cpuSplitOff.blobCount);
				Assert::IsTrue(DetectFastObjectBlobs(splitOn, splitIn, ws, cpuSplitOn));
				Assert::AreEqual(1u, cpuSplitOn.blobCount);

				GpuResidualInput ginSplitOff, ginSplitOn;
				Assert::IsTrue(uploader.Upload(context.Get(), splitOff, splitIn, ginSplitOff, &why));
				ginSplitOff.dtFromPrevSec = 1.0 / kSeqRate;
				std::unique_ptr<GpuReadbackResult> rbSplitOff(new GpuReadbackResult());
				Assert::IsTrue(gpu.RunSync(context.Get(), splitOff, ginSplitOff, *rbSplitOff, 50u));
				Assert::IsTrue(ExtractBlobsFromGpuCells(splitOff, splitIn, *rbSplitOff, ws, gpuSplitOff));
				Assert::AreEqual(0u, gpuSplitOff.blobCount,
					L"WARP negative control: disabled P8 NVOF split must swallow touching ball");

				Assert::IsTrue(uploader.Upload(context.Get(), splitOn, splitIn, ginSplitOn, &why));
				ginSplitOn.dtFromPrevSec = 1.0 / kSeqRate;
				std::unique_ptr<GpuReadbackResult> rbSplitOn(new GpuReadbackResult());
				Assert::IsTrue(gpu.RunSync(context.Get(), splitOn, ginSplitOn, *rbSplitOn, 51u));
				Assert::IsTrue(ExtractBlobsFromGpuCells(splitOn, splitIn, *rbSplitOn, ws, gpuSplitOn));
				Assert::AreEqual(1u, gpuSplitOn.blobCount, L"WARP P8 NVOF split must recover ball leaving player");
				Assert::IsTrue(gpuSplitOn.blobs[0].recoveredFromP8Split);
				Assert::IsTrue(std::hypot(gpuSplitOn.blobs[0].cx - cpuSplitOn.blobs[0].cx,
					gpuSplitOn.blobs[0].cy - cpuSplitOn.blobs[0].cy) < 0.05,
					L"WARP P8 NVOF split centroid must match CPU within 0.05 px");

				// 2. 1-Block High-SNR Outer-Border Recovery (NO P7 flow): CPU vs WARP GPU parity!
				std::vector<uint8_t> playerOnly(gn, static_cast<uint8_t>(CameraModel::Label::Camera));
				for (int by = 20; by <= 23; ++by)
					for (int bx = 30; bx <= 33; ++bx)
						playerOnly[static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx)] =
							static_cast<uint8_t>(CameraModel::Label::Object);
				std::vector<float> borderCur = bgPlane;
				stampDisc(borderCur, 268.0f, 172.0f, 3.0f, 0.85f); // High-SNR ball on outer border block (33, 21)
				const float weakLimb = static_cast<float>(4.8 * kSqrt2 * 0.005);
				for (int y = 170; y <= 171; ++y)
					for (int x = 242; x <= 243; ++x)
						borderCur[static_cast<size_t>(y) * static_cast<size_t>(wHalf) + static_cast<size_t>(x)] = 0.25f + weakLimb;
				stampDisc(borderCur, 252.0f, 172.0f, 2.5f, 0.90f); // Interior block (31, 21) stays hard-masked
				// High-SNR compact 4x4 jersey patch on outer border block (31, 23) abutting interior (31, 22) at y=183 -> rejected!
				for (int y = 184; y <= 187; ++y)
					for (int x = 250; x <= 253; ++x)
						borderCur[static_cast<size_t>(y) * static_cast<size_t>(wHalf) + static_cast<size_t>(x)] = 0.85f;

				ResidualInput bIn = splitIn;
				bIn.lumaCur = borderCur.data();
				bIn.blockLabels = playerOnly.data();
				bIn.p7BlockResX = nullptr;
				bIn.p7BlockResY = nullptr;
				bIn.p7BlockLabels = nullptr;
				bIn.p7GridW = 0;
				bIn.p7GridH = 0;

				ResidualOutput cpuBorderOn, gpuBorderOff, gpuBorderOn;
				Assert::IsTrue(DetectFastObjectBlobs(splitOn, bIn, ws, cpuBorderOn));
				Assert::AreEqual(1u, cpuBorderOn.blobCount);

				GpuResidualInput ginBorderOff, ginBorderOn;
				Assert::IsTrue(uploader.Upload(context.Get(), splitOff, bIn, ginBorderOff, &why));
				ginBorderOff.dtFromPrevSec = 1.0 / kSeqRate;
				std::unique_ptr<GpuReadbackResult> rbBorderOff(new GpuReadbackResult());
				Assert::IsTrue(gpu.RunSync(context.Get(), splitOff, ginBorderOff, *rbBorderOff, 52u));
				Assert::IsTrue(ExtractBlobsFromGpuCells(splitOff, bIn, *rbBorderOff, ws, gpuBorderOff));
				Assert::AreEqual(0u, gpuBorderOff.blobCount,
					L"WARP negative control: disabled border recovery must swallow border ball");

				Assert::IsTrue(uploader.Upload(context.Get(), splitOn, bIn, ginBorderOn, &why));
				ginBorderOn.dtFromPrevSec = 1.0 / kSeqRate;
				std::unique_ptr<GpuReadbackResult> rbBorderOn(new GpuReadbackResult());
				Assert::IsTrue(gpu.RunSync(context.Get(), splitOn, ginBorderOn, *rbBorderOn, 53u));
				Assert::IsTrue(ExtractBlobsFromGpuCells(splitOn, bIn, *rbBorderOn, ws, gpuBorderOn));
				Assert::AreEqual(1u, gpuBorderOn.blobCount,
					L"WARP 1-block border recovery must match CPU (recover >=6-sigma ball, suppress 4.8-sigma limb & interior)");
				Assert::IsTrue(gpuBorderOn.blobs[0].recoveredFromP8Split);
				Assert::IsTrue(std::hypot(gpuBorderOn.blobs[0].cx - cpuBorderOn.blobs[0].cx,
					gpuBorderOn.blobs[0].cy - cpuBorderOn.blobs[0].cy) < 0.05,
					L"WARP 1-block border recovery centroid must match CPU within 0.05 px");
			}
		}

		// =========================================================================
		// Sports Ball GPU Optimization Independent Red-Team Suite (Rule 8):
		//  1. Packed Semi-Planar RG Chroma Parity (NV12 R8+R8G8, P010 R16+R16G16,
		//     R32F+R32G32F) vs Planar R32F & CPU Reference across 1:1 Tile16,
		//     4:2:0 Tile16, 8-DOF Zoom CSResidualAndReduce, Active-Tile-Only
		//     (1:1 & 4:2:0), GPU MAD (asymmetric Cb/Cr channel-swap trap),
		//     Iso-Luma Negative Control, and TGSM Compaction Sign Bit-Exactness.
		//  2. Rule-4 Explicit GpuFailure::InvalidInput Validation, Active-Tile
		//     All-Luma Fast-Path & Per-Tile Flags Negative Controls, and Steady-MAD
		//     Planar<->Packed Format Switch Invalidation + Active-Tile Compatibility.
		//  3. Dedicated 4K60 Low-Bandwidth Hardware GPU Benchmark (GpuHardware+Bench).
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(PackedSemiPlanarRgChromaParityIsoLumaControlAndTgsmSignExactness)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PackedSemiPlanarRgChromaParityIsoLumaControlAndTgsmSignExactness)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"WARP CS 5.0 backend must be available");
			const auto backends = ActiveBackends(rig);

			enum class PackedMode : int
			{
				Nv12Rg8 = 0,  // DXGI_FORMAT_R8_UNORM luma + DXGI_FORMAT_R8G8_UNORM CbCr (8-bit)
				P010Rg16 = 1, // DXGI_FORMAT_R16_UNORM luma + DXGI_FORMAT_R16G16_UNORM CbCr (10-bit MSB << 6)
				FloatRg32 = 2 // DXGI_FORMAT_R32_FLOAT luma + DXGI_FORMAT_R32G32_FLOAT CbCr (raw signed float)
			};

			struct PackedTripletResources
			{
				std::vector<float> mYP, mYC, mYN;
				std::vector<float> mCbP, mCbC, mCbN;
				std::vector<float> mCrP, mCrC, mCrN;
				ComPtr<ID3D11Texture2D> tYP, tYC, tYN;
				ComPtr<ID3D11Texture2D> tCbCrP, tCbCrC, tCbCrN;
				ComPtr<ID3D11ShaderResourceView> sYP, sYC, sYN;
				ComPtr<ID3D11ShaderResourceView> sCbCrP, sCbCrC, sCbCrN;
				int bitDepth = 10;
			};

			auto buildPackedTriplet = [](
				ID3D11Device* dev,
				PackedMode mode,
				int w, int h, int cw, int ch,
				const std::vector<float>& yP, const std::vector<float>& yC, const std::vector<float>& yN,
				const std::vector<float>& cbP, const std::vector<float>& cbC, const std::vector<float>& cbN,
				const std::vector<float>& crP, const std::vector<float>& crC, const std::vector<float>& crN,
				PackedTripletResources& out)
			{
				const size_t nY = static_cast<size_t>(w) * static_cast<size_t>(h);
				const size_t nC = static_cast<size_t>(cw) * static_cast<size_t>(ch);
				out.mYP.resize(nY); out.mYC.resize(nY); out.mYN.resize(nY);
				out.mCbP.resize(nC); out.mCbC.resize(nC); out.mCbN.resize(nC);
				out.mCrP.resize(nC); out.mCrC.resize(nC); out.mCrN.resize(nC);
				out.bitDepth = (mode == PackedMode::Nv12Rg8) ? 8 : 10;

				auto createLumaPlane = [&](
					const std::vector<float>& src,
					std::vector<float>& mirror,
					ComPtr<ID3D11Texture2D>& tex,
					ComPtr<ID3D11ShaderResourceView>& srv)
				{
					D3D11_TEXTURE2D_DESC td = {};
					td.Width = static_cast<UINT>(w);
					td.Height = static_cast<UINT>(h);
					td.MipLevels = 1;
					td.ArraySize = 1;
					td.SampleDesc.Count = 1;
					td.Usage = D3D11_USAGE_IMMUTABLE;
					td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

					D3D11_SUBRESOURCE_DATA sd = {};
					std::vector<uint8_t> raw;
					if (mode == PackedMode::Nv12Rg8)
					{
						td.Format = DXGI_FORMAT_R8_UNORM;
						raw.resize(nY);
						for (size_t i = 0; i < nY; ++i)
						{
							const double u = std::fmin(1.0, std::fmax(0.0, static_cast<double>(src[i])));
							const uint8_t q = static_cast<uint8_t>(std::lround(u * 255.0));
							raw[i] = q;
							mirror[i] = static_cast<float>(static_cast<double>(q) / 255.0);
						}
						sd.pSysMem = raw.data();
						sd.SysMemPitch = static_cast<UINT>(w);
					}
					else if (mode == PackedMode::P010Rg16)
					{
						td.Format = DXGI_FORMAT_R16_UNORM;
						raw.resize(nY * sizeof(uint16_t));
						uint16_t* p16 = reinterpret_cast<uint16_t*>(raw.data());
						for (size_t i = 0; i < nY; ++i)
						{
							const double u = std::fmin(1.0, std::fmax(0.0, static_cast<double>(src[i])));
							const uint16_t code10 = static_cast<uint16_t>(std::lround(u * 1023.0));
							const uint16_t q16 = static_cast<uint16_t>(code10 << 6); // True P010 MSB-aligned 10-bit layout
							p16[i] = q16;
							mirror[i] = static_cast<float>(static_cast<double>(q16) / 65535.0);
						}
						sd.pSysMem = raw.data();
						sd.SysMemPitch = static_cast<UINT>(static_cast<size_t>(w) * sizeof(uint16_t));
					}
					else
					{
						td.Format = DXGI_FORMAT_R32_FLOAT;
						mirror = src;
						sd.pSysMem = mirror.data();
						sd.SysMemPitch = static_cast<UINT>(static_cast<size_t>(w) * sizeof(float));
					}
					Assert::IsTrue(SUCCEEDED(dev->CreateTexture2D(&td, &sd, &tex)), L"CreateTexture2D luma plane");
					Assert::IsTrue(SUCCEEDED(dev->CreateShaderResourceView(tex.Get(), nullptr, &srv)), L"CreateSRV luma plane");
				};

				auto createPackedChromaPlane = [&](
					const std::vector<float>& srcCb,
					const std::vector<float>& srcCr,
					std::vector<float>& mirrorCb,
					std::vector<float>& mirrorCr,
					ComPtr<ID3D11Texture2D>& tex,
					ComPtr<ID3D11ShaderResourceView>& srv)
				{
					D3D11_TEXTURE2D_DESC td = {};
					td.Width = static_cast<UINT>(cw);
					td.Height = static_cast<UINT>(ch);
					td.MipLevels = 1;
					td.ArraySize = 1;
					td.SampleDesc.Count = 1;
					td.Usage = D3D11_USAGE_IMMUTABLE;
					td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

					D3D11_SUBRESOURCE_DATA sd = {};
					std::vector<uint8_t> raw;
					if (mode == PackedMode::Nv12Rg8)
					{
						td.Format = DXGI_FORMAT_R8G8_UNORM;
						raw.resize(nC * 2u);
						for (size_t i = 0; i < nC; ++i)
						{
							const double uCb = std::fmin(1.0, std::fmax(0.0, static_cast<double>(srcCb[i]) + 0.5));
							const double uCr = std::fmin(1.0, std::fmax(0.0, static_cast<double>(srcCr[i]) + 0.5));
							const uint8_t qCb = static_cast<uint8_t>(std::lround(uCb * 255.0));
							const uint8_t qCr = static_cast<uint8_t>(std::lround(uCr * 255.0));
							raw[2u * i + 0u] = qCb; // Channel R = Cb
							raw[2u * i + 1u] = qCr; // Channel G = Cr
							mirrorCb[i] = static_cast<float>(static_cast<double>(qCb) / 255.0);
							mirrorCr[i] = static_cast<float>(static_cast<double>(qCr) / 255.0);
						}
						sd.pSysMem = raw.data();
						sd.SysMemPitch = static_cast<UINT>(static_cast<size_t>(cw) * 2u);
					}
					else if (mode == PackedMode::P010Rg16)
					{
						td.Format = DXGI_FORMAT_R16G16_UNORM;
						raw.resize(nC * 2u * sizeof(uint16_t));
						uint16_t* p16 = reinterpret_cast<uint16_t*>(raw.data());
						for (size_t i = 0; i < nC; ++i)
						{
							const double uCb = std::fmin(1.0, std::fmax(0.0, static_cast<double>(srcCb[i]) + 0.5));
							const double uCr = std::fmin(1.0, std::fmax(0.0, static_cast<double>(srcCr[i]) + 0.5));
							const uint16_t qCb = static_cast<uint16_t>(static_cast<uint16_t>(std::lround(uCb * 1023.0)) << 6);
							const uint16_t qCr = static_cast<uint16_t>(static_cast<uint16_t>(std::lround(uCr * 1023.0)) << 6);
							p16[2u * i + 0u] = qCb; // Channel R = Cb
							p16[2u * i + 1u] = qCr; // Channel G = Cr
							mirrorCb[i] = static_cast<float>(static_cast<double>(qCb) / 65535.0);
							mirrorCr[i] = static_cast<float>(static_cast<double>(qCr) / 65535.0);
						}
						sd.pSysMem = raw.data();
						sd.SysMemPitch = static_cast<UINT>(static_cast<size_t>(cw) * 2u * sizeof(uint16_t));
					}
					else
					{
						td.Format = DXGI_FORMAT_R32G32_FLOAT;
						raw.resize(nC * 2u * sizeof(float));
						float* pf = reinterpret_cast<float*>(raw.data());
						for (size_t i = 0; i < nC; ++i)
						{
							// Keep raw signed negative/positive floats without +0.5 offset to verify signed float2 RG32F!
							pf[2u * i + 0u] = srcCb[i];
							pf[2u * i + 1u] = srcCr[i];
							mirrorCb[i] = srcCb[i];
							mirrorCr[i] = srcCr[i];
						}
						sd.pSysMem = raw.data();
						sd.SysMemPitch = static_cast<UINT>(static_cast<size_t>(cw) * 2u * sizeof(float));
					}
					Assert::IsTrue(SUCCEEDED(dev->CreateTexture2D(&td, &sd, &tex)), L"CreateTexture2D packed RG chroma plane");
					Assert::IsTrue(SUCCEEDED(dev->CreateShaderResourceView(tex.Get(), nullptr, &srv)), L"CreateSRV packed RG chroma plane");
				};

				createLumaPlane(yP, out.mYP, out.tYP, out.sYP);
				createLumaPlane(yC, out.mYC, out.tYC, out.sYC);
				createLumaPlane(yN, out.mYN, out.tYN, out.sYN);
				createPackedChromaPlane(cbP, crP, out.mCbP, out.mCrP, out.tCbCrP, out.sCbCrP);
				createPackedChromaPlane(cbC, crC, out.mCbC, out.mCrC, out.tCbCrC, out.sCbCrC);
				createPackedChromaPlane(cbN, crN, out.mCbN, out.mCrN, out.tCbCrN, out.sCbCrN);
			};

			// -----------------------------------------------------------------
			// Scene Builder for (a) 1:1 Tile16, (b) 4:2:0 Tile16, (c) 8-DOF Zoom
			// CSResidualAndReduce, and (d) Active-Tile-Only Dispatch(4, 4, 4):
			// 640x384 working luma (10x6 64x64 tiles), 4 balls across all 4 quadrants
			// testing iso-luma (-Cb,+Cr), bright (+Y,+Cb,-Cr), dark (-Y,-Cb,-Cr),
			// and iso-luma (+Cb,+Cr) simultaneously on an asymmetric Cb/Cr court!
			// -----------------------------------------------------------------
			const int hw = 640;
			const int hh = 384;
			const double scale = 2.0;
			CameraModel::Rect pic{ 0, 0, hw * 2, hh * 2 };
			const double picCx = pic.CentreX();
			const double picCy = pic.CentreY();

			CameraModel::Params hTile8Dof;
			hTile8Dof.type = CameraModel::ModelType::Homography;
			hTile8Dof.h[0] = 1.0025; hTile8Dof.h[1] = -0.0018; hTile8Dof.h[2] = -4.50;
			hTile8Dof.h[3] = 0.0014; hTile8Dof.h[4] = 0.9988;  hTile8Dof.h[5] = 1.75;
			hTile8Dof.h[6] = 1.0e-5; hTile8Dof.h[7] = -0.8e-5; hTile8Dof.h[8] = 1.0;

			// Large 8.5% zoom 8-DOF homography: 16 * 0.085 = 1.36 > 0.95 -> fitsSharedTile == false -> CSResidualAndReduce!
			CameraModel::Params hZoom8Dof = hTile8Dof;
			hZoom8Dof.h[0] = 1.085;
			hZoom8Dof.h[4] = 1.085;

			struct FloatScenePlanes
			{
				std::vector<float> yP, yC, yN;
				std::vector<float> cbP, cbC, cbN;
				std::vector<float> crP, crC, crN;
			};

			auto renderFourBallScene = [&](int cw, int ch, const CameraModel::Params& hStep, FloatScenePlanes& sc)
			{
				const size_t nY = static_cast<size_t>(hw) * static_cast<size_t>(hh);
				const size_t nC = static_cast<size_t>(cw) * static_cast<size_t>(ch);
				sc.yP.resize(nY); sc.yC.resize(nY); sc.yN.resize(nY);
				sc.cbP.resize(nC); sc.cbC.resize(nC); sc.cbN.resize(nC);
				sc.crP.resize(nC); sc.crC.resize(nC); sc.crN.resize(nC);

				const double cScaleX = scale * static_cast<double>(hw) / static_cast<double>(cw);
				const double cScaleY = scale * static_cast<double>(hh) / static_cast<double>(ch);
				const CameraModel::Params mapToPrev = InvertHomography(hStep);

				auto evalBgChroma = [&](double wx, double wy, float& ocb, float& ocr)
				{
					// Asymmetric Cb vs Cr spatial texture so R<->G channel swap alters local Sobel/curvature variance!
					ocb = static_cast<float>(0.04 + 0.012 * std::sin(wx * 0.045) * std::cos(wy * 0.050));
					ocr = static_cast<float>(-0.05 + 0.032 * std::cos(wy * 0.075) * std::sin(wx * 0.060));
				};

				std::fill(sc.yP.begin(), sc.yP.end(), 0.50f);
				std::fill(sc.yC.begin(), sc.yC.end(), 0.50f);
				std::fill(sc.yN.begin(), sc.yN.end(), 0.50f);

				for (int chy = 0; chy < ch; ++chy)
				{
					const double csy = (static_cast<double>(chy) + 0.5) * cScaleY;
					for (int chx = 0; chx < cw; ++chx)
					{
						const double csx = (static_cast<double>(chx) + 0.5) * cScaleX;
						const size_t ci = static_cast<size_t>(chy) * static_cast<size_t>(cw) + static_cast<size_t>(chx);
						evalBgChroma(csx, csy, sc.cbP[ci], sc.crP[ci]);
						double pxC = 0.0, pyC = 0.0;
						CameraModel::Apply(mapToPrev, csx - picCx, csy - picCy, &pxC, &pyC);
						evalBgChroma(pxC + picCx, pyC + picCy, sc.cbC[ci], sc.crC[ci]);
						double cxC = 0.0, cyC = 0.0, p2x = 0.0, p2y = 0.0;
						CameraModel::Apply(mapToPrev, csx - picCx, csy - picCy, &cxC, &cyC);
						CameraModel::Apply(mapToPrev, cxC, cyC, &p2x, &p2y);
						evalBgChroma(p2x + picCx, p2y + picCy, sc.cbN[ci], sc.crN[ci]);
					}
				}

				auto stampBall = [&](
					std::vector<float>& py, std::vector<float>& pcb, std::vector<float>& pcr,
					double bxSrc, double bySrc, double radSrc, float by, float dCb, float dCr)
				{
					for (int y = 0; y < hh; ++y)
					{
						const double sy = (static_cast<double>(y) + 0.5) * scale;
						if (std::fabs(sy - bySrc) > radSrc + 3.0) continue;
						for (int x = 0; x < hw; ++x)
						{
							const double sx = (static_cast<double>(x) + 0.5) * scale;
							const double d = std::hypot(sx - bxSrc, sy - bySrc);
							const float a = static_cast<float>(std::fmin(1.0, std::fmax(0.0, (radSrc + 1.0 - d) / scale)));
							if (a > 0.0f)
							{
								const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x);
								py[idx] = py[idx] * (1.0f - a) + by * a;
							}
						}
					}
					const double cPad = std::fmax(cScaleX, cScaleY);
					for (int chy = 0; chy < ch; ++chy)
					{
						const double csy = (static_cast<double>(chy) + 0.5) * cScaleY;
						if (std::fabs(csy - bySrc) > radSrc + cPad + 2.0) continue;
						for (int chx = 0; chx < cw; ++chx)
						{
							const double csx = (static_cast<double>(chx) + 0.5) * cScaleX;
							const double d = std::hypot(csx - bxSrc, csy - bySrc);
							const float a = static_cast<float>(std::fmin(1.0, std::fmax(0.0, (radSrc + 0.5 * cPad - d) / cPad)));
							if (a > 0.0f)
							{
								const size_t ci = static_cast<size_t>(chy) * static_cast<size_t>(cw) + static_cast<size_t>(chx);
								pcb[ci] += dCb * a;
								pcr[ci] += dCr * a;
							}
						}
					}
				};

				// Ball 1 (Tile (128, 64), cur src (320, 192)): EXACT ISO-LUMA (Y == 0.50), (-Cb, +Cr)
				stampBall(sc.yP, sc.cbP, sc.crP, 264.0, 172.0, 7.5, 0.50f, -0.26f, +0.24f);
				stampBall(sc.yC, sc.cbC, sc.crC, 320.0, 192.0, 7.5, 0.50f, -0.26f, +0.24f);
				stampBall(sc.yN, sc.cbN, sc.crN, 376.0, 212.0, 7.5, 0.50f, -0.26f, +0.24f);

				// Ball 2 (Tile (384, 64), cur src (832, 192)): Bright positive luma (Y == 0.92), (+Cb, -Cr)
				stampBall(sc.yP, sc.cbP, sc.crP, 776.0, 172.0, 7.5, 0.92f, +0.20f, -0.18f);
				stampBall(sc.yC, sc.cbC, sc.crC, 832.0, 192.0, 7.5, 0.92f, +0.20f, -0.18f);
				stampBall(sc.yN, sc.cbN, sc.crN, 888.0, 212.0, 7.5, 0.92f, +0.20f, -0.18f);

				// Ball 3 (Tile (128, 256), cur src (320, 576)): Dark negative luma (Y == 0.08), (-Cb, -Cr)
				stampBall(sc.yP, sc.cbP, sc.crP, 264.0, 596.0, 7.5, 0.08f, -0.22f, -0.20f);
				stampBall(sc.yC, sc.cbC, sc.crC, 320.0, 576.0, 7.5, 0.08f, -0.22f, -0.20f);
				stampBall(sc.yN, sc.cbN, sc.crN, 376.0, 556.0, 7.5, 0.08f, -0.22f, -0.20f);

				// Ball 4 (Tile (384, 256), cur src (832, 576)): EXACT ISO-LUMA (Y == 0.50), (+Cb, +Cr)
				stampBall(sc.yP, sc.cbP, sc.crP, 888.0, 596.0, 7.5, 0.50f, +0.25f, +0.22f);
				stampBall(sc.yC, sc.cbC, sc.crC, 832.0, 576.0, 7.5, 0.50f, +0.25f, +0.22f);
				stampBall(sc.yN, sc.cbN, sc.crN, 776.0, 556.0, 7.5, 0.50f, +0.25f, +0.22f);
			};

			FloatScenePlanes sc11Tile, sc420Tile, sc11Zoom, sc420Zoom;
			renderFourBallScene(hw, hh, hTile8Dof, sc11Tile);
			renderFourBallScene(hw / 2, hh / 2, hTile8Dof, sc420Tile);
			renderFourBallScene(hw, hh, hZoom8Dof, sc11Zoom);
			renderFourBallScene(hw / 2, hh / 2, hZoom8Dof, sc420Zoom);

			// 4 compact 64x64 active tiles centered on the 4 balls at Cur:
			const GpuActiveTile fourBallTiles[4] = {
				{ 128u,  64u, 1u, 0u },
				{ 384u,  64u, 1u, 0u },
				{ 128u, 256u, 1u, 0u },
				{ 384u, 256u, 1u, 0u }
			};

			const PackedMode kModes[3] = { PackedMode::Nv12Rg8, PackedMode::P010Rg16, PackedMode::FloatRg32 };

			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				FastObjectGpuUploader uploader;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));

				ResidualWorkspace cpuWs, gpuPackedWs, gpuPlanarWs;
				std::unique_ptr<GpuReadbackResult> rbPacked(new GpuReadbackResult());
				std::unique_ptr<GpuReadbackResult> rbPlanar(new GpuReadbackResult());
				std::unique_ptr<GpuReadbackResult> rbLumaCtrl(new GpuReadbackResult());
				uint64_t fidx = 1000u;

				auto verifyPackedVsPlanarAndCpu = [&](
					PackedMode mode,
					const FloatScenePlanes& srcSc,
					int cw, int ch,
					const CameraModel::Params& hStep,
					bool activeTileMode,
					bool denseFallback)
				{
					PackedTripletResources pk;
					buildPackedTriplet(
						be->device.Get(), mode, hw, hh, cw, ch,
						srcSc.yP, srcSc.yC, srcSc.yN,
						srcSc.cbP, srcSc.cbC, srcSc.cbN,
						srcSc.crP, srcSc.crC, srcSc.crN, pk);

					Config cfg;
					cfg.enabled = true;
					cfg.enableChromaResidual = true;
					cfg.lumaBitDepth = pk.bitDepth;

					ResidualInput mirrorIn;
					mirrorIn.lumaPrev = pk.mYP.data(); mirrorIn.lumaCur = pk.mYC.data(); mirrorIn.lumaNext = pk.mYN.data();
					mirrorIn.cbPrev = pk.mCbP.data();  mirrorIn.cbCur = pk.mCbC.data();  mirrorIn.cbNext = pk.mCbN.data();
					mirrorIn.crPrev = pk.mCrP.data();  mirrorIn.crCur = pk.mCrC.data();  mirrorIn.crNext = pk.mCrN.data();
					mirrorIn.width = hw;
					mirrorIn.height = hh;
					mirrorIn.chromaWidth = (cw == hw && ch == hh) ? 0 : cw;
					mirrorIn.chromaHeight = (cw == hw && ch == hh) ? 0 : ch;
					mirrorIn.sourceScale = static_cast<float>(scale);
					mirrorIn.camPrevToCur = hStep;
					mirrorIn.camCurToNext = hStep;
					mirrorIn.camPrevUsable = true;
					mirrorIn.camNextUsable = true;
					mirrorIn.camSigmaPx = 0.25;
					mirrorIn.picture = pic;
					mirrorIn.uniformGrainSigma = 0.005;
					mirrorIn.uniformChromaGrainSigma = 0.005;

					ResidualOutput cpuOut;
					Assert::IsTrue(DetectFastObjectBlobs(cfg, mirrorIn, cpuWs, cpuOut));
					Assert::AreEqual(4u, cpuOut.blobCount, L"CPU reference must detect all 4 balls (2 iso-luma + bright + dark)");

					// Planar R32_FLOAT GPU reference on the exact dequantized mirror planes:
					GpuResidualInput planarIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, mirrorIn, planarIn, &why));
					planarIn.writeZMap = denseFallback;
					planarIn.writeCellGrid = denseFallback;
					if (activeTileMode)
					{
						planarIn.activeTiles = fourBallTiles;
						planarIn.activeTileCount = 4u;
						planarIn.activeTileCap = 8u;
						planarIn.totalRequestedTiles = 4u;
					}

					// Packed RG semi-planar GPU input (cb*/cr* strictly nullptr, cbCr*Srv bound):
					GpuResidualInput packedIn = planarIn;
					packedIn.lumaPrevSrv = pk.sYP.Get();
					packedIn.lumaCurSrv = pk.sYC.Get();
					packedIn.lumaNextSrv = pk.sYN.Get();
					packedIn.cbPrevSrv = nullptr; packedIn.cbCurSrv = nullptr; packedIn.cbNextSrv = nullptr;
					packedIn.crPrevSrv = nullptr; packedIn.crCurSrv = nullptr; packedIn.crNextSrv = nullptr;
					packedIn.cbCrPrevSrv = pk.sCbCrP.Get();
					packedIn.cbCrCurSrv = pk.sCbCrC.Get();
					packedIn.cbCrNextSrv = pk.sCbCrN.Get();

					// 1. Mandatory In-Test Luma-Only Negative Control on the EXACT same packed SRVs:
					//    Must report chromaUsed == false, packedChromaUsed == false, and miss BOTH iso-luma balls!
					{
						Config lumaOnlyCfg = cfg;
						lumaOnlyCfg.enableChromaResidual = false;
						Assert::IsTrue(gpu.RunSync(be->context.Get(), lumaOnlyCfg, packedIn, *rbLumaCtrl, fidx++));
						Assert::IsFalse(rbLumaCtrl->chromaUsed);
						Assert::IsFalse(rbLumaCtrl->packedChromaUsed);
						ResidualWorkspace lumaCtrlWs;
						ResidualOutput lumaCtrlOut;
						Assert::IsTrue(ExtractBlobsFromGpuCells(lumaOnlyCfg, mirrorIn, *rbLumaCtrl, lumaCtrlWs, lumaCtrlOut));
						Assert::AreEqual(2u, lumaCtrlOut.blobCount,
							L"Luma-only negative control on packed textures must miss both iso-luma colored balls");
						for (uint32_t bi = 0; bi < lumaCtrlOut.blobCount; ++bi)
						{
							Assert::IsTrue(std::hypot(lumaCtrlOut.blobs[bi].cx - 320.0f, lumaCtrlOut.blobs[bi].cy - 192.0f) > 80.0);
							Assert::IsTrue(std::hypot(lumaCtrlOut.blobs[bi].cx - 832.0f, lumaCtrlOut.blobs[bi].cy - 576.0f) > 80.0);
						}
					}

					// 2. Run Planar R32F and Packed RG Chroma and verify exact cell & < 0.03 px centroid parity!
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, planarIn, *rbPlanar, fidx++));
					Assert::IsTrue(rbPlanar->chromaUsed);
					Assert::IsFalse(rbPlanar->packedChromaUsed, L"Planar cb/cr SRVs must report packedChromaUsed == false");

					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, packedIn, *rbPacked, fidx++));
					Assert::AreEqual(static_cast<int>(GpuFailure::None), static_cast<int>(gpu.LastFailure()));
					Assert::IsTrue(rbPacked->chromaUsed, L"Packed cbCr SRVs must report chromaUsed == true");
					Assert::IsTrue(rbPacked->packedChromaUsed, L"Packed cbCr SRVs must report packedChromaUsed == true");
					Assert::AreEqual(activeTileMode, rbPacked->tileOnlyActive);
					if (activeTileMode)
						Assert::AreEqual(4u, rbPacked->dispatchedTileCount);

					// Note: in ActiveTileOnly mode, Prev/Next footprints outside Cur's 4 tiles are static court anyway,
					// so full-frame CPU activeCells == planar activeCells == packed activeCells!
					Assert::AreEqual(rbPlanar->totalActiveCells, rbPacked->totalActiveCells,
						L"Packed RG chroma totalActiveCells must match planar R32_FLOAT exactly");
					Assert::AreEqual(cpuOut.activeCells, rbPacked->totalActiveCells,
						L"Packed RG chroma totalActiveCells must match CPU reference exactly");
					Assert::AreEqual(rbPlanar->cellCount, rbPacked->cellCount);
					Assert::AreEqual(rbPlanar->cellW, rbPacked->cellW);
					Assert::AreEqual(rbPlanar->cellH, rbPacked->cellH);
					Assert::AreEqual(rbPlanar->noiseSigmaEst, rbPacked->noiseSigmaEst, 1e-6f);
					Assert::AreEqual(rbPlanar->noiseSigmaCbEst, rbPacked->noiseSigmaCbEst, 1e-6f);
					Assert::AreEqual(rbPlanar->noiseSigmaCrEst, rbPacked->noiseSigmaCrEst, 1e-6f);

					for (uint32_t ci = 0; ci < rbPacked->cellCount; ++ci)
					{
						Assert::AreEqual(rbPlanar->cells[ci].cellXY, rbPacked->cells[ci].cellXY,
							L"Packed vs planar active cell coordinates must match in exact raster order");
						Assert::AreEqual(rbPlanar->cells[ci].flagsGrow, rbPacked->cells[ci].flagsGrow,
							L"Packed vs planar active cell flags & growCount must match identically");
						Assert::AreEqual(rbPlanar->cells[ci].maxAbsZ, rbPacked->cells[ci].maxAbsZ, 1e-3f);
						Assert::AreEqual(rbPlanar->cells[ci].zCell, rbPacked->cells[ci].zCell, 1e-3f);
					}

					ResidualWorkspace planarWsLocal, packedWsLocal;
					ResidualOutput planarOut, packedOut;
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, mirrorIn, *rbPlanar, planarWsLocal, planarOut));
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, mirrorIn, *rbPacked, packedWsLocal, packedOut));
					Assert::AreEqual(4u, packedOut.blobCount);
					Assert::AreEqual(planarOut.blobCount, packedOut.blobCount);

					// Match 1-to-1 by nearest centroid so equal-SNR quadrant balls swapping sort order in CompareBlobBySnr
					// (FP32 ExtractBlobsFromGpuCells vs FP64 DetectFastObjectBlobs) never cause cross-quadrant index mismatch,
					// while strictly enforcing < 0.03 px centroid parity on every ball!
					bool usedCpu[4] = { false, false, false, false };
					bool usedPlanar[4] = { false, false, false, false };
					for (uint32_t bi = 0; bi < 4u; ++bi)
					{
						const BlobCandidate& pb = packedOut.blobs[bi];
						int bestCpu = -1;
						double bestCpuDist = 1e30;
						int bestPlanar = -1;
						double bestPlanarDist = 1e30;
						for (uint32_t k = 0; k < 4u; ++k)
						{
							if (!usedCpu[k])
							{
								const double d = std::hypot(pb.cx - cpuOut.blobs[k].cx, pb.cy - cpuOut.blobs[k].cy);
								if (d < bestCpuDist) { bestCpuDist = d; bestCpu = static_cast<int>(k); }
							}
							if (!usedPlanar[k])
							{
								const double d = std::hypot(pb.cx - planarOut.blobs[k].cx, pb.cy - planarOut.blobs[k].cy);
								if (d < bestPlanarDist) { bestPlanarDist = d; bestPlanar = static_cast<int>(k); }
							}
						}
						Assert::IsTrue(bestCpu >= 0 && bestPlanar >= 0);
						usedCpu[bestCpu] = true;
						usedPlanar[bestPlanar] = true;
						Assert::IsTrue(bestCpuDist < 0.03, L"Packed RG centroid must match CPU reference within < 0.03 px");
						Assert::IsTrue(bestPlanarDist < 0.03, L"Packed RG centroid must match planar R32F within < 0.03 px");
						Assert::AreEqual(static_cast<int>(cpuOut.blobs[bestCpu].polarity), static_cast<int>(pb.polarity));
						Assert::AreEqual(static_cast<int>(planarOut.blobs[bestPlanar].polarity), static_cast<int>(pb.polarity));
					}
				};

				for (PackedMode mode : kModes)
				{
					// (a) 1:1 CSResidualTile16
					verifyPackedVsPlanarAndCpu(mode, sc11Tile, hw, hh, hTile8Dof, false, false);
					// (b) Native 4:2:0 subsampled chroma CSResidualTile16
					verifyPackedVsPlanarAndCpu(mode, sc420Tile, hw / 2, hh / 2, hTile8Dof, false, false);
					// (c) 8-DOF / large-zoom general path CSResidualAndReduce (1:1 + 4:2:0 + dense writeZMap)
					verifyPackedVsPlanarAndCpu(mode, sc11Zoom, hw, hh, hZoom8Dof, false, false);
					verifyPackedVsPlanarAndCpu(mode, sc420Zoom, hw / 2, hh / 2, hZoom8Dof, false, true);
					// (d) Active-Tile-Only Dispatch(4, 4, N) (1:1 + native 4:2:0 + general writeZMap ActiveTiles)
					verifyPackedVsPlanarAndCpu(mode, sc11Tile, hw, hh, hTile8Dof, true, false);
					verifyPackedVsPlanarAndCpu(mode, sc420Tile, hw / 2, hh / 2, hTile8Dof, true, false);
					verifyPackedVsPlanarAndCpu(mode, sc420Tile, hw / 2, hh / 2, hTile8Dof, true, true);
				}

				// -----------------------------------------------------------------
				// (e) GPU MAD (CSComputeMadAndClear) Packed RG vs Planar R32F Parity
				//     with 4x Asymmetric Cb vs Cr Grain (Adversarial R<->G Swap Trap!)
				// -----------------------------------------------------------------
				for (PackedMode mode : kModes)
				{
					for (int sub420 = 0; sub420 <= 1; ++sub420)
					{
						const int mw = 640;
						const int mh = 384;
						const int mcw = sub420 ? (mw / 2) : mw;
						const int mch = sub420 ? (mh / 2) : mh;
						const size_t mnY = static_cast<size_t>(mw) * static_cast<size_t>(mh);
						const size_t mnC = static_cast<size_t>(mcw) * static_cast<size_t>(mch);

						FloatScenePlanes madSc;
						madSc.yP.resize(mnY); madSc.yC.resize(mnY); madSc.yN.resize(mnY);
						madSc.cbP.resize(mnC); madSc.cbC.resize(mnC); madSc.cbN.resize(mnC);
						madSc.crP.resize(mnC); madSc.crC.resize(mnC); madSc.crN.resize(mnC);

						DetRng rng(2026120401ull + static_cast<uint64_t>(sub420) * 17ull);
						const double kUnitUniform = std::sqrt(12.0);
						auto uNoise = [&]() { return (rng.Uniform01() - 0.5) * kUnitUniform; };

						// Luma sigma = 0.012, Cb sigma = 0.010 (quiet R channel, 2.55 LSB on 8-bit), Cr sigma = 0.048 (4.8x noisy G channel)!
						// Both channels stay well above 8-bit quantFloor (1/255) so left-truncation does not compress the Cr/Cb ratio below 3x.
						for (size_t i = 0; i < mnY; ++i)
						{
							madSc.yP[i] = static_cast<float>(0.50 + uNoise() * 0.012);
							madSc.yC[i] = static_cast<float>(0.50 + uNoise() * 0.012);
							madSc.yN[i] = static_cast<float>(0.50 + uNoise() * 0.012);
						}
						for (size_t i = 0; i < mnC; ++i)
						{
							madSc.cbP[i] = static_cast<float>(0.02 + uNoise() * 0.010);
							madSc.cbC[i] = static_cast<float>(0.02 + uNoise() * 0.010);
							madSc.cbN[i] = static_cast<float>(0.02 + uNoise() * 0.010);
							madSc.crP[i] = static_cast<float>(-0.02 + uNoise() * 0.048);
							madSc.crC[i] = static_cast<float>(-0.02 + uNoise() * 0.048);
							madSc.crN[i] = static_cast<float>(-0.02 + uNoise() * 0.048);
						}

						// Stamp an ISO-LUMA ball whose signal is strictly in Cb (Delta Cb = -0.25, Delta Cr = 0.0)!
						// Under true R=Cb (diffSigmaCb ~ 0.030), |z_Cb| ~ 8.3 (chi2 ~ 69 >> 22.5) -> strongly detected!
						// If R and G were swapped in MAD or Residual, Delta Cb would be divided by diffSigmaCr (~0.144) -> chi2 ~ 3.0 << 22.5 -> MISSED!
						const double cScale = sub420 ? 4.0 : 2.0;
						for (int cy = 0; cy < mch; ++cy)
						{
							const double sy = (static_cast<double>(cy) + 0.5) * cScale;
							for (int cx = 0; cx < mcw; ++cx)
							{
								const double sx = (static_cast<double>(cx) + 0.5) * cScale;
								if (std::hypot(sx - 640.0, sy - 384.0) <= 9.0)
									madSc.cbC[static_cast<size_t>(cy) * static_cast<size_t>(mcw) + static_cast<size_t>(cx)] -= 0.25f;
							}
						}

						PackedTripletResources pkMad;
						buildPackedTriplet(
							be->device.Get(), mode, mw, mh, mcw, mch,
							madSc.yP, madSc.yC, madSc.yN,
							madSc.cbP, madSc.cbC, madSc.cbN,
							madSc.crP, madSc.crC, madSc.crN, pkMad);

						Config madCfg;
						madCfg.enabled = true;
						madCfg.enableChromaResidual = true;
						madCfg.lumaBitDepth = pkMad.bitDepth;

						ResidualInput madMirrorIn;
						madMirrorIn.lumaPrev = pkMad.mYP.data(); madMirrorIn.lumaCur = pkMad.mYC.data(); madMirrorIn.lumaNext = pkMad.mYN.data();
						madMirrorIn.cbPrev = pkMad.mCbP.data();  madMirrorIn.cbCur = pkMad.mCbC.data();  madMirrorIn.cbNext = pkMad.mCbN.data();
						madMirrorIn.crPrev = pkMad.mCrP.data();  madMirrorIn.crCur = pkMad.mCrC.data();  madMirrorIn.crNext = pkMad.mCrN.data();
						madMirrorIn.width = mw;
						madMirrorIn.height = mh;
						madMirrorIn.chromaWidth = sub420 ? mcw : 0;
						madMirrorIn.chromaHeight = sub420 ? mch : 0;
						madMirrorIn.sourceScale = 2.0f;
						madMirrorIn.camPrevToCur = IdentityHomography();
						madMirrorIn.camCurToNext = IdentityHomography();
						madMirrorIn.camPrevUsable = true;
						madMirrorIn.camNextUsable = true;
						madMirrorIn.uniformGrainSigma = -1.0;       // Trigger CSComputeMadAndClear!
						madMirrorIn.uniformChromaGrainSigma = -1.0; // Trigger independent Cb & Cr GPU MAD!

						GpuResidualInput planarMadIn;
						Assert::IsTrue(uploader.Upload(be->context.Get(), madCfg, madMirrorIn, planarMadIn, &why));

						GpuResidualInput packedMadIn = planarMadIn;
						packedMadIn.lumaPrevSrv = pkMad.sYP.Get();
						packedMadIn.lumaCurSrv = pkMad.sYC.Get();
						packedMadIn.lumaNextSrv = pkMad.sYN.Get();
						packedMadIn.cbPrevSrv = nullptr; packedMadIn.cbCurSrv = nullptr; packedMadIn.cbNextSrv = nullptr;
						packedMadIn.crPrevSrv = nullptr; packedMadIn.crCurSrv = nullptr; packedMadIn.crNextSrv = nullptr;
						packedMadIn.cbCrPrevSrv = pkMad.sCbCrP.Get();
						packedMadIn.cbCrCurSrv = pkMad.sCbCrC.Get();
						packedMadIn.cbCrNextSrv = pkMad.sCbCrN.Get();

						Assert::IsTrue(gpu.RunSync(be->context.Get(), madCfg, planarMadIn, *rbPlanar, fidx++));
						Assert::IsTrue(gpu.RunSync(be->context.Get(), madCfg, packedMadIn, *rbPacked, fidx++));

						Assert::IsTrue(rbPacked->packedChromaUsed);
						Assert::IsFalse(rbPlanar->packedChromaUsed);
						Assert::IsFalse(rbPacked->madFellBackToQuant);
						Assert::AreEqual(rbPlanar->madNonZeroSamples, rbPacked->madNonZeroSamples);
						// Note: ComputeChannelMad512 samples 1024 points and caps sMadBuf at 512 via InterlockedAdd.
						// When totalNz > 512, thread-order race picks a 512-subset of the 1024 samples; on discrete quantized
						// inputs (e.g. 8-bit), a sample median can step by 1 exact discrete LSB (1.4826 / (2^B - 1)) plus ~5%
						// finite-population sampling jitter (1e-5f when totalNz <= 512).
						const float qMadStep = (mode == PackedMode::Nv12Rg8)
							? (1.4826f / 255.0f)
							: ((mode == PackedMode::P010Rg16) ? (1.4826f / 1023.0f) : 0.0f);
						const float madTolY  = (rbPlanar->madNonZeroSamples <= 512u) ? 1e-5f : (qMadStep + std::max(1e-4f, 0.05f * rbPlanar->noiseSigmaEst));
						const float madTolCb = (rbPlanar->madNonZeroSamples <= 512u) ? 1e-5f : (qMadStep + std::max(1e-4f, 0.05f * rbPlanar->noiseSigmaCbEst));
						const float madTolCr = (rbPlanar->madNonZeroSamples <= 512u) ? 1e-5f : (qMadStep + std::max(1e-4f, 0.05f * rbPlanar->noiseSigmaCrEst));
						Assert::AreEqual(rbPlanar->noiseSigmaEst, rbPacked->noiseSigmaEst, madTolY);
						Assert::AreEqual(rbPlanar->noiseSigmaCbEst, rbPacked->noiseSigmaCbEst, madTolCb,
							L"CSComputeMadAndClear packed noiseSigmaCbEst must match planar R32F within 1-LSB + 512-of-1024 MAD sampling bound");
						Assert::AreEqual(rbPlanar->noiseSigmaCrEst, rbPacked->noiseSigmaCrEst, madTolCr,
							L"CSComputeMadAndClear packed noiseSigmaCrEst must match planar R32F within 1-LSB + 512-of-1024 MAD sampling bound");
						Assert::IsTrue(rbPacked->noiseSigmaCrEst > 3.0f * rbPacked->noiseSigmaCbEst,
							L"CSComputeMadAndClear must keep Channel R (Cb) and Channel G (Cr) noise estimates distinct");
						Assert::AreEqual(rbPlanar->totalActiveCells, rbPacked->totalActiveCells);
						Assert::IsTrue(rbPacked->totalActiveCells >= 1u,
							L"Cb-only iso-luma ball on quiet-Cb / noisy-Cr background must be detected (proves R=Cb, G=Cr)");

						ResidualOutput madPlanarOut, madPackedOut;
						Assert::IsTrue(ExtractBlobsFromGpuCells(madCfg, madMirrorIn, *rbPlanar, gpuPlanarWs, madPlanarOut));
						Assert::IsTrue(ExtractBlobsFromGpuCells(madCfg, madMirrorIn, *rbPacked, gpuPackedWs, madPackedOut));
						Assert::AreEqual(1u, madPackedOut.blobCount);
						Assert::AreEqual(madPlanarOut.blobCount, madPackedOut.blobCount);
						Assert::IsTrue(std::hypot(madPackedOut.blobs[0].cx - madPlanarOut.blobs[0].cx,
							madPackedOut.blobs[0].cy - madPlanarOut.blobs[0].cy) < 0.03);
					}
				}

				// -----------------------------------------------------------------
				// TGSM Compaction Sign & Polarity Bit-Exactness Trap:
				// Exercises diluted matched-filter streak cells (+Y, -Y, (+Cb,-Cr),
				// (-Cb,-Cr)), strong bright/dark/opposite-chroma seed balls, intra-cell
				// bipolar zero-sum dipole cancellation, and opposite-temporal-polarity
				// rejection across 1:1 & 4:2:0, Full-Frame & Active-Tile-Only!
				// -----------------------------------------------------------------
				for (PackedMode mode : { PackedMode::P010Rg16, PackedMode::FloatRg32 })
				{
					for (int sub420 = 0; sub420 <= 1; ++sub420)
					{
						const int tw = 320;
						const int th = 320; // H_pic = 640 src px -> d_max = 0.03 * 640 = 19.2 src px (keeps 2-cell 4:2:0 streak blobs <= d_max)
						const int tcw = sub420 ? (tw / 2) : tw;
						const int tch = sub420 ? (th / 2) : th;
						const size_t tnY = static_cast<size_t>(tw) * static_cast<size_t>(th);
						const size_t tnC = static_cast<size_t>(tcw) * static_cast<size_t>(tch);

						FloatScenePlanes tgSc;
						tgSc.yP.assign(tnY, 0.50f); tgSc.yC.assign(tnY, 0.50f); tgSc.yN.assign(tnY, 0.50f);
						tgSc.cbP.assign(tnC, 0.0f); tgSc.cbC.assign(tnC, 0.0f); tgSc.cbN.assign(tnC, 0.0f);
						tgSc.crP.assign(tnC, 0.0f); tgSc.crC.assign(tnC, 0.0f); tgSc.crN.assign(tnC, 0.0f);

						auto stampCellLuma = [&](int cellX, int cellY, float dY)
						{
							for (int dy = 0; dy < 4; ++dy)
								for (int dx = 0; dx < 4; ++dx)
									tgSc.yC[static_cast<size_t>(cellY * 4 + dy) * static_cast<size_t>(tw) + static_cast<size_t>(cellX * 4 + dx)] += dY;
						};
						auto stampCellChromaBlock = [&](int cellX, int cellY, int cellsSpan, float dCb, float dCr)
						{
							const int px0 = cellX * 4;
							const int py0 = cellY * 4;
							const int px1 = (cellX + cellsSpan) * 4;
							const int py1 = (cellY + cellsSpan) * 4;
							const int cx0 = sub420 ? (px0 / 2) : px0;
							const int cy0 = sub420 ? (py0 / 2) : py0;
							const int cx1 = sub420 ? (px1 / 2) : px1;
							const int cy1 = sub420 ? (py1 / 2) : py1;
							for (int cy = cy0; cy < cy1; ++cy)
								for (int cx = cx0; cx < cx1; ++cx)
								{
									const size_t idx = static_cast<size_t>(cy) * static_cast<size_t>(tcw) + static_cast<size_t>(cx);
									tgSc.cbC[idx] += dCb;
									tgSc.crC[idx] += dCr;
								}
						};

						// 1. Tile (0, 0): Diluted bright-positive (+Y) streak at cell (4, 4) & diluted dark-negative (-Y) streak at cell (10, 4)
						//    With uniformGrainSigma = 0.010 -> sigmaDiff ~ 0.01415 -> |dY| = 0.026 gives |z| = 1.84 (< 3.0 grow, < 4.0 seed),
						//    while 4x4 cell sum gives zCell = +7.35 and -7.35 (IsStreakTrigger == true, GrowCount == 0)!
						stampCellLuma(4, 4, +0.026f);
						stampCellLuma(10, 4, -0.026f);

						// 2. Tile (1, 0) [x=64..127]: Diluted iso-luma (+Cb, -Cr) streak at cell (18, 4) and (-Cb, -Cr) streak at cell (26, 4)
						//    |dCb|=|dCr|=0.026 -> per-pixel chi2 ~ 6.76 (< 14.3 grow, < 22.46 seed), cellChi2 >= 65.0 >= 22.46!
						stampCellChromaBlock(18, 4, 2, +0.026f, -0.026f);
						stampCellChromaBlock(26, 4, 2, -0.026f, -0.026f);

						// 3. Tile (2, 0) [x=128..191]: Strong positive (+Y,+Cb,-Cr) seed at (34, 4), strong negative (-Y,-Cb,+Cr) seed at (42, 4)
						stampCellLuma(34, 4, +0.36f);
						stampCellChromaBlock(34, 4, 1, +0.22f, -0.20f);
						stampCellLuma(42, 4, -0.36f);
						stampCellChromaBlock(42, 4, 1, -0.22f, +0.20f);

						// 4. Tile (3, 1) [x=192..255, y=64..127]:
						//    Trap A at cell (52, 20): Intra-cell bipolar zero-sum dipole (+0.026 top half, -0.026 bottom half on Y/Cb/Cr).
						//    Signed TGSM matched-filter sum cancels to 0.0 -> MUST NOT activate!
						for (int dy = 0; dy < 4; ++dy)
						{
							const float sgn = (dy < 2) ? +1.0f : -1.0f;
							for (int dx = 0; dx < 4; ++dx)
								tgSc.yC[static_cast<size_t>(20 * 4 + dy) * static_cast<size_t>(tw) + static_cast<size_t>(52 * 4 + dx)] += sgn * 0.026f;
						}
						if (!sub420)
						{
							for (int dy = 0; dy < 4; ++dy)
							{
								const float sgn = (dy < 2) ? +1.0f : -1.0f;
								for (int dx = 0; dx < 4; ++dx)
								{
									const size_t ci = static_cast<size_t>(20 * 4 + dy) * static_cast<size_t>(tcw) + static_cast<size_t>(52 * 4 + dx);
									tgSc.cbC[ci] += sgn * 0.026f;
									tgSc.crC[ci] -= sgn * 0.026f;
								}
							}
						}

						//    Trap B at cell (60, 20): Temporal opposite-polarity distractor (Prev < Cur < Next -> cur-prev > 0, cur-next < 0).
						//    3-frame same-polarity gate (posY/negY/posCb/negCb/posCr/negCr) MUST reject to 0!
						for (int dy = 0; dy < 4; ++dy)
						{
							for (int dx = 0; dx < 4; ++dx)
							{
								const size_t yi = static_cast<size_t>(20 * 4 + dy) * static_cast<size_t>(tw) + static_cast<size_t>(60 * 4 + dx);
								tgSc.yP[yi] = 0.20f;
								tgSc.yC[yi] = 0.50f;
								tgSc.yN[yi] = 0.80f;
							}
						}
						for (int cy = (sub420 ? 40 : 80); cy < (sub420 ? 42 : 84); ++cy)
						{
							for (int cx = (sub420 ? 120 : 240); cx < (sub420 ? 122 : 244); ++cx)
							{
								const size_t ci = static_cast<size_t>(cy) * static_cast<size_t>(tcw) + static_cast<size_t>(cx);
								tgSc.cbP[ci] = -0.22f; tgSc.cbC[ci] = 0.0f; tgSc.cbN[ci] = +0.22f;
								tgSc.crP[ci] = +0.22f; tgSc.crC[ci] = 0.0f; tgSc.crN[ci] = -0.22f;
							}
						}

						PackedTripletResources pkTg;
						buildPackedTriplet(
							be->device.Get(), mode, tw, th, tcw, tch,
							tgSc.yP, tgSc.yC, tgSc.yN,
							tgSc.cbP, tgSc.cbC, tgSc.cbN,
							tgSc.crP, tgSc.crC, tgSc.crN, pkTg);

						Config tgCfg;
						tgCfg.enabled = true;
						tgCfg.enableChromaResidual = true;
						tgCfg.lumaBitDepth = pkTg.bitDepth;

						ResidualInput tgIn;
						tgIn.lumaPrev = pkTg.mYP.data(); tgIn.lumaCur = pkTg.mYC.data(); tgIn.lumaNext = pkTg.mYN.data();
						tgIn.cbPrev = pkTg.mCbP.data();  tgIn.cbCur = pkTg.mCbC.data();  tgIn.cbNext = pkTg.mCbN.data();
						tgIn.crPrev = pkTg.mCrP.data();  tgIn.crCur = pkTg.mCrC.data();  tgIn.crNext = pkTg.mCrN.data();
						tgIn.width = tw;
						tgIn.height = th;
						tgIn.chromaWidth = sub420 ? tcw : 0;
						tgIn.chromaHeight = sub420 ? tch : 0;
						tgIn.sourceScale = 2.0f;
						tgIn.camPrevToCur = IdentityHomography();
						tgIn.camCurToNext = IdentityHomography();
						tgIn.camPrevUsable = true;
						tgIn.camNextUsable = true;
						tgIn.uniformGrainSigma = 0.010;
						tgIn.uniformChromaGrainSigma = 0.010;

						ResidualOutput tgCpuOut;
						Assert::IsTrue(DetectFastObjectBlobs(tgCfg, tgIn, cpuWs, tgCpuOut));

						GpuResidualInput tgPlanarIn;
						Assert::IsTrue(uploader.Upload(be->context.Get(), tgCfg, tgIn, tgPlanarIn, &why));

						GpuResidualInput tgPackedIn = tgPlanarIn;
						tgPackedIn.lumaPrevSrv = pkTg.sYP.Get();
						tgPackedIn.lumaCurSrv = pkTg.sYC.Get();
						tgPackedIn.lumaNextSrv = pkTg.sYN.Get();
						tgPackedIn.cbPrevSrv = nullptr; tgPackedIn.cbCurSrv = nullptr; tgPackedIn.cbNextSrv = nullptr;
						tgPackedIn.crPrevSrv = nullptr; tgPackedIn.crCurSrv = nullptr; tgPackedIn.crNextSrv = nullptr;
						tgPackedIn.cbCrPrevSrv = pkTg.sCbCrP.Get();
						tgPackedIn.cbCrCurSrv = pkTg.sCbCrC.Get();
						tgPackedIn.cbCrNextSrv = pkTg.sCbCrN.Get();

						const GpuActiveTile tgTiles[4] = {
							{   0u,  0u, 1u, 0u },
							{  64u,  0u, 1u, 0u },
							{ 128u,  0u, 1u, 0u },
							{ 192u, 64u, 1u, 0u }
						};

						for (int tilePass = 0; tilePass <= 1; ++tilePass)
						{
							GpuResidualInput runPlanar = tgPlanarIn;
							GpuResidualInput runPacked = tgPackedIn;
							if (tilePass == 1)
							{
								runPlanar.activeTiles = tgTiles;
								runPlanar.activeTileCount = 4u;
								runPlanar.activeTileCap = 8u;
								runPlanar.totalRequestedTiles = 4u;
								runPacked.activeTiles = tgTiles;
								runPacked.activeTileCount = 4u;
								runPacked.activeTileCap = 8u;
								runPacked.totalRequestedTiles = 4u;
							}

							Assert::IsTrue(gpu.RunSync(be->context.Get(), tgCfg, runPlanar, *rbPlanar, fidx++));
							Assert::IsTrue(gpu.RunSync(be->context.Get(), tgCfg, runPacked, *rbPacked, fidx++));
							Assert::IsTrue(rbPacked->packedChromaUsed);
							Assert::AreEqual(tgCpuOut.activeCells, rbPacked->totalActiveCells,
								L"TGSM compaction active cell count must match CPU reference across all polarity/streak/trap cells");
							Assert::AreEqual(rbPlanar->totalActiveCells, rbPacked->totalActiveCells);

							const uint32_t cellGridW = static_cast<uint32_t>(tw / kCellSizeHalfPx);
							bool sawPosYStreak = false;
							bool sawNegYStreak = false;
							bool sawPosNegChromaStreak = false;
							bool sawNegNegChromaStreak = false;
							for (uint32_t ci = 0; ci < rbPacked->cellCount; ++ci)
							{
								const GpuActiveCell& gc = rbPacked->cells[ci];
								const GpuActiveCell& pc = rbPlanar->cells[ci];
								Assert::AreEqual(pc.cellXY, gc.cellXY);
								Assert::AreEqual(pc.flagsGrow, gc.flagsGrow);
								Assert::AreEqual(pc.maxAbsZ, gc.maxAbsZ, 1e-4f);
								Assert::AreEqual(pc.zCell, gc.zCell, 1e-4f);

								// Verify Traps A (52, 20) and B (60, 20) NEVER activate!
								Assert::IsFalse(gc.CellX() == 52u && gc.CellY() == 20u,
									L"TGSM bipolar zero-sum cell (52, 20) must cancel to 0 and never activate");
								Assert::IsFalse(gc.CellX() == 60u && gc.CellY() == 20u,
									L"Temporal opposite-polarity cell (60, 20) must be rejected by same-polarity mask");

								const uint32_t linIdx = gc.CellY() * cellGridW + gc.CellX();
								const CellDescriptor& cc = cpuWs.cells[linIdx];
								Assert::AreEqual(static_cast<uint32_t>(cc.growCount), gc.GrowCount());
								Assert::AreEqual(static_cast<uint32_t>(cc.flags), gc.Flags());
								const float cpuPeak = std::max(cc.maxAbsZ, std::sqrt(std::max(0.0f, cc.maxChi2)));
								Assert::AreEqual(cpuPeak, gc.maxAbsZ, 0.02f);
								Assert::AreEqual(cc.zCell, gc.zCell, 0.02f,
									L"TGSM compacted signed zCell must match CPU reference (catches negative sign loss)");

								if (gc.CellX() == 4u && gc.CellY() == 4u)
								{
									Assert::IsTrue(gc.IsStreakTrigger() && gc.GrowCount() == 0u && gc.zCell > +6.0f);
									sawPosYStreak = true;
								}
								if (gc.CellX() == 10u && gc.CellY() == 4u)
								{
									Assert::IsTrue(gc.IsStreakTrigger() && gc.GrowCount() == 0u && gc.zCell < -6.0f);
									sawNegYStreak = true;
								}
								if (gc.CellX() == 18u && gc.CellY() == 4u)
								{
									Assert::IsTrue(gc.IsStreakTrigger() && std::fabs(gc.zCell) < 1e-3f);
									sawPosNegChromaStreak = true;
								}
								if (gc.CellX() == 26u && gc.CellY() == 4u)
								{
									Assert::IsTrue(gc.IsStreakTrigger() && std::fabs(gc.zCell) < 1e-3f);
									sawNegNegChromaStreak = true;
								}
							}
							Assert::IsTrue(sawPosYStreak && sawNegYStreak && sawPosNegChromaStreak && sawNegNegChromaStreak,
								L"All 4 diluted TGSM matched-filter streak cells (+Y, -Y, (+Cb,-Cr), (-Cb,-Cr)) must trigger cleanly");

							ResidualWorkspace tgGpuWs;
							ResidualOutput tgGpuOut;
							Assert::IsTrue(ExtractBlobsFromGpuCells(tgCfg, tgIn, *rbPacked, tgGpuWs, tgGpuOut));
							Assert::AreEqual(tgCpuOut.blobCount, tgGpuOut.blobCount);
							std::vector<bool> matchedTg(tgCpuOut.blobCount, false);
							for (uint32_t bi = 0; bi < tgGpuOut.blobCount; ++bi)
							{
								const BlobCandidate& gb = tgGpuOut.blobs[bi];
								int bestIdx = -1;
								double bestDist = 1e30;
								for (uint32_t k = 0; k < tgCpuOut.blobCount; ++k)
								{
									if (!matchedTg[k])
									{
										const double d = std::hypot(gb.cx - tgCpuOut.blobs[k].cx, gb.cy - tgCpuOut.blobs[k].cy);
										if (d < bestDist) { bestDist = d; bestIdx = static_cast<int>(k); }
									}
								}
								Assert::IsTrue(bestIdx >= 0 && bestDist < 0.03,
									L"TGSM compacted blob centroid must match CPU reference 1-to-1 within < 0.03 px");
								matchedTg[static_cast<size_t>(bestIdx)] = true;
								Assert::AreEqual(static_cast<int>(tgCpuOut.blobs[bestIdx].polarity), static_cast<int>(gb.polarity));
								Assert::AreEqual(tgCpuOut.blobs[bestIdx].cbContrast, gb.cbContrast, 1e-3f);
								Assert::AreEqual(tgCpuOut.blobs[bestIdx].crContrast, gb.crContrast, 1e-3f);
							}
						}
					}
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(PackedChromaAndActiveTileRule4ValidationLumaFastPathAndMadInvalidation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PackedChromaAndActiveTileRule4ValidationLumaFastPathAndMadInvalidation)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"WARP CS 5.0 backend must be available");
			const auto backends = ActiveBackends(rig);

			auto makeSolidSrv = [](
				ID3D11Device* dev,
				int w, int h,
				DXGI_FORMAT fmt,
				uint32_t bytesPerPx,
				ComPtr<ID3D11Texture2D>& outTex,
				ComPtr<ID3D11ShaderResourceView>& outSrv)
			{
				std::vector<uint8_t> raw(static_cast<size_t>(w) * static_cast<size_t>(h) * static_cast<size_t>(bytesPerPx), 128u);
				D3D11_TEXTURE2D_DESC td = {};
				td.Width = static_cast<UINT>(w);
				td.Height = static_cast<UINT>(h);
				td.MipLevels = 1;
				td.ArraySize = 1;
				td.Format = fmt;
				td.SampleDesc.Count = 1;
				td.Usage = D3D11_USAGE_IMMUTABLE;
				td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				D3D11_SUBRESOURCE_DATA sd = {};
				sd.pSysMem = raw.data();
				sd.SysMemPitch = static_cast<UINT>(w) * bytesPerPx;
				Assert::IsTrue(SUCCEEDED(dev->CreateTexture2D(&td, &sd, &outTex)));
				Assert::IsTrue(SUCCEEDED(dev->CreateShaderResourceView(outTex.Get(), nullptr, &outSrv)));
			};

			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				FastObjectGpuUploader uploader;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));

				const int w = 320;
				const int h = 192;
				const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
				std::vector<float> flatY(n, 0.50f);
				std::vector<float> flatC(n, 0.0f);

				Config cfg;
				cfg.enabled = true;
				cfg.enableChromaResidual = true;

				ResidualInput baseCpu;
				baseCpu.lumaPrev = flatY.data(); baseCpu.lumaCur = flatY.data(); baseCpu.lumaNext = flatY.data();
				baseCpu.cbPrev = flatC.data();   baseCpu.cbCur = flatC.data();   baseCpu.cbNext = flatC.data();
				baseCpu.crPrev = flatC.data();   baseCpu.crCur = flatC.data();   baseCpu.crNext = flatC.data();
				baseCpu.width = w;
				baseCpu.height = h;
				baseCpu.sourceScale = 2.0f;
				baseCpu.camPrevToCur = IdentityHomography();
				baseCpu.camCurToNext = IdentityHomography();
				baseCpu.camPrevUsable = true;
				baseCpu.camNextUsable = true;
				baseCpu.uniformGrainSigma = 0.005;
				baseCpu.uniformChromaGrainSigma = 0.005;

				GpuResidualInput validPlanarIn;
				Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, baseCpu, validPlanarIn, &why));

				ComPtr<ID3D11Texture2D> tRg8P, tRg8C, tRg8N, tR8, tR32F, tRgba8;
				ComPtr<ID3D11ShaderResourceView> sRg8P, sRg8C, sRg8N, sR8, sR32F, sRgba8;
				makeSolidSrv(be->device.Get(), w, h, DXGI_FORMAT_R8G8_UNORM, 2u, tRg8P, sRg8P);
				makeSolidSrv(be->device.Get(), w, h, DXGI_FORMAT_R8G8_UNORM, 2u, tRg8C, sRg8C);
				makeSolidSrv(be->device.Get(), w, h, DXGI_FORMAT_R8G8_UNORM, 2u, tRg8N, sRg8N);
				makeSolidSrv(be->device.Get(), w, h, DXGI_FORMAT_R8_UNORM, 1u, tR8, sR8);
				makeSolidSrv(be->device.Get(), w, h, DXGI_FORMAT_R32_FLOAT, 4u, tR32F, sR32F);
				makeSolidSrv(be->device.Get(), w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 4u, tRgba8, sRgba8);

				GpuResidualInput validPackedIn = validPlanarIn;
				validPackedIn.cbPrevSrv = nullptr; validPackedIn.cbCurSrv = nullptr; validPackedIn.cbNextSrv = nullptr;
				validPackedIn.crPrevSrv = nullptr; validPackedIn.crCurSrv = nullptr; validPackedIn.crNextSrv = nullptr;
				validPackedIn.cbCrPrevSrv = sRg8P.Get();
				validPackedIn.cbCrCurSrv = sRg8C.Get();
				validPackedIn.cbCrNextSrv = sRg8N.Get();

				std::unique_ptr<GpuReadbackResult> rb(new GpuReadbackResult());
				uint64_t fidx = 2000u;

				auto assertInvalidInputRejected = [&](const GpuResidualInput& badIn, const wchar_t* desc)
				{
					// Reset LastFailure to None via a known-good RunSync first so rejection cannot pass on stale failure state!
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, validPackedIn, *rb, fidx++));
					Assert::AreEqual(static_cast<int>(GpuFailure::None), static_cast<int>(gpu.LastFailure()));

					Assert::IsFalse(gpu.Submit(be->context.Get(), cfg, badIn, fidx++), desc);
					Assert::AreEqual(static_cast<int>(GpuFailure::InvalidInput), static_cast<int>(gpu.LastFailure()), desc);
					Assert::IsFalse(gpu.LastError().empty(), desc);
					Assert::AreEqual(0, gpu.PendingCount(), L"Rejected invalid Submit must enqueue 0 ring slots");

					Assert::IsFalse(gpu.RunSync(be->context.Get(), cfg, badIn, *rb, fidx++), desc);
					Assert::AreEqual(static_cast<int>(GpuFailure::InvalidInput), static_cast<int>(gpu.LastFailure()), desc);
					Assert::IsFalse(gpu.LastError().empty(), desc);
				};

				// -----------------------------------------------------------------
				// Part A: Rule-4 Explicit GpuFailure::InvalidInput Validation (Zero Silent Fallbacks!)
				// -----------------------------------------------------------------
				// (a1) 1-channel R8_UNORM bound to cbCr*Srv:
				{
					GpuResidualInput bad = validPackedIn;
					bad.cbCrPrevSrv = sR8.Get(); bad.cbCrCurSrv = sR8.Get(); bad.cbCrNextSrv = sR8.Get();
					assertInvalidInputRejected(bad, L"1-channel R8_UNORM on cbCr*Srv must fail with InvalidInput");
				}
				// (a2) 1-channel R32_FLOAT bound to cbCr*Srv:
				{
					GpuResidualInput bad = validPackedIn;
					bad.cbCrPrevSrv = sR32F.Get(); bad.cbCrCurSrv = sR32F.Get(); bad.cbCrNextSrv = sR32F.Get();
					assertInvalidInputRejected(bad, L"1-channel R32_FLOAT on cbCr*Srv must fail with InvalidInput");
				}
				// (a3) 4-channel R8G8B8A8_UNORM bound to cbCr*Srv (must be strictly 2-channel RG):
				{
					GpuResidualInput bad = validPackedIn;
					bad.cbCrPrevSrv = sRgba8.Get(); bad.cbCrCurSrv = sRgba8.Get(); bad.cbCrNextSrv = sRgba8.Get();
					assertInvalidInputRejected(bad, L"4-channel RGBA8 on cbCr*Srv must fail with InvalidInput");
				}
				// (a4) Valid R8G8_UNORM on Prev/Cur, 1-channel R8_UNORM on Next only (catches Cur-only SRV check!):
				{
					GpuResidualInput bad = validPackedIn;
					bad.cbCrNextSrv = sR8.Get();
					assertInvalidInputRejected(bad, L"1-channel R8_UNORM on cbCrNextSrv alone must fail with InvalidInput");
				}
				// (b1..b3) Incomplete cbCr*Srv triplets:
				{
					GpuResidualInput badMissingNext = validPackedIn;
					badMissingNext.cbCrNextSrv = nullptr;
					assertInvalidInputRejected(badMissingNext, L"Incomplete cbCr*Srv (cbCrNextSrv == nullptr) must fail with InvalidInput");

					GpuResidualInput badMissingPrev = validPackedIn;
					badMissingPrev.cbCrPrevSrv = nullptr;
					assertInvalidInputRejected(badMissingPrev, L"Incomplete cbCr*Srv (cbCrPrevSrv == nullptr) must fail with InvalidInput");

					GpuResidualInput badOnlyNext = validPackedIn;
					badOnlyNext.cbCrPrevSrv = nullptr;
					badOnlyNext.cbCrCurSrv = nullptr;
					assertInvalidInputRejected(badOnlyNext, L"Incomplete cbCr*Srv (only cbCrNextSrv set) must fail with InvalidInput");
				}
				// (c1..c2) Both packed cbCr*Srv AND planar cb*/cr* SRVs supplied simultaneously:
				{
					GpuResidualInput badBothAll = validPlanarIn;
					badBothAll.cbCrPrevSrv = sRg8P.Get();
					badBothAll.cbCrCurSrv = sRg8C.Get();
					badBothAll.cbCrNextSrv = sRg8N.Get();
					assertInvalidInputRejected(badBothAll, L"Simultaneous packed cbCr*Srv and planar cb*/cr* SRVs must fail with InvalidInput");

					GpuResidualInput badSinglePlanar = validPackedIn;
					badSinglePlanar.crNextSrv = validPlanarIn.crNextSrv; // Single stray planar pointer!
					assertInvalidInputRejected(badSinglePlanar, L"Packed cbCr*Srv + stray crNextSrv must fail with InvalidInput");
				}
				// (d) activeTileCount > 0 with activeTiles == nullptr:
				{
					GpuResidualInput badNullTiles = validPackedIn;
					badNullTiles.activeTiles = nullptr;
					badNullTiles.activeTileCount = 2u;
					badNullTiles.activeTileCap = 4u;
					assertInvalidInputRejected(badNullTiles, L"activeTileCount > 0 with activeTiles == nullptr must fail with InvalidInput");
				}

				// Verify clean recovery after InvalidInput rejections:
				Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, validPackedIn, *rb, fidx++));
				Assert::AreEqual(static_cast<int>(GpuFailure::None), static_cast<int>(gpu.LastFailure()));

				// -----------------------------------------------------------------
				// Part B: Active-Tile-Only All-Luma Fast-Path (flags = 0 on every tile)
				//         & Per-Tile Flags Bit-0 Negative/Positive Controls (1:1 & 4:2:0)
				// -----------------------------------------------------------------
				for (int sub420 = 0; sub420 <= 1; ++sub420)
				{
					// Use 640x384 working plane (H_pic = 768 src px -> d_max = 0.03 * 768 = 23.04 src px)
					// with compact r_src ~ 4.5 px balls (diameter ~ 9 px << 23.04 px, area >= 12 half-px >= 4)!
					const int bw = 640;
					const int bh = 384;
					const size_t bnY = static_cast<size_t>(bw) * static_cast<size_t>(bh);
					const int cw = sub420 ? (bw / 2) : bw;
					const int ch = sub420 ? (bh / 2) : bh;
					const size_t nC = static_cast<size_t>(cw) * static_cast<size_t>(ch);

					std::vector<float> yZero(bnY, 0.50f);
					std::vector<float> yCur = yZero;
					std::vector<uint8_t> rgZero(nC * 2u, 128u);
					std::vector<uint8_t> rgCur = rgZero;
					std::vector<float> mCbZero(nC, 128.0f / 255.0f), mCrZero(nC, 128.0f / 255.0f);
					std::vector<float> mCbCur = mCbZero, mCrCur = mCrZero;

					// Tile A (0, 0) [working 0..63 x 0..63]: ISO-LUMA colored ball at working (32, 32) -> src (64, 64)
					const double cScale = sub420 ? 4.0 : 2.0;
					for (int cy = 0; cy < ch; ++cy)
					{
						const double sy = (static_cast<double>(cy) + 0.5) * cScale;
						for (int cx = 0; cx < cw; ++cx)
						{
							const double sx = (static_cast<double>(cx) + 0.5) * cScale;
							if (std::hypot(sx - 64.0, sy - 64.0) <= 5.0)
							{
								const size_t ci = static_cast<size_t>(cy) * static_cast<size_t>(cw) + static_cast<size_t>(cx);
								rgCur[2u * ci + 0u] = 60u;  // Strong negative Cb
								rgCur[2u * ci + 1u] = 196u; // Strong positive Cr
								mCbCur[ci] = 60.0f / 255.0f;
								mCrCur[ci] = 196.0f / 255.0f;
							}
						}
					}

					// Tile B (192, 64) [working 192..255 x 64..127]: Bright LUMA-ONLY ball at working (224, 96) -> src (448, 192)
					// r_working = 2.0 (13 half-res px >= 4 Nyquist floor; 2*r_est ~ 7.3 src px << d_max = 23.04 src px)!
					for (int y = 94; y <= 98; ++y)
						for (int x = 222; x <= 226; ++x)
							if ((x - 224) * (x - 224) + (y - 96) * (y - 96) <= 4)
								yCur[static_cast<size_t>(y) * static_cast<size_t>(bw) + static_cast<size_t>(x)] = 0.92f;

					ResidualInput tileCpuIn = baseCpu;
					tileCpuIn.width = bw;
					tileCpuIn.height = bh;
					tileCpuIn.lumaPrev = yZero.data();
					tileCpuIn.lumaCur = yCur.data();
					tileCpuIn.lumaNext = yZero.data();
					tileCpuIn.cbPrev = mCbZero.data(); tileCpuIn.cbCur = mCbCur.data(); tileCpuIn.cbNext = mCbZero.data();
					tileCpuIn.crPrev = mCrZero.data(); tileCpuIn.crCur = mCrCur.data(); tileCpuIn.crNext = mCrZero.data();
					tileCpuIn.chromaWidth = sub420 ? cw : 0;
					tileCpuIn.chromaHeight = sub420 ? ch : 0;

					Config tileCfg;
					tileCfg.enabled = true;
					tileCfg.enableChromaResidual = true;
					tileCfg.lumaBitDepth = 8;

					// Verify CPU reference fixture itself detects 1 luma ball (luma-only) and 2 balls (chroma-enabled):
					ResidualWorkspace refWs;
					ResidualOutput cpuLumaRef, cpuChromaRef;
					Config tileLumaRefCfg = tileCfg;
					tileLumaRefCfg.enableChromaResidual = false;
					Assert::IsTrue(DetectFastObjectBlobs(tileLumaRefCfg, tileCpuIn, refWs, cpuLumaRef));
					Assert::AreEqual(1u, cpuLumaRef.blobCount, L"Fixture sanity: CPU luma-only must accept Tile B's compact ball");
					Assert::IsTrue(DetectFastObjectBlobs(tileCfg, tileCpuIn, refWs, cpuChromaRef));
					Assert::AreEqual(2u, cpuChromaRef.blobCount, L"Fixture sanity: CPU chroma must accept both Tile A and Tile B balls");

					GpuResidualInput gPlanar;
					Assert::IsTrue(uploader.Upload(be->context.Get(), tileCfg, tileCpuIn, gPlanar, &why));

					// Create packed R8G8_UNORM SRVs for the same scene:
					auto makeRg8Tex = [&](const std::vector<uint8_t>& bytes, ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>& srv)
					{
						D3D11_TEXTURE2D_DESC td = {};
						td.Width = static_cast<UINT>(cw);
						td.Height = static_cast<UINT>(ch);
						td.MipLevels = 1; td.ArraySize = 1;
						td.Format = DXGI_FORMAT_R8G8_UNORM;
						td.SampleDesc.Count = 1;
						td.Usage = D3D11_USAGE_IMMUTABLE;
						td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
						D3D11_SUBRESOURCE_DATA sd = { bytes.data(), static_cast<UINT>(cw * 2), 0u };
						Assert::IsTrue(SUCCEEDED(be->device->CreateTexture2D(&td, &sd, &tex)));
						Assert::IsTrue(SUCCEEDED(be->device->CreateShaderResourceView(tex.Get(), nullptr, &srv)));
					};
					ComPtr<ID3D11Texture2D> tC0, tC1;
					ComPtr<ID3D11ShaderResourceView> sC0, sC1;
					makeRg8Tex(rgZero, tC0, sC0);
					makeRg8Tex(rgCur, tC1, sC1);

					GpuResidualInput gPacked = gPlanar;
					gPacked.cbPrevSrv = nullptr; gPacked.cbCurSrv = nullptr; gPacked.cbNextSrv = nullptr;
					gPacked.crPrevSrv = nullptr; gPacked.crCurSrv = nullptr; gPacked.crNextSrv = nullptr;
					gPacked.cbCrPrevSrv = sC0.Get();
					gPacked.cbCrCurSrv = sC1.Get();
					gPacked.cbCrNextSrv = sC0.Get();

					ResidualWorkspace ws;

					// 1) ALL tiles flags = 0 (luma fast-path): skips chroma even though chroma SRVs are bound!
					//    Must report chromaUsed == false, packedChromaUsed == false, miss iso-luma ball in Tile A,
					//    and still detect luma ball in Tile B!
					const GpuActiveTile allLumaTiles[2] = {
						{   0u,  0u, 0u, 0u }, // Tile A: iso-luma ball, flags = 0
						{ 192u, 64u, 0u, 0u }  // Tile B: bright luma ball, flags = 0
					};
					for (int usePacked = 0; usePacked <= 1; ++usePacked)
					{
						GpuResidualInput gin = usePacked ? gPacked : gPlanar;
						gin.activeTiles = allLumaTiles;
						gin.activeTileCount = 2u;
						gin.activeTileCap = 4u;
						gin.totalRequestedTiles = 2u;

						Assert::IsTrue(gpu.RunSync(be->context.Get(), tileCfg, gin, *rb, fidx++));
						Assert::IsTrue(rb->tileOnlyActive);
						Assert::AreEqual(2u, rb->dispatchedTileCount);
						Assert::IsFalse(rb->chromaUsed,
							L"Active-Tile-Only with flags=0 on every tile must skip chroma (chromaUsed == false)");
						Assert::IsFalse(rb->packedChromaUsed,
							L"Active-Tile-Only all-luma fast-path must report packedChromaUsed == false");
						Assert::AreEqual(cpuLumaRef.activeCells, rb->totalActiveCells,
							L"Active-Tile-Only all-luma activeCells must match CPU luma-only reference");

						ResidualOutput outLumaFast;
						Assert::IsTrue(ExtractBlobsFromGpuCells(tileCfg, tileCpuIn, *rb, ws, outLumaFast));
						Assert::AreEqual(1u, outLumaFast.blobCount,
							L"All-luma active tiles must miss iso-luma ball in Tile A while detecting luma ball in Tile B");
						Assert::IsTrue(std::hypot(outLumaFast.blobs[0].cx - 448.0f, outLumaFast.blobs[0].cy - 192.0f) < 1.5);
					}

					// 2) Mixed per-tile flags: Tile A (iso-luma ball) has flags = 0, Tile B (luma ball) has flags = 1!
					//    Batch chromaUsed == true, YET per-tile flags bit 0 keeps Tile A luma-only -> iso-luma ball still missed!
					const GpuActiveTile mixedTiles[2] = {
						{   0u,  0u, 0u, 0u }, // Tile A: iso-luma ball, flags = 0 (must NOT evaluate chroma!)
						{ 192u, 64u, 1u, 0u }  // Tile B: luma ball, flags = 1
					};
					{
						GpuResidualInput ginMixed = gPacked;
						ginMixed.activeTiles = mixedTiles;
						ginMixed.activeTileCount = 2u;
						ginMixed.activeTileCap = 4u;
						ginMixed.totalRequestedTiles = 2u;

						Assert::IsTrue(gpu.RunSync(be->context.Get(), tileCfg, ginMixed, *rb, fidx++));
						Assert::IsTrue(rb->tileOnlyActive && rb->chromaUsed && rb->packedChromaUsed);
						for (uint32_t ci = 0; ci < rb->cellCount; ++ci)
						{
							Assert::IsFalse(rb->cells[ci].CellX() < 16u && rb->cells[ci].CellY() < 16u,
								L"Tile A with flags=0 must not trigger chroma active cells even when Tile B has flags=1");
						}
					}

					// 3) Flipping Tile A's flags to 1 enables chroma on Tile A and detects BOTH balls!
					const GpuActiveTile chromaEnabledTiles[2] = {
						{   0u,  0u, 1u, 0u }, // Tile A: iso-luma ball, flags = 1 -> DETECTED!
						{ 192u, 64u, 0u, 0u }  // Tile B: luma ball, flags = 0 -> DETECTED via luma!
					};
					for (int usePacked = 0; usePacked <= 1; ++usePacked)
					{
						GpuResidualInput gin = usePacked ? gPacked : gPlanar;
						gin.activeTiles = chromaEnabledTiles;
						gin.activeTileCount = 2u;
						gin.activeTileCap = 4u;
						gin.totalRequestedTiles = 2u;

						Assert::IsTrue(gpu.RunSync(be->context.Get(), tileCfg, gin, *rb, fidx++));
						Assert::IsTrue(rb->tileOnlyActive && rb->chromaUsed);
						Assert::AreEqual(usePacked == 1, rb->packedChromaUsed);

						ResidualOutput outBoth;
						Assert::IsTrue(ExtractBlobsFromGpuCells(tileCfg, tileCpuIn, *rb, ws, outBoth));
						Assert::AreEqual(2u, outBoth.blobCount,
							L"Setting flags=1 on Tile A must enable chroma and detect the iso-luma ball alongside Tile B's luma ball");
					}
				}

				// -----------------------------------------------------------------
				// Part C: Steady-MAD Reuse Invalidation on Planar <-> Packed Format
				//         Switches & Active-Tile-Only Mode (incl. flags=0 -> flags=1!)
				// -----------------------------------------------------------------
				{
					const int mw = 640;
					const int mh = 384;
					const size_t mn = static_cast<size_t>(mw) * static_cast<size_t>(mh);

					DetRng rngLow(2026120455ull), rngHigh(2026120466ull);
					const double kUnit = std::sqrt(12.0);

					// Stream 1 (Planar R32F): low chroma grain (0.003) + 1 ball at (320, 192) working -> (640, 384) src
					std::vector<float> yLoP(mn), yLoC(mn), yLoN(mn);
					std::vector<float> cbLoP(mn), cbLoC(mn), cbLoN(mn);
					std::vector<float> crLoP(mn), crLoC(mn), crLoN(mn);
					for (size_t i = 0; i < mn; ++i)
					{
						yLoP[i] = static_cast<float>(0.50 + (rngLow.Uniform01() - 0.5) * kUnit * 0.006);
						yLoC[i] = static_cast<float>(0.50 + (rngLow.Uniform01() - 0.5) * kUnit * 0.006);
						yLoN[i] = static_cast<float>(0.50 + (rngLow.Uniform01() - 0.5) * kUnit * 0.006);
						cbLoP[i] = static_cast<float>((rngLow.Uniform01() - 0.5) * kUnit * 0.003);
						cbLoC[i] = static_cast<float>((rngLow.Uniform01() - 0.5) * kUnit * 0.003);
						cbLoN[i] = static_cast<float>((rngLow.Uniform01() - 0.5) * kUnit * 0.003);
						crLoP[i] = static_cast<float>((rngLow.Uniform01() - 0.5) * kUnit * 0.003);
						crLoC[i] = static_cast<float>((rngLow.Uniform01() - 0.5) * kUnit * 0.003);
						crLoN[i] = static_cast<float>((rngLow.Uniform01() - 0.5) * kUnit * 0.003);
					}

					// Stream 2 (Packed R8G8_UNORM & P010 R16G16_UNORM): 9x higher chroma grain (0.028) + colored ball at working (320, 192)
					std::vector<uint8_t> y8HiP(mn), y8HiC(mn), y8HiN(mn);
					std::vector<uint8_t> rg8HiP(mn * 2u), rg8HiC(mn * 2u), rg8HiN(mn * 2u);
					std::vector<uint16_t> y16HiP(mn), y16HiC(mn), y16HiN(mn);
					std::vector<uint16_t> rg16HiP(mn * 2u), rg16HiC(mn * 2u), rg16HiN(mn * 2u);
					std::vector<float> mYHiP(mn), mYHiC(mn), mYHiN(mn);
					std::vector<float> mCbHiP(mn), mCbHiC(mn), mCbHiN(mn);
					std::vector<float> mCrHiP(mn), mCrHiC(mn), mCrHiN(mn);

					for (size_t i = 0; i < mn; ++i)
					{
						auto quantSample = [&](double base, double sig, uint8_t& o8, uint16_t& o16, float& om)
						{
							const double u = std::fmin(1.0, std::fmax(0.0, base + (rngHigh.Uniform01() - 0.5) * kUnit * sig));
							o8 = static_cast<uint8_t>(std::lround(u * 255.0));
							o16 = static_cast<uint16_t>(static_cast<uint16_t>(std::lround(u * 1023.0)) << 6);
							om = static_cast<float>(static_cast<double>(o8) / 255.0);
						};
						quantSample(0.50, 0.006, y8HiP[i], y16HiP[i], mYHiP[i]);
						quantSample(0.50, 0.006, y8HiC[i], y16HiC[i], mYHiC[i]);
						quantSample(0.50, 0.006, y8HiN[i], y16HiN[i], mYHiN[i]);
						quantSample(0.50, 0.028, rg8HiP[2u * i + 0u], rg16HiP[2u * i + 0u], mCbHiP[i]);
						quantSample(0.50, 0.028, rg8HiC[2u * i + 0u], rg16HiC[2u * i + 0u], mCbHiC[i]);
						quantSample(0.50, 0.028, rg8HiN[2u * i + 0u], rg16HiN[2u * i + 0u], mCbHiN[i]);
						quantSample(0.50, 0.028, rg8HiP[2u * i + 1u], rg16HiP[2u * i + 1u], mCrHiP[i]);
						quantSample(0.50, 0.028, rg8HiC[2u * i + 1u], rg16HiC[2u * i + 1u], mCrHiC[i]);
						quantSample(0.50, 0.028, rg8HiN[2u * i + 1u], rg16HiN[2u * i + 1u], mCrHiN[i]);
					}

					// Stamp ball at working (320, 192) -> inside 64x64 tile (320, 192):
					for (int y = 189; y <= 195; ++y)
					{
						for (int x = 317; x <= 323; ++x)
						{
							if ((x - 320) * (x - 320) + (y - 192) * (y - 192) <= 9)
							{
								const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(mw) + static_cast<size_t>(x);
								yLoC[idx] = 0.92f;
								y8HiC[idx] = 235u;
								y16HiC[idx] = static_cast<uint16_t>(940u << 6);
								mYHiC[idx] = 235.0f / 255.0f;
								rg8HiC[2u * idx + 0u] = 40u;
								rg8HiC[2u * idx + 1u] = 215u;
								rg16HiC[2u * idx + 0u] = static_cast<uint16_t>(160u << 6);
								rg16HiC[2u * idx + 1u] = static_cast<uint16_t>(860u << 6);
								mCbHiC[idx] = 40.0f / 255.0f;
								mCrHiC[idx] = 215.0f / 255.0f;
							}
						}
					}

					auto makeTex2D = [&](DXGI_FORMAT fmt, const void* ptr, UINT pitchBytes,
						ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>& srv)
					{
						D3D11_TEXTURE2D_DESC td = {};
						td.Width = static_cast<UINT>(mw);
						td.Height = static_cast<UINT>(mh);
						td.MipLevels = 1; td.ArraySize = 1;
						td.Format = fmt;
						td.SampleDesc.Count = 1;
						td.Usage = D3D11_USAGE_IMMUTABLE;
						td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
						D3D11_SUBRESOURCE_DATA sd = { ptr, pitchBytes, 0u };
						Assert::IsTrue(SUCCEEDED(be->device->CreateTexture2D(&td, &sd, &tex)));
						Assert::IsTrue(SUCCEEDED(be->device->CreateShaderResourceView(tex.Get(), nullptr, &srv)));
					};

					ComPtr<ID3D11Texture2D> tY8P, tY8C, tY8N, tRg8HiP, tRg8HiC, tRg8HiN;
					ComPtr<ID3D11ShaderResourceView> sY8P, sY8C, sY8N, sRg8HiP, sRg8HiC, sRg8HiN;
					makeTex2D(DXGI_FORMAT_R8_UNORM, y8HiP.data(), static_cast<UINT>(mw), tY8P, sY8P);
					makeTex2D(DXGI_FORMAT_R8_UNORM, y8HiC.data(), static_cast<UINT>(mw), tY8C, sY8C);
					makeTex2D(DXGI_FORMAT_R8_UNORM, y8HiN.data(), static_cast<UINT>(mw), tY8N, sY8N);
					makeTex2D(DXGI_FORMAT_R8G8_UNORM, rg8HiP.data(), static_cast<UINT>(mw * 2), tRg8HiP, sRg8HiP);
					makeTex2D(DXGI_FORMAT_R8G8_UNORM, rg8HiC.data(), static_cast<UINT>(mw * 2), tRg8HiC, sRg8HiC);
					makeTex2D(DXGI_FORMAT_R8G8_UNORM, rg8HiN.data(), static_cast<UINT>(mw * 2), tRg8HiN, sRg8HiN);

					ComPtr<ID3D11Texture2D> tY16P, tY16C, tY16N, tRg16HiP, tRg16HiC, tRg16HiN;
					ComPtr<ID3D11ShaderResourceView> sY16P, sY16C, sY16N, sRg16HiP, sRg16HiC, sRg16HiN;
					makeTex2D(DXGI_FORMAT_R16_UNORM, y16HiP.data(), static_cast<UINT>(mw * 2), tY16P, sY16P);
					makeTex2D(DXGI_FORMAT_R16_UNORM, y16HiC.data(), static_cast<UINT>(mw * 2), tY16C, sY16C);
					makeTex2D(DXGI_FORMAT_R16_UNORM, y16HiN.data(), static_cast<UINT>(mw * 2), tY16N, sY16N);
					makeTex2D(DXGI_FORMAT_R16G16_UNORM, rg16HiP.data(), static_cast<UINT>(mw * 4), tRg16HiP, sRg16HiP);
					makeTex2D(DXGI_FORMAT_R16G16_UNORM, rg16HiC.data(), static_cast<UINT>(mw * 4), tRg16HiC, sRg16HiC);
					makeTex2D(DXGI_FORMAT_R16G16_UNORM, rg16HiN.data(), static_cast<UINT>(mw * 4), tRg16HiN, sRg16HiN);

					Config madReuseCfg;
					madReuseCfg.enabled = true;
					madReuseCfg.enableChromaResidual = true;
					madReuseCfg.enableSteadyMadReuse = true;
					madReuseCfg.lumaBitDepth = 10; // Keep identical lumaBitDepth across Planar <-> Packed switch!

					ResidualInput loPlanarCpu;
					loPlanarCpu.dtFromPrevSec = 1.0 / 60.0;
					loPlanarCpu.lumaPrev = yLoP.data(); loPlanarCpu.lumaCur = yLoC.data(); loPlanarCpu.lumaNext = yLoN.data();
					loPlanarCpu.cbPrev = cbLoP.data();  loPlanarCpu.cbCur = cbLoC.data();  loPlanarCpu.cbNext = cbLoN.data();
					loPlanarCpu.crPrev = crLoP.data();  loPlanarCpu.crCur = crLoC.data();  loPlanarCpu.crNext = crLoN.data();
					loPlanarCpu.width = mw; loPlanarCpu.height = mh;
					loPlanarCpu.sourceScale = 2.0f;
					loPlanarCpu.camPrevToCur = IdentityHomography();
					loPlanarCpu.camCurToNext = IdentityHomography();
					loPlanarCpu.camPrevUsable = true; loPlanarCpu.camNextUsable = true;
					loPlanarCpu.uniformGrainSigma = -1.0;
					loPlanarCpu.uniformChromaGrainSigma = -1.0;

					GpuResidualInput gPlanarLo;
					Assert::IsTrue(uploader.Upload(be->context.Get(), madReuseCfg, loPlanarCpu, gPlanarLo, &why));

					GpuResidualInput gPackedRg8Hi = gPlanarLo;
					gPackedRg8Hi.lumaPrevSrv = sY8P.Get(); gPackedRg8Hi.lumaCurSrv = sY8C.Get(); gPackedRg8Hi.lumaNextSrv = sY8N.Get();
					gPackedRg8Hi.cbPrevSrv = nullptr; gPackedRg8Hi.cbCurSrv = nullptr; gPackedRg8Hi.cbNextSrv = nullptr;
					gPackedRg8Hi.crPrevSrv = nullptr; gPackedRg8Hi.crCurSrv = nullptr; gPackedRg8Hi.crNextSrv = nullptr;
					gPackedRg8Hi.cbCrPrevSrv = sRg8HiP.Get(); gPackedRg8Hi.cbCrCurSrv = sRg8HiC.Get(); gPackedRg8Hi.cbCrNextSrv = sRg8HiN.Get();
					gPackedRg8Hi.allowSteadyMadReuse = true;
					gPackedRg8Hi.dtFromPrevSec = 1.0 / 60.0;

					GpuResidualInput gPackedRg16Hi = gPackedRg8Hi;
					gPackedRg16Hi.lumaPrevSrv = sY16P.Get(); gPackedRg16Hi.lumaCurSrv = sY16C.Get(); gPackedRg16Hi.lumaNextSrv = sY16N.Get();
					gPackedRg16Hi.cbCrPrevSrv = sRg16HiP.Get(); gPackedRg16Hi.cbCrCurSrv = sRg16HiC.Get(); gPackedRg16Hi.cbCrNextSrv = sRg16HiN.Get();

					// 1) Warm Steady MAD on Planar R32F (low 0.003 chroma grain):
					gpu.ResetMadState();
					Assert::IsTrue(gpu.RunSync(be->context.Get(), madReuseCfg, gPlanarLo, *rb, 3000u));
					Assert::IsFalse(rb->madReusedFromPrev);
					Assert::IsFalse(rb->packedChromaUsed);
					const float lowPlanarCbSigma = rb->noiseSigmaCbEst;

					Assert::IsTrue(gpu.RunSync(be->context.Get(), madReuseCfg, gPlanarLo, *rb, 3001u));
					Assert::IsTrue(rb->madReusedFromPrev, L"Steady planar R32F frame must reuse MAD");

					// Mandatory Same-Input Negative Control: reusing low planar chroma sigma (0.003) on high-grain (0.028)
					// packed R8G8_UNORM stream explodes into ClutterOverflow!
					{
						Config noReuseCfg = madReuseCfg;
						noReuseCfg.enableSteadyMadReuse = false;
						GpuResidualInput staleCtrlIn = gPackedRg8Hi;
						staleCtrlIn.allowSteadyMadReuse = false;
						staleCtrlIn.uniformGrainSigma = 0.006;
						staleCtrlIn.uniformChromaGrainSigma = 0.003;
						std::unique_ptr<GpuReadbackResult> rbStaleCtrl(new GpuReadbackResult());
						Assert::IsTrue(gpu.RunSync(be->context.Get(), noReuseCfg, staleCtrlIn, *rbStaleCtrl, 9999u));
						Assert::IsTrue(rbStaleCtrl->clutterOverflow,
							L"Negative control: un-invalidated low planar chroma MAD on high-grain packed stream overflows");
					}

					// Re-warm planar steady MAD at 3010..3011, then switch Planar R32F -> Packed R8G8_UNORM on 3012!
					gpu.ResetMadState();
					Assert::IsTrue(gpu.RunSync(be->context.Get(), madReuseCfg, gPlanarLo, *rb, 3010u));
					Assert::IsTrue(gpu.RunSync(be->context.Get(), madReuseCfg, gPlanarLo, *rb, 3011u));
					Assert::IsTrue(rb->madReusedFromPrev);

					Assert::IsTrue(gpu.RunSync(be->context.Get(), madReuseCfg, gPackedRg8Hi, *rb, 3012u));
					Assert::IsTrue(rb->packedChromaUsed);
					Assert::IsFalse(rb->madReusedFromPrev,
						L"Planar -> Packed chroma switch MUST immediately invalidate steady MAD (never reuse across layout change)");
					Assert::IsFalse(rb->clutterOverflow,
						L"Freshly recomputed packed chroma MAD must prevent clutter overflow on high-grain stream");
					Assert::IsTrue(rb->noiseSigmaCbEst > 4.0f * lowPlanarCbSigma);

					ResidualInput hiMirrorCpu = loPlanarCpu;
					hiMirrorCpu.lumaPrev = mYHiP.data(); hiMirrorCpu.lumaCur = mYHiC.data(); hiMirrorCpu.lumaNext = mYHiN.data();
					hiMirrorCpu.cbPrev = mCbHiP.data();  hiMirrorCpu.cbCur = mCbHiC.data();  hiMirrorCpu.cbNext = mCbHiN.data();
					hiMirrorCpu.crPrev = mCrHiP.data();  hiMirrorCpu.crCur = mCrHiC.data();  hiMirrorCpu.crNext = mCrHiN.data();
					ResidualWorkspace madWs;
					ResidualOutput hiOut;
					Assert::IsTrue(ExtractBlobsFromGpuCells(madReuseCfg, hiMirrorCpu, *rb, madWs, hiOut));
					Assert::AreEqual(1u, hiOut.blobCount, L"Post-switch packed frame must cleanly detect the single ball");

					// Next steady packed frame (3013) reuses the fresh packed MAD:
					Assert::IsTrue(gpu.RunSync(be->context.Get(), madReuseCfg, gPackedRg8Hi, *rb, 3013u));
					Assert::IsTrue(rb->madReusedFromPrev && rb->packedChromaUsed);

					// Packed NV12 (8-bit) -> Packed P010 (10-bit) switch (3014) and Packed P010 -> Planar R32F (both 10-bit!) switch (3016):
					Config nv12MadCfg = madReuseCfg;
					nv12MadCfg.lumaBitDepth = 8;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), nv12MadCfg, gPackedRg8Hi, *rb, 3014u));
					Assert::IsFalse(rb->madReusedFromPrev,
						L"10-bit -> 8-bit NV12 bit-depth switch must invalidate steady MAD");
					Assert::IsTrue(gpu.RunSync(be->context.Get(), madReuseCfg, gPackedRg16Hi, *rb, 3015u));
					Assert::IsFalse(rb->madReusedFromPrev,
						L"8-bit NV12 -> 10-bit P010 switch must invalidate steady MAD");
					Assert::IsTrue(gpu.RunSync(be->context.Get(), madReuseCfg, gPackedRg16Hi, *rb, 3016u));
					Assert::IsTrue(rb->madReusedFromPrev && rb->packedChromaUsed);

					Assert::IsTrue(gpu.RunSync(be->context.Get(), madReuseCfg, gPlanarLo, *rb, 3017u));
					Assert::IsFalse(rb->madReusedFromPrev,
						L"Packed P010 -> Planar R32F switch (at identical lumaBitDepth=10) must invalidate steady MAD");

					// 2) Active-Tile-Only + Steady-MAD Reuse (including flags=0 luma -> flags=1 chroma transition!):
					gpu.ResetMadState();
					const GpuActiveTile tilesLuma[4] = {
						{ 256u, 128u, 0u, 0u },
						{ 320u, 128u, 0u, 0u },
						{ 256u, 192u, 0u, 0u },
						{ 320u, 192u, 0u, 0u } // Covers ball at (320, 192)
					};
					const GpuActiveTile tilesChroma[4] = {
						{ 256u, 128u, 1u, 0u },
						{ 320u, 128u, 1u, 0u },
						{ 256u, 192u, 1u, 0u },
						{ 320u, 192u, 1u, 0u }
					};

					GpuResidualInput gTileChroma = gPackedRg16Hi;
					gTileChroma.activeTiles = tilesChroma;
					gTileChroma.activeTileCount = 4u;
					gTileChroma.activeTileCap = 8u;
					gTileChroma.totalRequestedTiles = 4u;

					// Cold Active-Tile-Only frame (3020) computes fresh MAD; steady frames (3021, 3022) reuse MAD cleanly:
					Assert::IsTrue(gpu.RunSync(be->context.Get(), madReuseCfg, gTileChroma, *rb, 3020u));
					Assert::IsTrue(rb->tileOnlyActive && rb->packedChromaUsed && !rb->madReusedFromPrev);
					Assert::IsTrue(rb->totalActiveCells >= 1u && !rb->clutterOverflow);

					const uint32_t reuseBeforeTile = gpu.MadReuseCount();
					Assert::IsTrue(gpu.RunSync(be->context.Get(), madReuseCfg, gTileChroma, *rb, 3021u));
					Assert::IsTrue(rb->tileOnlyActive && rb->packedChromaUsed && rb->madReusedFromPrev);
					Assert::AreEqual(reuseBeforeTile + 1u, gpu.MadReuseCount());
					Assert::IsTrue(rb->totalActiveCells >= 1u && !rb->clutterOverflow);

					// Adversarial transition: start cold in Active-Tile all-luma (flags=0 -> chromaUsed=false) on 3030,
					// then enable tile chroma (flags=1 -> chromaUsed=true) on 3031! Must NOT reuse uncomputed chroma MAD!
					gpu.ResetMadState();
					GpuResidualInput gTileLuma = gTileChroma;
					gTileLuma.activeTiles = tilesLuma;
					Assert::IsTrue(gpu.RunSync(be->context.Get(), madReuseCfg, gTileLuma, *rb, 3030u));
					Assert::IsTrue(rb->tileOnlyActive && !rb->chromaUsed && !rb->madReusedFromPrev);

					Assert::IsTrue(gpu.RunSync(be->context.Get(), madReuseCfg, gTileChroma, *rb, 3031u));
					Assert::IsTrue(rb->tileOnlyActive && rb->chromaUsed && rb->packedChromaUsed);
					Assert::IsFalse(rb->madReusedFromPrev,
						L"Active-Tile flags=0 (chromaUsed=false) -> flags=1 (chromaUsed=true) must compute fresh chroma MAD");
					Assert::IsFalse(rb->clutterOverflow);
					Assert::IsTrue(rb->totalActiveCells >= 1u);
				}
			}
		}

		// =========================================================================
		// D3 (P-MOTION 2026-12-05): chroma under fades, planar / packed / CPU. A fade moves luma by g * Y + o but chroma by
		// g * C around its NEUTRAL value n, so the chroma normalisation is (v - n) / g + n, applied through the existing
		// (v - off) / g helpers as offC = n * (1 - g): n = 0 for zero-centred planar chroma (the luma offset is never applied to
		// chroma), n = GpuResidualInput::packedChromaNeutral for packed semi-planar CbCr (NV12 128/255, P010 32768/65535, float
		// formats the caller's convention, 0.5 here). Contract:
		//  (a) a static textured scene with a chroma pattern under g = 0.8, o != 0: zero active cells and zero blobs on the CPU
		//      reference, the planar GPU and the packed GPU (NV12, P010, RG32F), packed == planar == CPU (red before: packed chroma
		//      gained 0.5 * (1/g - 1) = 0.125 frame-wide, planar chroma -o/g);
		//  (b) negative control: an iso-luma chroma mover under the same fade is still detected, packed == planar == CPU;
		//  (c) the offset law at g = 1, o = 0 is bit-identical to no fade on every path.
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(PackedAndPlanarChromaFadeIsNeutralCentredStaticSceneHasNoChromaCells)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PackedAndPlanarChromaFadeIsNeutralCentredStaticSceneHasNoChromaCells)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"WARP CS 5.0 backend must be available");
			const auto backends = ActiveBackends(rig);

			const int hw = 320;
			const int hh = 192;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const CameraModel::Rect pic{ 0, 0, hw * 2, hh * 2 };
			const double g = 0.8;            // the fade gain of the contract, prev and next
			const double o = -0.05;          // a fade offset: chroma would move by -o / g = 0.0625 if the luma offset reached it
			const double sigma = 0.005;      // the fixed luma and chroma grain sigma of every path
			Assert::IsTrue(std::fabs(o / g) > 8.0 * std::sqrt(2.0) * sigma,
				L"premise: the luma offset applied to chroma would be an 8-sigma difference (the defect is visible, not marginal)");

			enum class Mode : int { Nv12Rg8 = 0, P010Rg16 = 1, FloatRg32 = 2 };
			auto neutralOf = [](Mode m) -> double {
				if (m == Mode::Nv12Rg8) return 128.0 / 255.0;
				if (m == Mode::P010Rg16) return 32768.0 / 65535.0;
				return 0.5;
			};
			// The value a packed texture of the mode returns for a stored normalised value v (UNORM quantisation; float exact).
			auto storedOf = [](Mode m, double v) -> double {
				const double u = std::fmin(1.0, std::fmax(0.0, v));
				if (m == Mode::Nv12Rg8) return std::lround(u * 255.0) / 255.0;
				if (m == Mode::P010Rg16) return static_cast<double>(static_cast<uint16_t>(std::lround(u * 1023.0) << 6)) / 65535.0;
				return static_cast<double>(static_cast<float>(v));
			};

			struct Scene
			{
				std::vector<float> y[3], cb[3], cr[3];   // prev, cur, next; chroma zero-centred (the scene's own colour difference)
			};
			// Static texture (identical in all three frames) plus an optional iso-luma chroma disc moving +15 half-px per frame.
			auto render = [&](bool withMover, Scene& sc)
			{
				for (int t = 0; t < 3; ++t)
				{
					sc.y[t].resize(n);
					sc.cb[t].resize(n);
					sc.cr[t].resize(n);
					const double moverX = 130.0 + 15.0 * (t - 1);
					for (int yy = 0; yy < hh; ++yy)
						for (int xx = 0; xx < hw; ++xx)
						{
							const size_t i = static_cast<size_t>(yy) * static_cast<size_t>(hw) + static_cast<size_t>(xx);
							double cbv = 0.06 * std::sin(0.05 * xx + 0.3) * std::cos(0.09 * yy);
							double crv = -0.05 * std::cos(0.06 * xx) * std::sin(0.04 * yy + 0.2);
							if (withMover && std::hypot(xx + 0.5 - moverX, yy + 0.5 - 96.0) <= 2.5)
							{
								cbv += -0.20;
								crv += 0.18;
							}
							sc.y[t][i] = static_cast<float>(0.45 + 0.08 * std::sin(0.11 * xx) * std::cos(0.07 * yy));
							sc.cb[t][i] = static_cast<float>(cbv);
							sc.cr[t][i] = static_cast<float>(crv);
						}
				}
			};

			// One faded input per mode: luma g * Y + o (prev, next); packed CbCr stored as n + g * C (prev, next) or n + C (cur) in the
			// mode's texture format; the planar / CPU chroma is exactly the stored value minus n (the same quantised colour, zero-centred).
			struct Faded
			{
				std::vector<float> y[3], cb[3], cr[3];
				std::vector<uint8_t> raw[3];
				ComPtr<ID3D11Texture2D> tex[3];
				ComPtr<ID3D11ShaderResourceView> srv[3];
			};
			auto buildFaded = [&](ID3D11Device* dev, Mode m, const Scene& sc, double gain, double offset, Faded& fd)
			{
				const double nn = neutralOf(m);
				for (int t = 0; t < 3; ++t)
				{
					const double gt = (t == 1) ? 1.0 : gain;
					const double ot = (t == 1) ? 0.0 : offset;
					fd.y[t].resize(n);
					fd.cb[t].resize(n);
					fd.cr[t].resize(n);
					const size_t texel = (m == Mode::Nv12Rg8) ? 2u : (m == Mode::P010Rg16 ? 4u : 8u);
					fd.raw[t].assign(n * texel, 0u);
					for (size_t i = 0; i < n; ++i)
					{
						fd.y[t][i] = static_cast<float>(gt * sc.y[t][i] + ot);
						const double vb = storedOf(m, nn + gt * sc.cb[t][i]);
						const double vr = storedOf(m, nn + gt * sc.cr[t][i]);
						fd.cb[t][i] = static_cast<float>(vb - nn);
						fd.cr[t][i] = static_cast<float>(vr - nn);
						if (m == Mode::Nv12Rg8)
						{
							fd.raw[t][2u * i + 0u] = static_cast<uint8_t>(std::lround(vb * 255.0));
							fd.raw[t][2u * i + 1u] = static_cast<uint8_t>(std::lround(vr * 255.0));
						}
						else if (m == Mode::P010Rg16)
						{
							uint16_t* p16 = reinterpret_cast<uint16_t*>(fd.raw[t].data());
							p16[2u * i + 0u] = static_cast<uint16_t>(std::lround(vb * 65535.0));
							p16[2u * i + 1u] = static_cast<uint16_t>(std::lround(vr * 65535.0));
						}
						else
						{
							float* pf = reinterpret_cast<float*>(fd.raw[t].data());
							pf[2u * i + 0u] = static_cast<float>(vb);
							pf[2u * i + 1u] = static_cast<float>(vr);
						}
					}
					D3D11_TEXTURE2D_DESC td = {};
					td.Width = static_cast<UINT>(hw);
					td.Height = static_cast<UINT>(hh);
					td.MipLevels = 1;
					td.ArraySize = 1;
					td.SampleDesc.Count = 1;
					td.Usage = D3D11_USAGE_IMMUTABLE;
					td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
					td.Format = (m == Mode::Nv12Rg8) ? DXGI_FORMAT_R8G8_UNORM
						: (m == Mode::P010Rg16 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R32G32_FLOAT);
					D3D11_SUBRESOURCE_DATA sd = {};
					sd.pSysMem = fd.raw[t].data();
					sd.SysMemPitch = static_cast<UINT>(static_cast<size_t>(hw) * texel);
					Assert::IsTrue(SUCCEEDED(dev->CreateTexture2D(&td, &sd, fd.tex[t].ReleaseAndGetAddressOf())), L"packed CbCr texture");
					Assert::IsTrue(SUCCEEDED(dev->CreateShaderResourceView(fd.tex[t].Get(), nullptr, fd.srv[t].ReleaseAndGetAddressOf())),
						L"packed CbCr SRV");
				}
			};

			auto cpuInputOf = [&](const Faded& fd, bool fade, double gain, double offset)
			{
				ResidualInput in;
				in.lumaPrev = fd.y[0].data();
				in.lumaCur = fd.y[1].data();
				in.lumaNext = fd.y[2].data();
				in.cbPrev = fd.cb[0].data();
				in.cbCur = fd.cb[1].data();
				in.cbNext = fd.cb[2].data();
				in.crPrev = fd.cr[0].data();
				in.crCur = fd.cr[1].data();
				in.crNext = fd.cr[2].data();
				in.width = hw;
				in.height = hh;
				in.sourceScale = 2.0f;
				in.camPrevToCur = IdentityHomography();
				in.camCurToNext = IdentityHomography();
				in.camPrevUsable = true;
				in.camNextUsable = true;
				in.picture = pic;
				in.uniformGrainSigma = sigma;
				in.uniformChromaGrainSigma = sigma;
				in.fadePrev = fade;
				in.fadeGainPrev = gain;
				in.fadeOffsetPrev = offset;
				in.fadeNext = fade;
				in.fadeGainNext = gain;
				in.fadeOffsetNext = offset;
				return in;
			};

			Config cfg;
			cfg.enabled = true;
			cfg.enableChromaResidual = true;

			Scene staticScene, moverScene;
			render(false, staticScene);
			render(true, moverScene);
			const Mode kModes[3] = { Mode::Nv12Rg8, Mode::P010Rg16, Mode::FloatRg32 };
			const wchar_t* kModeNames[3] = { L"NV12 RG8", L"P010 RG16", L"RG32F" };

			for (const D3D11Backend* be : backends)
			{
				FastObjectGpu gpu;
				FastObjectGpuUploader uploader;
				std::string why;
				Assert::IsTrue(gpu.Init(be->device.Get(), &why));
				Assert::IsTrue(uploader.Init(be->device.Get(), &why));
				std::unique_ptr<GpuReadbackResult> rbPlanar(new GpuReadbackResult());
				std::unique_ptr<GpuReadbackResult> rbPacked(new GpuReadbackResult());
				uint64_t fidx = 5000u;

				// Runs the CPU reference, the planar GPU and the packed GPU on one faded input (harness failures assert).
				struct Run
				{
					ResidualOutput cpu, planar, packed;
				};
				auto runAll = [&](Mode m, const Faded& fd, bool fade, double gain, double offset, Run& out,
					std::unique_ptr<GpuReadbackResult>& planarRb, std::unique_ptr<GpuReadbackResult>& packedRb)
				{
					const ResidualInput in = cpuInputOf(fd, fade, gain, offset);
					ResidualWorkspace cpuWs, planarWs, packedWs;
					Assert::IsTrue(DetectFastObjectBlobs(cfg, in, cpuWs, out.cpu));
					GpuResidualInput planarIn;
					Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, in, planarIn, &why));
					GpuResidualInput packedIn = planarIn;
					packedIn.cbPrevSrv = nullptr;
					packedIn.cbCurSrv = nullptr;
					packedIn.cbNextSrv = nullptr;
					packedIn.crPrevSrv = nullptr;
					packedIn.crCurSrv = nullptr;
					packedIn.crNextSrv = nullptr;
					packedIn.cbCrPrevSrv = fd.srv[0].Get();
					packedIn.cbCrCurSrv = fd.srv[1].Get();
					packedIn.cbCrNextSrv = fd.srv[2].Get();
					packedIn.packedChromaNeutral = static_cast<float>(neutralOf(m));
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, planarIn, *planarRb, fidx++));
					Assert::IsTrue(planarRb->chromaUsed && !planarRb->packedChromaUsed, L"premise: the planar chroma path ran");
					Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, packedIn, *packedRb, fidx++));
					Assert::IsTrue(packedRb->chromaUsed && packedRb->packedChromaUsed, L"premise: the packed chroma path ran");
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, in, *planarRb, planarWs, out.planar));
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, in, *packedRb, packedWs, out.packed));
				};
				// Packed == planar == CPU within the existing parity tolerances (exact cells and flags, |maxAbsZ| 1e-3, noise 1e-6).
				auto assertParity = [&](const Run& r, const GpuReadbackResult& pl, const GpuReadbackResult& pk, const std::wstring& what)
				{
					Assert::AreEqual(r.cpu.activeCells, pl.totalActiveCells, (what + L": planar GPU active cells == CPU").c_str());
					Assert::AreEqual(pl.totalActiveCells, pk.totalActiveCells, (what + L": packed GPU active cells == planar").c_str());
					Assert::AreEqual(pl.cellCount, pk.cellCount, (what + L": packed cell count == planar").c_str());
					for (uint32_t ci = 0; ci < pk.cellCount; ++ci)
					{
						Assert::AreEqual(pl.cells[ci].cellXY, pk.cells[ci].cellXY, (what + L": cell order").c_str());
						Assert::AreEqual(pl.cells[ci].flagsGrow, pk.cells[ci].flagsGrow, (what + L": cell flags").c_str());
						Assert::AreEqual(pl.cells[ci].maxAbsZ, pk.cells[ci].maxAbsZ, 1e-3f, (what + L": cell |z|").c_str());
					}
					Assert::AreEqual(pl.noiseSigmaCbEst, pk.noiseSigmaCbEst, 1e-6f, (what + L": Cb sigma").c_str());
					Assert::AreEqual(pl.noiseSigmaCrEst, pk.noiseSigmaCrEst, 1e-6f, (what + L": Cr sigma").c_str());
					Assert::AreEqual(r.cpu.blobCount, r.planar.blobCount, (what + L": planar blobs == CPU").c_str());
					Assert::AreEqual(r.cpu.blobCount, r.packed.blobCount, (what + L": packed blobs == CPU").c_str());
					for (uint32_t bi = 0; bi < r.cpu.blobCount; ++bi)
					{
						Assert::IsTrue(std::hypot(r.cpu.blobs[bi].cx - r.planar.blobs[bi].cx, r.cpu.blobs[bi].cy - r.planar.blobs[bi].cy) <= 0.05,
							(what + L": planar centroid == CPU within 0.05 px").c_str());
						Assert::IsTrue(std::hypot(r.cpu.blobs[bi].cx - r.packed.blobs[bi].cx, r.cpu.blobs[bi].cy - r.packed.blobs[bi].cy) <= 0.05,
							(what + L": packed centroid == CPU within 0.05 px").c_str());
					}
				};

				for (int mi = 0; mi < 3; ++mi)
				{
					const Mode m = kModes[mi];
					const std::wstring mode = kModeNames[mi];

					// (a) Static textured scene, g = 0.8, o != 0: nothing moves, so nothing may trigger.
					{
						Faded fd;
						buildFaded(be->device.Get(), m, staticScene, g, o, fd);
						Run r;
						runAll(m, fd, true, g, o, r, rbPlanar, rbPacked);
						Assert::AreEqual(0u, r.cpu.activeCells, (mode + L" static fade: CPU reference has zero chroma-triggered cells").c_str());
						Assert::AreEqual(0u, r.cpu.blobCount, (mode + L" static fade: CPU reference has zero blobs (births)").c_str());
						Assert::IsFalse(rbPlanar->clutterOverflow || rbPacked->clutterOverflow, (mode + L" static fade: no overflow").c_str());
						Assert::AreEqual(0u, rbPlanar->totalActiveCells, (mode + L" static fade: planar GPU has zero cells").c_str());
						Assert::AreEqual(0u, rbPacked->totalActiveCells, (mode + L" static fade: packed GPU has zero cells").c_str());
						Assert::AreEqual(0u, r.planar.blobCount + r.packed.blobCount, (mode + L" static fade: zero GPU blobs").c_str());
						assertParity(r, *rbPlanar, *rbPacked, mode + L" static fade");
					}

					// (b) Negative control: the iso-luma chroma mover under the same fade is still detected on every path.
					{
						Faded fd;
						buildFaded(be->device.Get(), m, moverScene, g, o, fd);
						Run r;
						runAll(m, fd, true, g, o, r, rbPlanar, rbPacked);
						Assert::AreEqual(1u, r.cpu.blobCount, (mode + L" faded iso-luma mover: CPU reference detects it").c_str());
						const float gtCx = static_cast<float>(130.0 * 2.0);
						const float gtCy = static_cast<float>(96.0 * 2.0);
						Assert::IsTrue(std::hypot(r.cpu.blobs[0].cx - gtCx, r.cpu.blobs[0].cy - gtCy) < 3.0,
							(mode + L" faded iso-luma mover: at the disc (radius 2.5 half-px = 5 src px, diam 10 px <= 11.52 px)").c_str());
						assertParity(r, *rbPlanar, *rbPacked, mode + L" faded iso-luma mover");
					}

					// (c) The offset law at g = 1, o = 0: bit-identical to no fade on every path (offC = n * (1 - 1) = 0 exactly).
					{
						Faded fd;
						buildFaded(be->device.Get(), m, moverScene, 1.0, 0.0, fd);
						Run off, unit;
						std::unique_ptr<GpuReadbackResult> offPl(new GpuReadbackResult()), offPk(new GpuReadbackResult());
						runAll(m, fd, false, 1.0, 0.0, off, offPl, offPk);
						runAll(m, fd, true, 1.0, 0.0, unit, rbPlanar, rbPacked);
						Assert::AreEqual(off.cpu.activeCells, unit.cpu.activeCells, (mode + L" g = 1: CPU cells identical").c_str());
						Assert::AreEqual(off.cpu.blobCount, unit.cpu.blobCount, (mode + L" g = 1: CPU blobs identical").c_str());
						for (uint32_t bi = 0; bi < off.cpu.blobCount; ++bi)
							Assert::IsTrue(off.cpu.blobs[bi].cx == unit.cpu.blobs[bi].cx && off.cpu.blobs[bi].cy == unit.cpu.blobs[bi].cy,
								(mode + L" g = 1: CPU centroids bit-identical").c_str());
						const GpuReadbackResult* offRb[2] = { offPl.get(), offPk.get() };
						const GpuReadbackResult* unitRb[2] = { rbPlanar.get(), rbPacked.get() };
						for (int k = 0; k < 2; ++k)
						{
							Assert::AreEqual(offRb[k]->cellCount, unitRb[k]->cellCount, (mode + L" g = 1: GPU cell count identical").c_str());
							for (uint32_t ci = 0; ci < offRb[k]->cellCount; ++ci)
							{
								Assert::AreEqual(offRb[k]->cells[ci].cellXY, unitRb[k]->cells[ci].cellXY, (mode + L" g = 1: cells").c_str());
								Assert::AreEqual(offRb[k]->cells[ci].flagsGrow, unitRb[k]->cells[ci].flagsGrow, (mode + L" g = 1: flags").c_str());
								Assert::IsTrue(offRb[k]->cells[ci].maxAbsZ == unitRb[k]->cells[ci].maxAbsZ,
									(mode + L" g = 1: |z| bit-identical").c_str());
							}
						}
					}
				}

				// Rule 4: a packed neutral that is not a finite value in [0, 1] is refused visibly (GpuFailure::InvalidInput).
				{
					Faded fd;
					buildFaded(be->device.Get(), Mode::FloatRg32, staticScene, g, o, fd);
					const ResidualInput in = cpuInputOf(fd, true, g, o);
					GpuResidualInput good;
					Assert::IsTrue(uploader.Upload(be->context.Get(), cfg, in, good, &why));
					good.cbPrevSrv = nullptr;
					good.cbCurSrv = nullptr;
					good.cbNextSrv = nullptr;
					good.crPrevSrv = nullptr;
					good.crCurSrv = nullptr;
					good.crNextSrv = nullptr;
					good.cbCrPrevSrv = fd.srv[0].Get();
					good.cbCrCurSrv = fd.srv[1].Get();
					good.cbCrNextSrv = fd.srv[2].Get();
					good.packedChromaNeutral = 0.5f;
					for (const float bad : { std::numeric_limits<float>::quiet_NaN(), -0.25f, 1.25f })
					{
						Assert::IsTrue(gpu.RunSync(be->context.Get(), cfg, good, *rbPacked, fidx++));
						Assert::AreEqual(static_cast<int>(GpuFailure::None), static_cast<int>(gpu.LastFailure()));
						GpuResidualInput badIn = good;
						badIn.packedChromaNeutral = bad;
						Assert::IsFalse(gpu.RunSync(be->context.Get(), cfg, badIn, *rbPacked, fidx++), L"an invalid packed neutral is refused");
						Assert::AreEqual(static_cast<int>(GpuFailure::InvalidInput), static_cast<int>(gpu.LastFailure()));
						Assert::IsFalse(gpu.LastError().empty(), L"with a visible reason");
					}
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(HardwareGpuLowBandwidthBenchmark4K60)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HardwareGpuLowBandwidthBenchmark4K60)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Bench,
				"HardwareGpuLowBandwidthBenchmark4K60",
				HardwarePrerequisites::BenchOptedIn(),
				"set VP_TEST_BENCH=1"))
			{
				return;
			}

			const GpuTestRig& rig = EnsureGpuTestRig(true);
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"HardwareGpuLowBandwidthBenchmark4K60",
				rig.hardware.available,
				rig.hardware.reason))
			{
				return;
			}

			const D3D11Backend& hw = rig.hardware;
			ID3D11Device* dev = hw.device.Get();
			ID3D11DeviceContext* ctx = hw.context.Get();

			FastObjectGpu gpu;
			FastObjectGpuUploader uploader;
			std::string why;
			Assert::IsTrue(gpu.Init(dev, &why));
			Assert::IsTrue(uploader.Init(dev, &why));
			gpu.EnableTiming(true);

			// Build 4K60 (1920x1080 half-res, 3840x2160 source) benchmark scene with 1 moving ball + realistic sensor grain
			// so GPU MAD (when not elided by enableSteadyMadReuse) exercises full stratified probes on real camera noise.
			const int halfW = 1920;
			const int halfH = 1080;
			const size_t n11 = static_cast<size_t>(halfW) * static_cast<size_t>(halfH);
			const int cw420 = halfW / 2;
			const int ch420 = halfH / 2;
			const size_t n420 = static_cast<size_t>(cw420) * static_cast<size_t>(ch420);

			DirectHalfResBenchmarkTriplet base4k;
			base4k.Build(halfW, halfH, 1);
			DetRng benchRng(2026120499ull);
			const double kUnit = std::sqrt(12.0);
			for (size_t i = 0; i < n11; ++i)
			{
				base4k.yPrev[i] = static_cast<float>(std::fmin(1.0, std::fmax(0.0, base4k.yPrev[i] + (benchRng.Uniform01() - 0.5) * kUnit * 0.004)));
				base4k.yCur[i]  = static_cast<float>(std::fmin(1.0, std::fmax(0.0, base4k.yCur[i]  + (benchRng.Uniform01() - 0.5) * kUnit * 0.004)));
				base4k.yNext[i] = static_cast<float>(std::fmin(1.0, std::fmax(0.0, base4k.yNext[i] + (benchRng.Uniform01() - 0.5) * kUnit * 0.004)));
				base4k.cbPrev[i] += static_cast<float>((benchRng.Uniform01() - 0.5) * kUnit * 0.004);
				base4k.cbCur[i]  += static_cast<float>((benchRng.Uniform01() - 0.5) * kUnit * 0.004);
				base4k.cbNext[i] += static_cast<float>((benchRng.Uniform01() - 0.5) * kUnit * 0.004);
				base4k.crPrev[i] += static_cast<float>((benchRng.Uniform01() - 0.5) * kUnit * 0.004);
				base4k.crCur[i]  += static_cast<float>((benchRng.Uniform01() - 0.5) * kUnit * 0.004);
				base4k.crNext[i] += static_cast<float>((benchRng.Uniform01() - 0.5) * kUnit * 0.004);
			}

			ResidualInput cpuIn11 = base4k.ToResidualInput();
			cpuIn11.grainVarMap = nullptr;
			cpuIn11.uniformGrainSigma = -1.0;
			cpuIn11.uniformChromaGrainSigma = -1.0;
			cpuIn11.dtFromPrevSec = 1.0 / 60.0;

			Config baseCfg;
			baseCfg.enabled = true;
			baseCfg.enableChromaResidual = true;

			GpuResidualInput gPlanarR32F;
			Assert::IsTrue(uploader.Upload(ctx, baseCfg, cpuIn11, gPlanarR32F, &why));

			auto makeTex2D = [&](int w, int h, DXGI_FORMAT fmt, const void* data, UINT pitch,
				ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>& srv)
			{
				D3D11_TEXTURE2D_DESC td = {};
				td.Width = static_cast<UINT>(w);
				td.Height = static_cast<UINT>(h);
				td.MipLevels = 1; td.ArraySize = 1;
				td.Format = fmt;
				td.SampleDesc.Count = 1;
				td.Usage = D3D11_USAGE_IMMUTABLE;
				td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				D3D11_SUBRESOURCE_DATA sd = { data, pitch, 0u };
				Assert::IsTrue(SUCCEEDED(dev->CreateTexture2D(&td, &sd, &tex)));
				Assert::IsTrue(SUCCEEDED(dev->CreateShaderResourceView(tex.Get(), nullptr, &srv)));
			};

			// Build P010 (R16_UNORM + R16G16_UNORM 1:1) and NV12 (R8_UNORM + R8G8_UNORM 1:1 & 4:2:0) textures:
			std::vector<uint16_t> p010YP(n11), p010YC(n11), p010YN(n11);
			std::vector<uint16_t> p010RgP(n11 * 2u), p010RgC(n11 * 2u), p010RgN(n11 * 2u);
			std::vector<uint8_t> nv12YP(n11), nv12YC(n11), nv12YN(n11);
			std::vector<uint8_t> nv12Rg11P(n11 * 2u), nv12Rg11C(n11 * 2u), nv12Rg11N(n11 * 2u);
			std::vector<uint8_t> nv12Rg420P(n420 * 2u), nv12Rg420C(n420 * 2u), nv12Rg420N(n420 * 2u);

			auto toU8 = [](double v) -> uint8_t { return static_cast<uint8_t>(std::lround(std::fmin(1.0, std::fmax(0.0, v)) * 255.0)); };
			auto toP010 = [](double v) -> uint16_t { return static_cast<uint16_t>(static_cast<uint16_t>(std::lround(std::fmin(1.0, std::fmax(0.0, v)) * 1023.0)) << 6); };

			for (size_t i = 0; i < n11; ++i)
			{
				p010YP[i] = toP010(base4k.yPrev[i]); p010YC[i] = toP010(base4k.yCur[i]); p010YN[i] = toP010(base4k.yNext[i]);
				nv12YP[i] = toU8(base4k.yPrev[i]);   nv12YC[i] = toU8(base4k.yCur[i]);   nv12YN[i] = toU8(base4k.yNext[i]);

				p010RgP[2u * i + 0u] = toP010(base4k.cbPrev[i] + 0.5); p010RgP[2u * i + 1u] = toP010(base4k.crPrev[i] + 0.5);
				p010RgC[2u * i + 0u] = toP010(base4k.cbCur[i]  + 0.5); p010RgC[2u * i + 1u] = toP010(base4k.crCur[i]  + 0.5);
				p010RgN[2u * i + 0u] = toP010(base4k.cbNext[i] + 0.5); p010RgN[2u * i + 1u] = toP010(base4k.crNext[i] + 0.5);

				nv12Rg11P[2u * i + 0u] = toU8(base4k.cbPrev[i] + 0.5); nv12Rg11P[2u * i + 1u] = toU8(base4k.crPrev[i] + 0.5);
				nv12Rg11C[2u * i + 0u] = toU8(base4k.cbCur[i]  + 0.5); nv12Rg11C[2u * i + 1u] = toU8(base4k.crCur[i]  + 0.5);
				nv12Rg11N[2u * i + 0u] = toU8(base4k.cbNext[i] + 0.5); nv12Rg11N[2u * i + 1u] = toU8(base4k.crNext[i] + 0.5);
			}
			for (int cy = 0; cy < ch420; ++cy)
			{
				for (int cx = 0; cx < cw420; ++cx)
				{
					const size_t i00 = static_cast<size_t>(2 * cy + 0) * static_cast<size_t>(halfW) + static_cast<size_t>(2 * cx + 0);
					const size_t i10 = i00 + 1u;
					const size_t i01 = i00 + static_cast<size_t>(halfW);
					const size_t i11 = i01 + 1u;
					const size_t dst = static_cast<size_t>(cy) * static_cast<size_t>(cw420) + static_cast<size_t>(cx);
					nv12Rg420P[2u * dst + 0u] = toU8(0.25 * (base4k.cbPrev[i00] + base4k.cbPrev[i10] + base4k.cbPrev[i01] + base4k.cbPrev[i11]) + 0.5);
					nv12Rg420P[2u * dst + 1u] = toU8(0.25 * (base4k.crPrev[i00] + base4k.crPrev[i10] + base4k.crPrev[i01] + base4k.crPrev[i11]) + 0.5);
					nv12Rg420C[2u * dst + 0u] = toU8(0.25 * (base4k.cbCur[i00]  + base4k.cbCur[i10]  + base4k.cbCur[i01]  + base4k.cbCur[i11])  + 0.5);
					nv12Rg420C[2u * dst + 1u] = toU8(0.25 * (base4k.crCur[i00]  + base4k.crCur[i10]  + base4k.crCur[i01]  + base4k.crCur[i11])  + 0.5);
					nv12Rg420N[2u * dst + 0u] = toU8(0.25 * (base4k.cbNext[i00] + base4k.cbNext[i10] + base4k.cbNext[i01] + base4k.cbNext[i11]) + 0.5);
					nv12Rg420N[2u * dst + 1u] = toU8(0.25 * (base4k.crNext[i00] + base4k.crNext[i10] + base4k.crNext[i01] + base4k.crNext[i11]) + 0.5);
				}
			}

			ComPtr<ID3D11Texture2D> tP010YP, tP010YC, tP010YN, tP010RgP, tP010RgC, tP010RgN;
			ComPtr<ID3D11ShaderResourceView> sP010YP, sP010YC, sP010YN, sP010RgP, sP010RgC, sP010RgN;
			makeTex2D(halfW, halfH, DXGI_FORMAT_R16_UNORM, p010YP.data(), static_cast<UINT>(halfW * 2), tP010YP, sP010YP);
			makeTex2D(halfW, halfH, DXGI_FORMAT_R16_UNORM, p010YC.data(), static_cast<UINT>(halfW * 2), tP010YC, sP010YC);
			makeTex2D(halfW, halfH, DXGI_FORMAT_R16_UNORM, p010YN.data(), static_cast<UINT>(halfW * 2), tP010YN, sP010YN);
			makeTex2D(halfW, halfH, DXGI_FORMAT_R16G16_UNORM, p010RgP.data(), static_cast<UINT>(halfW * 4), tP010RgP, sP010RgP);
			makeTex2D(halfW, halfH, DXGI_FORMAT_R16G16_UNORM, p010RgC.data(), static_cast<UINT>(halfW * 4), tP010RgC, sP010RgC);
			makeTex2D(halfW, halfH, DXGI_FORMAT_R16G16_UNORM, p010RgN.data(), static_cast<UINT>(halfW * 4), tP010RgN, sP010RgN);

			ComPtr<ID3D11Texture2D> tNv12YP, tNv12YC, tNv12YN, tNv12Rg11P, tNv12Rg11C, tNv12Rg11N, tNv12Rg420P, tNv12Rg420C, tNv12Rg420N;
			ComPtr<ID3D11ShaderResourceView> sNv12YP, sNv12YC, sNv12YN, sNv12Rg11P, sNv12Rg11C, sNv12Rg11N, sNv12Rg420P, sNv12Rg420C, sNv12Rg420N;
			makeTex2D(halfW, halfH, DXGI_FORMAT_R8_UNORM, nv12YP.data(), static_cast<UINT>(halfW), tNv12YP, sNv12YP);
			makeTex2D(halfW, halfH, DXGI_FORMAT_R8_UNORM, nv12YC.data(), static_cast<UINT>(halfW), tNv12YC, sNv12YC);
			makeTex2D(halfW, halfH, DXGI_FORMAT_R8_UNORM, nv12YN.data(), static_cast<UINT>(halfW), tNv12YN, sNv12YN);
			makeTex2D(halfW, halfH, DXGI_FORMAT_R8G8_UNORM, nv12Rg11P.data(), static_cast<UINT>(halfW * 2), tNv12Rg11P, sNv12Rg11P);
			makeTex2D(halfW, halfH, DXGI_FORMAT_R8G8_UNORM, nv12Rg11C.data(), static_cast<UINT>(halfW * 2), tNv12Rg11C, sNv12Rg11C);
			makeTex2D(halfW, halfH, DXGI_FORMAT_R8G8_UNORM, nv12Rg11N.data(), static_cast<UINT>(halfW * 2), tNv12Rg11N, sNv12Rg11N);
			makeTex2D(cw420, ch420, DXGI_FORMAT_R8G8_UNORM, nv12Rg420P.data(), static_cast<UINT>(cw420 * 2), tNv12Rg420P, sNv12Rg420P);
			makeTex2D(cw420, ch420, DXGI_FORMAT_R8G8_UNORM, nv12Rg420C.data(), static_cast<UINT>(cw420 * 2), tNv12Rg420C, sNv12Rg420C);
			makeTex2D(cw420, ch420, DXGI_FORMAT_R8G8_UNORM, nv12Rg420N.data(), static_cast<UINT>(cw420 * 2), tNv12Rg420N, sNv12Rg420N);

			// Ball 1 at tStep=0 is at src (0.35*3840, 0.34*2160) = (1344, 734.4) -> working (672, 367.2) -> inside tile (640, 320)!
			auto buildActiveTileGrid = [](uint32_t count, uint32_t flagsVal, std::vector<GpuActiveTile>& outTiles)
			{
				outTiles.clear();
				const uint32_t cols = (count <= 4u) ? 2u : 4u;
				const uint32_t rows = count / cols;
				const uint32_t baseX = (count <= 4u) ? 576u : 512u; // Covers (640, 320) cleanly in both 2x2 (4t) and 4x4 (16t)
				const uint32_t baseY = (count <= 4u) ? 320u : 256u;
				for (uint32_t ry = 0u; ry < rows; ++ry)
				{
					for (uint32_t rx = 0u; rx < cols; ++rx)
					{
						GpuActiveTile t;
						t.originX = baseX + rx * static_cast<uint32_t>(kActiveTileSamples);
						t.originY = baseY + ry * static_cast<uint32_t>(kActiveTileSamples);
						t.flags = flagsVal;
						t.priority = 0u;
						outTiles.push_back(t);
					}
				}
			};

			std::vector<GpuActiveTile> tiles4Luma, tiles4Chroma, tiles16Luma, tiles16Chroma;
			buildActiveTileGrid(4u, 0u, tiles4Luma);
			buildActiveTileGrid(4u, 1u, tiles4Chroma);
			buildActiveTileGrid(16u, 0u, tiles16Luma);
			buildActiveTileGrid(16u, 1u, tiles16Chroma);

			enum class BenchFmt : int { PlanarR32F = 0, PackedP010 = 1, PackedNv12_11 = 2, PackedNv12_420 = 3 };
			struct LowBwBenchCase
			{
				const char* label;
				BenchFmt fmt;
				uint32_t tileCount; // 0 = full-frame
				uint32_t tileFlags;
				bool steadyMad;
			};

			const LowBwBenchCase cases[] = {
				{ "Full R32F Planar 1:1 (MAD)",       BenchFmt::PlanarR32F,     0u, 1u, false },
				{ "Full R32F Planar 1:1 (Steady)",    BenchFmt::PlanarR32F,     0u, 1u, true  },
				{ "Full P010 RG16 1:1 (MAD)",         BenchFmt::PackedP010,     0u, 1u, false },
				{ "Full P010 RG16 1:1 (Steady)",      BenchFmt::PackedP010,     0u, 1u, true  },
				{ "Full NV12 RG8 1:1 (MAD)",          BenchFmt::PackedNv12_11,  0u, 1u, false },
				{ "Full NV12 RG8 1:1 (Steady)",       BenchFmt::PackedNv12_11,  0u, 1u, true  },
				{ "Full NV12 RG8 4:2:0 (MAD)",        BenchFmt::PackedNv12_420, 0u, 1u, false },
				{ "Full NV12 RG8 4:2:0 (Steady)",     BenchFmt::PackedNv12_420, 0u, 1u, true  },
				{ "TileOnly 4t P010 (flags=1 Chr)",   BenchFmt::PackedP010,     4u, 1u, true  },
				{ "TileOnly 4t P010 (flags=0 Lum)",   BenchFmt::PackedP010,     4u, 0u, true  },
				{ "TileOnly 16t P010 (flags=1 Chr)",  BenchFmt::PackedP010,    16u, 1u, true  },
				{ "TileOnly 16t P010 (flags=0 Lum)",  BenchFmt::PackedP010,    16u, 0u, true  },
				{ "TileOnly 4t NV12 1:1 (flags=1)",   BenchFmt::PackedNv12_11,  4u, 1u, true  },
				{ "TileOnly 4t NV12 1:1 (flags=0)",   BenchFmt::PackedNv12_11,  4u, 0u, true  },
				{ "TileOnly 16t NV12 1:1 (flags=1)",  BenchFmt::PackedNv12_11, 16u, 1u, true  },
				{ "TileOnly 16t NV12 1:1 (flags=0)",  BenchFmt::PackedNv12_11, 16u, 0u, true  },
				{ "TileOnly 4t NV12 4:2:0 (flags=1)", BenchFmt::PackedNv12_420, 4u, 1u, true  }
			};

			std::unique_ptr<GpuReadbackResult> rb(new GpuReadbackResult());
			ResidualWorkspace blobWs;

			// Pre-warm GPU boost clocks with 24 full-frame 4K60 dispatches before timed rows:
			for (uint64_t w = 0; w < 24u; ++w)
				Assert::IsTrue(gpu.RunSync(ctx, baseCfg, gPlanarR32F, *rb, w));

			constexpr int kRowWarmup = 12;
			constexpr int kRowTimed = 49;

			std::string report = "\n=== FastObjectGpu 4K60 Low-Bandwidth Packed-Chroma & Active-Tile Benchmark (" + hw.name + ") ===\n";
			char hdr[240];
			std::snprintf(hdr, sizeof(hdr),
				"%-33s | %8s | %8s | %8s | %8s | %8s | %8s | %5s | %8s\n",
				"4K60 Scenario (1920x1080 P1)", "MedTotal", "P95Total", "MinTotal", "MedMad", "MedResid", "MedCopy", "Cells", "VRAM(B)");
			report += hdr;
			report += "--------------------------------------------------------------------------------------------------------------------------\n";

			uint64_t monoFrame = 100u;
			const size_t numCases = sizeof(cases) / sizeof(cases[0]);
			for (size_t ci = 0; ci < numCases; ++ci)
			{
				const LowBwBenchCase& bc = cases[ci];
				Config rowCfg = baseCfg;
				rowCfg.enableSteadyMadReuse = bc.steadyMad;
				rowCfg.lumaBitDepth = (bc.fmt == BenchFmt::PackedNv12_11 || bc.fmt == BenchFmt::PackedNv12_420) ? 8 : 10;

				GpuResidualInput gin = gPlanarR32F;
				gin.allowSteadyMadReuse = bc.steadyMad;
				gin.dtFromPrevSec = 1.0 / 60.0;

				if (bc.fmt != BenchFmt::PlanarR32F)
				{
					gin.cbPrevSrv = nullptr; gin.cbCurSrv = nullptr; gin.cbNextSrv = nullptr;
					gin.crPrevSrv = nullptr; gin.crCurSrv = nullptr; gin.crNextSrv = nullptr;
					if (bc.fmt == BenchFmt::PackedP010)
					{
						gin.lumaPrevSrv = sP010YP.Get(); gin.lumaCurSrv = sP010YC.Get(); gin.lumaNextSrv = sP010YN.Get();
						gin.cbCrPrevSrv = sP010RgP.Get(); gin.cbCrCurSrv = sP010RgC.Get(); gin.cbCrNextSrv = sP010RgN.Get();
					}
					else if (bc.fmt == BenchFmt::PackedNv12_11)
					{
						gin.lumaPrevSrv = sNv12YP.Get(); gin.lumaCurSrv = sNv12YC.Get(); gin.lumaNextSrv = sNv12YN.Get();
						gin.cbCrPrevSrv = sNv12Rg11P.Get(); gin.cbCrCurSrv = sNv12Rg11C.Get(); gin.cbCrNextSrv = sNv12Rg11N.Get();
					}
					else
					{
						gin.lumaPrevSrv = sNv12YP.Get(); gin.lumaCurSrv = sNv12YC.Get(); gin.lumaNextSrv = sNv12YN.Get();
						gin.cbCrPrevSrv = sNv12Rg420P.Get(); gin.cbCrCurSrv = sNv12Rg420C.Get(); gin.cbCrNextSrv = sNv12Rg420N.Get();
						gin.chromaWidth = cw420;
						gin.chromaHeight = ch420;
					}
				}

				if (bc.tileCount > 0u)
				{
					const std::vector<GpuActiveTile>& tvec = (bc.tileCount == 4u)
						? ((bc.tileFlags != 0u) ? tiles4Chroma : tiles4Luma)
						: ((bc.tileFlags != 0u) ? tiles16Chroma : tiles16Luma);
					gin.activeTiles = tvec.data();
					gin.activeTileCount = bc.tileCount;
					gin.activeTileCap = kDefaultActiveTileCap;
					gin.totalRequestedTiles = bc.tileCount;
				}

				gpu.ResetMadState();
				for (int w = 0; w < kRowWarmup; ++w)
					Assert::IsTrue(gpu.RunSync(ctx, rowCfg, gin, *rb, monoFrame++));

				std::vector<double> totMs, madMs, warpMs, copyMs;
				totMs.reserve(kRowTimed);
				madMs.reserve(kRowTimed);
				warpMs.reserve(kRowTimed);
				copyMs.reserve(kRowTimed);

				for (int it = 0; it < kRowTimed; ++it)
				{
					ctx->Flush();
					Assert::IsTrue(gpu.RunSync(ctx, rowCfg, gin, *rb, monoFrame++));
					if (rb->timing.valid &&
						std::isfinite(rb->timing.gpuMs) && rb->timing.gpuMs > 0.0 &&
						std::isfinite(rb->timing.clearMadMs) && rb->timing.clearMadMs >= 0.0 &&
						std::isfinite(rb->timing.warpResidualMs) && rb->timing.warpResidualMs > 0.0 &&
						std::isfinite(rb->timing.readbackMs) && rb->timing.readbackMs >= 0.0)
					{
						totMs.push_back(rb->timing.gpuMs);
						madMs.push_back(rb->timing.clearMadMs);
						warpMs.push_back(rb->timing.warpResidualMs);
						copyMs.push_back(rb->timing.readbackMs);
					}
				}

				// Functional & finite-timing validity checks ONLY (zero wall-clock time-gate Asserts per Rule 3!).
				Assert::IsTrue(totMs.size() >= 35u, L"Hardware D3D11 timestamp queries must yield finite positive GPU timings");
				std::sort(totMs.begin(), totMs.end());
				std::sort(madMs.begin(), madMs.end());
				std::sort(warpMs.begin(), warpMs.end());
				std::sort(copyMs.begin(), copyMs.end());

				const double minTot = totMs.front();
				const double medTot = totMs[totMs.size() / 2u];
				const double p95Tot = totMs[std::min(totMs.size() - 1u, (totMs.size() * 95u) / 100u)];
				const double medMad = madMs[madMs.size() / 2u];
				const double medWarp = warpMs[warpMs.size() / 2u];
				const double medCopy = copyMs[copyMs.size() / 2u];

				const bool expectChroma = (bc.tileCount == 0u) || (bc.tileFlags != 0u);
				const bool expectPacked = (bc.fmt != BenchFmt::PlanarR32F) && expectChroma;
				Assert::AreEqual(bc.tileCount > 0u, rb->tileOnlyActive);
				Assert::AreEqual(expectChroma, rb->chromaUsed);
				Assert::AreEqual(expectPacked, rb->packedChromaUsed);
				Assert::IsFalse(rb->clutterOverflow);
				Assert::IsTrue(rb->totalActiveCells >= 1u, L"Every 4K60 benchmark scenario must detect the moving ball");

				ResidualOutput benchOut;
				Assert::IsTrue(ExtractBlobsFromGpuCells(rowCfg, cpuIn11, *rb, blobWs, benchOut));
				Assert::IsTrue(benchOut.blobCount >= 1u, L"4K60 benchmark cells must extract >= 1 valid ball blob");

				const uint32_t expectedTileCapVram = (bc.tileCount > 0u) ? kMaxActiveTilesHardCap : 0u;
				Assert::AreEqual(
					FastObjectGpu::EstimatedVramBytes(halfW, halfH, false, true, false, kMaxActiveCells, expectedTileCapVram),
					gpu.AllocatedVramBytes());

				char line[256];
				std::snprintf(line, sizeof(line),
					"%-33s | %6.4fms | %6.4fms | %6.4fms | %6.4fms | %6.4fms | %6.4fms | %5u | %8zu\n",
					bc.label, medTot, p95Tot, minTot, medMad, medWarp, medCopy,
					rb->totalActiveCells, gpu.AllocatedVramBytes());
				report += line;
			}

			report += "==========================================================================================================================\n";
			Logger::WriteMessage(report.c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DetM1RefGradAndSubQuadWarpParityLumaChromaAnd420)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DetM1RefGradAndSubQuadWarpParityLumaChromaAnd420)
		{
			using namespace FastObjects;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"D3D11 WARP device must be available for Det-M1 GPU parity");

			FastObjectGpu gpu;
			std::string why;
			Assert::IsTrue(gpu.Init(rig.warp.device.Get(), &why), L"FastObjectGpu::Init must compile all CS 5.0 shaders cleanly");
			FastObjectGpuUploader uploader;
			Assert::IsTrue(uploader.Init(rig.warp.device.Get(), &why));

			ResidualWorkspace wsCpu, wsGpu;

			// 1. Upgrade 1 parity: panning camera tiny puck + sharp static rink line (luma-only TileFast + 1:1 chroma Tile16).
			{
				const int w = 160, h = 120;
				const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
				std::vector<float> yPrev(n, 0.85f), yCur(n, 0.85f), yNext(n, 0.85f);
				std::vector<float> zeroC(n, 0.0f);
				auto drawLine = [&](std::vector<float>& img, double cx)
				{
					for (int y = 8; y < h - 8; ++y)
						for (int x = 0; x < w; ++x)
						{
							const double d = std::fabs((static_cast<double>(x) + 0.5) - cx);
							if (d < 2.0)
								img[static_cast<size_t>(y) * w + x] = static_cast<float>(0.85 - 0.75 * std::fmin(1.0, std::fmax(0.0, 2.0 - d)));
						}
				};
				drawLine(yPrev, 40.0);
				drawLine(yCur, 44.35);
				drawLine(yNext, 48.0);
				auto drawPuck = [&](std::vector<float>& img, int x0, int y0)
				{
					for (int dy = 0; dy < 2; ++dy)
						for (int dx = 0; dx < 2; ++dx)
							img[static_cast<size_t>(y0 + dy) * w + (x0 + dx)] = 0.05f;
				};
				drawPuck(yPrev, 86, 60);
				drawPuck(yCur, 100, 60);
				drawPuck(yNext, 114, 60);

				CameraModel::Params hPan = IdentityHomography();
				hPan.h[2] = 8.0;

				for (int chromaMode = 0; chromaMode < 2; ++chromaMode)
				{
					Config cfg;
					cfg.enabled = true;
					cfg.enableChromaResidual = (chromaMode == 1);

					ResidualInput cpuIn;
					cpuIn.lumaPrev = yPrev.data(); cpuIn.lumaCur = yCur.data(); cpuIn.lumaNext = yNext.data();
					cpuIn.width = w; cpuIn.height = h; cpuIn.sourceScale = 2.0f;
					if (chromaMode == 1)
					{
						cpuIn.cbPrev = zeroC.data(); cpuIn.cbCur = zeroC.data(); cpuIn.cbNext = zeroC.data();
						cpuIn.crPrev = zeroC.data(); cpuIn.crCur = zeroC.data(); cpuIn.crNext = zeroC.data();
					}
					cpuIn.camPrevToCur = hPan; cpuIn.camCurToNext = hPan;
					cpuIn.camPrevUsable = true; cpuIn.camNextUsable = true;
					cpuIn.camSigmaPx = 2.0;
					cpuIn.uniformGrainSigma = 0.015;
					cpuIn.uniformChromaGrainSigma = 0.015;

					ResidualOutput cpuOut, gpuOut;
					Assert::IsTrue(DetectFastObjectBlobs(cfg, cpuIn, wsCpu, cpuOut));
					Assert::AreEqual(1u, cpuOut.blobCount);

					GpuResidualInput gpuIn;
					Assert::IsTrue(uploader.Upload(rig.warp.context.Get(), cfg, cpuIn, gpuIn, &why));
					GpuReadbackResult rb;
					Assert::IsTrue(gpu.RunSync(rig.warp.context.Get(), cfg, gpuIn, rb, static_cast<uint64_t>(chromaMode + 1)));
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, cpuIn, rb, wsGpu, gpuOut));
					Assert::AreEqual(1u, gpuOut.blobCount, L"GPU Stage A must match CPU ref-gradient puck detection with 0 rink-line false blobs");
					Assert::IsTrue(std::hypot(cpuOut.blobs[0].cx - gpuOut.blobs[0].cx, cpuOut.blobs[0].cy - gpuOut.blobs[0].cy) < 0.25);
				}
			}

			// 2. Upgrade 2 parity: faint 2.8 sigma/px 2x2 sub-quad puck (luma TileFast + 1:1 chroma Tile16 + 4:2:0 chroma Tile16).
			{
				const int w = 128, h = 96;
				const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
				std::vector<float> prev(n, 0.5f), cur(n, 0.5f), next(n, 0.5f);
				std::vector<float> zeroC(n, 0.0f);
				std::vector<float> zeroC420(static_cast<size_t>(w / 2) * static_cast<size_t>(h / 2), 0.0f);
				const double grainSigma = 0.02;
				Config baseCfg;
				const double sigmaQ = baseCfg.QuantizationSigma();
				const double sigmaDiff = std::sqrt(2.0 * grainSigma * grainSigma + 2.0 * sigmaQ * sigmaQ);
				const float amp = static_cast<float>(2.8 * sigmaDiff);
				for (int dy = 0; dy < 2; ++dy)
					for (int dx = 0; dx < 2; ++dx)
						cur[static_cast<size_t>(48 + dy) * w + (64 + dx)] = 0.5f + amp;

				for (int mode = 0; mode < 3; ++mode)
				{
					Config cfg;
					cfg.enabled = true;
					cfg.enableChromaResidual = (mode > 0);

					ResidualInput cpuIn;
					cpuIn.lumaPrev = prev.data(); cpuIn.lumaCur = cur.data(); cpuIn.lumaNext = next.data();
					cpuIn.width = w; cpuIn.height = h; cpuIn.sourceScale = 2.0f;
					if (mode == 1)
					{
						cpuIn.cbPrev = zeroC.data(); cpuIn.cbCur = zeroC.data(); cpuIn.cbNext = zeroC.data();
						cpuIn.crPrev = zeroC.data(); cpuIn.crCur = zeroC.data(); cpuIn.crNext = zeroC.data();
					}
					else if (mode == 2)
					{
						cpuIn.cbPrev = zeroC420.data(); cpuIn.cbCur = zeroC420.data(); cpuIn.cbNext = zeroC420.data();
						cpuIn.crPrev = zeroC420.data(); cpuIn.crCur = zeroC420.data(); cpuIn.crNext = zeroC420.data();
						cpuIn.chromaWidth = w / 2;
						cpuIn.chromaHeight = h / 2;
					}
					cpuIn.camPrevToCur = IdentityHomography(); cpuIn.camCurToNext = IdentityHomography();
					cpuIn.camPrevUsable = true; cpuIn.camNextUsable = true;
					cpuIn.camSigmaPx = 0.0;
					cpuIn.uniformGrainSigma = grainSigma;
					cpuIn.uniformChromaGrainSigma = grainSigma;

					ResidualOutput cpuOut, gpuOut;
					Assert::IsTrue(DetectFastObjectBlobs(cfg, cpuIn, wsCpu, cpuOut));
					Assert::AreEqual(1u, cpuOut.blobCount);

					GpuResidualInput gpuIn;
					Assert::IsTrue(uploader.Upload(rig.warp.context.Get(), cfg, cpuIn, gpuIn, &why));
					GpuReadbackResult rb;
					Assert::IsTrue(gpu.RunSync(rig.warp.context.Get(), cfg, gpuIn, rb, static_cast<uint64_t>(10 + mode)));
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, cpuIn, rb, wsGpu, gpuOut));
					Assert::AreEqual(1u, gpuOut.blobCount, L"GPU 2x2 sub-quad matched filter must match CPU across luma, 1:1 chroma, and 4:2:0 chroma");
					Assert::IsTrue(gpuOut.subQuadTriggeredCells >= 1u);
					Assert::IsTrue(std::hypot(cpuOut.blobs[0].cx - gpuOut.blobs[0].cx, cpuOut.blobs[0].cy - gpuOut.blobs[0].cy) < 0.25);
				}

				// 3. Non-zero isoluminant chroma 2x2 sub-quad + panning ref-grad WARP parity (1:1 chroma Tile16):
				// Pure luma residual = 0; Cb = Cr = +2.4 sigma/px on a 2x2 moving puck under +4 working px pan (camSigmaPx = 2.0).
				// Per-pixel chi2 = 11.52 (< seedChi2 ~ 23.8), 4x4 cellChi2 = 11.52 (< 23.8), 2x2 quadChi2 = 46.08 (>= quadSeedChi2 ~ 26.6),
				// and per-sample chi2 >= quadSeedChi2 / 4 (~6.65) while panning ref-grad stays zero at the moving puck!
				{
					std::vector<float> flatY(n, 0.5f);
					std::vector<float> cbPrev(n, 0.0f), cbCur(n, 0.0f), cbNext(n, 0.0f);
					std::vector<float> crPrev(n, 0.0f), crCur(n, 0.0f), crNext(n, 0.0f);
					const float cAmp = static_cast<float>(2.4 * sigmaDiff);
					for (int dy = 0; dy < 2; ++dy)
					{
						for (int dx = 0; dx < 2; ++dx)
						{
							cbPrev[static_cast<size_t>(48 + dy) * w + (50 + dx)] = cAmp;
							crPrev[static_cast<size_t>(48 + dy) * w + (50 + dx)] = cAmp;
							cbCur[static_cast<size_t>(48 + dy) * w + (64 + dx)] = cAmp;
							crCur[static_cast<size_t>(48 + dy) * w + (64 + dx)] = cAmp;
							cbNext[static_cast<size_t>(48 + dy) * w + (78 + dx)] = cAmp;
							crNext[static_cast<size_t>(48 + dy) * w + (78 + dx)] = cAmp;
						}
					}

					CameraModel::Params hPan = IdentityHomography();
					hPan.h[2] = 8.0; // +4 working px pan

					Config cfg;
					cfg.enabled = true;
					cfg.enableChromaResidual = true;

					ResidualInput cpuIn;
					cpuIn.lumaPrev = flatY.data(); cpuIn.lumaCur = flatY.data(); cpuIn.lumaNext = flatY.data();
					cpuIn.cbPrev = cbPrev.data(); cpuIn.cbCur = cbCur.data(); cpuIn.cbNext = cbNext.data();
					cpuIn.crPrev = crPrev.data(); cpuIn.crCur = crCur.data(); cpuIn.crNext = crNext.data();
					cpuIn.width = w; cpuIn.height = h; cpuIn.sourceScale = 2.0f;
					cpuIn.camPrevToCur = hPan; cpuIn.camCurToNext = hPan;
					cpuIn.camPrevUsable = true; cpuIn.camNextUsable = true;
					cpuIn.camSigmaPx = 2.0;
					cpuIn.uniformGrainSigma = grainSigma;
					cpuIn.uniformChromaGrainSigma = grainSigma;

					ResidualOutput cpuOut, gpuOut;
					Assert::IsTrue(DetectFastObjectBlobs(cfg, cpuIn, wsCpu, cpuOut));
					Assert::AreEqual(1u, cpuOut.blobCount, L"CPU must detect non-zero isoluminant chroma 2x2 sub-quad puck under pan");
					Assert::IsTrue(cpuOut.subQuadTriggeredCells >= 1u);

					GpuResidualInput gpuIn;
					Assert::IsTrue(uploader.Upload(rig.warp.context.Get(), cfg, cpuIn, gpuIn, &why));
					GpuReadbackResult rb;
					Assert::IsTrue(gpu.RunSync(rig.warp.context.Get(), cfg, gpuIn, rb, 25u));
					Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, cpuIn, rb, wsGpu, gpuOut));
					Assert::AreEqual(1u, gpuOut.blobCount, L"GPU must match CPU on non-zero isoluminant chroma 2x2 sub-quad + ref-grad");
					Assert::IsTrue(gpuOut.subQuadTriggeredCells >= 1u);
					Assert::IsTrue(std::hypot(cpuOut.blobs[0].cx - gpuOut.blobs[0].cx, cpuOut.blobs[0].cy - gpuOut.blobs[0].cy) < 0.25);
				}
			}

			uploader.Release();
			gpu.Release();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(R16UnormRingUploadParityAndSixXBandwidthCut)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(R16UnormRingUploadParityAndSixXBandwidthCut)
		{
			using namespace FastObjects;
			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"D3D11 WARP must be available");

			FastObjectGpu gpu;
			FastObjectGpuUploader legacyUp;
			FastObjectGpuUploader ringUp;
			std::string why;
			Assert::IsTrue(gpu.Init(rig.warp.device.Get(), &why));
			Assert::IsTrue(legacyUp.Init(rig.warp.device.Get(), &why));
			Assert::IsTrue(ringUp.Init(rig.warp.device.Get(), &why));

			const int w = 320, h = 180;
			const size_t nPix = static_cast<size_t>(w) * static_cast<size_t>(h);
			const int numFrames = 10;
			auto toU16 = [](float v) -> uint16_t {
				return static_cast<uint16_t>(std::lround(std::fmin(1.0f, std::fmax(0.0f, v)) * 65535.0f));
			};
			std::vector<std::vector<uint16_t>> u16Frames(numFrames, std::vector<uint16_t>(nPix, toU16(0.25f)));
			std::vector<std::vector<float>> f32Frames(numFrames, std::vector<float>(nPix, 0.25f));

			for (int f = 0; f < numFrames; ++f)
			{
				const double lineX = 60.0 + 2.0 * f;
				for (int y = 10; y < h - 10; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const double d = std::fabs((static_cast<double>(x) + 0.5) - lineX);
						float val = 0.25f;
						if (d < 2.0)
							val = static_cast<float>(0.25 + 0.65 * std::fmin(1.0, std::fmax(0.0, 2.0 - d)));
						u16Frames[f][static_cast<size_t>(y) * w + x] = toU16(val);
					}
				}
				const double cxSrc = 200.0 + 20.0 * f;
				const double cySrc = 180.0;
				const double radSrc = 4.5;
				for (int y = 0; y < h; ++y)
				{
					const double sy = (static_cast<double>(y) + 0.5) * 2.0;
					for (int x = 0; x < w; ++x)
					{
						const double sx = (static_cast<double>(x) + 0.5) * 2.0;
						const double dx = sx - cxSrc;
						const double dy = sy - cySrc;
						const double r = std::hypot(dx, dy);
						if (r <= radSrc + 1.0)
						{
							const float cov = static_cast<float>(std::fmin(1.0, std::fmax(0.0, (radSrc + 1.0 - r) * 0.5)));
							const float tex = ((dx >= 0.0) == (dy >= 0.0)) ? 0.95f : 0.70f;
							const float base = static_cast<float>(u16Frames[f][static_cast<size_t>(y) * w + x]) / 65535.0f;
							u16Frames[f][static_cast<size_t>(y) * w + x] = toU16(base * (1.0f - cov) + tex * cov);
						}
					}
				}
				for (size_t i = 0; i < nPix; ++i)
					f32Frames[f][i] = static_cast<float>(u16Frames[f][i]) / 65535.0f;
			}

			CameraModel::Params hPan = IdentityHomography();
			hPan.type = CameraModel::ModelType::Translation;
			hPan.h[2] = 4.0;

			Config cfg;
			cfg.enabled = true;
			cfg.enableChromaResidual = false;

			ResidualWorkspace wsLegacy, wsRing;
			uint64_t steadyLegacyBytes = 0u;
			uint64_t steadyRingBytes = 0u;
			uint64_t steadyRingPlanes = 0u;

			for (int f = 1; f < numFrames - 1; ++f)
			{
				const uint64_t prevBytesLegacy = legacyUp.LegacyFloatUploadedBytes();
				const uint64_t prevBytesRing = ringUp.LumaRingUploadedBytes();
				const uint64_t prevPlanesRing = ringUp.LumaRingPlaneUploads();

				ResidualInput legacyIn;
				legacyIn.lumaPrev = f32Frames[f - 1].data();
				legacyIn.lumaCur = f32Frames[f].data();
				legacyIn.lumaNext = f32Frames[f + 1].data();
				legacyIn.width = w; legacyIn.height = h; legacyIn.sourceScale = 2.0f;
				legacyIn.camPrevToCur = hPan; legacyIn.camCurToNext = hPan;
				legacyIn.camPrevUsable = true; legacyIn.camNextUsable = true;
				legacyIn.camSigmaPx = 0.5;
				legacyIn.uniformGrainSigma = 0.01;

				ResidualInput ringIn = legacyIn;
				ringIn.lumaPrev = nullptr; ringIn.lumaCur = nullptr; ringIn.lumaNext = nullptr;
				ringIn.lumaPrevU16 = u16Frames[f - 1].data();
				ringIn.lumaCurU16 = u16Frames[f].data();
				ringIn.lumaNextU16 = u16Frames[f + 1].data();

				GpuResidualInput gLegacy, gRing;
				Assert::IsTrue(legacyUp.Upload(rig.warp.context.Get(), cfg, legacyIn, gLegacy, &why));
				Assert::IsTrue(ringUp.UploadLumaRingU16(rig.warp.context.Get(), cfg, ringIn,
					static_cast<uint64_t>(f), u16Frames[f - 1].data(),
					static_cast<uint64_t>(f + 1), u16Frames[f].data(),
					static_cast<uint64_t>(f + 2), u16Frames[f + 1].data(),
					gRing, &why));

				GpuReadbackResult rbLegacy, rbRing;
				Assert::IsTrue(gpu.RunSync(rig.warp.context.Get(), cfg, gLegacy, rbLegacy, static_cast<uint64_t>(f + 1)));
				Assert::IsTrue(gpu.RunSync(rig.warp.context.Get(), cfg, gRing, rbRing, static_cast<uint64_t>(f + 1)));

				ResidualOutput outLegacy, outRing;
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, legacyIn, rbLegacy, wsLegacy, outLegacy));
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, ringIn, rbRing, wsRing, outRing));

				Assert::AreEqual(rbLegacy.totalActiveCells, rbRing.totalActiveCells,
					L"R16_UNORM rotating ring must match legacy 3x R32_FLOAT active cell count identically");
				Assert::AreEqual(1u, outLegacy.blobCount);
				Assert::AreEqual(1u, outRing.blobCount);
				Assert::IsTrue(std::hypot(outLegacy.blobs[0].cx - outRing.blobs[0].cx,
					outLegacy.blobs[0].cy - outRing.blobs[0].cy) < 0.05,
					L"R16_UNORM rotating ring blob centroid must match legacy R32_FLOAT within 0.05 px");

				if (f >= 2)
				{
					steadyLegacyBytes += (legacyUp.LegacyFloatUploadedBytes() - prevBytesLegacy);
					steadyRingBytes += (ringUp.LumaRingUploadedBytes() - prevBytesRing);
					steadyRingPlanes += (ringUp.LumaRingPlaneUploads() - prevPlanesRing);
				}
			}

			Assert::AreEqual(7ull, steadyRingPlanes, L"Steady-state ring must upload exactly 1 R16_UNORM plane per frame");
			Assert::AreEqual(6ull * steadyRingBytes, steadyLegacyBytes,
				L"3-slot R16_UNORM rotating ring must cut PCIe upload bandwidth by exactly 6x vs 3x R32_FLOAT");
			Assert::AreEqual(2u * ringUp.AllocatedVramBytes(), legacyUp.AllocatedVramBytes(),
				L"3-slot R16_UNORM ring must halve uploader luma VRAM vs 3x R32_FLOAT");

			ringUp.Release();
			legacyUp.Release();
			gpu.Release();
			Assert::AreEqual(static_cast<size_t>(0u), ringUp.AllocatedVramBytes());
			Assert::AreEqual(static_cast<size_t>(0u), legacyUp.AllocatedVramBytes());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Step5BDirectionalStreak10ChordAndZeroCopySrvParityWithNegativeControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step5BDirectionalStreak10ChordAndZeroCopySrvParityWithNegativeControls)
		{
			using namespace FastObjects;
			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"D3D11 WARP CS 5.0 device must be available");
			ID3D11Device* dev = rig.warp.device.Get();
			ID3D11DeviceContext* ctx = rig.warp.context.Get();

			const int hw = 320, hh = 180;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			Config cfg;
			cfg.enabled = true;
			cfg.enableChromaResidual = true;

			auto renderHalfTriplet = [&](bool isoLumaChromaOnly,
				std::vector<float>& yP, std::vector<float>& yC, std::vector<float>& yN,
				std::vector<float>& cbP, std::vector<float>& cbC, std::vector<float>& cbN,
				std::vector<float>& crP, std::vector<float>& crC, std::vector<float>& crN)
			{
				yP.assign(n, 0.30f); yC.assign(n, 0.30f); yN.assign(n, 0.30f);
				cbP.assign(n, 0.0f); cbC.assign(n, 0.0f); cbN.assign(n, 0.0f);
				crP.assign(n, 0.0f); crC.assign(n, 0.0f); crN.assign(n, 0.0f);

				// Camera pans +4 source px/frame (+2 half-px/frame); draw textured turf + long 100-px court line (>32 px chord trigger).
				auto fillBg = [&](int frameIdx, std::vector<float>& yDst)
				{
					const double panHalf = 2.0 * static_cast<double>(frameIdx);
					for (int y = 0; y < hh; ++y)
					{
						for (int x = 0; x < hw; ++x)
						{
							const double wx = static_cast<double>(x) + panHalf;
							const double wy = static_cast<double>(y);
							double v = 0.30 + 0.025 * std::sin(wx * 0.19) * std::cos(wy * 0.17);
							if (std::fabs(wy - 52.0) <= 1.2 && wx >= 40.0 && wx <= 260.0)
								v = 0.82;
							yDst[static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x)] = static_cast<float>(v);
						}
					}
				};
				fillBg(0, yP);
				fillBg(1, yC);
				fillBg(2, yN);

				// Add an elongated shutter-blurred ball streak moving (20, 7) half-px/frame (= 40, 14 source px/frame),
				// with minor diameter 2*1.5*2 = 6.0 source px (< 3% of 360p = 10.8 px size gate) and ~21 source px length.
				auto paintStreak = [&](double cx, double cy, std::vector<float>& yD, std::vector<float>& cbD, std::vector<float>& crD)
				{
					const double hx = 5.0, hy = 1.7, r = 1.5;
					const double len2 = hx * hx + hy * hy;
					for (int y = 0; y < hh; ++y)
					{
						for (int x = 0; x < hw; ++x)
						{
							const double dx = (static_cast<double>(x) + 0.5) - cx;
							const double dy = (static_cast<double>(y) + 0.5) - cy;
							const double t = (std::max)(-1.0, (std::min)(1.0, (dx * hx + dy * hy) / len2));
							const double px = dx - t * hx;
							const double py = dy - t * hy;
							const double d = std::sqrt(px * px + py * py);
							if (d <= r + 1.0)
							{
								const float w = static_cast<float>((std::max)(0.0, (std::min)(1.0, r + 0.5 - d)));
								const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x);
								if (!isoLumaChromaOnly)
									yD[idx] = yD[idx] * (1.0f - w) + 0.92f * w;
								cbD[idx] = cbD[idx] * (1.0f - w) - 0.34f * w;
								crD[idx] = crD[idx] * (1.0f - w) + 0.42f * w;
							}
						}
					}
				};
				paintStreak(110.0, 112.0, yP, cbP, crP);
				paintStreak(130.0, 119.0, yC, cbC, crC);
				paintStreak(150.0, 126.0, yN, cbN, crN);
			};

			auto makeR16UnormTex = [&](const std::vector<float>& fplane, bool biasedChroma, ComPtr<ID3D11Texture2D>& outTex, ComPtr<ID3D11ShaderResourceView>& outSrv)
			{
				std::vector<uint16_t> u16(fplane.size(), 0u);
				for (size_t i = 0; i < fplane.size(); ++i)
				{
					const double norm = biasedChroma ? (static_cast<double>(fplane[i]) + 0.5) : static_cast<double>(fplane[i]);
					const double cl = (std::max)(0.0, (std::min)(1.0, norm));
					u16[i] = static_cast<uint16_t>(std::lround(cl * 65535.0));
				}
				D3D11_TEXTURE2D_DESC td = {};
				td.Width = static_cast<UINT>(hw);
				td.Height = static_cast<UINT>(hh);
				td.MipLevels = 1u;
				td.ArraySize = 1u;
				td.Format = DXGI_FORMAT_R16_TYPELESS;
				td.SampleDesc.Count = 1u;
				td.Usage = D3D11_USAGE_IMMUTABLE;
				td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				D3D11_SUBRESOURCE_DATA sd = {};
				sd.pSysMem = u16.data();
				sd.SysMemPitch = static_cast<UINT>(hw * sizeof(uint16_t));
				Assert::IsTrue(SUCCEEDED(dev->CreateTexture2D(&td, &sd, outTex.ReleaseAndGetAddressOf())));
				ID3D11ShaderResourceView* rawSrv = nullptr;
				const bool srvOk = FastObjectGpu::CreateZeroCopySrvForResource(dev, outTex.Get(), 1, rawSrv);
				outSrv.Attach(rawSrv);
				Assert::IsTrue(srvOk && outSrv != nullptr);
			};

			FastObjectGpu gpu;
			FastObjectGpuUploader zeroCopyUp;
			std::string why;
			Assert::IsTrue(gpu.Init(dev, &why));
			Assert::IsTrue(zeroCopyUp.Init(dev, &why));

			// 1) Luma+Chroma motion-blurred streak ball + long court line: zero-copy SRVs match CPU DetectFastObjectBlobs
			//    and reject the >32 px straight court line (0 false blobs on y=104 source / y=52 half-res).
			{
				std::vector<float> yP, yC, yN, cbP, cbC, cbN, crP, crC, crN;
				renderHalfTriplet(false, yP, yC, yN, cbP, cbC, cbN, crP, crC, crN);

				ResidualInput cpuIn;
				cpuIn.lumaPrev = yP.data(); cpuIn.lumaCur = yC.data(); cpuIn.lumaNext = yN.data();
				cpuIn.cbPrev = cbP.data(); cpuIn.cbCur = cbC.data(); cpuIn.cbNext = cbN.data();
				cpuIn.crPrev = crP.data(); cpuIn.crCur = crC.data(); cpuIn.crNext = crN.data();
				cpuIn.width = hw; cpuIn.height = hh; cpuIn.sourceScale = 2.0f;
				cpuIn.picture = CameraModel::Rect{ 0, 0, hw * 2, hh * 2 };
				cpuIn.camPrevToCur = FastObjectSynth::MakePanZoomHomography(4.0, 0.0, 1.0);
				cpuIn.camCurToNext = FastObjectSynth::MakePanZoomHomography(4.0, 0.0, 1.0);
				cpuIn.camPrevUsable = true; cpuIn.camNextUsable = true;
				cpuIn.uniformGrainSigma = 0.004f;

				ResidualWorkspace wsCpu, wsGpu;
				ResidualOutput outCpu, outGpu;
				DetectFastObjectBlobs(cfg, cpuIn, wsCpu, outCpu);
				Assert::AreEqual(1u, outCpu.blobCount, L"CPU reference must lock blurred streak ball and reject >32 px court line");

				ComPtr<ID3D11Texture2D> tYP, tYC, tYN, tCbP, tCbC, tCbN, tCrP, tCrC, tCrN;
				ComPtr<ID3D11ShaderResourceView> sYP, sYC, sYN, sCbP, sCbC, sCbN, sCrP, sCrC, sCrN;
				makeR16UnormTex(yP, false, tYP, sYP); makeR16UnormTex(yC, false, tYC, sYC); makeR16UnormTex(yN, false, tYN, sYN);
				makeR16UnormTex(cbP, true, tCbP, sCbP); makeR16UnormTex(cbC, true, tCbC, sCbC); makeR16UnormTex(cbN, true, tCbN, sCbN);
				makeR16UnormTex(crP, true, tCrP, sCrP); makeR16UnormTex(crC, true, tCrC, sCrC); makeR16UnormTex(crN, true, tCrN, sCrN);

				GpuResidualInput gIn;
				Assert::IsTrue(zeroCopyUp.UploadAuxMapsOnly(ctx, cfg, cpuIn, gIn, &why));
				Assert::AreEqual(0ull, zeroCopyUp.LumaRingPlaneUploads(), L"Zero-copy UploadAuxMapsOnly must upload 0 private luma ring planes");
				gIn.lumaPrevSrv = sYP.Get(); gIn.lumaCurSrv = sYC.Get(); gIn.lumaNextSrv = sYN.Get();
				gIn.cbPrevSrv = sCbP.Get(); gIn.cbCurSrv = sCbC.Get(); gIn.cbNextSrv = sCbN.Get();
				gIn.crPrevSrv = sCrP.Get(); gIn.crCurSrv = sCrC.Get(); gIn.crNextSrv = sCrN.Get();
				gIn.forceLumaOnly = false;

				GpuReadbackResult rb;
				Assert::IsTrue(gpu.RunSync(ctx, cfg, gIn, rb, 10u));
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, cpuIn, rb, wsGpu, outGpu));
				Assert::AreEqual(1u, outGpu.blobCount, L"Zero-copy GPU 10-chord streak shader must lock ball and reject court line");
				Assert::IsTrue(std::hypot(outGpu.blobs[0].cx - outCpu.blobs[0].cx, outGpu.blobs[0].cy - outCpu.blobs[0].cy) < 0.25f,
					L"Zero-copy GPU streak centroid must match CPU reference within 0.25 source px");
				Assert::IsTrue(outGpu.blobs[0].cy > 200.0f, L"Detected blob must be the ball (cy~238), never the y=104 court line");
			}

			// 2) Isoluminant colored streak ball (|Delta Y| == 0): zero-copy chroma SRVs (forceLumaOnly = false) detect it,
			//    while forceLumaOnly = true (mandatory same-input negative control) detects 0 blobs.
			{
				std::vector<float> yP, yC, yN, cbP, cbC, cbN, crP, crC, crN;
				renderHalfTriplet(true, yP, yC, yN, cbP, cbC, cbN, crP, crC, crN);

				ResidualInput cpuIn;
				cpuIn.lumaPrev = yP.data(); cpuIn.lumaCur = yC.data(); cpuIn.lumaNext = yN.data();
				cpuIn.cbPrev = cbP.data(); cpuIn.cbCur = cbC.data(); cpuIn.cbNext = cbN.data();
				cpuIn.crPrev = crP.data(); cpuIn.crCur = crC.data(); cpuIn.crNext = crN.data();
				cpuIn.width = hw; cpuIn.height = hh; cpuIn.sourceScale = 2.0f;
				cpuIn.picture = CameraModel::Rect{ 0, 0, hw * 2, hh * 2 };
				cpuIn.camPrevToCur = FastObjectSynth::MakePanZoomHomography(4.0, 0.0, 1.0);
				cpuIn.camCurToNext = FastObjectSynth::MakePanZoomHomography(4.0, 0.0, 1.0);
				cpuIn.camPrevUsable = true; cpuIn.camNextUsable = true;
				cpuIn.uniformGrainSigma = 0.004f;

				ComPtr<ID3D11Texture2D> tYP, tYC, tYN, tCbP, tCbC, tCbN, tCrP, tCrC, tCrN;
				ComPtr<ID3D11ShaderResourceView> sYP, sYC, sYN, sCbP, sCbC, sCbN, sCrP, sCrC, sCrN;
				makeR16UnormTex(yP, false, tYP, sYP); makeR16UnormTex(yC, false, tYC, sYC); makeR16UnormTex(yN, false, tYN, sYN);
				makeR16UnormTex(cbP, true, tCbP, sCbP); makeR16UnormTex(cbC, true, tCbC, sCbC); makeR16UnormTex(cbN, true, tCbN, sCbN);
				makeR16UnormTex(crP, true, tCrP, sCrP); makeR16UnormTex(crC, true, tCrC, sCrC); makeR16UnormTex(crN, true, tCrN, sCrN);

				GpuResidualInput gChroma;
				Assert::IsTrue(zeroCopyUp.UploadAuxMapsOnly(ctx, cfg, cpuIn, gChroma, &why));
				gChroma.lumaPrevSrv = sYP.Get(); gChroma.lumaCurSrv = sYC.Get(); gChroma.lumaNextSrv = sYN.Get();
				gChroma.cbPrevSrv = sCbP.Get(); gChroma.cbCurSrv = sCbC.Get(); gChroma.cbNextSrv = sCbN.Get();
				gChroma.crPrevSrv = sCrP.Get(); gChroma.crCurSrv = sCrC.Get(); gChroma.crNextSrv = sCrN.Get();
				gChroma.forceLumaOnly = false;

				ResidualWorkspace wsChroma, wsLumaNeg;
				ResidualOutput outChroma, outLumaNeg;
				GpuReadbackResult rbChroma, rbLumaNeg;
				Assert::IsTrue(gpu.RunSync(ctx, cfg, gChroma, rbChroma, 20u));
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, cpuIn, rbChroma, wsChroma, outChroma));
				Assert::AreEqual(1u, outChroma.blobCount, L"Zero-copy chroma SRVs (forceLumaOnly=false) must wake and lock isoluminant ball");

				GpuResidualInput gLumaNeg = gChroma;
				gLumaNeg.forceLumaOnly = true;
				Assert::IsTrue(gpu.RunSync(ctx, cfg, gLumaNeg, rbLumaNeg, 21u));
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, cpuIn, rbLumaNeg, wsLumaNeg, outLumaNeg));
				Assert::AreEqual(0u, outLumaNeg.blobCount, L"Negative control: forceLumaOnly=true must miss isoluminant ball");
			}

			zeroCopyUp.Release();
			gpu.Release();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Step5BGpuSweptCorridorMaskMatchesCpuOverlayAndOriginalZeroDispatch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step5BGpuSweptCorridorMaskMatchesCpuOverlayAndOriginalZeroDispatch)
		{
			using namespace FastObjects;
			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"D3D11 WARP CS 5.0 device must be available");
			ID3D11Device* dev = rig.warp.device.Get();
			ID3D11DeviceContext* ctx = rig.warp.context.Get();

			FastObjectGpu gpu;
			std::string why;
			Assert::IsTrue(gpu.Init(dev, &why));
			Assert::AreEqual(static_cast<size_t>(0u), gpu.SweptCorridorMaskVramBytes(),
				L"Swept-corridor mask must allocate 0 bytes before an active protectable track exists");

			// 1) Zero-dispatch / 0-byte negative control when track set is empty or holds only Clutter / Invalid tracks
			//    (per Audit M2, Valid/Predicted/Uncertain/Coasting are protectable; Clutter is never protectable).
			{
				FastObjectTrackSet nonProtectable;
				nonProtectable.hasFrame = true;
				nonProtectable.count = 1u;
				nonProtectable.tracks[0].id = 1u;
				nonProtectable.tracks[0].type = TrajectoryType::Clutter;
				nonProtectable.tracks[0].state = ValidityState::Uncertain;
				nonProtectable.tracks[0].cx = 500.0f;
				nonProtectable.tracks[0].cy = 500.0f;
				nonProtectable.tracks[0].vx = 40.0f;
				nonProtectable.tracks[0].radiusPx = 8.0f;

				GpuSweptMaskInput emptyIn;
				emptyIn.tracks = &nonProtectable;
				emptyIn.activeWidth = 3840;
				emptyIn.activeHeight = 2160;
				ID3D11ShaderResourceView* maskSrv = nullptr;
				ID3D11Texture2D* maskTex = nullptr;
				uint32_t activeCount = 99u;
				Assert::IsTrue(gpu.BuildSweptCorridorMask(ctx, emptyIn, maskSrv, &maskTex, &activeCount));
				Assert::IsNull(maskSrv, L"Clutter-only track set must emit null mask SRV (0 dispatches)");
				Assert::AreEqual(0u, activeCount);
				Assert::AreEqual(static_cast<size_t>(0u), gpu.SweptCorridorMaskVramBytes());
			}

			// 2) 4K (3840x2160 -> 240x135 R8_UNORM = 32,400 B) and cropped 2.39:1 (3840x1608, cropOriginY=276)
			//    exact cell-by-cell agreement against FastObjects::IsProtectedForTemporalDetail across:
			//    - Track 0: 2-leg court-bounce Impulse track (p_cur -> impulse vertex -> p_next + backward p_prev -> p_cur)
			//    - Track 1: shutter-stretched LinearGlide track
			FastObjectTrackSet ts;
			ts.hasFrame = true;
			ts.frameIndex = 42u;
			ts.count = 2u;
			{
				FastObjectTrack& b = ts.tracks[0];
				b.id = 7u;
				b.state = ValidityState::Valid;
				b.type = TrajectoryType::Impulse;
				b.cx = 920.0f; b.cy = 780.0f;
				b.vx = 180.0f; b.vy = -60.0f;
				b.radiusPx = 11.0f;
				b.hasBackVector = true; b.backVx = b.cx - 760.0f; b.backVy = b.cy - 660.0f;
				b.hasImpulse = true; b.impulseTau = 0.5f; b.impulseX = 1010.0f; b.impulseY = 920.0f;
				b.disocclusionCapsule = Capsule{ b.cx, b.cy, b.cx + b.vx, b.cy + b.vy, 13.0f };
				b.streakLenPx = 28.0f;
				b.streakAngleRad = 0.45f;
				b.flags = TrackFlags::kBlurStretched | TrackFlags::kImpulsePair;

				FastObjectTrack& g = ts.tracks[1];
				g.id = 8u;
				g.state = ValidityState::Coasting;
				g.type = TrajectoryType::LinearGlide;
				g.cx = 2400.0f; g.cy = 1120.0f;
				g.vx = -140.0f; g.vy = 48.0f;
				g.radiusPx = 9.0f;
				g.hasBackVector = true; g.backVx = g.cx - 2540.0f; g.backVy = g.cy - 1072.0f;
				g.disocclusionCapsule = Capsule{ g.cx, g.cy, g.cx + g.vx, g.cy + g.vy, 11.0f };
			}

			auto readMaskCells = [&](ID3D11Texture2D* tex, int& outCw, int& outCh) -> std::vector<uint8_t>
			{
				D3D11_TEXTURE2D_DESC d = {};
				tex->GetDesc(&d);
				outCw = static_cast<int>(d.Width);
				outCh = static_cast<int>(d.Height);
				Assert::AreEqual(static_cast<int>(DXGI_FORMAT_R8_UNORM), static_cast<int>(d.Format));
				D3D11_TEXTURE2D_DESC sd = d;
				sd.Usage = D3D11_USAGE_STAGING;
				sd.BindFlags = 0u;
				sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				ComPtr<ID3D11Texture2D> stg;
				Assert::IsTrue(SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, stg.ReleaseAndGetAddressOf())));
				ctx->CopyResource(stg.Get(), tex);
				D3D11_MAPPED_SUBRESOURCE mp = {};
				Assert::IsTrue(SUCCEEDED(ctx->Map(stg.Get(), 0u, D3D11_MAP_READ, 0u, &mp)));
				std::vector<uint8_t> cells(static_cast<size_t>(outCw) * static_cast<size_t>(outCh), 0u);
				for (int y = 0; y < outCh; ++y)
				{
					const uint8_t* row = static_cast<const uint8_t*>(mp.pData) + static_cast<size_t>(y) * mp.RowPitch;
					for (int x = 0; x < outCw; ++x)
						cells[static_cast<size_t>(y) * static_cast<size_t>(outCw) + static_cast<size_t>(x)] = (row[x] >= 128u) ? 1u : 0u;
				}
				ctx->Unmap(stg.Get(), 0u);
				return cells;
			};

			// Full 4K (240x135 = 32,400 B):
			GpuSweptMaskInput inFull;
			inFull.tracks = &ts;
			inFull.activeWidth = 3840;
			inFull.activeHeight = 2160;
			inFull.cellPx = 16;
			inFull.baseDilationPx = 2.0f;
			ID3D11ShaderResourceView* srvFull = nullptr;
			ID3D11Texture2D* texFull = nullptr;
			uint32_t actFull = 0u;
			Assert::IsTrue(gpu.BuildSweptCorridorMask(ctx, inFull, srvFull, &texFull, &actFull));
			Assert::IsNotNull(srvFull);
			Assert::IsNotNull(texFull);
			Assert::AreEqual(2u, actFull);
			const size_t fullVramBytes = gpu.SweptCorridorMaskVramBytes();
			Assert::AreEqual(static_cast<size_t>(240u * 135u + 3104u), fullVramBytes,
				L"4K swept-corridor R8_UNORM mask (240x135 = 32,400 B) plus SweptMaskCB (3,104 B) must be tightly accounted in VRAM");

			int cw = 0, ch = 0;
			const std::vector<uint8_t> gotFull = readMaskCells(texFull, cw, ch);
			Assert::AreEqual(240, cw);
			Assert::AreEqual(135, ch);
			size_t mismatchesFull = 0u, onesFull = 0u;
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					const float px = (static_cast<float>(cx) + 0.5f) * 16.0f;
					const float py = (static_cast<float>(cy) + 0.5f) * 16.0f;
					const uint8_t want = IsProtectedForTemporalDetail(ts, px, py, 2.0f + 8.0f * 1.41421356f) ? 1u : 0u;
					const uint8_t got = gotFull[static_cast<size_t>(cy) * static_cast<size_t>(cw) + static_cast<size_t>(cx)];
					if (got != want)
						++mismatchesFull;
					onesFull += got;
				}
			}
			Assert::AreEqual(static_cast<size_t>(0u), mismatchesFull,
				L"CSBuildFastObjectSweptMask 240x135 must match CPU IsProtectedForTemporalDetail on 32,400/32,400 cells");
			Assert::IsTrue(onesFull > 40u && onesFull < 1000u, L"Swept corridor mask must be non-empty and tightly localized");
			// Explicitly verify the court-bounce apex cell (1010/16 = 63, 920/16 = 57) is protected (2-leg hull vs straight chord!).
			Assert::AreEqual(static_cast<uint8_t>(1u), gotFull[57u * 240u + 63u],
				L"Court-bounce impulse vertex cell (63, 57) must be protected in 2-leg swept mask");

			// Cropped 2.39:1 (3840x1608, cropOriginY = 276):
			GpuSweptMaskInput inCrop = inFull;
			inCrop.activeHeight = 1608;
			inCrop.cropOriginY = 276.0f;
			ID3D11ShaderResourceView* srvCrop = nullptr;
			ID3D11Texture2D* texCrop = nullptr;
			Assert::IsTrue(gpu.BuildSweptCorridorMask(ctx, inCrop, srvCrop, &texCrop, nullptr));
			Assert::AreEqual(static_cast<size_t>(240u * 101u + 3104u), gpu.SweptCorridorMaskVramBytes(),
				L"2.39:1 cropped swept-corridor R8_UNORM mask (240x101 = 24,240 B) plus SweptMaskCB (3,104 B) must be tightly accounted in VRAM");
			int cwC = 0, chC = 0;
			const std::vector<uint8_t> gotCrop = readMaskCells(texCrop, cwC, chC);
			Assert::AreEqual(240, cwC);
			Assert::AreEqual(101, chC);
			size_t mismatchesCrop = 0u, diffVsUnshifted = 0u;
			for (int cy = 0; cy < chC; ++cy)
			{
				for (int cx = 0; cx < cwC; ++cx)
				{
					const float px = (static_cast<float>(cx) + 0.5f) * 16.0f;
					const float py = 276.0f + (static_cast<float>(cy) + 0.5f) * 16.0f;
					const uint8_t want = IsProtectedForTemporalDetail(ts, px, py, 2.0f + 8.0f * 1.41421356f) ? 1u : 0u;
					const uint8_t got = gotCrop[static_cast<size_t>(cy) * static_cast<size_t>(cwC) + static_cast<size_t>(cx)];
					if (got != want)
						++mismatchesCrop;
					if (got != gotFull[static_cast<size_t>(cy) * 240u + static_cast<size_t>(cx)])
						++diffVsUnshifted;
				}
			}
			Assert::AreEqual(static_cast<size_t>(0u), mismatchesCrop,
				L"2.39:1 cropped swept-corridor mask must match crop-shifted IsProtectedForTemporalDetail on 100% of cells");
			Assert::IsTrue(diffVsUnshifted > 20u,
				L"Negative control: cropOriginY=276 must shift masked rows relative to uncropped (0,0) origin");

			gpu.Release();
			Assert::AreEqual(static_cast<size_t>(0u), gpu.SweptCorridorMaskVramBytes());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Wave2ThinObjectContactCapsuleTruncationAndDirectionalChordGpuParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Wave2ThinObjectContactCapsuleTruncationAndDirectionalChordGpuParity)
		{
			using namespace FastObjects;

			const GpuTestRig& rig = EnsureGpuTestRig();
			Assert::IsTrue(rig.warp.available, L"WARP CS 5.0 backend must be available");

			FastObjectGpu gpu;
			FastObjectGpuUploader uploader;
			std::string why;
			Assert::IsTrue(gpu.Init(rig.warp.device.Get(), &why));
			Assert::IsTrue(uploader.Init(rig.warp.device.Get(), &why));

			const int hw = 192, hh = 360;
			const size_t n = static_cast<size_t>(hw * hh);
			const float grainSig = 0.01f;
			const float diffSig = static_cast<float>(kSqrt2 * grainSig);

			// 1. Thin 1-block P8 Label::Object racquet contact + attenuated capsule streak truncation recovery (CPU vs GPU 1:1 parity):
			{
				std::vector<float> prev(n, 0.35f), cur(n, 0.35f), next(n, 0.35f);
				std::vector<float> cbPrev(n, 0.0f), cbCur(n, 0.0f), cbNext(n, 0.0f);
				std::vector<float> crPrev(n, 0.0f), crCur(n, 0.0f), crNext(n, 0.0f);
				// Attenuated horizontal capsule streak (peak ~4.8 sigma -> tauRel = 3.0 / 4.8 = 0.625 > 0.35 triggers CapsuleTruncationMoments!)
				// centered at half-res (24..34, 24), source px (48..68, 48).
				for (int y = 22; y <= 26; ++y)
				{
					const double dy = static_cast<double>(y - 24) / 2.2;
					if (std::fabs(dy) >= 1.0) continue;
					const float profile = static_cast<float>(std::sqrt(1.0 - dy * dy));
					for (int x = 24; x <= 34; ++x)
					{
						const size_t idx = static_cast<size_t>(y * hw + x);
						cur[idx] += 4.8f * diffSig * profile;
						cbCur[idx] += 2.2f * diffSig * profile;
						crCur[idx] -= 1.8f * diffSig * profile;
					}
				}
				// Place a single 16x16 P8 Label::Object block (thin tennis racquet head, area = 256 px^2 << maxLargeObjArea!)
				// adjacent at block (3, 2) -> source px [48..64, 32..48), touching 1-block dilated neighborhood of y=48.
				const int gw = 24, gh = 45;
				std::vector<uint8_t> labels(static_cast<size_t>(gw * gh), static_cast<uint8_t>(CameraModel::Label::Camera));
				labels[2 * gw + 3] = static_cast<uint8_t>(CameraModel::Label::Object);

				ResidualInput rin;
				rin.lumaPrev = prev.data(); rin.lumaCur = cur.data(); rin.lumaNext = next.data();
				rin.cbPrev = cbPrev.data(); rin.cbCur = cbCur.data(); rin.cbNext = cbNext.data();
				rin.crPrev = crPrev.data(); rin.crCur = crCur.data(); rin.crNext = crNext.data();
				rin.width = hw; rin.height = hh; rin.sourceScale = 2.0f;
				rin.camPrevToCur = CameraModel::Params{}; rin.camCurToNext = CameraModel::Params{};
				rin.camPrevUsable = true; rin.camNextUsable = true;
				rin.uniformGrainSigma = grainSig;
				rin.uniformChromaGrainSigma = grainSig;
				rin.blockLabels = labels.data();
				rin.guardGridW = gw; rin.guardGridH = gh; rin.guardBlockSrcPx = 16.0;

				Config cfg;
				cfg.enabled = true;
				cfg.enableChromaResidual = true;

				ResidualWorkspace cpuWs, gpuWs;
				ResidualOutput cpuOut, gpuOut;
				Assert::IsTrue(DetectFastObjectBlobs(cfg, rin, cpuWs, cpuOut));
				Assert::AreEqual(1u, cpuOut.blobCount);
				Assert::IsFalse(cpuOut.blobs[0].nearLargeObject, L"1-block thin racquet is NOT a large player silhouette");
				Assert::IsTrue(cpuOut.blobs[0].nearObjectContact, L"CPU Stage A sets nearObjectContact next to thin racquet");

				GpuResidualInput gpuIn;
				Assert::IsTrue(uploader.Upload(rig.warp.context.Get(), cfg, rin, gpuIn, &why));
				GpuReadbackResult rb;
				Assert::IsTrue(gpu.RunSync(rig.warp.context.Get(), cfg, gpuIn, rb, 1));
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, rin, rb, gpuWs, gpuOut));
				Assert::AreEqual(1u, gpuOut.blobCount);
				Assert::AreEqual(cpuOut.blobs[0].nearLargeObject, gpuOut.blobs[0].nearLargeObject);
				Assert::IsTrue(gpuOut.blobs[0].nearObjectContact, L"GPU Stage A must set nearObjectContact next to thin racquet");
				Assert::AreEqual(cpuOut.blobs[0].radiusPx, gpuOut.blobs[0].radiusPx, 1e-4f,
					L"GPU Stage A must apply CapsuleTruncationMoments radius restoration matching CPU 1:1");
				Assert::AreEqual(cpuOut.blobs[0].flux, gpuOut.blobs[0].flux, 1e-4f,
					L"GPU Stage A must apply CapsuleTruncationMoments luma flux restoration matching CPU 1:1");
				Assert::AreEqual(cpuOut.blobs[0].chromaFlux, gpuOut.blobs[0].chromaFlux, 1e-4f,
					L"GPU Stage A must apply CapsuleTruncationMoments chroma flux restoration matching CPU 1:1");
			}

			// 2. 10-Chord Directional Streak Matched Filter on GPU (both Luma-only TileFast & 3-DOF Chroma Tile16!) + Dipole Negative Control:
			for (int mode = 0; mode < 2; ++mode)
			{
				const bool withChroma = (mode == 1);
				std::vector<float> prev(n, 0.35f), cur(n, 0.35f), next(n, 0.35f);
				std::vector<float> cbPrev(n, 0.0f), cbCur(n, 0.0f), cbNext(n, 0.0f);
				std::vector<float> crPrev(n, 0.0f), crCur(n, 0.0f), crNext(n, 0.0f);
				// Faint 8-sample diagonal streak across two 4x4 cells:
				// Luma-only: 2.6 sigma/px (fails pixel 4.0, 4x4 box 2.6 < 4.0, 2x2 quad 2.6 < 4.235; passes 4-sample chord 5.20 > 4.432!).
				// Chroma mode: isoluminant-leaning 1.2Y + 2.1Cb + 2.0Cr (chi2/px = 9.85 < seedChi2 19.6, 4x4 cellChi2 = 9.85 < 19.6,
				// 2x2 quadChi2 = 9.85 < 21.8; 4-sample diagonal chord dChi2 = 4 * 9.85 = 39.4 > dirSeedChi2 23.6!).
				for (int s = 0; s < 8; ++s)
				{
					const size_t idx = static_cast<size_t>((20 + s) * hw + (20 + s));
					if (!withChroma)
					{
						cur[idx] += 2.6f * diffSig;
					}
					else
					{
						cur[idx] += 1.2f * diffSig;
						cbCur[idx] += 2.1f * diffSig;
						crCur[idx] += 2.0f * diffSig;
					}
				}
				// Bipolar 1D horizontal court-line pan dipole inside same 4x4 cell (+2.8 sigma row adjacent to -2.8 sigma row):
				for (int x = 40; x < 48; ++x)
				{
					cur[static_cast<size_t>(40 * hw + x)] += 2.8f * diffSig;
					cur[static_cast<size_t>(41 * hw + x)] -= 2.8f * diffSig;
				}

				ResidualInput rin;
				rin.lumaPrev = prev.data(); rin.lumaCur = cur.data(); rin.lumaNext = next.data();
				if (withChroma)
				{
					rin.cbPrev = cbPrev.data(); rin.cbCur = cbCur.data(); rin.cbNext = cbNext.data();
					rin.crPrev = crPrev.data(); rin.crCur = crCur.data(); rin.crNext = crNext.data();
					rin.uniformChromaGrainSigma = grainSig;
				}
				rin.width = hw; rin.height = hh; rin.sourceScale = 2.0f;
				rin.camPrevToCur = CameraModel::Params{}; rin.camCurToNext = CameraModel::Params{};
				rin.camPrevUsable = true; rin.camNextUsable = true;
				rin.uniformGrainSigma = grainSig;

				Config offCfg;
				offCfg.enabled = true;
				offCfg.enableChromaResidual = withChroma;
				offCfg.enableDirectionalStreakFilter = false;

				GpuResidualInput gpuIn;
				Assert::IsTrue(uploader.Upload(rig.warp.context.Get(), offCfg, rin, gpuIn, &why));
				GpuReadbackResult rbOff;
				Assert::IsTrue(gpu.RunSync(rig.warp.context.Get(), offCfg, gpuIn, rbOff, 10 + mode * 2));
				Assert::AreEqual(0u, rbOff.totalActiveCells,
					L"Negative control: with enableDirectionalStreakFilter=false, diluted diagonal streak triggers 0 GPU cells");

				Config dirCfg = offCfg;
				dirCfg.enableDirectionalStreakFilter = true;
				ResidualWorkspace cpuWs, gpuWs;
				ResidualOutput cpuOut, gpuOut;
				Assert::IsTrue(DetectFastObjectBlobs(dirCfg, rin, cpuWs, cpuOut));
				Assert::AreEqual(1u, cpuOut.blobCount);
				Assert::IsTrue(cpuOut.dirStreakTriggeredCells >= 2u);

				GpuReadbackResult rbOn;
				Assert::IsTrue(gpu.RunSync(rig.warp.context.Get(), dirCfg, gpuIn, rbOn, 11 + mode * 2));
				Assert::AreEqual(cpuOut.activeCells, rbOn.totalActiveCells,
					L"GPU CS 5.0 10-chord directional filter must match CPU activeCells 1:1 while rejecting bipolar dipole");
				Assert::IsTrue(ExtractBlobsFromGpuCells(dirCfg, rin, rbOn, gpuWs, gpuOut));
				Assert::AreEqual(1u, gpuOut.blobCount);
				Assert::AreEqual(cpuOut.dirStreakTriggeredCells, gpuOut.dirStreakTriggeredCells);
				Assert::AreEqual(cpuOut.blobs[0].cx, gpuOut.blobs[0].cx, 0.05f);
				Assert::AreEqual(cpuOut.blobs[0].cy, gpuOut.blobs[0].cy, 0.05f);
			}

			uploader.Release();
			gpu.Release();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Batch3SweptMaskNextShutterCapsuleAnd420SplitGrainAndMadSpikeParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Batch3SweptMaskNextShutterCapsuleAnd420SplitGrainAndMadSpikeParity)
		{
			using namespace FastObjects;
			const GpuTestRig& rig = EnsureGpuTestRig();
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"Batch3SweptMaskNextShutterCapsuleAnd420SplitGrainAndMadSpikeParity",
				rig.warp.available,
				rig.warp.reason.c_str()))
			{
				return;
			}
			ID3D11Device* dev = rig.warp.device.Get();
			ID3D11DeviceContext* ctx = rig.warp.context.Get();

			FastObjectGpu gpu;
			FastObjectGpuUploader uploader;
			std::string why;
			Assert::IsTrue(gpu.Init(dev, &why));
			Assert::IsTrue(uploader.Init(dev, &why));

			auto readMaskCells = [&](ID3D11Texture2D* tex, int& outCw, int& outCh) -> std::vector<uint8_t> {
				D3D11_TEXTURE2D_DESC td = {};
				tex->GetDesc(&td);
				outCw = static_cast<int>(td.Width);
				outCh = static_cast<int>(td.Height);
				D3D11_TEXTURE2D_DESC sd = td;
				sd.Usage = D3D11_USAGE_STAGING;
				sd.BindFlags = 0u;
				sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				ComPtr<ID3D11Texture2D> stg;
				Assert::IsTrue(SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, stg.ReleaseAndGetAddressOf())));
				ctx->CopyResource(stg.Get(), tex);
				D3D11_MAPPED_SUBRESOURCE mp = {};
				Assert::IsTrue(SUCCEEDED(ctx->Map(stg.Get(), 0u, D3D11_MAP_READ, 0u, &mp)));
				std::vector<uint8_t> cells(static_cast<size_t>(outCw) * static_cast<size_t>(outCh), 0u);
				for (int y = 0; y < outCh; ++y)
				{
					const uint8_t* row = static_cast<const uint8_t*>(mp.pData) + static_cast<size_t>(y) * mp.RowPitch;
					for (int x = 0; x < outCw; ++x)
						cells[static_cast<size_t>(y) * static_cast<size_t>(outCw) + static_cast<size_t>(x)] = (row[x] >= 128u) ? 1u : 0u;
				}
				ctx->Unmap(stg.Get(), 0u);
				return cells;
			};

			// Part A (FO-03 / FO-07): CSBuildFastObjectSweptMask smNextShutter (fbits |= 32u) endpoint t+1 capsule.
			{
				FastObjectTrackSet ts;
				ts.hasFrame = true;
				ts.frameIndex = 10u;
				ts.count = 1u;
				FastObjectTrack& trk = ts.tracks[0];
				trk.id = 1u;
				trk.state = ValidityState::Valid;
				trk.type = TrajectoryType::LinearGlide;
				trk.positionMeasured = true;
				trk.cx = 320.0f; trk.cy = 240.0f;
				trk.vx = 64.0f;  trk.vy = 0.0f;
				trk.radiusPx = 4.0f;
				trk.posSigmaPx = 0.5f;
				trk.disocclusionCapsule = Capsule{ trk.cx, trk.cy, trk.cx + trk.vx, trk.cy + trk.vy, 5.0f };
				trk.streakLenPx = 12.0f;
				trk.streakAngleRad = 0.0f;
				trk.hasNextStreak = true;
				trk.nextStreakLenPx = 64.0f;
				trk.nextStreakAngleRad = static_cast<float>(kPi * 0.5);

				GpuSweptMaskInput smIn;
				smIn.tracks = &ts;
				smIn.activeWidth = 640;
				smIn.activeHeight = 480;
				smIn.cellPx = 16;
				smIn.baseDilationPx = 2.0f;

				ID3D11ShaderResourceView* srv = nullptr;
				ID3D11Texture2D* tex = nullptr;
				Assert::IsTrue(gpu.BuildSweptCorridorMask(ctx, smIn, srv, &tex));
				Assert::IsNotNull(tex);
				int cw = 0, ch = 0;
				const std::vector<uint8_t> cellsOn = readMaskCells(tex, cw, ch);
				size_t mismatches = 0u;
				for (int cy = 0; cy < ch; ++cy)
				{
					for (int cx = 0; cx < cw; ++cx)
					{
						const float px = (static_cast<float>(cx) + 0.5f) * 16.0f;
						const float py = (static_cast<float>(cy) + 0.5f) * 16.0f;
						const uint8_t want = IsProtectedForTemporalDetail(ts, px, py, 2.0f + 8.0f * 1.41421356f) ? 1u : 0u;
						if (cellsOn[static_cast<size_t>(cy) * static_cast<size_t>(cw) + static_cast<size_t>(cx)] != want)
							++mismatches;
					}
				}
				Assert::AreEqual(static_cast<size_t>(0u), mismatches,
					L"FO-03/FO-07: CSBuildFastObjectSweptMask with smNextShutter must match CPU IsProtectedForTemporalDetail 1:1");
				const size_t wingIdx = static_cast<size_t>(13) * static_cast<size_t>(cw) + 24u;
				Assert::AreEqual(static_cast<uint8_t>(1u), cellsOn[wingIdx],
					L"FO-03/FO-07: Valid measured track with hasNextStreak=true must protect t+1 vertical shutter wing cell");

				trk.hasNextStreak = false;
				Assert::IsTrue(gpu.BuildSweptCorridorMask(ctx, smIn, srv, &tex));
				const std::vector<uint8_t> cellsNoNext = readMaskCells(tex, cw, ch);
				Assert::AreEqual(static_cast<uint8_t>(0u), cellsNoNext[wingIdx],
					L"Negative control: hasNextStreak=false must NOT protect t+1 vertical shutter wing cell");

				trk.hasNextStreak = true;
				trk.state = ValidityState::Coasting;
				trk.positionMeasured = false;
				Assert::IsTrue(gpu.BuildSweptCorridorMask(ctx, smIn, srv, &tex));
				const std::vector<uint8_t> cellsCoast = readMaskCells(tex, cw, ch);
				Assert::AreEqual(static_cast<uint8_t>(0u), cellsCoast[wingIdx],
					L"Negative control: Coasting track must NOT emit smNextShutter capsule");
			}

			// Part B (FO-23): CSResidualTile16 4:2:0 split-grain cell straddling a P10g grain-variance jump +
			// large P8 Label::Object border (borderVarMul) with an isoluminant chroma sub-quad, verifying exact maxChi2 parity.
			{
				const int hw = 128, hh = 64;
				const int cw = hw / 2, ch = hh / 2;
				const size_t n = static_cast<size_t>(hw * hh);
				const size_t cn = static_cast<size_t>(cw * ch);
				// Isoluminant luma planes (z_Y == 0 everywhere, so peak chi^2 comes strictly from 4:2:0 chroma!).
				std::vector<float> yPrev(n, 0.35f), yCur(n, 0.35f), yNext(n, 0.35f);
				std::vector<float> cbPrev(cn, 0.0f), cbCur(cn, 0.0f), cbNext(cn, 0.0f);
				std::vector<float> crPrev(cn, 0.0f), crCur(cn, 0.0f), crNext(cn, 0.0f);

				// Use 4.0 src-px (2x2 working-sample) P10g & P8 blocks so 4x4 Stage A cell (cellX=8, cellY=6 -> hx in [32..35], hy in [24..27])
				// straddles gbx=16 (low grain sigma=0.005, Label::Camera) and gbx=17 (high grain sigma=0.05, outer border of large Label::Object).
				const int gW = (hw * 2) / 4;
				const int gH = (hh * 2) / 4;
				std::vector<float> grainVar(static_cast<size_t>(gW * gH), 0.005f * 0.005f);
				for (int gy = 0; gy < gH; ++gy)
					for (int gx = 17; gx < gW; ++gx)
						grainVar[static_cast<size_t>(gy * gW + gx)] = 0.05f * 0.05f;
				// Also mark a pure high-noise Camera patch around gbx in [3..6] for negative-control twin suppression:
				for (int gy = 0; gy < gH; ++gy)
					for (int gx = 3; gx <= 6; ++gx)
						grainVar[static_cast<size_t>(gy * gW + gx)] = 0.05f * 0.05f;

				std::vector<uint8_t> labels(static_cast<size_t>(gW * gH), 0u);
				// Large 16x16-block (64x64 src-px) P8 Label::Object with genuine interior so gbx=17 gets kLargeObjBorder (borderVarMul=2.25):
				for (int gy = 6; gy <= 21; ++gy)
					for (int gx = 17; gx <= 32; ++gx)
						labels[static_cast<size_t>(gy * gW + gx)] = static_cast<uint8_t>(CameraModel::Label::Object);

				// Inject isoluminant 4:2:0 chroma in straddling cell (cellX=8, cellY=6 -> chroma cx in {16, 17}, cy in {12, 13})
				// and an identical chroma delta in the high-noise Camera cell (cellX=2, cellY=6 -> chroma cx in {4, 5}, cy in {12, 13}):
				for (int cyOff = 0; cyOff < 2; ++cyOff)
				{
					for (int cxOff = 0; cxOff < 2; ++cxOff)
					{
						cbCur[static_cast<size_t>((12 + cyOff) * cw + (16 + cxOff))] = 0.032f;
						crCur[static_cast<size_t>((12 + cyOff) * cw + (16 + cxOff))] = -0.032f;
						cbCur[static_cast<size_t>((12 + cyOff) * cw + (4 + cxOff))] = 0.032f;
						crCur[static_cast<size_t>((12 + cyOff) * cw + (4 + cxOff))] = -0.032f;
					}
				}

				ResidualInput rin;
				rin.lumaPrev = yPrev.data(); rin.lumaCur = yCur.data(); rin.lumaNext = yNext.data();
				rin.cbPrev = cbPrev.data(); rin.cbCur = cbCur.data(); rin.cbNext = cbNext.data();
				rin.crPrev = crPrev.data(); rin.crCur = crCur.data(); rin.crNext = crNext.data();
				rin.width = hw; rin.height = hh;
				rin.chromaWidth = cw; rin.chromaHeight = ch;
				rin.sourceScale = 2.0f;
				rin.camPrevToCur = CameraModel::Params{};
				rin.camCurToNext = CameraModel::Params{};
				rin.camPrevUsable = true; rin.camNextUsable = true;
				rin.picture = CameraModel::Rect{ 0, 0, hw * 2, hh * 2 };
				rin.grainVarMap = grainVar.data();
				rin.grainGridW = gW; rin.grainGridH = gH; rin.grainBlockSrcPx = 4.0;
				rin.blockLabels = labels.data();
				rin.guardGridW = gW; rin.guardGridH = gH; rin.guardBlockSrcPx = 4.0;

				Config cfg;
				cfg.enabled = true;
				cfg.enableChromaResidual = true;

				ResidualWorkspace cpuWs, gpuWs;
				ResidualOutput cpuOut, gpuOut;
				Assert::IsTrue(DetectFastObjectBlobs(cfg, rin, cpuWs, cpuOut));

				GpuResidualInput gin;
				Assert::IsTrue(uploader.Upload(ctx, cfg, rin, gin, &why));
				std::unique_ptr<GpuReadbackResult> rbPtr(new GpuReadbackResult());
				GpuReadbackResult& rb = *rbPtr;
				Assert::IsTrue(gpu.RunSync(ctx, cfg, gin, rb, 20u));
				Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, rin, rb, gpuWs, gpuOut));

				Assert::AreEqual(1u, cpuOut.activeCells,
					L"Only the straddling split-grain cell (8,6) must trigger; high-noise twin (2,6) must be suppressed");
				Assert::AreEqual(cpuOut.activeCells, rb.totalActiveCells,
					L"FO-23: 4:2:0 split-grain s16DiffVar + borderVarMul GPU activeCells must match CPU 1:1");
				Assert::AreEqual(1u, rb.cellCount);

				const GpuActiveCell& gpuCell = rb.cells[0];
				Assert::AreEqual(8u, gpuCell.CellX());
				Assert::AreEqual(6u, gpuCell.CellY());
				const size_t cellIdx = static_cast<size_t>(gpuCell.CellY()) * static_cast<size_t>(rb.cellW) + gpuCell.CellX();
				const CellDescriptor& cpuCell = cpuWs.cells[cellIdx];
				// Isoluminant cell (z_Y == 0): GpuActiveCell::maxAbsZ stores sqrt(maxChi2).
				const float gpuMaxChi2 = gpuCell.maxAbsZ * gpuCell.maxAbsZ;
				Assert::IsTrue(cpuCell.maxChi2 > 0.0f, L"Isoluminant 4:2:0 split-grain cell must have positive maxChi2");
				Assert::IsTrue(std::fabs(cpuCell.maxChi2 - gpuMaxChi2) < 1e-3f,
					L"FO-23: GPU CSResidualTile16 per-pixel s16DiffVar + borderVarMul maxChi2 must match CPU within 1e-3");
				Assert::AreEqual(1u, cpuOut.blobCount, L"FO-23: CPU must extract 1 blob from isoluminant split-grain cell");
				Assert::AreEqual(1u, gpuOut.blobCount, L"FO-23: GPU must extract 1 blob from isoluminant split-grain cell");
				Assert::IsTrue(std::fabs(cpuCell.maxChi2 - gpuOut.blobs[0].peakSnr * gpuOut.blobs[0].peakSnr) < 1e-3f,
					L"FO-23: extracted GPU blob peakSnr^2 must match CPU cell maxChi2 within 1e-3");
				Assert::IsTrue(std::fabs(cpuOut.blobs[0].peakSnr - gpuOut.blobs[0].peakSnr) < 1e-3f,
					L"FO-23: extracted GPU blob peakSnr must match CPU blob peakSnr within 1e-3");
				Assert::IsTrue(std::hypot(cpuOut.blobs[0].cx - gpuOut.blobs[0].cx, cpuOut.blobs[0].cy - gpuOut.blobs[0].cy) < 1e-2f,
					L"FO-23: extracted GPU blob centroid must match CPU blob centroid within 1e-2 px");
			}

			// Part C (M6-1): MAD reuse retains across ActiveTileOnly -> FullFrame steady transition,
			// but auto-invalidates on >2x active-cell density spike (>8 cells).
			{
				gpu.ResetMadState();
				const int hw = 128, hh = 64;
				const size_t n = static_cast<size_t>(hw * hh);
				// Three independent noisy quiet planes so temporal diffs |cur - prev| exceed sigmaQ (~0.00113)
				// and warm GPU MAD without falling back to quant (aliasing cur == prev produces 0 non-zero MAD samples).
				auto makeQuietPlane = [&](uint32_t seed) {
					std::vector<float> plane(n, 0.35f);
					uint32_t s = seed;
					for (size_t i = 0; i < n; ++i)
					{
						s = s * 1664525u + 1013904223u;
						const float u = static_cast<float>((s >> 8) & 0xFFFFu) / 65535.0f - 0.5f;
						plane[i] += u * 0.012f;
					}
					return plane;
				};
				const std::vector<float> quietPrev = makeQuietPlane(0x13579BDFu);
				const std::vector<float> quietCur = makeQuietPlane(0x2468ACE0u);
				const std::vector<float> quietNext = makeQuietPlane(0x9E3779B9u);
				std::vector<float> spikeCur = quietCur;
				for (int r = 0; r < 4; ++r)
				{
					for (int c = 0; c < 4; ++c)
					{
						const int bx = 12 + c * 28;
						const int by = 8 + r * 14;
						for (int dy = -1; dy <= 1; ++dy)
							for (int dx = -1; dx <= 1; ++dx)
								spikeCur[static_cast<size_t>((by + dy) * hw + (bx + dx))] += 0.25f;
					}
				}

				Config cfg;
				cfg.enabled = true;
				cfg.enableChromaResidual = false;

				ResidualInput rin;
				rin.lumaPrev = quietPrev.data(); rin.lumaCur = quietCur.data(); rin.lumaNext = quietNext.data();
				rin.width = hw; rin.height = hh; rin.sourceScale = 2.0f;
				rin.camPrevToCur = CameraModel::Params{};
				rin.camCurToNext = CameraModel::Params{};
				rin.camPrevUsable = true; rin.camNextUsable = true;
				rin.picture = CameraModel::Rect{ 0, 0, hw * 2, hh * 2 };

				GpuResidualInput gin;
				Assert::IsTrue(uploader.Upload(ctx, cfg, rin, gin, &why));
				gin.allowSteadyMadReuse = true;
				gin.dtFromPrevSec = 1.0 / 60.0;

				std::unique_ptr<GpuReadbackResult> rb1(new GpuReadbackResult());
				std::unique_ptr<GpuReadbackResult> rb2(new GpuReadbackResult());
				std::unique_ptr<GpuReadbackResult> rb3(new GpuReadbackResult());
				std::unique_ptr<GpuReadbackResult> rb4(new GpuReadbackResult());
				std::unique_ptr<GpuReadbackResult> rb5(new GpuReadbackResult());
				Assert::IsTrue(gpu.RunSync(ctx, cfg, gin, *rb1, 100u));
				Assert::IsFalse(rb1->madReusedFromPrev, L"First frame must compute fresh MAD");

				GpuActiveTile tile;
				tile.originX = 64u; tile.originY = 0u; tile.flags = 0u; tile.priority = 0u;
				gin.activeTiles = &tile;
				gin.activeTileCount = 1u;
				gin.activeTileCap = 4u;
				gin.totalRequestedTiles = 1u;
				Assert::IsTrue(gpu.RunSync(ctx, cfg, gin, *rb2, 101u));
				Assert::IsTrue(rb2->madReusedFromPrev, L"Steady ActiveTileOnly frame must reuse warm MAD");

				gin.activeTiles = nullptr;
				gin.activeTileCount = 0u;
				gin.totalRequestedTiles = 0u;
				Assert::IsTrue(gpu.RunSync(ctx, cfg, gin, *rb3, 102u));
				Assert::IsTrue(rb3->madReusedFromPrev,
					L"M6-1: ActiveTileOnly -> quiet FullFrame transition must retain MAD reuse (density normalized by evaluatedCells)");

				rin.lumaCur = spikeCur.data();
				Assert::IsTrue(uploader.Upload(ctx, cfg, rin, gin, &why));
				gin.allowSteadyMadReuse = true;
				gin.dtFromPrevSec = 1.0 / 60.0;
				Assert::IsTrue(gpu.RunSync(ctx, cfg, gin, *rb4, 103u));
				Assert::IsTrue(rb4->totalActiveCells >= 12u, L"Spike frame must produce >= 12 active cells");

				rin.lumaCur = quietCur.data();
				Assert::IsTrue(uploader.Upload(ctx, cfg, rin, gin, &why));
				gin.allowSteadyMadReuse = true;
				gin.dtFromPrevSec = 1.0 / 60.0;
				Assert::IsTrue(gpu.RunSync(ctx, cfg, gin, *rb5, 104u));
				Assert::IsFalse(rb5->madReusedFromPrev,
					L"M6-1: >2x active-cell density spike (>8 cells) must auto-invalidate cached MAD for the next frame");
			}

			uploader.Release();
			gpu.Release();
		}

	};
}
