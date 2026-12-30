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
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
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

			const std::string_view src = VpSceneCamera::SceneCameraHlslSource();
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

			// VpMotionWarmup::Contract & MatcherSignature must incorporate sceneCamera.
			{
				Dejudder::Settings msOff;
				msOff.sceneCamera = false;
				Dejudder::Settings msOn = msOff;
				msOn.sceneCamera = true;
				Assert::AreNotEqual(VpMotionWarmup::MatcherSignature(msOff), VpMotionWarmup::MatcherSignature(msOn),
					L"MatcherSignature must change when sceneCamera toggles");

				VpMotionWarmup::Contract cOff;
				cOff.planeFormats = { "r16" };
				cOff.matchWidth = 1920;
				cOff.matchHeight = 1080;
				cOff.sceneCamera = false;
				VpMotionWarmup::Contract cOn = cOff;
				cOn.sceneCamera = true;
				Assert::AreNotEqual(VpMotionWarmup::MakeKey(cOff), VpMotionWarmup::MakeKey(cOn),
					L"Contract MakeKey must distinguish sceneCamera on vs off");
				Assert::AreNotEqual(VpMotionWarmup::Signature(cOff), VpMotionWarmup::Signature(cOn),
					L"Contract Signature must distinguish sceneCamera on vs off");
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
	};
}
