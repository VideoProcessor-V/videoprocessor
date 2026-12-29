// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Independent Adversarial Red-Team Tests for Scene Camera Step 1 (NVIDIA D3D11_1 hardware tests).
// Implements CAMERA-BUILD-SPEC-2 Section 9 Test 1 and Claude's 2026-12-28 Camera Order items (a)-(b):
//   1. ReferenceS20_ByteEqualOutvAndCamEvenPairs2To30:
//      Runs S20 (lagMax=3, N=32, chain=false, useP=true, CameraRule) on NVIDIA D3D11_1 and asserts
//      strict memcmp == 0 byte-equality against reference\S20\outv.raw and cam.raw[0..8] on every
//      even pair t in {2, 4, ..., 30}, with mandatory in-test negative control proving a perturbed
//      input produces memcmp != 0 on both cam.raw and outv.raw.
//   2. ReferenceSkil0_ByteEqualOutvAndCamEvenPairs2To30:
//      Runs skil0 (lagMax=4, N=32, chain=false, useP=true, CameraRule) and asserts strict memcmp == 0
//      byte-equality against reference\skil0\outv.raw and cam.raw[0..8] on every even pair 2..30,
//      then proves ResetState() isolation by running S20 -> ResetState() -> skil0 on the SAME
//      CardCameraRunner instance with zero cross-clip GPU state leakage, plus negative control
//      confirming wrong lagMax=3 diverges on skil0.
//   3. CorrectionModeNone_ServesByteEqualCameraWithoutRunningCorrection:
//      Runs S20 with CorrectionMode::None (and null matcher field pointer) and asserts:
//        (a) cam.raw[0..8] on even pairs 2..30 remains 100% byte-equal (memcmp == 0) to stored cam.raw,
//        (b) ReadbackOutputField stays 100% all-zero bytes (negative control proving correction did NOT run),
//        (c) CameraRule on the same runner populates non-zero output byte-equal to S20\outv.raw.
//   4. FeatureLevel11_0RejectedCleanlyWithoutCrash:
//      Creates an explicit D3D_FEATURE_LEVEL_11_0 device on the NVIDIA adapter and asserts
//      CardCameraRunner::Init returns false with a non-empty LastError() explaining the 11_1
//      feature-level requirement, plus positive control confirming FL 11_1 succeeds on the same adapter.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <VP-V/modules/motion/estimation/scene_camera/CardCameraRunner.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include "CppUnitTest.h"

#include <d3d11_1.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		namespace fs = std::filesystem;
		using Microsoft::WRL::ComPtr;

		constexpr uint32_t kNvidiaVendorIdStep1 = 0x10DEu;
		constexpr int kRefClipPairs = 32;
		constexpr int kRefClipHalfFrames = kRefClipPairs + 1;
		constexpr int kLagMaxS20 = 3;   // 24p: round(24 / 8) = 3 (CAMERA-BUILD-SPEC-2 Section 4)
		constexpr int kLagMaxSkil0 = 4; // 30p: round(30 / 8) = 4 (CAMERA-BUILD-SPEC-2 Section 4)

		constexpr std::size_t kHalfFrameBytes =
			static_cast<std::size_t>(VpSceneCamera::kHalfWidth) * static_cast<std::size_t>(VpSceneCamera::kHalfHeight);
		constexpr std::size_t kVecPairFloats =
			static_cast<std::size_t>(VpSceneCamera::kNvofCellCount) * 4u;
		constexpr std::size_t kFieldPairFloats =
			static_cast<std::size_t>(VpSceneCamera::kBlockCount) * 4u;
		constexpr std::size_t kCamPairFloats =
			static_cast<std::size_t>(VpSceneCamera::kCameraStateFloats);

		constexpr std::size_t kExpectedHalfBytes = static_cast<std::size_t>(kRefClipHalfFrames) * kHalfFrameBytes;
		constexpr std::size_t kExpectedVecBytes = static_cast<std::size_t>(kRefClipPairs) * kVecPairFloats * sizeof(float);
		constexpr std::size_t kExpectedFieldBytes = static_cast<std::size_t>(kRefClipPairs) * kFieldPairFloats * sizeof(float);
		constexpr std::size_t kExpectedCamBytes = static_cast<std::size_t>(kRefClipPairs) * kCamPairFloats * sizeof(float);

		const char* const kDefaultCameraRefRoot = "D:\\codex\\reviews-scratch\\camera-test-11\\reference";

		struct Step1VramUsersResetGuard
		{
			Step1VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
			~Step1VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
			Step1VramUsersResetGuard(const Step1VramUsersResetGuard&) = delete;
			Step1VramUsersResetGuard& operator=(const Step1VramUsersResetGuard&) = delete;
		};

		std::wstring Step1GpuToWide(const std::string& text)
		{
			return std::wstring(text.begin(), text.end());
		}

		std::string Step1GpuToLower(std::string s)
		{
			for (char& ch : s)
				ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
			return s;
		}

		uint32_t Step1FloatBits(float v) noexcept
		{
			uint32_t bits = 0;
			std::memcpy(&bits, &v, sizeof(bits));
			return bits;
		}

		std::string Step1ResolveReferenceRoot()
		{
			char* val = nullptr;
			std::size_t len = 0;
			std::string root;
			if (_dupenv_s(&val, &len, "VP_CAMERA_REF_ROOT") == 0 && val && val[0] != '\0')
				root = val;
			std::free(val);
			if (root.empty())
				root = kDefaultCameraRefRoot;
			return root;
		}

		void Step1ReadExactRawFile(const fs::path& path, void* dst, std::size_t expectedBytes)
		{
			std::ifstream in(path, std::ios::binary | std::ios::ate);
			if (!in.is_open())
			{
				const std::string msg = "Missing camera Step 1 reference file: " + path.string();
				Logger::WriteMessage((msg + "\n").c_str());
				Assert::Fail(Step1GpuToWide(msg).c_str());
			}
			const std::streamoff actualBytes = in.tellg();
			if (actualBytes < 0 || static_cast<std::size_t>(actualBytes) != expectedBytes)
			{
				char msg[320] = {};
				std::snprintf(msg, sizeof(msg),
					"Reference file size mismatch for %s: actual=%lld bytes, expected=%zu bytes",
					path.string().c_str(),
					static_cast<long long>(actualBytes),
					expectedBytes);
				Logger::WriteMessage((std::string(msg) + "\n").c_str());
				Assert::Fail(Step1GpuToWide(msg).c_str());
			}
			in.seekg(0, std::ios::beg);
			in.read(static_cast<char*>(dst), static_cast<std::streamsize>(expectedBytes));
			if (!in.good())
			{
				const std::string msg = "Failed reading reference file: " + path.string();
				Logger::WriteMessage((msg + "\n").c_str());
				Assert::Fail(Step1GpuToWide(msg).c_str());
			}
		}

		struct CameraReferenceClipData
		{
			std::string name;
			std::vector<uint8_t> half;  // 33 * 960 * 540 bytes
			std::vector<float> vec;     // 32 * 240 * 135 * 4 floats
			std::vector<float> match;   // 32 * 8040 * 4 floats
			std::vector<float> outv;    // 32 * 8040 * 4 floats
			std::vector<float> cam;     // 32 * 128 floats

			const uint8_t* HalfFrame(int frameIndex) const noexcept
			{
				return half.data() + static_cast<std::size_t>(frameIndex) * kHalfFrameBytes;
			}
			const float* VecPair(int pairIndex) const noexcept
			{
				return vec.data() + static_cast<std::size_t>(pairIndex) * kVecPairFloats;
			}
			const float* MatchPair(int pairIndex) const noexcept
			{
				return match.data() + static_cast<std::size_t>(pairIndex) * kFieldPairFloats;
			}
			const float* ExpectedOutvPair(int pairIndex) const noexcept
			{
				return outv.data() + static_cast<std::size_t>(pairIndex) * kFieldPairFloats;
			}
			const float* ExpectedCamPair(int pairIndex) const noexcept
			{
				return cam.data() + static_cast<std::size_t>(pairIndex) * kCamPairFloats;
			}
		};

		CameraReferenceClipData Step1LoadReferenceClip(const char* clipName)
		{
			const fs::path clipDir = fs::path(Step1ResolveReferenceRoot()) / clipName;
			CameraReferenceClipData data;
			data.name = clipName;
			data.half.resize(kExpectedHalfBytes);
			data.vec.resize(static_cast<std::size_t>(kRefClipPairs) * kVecPairFloats);
			data.match.resize(static_cast<std::size_t>(kRefClipPairs) * kFieldPairFloats);
			data.outv.resize(static_cast<std::size_t>(kRefClipPairs) * kFieldPairFloats);
			data.cam.resize(static_cast<std::size_t>(kRefClipPairs) * kCamPairFloats);

			Step1ReadExactRawFile(clipDir / "half.raw", data.half.data(), kExpectedHalfBytes);
			Step1ReadExactRawFile(clipDir / "vec.raw", data.vec.data(), kExpectedVecBytes);
			Step1ReadExactRawFile(clipDir / "match.raw", data.match.data(), kExpectedFieldBytes);
			Step1ReadExactRawFile(clipDir / "outv.raw", data.outv.data(), kExpectedFieldBytes);
			Step1ReadExactRawFile(clipDir / "cam.raw", data.cam.data(), kExpectedCamBytes);
			return data;
		}

		bool Step1AcquireNvidiaDeviceOrSkip(
			const char* testName,
			ComPtr<ID3D11Device>& outDevice,
			ComPtr<ID3D11DeviceContext>& outContext)
		{
			ID3D11Device* rawDev = nullptr;
			ID3D11DeviceContext* rawCtx = nullptr;
			std::string err;
			if (VpSceneCamera::CreateNvidiaD3D11_1Device(&rawDev, &rawCtx, &err))
			{
				outDevice.Attach(rawDev);
				outContext.Attach(rawCtx);
				return true;
			}
			return HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				testName,
				false,
				"NVIDIA D3D11_1 device unavailable: " + err);
		}

		bool Step1FindNvidiaAdapterOrSkip(const char* testName, ComPtr<IDXGIAdapter1>& outAdapter)
		{
			ComPtr<IDXGIFactory1> factory;
			const HRESULT fhr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
			Assert::IsTrue(SUCCEEDED(fhr), L"CreateDXGIFactory1 failed");

			for (UINT idx = 0;; ++idx)
			{
				ComPtr<IDXGIAdapter1> adapter;
				const HRESULT hr = factory->EnumAdapters1(idx, &adapter);
				if (hr == DXGI_ERROR_NOT_FOUND)
					break;
				Assert::IsTrue(SUCCEEDED(hr), L"EnumAdapters1 failed");
				DXGI_ADAPTER_DESC1 desc{};
				if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == kNvidiaVendorIdStep1)
				{
					outAdapter = std::move(adapter);
					return true;
				}
			}

			return HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				testName,
				false,
				"no NVIDIA DXGI adapter (VendorId 0x10DE) found");
		}

		void Step1AssertCam0To8ByteEqual(
			const char* clipName,
			int pairIndex,
			const std::array<float, VpSceneCamera::kCameraStateFloats>& actualHs,
			const float* expectedCam)
		{
			if (std::memcmp(actualHs.data(), expectedCam, 9u * sizeof(float)) == 0)
				return;

			int firstIdx = -1;
			int diffCount = 0;
			for (int i = 0; i < 9; ++i)
			{
				const uint32_t gotBits = Step1FloatBits(actualHs[static_cast<std::size_t>(i)]);
				const uint32_t expBits = Step1FloatBits(expectedCam[i]);
				if (gotBits != expBits)
				{
					if (firstIdx < 0)
						firstIdx = i;
					++diffCount;
				}
			}
			if (firstIdx < 0)
				firstIdx = 0;
			char msg[384] = {};
			std::snprintf(msg, sizeof(msg),
				"CAM BYTE MISMATCH clip=%s pair=%d firstIdx=%d (total %d/9): actual=%.9g (0x%08X) expected=%.9g (0x%08X)",
				clipName,
				pairIndex,
				firstIdx,
				diffCount,
				actualHs[static_cast<std::size_t>(firstIdx)],
				Step1FloatBits(actualHs[static_cast<std::size_t>(firstIdx)]),
				expectedCam[firstIdx],
				Step1FloatBits(expectedCam[firstIdx]));
			Logger::WriteMessage((std::string(msg) + "\n").c_str());
			Assert::Fail(Step1GpuToWide(msg).c_str());
		}

		void Step1AssertOutvByteEqual(
			const char* clipName,
			int pairIndex,
			const std::vector<float>& actualOutv,
			const float* expectedOutv)
		{
			Assert::AreEqual<std::size_t>(kFieldPairFloats, actualOutv.size(),
				L"ReadbackOutputField must return 8040 * 4 floats");
			if (std::memcmp(actualOutv.data(), expectedOutv, kFieldPairFloats * sizeof(float)) == 0)
				return;

			static constexpr const char* kCompNames[4] = { "vx", "vy", "statedError", "takenFlags" };
			int firstBlock = -1;
			int firstComp = -1;
			int diffFloats = 0;
			int diffBlocks = 0;
			for (int b = 0; b < VpSceneCamera::kBlockCount; ++b)
			{
				bool blockDiff = false;
				for (int c = 0; c < 4; ++c)
				{
					const std::size_t idx = static_cast<std::size_t>(b) * 4u + static_cast<std::size_t>(c);
					if (Step1FloatBits(actualOutv[idx]) != Step1FloatBits(expectedOutv[idx]))
					{
						if (firstBlock < 0)
						{
							firstBlock = b;
							firstComp = c;
						}
						++diffFloats;
						blockDiff = true;
					}
				}
				if (blockDiff)
					++diffBlocks;
			}

			if (firstBlock < 0 || firstComp < 0)
			{
				firstBlock = 0;
				firstComp = 0;
			}
			const std::size_t fIdx = static_cast<std::size_t>(firstBlock) * 4u + static_cast<std::size_t>(firstComp);
			const int bx = firstBlock % VpSceneCamera::kBlockCols;
			const int by = firstBlock / VpSceneCamera::kBlockCols;
			char msg[448] = {};
			std::snprintf(msg, sizeof(msg),
				"OUTV BYTE MISMATCH clip=%s pair=%d block=%d (%d,%d) comp=%d(%s) [diff=%d floats in %d blocks]: "
				"actual=%.9g (0x%08X) expected=%.9g (0x%08X)",
				clipName,
				pairIndex,
				firstBlock,
				bx,
				by,
				firstComp,
				kCompNames[firstComp],
				diffFloats,
				diffBlocks,
				actualOutv[fIdx],
				Step1FloatBits(actualOutv[fIdx]),
				expectedOutv[fIdx],
				Step1FloatBits(expectedOutv[fIdx]));
			Logger::WriteMessage((std::string(msg) + "\n").c_str());
			Assert::Fail(Step1GpuToWide(msg).c_str());
		}

		struct ClipRunCapture
		{
			std::array<std::array<float, VpSceneCamera::kCameraStateFloats>, kRefClipPairs> cam{};
			std::vector<std::vector<float>> outv;
		};

		// Drives CardCameraRunner over all 32 pairs matching card.cpp:42-57 verbatim:
		// upload half[0] before pair 0 (t = -1), then for t = 0..31 upload half[t+1] and RunPair(t, ...).
		ClipRunCapture Step1RunReferenceSequence(
			VpSceneCamera::CardCameraRunner& runner,
			const CameraReferenceClipData& clip,
			int lagMax,
			VpSceneCamera::CorrectionMode mode,
			const float* vecOverrideAllPairs = nullptr)
		{
			ClipRunCapture capture;
			capture.outv.resize(kRefClipPairs);

			// t = -1 in card.cpp:45-47: upload half[0] and preprocess BlurX/BlurY/Slope into slot 0.
			if (!runner.UploadHalfPictureAndPreprocess(0, clip.HalfFrame(0)))
			{
				const std::string msg = "UploadHalfPictureAndPreprocess(0) failed: " + runner.LastError();
				Logger::WriteMessage((msg + "\n").c_str());
				Assert::Fail(Step1GpuToWide(msg).c_str());
			}

			for (int t = 0; t < kRefClipPairs; ++t)
			{
				if (!runner.UploadHalfPictureAndPreprocess(t + 1, clip.HalfFrame(t + 1)))
				{
					const std::string msg = "UploadHalfPictureAndPreprocess(" + std::to_string(t + 1) + ") failed: " + runner.LastError();
					Logger::WriteMessage((msg + "\n").c_str());
					Assert::Fail(Step1GpuToWide(msg).c_str());
				}

				const float* vecPtr = vecOverrideAllPairs
					? (vecOverrideAllPairs + static_cast<std::size_t>(t) * kVecPairFloats)
					: clip.VecPair(t);
				const float* matchPtr = (mode == VpSceneCamera::CorrectionMode::None)
					? nullptr
					: clip.MatchPair(t);

				if (!runner.RunPair(t, vecPtr, matchPtr, lagMax, /*chain=*/false, /*useP=*/true, mode))
				{
					const std::string msg = "RunPair(" + std::to_string(t) + ") failed: " + runner.LastError();
					Logger::WriteMessage((msg + "\n").c_str());
					Assert::Fail(Step1GpuToWide(msg).c_str());
				}

				if (!runner.ReadbackCameraState(capture.cam[static_cast<std::size_t>(t)]))
				{
					const std::string msg = "ReadbackCameraState(" + std::to_string(t) + ") failed: " + runner.LastError();
					Logger::WriteMessage((msg + "\n").c_str());
					Assert::Fail(Step1GpuToWide(msg).c_str());
				}
				if (!runner.ReadbackOutputField(capture.outv[static_cast<std::size_t>(t)]))
				{
					const std::string msg = "ReadbackOutputField(" + std::to_string(t) + ") failed: " + runner.LastError();
					Logger::WriteMessage((msg + "\n").c_str());
					Assert::Fail(Step1GpuToWide(msg).c_str());
				}
			}
			return capture;
		}

		void Step1VerifyEvenPairs2To30Exact(
			const CameraReferenceClipData& clip,
			const ClipRunCapture& capture)
		{
			// Pairs 0 and 1 have lag < 3 and must be silent (hs[127] == 0).
			for (int t = 0; t < 2; ++t)
			{
				const auto& hs = capture.cam[static_cast<std::size_t>(t)];
				Assert::AreEqual(0.0f, hs[127], L"Warmup pairs 0 and 1 must report hs[127] == 0");
				Assert::IsFalse(VpSceneCamera::MakeCameraRecordFromState(hs).valid,
					L"Warmup pairs 0 and 1 must yield valid == false");
			}

			int verifiedEvenPairs = 0;
			for (int t = 2; t <= 30; t += 2)
			{
				const auto& hs = capture.cam[static_cast<std::size_t>(t)];
				const float* expectedCam = clip.ExpectedCamPair(t);
				const float* expectedOutv = clip.ExpectedOutvPair(t);

				Step1AssertCam0To8ByteEqual(clip.name.c_str(), t, hs, expectedCam);
				Assert::AreEqual(expectedCam[127], hs[127], L"Even pair validity flag hs[127] must match cam.raw[127]");
				Assert::AreEqual(1.0f, hs[127], L"Reference even pair must produce a valid camera");
				Step1AssertOutvByteEqual(clip.name.c_str(), t, capture.outv[static_cast<std::size_t>(t)], expectedOutv);
				++verifiedEvenPairs;
			}
			Assert::AreEqual<int>(15, verifiedEvenPairs, L"Must verify all 15 even pairs {2, 4, ..., 30}");
		}
	} // namespace

	TEST_CLASS(CardCameraStep1GpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(ReferenceS20_ByteEqualOutvAndCamEvenPairs2To30)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReferenceS20_ByteEqualOutvAndCamEvenPairs2To30)
		{
			const Step1VramUsersResetGuard vramGuard;
			ComPtr<ID3D11Device> device;
			ComPtr<ID3D11DeviceContext> context;
			if (!Step1AcquireNvidiaDeviceOrSkip("ReferenceS20_ByteEqualOutvAndCamEvenPairs2To30", device, context))
				return;

			const CameraReferenceClipData s20 = Step1LoadReferenceClip("S20");

			VpSceneCamera::CardCameraRunner runner;
			Assert::IsTrue(runner.Init(device.Get(), context.Get()),
				Step1GpuToWide("CardCameraRunner::Init failed: " + runner.LastError()).c_str());
			Assert::IsTrue(runner.IsInitialized());
			Assert::IsTrue(runner.AllocatedVramBytes() > 0u, L"Initialized runner must account for allocated VRAM");

			const ClipRunCapture exactRun = Step1RunReferenceSequence(
				runner, s20, kLagMaxS20, VpSceneCamera::CorrectionMode::CameraRule);
			Step1VerifyEvenPairs2To30Exact(s20, exactRun);

			// Mandatory in-test negative control (Rule 3): perturb NVOF vectors on pair 2 with a
			// consistent forward/backward +4 px horizontal shift so okc() accepts them, and prove
			// our byte-equal checks detect divergence in BOTH cam.raw[0..8] and outv.raw.
			Assert::IsTrue(runner.ResetState(),
				Step1GpuToWide("ResetState failed before negative control: " + runner.LastError()).c_str());
			std::vector<float> perturbedVec = s20.vec;
			float* pair2Vec = perturbedVec.data() + static_cast<std::size_t>(2) * kVecPairFloats;
			for (int c = 0; c < VpSceneCamera::kNvofCellCount; ++c)
			{
				pair2Vec[static_cast<std::size_t>(c) * 4u + 0u] += 4.0f; // fwd.x
				pair2Vec[static_cast<std::size_t>(c) * 4u + 2u] -= 4.0f; // bwd.x (keeps fwd + bwd consistent)
			}

			const ClipRunCapture perturbedRun = Step1RunReferenceSequence(
				runner, s20, kLagMaxS20, VpSceneCamera::CorrectionMode::CameraRule, perturbedVec.data());
			const bool camDiverged = std::memcmp(
				perturbedRun.cam[2].data(), s20.ExpectedCamPair(2), 9u * sizeof(float)) != 0;
			const bool outvDiverged = std::memcmp(
				perturbedRun.outv[2].data(), s20.ExpectedOutvPair(2), kFieldPairFloats * sizeof(float)) != 0;
			Assert::IsTrue(camDiverged,
				L"Negative control: perturbed NVOF input must cause memcmp != 0 on cam.raw[0..8]");
			Assert::IsTrue(outvDiverged,
				L"Negative control: perturbed NVOF input must cause memcmp != 0 on outv.raw");

			runner.Shutdown();
			Assert::IsFalse(runner.IsInitialized());
			Assert::AreEqual<uint64_t>(0u, runner.AllocatedVramBytes());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ReferenceSkil0_ByteEqualOutvAndCamEvenPairs2To30)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReferenceSkil0_ByteEqualOutvAndCamEvenPairs2To30)
		{
			const Step1VramUsersResetGuard vramGuard;
			ComPtr<ID3D11Device> device;
			ComPtr<ID3D11DeviceContext> context;
			if (!Step1AcquireNvidiaDeviceOrSkip("ReferenceSkil0_ByteEqualOutvAndCamEvenPairs2To30", device, context))
				return;

			const CameraReferenceClipData s20 = Step1LoadReferenceClip("S20");
			const CameraReferenceClipData skil0 = Step1LoadReferenceClip("skil0");

			VpSceneCamera::CardCameraRunner runner;
			Assert::IsTrue(runner.Init(device.Get(), context.Get()),
				Step1GpuToWide("CardCameraRunner::Init failed: " + runner.LastError()).c_str());

			// 1. Clean fresh run on skil0 (lagMax = 4): exact byte-equal on all even pairs 2..30.
			const ClipRunCapture freshSkil0 = Step1RunReferenceSequence(
				runner, skil0, kLagMaxSkil0, VpSceneCamera::CorrectionMode::CameraRule);
			Step1VerifyEvenPairs2To30Exact(skil0, freshSkil0);

			// 2. ResetState() isolation proof: dirty the SAME runner instance by running S20 (lagMax = 3)
			//    to completion, call ResetState(), then re-run skil0 (lagMax = 4) and assert 100%
			//    byte-equality with zero cross-clip GPU buffer/texture/state leakage.
			Assert::IsTrue(runner.ResetState(),
				Step1GpuToWide("ResetState before S20 failed: " + runner.LastError()).c_str());
			const ClipRunCapture dirtyS20 = Step1RunReferenceSequence(
				runner, s20, kLagMaxS20, VpSceneCamera::CorrectionMode::CameraRule);
			Step1VerifyEvenPairs2To30Exact(s20, dirtyS20);
			Assert::IsTrue(runner.HasPreviousPair(), L"S20 run must leave active previous-pair state before ResetState");
			Assert::IsTrue(
				std::memcmp(dirtyS20.cam[30].data(), skil0.ExpectedCamPair(30), 9u * sizeof(float)) != 0,
				L"Precondition: S20 and skil0 must have distinct camera states before ResetState");

			Assert::IsTrue(runner.ResetState(),
				Step1GpuToWide("ResetState between S20 and skil0 failed: " + runner.LastError()).c_str());
			Assert::IsFalse(runner.HasPreviousPair(), L"ResetState must clear HasPreviousPair()");

			const ClipRunCapture postResetSkil0 = Step1RunReferenceSequence(
				runner, skil0, kLagMaxSkil0, VpSceneCamera::CorrectionMode::CameraRule);
			Step1VerifyEvenPairs2To30Exact(skil0, postResetSkil0);

			// 3. Mandatory in-test negative control (Rule 3): running skil0 with wrong lagMax = 3
			//    instead of 4 must diverge on cam.raw[0..8] and outv.raw on even pairs >= 4.
			Assert::IsTrue(runner.ResetState(),
				Step1GpuToWide("ResetState before lagMax negative control failed: " + runner.LastError()).c_str());
			const ClipRunCapture wrongLagSkil0 = Step1RunReferenceSequence(
				runner, skil0, kLagMaxS20, VpSceneCamera::CorrectionMode::CameraRule);
			bool anyCamDiff = false;
			bool anyOutvDiff = false;
			for (int t = 4; t <= 30; t += 2)
			{
				if (std::memcmp(wrongLagSkil0.cam[static_cast<std::size_t>(t)].data(), skil0.ExpectedCamPair(t), 9u * sizeof(float)) != 0)
					anyCamDiff = true;
				if (std::memcmp(wrongLagSkil0.outv[static_cast<std::size_t>(t)].data(), skil0.ExpectedOutvPair(t), kFieldPairFloats * sizeof(float)) != 0)
					anyOutvDiff = true;
			}
			Assert::IsTrue(anyCamDiff, L"Negative control: wrong lagMax=3 on skil0 must diverge in cam.raw[0..8]");
			Assert::IsTrue(anyOutvDiff, L"Negative control: wrong lagMax=3 on skil0 must diverge in outv.raw");

			runner.Shutdown();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CorrectionModeNone_ServesByteEqualCameraWithoutRunningCorrection)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CorrectionModeNone_ServesByteEqualCameraWithoutRunningCorrection)
		{
			const Step1VramUsersResetGuard vramGuard;
			ComPtr<ID3D11Device> device;
			ComPtr<ID3D11DeviceContext> context;
			if (!Step1AcquireNvidiaDeviceOrSkip("CorrectionModeNone_ServesByteEqualCameraWithoutRunningCorrection", device, context))
				return;

			const CameraReferenceClipData s20 = Step1LoadReferenceClip("S20");

			VpSceneCamera::CardCameraRunner runner;
			Assert::IsTrue(runner.Init(device.Get(), context.Get()),
				Step1GpuToWide("CardCameraRunner::Init failed: " + runner.LastError()).c_str());

			// Run full S20 sequence with CorrectionMode::None and nullptr matcher field pointer.
			const ClipRunCapture noneRun = Step1RunReferenceSequence(
				runner, s20, kLagMaxS20, VpSceneCamera::CorrectionMode::None);

			const std::vector<float> expectedZeros(kFieldPairFloats, 0.0f);

			// Order item (b): output field B[14] stays 100% untouched (all zero bits) across every pair 0..31.
			for (int t = 0; t < kRefClipPairs; ++t)
			{
				const auto& outField = noneRun.outv[static_cast<std::size_t>(t)];
				Assert::AreEqual<std::size_t>(kFieldPairFloats, outField.size());
				if (std::memcmp(outField.data(), expectedZeros.data(), kFieldPairFloats * sizeof(float)) != 0)
				{
					char msg[256] = {};
					std::snprintf(msg, sizeof(msg),
						"CorrectionMode::None modified output field B[14] on pair %d (expected all-zero untouched buffer)", t);
					Logger::WriteMessage((std::string(msg) + "\n").c_str());
					Assert::Fail(Step1GpuToWide(msg).c_str());
				}
			}

			// Order item (a): cam.raw[0..8] on every even pair 2..30 is still 100% byte-equal to stored S20/cam.raw,
			// and the camera record + inverse remain valid and consistent.
			int verifiedEvenPairs = 0;
			for (int t = 2; t <= 30; t += 2)
			{
				const auto& hs = noneRun.cam[static_cast<std::size_t>(t)];
				const float* expectedCam = s20.ExpectedCamPair(t);
				Step1AssertCam0To8ByteEqual("S20[CorrectionMode::None]", t, hs, expectedCam);
				Assert::AreEqual(1.0f, hs[127], L"CorrectionMode::None must still publish valid hs[127] == 1");

				const VpSceneCamera::SceneCameraRecord rec = VpSceneCamera::MakeCameraRecordFromState(hs);
				Assert::IsTrue(rec.valid, L"SceneCameraRecord must be valid under CorrectionMode::None");
				Assert::IsTrue(rec.solidBlocks >= 100, L"Valid camera record must carry solid block count >= 100");

				// Verify EndPair populated a consistent projective inverse hInv (round-trip check).
				float dx = 0.0f, dy = 0.0f, bdx = 0.0f, bdy = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotion(rec.h, 320.0f, -180.0f, dx, dy));
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotion(rec.hInv, 320.0f + dx, -180.0f + dy, bdx, bdy));
				Assert::IsTrue(std::hypot(dx + bdx, dy + bdy) <= 1.0e-3f,
					L"CorrectionMode::None EndPair must populate an accurate inverse homography hInv");
				++verifiedEvenPairs;
			}
			Assert::AreEqual<int>(15, verifiedEvenPairs);

			// In-test control on the same runner: prove stored S20/outv.raw is non-zero AND enabling
			// CorrectionMode::CameraRule writes non-zero output byte-equal to S20/outv.raw on pair 2.
			Assert::IsTrue(
				std::memcmp(s20.ExpectedOutvPair(2), expectedZeros.data(), kFieldPairFloats * sizeof(float)) != 0,
				L"Control: reference S20 outv pair 2 must be non-zero");

			Assert::IsTrue(runner.ResetState(),
				Step1GpuToWide("ResetState before CameraRule control failed: " + runner.LastError()).c_str());
			Assert::IsTrue(runner.UploadHalfPictureAndPreprocess(0, s20.HalfFrame(0)));
			for (int t = 0; t <= 2; ++t)
			{
				Assert::IsTrue(runner.UploadHalfPictureAndPreprocess(t + 1, s20.HalfFrame(t + 1)));
				Assert::IsTrue(runner.RunPair(t, s20.VecPair(t), s20.MatchPair(t), kLagMaxS20,
					/*chain=*/false, /*useP=*/true, VpSceneCamera::CorrectionMode::CameraRule));
			}
			std::vector<float> controlOutv;
			Assert::IsTrue(runner.ReadbackOutputField(controlOutv));
			Assert::IsTrue(
				std::memcmp(controlOutv.data(), expectedZeros.data(), kFieldPairFloats * sizeof(float)) != 0,
				L"Control: CameraRule mode must write non-zero output into B[14]");
			Step1AssertOutvByteEqual("S20[CameraRuleControl]", 2, controlOutv, s20.ExpectedOutvPair(2));

			runner.Shutdown();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(FeatureLevel11_0RejectedCleanlyWithoutCrash)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FeatureLevel11_0RejectedCleanlyWithoutCrash)
		{
			const Step1VramUsersResetGuard vramGuard;
			ComPtr<IDXGIAdapter1> adapter;
			if (!Step1FindNvidiaAdapterOrSkip("FeatureLevel11_0RejectedCleanlyWithoutCrash", adapter))
				return;

			// Explicitly request a D3D_FEATURE_LEVEL_11_0 device on the NVIDIA adapter.
			const D3D_FEATURE_LEVEL req11_0 = D3D_FEATURE_LEVEL_11_0;
			D3D_FEATURE_LEVEL gotLevel = D3D_FEATURE_LEVEL_10_0;
			ComPtr<ID3D11Device> dev11_0;
			ComPtr<ID3D11DeviceContext> ctx11_0;
			const HRESULT hr = D3D11CreateDevice(
				adapter.Get(),
				D3D_DRIVER_TYPE_UNKNOWN,
				nullptr,
				0,
				&req11_0,
				1,
				D3D11_SDK_VERSION,
				&dev11_0,
				&gotLevel,
				&ctx11_0);
			Assert::IsTrue(SUCCEEDED(hr) && dev11_0 != nullptr && ctx11_0 != nullptr,
				L"D3D11CreateDevice(D3D_FEATURE_LEVEL_11_0) must succeed on NVIDIA adapter");
			Assert::IsTrue(gotLevel == D3D_FEATURE_LEVEL_11_0,
				L"Created device must have feature level 11_0");
			Assert::IsTrue(dev11_0->GetFeatureLevel() == D3D_FEATURE_LEVEL_11_0,
				L"ID3D11Device::GetFeatureLevel() must report D3D_FEATURE_LEVEL_11_0");

			VpSceneCamera::CardCameraRunner runner;
			const bool init11_0 = runner.Init(dev11_0.Get(), ctx11_0.Get());
			Assert::IsFalse(init11_0,
				L"CardCameraRunner::Init must reject D3D_FEATURE_LEVEL_11_0 (card.hlsl needs 18 UAV slots / FL 11_1)");
			Assert::IsFalse(runner.IsInitialized(), L"Rejected runner must not report initialized");
			Assert::AreEqual<uint64_t>(0u, runner.AllocatedVramBytes(), L"Rejected runner must allocate 0 VRAM");
			Assert::IsFalse(runner.LastError().empty(),
				L"Rejected FL 11_0 Init must surface an explicit LastError() (Rule 4 / Spec Section 7)");

			const std::string lowerErr = Step1GpuToLower(runner.LastError());
			const bool explainsFeatureLevel =
				lowerErr.find("11_1") != std::string::npos || lowerErr.find("feature level") != std::string::npos;
			Assert::IsTrue(explainsFeatureLevel,
				Step1GpuToWide("LastError() must explain the 11_1 feature-level requirement, got: " + runner.LastError()).c_str());

			// Release FL 11_0 device before creating the FL 11_1 control device on the same adapter.
			ctx11_0.Reset();
			dev11_0.Reset();

			// Positive control on the same NVIDIA adapter at D3D_FEATURE_LEVEL_11_1: proves rejection above
			// was specifically caused by the feature level gate and that the runner stays cleanly reusable.
			ComPtr<ID3D11Device> dev11_1;
			ComPtr<ID3D11DeviceContext> ctx11_1;
			Assert::IsTrue(Step1AcquireNvidiaDeviceOrSkip("FeatureLevel11_0RejectedCleanlyWithoutCrash[FL11_1Control]", dev11_1, ctx11_1));
			Assert::IsTrue(dev11_1->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1);
			Assert::IsTrue(runner.Init(dev11_1.Get(), ctx11_1.Get()),
				Step1GpuToWide("Control: FL 11_1 Init must succeed on the same NVIDIA adapter: " + runner.LastError()).c_str());
			Assert::IsTrue(runner.IsInitialized());
			Assert::IsTrue(runner.AllocatedVramBytes() > 0u);
			Assert::IsTrue(runner.LastError().empty());

			runner.Shutdown();
			Assert::IsFalse(runner.IsInitialized());
			Assert::AreEqual<uint64_t>(0u, runner.AllocatedVramBytes());
		}
	};
} // namespace VideoProcessorTest
