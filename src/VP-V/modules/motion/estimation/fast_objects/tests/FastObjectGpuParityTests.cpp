// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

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
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectGpu.h>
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
			bool initialized = false;
		};

		// Released explicitly in TEST_CLASS_CLEANUP (never under the DLL unload loader lock).
		std::unique_ptr<GpuTestRig>& GlobalRigSlot()
		{
			static std::unique_ptr<GpuTestRig> sRig;
			return sRig;
		}

		std::string NarrowAscii(const wchar_t* ws)
		{
			std::string out;
			if (!ws)
				return out;
			for (const wchar_t* p = ws; *p != 0; ++p)
				out.push_back((*p >= 32 && *p < 127) ? static_cast<char>(*p) : '?');
			return out;
		}

		const GpuTestRig& EnsureGpuTestRig()
		{
			std::unique_ptr<GpuTestRig>& slot = GlobalRigSlot();
			if (slot && slot->initialized)
				return *slot;

			slot.reset(new GpuTestRig());
			const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };

			// 1. Create deterministic WARP CS 5.0 device.
			{
				D3D_FEATURE_LEVEL gotLevel = D3D_FEATURE_LEVEL_11_0;
				HRESULT hr = D3D11CreateDevice(
					nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
					levels, 2, D3D11_SDK_VERSION,
					&slot->warp.device, &gotLevel, &slot->warp.context);
				if (FAILED(hr))
				{
					hr = D3D11CreateDevice(
						nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
						levels + 1, 1, D3D11_SDK_VERSION,
						&slot->warp.device, &gotLevel, &slot->warp.context);
				}
				if (SUCCEEDED(hr) && slot->warp.device && slot->warp.context)
				{
					slot->warp.name = "WARP";
					slot->warp.isHardware = false;
					slot->warp.available = true;
				}
				else
				{
					slot->warp.reason = "D3D11 WARP CS 5.0 device unavailable";
				}
			}

			// 2. Enumerate hardware DXGI adapters (prefer discrete NVIDIA/AMD adapter with largest dedicated VRAM).
			{
				ComPtr<IDXGIFactory1> factory;
				if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf()))))
				{
					ComPtr<IDXGIAdapter1> bestAdapter;
					std::string bestName;
					SIZE_T bestVram = 0;
					bool haveBest = false;

					ComPtr<IDXGIAdapter1> ad;
					for (UINT i = 0; factory->EnumAdapters1(i, ad.ReleaseAndGetAddressOf()) == S_OK; ++i)
					{
						DXGI_ADAPTER_DESC1 desc = {};
						if (FAILED(ad->GetDesc1(&desc)))
							continue;
						if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)
							continue;
						const std::string adName = NarrowAscii(desc.Description);
						if (!haveBest || desc.DedicatedVideoMemory > bestVram)
						{
							bestAdapter = ad;
							bestName = adName;
							bestVram = desc.DedicatedVideoMemory;
							haveBest = true;
						}
					}

					if (haveBest && bestAdapter)
					{
						D3D_FEATURE_LEVEL gotLevel = D3D_FEATURE_LEVEL_11_0;
						HRESULT hr = D3D11CreateDevice(
							bestAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
							levels, 2, D3D11_SDK_VERSION,
							&slot->hardware.device, &gotLevel, &slot->hardware.context);
						if (FAILED(hr))
						{
							hr = D3D11CreateDevice(
								bestAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
								levels + 1, 1, D3D11_SDK_VERSION,
								&slot->hardware.device, &gotLevel, &slot->hardware.context);
						}
						if (SUCCEEDED(hr) && slot->hardware.device && slot->hardware.context)
						{
							slot->hardware.name = bestName;
							slot->hardware.isHardware = true;
							slot->hardware.available = true;
						}
						else
						{
							slot->hardware.reason = "D3D11CreateDevice failed on hardware adapter " + bestName;
						}
					}
					else
					{
						slot->hardware.reason = "no non-software DXGI hardware adapter present";
					}
				}
				else
				{
					slot->hardware.reason = "CreateDXGIFactory1 failed";
				}
			}

			slot->initialized = true;
			return *slot;
		}

		std::vector<const D3D11Backend*> ActiveBackends(const GpuTestRig& rig)
		{
			std::vector<const D3D11Backend*> list;
			if (rig.warp.available)
				list.push_back(&rig.warp);
			if (rig.hardware.available)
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
			//   noiseBuf = 16 B, cbParams = 256 B
			//   total = 16,784 B (16.390625 KiB <= 32 KiB) at ANY resolution including 4K60!
			constexpr size_t kExpectedCompactBytes = static_cast<size_t>(kMaxActiveCells + 2u) * sizeof(GpuActiveCell);
			constexpr size_t kExpectedTotalSparseVramBytes =
				kExpectedCompactBytes * static_cast<size_t>(1 + FastObjectGpu::kStagingRingSlots) + 16u + 256u;
			constexpr size_t kVramBudgetCapBytes = 32u * 1024u; // 32 KiB ceiling

			Assert::AreEqual(static_cast<size_t>(16784u), kExpectedTotalSparseVramBytes);
			Assert::AreEqual(static_cast<size_t>(0u), FastObjectGpu::EstimatedVramBytes(1920, 1080, false, false, false),
				L"EstimatedVramBytes must be strictly 0 when enabled == false");
			Assert::AreEqual(static_cast<size_t>(0u), FastObjectGpu::EstimatedVramBytes(0, 0, false, true, false),
				L"EstimatedVramBytes must be strictly 0 for non-positive dimensions");
			Assert::AreEqual(kExpectedTotalSparseVramBytes, FastObjectGpu::EstimatedVramBytes(1920, 1080, false, true, false),
				L"4K half-res (1920x1080) default sparse VRAM must equal 16,784 B (16.39 KiB)");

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
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HardwareGpuBenchmarkDiagnostics4K60And1080p60)
		{
			using namespace FastObjects;

			const GpuTestRig& rig = EnsureGpuTestRig();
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
				Assert::AreEqual(static_cast<size_t>(16784u), vramBytes,
					L"Hardware GPU AllocatedVramBytes must equal exact 16,784 B (16.39 KiB)");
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
	};
}
