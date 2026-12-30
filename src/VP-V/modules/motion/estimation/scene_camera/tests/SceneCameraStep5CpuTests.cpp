// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Independent Adversarial Red-Team Tests for Scene Camera Step 5 (pure CPU contract & unit suite).
// Strictly separate from the Steps 2-4 production author (Rule 8).
//
// Covers CAMERA-BUILD-SPEC-2 Sections 2, 3, 4, 6, 7, 8, 9 and Claude's 2026-12-28 Camera Order:
//   1. EmbeddedSceneCameraHlslMatchesDiskAndHasAll37EntryPoints:
//      Verifies embedded SceneCameraShaderSource.h matches on-disk scene_camera.hlsl byte-for-byte
//      (34,385 bytes, all 37 compute shader entry points present) and verifies the Spec Section 6
//      reader warning text is present in all contract headers & shader source, with negative controls.
//   2. Step2InputContractScalingFlowValidationAndUploadTracker:
//      Verifies kNvofS105ToRefPx exact conversion & polarity, kMatcherFieldCols/Rows/UntouchedRow,
//      FlowHasSceneCameraInputs (with Flow::camera == nullptr and negative controls for bad dims/null),
//      and HalfLumaUploadTracker deduplication + Reset() semantics.
//   3. Step2SharedFlowLumaWiringAndLegacyStreamDisabled:
//      Verifies real MotionAhead::Producer::StartForTest with SetSceneCameraLumaWanted(true/false)
//      populates 960x540 8-bit lumaFrom/lumaTo on the shared hinted Flow while keeping Flow::camera == nullptr,
//      and verifies VectorEngine::UpdateVectorEngine with disableLegacyCameraStream=true never requests
//      the retired unhinted camera NVOF stream even when legacy CameraFit wants are set.
//   4. Step3ResolveCameraModelExhaustiveMatrixAndRetirement:
//      Verifies the single authoritative ResolveCameraModel* matrix (missing, on/off, case/whitespace,
//      present-but-empty vs missing, invalid token, Original pathway, unreadable file), VpvRendererSettings
//      ReadBase/ReadGlobal/PostLoad/Describe/AppendDelta/CopyLive, MatcherSettingsFromProfile,
//      LedDrive cameraUseDrive forced off, unknown-renderer off, retired CameraExtension never starting
//      old P7/P7f/P8/P9/P7g (works without analysis_lane and without camera_link), plus Original-pathway
//      transition regression pin exposing stale CameraHostState leakage if teardown fails to release slot.
//   5. Step4ProductCatalogSceneCameraFillAndSpecSection6Contracts:
//      Verifies kSceneCamera = 40 / kSkeletonProductEnd = 41, ProductCatalog & LaneSpareWork,
//      132-byte wire encode/decode round-trip + short-buffer negative controls, MakeSceneCameraOwnerFill /
//      TryRegisterSceneCameraFill / AcquireSceneCamera over real SkeletonMemo (Scope::Frame eviction,
//      strictly read-only, non-owner refusal, off-render-thread WrongThread, visible decline reasons),
//      VerifiedField / P3FieldSet / IFieldSource::Set auxCellSizePx == 16 & null reserved fields,
//      TrustOption default A_KeepMatcher == 0, and FallbackPlainText::Sentence("camera_model").
//   6. Step4Homography4KScalingGeometryLagStatusAndWarmupContract:
//      Verifies ScaleHomographyFor4K & forward/backward projective homography 4K equivalence + singular/
//      invalid negative controls, ComputeActiveBlockRect inward rounding & empty/full cases, ComputeLagMax,
//      IsSupportedSize (1080p & 4K lowRes=all vs unsupported), FormatStatusLine exact strings, and
//      VpMotionWarmup::Contract / MatcherSignature sensitivity to sceneCamera.
//
// Pure CPU only: zero D3D11/DXGI/GPU calls, zero hardware dependencies.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <ConfigFile.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/core/LaneSpareWork.h>
#include <VP-V/core/ProductCatalog.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/ShaderCompileCounter.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/modules/motion/consumers/DejudderCameraBindings.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/estimation/EstimateState.h>
#include <VP-V/modules/motion/estimation/MatcherSettings.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/MotionWarmup.h>
#include <VP-V/modules/motion/estimation/SceneCameraFill.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraExtension.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSettings.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/motion/estimation/scene_camera/CardCameraRunner.h>
#include <VP-V/modules/motion/estimation/scene_camera/SceneCameraEngine.h>
#include <VP-V/modules/motion/estimation/scene_camera/SceneCameraInput.h>
#include <VP-V/modules/motion/estimation/scene_camera/SceneCameraShaderSource.h>

#include <libplacebo/cache.h>

#include "CppUnitTest.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		namespace fs = std::filesystem;

		std::wstring Step5CpuToWide(const std::string& text)
		{
			return std::wstring(text.begin(), text.end());
		}

		bool Step5CpuFindRepoFileFrom(const fs::path& startDir, const fs::path& relPath, fs::path& outPath)
		{
			std::error_code ec;
			fs::path cur = fs::weakly_canonical(startDir, ec);
			if (ec || cur.empty())
				cur = startDir;
			for (int depth = 0; depth < 12 && !cur.empty(); ++depth)
			{
				const fs::path candidate = cur / relPath;
				if (fs::is_regular_file(candidate, ec) && !ec)
				{
					outPath = candidate;
					return true;
				}
				const fs::path parent = cur.parent_path();
				if (parent == cur)
					break;
				cur = parent;
			}
			return false;
		}

		fs::path Step5CpuLocateRepoFileOrFail(const fs::path& relPath)
		{
			fs::path found;
			const fs::path thisFile(__FILE__);
			if (Step5CpuFindRepoFileFrom(thisFile.parent_path(), relPath, found))
				return found;
			std::error_code ec;
			const fs::path cwd = fs::current_path(ec);
			if (!ec && Step5CpuFindRepoFileFrom(cwd, relPath, found))
				return found;
			const std::string msg = "Failed to locate repo file: " + relPath.string();
			Assert::Fail(Step5CpuToWide(msg).c_str());
			return {};
		}

		std::vector<uint8_t> Step5CpuReadAllBytes(const fs::path& path)
		{
			std::ifstream in(path, std::ios::binary | std::ios::ate);
			Assert::IsTrue(in.is_open(), Step5CpuToWide("Could not open " + path.string()).c_str());
			const std::streamoff sz = in.tellg();
			Assert::IsTrue(sz >= 0, L"negative file size");
			in.seekg(0, std::ios::beg);
			std::vector<uint8_t> bytes(static_cast<size_t>(sz));
			if (sz > 0)
			{
				in.read(reinterpret_cast<char*>(bytes.data()), sz);
				Assert::IsTrue(in.good(), L"failed reading file bytes");
			}
			return bytes;
		}

		bool Step5CpuHasHlslEntry(std::string_view src, const char* entry)
		{
			const std::string sig = std::string("void ") + entry + "(";
			return src.find(sig) != std::string_view::npos;
		}

		// Standard FIPS 180-4 SHA-256 hex digest (pure CPU, zero external libs) for M-08 runtime byte verification.
		std::string Step5CpuSha256Hex(const uint8_t* data, size_t len)
		{
			static constexpr uint32_t kRound[64] = {
				0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
				0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
				0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
				0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
				0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
				0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
				0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
				0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
			};
			auto rotr = [](uint32_t x, uint32_t n) noexcept -> uint32_t {
				return (x >> n) | (x << (32u - n));
			};
			uint32_t h[8] = {
				0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
				0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
			};
			std::vector<uint8_t> msg;
			msg.reserve(len + 72u);
			if (data && len > 0)
				msg.insert(msg.end(), data, data + len);
			msg.push_back(0x80u);
			while ((msg.size() % 64u) != 56u)
				msg.push_back(0x00u);
			const uint64_t bitLen = static_cast<uint64_t>(len) * 8ull;
			for (int shift = 56; shift >= 0; shift -= 8)
				msg.push_back(static_cast<uint8_t>((bitLen >> shift) & 0xFFu));

			for (size_t chunk = 0; chunk < msg.size(); chunk += 64u)
			{
				uint32_t w[64] = {};
				for (int i = 0; i < 16; ++i)
				{
					const size_t o = chunk + static_cast<size_t>(i) * 4u;
					w[i] = (static_cast<uint32_t>(msg[o]) << 24) |
						(static_cast<uint32_t>(msg[o + 1u]) << 16) |
						(static_cast<uint32_t>(msg[o + 2u]) << 8) |
						static_cast<uint32_t>(msg[o + 3u]);
				}
				for (int i = 16; i < 64; ++i)
				{
					const uint32_t s0 = rotr(w[i - 15], 7u) ^ rotr(w[i - 15], 18u) ^ (w[i - 15] >> 3);
					const uint32_t s1 = rotr(w[i - 2], 17u) ^ rotr(w[i - 2], 19u) ^ (w[i - 2] >> 10);
					w[i] = w[i - 16] + s0 + w[i - 7] + s1;
				}
				uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
				uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
				for (int i = 0; i < 64; ++i)
				{
					const uint32_t S1 = rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u);
					const uint32_t ch = (e & f) ^ ((~e) & g);
					const uint32_t temp1 = hh + S1 + ch + kRound[i] + w[i];
					const uint32_t S0 = rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u);
					const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
					const uint32_t temp2 = S0 + maj;
					hh = g;
					g = f;
					f = e;
					e = d + temp1;
					d = c;
					c = b;
					b = a;
					a = temp1 + temp2;
				}
				h[0] += a; h[1] += b; h[2] += c; h[3] += d;
				h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
			}
			char hex[65] = {};
			for (int i = 0; i < 8; ++i)
				std::snprintf(hex + i * 8, 9, "%08x", h[i]);
			return std::string(hex);
		}

		uint64_t Step5CpuFnv1a64(const void* data, size_t size) noexcept
		{
			const uint8_t* p = static_cast<const uint8_t*>(data);
			uint64_t h = 14695981039346656037ULL;
			for (size_t i = 0; i < size; ++i)
			{
				h ^= p[i];
				h *= 1099511628211ULL;
			}
			return h;
		}

		void Step5CpuWriteU32LE(uint8_t* dst, uint32_t v) noexcept { std::memcpy(dst, &v, sizeof(v)); }
		void Step5CpuWriteU64LE(uint8_t* dst, uint64_t v) noexcept { std::memcpy(dst, &v, sizeof(v)); }
		uint32_t Step5CpuReadU32LE(const uint8_t* src) noexcept { uint32_t v = 0; std::memcpy(&v, src, sizeof(v)); return v; }
		uint64_t Step5CpuReadU64LE(const uint8_t* src) noexcept { uint64_t v = 0; std::memcpy(&v, src, sizeof(v)); return v; }

		VpvAnalysisLumaSource Step5CpuMakeP010Frame(int w, int h, uint16_t code10)
		{
			const size_t rowBytes = static_cast<size_t>(w) * 2u;
			const size_t lumaBytes = rowBytes * static_cast<size_t>(h);
			const size_t chromaBytes = rowBytes * static_cast<size_t>(h / 2);
			auto buf = std::make_shared<std::vector<uint8_t>>(lumaBytes + chromaBytes, uint8_t(0));
			uint16_t* p16 = reinterpret_cast<uint16_t*>(buf->data());
			const uint16_t packed = static_cast<uint16_t>((code10 & 1023u) << 6);
			for (int i = 0; i < w * h; ++i)
				p16[i] = packed;
			VpvAnalysisLumaSource src;
			src.data = buf->data();
			src.dataBytes = buf->size();
			src.width = w;
			src.height = h;
			src.rowBytes = rowBytes;
			src.chromaRowBytes = rowBytes;
			src.format = AnalysisLumaFormat::P010;
			src.encoding = VideoFrameEncoding::P010;
			src.backingOwner = buf;
			return src;
		}

		struct Step5CpuTempCfgFile
		{
			std::string path;
			explicit Step5CpuTempCfgFile(const std::string& content)
			{
				static std::atomic<int> seq{ 0 };
				char dir[MAX_PATH] = {};
				GetTempPathA(MAX_PATH, dir);
				path = std::string(dir) + "vp-step5-cpu-" + std::to_string(GetCurrentProcessId())
					+ "-" + std::to_string(seq.fetch_add(1, std::memory_order_relaxed)) + ".cfg";
				std::ofstream out(path, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open(), L"failed to create temp cfg file");
				out << content;
			}
			~Step5CpuTempCfgFile()
			{
				if (!path.empty())
					std::remove(path.c_str());
			}
			Step5CpuTempCfgFile(const Step5CpuTempCfgFile&) = delete;
			Step5CpuTempCfgFile& operator=(const Step5CpuTempCfgFile&) = delete;

			ConfigFile LoadOrFail() const
			{
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(path, ConfigFile::ReadPolicy::Fresh), L"failed to load temp cfg");
				return cfg;
			}
			Vpv::Skeleton::ConfigLoader MakeLoader() const
			{
				const std::string p = path;
				return [p](ConfigFile& cfg) { return cfg.Load(p, ConfigFile::ReadPolicy::Fresh); };
			}
		};

		struct Step5CpuFakeVectorHost : VpMotion::IVectorEngineHost
		{
			std::vector<FallbackCatalog::Decision> fallbacks;
			int statusPublishes = 0;
			void SyncFallback(const FallbackCatalog::Decision& d) override { fallbacks.push_back(d); }
			void PublishStatus(bool) override { ++statusPublishes; }
			bool DitherVectorsSupported() const override { return true; }
			void NoteSourceMonitorMotion(double, uint64_t) override {}
			bool IntentActive() const override { return false; }
			void NoteIntentVectors(const IntentInterpreter::VectorSample&) override {}
		};

		struct Step5CpuFakeSceneCameraEngine : VpMotion::IVectorEngine
		{
			VpSceneCamera::SceneCameraRecord stored;
			uint64_t servedSeq = 0;
			bool serveValid = true;
			mutable std::atomic<int> sceneCameraCalls{ 0 };
			mutable std::atomic<int> unexpectedCalls{ 0 };

			uint64_t LatestVerifiedFieldSeq() const override { return 0; }
			uint64_t FieldEra() const override { return 1; }
			bool FieldOf(uint64_t, VpMotion::VerifiedField& out) const override
			{
				unexpectedCalls.fetch_add(1, std::memory_order_relaxed);
				out = VpMotion::VerifiedField();
				return false;
			}
			float FieldScale() const override { return 1.0f; }
			bool SeedFieldOf(uint64_t, VpMotion::SeedField& out) const override
			{
				unexpectedCalls.fetch_add(1, std::memory_order_relaxed);
				out = VpMotion::SeedField();
				return false;
			}
			bool GlobalFromEngine() const override { return false; }
			bool EngineGlobal(uint64_t, VpMotion::GlobalVec& out) const override
			{
				unexpectedCalls.fetch_add(1, std::memory_order_relaxed);
				out = VpMotion::GlobalVec();
				return false;
			}
			bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
			bool FlowIsCpuResident() const override { return false; }
			bool FlowOf(uint64_t, VpMotion::FlowView& out) const override
			{
				unexpectedCalls.fetch_add(1, std::memory_order_relaxed);
				out = VpMotion::FlowView();
				return false;
			}
			void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override
			{
				unexpectedCalls.fetch_add(1, std::memory_order_relaxed);
			}
			bool SceneCameraOf(uint64_t pairTo, VpSceneCamera::SceneCameraRecord& out) const override
			{
				sceneCameraCalls.fetch_add(1, std::memory_order_relaxed);
				if (serveValid && pairTo == servedSeq)
				{
					out = stored;
					return stored.valid;
				}
				out = VpSceneCamera::SceneCameraRecord{};
				return false;
			}
		};

		struct Step5CpuFakeExternalDemand : Vpv::Skeleton::IExternalDemand
		{
			VpSkeleton::SkeletonMemo* memo = nullptr;
			int registerCalls = 0;

			explicit Step5CpuFakeExternalDemand(VpSkeleton::SkeletonMemo* m) : memo(m) {}
			void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
				const std::vector<VpSkeleton::ProductId>&) override {}
			void ClearExternalDemand(const void*, const void*) override {}
			VpSkeleton::SkeletonMemo::Registration RegisterOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form,
				const std::string& unit, VpSkeleton::OwnerFill fill) override
			{
				++registerCalls;
				if (!memo)
					return VpSkeleton::SkeletonMemo::Registration::NotInCatalog;
				return memo->RegisterOwnerFill(id, form, unit, std::move(fill));
			}
		};

		struct Step5CpuThreadJoinGuard
		{
			std::thread thread;
			~Step5CpuThreadJoinGuard()
			{
				if (thread.joinable())
					thread.join();
			}
			Step5CpuThreadJoinGuard() = default;
			Step5CpuThreadJoinGuard(const Step5CpuThreadJoinGuard&) = delete;
			Step5CpuThreadJoinGuard& operator=(const Step5CpuThreadJoinGuard&) = delete;
		};
	}

	TEST_CLASS(SceneCameraStep5CpuTests)
	{
	public:
		// 1. Embedded scene_camera.hlsl byte-equality, all 37 entry points, and Spec Section 6 reader warning text.
		BEGIN_TEST_METHOD_ATTRIBUTE(EmbeddedSceneCameraHlslMatchesDiskAndHasAll37EntryPoints)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EmbeddedSceneCameraHlslMatchesDiskAndHasAll37EntryPoints)
		{
			const fs::path hlslPath = Step5CpuLocateRepoFileOrFail(
				fs::path("src") / "VP-V" / "modules" / "motion" / "estimation" / "scene_camera" / "scene_camera.hlsl");
			const std::vector<uint8_t> diskBytes = Step5CpuReadAllBytes(hlslPath);

			Assert::AreEqual(VpSceneCamera::kSceneCameraHlslByteCount, diskBytes.size(),
				L"on-disk scene_camera.hlsl size must equal kSceneCameraHlslByteCount");
			Assert::AreEqual(VpSceneCamera::kSceneCameraHlslByteCount, VpSceneCamera::SceneCameraHlslSize(),
				L"SceneCameraHlslSize() must equal kSceneCameraHlslByteCount");
			Assert::AreEqual(0, std::memcmp(diskBytes.data(), VpSceneCamera::SceneCameraHlslData(), diskBytes.size()),
				L"embedded SceneCameraShaderSource.h must match on-disk scene_camera.hlsl byte-for-byte");

			// Negative control: a single flipped bit must break memcmp equality.
			std::vector<uint8_t> perturbed = diskBytes;
			perturbed[perturbed.size() / 2u] ^= 0x01u;
			Assert::AreNotEqual(0, std::memcmp(perturbed.data(), VpSceneCamera::SceneCameraHlslData(), perturbed.size()),
				L"negative control: single-bit perturbation must be detected");

			// M-08: verify runtime SHA-256 of embedded HLSL bytes matches kSceneCameraHlslSha256 (plus NIST self-check)
			// and verify the cofactor determinant (detH) singularity guard is present in Check().
			{
				const uint8_t abc[3] = { 'a', 'b', 'c' };
				Assert::AreEqual(
					std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"),
					Step5CpuSha256Hex(abc, 3u),
					L"SHA-256 helper must pass standard FIPS 180-4 vector");
				const std::string actualSha = Step5CpuSha256Hex(
					reinterpret_cast<const uint8_t*>(VpSceneCamera::SceneCameraHlslData()),
					VpSceneCamera::SceneCameraHlslSize());
				Assert::AreEqual(std::string(VpSceneCamera::kSceneCameraHlslSha256), actualSha,
					L"M-08: runtime SHA-256 of embedded scene_camera.hlsl must equal kSceneCameraHlslSha256");
				Assert::AreNotEqual(std::string(VpSceneCamera::kSceneCameraHlslSha256),
					Step5CpuSha256Hex(perturbed.data(), perturbed.size()),
					L"M-08 negative control: single-bit perturbation must change SHA-256");
			}

			const std::string_view src = VpSceneCamera::SceneCameraHlslSource();
			Assert::IsTrue(src.find("float detH = a*m[0] + b*m[3] + c*m[6];") != std::string_view::npos &&
				src.find("abs(detH) > 1e-12") != std::string_view::npos,
				L"M-08: embedded scene_camera.hlsl must carry the 3x3 homography detH singularity guard");
			static constexpr const char* kAll37Entries[VpSceneCamera::kEngineShaderCount] = {
				// 33 card.hlsl entry points
				"Means", "Local", "Hold", "Carry", "Clear", "Neigh", "Dense", "Rows", "List",
				"Tries", "Best", "FitSum", "FitSolve", "Use", "ShSum", "Red", "ShSolve",
				"Struct", "Costs", "Meas", "Past", "Lev0", "Lev", "Ring", "Glob", "GlobEnd",
				"Prior", "Final", "Through", "EndPair", "BlurX", "BlurY", "Slope",
				// 4 [NEW] Step 4 entry points
				"LoadVec", "LoadMatcher", "Check", "Write"
			};
			Assert::AreEqual(37, VpSceneCamera::kEngineShaderCount, L"kEngineShaderCount must be 33 + 4 = 37");
			for (const char* entry : kAll37Entries)
			{
				Assert::IsTrue(Step5CpuHasHlslEntry(src, entry),
					Step5CpuToWide(std::string("Missing compute shader entry point in scene_camera.hlsl: ") + entry).c_str());
			}
			// Negative control: unknown entry point must not be found.
			Assert::IsFalse(Step5CpuHasHlslEntry(src, "NonExistentSceneCameraEntry"),
				L"negative control: fabricated shader entry must not match");

			// Spec Section 6 mandatory reader warning must appear in scene_camera.hlsl and all public reader headers.
			const char* const kWarning1 = "\"Moves with camera\" is a hint, never \"behind\"; no mark means nothing.";
			const char* const kWarning2 = "The error is a decision number, not an error map.";
			Assert::IsTrue(src.find(kWarning1) != std::string_view::npos && src.find(kWarning2) != std::string_view::npos,
				L"scene_camera.hlsl must carry Spec Section 6 warning text");

			const fs::path headersToCheck[] = {
				fs::path("src") / "VP-V" / "modules" / "motion" / "estimation" / "scene_camera" / "SceneCameraEngine.h",
				fs::path("src") / "VP-V" / "modules" / "motion" / "estimation" / "scene_camera" / "CardCameraRunner.h",
				fs::path("src") / "VP-V" / "modules" / "motion" / "estimation" / "SceneCameraFill.h",
			};
			for (const fs::path& rel : headersToCheck)
			{
				const std::vector<uint8_t> hb = Step5CpuReadAllBytes(Step5CpuLocateRepoFileOrFail(rel));
				const std::string_view hv(reinterpret_cast<const char*>(hb.data()), hb.size());
				Assert::IsTrue(hv.find(kWarning1) != std::string_view::npos && hv.find(kWarning2) != std::string_view::npos,
					Step5CpuToWide("Missing Spec Section 6 warning text in " + rel.string()).c_str());
			}
		}

		// 2. Step 2 input contract: S10.5 conversion/polarity, FlowHasSceneCameraInputs, HalfLumaUploadTracker.
		BEGIN_TEST_METHOD_ATTRIBUTE(Step2InputContractScalingFlowValidationAndUploadTracker)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step2InputContractScalingFlowValidationAndUploadTracker)
		{
			Assert::AreEqual(2.0f / 32.0f, VpSceneCamera::kNvofS105ToRefPx, 0.0f, L"kNvofS105ToRefPx == 2/32");
			Assert::AreEqual(120, VpSceneCamera::kMatcherFieldCols, L"120 matcher columns");
			Assert::AreEqual(68, VpSceneCamera::kMatcherFieldRows, L"68 matcher rows");
			Assert::AreEqual(67, VpSceneCamera::kMatcherUntouchedRow, L"row 68 (index 67) untouched");

			// Exact S10.5 scaling & polarity: 1 half-res px = 32 raw = 2.0 1080p px; fractional +6.375 / -2.25.
			const std::array<int16_t, 6> fwd = { 102, -36, 32, 0, -32768, 32767 };
			const std::array<int16_t, 6> bwd = { -102, 36, -32, 16, 32767, -32768 };
			std::array<float, 12> out{};
			Assert::IsTrue(VpSceneCamera::ConvertNvofS105PairToRefPx(fwd.data(), bwd.data(), 3, out.data()));
			Assert::AreEqual(6.375f, out[0], 0.0f, L"102 * 2/32 == +6.375");
			Assert::AreEqual(-2.25f, out[1], 0.0f, L"-36 * 2/32 == -2.25");
			Assert::AreEqual(-6.375f, out[2], 0.0f, L"bwd.x preserves opposite polarity");
			Assert::AreEqual(2.25f, out[3], 0.0f, L"bwd.y preserves opposite polarity");
			Assert::AreEqual(2.0f, out[4], 0.0f, L"32 raw S10.5 == +2.0 1080p px");
			Assert::AreEqual(0.0f, out[5], 0.0f);
			Assert::AreEqual(-2.0f, out[6], 0.0f);
			Assert::AreEqual(1.0f, out[7], 0.0f, L"16 raw S10.5 == +1.0 1080p px");
			Assert::AreEqual(-2048.0f, out[8], 0.0f, L"INT16_MIN extreme exact");
			Assert::AreEqual(32767.0f * (2.0f / 32.0f), out[9], 1e-6f, L"INT16_MAX extreme exact");

			// Negative controls for ConvertNvofS105PairToRefPx.
			Assert::IsFalse(VpSceneCamera::ConvertNvofS105PairToRefPx(nullptr, bwd.data(), 3, out.data()));
			Assert::IsFalse(VpSceneCamera::ConvertNvofS105PairToRefPx(fwd.data(), nullptr, 3, out.data()));
			Assert::IsFalse(VpSceneCamera::ConvertNvofS105PairToRefPx(fwd.data(), bwd.data(), 3, nullptr));
			Assert::IsFalse(VpSceneCamera::ConvertNvofS105PairToRefPx(fwd.data(), bwd.data(), 0, out.data()));
			Assert::IsFalse(VpSceneCamera::ConvertNvofS105PairToRefPx(fwd.data(), bwd.data(), -5, out.data()));

			// FlowHasSceneCameraInputs: valid shared hinted Flow with Flow::camera == nullptr.
			MotionAhead::Flow flow;
			flow.halfW = VpSceneCamera::kHalfWidth;
			flow.halfH = VpSceneCamera::kHalfHeight;
			flow.gridW = VpSceneCamera::kNvofCols;
			flow.gridH = VpSceneCamera::kNvofRows;
			flow.forward.assign(static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 2u, int16_t(0));
			flow.backward.assign(static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 2u, int16_t(0));
			const size_t expectedLumaBytes = static_cast<size_t>(VpSceneCamera::kHalfWidth) * static_cast<size_t>(VpSceneCamera::kHalfHeight);
			flow.lumaFrom = std::make_shared<std::vector<uint8_t>>(expectedLumaBytes, uint8_t(64));
			flow.lumaTo = std::make_shared<std::vector<uint8_t>>(expectedLumaBytes, uint8_t(96));
			Assert::IsNull(flow.camera.get(), L"Step 2: no second NVOF session (Flow::camera == nullptr)");
			Assert::IsTrue(VpSceneCamera::FlowHasSceneCameraInputs(&flow), L"complete shared hinted Flow passes");

			// Negative controls for FlowHasSceneCameraInputs.
			Assert::IsFalse(VpSceneCamera::FlowHasSceneCameraInputs(nullptr));
			{
				MotionAhead::Flow bad = flow;
				bad.halfW = 480;
				Assert::IsFalse(VpSceneCamera::FlowHasSceneCameraInputs(&bad), L"wrong halfW rejected");
			}
			{
				MotionAhead::Flow bad = flow;
				bad.gridH = 68;
				Assert::IsFalse(VpSceneCamera::FlowHasSceneCameraInputs(&bad), L"wrong gridH rejected");
			}
			{
				MotionAhead::Flow bad = flow;
				bad.forward.pop_back();
				Assert::IsFalse(VpSceneCamera::FlowHasSceneCameraInputs(&bad), L"truncated forward rejected");
			}
			{
				MotionAhead::Flow bad = flow;
				bad.lumaTo.reset();
				Assert::IsFalse(VpSceneCamera::FlowHasSceneCameraInputs(&bad), L"missing lumaTo rejected");
			}
			{
				MotionAhead::Flow bad = flow;
				bad.lumaFrom = std::make_shared<std::vector<uint8_t>>(expectedLumaBytes - 1u, uint8_t(64));
				Assert::IsFalse(VpSceneCamera::FlowHasSceneCameraInputs(&bad), L"wrong lumaFrom byte count rejected");
			}

			// HalfLumaUploadTracker: each new picture uploaded once, Reset marks both slots stale.
			VpSceneCamera::HalfLumaUploadTracker tracker;
			const uint8_t bufA[4] = { 1, 2, 3, 4 };
			const uint8_t bufB[4] = { 5, 6, 7, 8 };
			Assert::IsTrue(tracker.NeedsUpload(0, 10, bufA), L"empty slot needs upload");
			tracker.MarkUploaded(0, 10, bufA);
			Assert::IsFalse(tracker.NeedsUpload(0, 10, bufA), L"same slot+seq deduplicated");
			Assert::IsTrue(tracker.NeedsUpload(0, 11, bufA), L"new sequence requires upload");
			Assert::IsTrue(tracker.NeedsUpload(1, 10, bufA), L"other slot still empty");
			Assert::IsTrue(tracker.NeedsUpload(-1, 10, bufA), L"out-of-range negative slot safe");
			Assert::IsTrue(tracker.NeedsUpload(VpSceneCamera::kRingSlots, 10, bufA), L"out-of-range slot safe");
			Assert::IsTrue(tracker.NeedsUpload(0, 10, nullptr), L"null pointer always needs upload");
			// Zero-sequence fallback compares pointer identity.
			tracker.MarkUploaded(2, 0, bufA);
			Assert::IsFalse(tracker.NeedsUpload(2, 0, bufA), L"zero-seq same pointer deduplicated");
			Assert::IsTrue(tracker.NeedsUpload(2, 0, bufB), L"zero-seq changed pointer requires upload");
			tracker.Reset();
			Assert::IsTrue(tracker.NeedsUpload(0, 10, bufA), L"Reset clears slot 0");
			Assert::IsTrue(tracker.NeedsUpload(2, 0, bufA), L"Reset clears slot 2");
		}

		// 3. Step 2 live wiring: shared Flow carries lumaFrom/lumaTo with Flow::camera==nullptr; legacy stream disabled.
		BEGIN_TEST_METHOD_ATTRIBUTE(Step2SharedFlowLumaWiringAndLegacyStreamDisabled)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step2SharedFlowLumaWiringAndLegacyStreamDisabled)
		{
			auto runProducerCase = [](bool wantSharedLuma) -> MotionAhead::FlowPtr {
				MotionAhead::Producer producer;
				producer.SetSceneCameraLumaWanted(wantSharedLuma);
				Assert::AreEqual(wantSharedLuma, producer.SceneCameraLumaWanted());

				auto testEngine = std::make_shared<MotionAhead::Producer::TestEngine>();
				testEngine->job = [](uint64_t, uint64_t) { return true; };
				Assert::IsTrue(producer.StartForTest(testEngine), L"Producer::StartForTest failed");

				const VpvAnalysisLumaSource f1 = Step5CpuMakeP010Frame(1920, 1080, 256);
				const VpvAnalysisLumaSource f2 = Step5CpuMakeP010Frame(1920, 1080, 640);
				producer.Submit(1, 1, f1, false);
				producer.Submit(2, 1, f2, false);

				MotionAhead::FlowPtr flow;
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
				while (std::chrono::steady_clock::now() < deadline)
				{
					flow = producer.Take(1, 2);
					if (flow)
						break;
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				producer.Stop();
				return flow;
			};

			// Positive control: SetSceneCameraLumaWanted(true) populates 960x540 8-bit lumaFrom/lumaTo on shared Flow.
			const MotionAhead::FlowPtr flowOn = runProducerCase(true);
			Assert::IsNotNull(flowOn.get(), L"producer must publish pair 1->2");
			Assert::IsTrue(VpSceneCamera::FlowHasSceneCameraInputs(flowOn.get()),
				L"shared hinted Flow must satisfy FlowHasSceneCameraInputs when scene camera is on");
			Assert::IsNull(flowOn->camera.get(),
				L"Step 2: Flow::camera must remain nullptr (zero second NVOF session)");
			Assert::IsTrue((*flowOn->lumaFrom)[0] != (*flowOn->lumaTo)[0],
				L"lumaFrom and lumaTo must carry the distinct source frame luma values");

			// Negative control: SetSceneCameraLumaWanted(false) leaves lumaFrom/lumaTo null (zero extra allocation).
			const MotionAhead::FlowPtr flowOff = runProducerCase(false);
			Assert::IsNotNull(flowOff.get(), L"producer must publish pair 1->2 when scene camera is off");
			Assert::IsNull(flowOff->lumaFrom.get(), L"lumaFrom must stay null when sceneCameraLumaWanted is false");
			Assert::IsNull(flowOff->lumaTo.get(), L"lumaTo must stay null when sceneCameraLumaWanted is false");
			Assert::IsNull(flowOff->camera.get(), L"Flow::camera stays null when scene camera is off");
			Assert::IsFalse(VpSceneCamera::FlowHasSceneCameraInputs(flowOff.get()),
				L"negative control: FlowHasSceneCameraInputs must be false when luma planes are not attached");

			// VectorEngine::UpdateVectorEngine with disableLegacyCameraStream=true: sets SceneCameraLumaWanted
			// from facts.sceneCameraModel and NEVER enables CameraConsumes (legacy unhinted NVOF stream).
			{
				VpMotion::VectorEngine engine;
				auto producer = std::make_shared<MotionAhead::Producer>();
				engine.PublishProducer(producer);
				engine.SetCameraFitWanted(true); // adversarial legacy want

				VectorDemand::Input in;
				in.enabled = true;
				in.slotsRun = true;
				in.queueAheadCapacity = 4;
				in.wants[static_cast<int>(VectorDemand::Consumer::CameraFit)] = true;
				in.wants[static_cast<int>(VectorDemand::Consumer::DejudderExtras)] = true;
				in.synthesisRunsProducer = true;

				VpMotion::VectorEngine::UpdateFacts facts;
				facts.vectorDemandSetting = true;
				facts.opticalFlow = true;
				facts.sceneCameraModel = true;
				facts.disableLegacyCameraStream = true;

				Step5CpuFakeVectorHost host;
				engine.UpdateVectorEngine(in, facts, host);
				Assert::IsTrue(producer->SceneCameraLumaWanted(),
					L"VectorEngine must propagate facts.sceneCameraModel=true to producer->SetSceneCameraLumaWanted");
				Assert::IsFalse(producer->CameraConsumes(),
					L"Step 2: disableLegacyCameraStream=true must keep producer->CameraConsumes() strictly false");

				// Toggle sceneCameraModel off -> luma wanted turns off immediately, legacy stream still off.
				facts.sceneCameraModel = false;
				engine.UpdateVectorEngine(in, facts, host);
				Assert::IsFalse(producer->SceneCameraLumaWanted(),
					L"toggling facts.sceneCameraModel=false must clear producer->SceneCameraLumaWanted");
				Assert::IsFalse(producer->CameraConsumes(),
					L"legacy camera stream remains off");
			}
		}

		// 4. Step 3 authoritative resolver matrix, renderer settings, LedDrive retirement, and legacy CameraExtension retirement.
		BEGIN_TEST_METHOD_ATTRIBUTE(Step3ResolveCameraModelExhaustiveMatrixAndRetirement)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step3ResolveCameraModelExhaustiveMatrixAndRetirement)
		{
			using namespace Vpv::Camera;

			// Single authoritative resolver matrix: ResolveCameraModel.
			{
				const CameraModelDecision dMissing = ResolveCameraModel(nullptr, false, true);
				Assert::IsTrue(dMissing.enabled && !dMissing.present && !dMissing.invalid, L"missing -> ON, valid");

				const std::string vOn = "on";
				const CameraModelDecision dOn = ResolveCameraModel(&vOn, false, true);
				Assert::IsTrue(dOn.enabled && dOn.present && !dOn.invalid, L"'on' -> ON, valid");

				const std::string vOnCase = "  ON \t";
				const CameraModelDecision dOnCase = ResolveCameraModel(&vOnCase, false, true);
				Assert::IsTrue(dOnCase.enabled && dOnCase.present && !dOnCase.invalid, L"'  ON ' -> ON, valid");

				const std::string vOff = "off";
				const CameraModelDecision dOff = ResolveCameraModel(&vOff, false, true);
				Assert::IsTrue(!dOff.enabled && dOff.present && !dOff.invalid, L"'off' -> OFF, valid");

				const std::string vOffCase = " Off ";
				const CameraModelDecision dOffCase = ResolveCameraModel(&vOffCase, false, true);
				Assert::IsTrue(!dOffCase.enabled && dOffCase.present && !dOffCase.invalid, L"' Off ' -> OFF, valid");

				// Critical distinction: present-but-empty is INVALID (visible warning), NOT silent missing!
				const std::string vEmpty = "";
				const CameraModelDecision dEmpty = ResolveCameraModel(&vEmpty, false, true);
				Assert::IsTrue(dEmpty.enabled && dEmpty.present && dEmpty.invalid,
					L"present-but-empty '' must resolve ON with invalid=true");

				const std::string vSpaces = "   ";
				const CameraModelDecision dSpaces = ResolveCameraModel(&vSpaces, false, true);
				Assert::IsTrue(dSpaces.enabled && dSpaces.present && dSpaces.invalid,
					L"whitespace-only value must resolve ON with invalid=true");

				for (const char* badTok : { "maybe", "1", "0", "true", "false", "auto" })
				{
					const std::string raw = badTok;
					const CameraModelDecision dBad = ResolveCameraModel(&raw, false, true);
					Assert::IsTrue(dBad.enabled && dBad.present && dBad.invalid && dBad.rawValue == raw,
						Step5CpuToWide(std::string("invalid token '") + badTok + "' must resolve ON + invalid=true").c_str());
				}

				// Original pathway and unreadable config strictly force OFF (never inherit default ON).
				for (const std::string* rawPtr : { static_cast<const std::string*>(nullptr), &vOn, &vOff, &vEmpty })
				{
					const CameraModelDecision dOrig = ResolveCameraModel(rawPtr, true, true);
					Assert::IsFalse(dOrig.enabled, L"Original pathway must force camera_model OFF");
					Assert::IsFalse(dOrig.invalid, L"Original pathway must not report invalid warning");

					const CameraModelDecision dUnread = ResolveCameraModel(rawPtr, false, false);
					Assert::IsFalse(dUnread.enabled, L"unreadable settings file must force camera_model OFF");
				}
			}

			// ParseSection + Load (unreadable file -> OFF + visible problem).
			{
				const std::map<std::string, std::string> secEmpty = { { "camera_model", "" } };
				const CameraSettings sEmpty = ParseSection(&secEmpty);
				Assert::IsTrue(sEmpty.model, L"ParseSection with empty camera_model keeps default ON");
				Assert::IsFalse(sEmpty.problems.empty(), L"ParseSection with empty camera_model must record visible problem");

				const CameraSettings sUnread = Load([](ConfigFile&) { return false; });
				Assert::IsFalse(sUnread.model, L"Load on unreadable file must force camera_model OFF");
				Assert::IsFalse(sUnread.problems.empty(), L"Load on unreadable file must record visible problem");

				const CameraSettings sAllOff = CameraSettings::AllOff();
				Assert::IsFalse(sAllOff.model || sAllOff.AnySet(), L"AllOff() must be completely off");
			}

			// VpvRendererSettings + MatcherSettingsFromProfile parity.
			{
				Step5CpuTempCfgFile cfgDefault("[vpv]\n");
				Step5CpuTempCfgFile cfgOff("[vpv.camera]\ncamera_model: off\n");
				Step5CpuTempCfgFile cfgInvalid("[vpv.camera]\ncamera_model: sideways\n");
				Step5CpuTempCfgFile cfgEmpty("[vpv.camera]\ncamera_model:\n");
				Step5CpuTempCfgFile cfgOrig("[vpv]\npipeline_original_pathway: on\n[vpv.camera]\ncamera_model: on\n");

				auto loadFields = [](const Step5CpuTempCfgFile& f) {
					ConfigFile c = f.LoadOrFail();
					VpvRenderer::Fields s;
					VpvRendererSettings::ReadBase(c, s);
					VpvRendererSettings::ReadGlobal(c, s);
					(void)VpvRendererSettings::PostLoad(s, false, nullptr);
					return s;
				};

				const VpvRenderer::Fields fDefault = loadFields(cfgDefault);
				const VpvRenderer::Fields fOff = loadFields(cfgOff);
				const VpvRenderer::Fields fInvalid = loadFields(cfgInvalid);
				const VpvRenderer::Fields fEmpty = loadFields(cfgEmpty);
				const VpvRenderer::Fields fOrig = loadFields(cfgOrig);

				Assert::IsTrue(fDefault.sceneCameraModel, L"missing camera_model -> sceneCameraModel ON");
				Assert::IsFalse(fOff.sceneCameraModel, L"camera_model: off -> sceneCameraModel OFF");
				Assert::IsTrue(fInvalid.sceneCameraModel, L"invalid camera_model -> sceneCameraModel ON");
				Assert::IsTrue(fEmpty.sceneCameraModel, L"present-but-empty camera_model -> sceneCameraModel ON");
				Assert::IsFalse(fOrig.sceneCameraModel, L"Original pathway -> sceneCameraModel forced OFF");

				const Dejudder::Settings mOn = MatcherSettingsFromProfile::MatcherSettings(fDefault, Dejudder::Settings());
				const Dejudder::Settings mOff = MatcherSettingsFromProfile::MatcherSettings(fOff, Dejudder::Settings());
				const Dejudder::Settings mOrig = MatcherSettingsFromProfile::MatcherSettings(fOrig, Dejudder::Settings());
				Assert::IsTrue(mOn.sceneCamera, L"MatcherSettings copies sceneCameraModel=true");
				Assert::IsFalse(mOff.sceneCamera, L"MatcherSettings copies sceneCameraModel=false");
				Assert::IsFalse(mOrig.sceneCamera, L"Original pathway forces MatcherSettings::sceneCamera=false");

				// AppendDelta, CopyLive, Describe.
				std::vector<const char*> delta;
				VpvRendererSettings::AppendDelta(fDefault, fOff, delta);
				Assert::IsTrue(std::find_if(delta.begin(), delta.end(),
					[](const char* name) { return std::strcmp(name, "camera_model") == 0; }) != delta.end(),
					L"AppendDelta must report 'camera_model' when sceneCameraModel changes");

				VpvRenderer::Fields live = fDefault;
				VpvRendererSettings::CopyLive(live, fOff);
				Assert::IsFalse(live.sceneCameraModel, L"CopyLive must transfer sceneCameraModel live");

				const std::string descOn = VpvRendererSettings::Describe(fDefault, "fp", mOn, "default");
				const std::string descOff = VpvRendererSettings::Describe(fOff, "fp", mOff, "default");
				Assert::IsTrue(descOn.find("camera_model=on\n") != std::string::npos, L"Describe reports camera_model=on");
				Assert::IsTrue(descOff.find("camera_model=off\n") != std::string::npos, L"Describe reports camera_model=off");
			}

			// LedDrive retirement: camera_use_drive = on never activates cameraUseDrive.
			{
				Step5CpuTempCfgFile cfgDrive(
					"[led_drive.default]\nenabled: on\n[vpv.camera]\ncamera_model: on\ncamera_use_drive: on\n");
				const ConfigFile c = cfgDrive.LoadOrFail();
				const LedDrive::LedDriveConfig led = LedDrive::ReadLedDriveConfigWith(c, false);
				Assert::IsFalse(led.cameraUseDrive,
					L"Step 3: retired camera_use_drive must never turn on LedDriveConfig::cameraUseDrive");
			}

			// CameraExtension retirement: unknown renderer OFF, works without analysis_lane/camera_link,
			// legacy P7/P8/P9 never start, and switching from retired keys to Original clears stale state cleanly.
			{
				Step5CpuTempCfgFile cfgRetired(
					"[vpv.skeleton]\nanalysis_lane: off\ncamera_link: off\n"
					"[vpv.camera]\ncamera_model: on\ncamera_use_dejudder: on\ncamera_ahead_fit: on\ncamera_labels_gpu: on\n");
				CameraExtension ext(cfgRetired.MakeLoader());

				int unknownHost = 0;
				Assert::IsFalse(ext.CameraSettingsOf(&unknownHost).model,
					L"unknown renderer must force CameraSettingsOf().model OFF");

				int host = 1;
				FrameAnalysis::Store store(FrameAnalysis::RingDepth(4, 4));
				struct Step5CpuTapStoreGuard
				{
					const void* h = nullptr;
					Step5CpuTapStoreGuard(const void* hostPtr, FrameAnalysis::Store* s) : h(hostPtr)
					{
						VpFrameAnalysis::SourceFrameTap::SetStore(h, s);
					}
					~Step5CpuTapStoreGuard() { VpFrameAnalysis::SourceFrameTap::SetStore(h, nullptr); }
					Step5CpuTapStoreGuard(const Step5CpuTapStoreGuard&) = delete;
					Step5CpuTapStoreGuard& operator=(const Step5CpuTapStoreGuard&) = delete;
				} tapGuard(&host, &store);

				RendererExtension::LifecycleFacts lf;
				lf.host = &host;
				lf.kind = RendererExtension::Lifecycle::SettingsApplied;
				lf.code = 0; // VP-V pathway
				ext.OnLifecycle(lf);

				Assert::IsFalse(ext.Active(&host), L"retired legacy CameraExtension must never activate old camera");
				Assert::IsNull(ext.CoreOf(&host), L"retired legacy CameraExtension must never create CameraLinkCore (P7/P9)");
				Assert::IsNull(ext.LaneOf(&host), L"retired legacy CameraExtension must never create CameraLane (P7/P8)");
				Assert::IsNull(ext.AdapterOf(&host), L"retired legacy CameraExtension must never create CameraGuidanceAdapter");
				Assert::IsNull(ext.DumpOf(&host), L"retired legacy CameraExtension must never create CameraDump");
				Assert::IsTrue(ext.CameraSettingsOf(&host).model, L"VP-V pathway reports camera_model=on");

				std::vector<std::string> fallbacks;
				RendererExtension::Context ctx;
				ctx.host = &host;
				ext.OnStatus(ctx, RendererExtension::StatusKind::Fallbacks, fallbacks, nullptr, nullptr);
				bool sawNoLongerUsed = false;
				for (const std::string& line : fallbacks)
					if (line.find("no longer used") != std::string::npos)
						sawNoLongerUsed = true;
				Assert::IsTrue(sawNoLongerUsed, L"retired [vpv.camera] keys must be shown visibly as 'no longer used'");

				// Switch same host to Original pathway (code = 1): must force model OFF, set originalPathway,
				// clear fallbacks, and NOT leave stale CameraHostState leaking pre-switch settings!
				lf.code = 1;
				ext.OnLifecycle(lf);
				const CameraSettings origAfter = ext.CameraSettingsOf(&host);
				Assert::IsFalse(origAfter.model,
					L"Original pathway transition must force CameraSettingsOf(host).model OFF (no stale CameraHostState)");
				Assert::IsTrue(origAfter.originalPathway,
					L"Original pathway transition must report originalPathway == true");
				Assert::AreEqual(size_t(0), ext.HostStates(),
					L"Original pathway transition must release CameraHostState cleanly");

				lf.kind = RendererExtension::Lifecycle::GpuReleased;
				ext.OnLifecycle(lf);
			}
		}

		// 5. Step 4 product catalog, kSceneCamera wire encode/decode, read-only SkeletonMemo fill, and Spec Section 6 contracts.
		BEGIN_TEST_METHOD_ATTRIBUTE(Step4ProductCatalogSceneCameraFillAndSpecSection6Contracts)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step4ProductCatalogSceneCameraFillAndSpecSection6Contracts)
		{
			using namespace VpSkeleton;

			Assert::AreEqual(static_cast<uint16_t>(40), static_cast<uint16_t>(kSceneCamera), L"kSceneCamera == 40");
			Assert::AreEqual(static_cast<uint16_t>(41), static_cast<uint16_t>(kSkeletonProductEnd), L"kSkeletonProductEnd == 41");
			Assert::AreEqual(size_t(132), VpMotion::kSceneCameraWireBytes, L"kSceneCamera wire record == 132 bytes");

			const Catalog::ProductRow* row = Catalog::RowOf(kSceneCamera);
			Assert::IsNotNull(row, L"kSceneCamera must be in Catalog::ProductRows()");
			Assert::AreEqual(std::string("motion/estimation"), std::string(row->unit), L"owner unit is motion/estimation");
			Assert::AreEqual(VpSceneCamera::kUnitVersion, row->unitVersion, L"expected unit version matches kUnitVersion");

			const StaticClass sc = StaticClassOf(kSceneCamera);
			Assert::IsTrue(sc.classed && sc.cls == JobClass::Derived && !sc.jobbed,
				L"kSceneCamera must classify as Derived (not a lane job)");

			// Wire encode/decode exact round-trip + negative controls.
			VpSceneCamera::SceneCameraRecord rec;
			rec.fromFrame = 100;
			rec.toFrame = 101;
			rec.streamEra = 7;
			rec.valid = true;
			const float hRef[9] = { 1.001f, -0.002f, 6.375f, 0.003f, 0.999f, -2.25f, 1e-6f, -2e-6f, 1.0f };
			const float hInvRef[9] = { 0.999f, 0.002f, -6.375f, -0.003f, 1.001f, 2.25f, -1e-6f, 2e-6f, 1.0f };
			for (int i = 0; i < 9; ++i)
			{
				rec.h[i] = hRef[i];
				rec.hInv[i] = hInvRef[i];
			}
			rec.solidBlocks = 3100;
			rec.measuredBlocks = 7800;
			rec.activeBlocks = 8040;
			rec.replacedBlocks = 6200;
			rec.onPlaneBlocks = 4900;
			rec.planeShare = 0.61f;
			rec.pictureSpread = 0.42f;
			rec.shiftPx = 6.76f;

			std::array<uint8_t, VpMotion::kSceneCameraWireBytes> wire{};
			Assert::AreEqual(VpMotion::kSceneCameraWireBytes,
				VpMotion::EncodeSceneCameraRecord(rec, wire.data(), wire.size()),
				L"EncodeSceneCameraRecord must write exactly 132 bytes");
			VpSceneCamera::SceneCameraRecord decoded;
			Assert::IsTrue(VpMotion::DecodeSceneCameraRecord(wire.data(), wire.size(), decoded),
				L"DecodeSceneCameraRecord must succeed");
			Assert::AreEqual(rec.fromFrame, decoded.fromFrame);
			Assert::AreEqual(rec.toFrame, decoded.toFrame);
			Assert::AreEqual(rec.streamEra, decoded.streamEra);
			Assert::IsTrue(decoded.valid);
			Assert::AreEqual(0, std::memcmp(rec.h, decoded.h, sizeof(rec.h)), L"h[9] bit-identical across wire");
			Assert::AreEqual(0, std::memcmp(rec.hInv, decoded.hInv, sizeof(rec.hInv)), L"hInv[9] bit-identical across wire");
			Assert::AreEqual(rec.solidBlocks, decoded.solidBlocks);
			Assert::AreEqual(rec.measuredBlocks, decoded.measuredBlocks);
			Assert::AreEqual(rec.activeBlocks, decoded.activeBlocks);
			Assert::AreEqual(rec.replacedBlocks, decoded.replacedBlocks);
			Assert::AreEqual(rec.onPlaneBlocks, decoded.onPlaneBlocks);
			Assert::AreEqual(rec.planeShare, decoded.planeShare, 0.0f);
			Assert::AreEqual(rec.pictureSpread, decoded.pictureSpread, 0.0f);
			Assert::AreEqual(rec.shiftPx, decoded.shiftPx, 0.0f);

			// Negative controls: null / short buffer must reject cleanly.
			Assert::AreEqual(size_t(0), VpMotion::EncodeSceneCameraRecord(rec, nullptr, wire.size()));
			Assert::AreEqual(size_t(0), VpMotion::EncodeSceneCameraRecord(rec, wire.data(), wire.size() - 1u));
			Assert::IsFalse(VpMotion::DecodeSceneCameraRecord(nullptr, wire.size(), decoded));
			Assert::IsFalse(VpMotion::DecodeSceneCameraRecord(wire.data(), wire.size() - 1u, decoded));

			// Read-only owner fill over SkeletonMemo: registration, Scope::Frame, read-only guarantee, declines.
			Step5CpuFakeSceneCameraEngine fakeEngine;
			fakeEngine.stored = rec;
			fakeEngine.servedSeq = 101;
			const VpMotion::P3EngineOf engineOf = [&fakeEngine](const void*) -> VpMotion::IVectorEngine* { return &fakeEngine; };

			SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());

			// Negative control: non-owner unit refused.
			Assert::IsTrue(memo.RegisterOwnerFill(kSceneCamera, AcquireForm::Cpu, "wrong/unit",
				VpMotion::MakeSceneCameraOwnerFill(engineOf)) == SkeletonMemo::Registration::NotOwner,
				L"non-owner unit must be refused for kSceneCamera");

			// Refusing IExternalDemand -> false.
			Step5CpuFakeExternalDemand refusingDemand(nullptr);
			Assert::IsFalse(VpMotion::TryRegisterSceneCameraFill(&refusingDemand, engineOf));

			// Real demand -> Registered + idempotent AlreadyRegistered.
			Step5CpuFakeExternalDemand realDemand(&memo);
			Assert::IsTrue(VpMotion::TryRegisterSceneCameraFill(&realDemand, engineOf));
			Assert::IsTrue(VpMotion::TryRegisterSceneCameraFill(&realDemand, engineOf));

			VpSceneCamera::SceneCameraRecord got;
			AcquireResult r1;
			Assert::IsTrue(VpMotion::AcquireSceneCamera(memo, 101, got, &r1), L"AcquireSceneCamera succeeds for seq 101");
			Assert::IsTrue(r1.status == AcquireStatus::FilledAtRead);
			Assert::AreEqual(0, std::memcmp(rec.h, got.h, sizeof(rec.h)), L"acquired h[9] bit-exact");
			Assert::AreEqual(1, fakeEngine.sceneCameraCalls.load(), L"SceneCameraOf queried once");
			Assert::AreEqual(0, fakeEngine.unexpectedCalls.load(),
				L"kSceneCamera fill must stay strictly read-only (never call FieldOf/FlowOf/SeedFieldOf/EngineGlobal)");

			// Scope::Frame: OnSeal(101) evicts so late-cut withdrawal takes effect immediately.
			memo.OnSeal(101);
			Assert::AreEqual(size_t(0), memo.MemoCount(), L"Scope::Frame must evict kSceneCamera at OnSeal(101)");
			fakeEngine.serveValid = false; // simulate late cut withdrawing record
			AcquireResult rAfterCut;
			Assert::IsFalse(VpMotion::AcquireSceneCamera(memo, 101, got, &rAfterCut),
				L"post-OnSeal(101) withdrawn record must NOT be served stale");
			Assert::IsTrue(rAfterCut.cause == AcquireCause::OwnerDeclined);
			Assert::IsTrue(memo.LastCause(kSceneCamera).find("no valid camera record") != std::string::npos);

			// Off-render-thread acquire declines visibly as WrongThread on a fresh un-cached sequence
			// even when the engine WOULD have served a valid camera record (never hitting a cached OwnerDeclined).
			{
				fakeEngine.servedSeq = 102;
				fakeEngine.serveValid = true;
				const int callsBeforeBg = fakeEngine.sceneCameraCalls.load();
				AcquireStatus bgStatus = AcquireStatus::Reused;
				AcquireCause bgCause = AcquireCause::None;
				Step5CpuThreadJoinGuard guard;
				guard.thread = std::thread([&]() {
					VpSceneCamera::SceneCameraRecord bgRec;
					AcquireResult bgRes;
					(void)VpMotion::AcquireSceneCamera(memo, 102, bgRec, &bgRes);
					bgStatus = bgRes.status;
					bgCause = bgRes.cause;
				});
				guard.thread.join();
				Assert::IsTrue(bgStatus == AcquireStatus::Unavailable && bgCause == AcquireCause::WrongThread,
					L"off-render-thread kSceneCamera Acquire must decline with WrongThread");
				Assert::AreEqual(callsBeforeBg, fakeEngine.sceneCameraCalls.load(),
					L"WrongThread rejection must occur before invoking owner fill SceneCameraOf");

				// Positive control on the render thread: exact same un-cached seq 102 succeeds immediately.
				AcquireResult rRender102;
				Assert::IsTrue(VpMotion::AcquireSceneCamera(memo, 102, got, &rRender102),
					L"positive control: render-thread AcquireSceneCamera(102) must succeed");
				Assert::IsTrue(rRender102.status == AcquireStatus::FilledAtRead);
				Assert::AreEqual(callsBeforeBg + 1, fakeEngine.sceneCameraCalls.load());
			}

			// Absent engine declines visibly.
			{
				SkeletonMemo memoNoEngine;
				memoNoEngine.SetRenderThread(std::this_thread::get_id());
				Assert::IsTrue(memoNoEngine.RegisterOwnerFill(kSceneCamera, AcquireForm::Cpu, VpMotion::kSceneCameraUnit,
					VpMotion::MakeSceneCameraOwnerFill([](const void*) -> VpMotion::IVectorEngine* { return nullptr; }))
					== SkeletonMemo::Registration::Registered);
				AcquireResult rAbsent;
				Assert::IsFalse(VpMotion::AcquireSceneCamera(memoNoEngine, 101, got, &rAbsent));
				Assert::IsTrue(rAbsent.cause == AcquireCause::OwnerDeclined);
				Assert::IsTrue(memoNoEngine.LastCause(kSceneCamera).find("engine absent") != std::string::npos);
			}

			// Spec Section 6 & Joint-Correction Prep (c): auxiliary metadata defaults and reserved null fields.
			VpMotion::VerifiedField vf;
			Assert::IsNull(vf.cameraAux);
			Assert::AreEqual(16, vf.auxCellSizePx, L"VerifiedField::auxCellSizePx defaults to 16");
			Assert::IsNull(vf.thingId, L"VerifiedField::thingId reserved null");
			Assert::IsNull(vf.repairedMask, L"VerifiedField::repairedMask reserved null");

			VpMotion::P3FieldSet p3;
			Assert::IsNull(p3.cameraAux);
			Assert::AreEqual(16, p3.auxCellSizePx, L"P3FieldSet::auxCellSizePx defaults to 16");
			Assert::IsNull(p3.thingId, L"P3FieldSet::thingId reserved null");
			Assert::IsNull(p3.repairedMask, L"P3FieldSet::repairedMask reserved null");

			Dejudder::IFieldSource::Set fset;
			Assert::IsNull(fset.cameraAux);
			Assert::AreEqual(16, fset.auxCellSizePx, L"IFieldSource::Set::auxCellSizePx defaults to 16");

			Assert::AreEqual(0, static_cast<int32_t>(VpSceneCamera::TrustOption::A_KeepMatcher), L"TrustOption A == 0");
			Assert::AreEqual(1, static_cast<int32_t>(VpSceneCamera::TrustOption::B_ErrorAtMost02), L"TrustOption B == 1");
			Assert::AreEqual(2, static_cast<int32_t>(VpSceneCamera::TrustOption::C_ErrorAtMost03), L"TrustOption C == 2");
			Assert::AreEqual(3, static_cast<int32_t>(VpSceneCamera::TrustOption::D_AllReplaced), L"TrustOption D == 3");

			// FallbackCatalog plain-English sentence for "camera_model".
			const std::string sentence = FallbackPlainText::Sentence("camera_model");
			Assert::IsTrue(sentence.find("scene camera model") != std::string::npos
				&& sentence.find("without camera correction") != std::string::npos,
				L"FallbackPlainText::Sentence(\"camera_model\") must carry plain-English explanation");
		}

		// 6. Homography 4K scaling, geometry gating, lag formula, size checks, status format, and warmup contract keys.
		BEGIN_TEST_METHOD_ATTRIBUTE(Step4Homography4KScalingGeometryLagStatusAndWarmupContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step4Homography4KScalingGeometryLagStatusAndWarmupContract)
		{
			// Projective homography with non-zero h6/h7 + translation h2/h5 + rotation/zoom.
			VpSceneCamera::SceneCameraRecord rec;
			rec.valid = true;
			const float h[9] = { 1.015f, -0.008f, 6.375f, 0.007f, 0.992f, -2.25f, 4.0e-5f, -3.0e-5f, 1.0f };
			// Exact inverse adjugate / adjugate[8].
			const double a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7], k = h[8];
			const double m[9] = { e*k - f*hh, c*hh - b*k, b*f - c*e, f*g - d*k, a*k - c*g, c*d - a*f, d*hh - e*g, b*g - a*hh, a*e - b*d };
			for (int i = 0; i < 9; ++i)
			{
				rec.h[i] = h[i];
				rec.hInv[i] = static_cast<float>(m[i] / m[8]);
			}

			float h4k[9] = {};
			VpSceneCamera::ScaleHomographyFor4K(rec.h, h4k);
			Assert::AreEqual(rec.h[0], h4k[0], 0.0f);
			Assert::AreEqual(rec.h[1], h4k[1], 0.0f);
			Assert::AreEqual(rec.h[2] * 2.0f, h4k[2], 0.0f, L"h2 doubled for 4K");
			Assert::AreEqual(rec.h[3], h4k[3], 0.0f);
			Assert::AreEqual(rec.h[4], h4k[4], 0.0f);
			Assert::AreEqual(rec.h[5] * 2.0f, h4k[5], 0.0f, L"h5 doubled for 4K");
			Assert::AreEqual(rec.h[6] * 0.5f, h4k[6], 0.0f, L"h6 halved for 4K");
			Assert::AreEqual(rec.h[7] * 0.5f, h4k[7], 0.0f, L"h7 halved for 4K");
			Assert::AreEqual(rec.h[8], h4k[8], 0.0f);

			// Exact 4K scaling equivalence across corners and center + forward/backward round-trip.
			const float pts[][2] = { { 0.0f, 0.0f }, { -640.0f, -360.0f }, { 720.0f, 410.0f }, { -400.0f, 290.0f } };
			for (const auto& pt : pts)
			{
				float dx1080 = 0.0f, dy1080 = 0.0f, dx4k = 0.0f, dy4k = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionForward(rec, pt[0], pt[1], dx1080, dy1080, false));
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionForward(rec, pt[0] * 2.0f, pt[1] * 2.0f, dx4k, dy4k, true));
				Assert::AreEqual(dx1080 * 2.0f, dx4k, 1e-3f, L"4K forward dx must equal 2 * 1080p dx");
				Assert::AreEqual(dy1080 * 2.0f, dy4k, 1e-3f, L"4K forward dy must equal 2 * 1080p dy");

				// Backward round-trip from landed point returns to original point.
				float bdx = 0.0f, bdy = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotionBackward(rec, pt[0] + dx1080, pt[1] + dy1080, bdx, bdy, false));
				Assert::AreEqual(-dx1080, bdx, 1e-3f, L"hInv backward dx must cancel forward dx");
				Assert::AreEqual(-dy1080, bdy, 1e-3f, L"hInv backward dy must cancel forward dy");

				// Negative control: evaluating UNSCALED h1080 at 4K coordinates diverges!
				float dxWrong = 0.0f, dyWrong = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotion(rec.h, pt[0] * 2.0f, pt[1] * 2.0f, dxWrong, dyWrong));
				Assert::IsTrue(std::fabs(dxWrong - dx4k) > 5.0f,
					L"negative control: unscaled 1080p homography must NOT match scaled 4K motion");
			}

			// Negative controls: invalid record, singular w == 0, NaN.
			{
				VpSceneCamera::SceneCameraRecord invalidRec = rec;
				invalidRec.valid = false;
				float dx = 7.0f, dy = 8.0f;
				Assert::IsFalse(VpSceneCamera::EvaluateCameraMotionForward(invalidRec, 10.0f, 20.0f, dx, dy, false));
				Assert::AreEqual(0.0f, dx, 0.0f);
				Assert::AreEqual(0.0f, dy, 0.0f);

				const float singularH[9] = { 1, 0, 0, 0, 1, 0, 1.0f, 0.0f, -10.0f };
				Assert::IsFalse(VpSceneCamera::EvaluateCameraMotion(singularH, 10.0f, 0.0f, dx, dy),
					L"singular w == 0 must return false");
				const float nanH[9] = { std::numeric_limits<float>::quiet_NaN(), 0, 0, 0, 1, 0, 0, 0, 1 };
				Assert::IsFalse(VpSceneCamera::EvaluateCameraMotion(nanH, 0.0f, 0.0f, dx, dy),
					L"NaN homography must return false");
			}

			// ComputeActiveBlockRect inward rounding & empty/full cases.
			{
				const auto full = VpSceneCamera::ComputeActiveBlockRect(0, 0, 1920, 1080);
				Assert::IsFalse(full.cropped, L"1920x1080 full area keeps cropped=false for byte-equal card.hlsl");
				Assert::AreEqual(0, full.x0);
				Assert::AreEqual(0, full.y0);
				Assert::AreEqual(120, full.x1);
				Assert::AreEqual(67, full.y1);

				const auto emptyIn = VpSceneCamera::ComputeActiveBlockRect(0, 0, 0, 0);
				Assert::IsFalse(emptyIn.cropped, L"empty input rect keeps full area");

				// 2.39:1 letterbox: top=140 -> ceil(140/16)=9; bottom=940 -> floor(940/16)=58 (wholly inside active picture).
				const auto letterbox = VpSceneCamera::ComputeActiveBlockRect(0, 140, 1920, 940);
				Assert::IsTrue(letterbox.cropped && !letterbox.Empty());
				Assert::AreEqual(0, letterbox.x0);
				Assert::AreEqual(9, letterbox.y0);
				Assert::AreEqual(120, letterbox.x1);
				Assert::AreEqual(58, letterbox.y1);

				// Pillarbox: left=240 -> 15; right=1680 -> 105.
				const auto pillar = VpSceneCamera::ComputeActiveBlockRect(240, 0, 1680, 1080);
				Assert::IsTrue(pillar.cropped && !pillar.Empty());
				Assert::AreEqual(15, pillar.x0);
				Assert::AreEqual(105, pillar.x1);

				// Sub-block interior rect yields Empty() == true.
				const auto tiny = VpSceneCamera::ComputeActiveBlockRect(1, 1, 15, 15);
				Assert::IsTrue(tiny.Empty(), L"rect containing zero whole 16x16 blocks must be Empty()");
			}

			// ComputeLagMax (Spec Section 4: clamp(round(rate / 8), 3, 4)).
			Assert::AreEqual(3, VpSceneCamera::ComputeLagMax(23.976));
			Assert::AreEqual(3, VpSceneCamera::ComputeLagMax(24.0));
			Assert::AreEqual(3, VpSceneCamera::ComputeLagMax(25.0));
			Assert::AreEqual(4, VpSceneCamera::ComputeLagMax(29.97));
			Assert::AreEqual(4, VpSceneCamera::ComputeLagMax(30.0));
			Assert::AreEqual(3, VpSceneCamera::ComputeLagMax(12.0), L"low rate clamped to 3");
			Assert::AreEqual(4, VpSceneCamera::ComputeLagMax(36.0), L"36 Hz clamped to 4");
			Assert::AreEqual(3, VpSceneCamera::ComputeLagMax(0.0), L"unknown rate defaults to 3");
			Assert::AreEqual(3, VpSceneCamera::ComputeLagMax(std::numeric_limits<double>::quiet_NaN()));

			// IsSupportedSize (Spec Section 7).
			Assert::IsTrue(VpSceneCamera::IsSupportedSize(1920, 1080, false, 1920, 1080));
			Assert::IsTrue(VpSceneCamera::IsSupportedSize(1920, 1080, true, 1920, 1080));
			Assert::IsTrue(VpSceneCamera::IsSupportedSize(3840, 2160, true, 1920, 1080));
			Assert::IsFalse(VpSceneCamera::IsSupportedSize(3840, 2160, false, 1920, 1080), L"4K lowRes=search unsupported");
			Assert::IsFalse(VpSceneCamera::IsSupportedSize(3840, 2160, true, 3840, 2160), L"4K unhalved search unsupported");
			Assert::IsFalse(VpSceneCamera::IsSupportedSize(1280, 720, false, 1280, 720), L"720p unsupported");
			Assert::IsFalse(VpSceneCamera::IsSupportedSize(1920, 1080, false, 960, 540), L"960x540 search unsupported");

			// FormatStatusLine exact Spec Section 7 text.
			{
				VpSceneCamera::SceneCameraRecord srec;
				srec.valid = true;
				srec.activeBlocks = 8040;
				srec.solidBlocks = 2814;    // 35.0%
				srec.planeShare = 0.59f;    // 59%
				srec.replacedBlocks = 6271; // 78.0%
				Assert::AreEqual(std::string("on, solid 35 %, on the plane 59 %, replaced 78 %"),
					VpSceneCamera::FormatStatusLine(true, srec, ""),
					L"active status line must match Spec Section 7 verbatim");
				Assert::AreEqual(std::string("none: warming up"),
					VpSceneCamera::FormatStatusLine(false, VpSceneCamera::SceneCameraRecord{}, "warming up"));
				Assert::AreEqual(std::string("none: waiting after a cut"),
					VpSceneCamera::FormatStatusLine(false, srec, "waiting after a cut"));
				Assert::AreEqual(std::string(""),
					VpSceneCamera::FormatStatusLine(false, VpSceneCamera::SceneCameraRecord{}, ""));
			}

			// Entry #40 Should-Fix 4: toggling sceneCamera MUST NOT change de-judder's motion cache
			// MatcherSignature, Contract MakeKey, or Signature (separate warm-up jobs), while a real
			// matcher-shader setting (estSplit) MUST still change all three.
			{
				Dejudder::Settings msOff;
				msOff.sceneCamera = false;
				Dejudder::Settings msOn = msOff;
				msOn.sceneCamera = true;
				Assert::AreEqual(VpMotionWarmup::MatcherSignature(msOff), VpMotionWarmup::MatcherSignature(msOn),
					L"Entry #40 Should-Fix 4: MatcherSignature must NOT change when sceneCamera toggles");

				VpMotionWarmup::Contract cOff;
				cOff.planeFormats = { "r16" };
				cOff.matchWidth = 1920;
				cOff.matchHeight = 1080;
				cOff.matcherSignature = VpMotionWarmup::MatcherSignature(msOff);
				cOff.sceneCamera = false;
				VpMotionWarmup::Contract cOn = cOff;
				cOn.matcherSignature = VpMotionWarmup::MatcherSignature(msOn);
				cOn.sceneCamera = true;
				Assert::AreEqual(VpMotionWarmup::MakeKey(cOff), VpMotionWarmup::MakeKey(cOn),
					L"Entry #40 Should-Fix 4: Contract MakeKey must NOT change when sceneCamera toggles");
				Assert::AreEqual(VpMotionWarmup::Signature(cOff), VpMotionWarmup::Signature(cOn),
					L"Entry #40 Should-Fix 4: Contract Signature must NOT change when sceneCamera toggles");

				// Negative control: toggling a real matcher-shader setting MUST invalidate the cache key.
				Dejudder::Settings msSplit = msOff;
				msSplit.estSplit = !msOff.estSplit;
				VpMotionWarmup::Contract cSplit = cOff;
				cSplit.matcherSignature = VpMotionWarmup::MatcherSignature(msSplit);
				Assert::AreNotEqual(VpMotionWarmup::MatcherSignature(msOff), VpMotionWarmup::MatcherSignature(msSplit),
					L"negative control: MatcherSignature must change when estSplit toggles");
				Assert::AreNotEqual(VpMotionWarmup::MakeKey(cOff), VpMotionWarmup::MakeKey(cSplit),
					L"negative control: Contract MakeKey must change when estSplit toggles");
				Assert::AreNotEqual(VpMotionWarmup::Signature(cOff), VpMotionWarmup::Signature(cSplit),
					L"negative control: Contract Signature must change when estSplit toggles");
			}
		}

		// 7. P0-1 Red-Team proof for BLOCKER-2 (unreadable/corrupted vpv.cfg must force camera_model=off
		//    on the live host, never inherit default ON) and BLOCKER-2b (invalid [vpv.camera] camera_model
		//    must be warning-only so live reload from off -> sideways resolves to ON with visible warning).
		BEGIN_TEST_METHOD_ATTRIBUTE(P0_1_UnreadableVpvCfgAndInvalidLiveReload)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P0_1_UnreadableVpvCfgAndInvalidLiveReload)
		{
			const std::string billText = SettingsTestSupport::Base();
			const std::string cleanVpv = "[vpv]\npipeline_original_pathway: off\n";
			const std::string origVpv = "[vpv]\npipeline_original_pathway: on\n";
			const std::string validOffVpv = "[vpv]\npipeline_original_pathway: off\n[vpv.camera]\ncamera_model: off\n";
			const std::string badLine = "not_a_valid_line_without_colon";
			const std::string malformedVpv = "[vpv]\npipeline_original_pathway: off\n" + badLine + "\n";
			const std::string sidewaysVpv = "[vpv]\npipeline_original_pathway: off\n[vpv.camera]\ncamera_model: sideways\n";

			// BLOCKER-2 (direct settings loader): ReadBase + ReadGlobal + PostLoad on a corrupted
			// sibling vpv.cfg must force sceneCameraModel == false and record pipelineSettingsProblems.
			{
				SettingsTestSupport::ScopedSplitConfigDir corruptDirect("vpv_cam_p01_direct", billText, malformedVpv);
				ConfigFile hostCfg;
				Assert::IsTrue(hostCfg.Load(corruptDirect.hostPath, ConfigFile::ReadPolicy::Fresh),
					L"pure-Bill host VideoProcessor.cfg must load");
				VpvRenderer::Fields s;
				VpvRendererSettings::ReadBase(hostCfg, s);
				Assert::IsFalse(s.sceneCameraModel,
					L"BLOCKER-2: ReadBase on corrupted sibling vpv.cfg must force sceneCameraModel == false");
				VpvRendererSettings::ReadGlobal(hostCfg, s);
				Assert::IsFalse(s.sceneCameraModel,
					L"BLOCKER-2: ReadGlobal on corrupted sibling vpv.cfg must force sceneCameraModel == false");
				(void)VpvRendererSettings::PostLoad(s, false, nullptr);
				Assert::IsFalse(s.sceneCameraModel,
					L"BLOCKER-2: PostLoad on corrupted sibling vpv.cfg must keep sceneCameraModel == false");
				Assert::IsFalse(s.pipelineSettingsProblems.empty(),
					L"BLOCKER-2: corrupted sibling vpv.cfg must populate pipelineSettingsProblems");
			}

			// BLOCKER-2b (direct runtime schema validator): invalid [vpv.camera] camera_model must NOT
			// hard-reject the sidecar; it must pass with a warning-only issue mentioning 'sideways'.
			{
				Step5CpuTempCfgFile invalidCamCfg(sidewaysVpv);
				const ConfigFile rawInvalid = invalidCamCfg.LoadOrFail();
				ConfigFile cleanedInvalid;
				std::vector<Vpv::Schema::RuntimeConfigIssue> issues;
				Assert::IsTrue(
					Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(rawInvalid, cleanedInvalid, issues),
					L"BLOCKER-2b: invalid [vpv.camera] camera_model must be accepted as warning-only (not hard-rejected)");
				bool sawSidewaysWarning = false;
				for (const Vpv::Schema::RuntimeConfigIssue& issue : issues)
				{
					Assert::IsTrue(issue.isWarningOnly,
						L"BLOCKER-2b: invalid [vpv.camera] camera_model must emit warning-only issues (never fatal live-reload errors)");
					if (issue.reason.find("sideways") != std::string::npos)
						sawSidewaysWarning = true;
				}
				Assert::IsTrue(sawSidewaysWarning,
					L"BLOCKER-2b: warning-only issue must visibly mention 'sideways'");
			}

			// Real shipping VideoProcessorVPRenderer.dll evaluation.
			// Note: VideoProcessorLibplaceboSettingsDumpForTest reports pipelineOriginalPathway and
			// pipelineSettingsProblems; VideoProcessorLibplaceboDescribeSettingsForTest reports camera_model.
			SettingsTestSupport::Renderer renderer;
			Assert::IsTrue(renderer.Ready(), L"Build VideoProcessorVPRenderer.dll before this test");

			const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
				SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			HMODULE dllMod = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			Assert::IsNotNull(dllMod, L"LoadLibraryExA VideoProcessorVPRenderer.dll");
			struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ dllMod };
			using ExportFn = int(__cdecl*)(const char*, char*, int);
			auto dumpFn = reinterpret_cast<ExportFn>(GetProcAddress(dllMod, "VideoProcessorLibplaceboSettingsDumpForTest"));
			auto descFn = reinterpret_cast<ExportFn>(GetProcAddress(dllMod, "VideoProcessorLibplaceboDescribeSettingsForTest"));
			Assert::IsNotNull(dumpFn, L"VideoProcessorLibplaceboSettingsDumpForTest export must exist");
			Assert::IsNotNull(descFn, L"VideoProcessorLibplaceboDescribeSettingsForTest export must exist");

			auto callExport = [](ExportFn fn, const std::string& hostPath) -> std::string {
				std::vector<char> buf(1u << 20, '\0');
				const int n = fn(hostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
				Assert::IsTrue(n > 0, L"DLL settings export must succeed");
				std::string text(buf.data());
				text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
				return text;
			};
			auto evalIsolated = [&](const char* prefix, const std::string& vpvCfgText,
				std::string& outDump, std::string& outDesc) {
				SettingsTestSupport::ScopedSplitConfigDir dumpPair(prefix, billText, vpvCfgText);
				outDump = callExport(dumpFn, dumpPair.hostPath);
				SettingsTestSupport::ScopedSplitConfigDir descPair(prefix, billText, vpvCfgText);
				outDesc = callExport(descFn, descPair.hostPath);
			};

			// Negative control 1: clean VP-V vpv.cfg without camera_model -> VP-V, camera_model=on, no problems.
			{
				std::string dump, desc;
				evalIsolated("vpv_cam_p01_clean", cleanVpv, dump, desc);
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(dump, "pipelineOriginalPathway"),
					L"negative control: clean VP-V vpv.cfg must stay on VP-V");
				Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(desc, "camera_model"),
					L"negative control: clean VP-V vpv.cfg without camera_model must default to camera_model=on");
				Assert::IsTrue(SettingsTestSupport::DescribeValue(dump, "pipelineSettingsProblems").empty(),
					L"negative control: clean VP-V vpv.cfg must report empty pipelineSettingsProblems");
			}

			// Negative control 2: explicit Original pathway -> Original, camera_model=off.
			{
				std::string dump, desc;
				evalIsolated("vpv_cam_p01_orig", origVpv, dump, desc);
				Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(dump, "pipelineOriginalPathway"),
					L"negative control: explicit pipeline_original_pathway: on must yield 1");
				Assert::AreEqual(std::string("off"), SettingsTestSupport::DescribeValue(desc, "camera_model"),
					L"negative control: Original pathway must force camera_model=off");
			}

			// Negative control 3: valid [vpv.camera] camera_model: off -> camera_model=off, no problems.
			{
				std::string dump, desc;
				evalIsolated("vpv_cam_p01_off", validOffVpv, dump, desc);
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(dump, "pipelineOriginalPathway"),
					L"negative control: valid camera_model=off stays on VP-V");
				Assert::AreEqual(std::string("off"), SettingsTestSupport::DescribeValue(desc, "camera_model"),
					L"negative control: valid [vpv.camera] camera_model: off must resolve to camera_model=off");
				Assert::IsTrue(SettingsTestSupport::DescribeValue(dump, "pipelineSettingsProblems").empty(),
					L"negative control: valid [vpv.camera] camera_model: off must report empty pipelineSettingsProblems");
			}

			// BLOCKER-2 (real DLL): corrupted/unreadable vpv.cfg MUST stay on VP-V, report non-empty
			// pipelineSettingsProblems naming the bad line, AND force camera_model=off.
			{
				std::string dump, desc;
				evalIsolated("vpv_cam_p01_corrupt", malformedVpv, dump, desc);
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(dump, "pipelineOriginalPathway"),
					L"BLOCKER-2: corrupted vpv.cfg MUST stay on VP-V (never drop to Original)");
				const std::string problems = SettingsTestSupport::DescribeValue(dump, "pipelineSettingsProblems");
				Assert::IsFalse(problems.empty(),
					L"BLOCKER-2: corrupted vpv.cfg MUST report non-empty pipelineSettingsProblems");
				Assert::IsTrue(problems.find(badLine) != std::string::npos,
					L"BLOCKER-2: pipelineSettingsProblems must include the corrupted line text");
				Assert::AreEqual(std::string("off"), SettingsTestSupport::DescribeValue(desc, "camera_model"),
					L"BLOCKER-2: corrupted/unreadable vpv.cfg MUST force camera_model=off (never inherit default on)");
			}

			// BLOCKER-2b (real DLL, fresh startup): camera_model: sideways -> camera_model=on + visible 'sideways'.
			{
				std::string dump, desc;
				evalIsolated("vpv_cam_p01_sideways", sidewaysVpv, dump, desc);
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(dump, "pipelineOriginalPathway"),
					L"BLOCKER-2b: invalid camera_model on startup must stay on VP-V");
				Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(desc, "camera_model"),
					L"BLOCKER-2b: invalid camera_model: sideways must resolve to camera_model=on (default on)");
				const std::string problems = SettingsTestSupport::DescribeValue(dump, "pipelineSettingsProblems");
				Assert::IsTrue(problems.find("sideways") != std::string::npos,
					L"BLOCKER-2b: pipelineSettingsProblems must visibly mention 'sideways'");
			}

			// BLOCKER-2b (real DLL, live reload off -> sideways on the SAME hostPath):
			// Must NOT reject the reload and retain stale camera_model=off; must resolve to camera_model=on
			// and visibly surface 'sideways' in pipelineSettingsProblems.
			{
				SettingsTestSupport::ScopedSplitConfigDir livePair("vpv_cam_p01_reload", billText, validOffVpv);
				const std::string initialDump = callExport(dumpFn, livePair.hostPath);
				const std::string initialDesc = callExport(descFn, livePair.hostPath);
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(initialDump, "pipelineOriginalPathway"));
				Assert::AreEqual(std::string("off"), SettingsTestSupport::DescribeValue(initialDesc, "camera_model"),
					L"live-reload precondition: initial camera_model: off must be active and cached");
				Assert::IsTrue(SettingsTestSupport::DescribeValue(initialDump, "pipelineSettingsProblems").empty());

				// Overwrite sibling vpv.cfg in place with invalid camera_model: sideways.
				{
					std::ofstream out(livePair.vpvPath, std::ios::binary | std::ios::trunc);
					Assert::IsTrue(out.is_open(), L"failed to overwrite sibling vpv.cfg for live reload");
					out << sidewaysVpv;
				}
				const std::string reloadDesc = callExport(descFn, livePair.hostPath);
				const std::string reloadDump = callExport(dumpFn, livePair.hostPath);
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(reloadDump, "pipelineOriginalPathway"),
					L"BLOCKER-2b: live reload to camera_model: sideways must stay on VP-V");
				Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(reloadDesc, "camera_model"),
					L"BLOCKER-2b: live reload off -> sideways must resolve camera_model=on (never retain stale off)");
				const std::string reloadProblems = SettingsTestSupport::DescribeValue(reloadDump, "pipelineSettingsProblems");
				Assert::IsTrue(reloadProblems.find("sideways") != std::string::npos,
					L"BLOCKER-2b: live reload pipelineSettingsProblems must visibly mention 'sideways'");
			}
		}

		// 8. P0-2 CPU 1:1 NVOF Pair Execution Proof across N unique sequential film pairs:
		//    (a) camera_model = off (SetSceneCameraLumaWanted(false), disableLegacyCameraStream = true) -> exact N NVOF pair runs, 0 camera session, null lumaFrom/lumaTo.
		//    (b) camera_model = on  (SetSceneCameraLumaWanted(true),  disableLegacyCameraStream = true) -> exact N NVOF pair runs (1:1, NEVER 2*N), 0 camera session, Flow::camera == nullptr, valid shared lumaFrom/lumaTo on every Flow.
		//    (c) Same-input negative control (disableLegacyCameraStream = false, legacy dual-session enabled) -> enables CameraConsumes and opens the second legacy camera NVOF session on the exact same inputs.
		BEGIN_TEST_METHOD_ATTRIBUTE(P0_2_ExactOneToOneNvofPairExecutionCameraOnVsOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P0_2_ExactOneToOneNvofPairExecutionCameraOnVsOff)
		{
			static constexpr size_t kPairCount = 6u;
			static constexpr size_t kFrameCount = kPairCount + 1u;

			std::vector<VpvAnalysisLumaSource> frames;
			frames.reserve(kFrameCount);
			for (size_t i = 0; i < kFrameCount; ++i)
				frames.push_back(Step5CpuMakeP010Frame(1920, 1080, static_cast<uint16_t>(128u + i * 96u)));

			struct SequenceOutcome
			{
				int frameJobs = 0;
				int pairExecutions = 0;
				int hintedPairExecutions = 0;
				bool sceneCameraLumaWanted = false;
				bool cameraConsumes = false;
				MotionAhead::CameraSessionState cameraSession = MotionAhead::CameraSessionState::NotWanted;
				MotionAhead::Producer::HintsState hintsShown{};
				MotionAhead::Producer::Stats stats{};
				std::vector<MotionAhead::FlowPtr> flows;
			};

			auto runSequence = [&frames](bool cameraModelOn, bool disableLegacyCameraStream) -> SequenceOutcome {
				SequenceOutcome out;
				VpMotion::VectorEngine engine;
				auto producer = std::make_shared<MotionAhead::Producer>();
				producer->SetLead(static_cast<int>(kFrameCount + 2u));
				engine.PublishProducer(producer);
				engine.SetCameraFitWanted(true); // adversarial legacy want present on all 3 legs

				std::atomic<int> frameJobs{ 0 };
				std::atomic<int> pairExecs{ 0 };
				std::atomic<int> hintedExecs{ 0 };
				auto testEngine = std::make_shared<MotionAhead::Producer::TestEngine>();
				testEngine->job = [&frameJobs](uint64_t, uint64_t) {
					frameJobs.fetch_add(1, std::memory_order_relaxed);
					return true;
				};
				testEngine->onPairContinuous = [&pairExecs, &hintedExecs](uint64_t, bool continuous) {
					pairExecs.fetch_add(1, std::memory_order_relaxed);
					if (continuous)
						hintedExecs.fetch_add(1, std::memory_order_relaxed);
				};
				Assert::IsTrue(producer->StartForTest(testEngine), L"Producer::StartForTest failed");

				VectorDemand::Input in;
				in.enabled = true;
				in.slotsRun = true;
				in.queueAheadCapacity = static_cast<int>(kPairCount);
				in.wants[static_cast<int>(VectorDemand::Consumer::CameraFit)] = true;
				in.wants[static_cast<int>(VectorDemand::Consumer::DejudderExtras)] = true;
				in.synthesisRunsProducer = true;

				VpMotion::VectorEngine::UpdateFacts facts;
				facts.vectorDemandSetting = true;
				facts.opticalFlow = true;
				facts.sceneCameraModel = cameraModelOn;
				facts.disableLegacyCameraStream = disableLegacyCameraStream;

				Step5CpuFakeVectorHost host;
				engine.UpdateVectorEngine(in, facts, host);

				out.sceneCameraLumaWanted = producer->SceneCameraLumaWanted();
				out.cameraConsumes = producer->CameraConsumes();
				out.cameraSession = producer->CameraSession();
				out.hintsShown = producer->HintsShown();

				for (size_t i = 0; i < kFrameCount; ++i)
					producer->Submit(static_cast<uint64_t>(i + 1u), 1u, frames[i], false);

				out.flows.resize(kPairCount);
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
				for (size_t p = 0; p < kPairCount; ++p)
				{
					const uint64_t fromSeq = static_cast<uint64_t>(p + 1u);
					const uint64_t toSeq = static_cast<uint64_t>(p + 2u);
					while (std::chrono::steady_clock::now() < deadline)
					{
						out.flows[p] = producer->Take(fromSeq, toSeq);
						if (out.flows[p])
							break;
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
					}
				}

				producer->Stop();
				out.frameJobs = frameJobs.load(std::memory_order_relaxed);
				out.pairExecutions = pairExecs.load(std::memory_order_relaxed);
				out.hintedPairExecutions = hintedExecs.load(std::memory_order_relaxed);
				out.stats = producer->GetStats();
				return out;
			};

			// (a) camera_model = off (SetSceneCameraLumaWanted(false), disableLegacyCameraStream = true):
			//     exact N = 6 NVOF pair executions (1:1), zero camera session, zero lumaFrom/lumaTo.
			const SequenceOutcome off = runSequence(false, true);
			Assert::IsFalse(off.sceneCameraLumaWanted, L"camera_model=off: SceneCameraLumaWanted must be false");
			Assert::IsFalse(off.cameraConsumes, L"camera_model=off: CameraConsumes must be false");
			Assert::IsTrue(off.cameraSession == MotionAhead::CameraSessionState::NotWanted,
				L"camera_model=off: legacy camera NVOF session must stay NotWanted (0 opens)");
			Assert::IsFalse(off.hintsShown.cameraActive, L"camera_model=off: camera stream must be inactive");
			Assert::AreEqual(static_cast<int>(kFrameCount), off.frameJobs, L"camera_model=off: exact N+1 frame jobs");
			Assert::AreEqual(static_cast<int>(kPairCount), off.pairExecutions, L"camera_model=off: exact 1:1 N NVOF pair executions");
			Assert::AreEqual(static_cast<int>(kPairCount - 1u), off.hintedPairExecutions,
				L"camera_model=off: shared stream temporal hints remain active after first pair");
			Assert::AreEqual(static_cast<unsigned long long>(kPairCount), off.stats.pairs, L"camera_model=off: stats.pairs == N");
			Assert::AreEqual(0ull, off.stats.dropped, L"camera_model=off: 0 dropped jobs");
			Assert::AreEqual(0ull, off.stats.cameraPairs, L"camera_model=off: 0 camera-session pairs");
			for (size_t p = 0; p < kPairCount; ++p)
			{
				Assert::IsNotNull(off.flows[p].get(), L"camera_model=off: every sequential pair must be published");
				Assert::IsNull(off.flows[p]->camera.get(), L"camera_model=off: Flow::camera must be nullptr");
				Assert::IsNull(off.flows[p]->lumaFrom.get(), L"camera_model=off: lumaFrom must be nullptr");
				Assert::IsNull(off.flows[p]->lumaTo.get(), L"camera_model=off: lumaTo must be nullptr");
				Assert::IsFalse(VpSceneCamera::FlowHasSceneCameraInputs(off.flows[p].get()));
			}

			// (b) camera_model = on (SetSceneCameraLumaWanted(true), disableLegacyCameraStream = true):
			//     exact N = 6 NVOF pair executions (1:1, NEVER 2*N = 12), 0 camera session, Flow::camera == nullptr,
			//     and valid shared 960x540 8-bit lumaFrom/lumaTo attached on every Flow.
			const SequenceOutcome on = runSequence(true, true);
			Assert::IsTrue(on.sceneCameraLumaWanted, L"camera_model=on: SceneCameraLumaWanted must be true");
			Assert::IsFalse(on.cameraConsumes, L"camera_model=on: CameraConsumes must stay false");
			Assert::IsTrue(on.cameraSession == MotionAhead::CameraSessionState::NotWanted,
				L"camera_model=on: legacy camera NVOF session must stay NotWanted (0 opens)");
			Assert::IsFalse(on.hintsShown.cameraActive, L"camera_model=on: legacy camera stream must stay inactive");
			Assert::AreEqual(static_cast<int>(kFrameCount), on.frameJobs, L"camera_model=on: exact N+1 frame jobs");
			Assert::AreEqual(static_cast<int>(kPairCount), on.pairExecutions,
				L"P0-2: camera_model=on must execute exact 1:1 N NVOF pairs (never 2*N)");
			Assert::AreEqual(off.pairExecutions, on.pairExecutions,
				L"P0-2: camera_model=on NVOF pair execution count must match camera_model=off 1:1");
			Assert::AreEqual(static_cast<int>(kPairCount - 1u), on.hintedPairExecutions,
				L"P0-2: camera_model=on must keep shared temporal hints undisturbed");
			Assert::AreEqual(static_cast<unsigned long long>(kPairCount), on.stats.pairs, L"camera_model=on: stats.pairs == N");
			Assert::AreEqual(0ull, on.stats.dropped, L"camera_model=on: 0 dropped jobs");
			Assert::AreEqual(0ull, on.stats.cameraPairs, L"camera_model=on: 0 camera-session pairs");
			for (size_t p = 0; p < kPairCount; ++p)
			{
				Assert::IsNotNull(on.flows[p].get(), L"camera_model=on: every sequential pair must be published");
				Assert::IsNull(on.flows[p]->camera.get(), L"P0-2: Flow::camera must remain nullptr when camera_model=on");
				Assert::IsTrue(VpSceneCamera::FlowHasSceneCameraInputs(on.flows[p].get()),
					L"P0-2: every shared Flow must carry valid 960x540 8-bit lumaFrom/lumaTo and 240x135 S10.5 vectors");
				Assert::IsTrue((*on.flows[p]->lumaFrom)[0] < (*on.flows[p]->lumaTo)[0],
					L"P0-2: lumaFrom and lumaTo must carry distinct ascending frame luma values");
				if (p > 0)
				{
					Assert::IsTrue(*on.flows[p - 1u]->lumaTo == *on.flows[p]->lumaFrom,
						L"P0-2: consecutive pairs must share exact frame N half-luma plane (lumaTo[p-1] == lumaFrom[p])");
				}
			}

			// (c) Same-input negative control (disableLegacyCameraStream = false, legacy dual-session enabled):
			//     on the exact same frames and VectorDemand::Input, enabling the legacy dual-stream branch sets
			//     CameraConsumes(true) and opens the second camera NVOF session (and engages nvof_camera_session on failure).
			const SequenceOutcome legacyDual = runSequence(true, false);
			Assert::IsTrue(legacyDual.cameraConsumes,
				L"negative control: disableLegacyCameraStream=false must enable Producer::CameraConsumes()");
			Assert::IsTrue(legacyDual.cameraSession == MotionAhead::CameraSessionState::Open,
				L"negative control: disableLegacyCameraStream=false must open the second legacy camera NVOF session");
			Assert::IsTrue(legacyDual.hintsShown.cameraActive &&
				legacyDual.hintsShown.camera == MotionAhead::CameraSessionState::Open,
				L"negative control: HintsShown must report active Open second camera session when legacy dual-stream is enabled");
			Assert::AreEqual(static_cast<int>(kPairCount), legacyDual.pairExecutions);

			// Forced-open failure contrast on the same real VectorEngine + Producer seam:
			// legacy dual-stream engages nvof_camera_session, whereas disableLegacyCameraStream=true (Step 2) never touches it.
			{
				VpMotion::VectorEngine contrastEngine;
				auto contrastProducer = std::make_shared<MotionAhead::Producer>();
				contrastEngine.PublishProducer(contrastProducer);
				contrastEngine.SetCameraFitWanted(true);
				Assert::IsTrue(contrastProducer->StartForTest(std::make_shared<MotionAhead::Producer::TestEngine>()));
				contrastProducer->FailCameraSessionOpenForTest(true);

				VectorDemand::Input in;
				in.enabled = true;
				in.slotsRun = true;
				in.queueAheadCapacity = 4;
				in.wants[static_cast<int>(VectorDemand::Consumer::CameraFit)] = true;
				in.wants[static_cast<int>(VectorDemand::Consumer::DejudderExtras)] = true;
				in.synthesisRunsProducer = true;

				VpMotion::VectorEngine::UpdateFacts facts;
				facts.vectorDemandSetting = true;
				facts.opticalFlow = true;
				facts.sceneCameraModel = true;
				facts.disableLegacyCameraStream = true;

				Step5CpuFakeVectorHost step2Host;
				contrastEngine.UpdateVectorEngine(in, facts, step2Host);
				Assert::IsTrue(contrastProducer->CameraSession() == MotionAhead::CameraSessionState::NotWanted,
					L"Step 2 (disableLegacyCameraStream=true) never attempts camera session open even under FailCameraSessionOpenForTest");
				for (const FallbackCatalog::Decision& d : step2Host.fallbacks)
				{
					Assert::IsFalse(d.id == "nvof camera session" && d.engaged,
						L"Step 2 must never engage 'nvof camera session' fallback");
				}

				facts.disableLegacyCameraStream = false;
				Step5CpuFakeVectorHost legacyHost;
				contrastEngine.UpdateVectorEngine(in, facts, legacyHost);
				Assert::IsTrue(contrastProducer->CameraSession() == MotionAhead::CameraSessionState::Failed,
					L"negative control: legacy dual-stream attempts camera session open and hits forced Failed state");
				bool engagedCameraSessionFallback = false;
				for (const FallbackCatalog::Decision& d : legacyHost.fallbacks)
				{
					if (d.id == "nvof camera session" && d.engaged)
						engagedCameraSessionFallback = true;
				}
				Assert::IsTrue(engagedCameraSessionFallback,
					L"negative control: legacy dual-stream failure must engage 'nvof camera session' fallback");
				contrastProducer->Stop();
			}
		}

		// 9. Entry #40 Must-Fix 1: EVERY retired legacy camera switch unconditionally reads as OFF
		//    from all runtime accessors (under both omitted camera_model and explicit camera_model: on),
		//    while raw parsed fields and ToConfigText() preserve file values for downgrade safety, and
		//    the real MotionHost CameraUseDejudderEnabled / SyncDejudderCameraSettings seam stays OFF.
		BEGIN_TEST_METHOD_ATTRIBUTE(Entry40_MustFix1_AllRetiredCameraSwitchesAlwaysReadOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Entry40_MustFix1_AllRetiredCameraSwitchesAlwaysReadOff)
		{
			using namespace Vpv::Camera;

			struct SwitchCase { const char* key; const char* value; };
			const SwitchCase kRetiredSwitches[] = {
				// All 7 camera_use_*
				{ "camera_use_dejudder", "on" },
				{ "camera_use_drive", "on" },
				{ "camera_use_grain", "on" },
				{ "camera_use_detail", "on" },
				{ "camera_use_dither", "on" },
				{ "camera_use_deband", "on" },
				{ "camera_use_filler", "on" },
				// All 3 non-off camera_model_overlay values
				{ "camera_model_overlay", "labels" },
				{ "camera_model_overlay", "residual" },
				{ "camera_model_overlay", "vectors" },
				// Legacy link/GPU keys
				{ "camera_labels_gpu", "on" },
				{ "camera_ahead_fit", "on" },
				// All 10 camera_meas_*
				{ "camera_meas_model_global", "on" },
				{ "camera_meas_guided_candidate", "on" },
				{ "camera_meas_narrow_window", "on" },
				{ "camera_meas_e1_skip", "on" },
				{ "camera_meas_static_gate", "on" },
				{ "camera_meas_cut_skip", "on" },
				{ "camera_meas_fade_normalised", "on" },
				{ "camera_meas_flash_bridge", "on" },
				{ "camera_meas_temporal_seed", "on" },
				{ "camera_meas_tiny_mover_roi", "on" },
				// All 3 camera_fit_*
				{ "camera_fit_water_exclude", "on" },
				{ "camera_fit_dyn_texture", "on" },
				{ "camera_fit_static_camera", "on" },
			};

			for (bool explicitModelOn : { false, true })
			{
				for (const SwitchCase& tc : kRetiredSwitches)
				{
					std::string cfgText = "[vpv.camera]\n";
					if (explicitModelOn)
						cfgText += "camera_model: on\n";
					cfgText += std::string(tc.key) + ": " + tc.value + "\n";
					const std::wstring ctx = Step5CpuToWide(
						std::string(tc.key) + "=" + tc.value + (explicitModelOn ? " (explicit on)" : " (omitted)"));

					Step5CpuTempCfgFile cfg(cfgText);
					const CameraSettings s = Vpv::Camera::Load(cfg.MakeLoader());

					// Negative control: camera_model IS active.
					Assert::IsTrue(s.ModelWanted(), (L"camera_model must be active for " + ctx).c_str());
					Assert::IsTrue(s.problems.empty(), (L"valid retired key must not produce parse error: " + ctx).c_str());

					// Every runtime accessor MUST return OFF/empty unconditionally.
					Assert::IsFalse(s.Use().Any(), (L"Use().Any() must be false: " + ctx).c_str());
					Assert::IsFalse(s.Measurement().Any(), (L"Measurement().Any() must be false: " + ctx).c_str());
					Assert::IsTrue(s.Overlay() == OverlayMode::Off, (L"Overlay() must be Off: " + ctx).c_str());
					Assert::IsFalse(s.LabelsGpu(), (L"LabelsGpu() must be false: " + ctx).c_str());
					Assert::IsFalse(s.AheadFit(), (L"AheadFit() must be false: " + ctx).c_str());
					Assert::IsFalse(s.Fit().Any(), (L"Fit().Any() must be false: " + ctx).c_str());
					Assert::IsFalse(s.ActiveProfileFit(true).Any(), (L"ActiveProfileFit(true).Any() must be false: " + ctx).c_str());

					// Raw parsed fields and serialized config text MUST preserve file values for downgrade safety.
					Assert::IsTrue(s.AnyLegacySet(), (L"raw parsed legacy field must remain set: " + ctx).c_str());
					const std::string saved = ToConfigText(s);
					const std::string wantLine = std::string(tc.key) + ": " + tc.value + "\n";
					Assert::IsTrue(saved.find(wantLine) != std::string::npos,
						(L"ToConfigText must preserve '" + Step5CpuToWide(wantLine) + L"' for " + ctx).c_str());
				}
			}

			// Real MotionHost seam: legacy [vpv.camera] camera_use_dejudder: on (with camera_model omitted)
			// must NEVER wake up CameraUseDejudderEnabled or SyncDejudderCameraSettings.
			struct HubScope
			{
				HubScope() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
				~HubScope() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
			} hubScope;

			Step5CpuTempCfgFile cfgLegacyDejudder("[vpv.camera]\ncamera_use_dejudder: on\n");
			auto ext = std::make_unique<CameraExtension>(cfgLegacyDejudder.MakeLoader());
			CameraExtension* extPtr = ext.get();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(ext));

			int host = 42;
			FrameAnalysis::Store store(FrameAnalysis::RingDepth(4, 4));
			struct TapGuard
			{
				const void* h;
				TapGuard(const void* ptr, FrameAnalysis::Store* s) : h(ptr) { VpFrameAnalysis::SourceFrameTap::SetStore(h, s); }
				~TapGuard() { VpFrameAnalysis::SourceFrameTap::SetStore(h, nullptr); }
			} tapGuard(&host, &store);

			RendererExtension::LifecycleFacts lf;
			lf.host = &host;
			lf.kind = RendererExtension::Lifecycle::SettingsApplied;
			lf.code = 0; // VP-V pathway
			extPtr->OnLifecycle(lf);

			// Negative controls: camera_model defaulted ON and raw use.dejudder preserved.
			Assert::IsTrue(extPtr->CameraSettingsOf(&host).ModelWanted(),
				L"negative control: camera_model must default ON in live CameraExtension");
			Assert::IsTrue(extPtr->CameraSettingsOf(&host).use.dejudder,
				L"negative control: raw camera_use_dejudder field must stay true");

			Assert::IsFalse(Vpv::MotionHost::CameraUseDejudderEnabled(&host),
				L"Entry #40 Must-Fix 1: MotionHost::CameraUseDejudderEnabled must return false");

			VpMotion::DejudderCameraState bindings;
			bindings.config.enabled = true; // seed true to prove SyncDejudderCameraSettings forces it off
			Vpv::MotionHost::SyncDejudderCameraSettings(bindings, &host, false);
			Assert::IsFalse(bindings.config.enabled,
				L"Entry #40 Must-Fix 1: SyncDejudderCameraSettings must force bindings.config.enabled false");
		}

		// 10. Entry #40 Must-Fix 2: Unknown U7 scene verdict fails closed (Silent + visible status + counters)
		//     instead of being treated as "no cut, no fade".
		BEGIN_TEST_METHOD_ATTRIBUTE(Entry40_MustFix2_UnknownSceneVerdictFailClosedAndCounters)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Entry40_MustFix2_UnknownSceneVerdictFailClosedAndCounters)
		{
			const VpSceneCamera::PairInput defaultIn{};
			Assert::IsFalse(defaultIn.u7Known,
				L"Entry #40 Must-Fix 2: default-constructed PairInput must have u7Known == false");

			Assert::IsTrue(VpSceneCamera::PrecompileAllSceneCameraShaders(),
				L"CPU HLSL precompile for SceneCameraEngine");
			VpSceneCamera::SceneCameraEngine engine(nullptr);

			MotionAhead::Flow validFlow;
			validFlow.halfW = VpSceneCamera::kHalfWidth;
			validFlow.halfH = VpSceneCamera::kHalfHeight;
			validFlow.gridW = VpSceneCamera::kNvofCols;
			validFlow.gridH = VpSceneCamera::kNvofRows;
			validFlow.forward.assign(static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 2u, int16_t(32));
			validFlow.backward.assign(static_cast<size_t>(VpSceneCamera::kNvofCellCount) * 2u, int16_t(-32));
			const size_t halfBytes = static_cast<size_t>(VpSceneCamera::kHalfWidth) * static_cast<size_t>(VpSceneCamera::kHalfHeight);
			validFlow.lumaFrom = std::make_shared<const std::vector<uint8_t>>(halfBytes, uint8_t(64));
			validFlow.lumaTo = std::make_shared<const std::vector<uint8_t>>(halfBytes, uint8_t(96));

			auto makeBase = [&validFlow](uint64_t fromSeq, uint64_t toSeq) {
				VpSceneCamera::PairInput in{};
				in.fromSeq = fromSeq;
				in.toSeq = toSeq;
				in.streamEra = 1;
				in.outerWidth = 1920;
				in.outerHeight = 1080;
				in.searchWidth = 1920;
				in.searchHeight = 1080;
				in.filmRateHz = 24.0;
				in.opticalFlowEnabled = true;
				in.flow = &validFlow;
				return in;
			};

			VpSceneCamera::PairInput unknownIn = makeBase(1, 2);
			unknownIn.u7Known = false;
			unknownIn.u7Cut = false;
			unknownIn.u7Fade = false;
			Assert::IsTrue(engine.PrepareForPair(unknownIn) == VpSceneCamera::PrepareResult::Silent,
				L"unknown U7 verdict must stay Silent");
			Assert::AreEqual(std::string("none: scene verdict unknown"), engine.StatusText(),
				L"status must explicitly report 'none: scene verdict unknown' (never 'waiting')");
			Assert::AreEqual<uint64_t>(1u, engine.UnknownSceneVerdictCount());
			Assert::AreEqual<uint64_t>(1u, engine.GetSilentReasonCounts().unknownSceneVerdict);

			// Negative control 1: known cut reports cut reason without bumping unknown counter.
			VpSceneCamera::PairInput cutIn = makeBase(2, 3);
			cutIn.u7Known = true;
			cutIn.u7Cut = true;
			Assert::IsTrue(engine.PrepareForPair(cutIn) == VpSceneCamera::PrepareResult::Silent);
			Assert::AreEqual(std::string("none: waiting after a cut"), engine.StatusText());
			Assert::AreEqual<uint64_t>(1u, engine.GetSilentReasonCounts().cut);
			Assert::AreEqual<uint64_t>(1u, engine.UnknownSceneVerdictCount());

			// Negative control 2: known fade reports fade reason without bumping unknown counter.
			VpSceneCamera::PairInput fadeIn = makeBase(3, 4);
			fadeIn.u7Known = true;
			fadeIn.u7Fade = true;
			Assert::IsTrue(engine.PrepareForPair(fadeIn) == VpSceneCamera::PrepareResult::Silent);
			Assert::AreEqual(std::string("none: off during a fade"), engine.StatusText());
			Assert::AreEqual<uint64_t>(1u, engine.GetSilentReasonCounts().fade);
			Assert::AreEqual<uint64_t>(1u, engine.UnknownSceneVerdictCount());
		}

		// 11. Entry #40 Should-Fix 4: Disk pl_cache ("VPVSCAM1") round-trip load and corruption/empty guards.
		BEGIN_TEST_METHOD_ATTRIBUTE(Entry40_ShouldFix4_DiskPlCacheRoundTripAndCorruptionGuards)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Entry40_ShouldFix4_DiskPlCacheRoundTripAndCorruptionGuards)
		{
			struct CacheRewarmGuard
			{
				~CacheRewarmGuard() { (void)VpSceneCamera::PrecompileAllSceneCameraShaders(); }
			} rewarmGuard;

			auto makePlCache = []() -> pl_cache {
				pl_cache_params cp = pl_cache_default_params;
				cp.max_object_size = 64u * 1024u * 1024u;
				cp.max_total_size = 256u * 1024u * 1024u;
				return pl_cache_create(&cp);
			};
			struct PlCacheGuard
			{
				pl_cache c = nullptr;
				~PlCacheGuard() { if (c) pl_cache_destroy(&c); }
			};

			Assert::IsTrue(VpSceneCamera::PrecompileAllSceneCameraShaders());
			const uint64_t cacheKey = VpSceneCamera::SceneCameraShaderCacheKey();
			Assert::AreNotEqual<uint64_t>(0ull, cacheKey, L"cache key must be non-zero");

			std::vector<uint8_t> blob;
			Assert::IsTrue(VpSceneCamera::SerializeSceneCameraShadersToPlCacheBlob(blob),
				L"SerializeSceneCameraShadersToPlCacheBlob must succeed after precompile");
			Assert::IsFalse(blob.empty());

			// Negative control 1: empty pl_cache has no shaders and refuses load.
			PlCacheGuard emptyCache{ makePlCache() };
			Assert::IsNotNull(emptyCache.c);
			Assert::IsFalse(VpSceneCamera::HasSceneCameraShadersInPlCache(emptyCache.c));
			VpSceneCamera::ResetSceneCameraShaderCacheForTest();
			Assert::IsFalse(VpSceneCamera::AreSceneCameraShadersReady());
			Assert::IsFalse(VpSceneCamera::TryLoadSceneCameraShadersFromPlCache(emptyCache.c));
			Assert::IsFalse(VpSceneCamera::AreSceneCameraShadersReady());

			// Valid pl_cache round-trip: loads all 37 shaders directly without D3DCompile.
			PlCacheGuard goodCache{ makePlCache() };
			Assert::IsNotNull(goodCache.c);
			Assert::IsTrue(pl_cache_load(goodCache.c, blob.data(), blob.size()) > 0,
				L"pl_cache_load must import serialized VPVSCAM1 bundle");
			Assert::IsTrue(VpSceneCamera::HasSceneCameraShadersInPlCache(goodCache.c));
			Assert::IsTrue(VpSceneCamera::TryLoadSceneCameraShadersFromPlCache(goodCache.c));
			Assert::IsTrue(VpSceneCamera::AreSceneCameraShadersReady(),
				L"TryLoadSceneCameraShadersFromPlCache must mark shader cache ready");

			// Negative control 2 (M-01): flipping 1 byte inside the VPVSCAM1 payload MUST fail BOTH
			// HasSceneCameraShadersInPlCache and TryLoadSceneCameraShadersFromPlCache.
			struct ExtractCtx { uint64_t targetKey; std::vector<uint8_t> raw; } extract{ cacheKey, {} };
			pl_cache_iterate(goodCache.c, [](void* priv, pl_cache_obj obj) {
				ExtractCtx* ctx = static_cast<ExtractCtx*>(priv);
				if (ctx->raw.empty() && obj.key == ctx->targetKey && obj.data && obj.size > 0)
				{
					const uint8_t* bytes = static_cast<const uint8_t*>(obj.data);
					ctx->raw.assign(bytes, bytes + obj.size);
				}
			}, &extract);
			Assert::IsTrue(extract.raw.size() > 180u, L"extracted VPVSCAM1 object must include header, table, and payload");

			auto verifyCorruptRejected = [&](const char* caseLabel, const std::vector<uint8_t>& badRaw, const char* expectedErrSubstr = nullptr) {
				PlCacheGuard badCache{ makePlCache() };
				Assert::IsNotNull(badCache.c);
				pl_cache_obj badObj{};
				badObj.key = cacheKey;
				badObj.data = badRaw.data();
				badObj.size = badRaw.size();
				badObj.free = nullptr;
				Assert::IsTrue(pl_cache_try_set(badCache.c, &badObj),
					Step5CpuToWide(std::string(caseLabel) + ": pl_cache_try_set must insert test object").c_str());

				VpSceneCamera::ResetSceneCameraShaderCacheForTest();
				Assert::IsFalse(VpSceneCamera::AreSceneCameraShadersReady());
				// M-01: HasSceneCameraShadersInPlCache MUST run the full validator so corrupt entries never block self-healing.
				Assert::IsFalse(VpSceneCamera::HasSceneCameraShadersInPlCache(badCache.c),
					Step5CpuToWide(std::string(caseLabel) + ": HasSceneCameraShadersInPlCache must return false").c_str());
				std::string loadErr;
				Assert::IsFalse(VpSceneCamera::TryLoadSceneCameraShadersFromPlCache(badCache.c, &loadErr),
					Step5CpuToWide(std::string(caseLabel) + ": TryLoadSceneCameraShadersFromPlCache must return false").c_str());
				Assert::IsFalse(loadErr.empty(),
					Step5CpuToWide(std::string(caseLabel) + ": corruption refusal must report non-empty error string").c_str());
				if (expectedErrSubstr)
				{
					Assert::IsTrue(loadErr.find(expectedErrSubstr) != std::string::npos,
						Step5CpuToWide(std::string(caseLabel) + ": unexpected error '" + loadErr + "'").c_str());
				}
				Assert::IsFalse(VpSceneCamera::AreSceneCameraShadersReady(),
					Step5CpuToWide(std::string(caseLabel) + ": corrupt load must leave cache unready").c_str());
			};

			// 2a. Corrupt payload checksum (valid 8-byte "VPVSCAM1" magic + header, flipped payload byte).
			{
				std::vector<uint8_t> badChecksum = extract.raw;
				badChecksum[badChecksum.size() - 1u] ^= 0x5Au;
				verifyCorruptRejected("corrupt checksum", badChecksum, "checksum");
			}

			// 2b. Wrong HLSL source hash (valid magic/version/count + valid recomputed checksum, wrong hlslHash).
			{
				std::vector<uint8_t> badHlsl = extract.raw;
				const uint64_t origHash = Step5CpuReadU64LE(badHlsl.data() + 16u);
				Step5CpuWriteU64LE(badHlsl.data() + 16u, origHash ^ 0x1ULL);
				verifyCorruptRejected("wrong HLSL hash", badHlsl, "HLSL");
			}

			// 2c. Zero-length DXBC entry (valid magic/version/count/HLSL hash + exact table sum + valid checksum).
			{
				std::vector<uint8_t> zeroEntry = extract.raw;
				const uint32_t firstLen = Step5CpuReadU32LE(zeroEntry.data() + 32u);
				Assert::IsTrue(firstLen > 0u && zeroEntry.size() > 32u + 37u * 4u + firstLen);
				Step5CpuWriteU32LE(zeroEntry.data() + 32u, 0u);
				zeroEntry.resize(zeroEntry.size() - firstLen);
				const uint64_t newFnv = Step5CpuFnv1a64(zeroEntry.data() + 32u, zeroEntry.size() - 32u);
				Step5CpuWriteU64LE(zeroEntry.data() + 24u, newFnv);
				verifyCorruptRejected("zero-length DXBC entry", zeroEntry, "zero-length");
			}

			// 2d. Truncated header (valid 8-byte "VPVSCAM1" magic, only 32 bytes < 32 + 37*4).
			{
				std::vector<uint8_t> truncated(extract.raw.begin(), extract.raw.begin() + 32u);
				verifyCorruptRejected("truncated header", truncated, "truncated");
			}

			// 2e. Bad version (version = 2) and bad count (count = 36) with valid magic.
			{
				std::vector<uint8_t> badVersion = extract.raw;
				Step5CpuWriteU32LE(badVersion.data() + 8u, 2u);
				verifyCorruptRejected("bad version", badVersion, "magic/version/count");

				std::vector<uint8_t> badCount = extract.raw;
				Step5CpuWriteU32LE(badCount.data() + 12u, 36u);
				verifyCorruptRejected("bad shader count", badCount, "magic/version/count");
			}

			// 2f (M-18). Oversized object (> 64 MB cap) must be rejected BEFORE copying payload into memory.
			{
				constexpr size_t kOversizedBytes = 64u * 1024u * 1024u + 64u;
				pl_cache_params bigParams = pl_cache_default_params;
				bigParams.max_object_size = kOversizedBytes + 1024u;
				bigParams.max_total_size = kOversizedBytes * 2u;
				PlCacheGuard bigCache{ pl_cache_create(&bigParams) };
				Assert::IsNotNull(bigCache.c);
				std::vector<uint8_t> hugeBuf(kOversizedBytes, 0u);
				std::memcpy(hugeBuf.data(), extract.raw.data(), 32u);
				pl_cache_obj hugeObj{};
				hugeObj.key = cacheKey;
				hugeObj.data = hugeBuf.data();
				hugeObj.size = hugeBuf.size();
				hugeObj.free = nullptr;
				Assert::IsTrue(pl_cache_try_set(bigCache.c, &hugeObj),
					L"M-18: pl_cache_try_set must accept oversized test object when cache cap is raised");
				std::vector<uint8_t>().swap(hugeBuf); // drop test buffer immediately

				VpSceneCamera::ResetSceneCameraShaderCacheForTest();
				Assert::IsFalse(VpSceneCamera::HasSceneCameraShadersInPlCache(bigCache.c),
					L"M-18: HasSceneCameraShadersInPlCache must reject > 64 MB VPVSCAM1 object");
				std::string sizeErr;
				Assert::IsFalse(VpSceneCamera::TryLoadSceneCameraShadersFromPlCache(bigCache.c, &sizeErr),
					L"M-18: TryLoadSceneCameraShadersFromPlCache must reject > 64 MB VPVSCAM1 object");
				Assert::IsTrue(sizeErr.find("cap") != std::string::npos,
					Step5CpuToWide("M-18: oversized error must name size cap, got: " + sizeErr).c_str());
				Assert::IsFalse(VpSceneCamera::AreSceneCameraShadersReady());
			}
		}

		// 12. Entry #40 Should-Fix 5 + M-20 + M-21: Pair Identity.picture tri-state resolution & derived half-block (8 px) hysteresis.
		BEGIN_TEST_METHOD_ATTRIBUTE(Entry40_ShouldFix5_PairPictureAreaAndHalfBlockHysteresis)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Entry40_ShouldFix5_PairPictureAreaAndHalfBlockHysteresis)
		{
			Assert::AreEqual(VpSceneCamera::kBlockSizePx / 2, VpSceneCamera::kCropHysteresisPx,
				L"hysteresis must be derived as half a 16-px block");
			Assert::AreEqual(8, VpSceneCamera::kCropHysteresisPx);

			const int rA[4] = { 0, 128, 1920, 952 };
			const int rB[4] = { 16, 132, 1904, 948 };
			const int rFb[4] = { 0, 200, 1920, 880 };
			const int rDisjoint[4] = { 0, 960, 1920, 1080 };
			const int rOob[4] = { 2000, 1200, 2400, 1400 };
			int out[4] = {};

			// Both A & B valid matching raster -> exact intersection, ignoring different fallback.
			Assert::IsTrue(VpSceneCamera::ResolvePairPictureRectStatus(
				true, rA, 1920, 1080, true, rB, 1920, 1080, 1920, 1080, true, rFb, out) == VpSceneCamera::PairPictureStatus::Known);
			Assert::IsTrue(out[0] == 16 && out[1] == 132 && out[2] == 1904 && out[3] == 948);

			// M-20: Disjoint A & B -> MUST return EmptyDisjoint (false / {0,0,0,0}) EVEN when a valid fallback is supplied!
			Assert::IsTrue(VpSceneCamera::ResolvePairPictureRectStatus(
				true, rA, 1920, 1080, true, rDisjoint, 1920, 1080, 1920, 1080, true, rFb, out) == VpSceneCamera::PairPictureStatus::EmptyDisjoint,
				L"M-20: disjoint A & B must return EmptyDisjoint even with valid fallback");
			Assert::IsTrue(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0);
			Assert::IsFalse(VpSceneCamera::ResolvePairPictureRect(
				true, rA, 1920, 1080, true, rDisjoint, 1920, 1080, 1920, 1080, true, rFb, out),
				L"M-20: ResolvePairPictureRect must return false on disjoint A & B even with valid fallback");
			Assert::IsTrue(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0);
			Assert::IsTrue(VpSceneCamera::ResolvePairPictureRectStatus(
				true, rA, 1920, 1080, true, rDisjoint, 1920, 1080, 1920, 1080, false, nullptr, out) == VpSceneCamera::PairPictureStatus::EmptyDisjoint);
			Assert::IsTrue(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0);

			// M-20: Out-of-bounds-empty rect (valid non-empty coordinates completely outside raster) -> EmptyDisjoint!
			Assert::IsTrue(VpSceneCamera::ResolvePairPictureRectStatus(
				true, rOob, 1920, 1080, false, nullptr, 0, 0, 1920, 1080, true, rFb, out) == VpSceneCamera::PairPictureStatus::EmptyDisjoint,
				L"M-20: out-of-bounds-empty A rect must return EmptyDisjoint (never widen to fallback)");
			Assert::IsTrue(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0);
			Assert::IsTrue(VpSceneCamera::ResolvePairPictureRectStatus(
				false, nullptr, 0, 0, false, nullptr, 0, 0, 1920, 1080, true, rOob, out) == VpSceneCamera::PairPictureStatus::EmptyDisjoint,
				L"M-20: out-of-bounds-empty fallback rect must return EmptyDisjoint");
			Assert::IsTrue(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0);

			// Only A valid / only B valid -> uses known frame's rect.
			Assert::IsTrue(VpSceneCamera::ResolvePairPictureRect(
				true, rA, 1920, 1080, false, nullptr, 0, 0, 1920, 1080, true, rFb, out));
			Assert::IsTrue(out[0] == rA[0] && out[1] == rA[1] && out[2] == rA[2] && out[3] == rA[3]);
			Assert::IsTrue(VpSceneCamera::ResolvePairPictureRect(
				false, nullptr, 0, 0, true, rB, 1920, 1080, 1920, 1080, true, rFb, out));
			Assert::IsTrue(out[0] == rB[0] && out[1] == rB[1] && out[2] == rB[2] && out[3] == rB[3]);

			// Mismatched raster dimensions on A -> ignored; uses B.
			Assert::IsTrue(VpSceneCamera::ResolvePairPictureRect(
				true, rA, 1280, 720, true, rB, 1920, 1080, 1920, 1080, true, rFb, out));
			Assert::IsTrue(out[0] == rB[0] && out[1] == rB[1] && out[2] == rB[2] && out[3] == rB[3]);

			// Neither valid -> uses fallback if valid, else Unknown / {0,0,0,0}.
			Assert::IsTrue(VpSceneCamera::ResolvePairPictureRectStatus(
				false, nullptr, 0, 0, false, nullptr, 0, 0, 1920, 1080, true, rFb, out) == VpSceneCamera::PairPictureStatus::Known);
			Assert::IsTrue(out[0] == rFb[0] && out[1] == rFb[1] && out[2] == rFb[2] && out[3] == rFb[3]);
			Assert::IsTrue(VpSceneCamera::ResolvePairPictureRectStatus(
				false, nullptr, 0, 0, false, nullptr, 0, 0, 1920, 1080, false, nullptr, out) == VpSceneCamera::PairPictureStatus::Unknown);
			Assert::IsTrue(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0);

			// M-21: Initial Unknown before first commit still commits full 1920x1080.
			{
				VpSceneCamera::CropHysteresisState hsInit{};
				bool initCleared = true;
				const int zeroRect[4] = { 0, 0, 0, 0 };
				Assert::IsTrue(VpSceneCamera::UpdateCropWithHysteresis(
					hsInit, zeroRect, VpSceneCamera::PairPictureStatus::Unknown, initCleared),
					L"M-21: initial Unknown before first commit must commit full 1920x1080");
				Assert::IsFalse(initCleared);
				Assert::IsTrue(hsInit.hasCommitted);
				Assert::IsTrue(hsInit.committedPx[0] == 0 && hsInit.committedPx[1] == 0 &&
					hsInit.committedPx[2] == 1920 && hsInit.committedPx[3] == 1080);
				Assert::IsFalse(hsInit.activeRect.cropped);
			}

			// UpdateCropWithHysteresis: initial commit + ±1/±4/±8 px dead-band + M-20 EmptyDisjoint + M-21 transient Unknown + >8 px negative control.
			VpSceneCamera::CropHysteresisState hs{};
			bool cleared = true;
			const int baseCrop[4] = { 0, 128, 1920, 952 };
			Assert::IsTrue(VpSceneCamera::UpdateCropWithHysteresis(hs, baseCrop, VpSceneCamera::PairPictureStatus::Known, cleared));
			Assert::IsFalse(cleared, L"first commit must not report cleared history");
			Assert::IsTrue(hs.activeRect.x0 == 0 && hs.activeRect.y0 == 8 && hs.activeRect.x1 == 120 && hs.activeRect.y1 == 59);

			// M-20: EmptyDisjoint and out-of-bounds-empty Known rect MUST return false (never widen to full frame).
			{
				const int zeroRect[4] = { 0, 0, 0, 0 };
				cleared = true;
				Assert::IsFalse(VpSceneCamera::UpdateCropWithHysteresis(
					hs, zeroRect, VpSceneCamera::PairPictureStatus::EmptyDisjoint, cleared),
					L"M-20: EmptyDisjoint must return false (silent/clear, never widen to full frame)");
				Assert::IsFalse(cleared);
				Assert::AreEqual(128, hs.committedPx[1], L"M-20: EmptyDisjoint must not overwrite committedPx to full frame");

				cleared = true;
				Assert::IsFalse(VpSceneCamera::UpdateCropWithHysteresis(
					hs, rOob, VpSceneCamera::PairPictureStatus::Known, cleared),
					L"M-20: out-of-bounds-empty Known rect must return false (never widen to full frame)");
				Assert::IsFalse(cleared);
				Assert::AreEqual(128, hs.committedPx[1]);
			}

			// M-21: Transient Unknown while letterbox is ALREADY committed MUST preserve committed letterbox!
			{
				const int zeroRect[4] = { 0, 0, 0, 0 };
				cleared = true;
				Assert::IsTrue(VpSceneCamera::UpdateCropWithHysteresis(
					hs, zeroRect, VpSceneCamera::PairPictureStatus::Unknown, cleared),
					L"M-21: transient Unknown must succeed while preserving committed letterbox");
				Assert::IsFalse(cleared, L"M-21: transient Unknown must NOT clear temporal history");
				Assert::AreEqual(0, hs.committedPx[0]);
				Assert::AreEqual(128, hs.committedPx[1], L"M-21: committed top letterbox edge must be preserved");
				Assert::AreEqual(1920, hs.committedPx[2]);
				Assert::AreEqual(952, hs.committedPx[3], L"M-21: committed bottom letterbox edge must be preserved");
				Assert::AreEqual(8, hs.activeRect.y0);
				Assert::AreEqual(59, hs.activeRect.y1);
			}

			for (int top : { 129, 130, 127, 136, 120 })
			{
				const int jitter[4] = { 0, top, 1920, 952 };
				cleared = true;
				Assert::IsTrue(VpSceneCamera::UpdateCropWithHysteresis(hs, jitter, cleared));
				Assert::IsFalse(cleared, (L"jitter top=" + std::to_wstring(top) + L" within ±8 px must NOT clear history").c_str());
				Assert::AreEqual(128, hs.committedPx[1]);
				Assert::AreEqual(8, hs.activeRect.y0);
			}

			// Negative control: genuine shift > 8 px MUST commit and clear history.
			const int shift9[4] = { 0, 137, 1920, 952 };
			Assert::IsTrue(VpSceneCamera::UpdateCropWithHysteresis(hs, shift9, cleared));
			Assert::IsTrue(cleared, L"9 px shift (> 8 px half-block) must clear history");
			Assert::AreEqual(9, hs.activeRect.y0);

			const int openGate[4] = { 0, 0, 1920, 1080 };
			Assert::IsTrue(VpSceneCamera::UpdateCropWithHysteresis(hs, openGate, cleared));
			Assert::IsTrue(cleared, L"aspect-ratio open to full frame must clear history");
			Assert::AreEqual(0, hs.activeRect.y0);

			// Empty {0,0,0,0} (Unknown) after full {0,0,1920,1080} preserves committed full frame and must NOT clear history.
			const int emptyRect[4] = { 0, 0, 0, 0 };
			Assert::IsTrue(VpSceneCamera::UpdateCropWithHysteresis(hs, emptyRect, cleared));
			Assert::IsFalse(cleared, L"Unknown after full frame preserves committed full frame without clearing history");
			Assert::IsTrue(VpSceneCamera::UpdateCropWithHysteresis(hs, openGate, cleared));
			Assert::IsFalse(cleared, L"full frame after Unknown preserves committed full frame without clearing history");
		}

		// 13. Entry #40 Should-Fix 6: stored fast_objects: on is treated as OFF at runtime while
		//     remaining valid and preserved untouched in the config file; invalid value still reports InvalidChoice.
		BEGIN_TEST_METHOD_ATTRIBUTE(Entry40_ShouldFix6_FastObjectsLockedOffAtRuntimeFilePreserved)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Entry40_ShouldFix6_FastObjectsLockedOffAtRuntimeFilePreserved)
		{
			struct InvalidChoiceGuard
			{
				InvalidChoiceGuard() { InvalidChoice::ResetSessionForTests(); }
				~InvalidChoiceGuard() { InvalidChoice::ResetSessionForTests(); }
			} icGuard;

			const std::string vpvOn = "[vpv]\npipeline_original_pathway: off\n[vprenderer.Default]\nfast_objects: on\n";
			Step5CpuTempCfgFile cfgOn(vpvOn);
			const ConfigFile rawOn = cfgOn.LoadOrFail();
			ConfigFile cleanedOn;
			std::vector<Vpv::Schema::RuntimeConfigIssue> issuesOn;
			Assert::IsTrue(Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(rawOn, cleanedOn, issuesOn),
				L"stored fast_objects: on must be accepted with zero hard errors");
			for (const Vpv::Schema::RuntimeConfigIssue& issue : issuesOn)
				Assert::IsTrue(issue.isWarningOnly, L"stored fast_objects: on must emit no hard errors");
			std::string keptValue;
			Assert::IsTrue(cleanedOn.TryGetString("vprenderer.Default", "fast_objects", keptValue));
			Assert::AreEqual(std::string("on"), keptValue,
				L"stored fast_objects: on must be preserved untouched in config");

			VpvRenderer::Fields fieldsOn;
			VpvRendererSettings::ReadProfile(rawOn, "vprenderer.Default", "Default", false, fieldsOn);
			Assert::IsFalse(fieldsOn.fastObjects,
				L"Entry #40 Should-Fix 6: stored fast_objects: on must read false at runtime");
			(void)VpvRendererSettings::PostLoad(fieldsOn, false, nullptr);
			Assert::IsFalse(fieldsOn.fastObjects,
				L"Entry #40 Should-Fix 6: PostLoad must keep fastObjects == false");
			Assert::IsTrue(InvalidChoice::SessionText().empty(),
				L"valid stored 'on' must NOT trigger InvalidChoice");

			// Negative control: invalid value still reports InvalidChoice and keeps fastObjects false.
			const std::string vpvBad = "[vpv]\npipeline_original_pathway: off\n[vprenderer.Default]\nfast_objects: invalid_val\n";
			Step5CpuTempCfgFile cfgBad(vpvBad);
			const ConfigFile rawBad = cfgBad.LoadOrFail();
			VpvRenderer::Fields fieldsBad;
			VpvRendererSettings::ReadProfile(rawBad, "vprenderer.Default", "Default", false, fieldsBad);
			Assert::IsFalse(fieldsBad.fastObjects);
			const std::string notice = InvalidChoice::SessionText();
			Assert::IsTrue(notice.find("fast_objects") != std::string::npos && notice.find("invalid_val") != std::string::npos,
				L"negative control: invalid fast_objects value must report InvalidChoice");
		}

		// 14. M-07: Inward rounding when halving a 4K active-picture rect to 1080p (never expands into black bars).
		BEGIN_TEST_METHOD_ATTRIBUTE(M07_HalvePictureRectInwardAndDegenerateCases)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M07_HalvePictureRectInwardAndDegenerateCases)
		{
			int inner[4] = { -1, -1, -1, -1 };

			// Even 4K letterbox rect -> exact half.
			const int even4k[4] = { 0, 276, 3840, 1884 };
			Assert::IsTrue(VpSceneCamera::HalvePictureRectInward(even4k, inner));
			Assert::AreEqual(0, inner[0]);
			Assert::AreEqual(138, inner[1]);
			Assert::AreEqual(1920, inner[2]);
			Assert::AreEqual(942, inner[3]);

			// Odd 4K letterbox rect -> strictly inward (ceil left/top, floor right/bottom).
			const int odd4k[4] = { 1, 277, 3839, 1883 };
			Assert::IsTrue(VpSceneCamera::HalvePictureRectInward(odd4k, inner));
			Assert::AreEqual(1, inner[0], L"ceil(1/2) == 1");
			Assert::AreEqual(139, inner[1], L"ceil(277/2) == 139 (never expands into top bar)");
			Assert::AreEqual(1919, inner[2], L"floor(3839/2) == 1919 (never expands into right bar)");
			Assert::AreEqual(941, inner[3], L"floor(1883/2) == 941 (never expands into bottom bar)");
			Assert::IsTrue(inner[0] * 2 >= odd4k[0] && inner[1] * 2 >= odd4k[1] &&
				inner[2] * 2 <= odd4k[2] && inner[3] * 2 <= odd4k[3],
				L"doubled inner rect must stay wholly inside outer 4K rect");

			// Degenerate 1 px odd rect {1, 1, 2, 2} -> returns false and zeroes inner.
			const int deg1[4] = { 1, 1, 2, 2 };
			inner[0] = inner[1] = inner[2] = inner[3] = 77;
			Assert::IsFalse(VpSceneCamera::HalvePictureRectInward(deg1, inner),
				L"1 px odd rect halves inward to empty [1,1) -> must return false");
			Assert::IsTrue(inner[0] == 0 && inner[1] == 0 && inner[2] == 0 && inner[3] == 0);

			// Degenerate 2 px odd-aligned rect {1, 1, 3, 3} -> ceil(1)=1, floor(3)=1 -> empty -> false.
			const int deg2[4] = { 1, 1, 3, 3 };
			Assert::IsFalse(VpSceneCamera::HalvePictureRectInward(deg2, inner));
			Assert::IsTrue(inner[0] == 0 && inner[1] == 0 && inner[2] == 0 && inner[3] == 0);

			// Inverted / null inputs -> false and zeroed.
			const int inverted[4] = { 100, 100, 100, 200 };
			Assert::IsFalse(VpSceneCamera::HalvePictureRectInward(inverted, inner));
			Assert::IsFalse(VpSceneCamera::HalvePictureRectInward(nullptr, inner));
			Assert::IsFalse(VpSceneCamera::HalvePictureRectInward(even4k, nullptr));
		}

		// 15. M-10 + BH3-3: Per-job prebuild in-flight tokens prevent a cancelled older job from clearing a
		//     newer job's state, AND ReleasePrebuiltSceneCameraDeviceResources must NOT clear active RAII
		//     in-flight tokens prematurely while Job 1 is still unwinding (only each job's token release does).
		BEGIN_TEST_METHOD_ATTRIBUTE(M10_PerJobPrebuildInFlightTokensPreventStaleCancelClear)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M10_PerJobPrebuildInFlightTokensPreventStaleCancelClear)
		{
			// Non-null sentinel key (never dereferenced by the token registry map).
			ID3D11Device* const fakeDev = reinterpret_cast<ID3D11Device*>(static_cast<uintptr_t>(0x12345678u));
			struct ScopedTokenCleanup
			{
				ID3D11Device* d = nullptr;
				std::vector<uint64_t> tokens;
				explicit ScopedTokenCleanup(ID3D11Device* dev) : d(dev) {}
				~ScopedTokenCleanup()
				{
					for (uint64_t tok : tokens)
						VpSceneCamera::ReleaseSceneCameraPrebuildInFlightToken(d, tok);
					VpSceneCamera::ReleasePrebuiltSceneCameraDeviceResources(d);
				}
			} cleanup(fakeDev);

			// Null device negative control.
			Assert::AreEqual<uint64_t>(0u, VpSceneCamera::AcquireSceneCameraPrebuildInFlightToken(nullptr));
			Assert::IsFalse(VpSceneCamera::IsSceneCameraPrebuildInFlight(nullptr));

			Assert::IsFalse(VpSceneCamera::IsSceneCameraPrebuildInFlight(fakeDev));
			const uint64_t t1 = VpSceneCamera::AcquireSceneCameraPrebuildInFlightToken(fakeDev);
			cleanup.tokens.push_back(t1);
			Assert::AreNotEqual<uint64_t>(0u, t1, L"M-10: Job 1 token must be non-zero");
			Assert::IsTrue(VpSceneCamera::IsSceneCameraPrebuildInFlight(fakeDev),
				L"M-10: device must report in-flight after Job 1 acquires t1");

			// BH3-3: camera off -> on calls ReleasePrebuiltSceneCameraDeviceResources(device) (or nullptr on global
			// teardown) to drop any staged bundle, but MUST NOT erase active RAII externalInFlightTokens while Job 1
			// is still unwinding!
			VpSceneCamera::ReleasePrebuiltSceneCameraDeviceResources(fakeDev);
			Assert::IsTrue(VpSceneCamera::IsSceneCameraPrebuildInFlight(fakeDev),
				L"BH3-3: ReleasePrebuiltSceneCameraDeviceResources(dev) must keep active RAII token t1 in-flight");
			VpSceneCamera::ReleasePrebuiltSceneCameraDeviceResources(nullptr);
			Assert::IsTrue(VpSceneCamera::IsSceneCameraPrebuildInFlight(fakeDev),
				L"BH3-3: ReleasePrebuiltSceneCameraDeviceResources(nullptr) must keep active RAII token t1 in-flight");

			// Job 2 acquires t2 while Job 1 is still unwinding.
			const uint64_t t2 = VpSceneCamera::AcquireSceneCameraPrebuildInFlightToken(fakeDev);
			cleanup.tokens.push_back(t2);
			Assert::AreNotEqual<uint64_t>(0u, t2);
			Assert::AreNotEqual<uint64_t>(t1, t2, L"M-10: Job 2 must receive a distinct token");
			Assert::IsTrue(VpSceneCamera::IsSceneCameraPrebuildInFlight(fakeDev));

			// Stale Job 1 exits and releases t1 -> MUST NOT clear Job 2's in-flight state!
			VpSceneCamera::ReleaseSceneCameraPrebuildInFlightToken(fakeDev, t1);
			Assert::IsTrue(VpSceneCamera::IsSceneCameraPrebuildInFlight(fakeDev),
				L"M-10: releasing stale token t1 must NOT clear Job 2's active in-flight token t2");

			// Overlapping concurrent Job 3 token t3: releasing t2 keeps t3 alive; releasing t3 clears in-flight.
			const uint64_t t3 = VpSceneCamera::AcquireSceneCameraPrebuildInFlightToken(fakeDev);
			cleanup.tokens.push_back(t3);
			Assert::AreNotEqual<uint64_t>(0u, t3);
			Assert::AreNotEqual<uint64_t>(t2, t3);
			Assert::AreNotEqual<uint64_t>(t1, t3);
			VpSceneCamera::ReleaseSceneCameraPrebuildInFlightToken(fakeDev, t2);
			Assert::IsTrue(VpSceneCamera::IsSceneCameraPrebuildInFlight(fakeDev),
				L"M-10: releasing t2 while t3 is active must keep in-flight true");
			VpSceneCamera::ReleaseSceneCameraPrebuildInFlightToken(fakeDev, t3);
			Assert::IsFalse(VpSceneCamera::IsSceneCameraPrebuildInFlight(fakeDev),
				L"M-10: releasing final token t3 must clear in-flight to false");

			// Re-releasing stale token t1 is a safe no-op.
			VpSceneCamera::ReleaseSceneCameraPrebuildInFlightToken(fakeDev, t1);
			Assert::IsFalse(VpSceneCamera::IsSceneCameraPrebuildInFlight(fakeDev));
		}

		// 16. M-14 + M-22: Real FrameAnalysis::Store host-seam ResolveHostPairPictureArea & pictureFromFallback filtering.
		BEGIN_TEST_METHOD_ATTRIBUTE(M14_M22_ResolveHostPairPictureAreaStoreAndFallbackFlag)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M14_M22_ResolveHostPairPictureAreaStoreAndFallbackFlag)
		{
			FrameAnalysis::Store store(16u);
			auto putIdentity = [&](uint64_t seq, int l, int t, int r, int b, bool fromFallback) {
				FrameAnalysis::Identity id{};
				id.seq = seq;
				id.width = 1920;
				id.height = 1080;
				id.picture = FrameAnalysis::Rect{ l, t, r, b };
				id.pictureFromFallback = fromFallback;
				Assert::AreNotEqual<uint64_t>(0u, store.Begin(id, FrameAnalysis::kIdentity));
			};

			// M-14: A and B carry real crops differing from dejudderPicture (full raster) -> exact A ∩ B, NOT fallback!
			putIdentity(10u, 0, 140, 1920, 940, false);
			putIdentity(11u, 16, 136, 1904, 944, false);
			const int dejudderPicture[4] = { 0, 0, 1920, 1080 };
			int out[4] = {};
			Assert::IsTrue(VpSceneCamera::ResolveHostPairPictureArea(
				store, 10u, 11u, 1920, 1080, true, dejudderPicture, out) == VpSceneCamera::PairPictureStatus::Known,
				L"M-14: real store A/B records must resolve Known");
			Assert::AreEqual(16, out[0]);
			Assert::AreEqual(140, out[1]);
			Assert::AreEqual(1904, out[2]);
			Assert::AreEqual(940, out[3]);

			// M-22: Frame C has full-raster fallback (pictureFromFallback = true) paired with letterbox A -> ignores C!
			putIdentity(12u, 0, 0, 1920, 1080, true);
			putIdentity(13u, 0, 0, 1920, 1080, true);
			Assert::IsTrue(VpSceneCamera::ResolveHostPairPictureArea(
				store, 10u, 12u, 1920, 1080, true, dejudderPicture, out) == VpSceneCamera::PairPictureStatus::Known,
				L"M-22: fallback-flagged frame C must be ignored so real crop A survives");
			Assert::AreEqual(0, out[0]);
			Assert::AreEqual(140, out[1]);
			Assert::AreEqual(1920, out[2]);
			Assert::AreEqual(940, out[3]);

			// M-22 + M-21: Both C and D have pictureFromFallback = true with hasFallback = false -> Unknown,
			// which preserves committed letterbox in UpdateCropWithHysteresis!
			const VpSceneCamera::PairPictureStatus bothFbStatus = VpSceneCamera::ResolveHostPairPictureArea(
				store, 12u, 13u, 1920, 1080, false, nullptr, out);
			Assert::IsTrue(bothFbStatus == VpSceneCamera::PairPictureStatus::Unknown,
				L"M-22: two pictureFromFallback=true records without host fallback must resolve Unknown");
			Assert::IsTrue(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0);

			VpSceneCamera::CropHysteresisState hs{};
			bool cleared = false;
			const int letterbox[4] = { 0, 140, 1920, 940 };
			Assert::IsTrue(VpSceneCamera::UpdateCropWithHysteresis(hs, letterbox, VpSceneCamera::PairPictureStatus::Known, cleared));
			Assert::IsTrue(VpSceneCamera::UpdateCropWithHysteresis(hs, out, bothFbStatus, cleared),
				L"M-21/M-22: transient Unknown from fallback-only frames must keep committed letterbox active");
			Assert::IsFalse(cleared, L"M-21/M-22: transient Unknown must NOT clear camera history");
			Assert::AreEqual(140, hs.committedPx[1]);
			Assert::AreEqual(940, hs.committedPx[3]);

			// Negative control: genuine full-frame records (pictureFromFallback = false) DO resolve Known full raster.
			putIdentity(14u, 0, 0, 1920, 1080, false);
			putIdentity(15u, 0, 0, 1920, 1080, false);
			Assert::IsTrue(VpSceneCamera::ResolveHostPairPictureArea(
				store, 14u, 15u, 1920, 1080, false, nullptr, out) == VpSceneCamera::PairPictureStatus::Known,
				L"negative control: genuine full-frame records (pictureFromFallback=false) must resolve Known");
			Assert::IsTrue(out[0] == 0 && out[1] == 0 && out[2] == 1920 && out[3] == 1080);

			// M-20 through real host seam: disjoint A/B records in store -> EmptyDisjoint even with host fallback!
			putIdentity(16u, 0, 140, 1920, 400, false);
			putIdentity(17u, 0, 600, 1920, 940, false);
			Assert::IsTrue(VpSceneCamera::ResolveHostPairPictureArea(
				store, 16u, 17u, 1920, 1080, true, dejudderPicture, out) == VpSceneCamera::PairPictureStatus::EmptyDisjoint,
				L"M-20: disjoint real store A/B records must resolve EmptyDisjoint even with full-frame fallback");
			Assert::IsTrue(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0);
		}

		// 17. M-25: ShaderCompileCounter::AdoptWorkerCache filters "VPVSCAM1" metadata bundle (0 compiles)
		//     while genuinely counting real non-marker shader objects (>= 1 compile).
		BEGIN_TEST_METHOD_ATTRIBUTE(M25_ShaderCompileCounterAdoptWorkerCacheIgnoresVpvScam1Marker)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M25_ShaderCompileCounterAdoptWorkerCacheIgnoresVpvScam1Marker)
		{
			Assert::IsTrue(VpSceneCamera::PrecompileAllSceneCameraShaders(),
				L"precondition: compile 37 scene camera shaders");
			std::vector<uint8_t> scamBlob;
			Assert::IsTrue(VpSceneCamera::SerializeSceneCameraShadersToPlCacheBlob(scamBlob) && !scamBlob.empty(),
				L"SerializeSceneCameraShadersToPlCacheBlob must produce a valid pl_cache blob");

			struct PlCacheGuard
			{
				pl_cache c = nullptr;
				~PlCacheGuard() { if (c) pl_cache_destroy(&c); }
			};
			auto makeCache = []() -> pl_cache {
				pl_cache_params cp = pl_cache_default_params;
				cp.max_object_size = 64u * 1024u * 1024u;
				cp.max_total_size = 256u * 1024u * 1024u;
				return pl_cache_create(&cp);
			};

			PlCacheGuard shared{ makeCache() };
			Assert::IsNotNull(shared.c);
			ShaderCompileCounter counter;
			const int adoptedScam = counter.AdoptWorkerCache(shared.c, scamBlob.data(), scamBlob.size());
			Assert::AreEqual(0, adoptedScam,
				L"M-25: AdoptWorkerCache must count VPVSCAM1 metadata bundle as 0 compiled shaders");
			Assert::AreEqual<uint64_t>(0u, static_cast<uint64_t>(counter.Snapshot().workerCompiles),
				L"M-25: workerCompiles must remain 0 after adopting VPVSCAM1 bundle");
			Assert::IsTrue(VpSceneCamera::HasSceneCameraShadersInPlCache(shared.c),
				L"M-25: VPVSCAM1 object must actually be present in shared pl_cache after AdoptWorkerCache");

			// Negative control: a real non-marker shader object in a worker blob MUST count as >= 1 worker compile.
			PlCacheGuard workerCache{ makeCache() };
			Assert::IsNotNull(workerCache.c);
			std::array<uint8_t, 64> fakeShader{};
			fakeShader[0] = 'D'; fakeShader[1] = 'X'; fakeShader[2] = 'B'; fakeShader[3] = 'C';
			for (size_t i = 4; i < fakeShader.size(); ++i)
				fakeShader[i] = static_cast<uint8_t>(i * 7u);
			pl_cache_obj realObj{};
			realObj.key = 0xABCDEF0123456789ULL;
			realObj.data = fakeShader.data();
			realObj.size = fakeShader.size();
			realObj.free = nullptr;
			Assert::IsTrue(pl_cache_try_set(workerCache.c, &realObj));
			const size_t need = pl_cache_save(workerCache.c, nullptr, 0);
			Assert::IsTrue(need > 0u);
			std::vector<uint8_t> realBlob(need);
			Assert::AreEqual(need, pl_cache_save(workerCache.c, realBlob.data(), realBlob.size()));

			const int adoptedReal = counter.AdoptWorkerCache(shared.c, realBlob.data(), realBlob.size());
			Assert::AreEqual(1, adoptedReal,
				L"M-25 negative control: AdoptWorkerCache must count a real non-marker shader object as 1 compile");
			Assert::AreEqual<uint64_t>(1u, static_cast<uint64_t>(counter.Snapshot().workerCompiles),
				L"M-25 negative control: workerCompiles must increment to 1 for real shader object");
		}

		// 18. BH3-5: Flow carrying valid NVOF vectors without shared half-luma reports "none: camera luma pending"
		//     (cameraLumaPending == 1, motionLate == 0), NOT "none: motion late", while flow == nullptr still
		//     reports "none: motion late" (negative control); plus mid-chain SetSceneCameraLumaWanted(false -> true)
		//     transition on real MotionAhead::Producer::StartForTest.
		BEGIN_TEST_METHOD_ATTRIBUTE(BH3_5_MissingCameraLumaReportsCameraLumaPendingNotMotionLate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BH3_5_MissingCameraLumaReportsCameraLumaPendingNotMotionLate)
		{
			Assert::IsTrue(VpSceneCamera::PrecompileAllSceneCameraShaders(),
				L"precondition: compile 37 scene camera shaders before PrepareForPair");

			VpSceneCamera::SceneCameraEngine eng(nullptr);
			auto makeIn = [](const MotionAhead::Flow* fl, bool opticalFlowOn) -> VpSceneCamera::PairInput {
				VpSceneCamera::PairInput in{};
				in.fromSeq = 1u;
				in.toSeq = 2u;
				in.streamEra = 1u;
				in.outerWidth = 1920;
				in.outerHeight = 1080;
				in.outerLowResAll = false;
				in.searchWidth = 1920;
				in.searchHeight = 1080;
				in.filmRateHz = 24000.0 / 1001.0;
				in.opticalFlowEnabled = opticalFlowOn;
				in.estSplit = false;
				in.u7Known = true;
				in.u7Cut = false;
				in.u7Fade = false;
				in.isRepeat = false;
				in.flow = fl;
				return in;
			};

			// Part A1: Valid non-empty forward/backward NVOF vectors (240x135 grid) with empty lumaFrom/lumaTo.
			MotionAhead::Flow flowNoLuma;
			flowNoLuma.halfW = 960;
			flowNoLuma.halfH = 540;
			flowNoLuma.gridW = 240;
			flowNoLuma.gridH = 135;
			flowNoLuma.forward.assign(static_cast<size_t>(240u * 135u * 2u), int16_t(32));
			flowNoLuma.backward.assign(static_cast<size_t>(240u * 135u * 2u), int16_t(-32));
			Assert::IsFalse(VpSceneCamera::FlowHasSceneCameraInputs(&flowNoLuma),
				L"precondition: flow without lumaFrom/lumaTo must fail FlowHasSceneCameraInputs");

			Assert::IsTrue(eng.PrepareForPair(makeIn(&flowNoLuma, true)) == VpSceneCamera::PrepareResult::Silent,
				L"BH3-5: missing luma planes must return Silent");
			Assert::AreEqual(std::string("none: camera luma pending"), eng.StatusText(),
				L"BH3-5: flow with valid vectors but missing luma must report 'none: camera luma pending' (not 'motion late')");
			{
				const VpSceneCamera::SilentReasonCounts c = eng.GetSilentReasonCounts();
				Assert::AreEqual<uint64_t>(1u, c.cameraLumaPending, L"BH3-5: cameraLumaPending must increment to 1");
				Assert::AreEqual<uint64_t>(0u, c.motionLate, L"BH3-5: motionLate must remain 0 when vectors arrived");
				Assert::AreEqual<uint64_t>(0u, c.noOpticalFlow);
			}

			// Part A2: Partial luma (lumaTo present, lumaFrom missing — walk transition frame) also reports cameraLumaPending.
			MotionAhead::Flow flowPartialLuma = flowNoLuma;
			flowPartialLuma.lumaTo = std::make_shared<const std::vector<uint8_t>>(960u * 540u, uint8_t(128u)); // PRECISION-OK NVOF-8BIT: 960x540 half-luma
			Assert::IsTrue(eng.PrepareForPair(makeIn(&flowPartialLuma, true)) == VpSceneCamera::PrepareResult::Silent);
			Assert::AreEqual(std::string("none: camera luma pending"), eng.StatusText(),
				L"BH3-5: flow missing lumaFrom with valid vectors must report 'none: camera luma pending'");
			Assert::AreEqual<uint64_t>(2u, eng.GetSilentReasonCounts().cameraLumaPending);
			Assert::AreEqual<uint64_t>(0u, eng.GetSilentReasonCounts().motionLate);

			// Negative control 1: flow == nullptr with opticalFlowEnabled == true -> "none: motion late" (motionLate == 1).
			Assert::IsTrue(eng.PrepareForPair(makeIn(nullptr, true)) == VpSceneCamera::PrepareResult::Silent);
			Assert::AreEqual(std::string("none: motion late"), eng.StatusText(),
				L"BH3-5 negative control: flow == nullptr with opticalFlowEnabled == true must report 'none: motion late'");
			Assert::AreEqual<uint64_t>(1u, eng.GetSilentReasonCounts().motionLate,
				L"BH3-5 negative control: motionLate must increment to 1 for null flow");
			Assert::AreEqual<uint64_t>(2u, eng.GetSilentReasonCounts().cameraLumaPending,
				L"BH3-5 negative control: null flow must NOT increment cameraLumaPending");

			// Negative control 2: non-null flow with empty forward/backward vectors -> "none: motion late" (motionLate == 2).
			MotionAhead::Flow emptyFlow;
			Assert::IsTrue(eng.PrepareForPair(makeIn(&emptyFlow, true)) == VpSceneCamera::PrepareResult::Silent);
			Assert::AreEqual(std::string("none: motion late"), eng.StatusText(),
				L"BH3-5 negative control: flow with empty vectors must report 'none: motion late'");
			Assert::AreEqual<uint64_t>(2u, eng.GetSilentReasonCounts().motionLate);
			Assert::AreEqual<uint64_t>(2u, eng.GetSilentReasonCounts().cameraLumaPending);

			// Negative control 3: opticalFlowEnabled == false -> "none: needs NVIDIA motion" even when vectors exist.
			Assert::IsTrue(eng.PrepareForPair(makeIn(&flowNoLuma, false)) == VpSceneCamera::PrepareResult::Silent);
			Assert::AreEqual(std::string("none: needs NVIDIA motion"), eng.StatusText());
			Assert::AreEqual<uint64_t>(1u, eng.GetSilentReasonCounts().noOpticalFlow);
			Assert::AreEqual<uint64_t>(2u, eng.GetSilentReasonCounts().cameraLumaPending);

			// Part B: Real MotionAhead::Producer::StartForTest mid-chain SetSceneCameraLumaWanted(false -> true) transition.
			// Note: Producer::ProcessRequest's Mode::Chain requestLumaBuffer re-read branch (MotionAheadProducer.cpp:2687-2698)
			// runs past the CPU testEngine early return on the live NVOF hardware path; here we exercise the real CPU
			// Producer walk chain toggling false -> true mid-stream and handing its pre-toggle Flow into SceneCameraEngine.
			{
				MotionAhead::Producer producer;
				struct ProducerStopGuard
				{
					MotionAhead::Producer& p;
					~ProducerStopGuard() { p.Stop(); }
				} stopGuard{ producer };

				producer.SetSceneCameraLumaWanted(false);
				auto testEngine = std::make_shared<MotionAhead::Producer::TestEngine>();
				testEngine->job = [](uint64_t, uint64_t) { return true; };
				Assert::IsTrue(producer.StartForTest(testEngine), L"Producer::StartForTest failed");

				auto waitTake = [&](uint64_t a, uint64_t b) -> MotionAhead::FlowPtr {
					MotionAhead::FlowPtr fl;
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
					while (std::chrono::steady_clock::now() < deadline)
					{
						fl = producer.Take(a, b);
						if (fl)
							break;
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
					}
					return fl;
				};

				const VpvAnalysisLumaSource f1 = Step5CpuMakeP010Frame(1920, 1080, 200);
				const VpvAnalysisLumaSource f2 = Step5CpuMakeP010Frame(1920, 1080, 500);
				producer.Submit(1, 1, f1, false);
				producer.Submit(2, 1, f2, false);

				const MotionAhead::FlowPtr flow12 = waitTake(1, 2);
				Assert::IsNotNull(flow12.get(), L"pre-toggle pair 1->2 must publish");
				Assert::IsTrue(!flow12->forward.empty() && !flow12->backward.empty());
				Assert::IsNull(flow12->lumaFrom.get());
				Assert::IsNull(flow12->lumaTo.get());

				// Feeding pre-toggle Flow into SceneCameraEngine reports cameraLumaPending (never motionLate).
				Assert::IsTrue(eng.PrepareForPair(makeIn(flow12.get(), true)) == VpSceneCamera::PrepareResult::Silent);
				Assert::AreEqual(std::string("none: camera luma pending"), eng.StatusText(),
					L"BH3-5: pre-toggle Producer Flow must report 'none: camera luma pending'");
				Assert::AreEqual<uint64_t>(3u, eng.GetSilentReasonCounts().cameraLumaPending);
				Assert::AreEqual<uint64_t>(2u, eng.GetSilentReasonCounts().motionLate);

				// Toggle SetSceneCameraLumaWanted(false -> true) mid-chain and submit frame 3.
				producer.SetSceneCameraLumaWanted(true);
				const VpvAnalysisLumaSource f3 = Step5CpuMakeP010Frame(1920, 1080, 820);
				producer.Submit(3, 1, f3, false);

				const MotionAhead::FlowPtr flow23 = waitTake(2, 3);
				Assert::IsNotNull(flow23.get(), L"post-toggle pair 2->3 must publish");
				Assert::IsTrue(VpSceneCamera::FlowHasSceneCameraInputs(flow23.get()),
					L"BH3-5: toggling SetSceneCameraLumaWanted(false -> true) mid-chain must attach lumaFrom & lumaTo");
				Assert::IsTrue((*flow23->lumaFrom)[0] != (*flow23->lumaTo)[0],
					L"BH3-5: post-toggle pair 2->3 must carry distinct frame-2 and frame-3 luma values");

				// Generation break clears prior luma cleanly (no cross-generation pair 3->10, fresh gen-2 pair 10->11).
				const VpvAnalysisLumaSource f10 = Step5CpuMakeP010Frame(1920, 1080, 320);
				const VpvAnalysisLumaSource f11 = Step5CpuMakeP010Frame(1920, 1080, 740);
				producer.Submit(10, 2, f10, false);
				producer.Submit(11, 2, f11, false);
				const MotionAhead::FlowPtr flow1011 = waitTake(10, 11);
				Assert::IsNotNull(flow1011.get(), L"gen-2 pair 10->11 must publish after generation break");
				Assert::IsTrue(VpSceneCamera::FlowHasSceneCameraInputs(flow1011.get()));
				Assert::IsNull(producer.Take(3, 10).get(), L"no cross-generation pair 3->10 may be published");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Phase1ShaderSourceGuardsAndNormalization)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase1ShaderSourceGuardsAndNormalization)
		{
			const std::string_view src = VpSceneCamera::SceneCameraHlslSource();
			Assert::IsTrue(!src.empty(), L"embedded scene_camera.hlsl source must be non-empty");

			// F1-03: NaN-safe negated comparisons in ShSolve(), Past(), and Write().
			Assert::IsTrue(src.find("!(Ps[o + 55] >= 400)") != std::string_view::npos,
				L"F1-03: ShSolve() must use NaN-safe !(Ps[o + 55] >= 400)");
			Assert::IsTrue(src.find("!(Hs[49] > 0.0)") != std::string_view::npos,
				L"F1-03: Past() must use NaN-safe !(Hs[49] > 0.0)");
			Assert::IsTrue(src.find("!(Hs[124] > 0.0)") != std::string_view::npos,
				L"F1-03: Write() must use NaN-safe !(Hs[124] > 0.0)");
			Assert::IsTrue(src.find("Ps[o + 55] < 400") == std::string_view::npos,
				L"F1-03: ShSolve() must not retain NaN-unsafe Ps[o + 55] < 400");
			Assert::IsTrue(src.find("Hs[49] <= 0.0") == std::string_view::npos,
				L"F1-03: Past() must not retain NaN-unsafe Hs[49] <= 0.0");
			Assert::IsTrue(src.find("Hs[124] <= 0.0") == std::string_view::npos,
				L"F1-03: Write() must not retain NaN-unsafe Hs[124] <= 0.0");

			// F1-05: non-negative clamp and finite guard before sqrt in Final().
			Assert::IsTrue(src.find("float rawE = pl ? e1 : e2;") != std::string_view::npos,
				L"F1-05: Final() must compute float rawE = pl ? e1 : e2;");
			Assert::IsTrue(src.find("isfinite(rawE) ? sqrt(max(rawE, 0.0)) : 9.0") != std::string_view::npos,
				L"F1-05: Final() must use isfinite(rawE) ? sqrt(max(rawE, 0.0)) : 9.0");

			// F1-04: finite guard before mutating Hs[30] in ShSolve().
			Assert::IsTrue(src.find("float newOff = Hs[30] - M[8][9];") != std::string_view::npos,
				L"F1-04: ShSolve() must compute float newOff = Hs[30] - M[8][9];");
			Assert::IsTrue(src.find("if (isfinite(newOff)) Hs[30] = newOff;") != std::string_view::npos,
				L"F1-04: ShSolve() must guard Hs[30] update with if (isfinite(newOff)) Hs[30] = newOff;");

			// F1-01: Check() must normalize h by h[8] before computing cofactors and detH.
			const size_t checkStart = src.find("void Check()");
			Assert::IsTrue(checkStart != std::string_view::npos, L"Check() entry point must exist");
			const size_t checkEnd = src.find("[numthreads", checkStart);
			const std::string_view checkBody = (checkEnd != std::string_view::npos)
				? src.substr(checkStart, checkEnd - checkStart)
				: src.substr(checkStart);
			const bool hasH8Norm =
				checkBody.find("/ h[8]") != std::string_view::npos ||
				checkBody.find("/h[8]") != std::string_view::npos ||
				checkBody.find("1.0 / h[8]") != std::string_view::npos ||
				checkBody.find("1.0f / h[8]") != std::string_view::npos ||
				checkBody.find("1 / h[8]") != std::string_view::npos ||
				checkBody.find("h[i] /=") != std::string_view::npos ||
				checkBody.find("h[i] *=") != std::string_view::npos;
			Assert::IsTrue(hasH8Norm,
				L"F1-01: Check() must normalize h by h[8] before evaluating cofactors and detH");
		}
	};
}
