// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// S#4 (R4 / S#3 R3): WARP / GPU non-blocking R32F readback tests for EdgeMapCpuReadback + MakeEdgeMapCpuOwnerFill
// and LedDrive::NativeCopyReadbackDevice (CopyFormat::R32F) behind VpLaneProducts::ReadbackRing.
// Category GpuWarp: runs on WARP in CPU/WARP tiers, or hardware when VP_TEST_GPU=hardware.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/drive/led_measure/NativeCopyReadback.h>
#include <VP-V/modules/input/source_analysis/focus_map/FocusMapFill.h>
#include <VP-V/modules/input/source_analysis/lane/LaneReadback.h>
#include <VP-V/modules/input/source_analysis/regions/EdgeMapFill.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>

#include <libplacebo/gpu.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		struct VramUsersResetGuard
		{
			VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
			~VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
		};

		struct ScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~ScopedPlTex()
			{
				if (gpu && tex)
					pl_tex_destroy(gpu, &tex);
			}
			ScopedPlTex(const ScopedPlTex&) = delete;
			ScopedPlTex& operator=(const ScopedPlTex&) = delete;
		};

		pl_tex MakeSampleableR32f(pl_gpu gpu, int w, int h, const float* data)
		{
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(fmt, L"no sampleable R32F format on libplacebo device");
			pl_tex_params params{};
			params.w = w;
			params.h = h;
			params.format = fmt;
			params.sampleable = true;
			params.initial_data = data;
			pl_tex tex = pl_tex_create(gpu, &params);
			Assert::IsNotNull(tex, L"cannot create sampleable R32F test texture");
			return tex;
		}

		bool FindVramHeldBytes(uint16_t id, uint64_t* outHeld)
		{
			const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
			for (const std::pair<uint16_t, uint64_t>& h : snap.heldById)
			{
				if (h.first == id)
				{
					if (outHeld) *outHeld = h.second;
					return true;
				}
			}
			return false;
		}
	}

	TEST_CLASS(EdgeMapReadbackWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(EdgeMapCpuReadbackRoundTripsR32FAndDeclaresVramOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EdgeMapCpuReadbackRoundTripsR32FAndDeclaresVramOnWarp)
		{
			using namespace VpSkeleton;
			using namespace Vpv::Regions;

			VramUsersResetGuard vramGuard;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_log log = fixture.Log();

			constexpr int kW = 64, kH = 48;
			constexpr size_t kElems = size_t(kW) * size_t(kH);
			constexpr size_t kPayloadBytes = kElems * sizeof(float);
			std::vector<float> src10(kElems, 0.0f);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
					src10[size_t(y) * size_t(kW) + size_t(x)] =
						(x < kW / 2 ? 0.0f : 512.0f) + static_cast<float>((x * 7 + y * 13) % 512);

			ScopedPlTex tex10(gpu, MakeSampleableR32f(gpu, kW, kH, src10.data()));
			const uint16_t edgeVramId = ProductVramUserId(kEdgeMap);
			const uint64_t expectedVram = uint64_t(kEdgeMapReadbackSlots) * uint64_t(kW) * uint64_t(kH) * sizeof(float) * 2u;

			EdgeMapCpuReadback rb;

			// Mandatory negative control: 0 submits and 0 VRAM when Demanded() is false.
			Assert::IsFalse(rb.Demanded(), L"demand defaults to false");
			Assert::IsFalse(rb.ScheduleGpu(log, gpu, 10u, tex10.tex),
				L"negative control: ScheduleGpu returns false without demand");
			Assert::AreEqual(uint64_t(0), rb.Counters().submitted, L"negative control: 0 submits without demand");
			Assert::AreEqual(uint64_t(0), rb.DeclaredVramBytes(), L"negative control: 0 VRAM declared without demand");
			Assert::IsFalse(FindVramHeldBytes(edgeVramId, nullptr),
				L"negative control: VramUsers has no kEdgeMap entry without demand");

			// Enable demand -> ScheduleGpu submits frame 10 and declares exact staging VRAM.
			rb.SetDemand(true);
			Assert::IsTrue(rb.ScheduleGpu(log, gpu, 10u, tex10.tex), L"ScheduleGpu submits frame 10 when demanded");
			Assert::AreEqual(uint64_t(1), rb.Counters().submitted, L"1 submit recorded");
			Assert::AreEqual(expectedVram, rb.DeclaredVramBytes(),
				L"DeclaredVramBytes equals kEdgeMapReadbackSlots * 64 * 48 * sizeof(float) * 2");
			uint64_t heldBytes = 0;
			Assert::IsTrue(FindVramHeldBytes(edgeVramId, &heldBytes),
				L"VramUsers contains ProductVramUserId(kEdgeMap)");
			Assert::AreEqual(expectedVram, heldBytes, L"VramUsers heldBytes matches expectedVram");

			// Non-blocking poll loop until frame 10 is Ready.
			bool ready = false;
			for (int ms = 0; ms < 2000; ++ms)
			{
				rb.Poll();
				if (rb.HasReady(10u))
				{
					ready = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			Assert::IsTrue(ready, L"WARP non-blocking readback for frame 10 became Ready within 2000 ms");
			Assert::AreEqual(uint64_t(0), rb.FailedCount(), L"zero NativeCopyReadbackDevice failures");

			// Register CPU owner fill and verify lag-1 FilledAtRead + exact float32 texels + lag-2 Reused.
			SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());
			Assert::IsTrue(memo.RegisterOwnerFill(kEdgeMap, AcquireForm::Cpu, kEdgeMapUnit, MakeEdgeMapCpuOwnerFill(&rb))
				== SkeletonMemo::Registration::Registered, L"register kEdgeMap CPU owner fill");

			memo.OnSeal(11u);
			const AcquireResult r1 = memo.Acquire(kEdgeMap, 10u, AcquireForm::Cpu);
			Assert::IsTrue(r1.status == AcquireStatus::FilledAtRead && r1.Ok(), L"lag-1 Acquire returns FilledAtRead");
			Assert::IsNotNull(r1.cpu);
			Assert::AreEqual(kPayloadBytes, r1.cpuBytes, L"lag-1 payload equals 64 * 48 * sizeof(float)");
			for (size_t i = 0; i < kElems; ++i)
			{
				float got = 0.0f;
				std::memcpy(&got, r1.cpu + i * sizeof(float), sizeof(float));
				Assert::AreEqual(src10[i], got, 0.0f, L"exact R32F texel round-trip on WARP");
			}

			memo.OnSeal(12u);
			const AcquireResult r2 = memo.Acquire(kEdgeMap, 10u, AcquireForm::Cpu);
			Assert::IsTrue(r2.status == AcquireStatus::Reused && r2.cpu == r1.cpu && r2.cpuBytes == kPayloadBytes,
				L"lag-2 Acquire returns Reused with identical buffer");

			// Disable demand -> withdraws VRAM and releases staging textures before fixture teardown.
			rb.SetDemand(false);
			Assert::AreEqual(uint64_t(0), rb.DeclaredVramBytes(), L"SetDemand(false) withdraws DeclaredVramBytes");
			Assert::IsFalse(FindVramHeldBytes(edgeVramId, nullptr), L"SetDemand(false) removes VramUsers entry");
			rb.Release();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(NativeCopyReadbackDeviceR32FViaReadbackRingMatchesTexelsOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NativeCopyReadbackDeviceR32FViaReadbackRingMatchesTexelsOnWarp)
		{
			using namespace VpSkeleton;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_log log = fixture.Log();

			constexpr int kW = 64, kH = 48;
			constexpr size_t kElems = size_t(kW) * size_t(kH);
			constexpr size_t kPayloadBytes = kElems * sizeof(float);
			std::vector<float> src1(kElems, 0.0f), src2(kElems, 0.0f);
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const size_t idx = size_t(y) * size_t(kW) + size_t(x);
					src1[idx] = static_cast<float>((x * 5 + y * 11) % 1024);
					src2[idx] = static_cast<float>(1023 - ((x * 3 + y * 17) % 1024));
				}
			}

			ScopedPlTex tex1(gpu, MakeSampleableR32f(gpu, kW, kH, src1.data()));
			ScopedPlTex tex2(gpu, MakeSampleableR32f(gpu, kW, kH, src2.data()));

			LedDrive::NativeCopyReadbackDevice dev;
			auto resolver = [&](ProductId id, uint64_t seq) -> pl_tex {
				if (id != kEdgeMap) return nullptr;
				if (seq == 1u) return tex1.tex;
				if (seq == 2u) return tex2.tex;
				return nullptr;   // seq 3 resolves to nullptr for negative control
			};
			Assert::IsTrue(dev.Create(log, gpu, 3, kW, kH, LedDrive::CopyFormat::R32F, resolver),
				L"NativeCopyReadbackDevice creates 3 R32F staging slots");

			VpLaneProducts::ReadbackRing ring(&dev, 3);
			Assert::IsTrue(ring.Submit(kEdgeMap, 1u), L"submit seq 1");
			Assert::IsTrue(ring.Submit(kEdgeMap, 2u), L"submit seq 2");

			// Mandatory negative control: resolver returning nullptr for seq 3 makes Submit return false and counts copyFailed.
			Assert::IsFalse(ring.Submit(kEdgeMap, 3u),
				L"negative control: null resolver texture makes ReadbackRing::Submit(3) return false");
			Assert::AreEqual(uint64_t(1), ring.Counters().copyFailed,
				L"negative control: copyFailed == 1 on null resolver texture");
			Assert::IsFalse(ring.HasPending(3u), L"negative control: failed seq 3 is not pending");

			bool bothReady = false;
			for (int ms = 0; ms < 2000; ++ms)
			{
				ring.Poll();
				if (ring.HasReady(1u) && ring.HasReady(2u))
				{
					bothReady = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			Assert::IsTrue(bothReady, L"both seq 1 and seq 2 became Ready within 2000 ms");
			Assert::AreEqual(uint64_t(0), dev.FailedCount(), L"zero HRESULT readback failures");

			// Take in ascending order (1 then 2) so seq 1 is not dropped as stale.
			std::vector<float> got1(kElems, -1.0f), got2(kElems, -1.0f);
			size_t bytes1 = 0, bytes2 = 0;
			Assert::IsTrue(ring.Take(1u, [&](const void* p, size_t n) {
				bytes1 = n;
				if (n == kPayloadBytes) std::memcpy(got1.data(), p, n);
			}), L"Take(1) succeeds");
			Assert::IsTrue(ring.Take(2u, [&](const void* p, size_t n) {
				bytes2 = n;
				if (n == kPayloadBytes) std::memcpy(got2.data(), p, n);
			}), L"Take(2) succeeds");

			Assert::AreEqual(kPayloadBytes, bytes1, L"seq 1 payload size == 64 * 48 * 4");
			Assert::AreEqual(kPayloadBytes, bytes2, L"seq 2 payload size == 64 * 48 * 4");
			for (size_t i = 0; i < kElems; ++i)
			{
				Assert::AreEqual(src1[i], got1[i], 0.0f, L"seq 1 exact R32F texel match");
				Assert::AreEqual(src2[i], got2[i], 0.0f, L"seq 2 exact R32F texel match");
			}
			Assert::IsFalse(ring.HasPending(1u) || ring.HasPending(2u), L"both slots freed after Take");
			dev.Release();
		}

		// W23-Fix2 HIGH-2 regression: GPU per-block (sum2, sum4) reduction via ScheduleBlockSumsGpu
		// eliminates full-res 33 MB CPU readback / 199 MB VRAM (510x smaller payload at 4K), clamps strictly
		// to the active picture rect (zero letterbox bar-edge bleed on straddling blocks; same-input negative
		// control without active rect bleeds >100x larger sum2), matches CPU FocusMap::EdgeSums, and feeds FocusMapFill.
		BEGIN_TEST_METHOD_ATTRIBUTE(EdgeMapBlockSumsGpuReductionMatchesCpuActiveRectAndCutsVram500x)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EdgeMapBlockSumsGpuReductionMatchesCpuActiveRectAndCutsVram500x)
		{
			using namespace VpSkeleton;
			using namespace Vpv::Regions;

			// 4K budget invariant proof: 65 KB payload vs 33 MB full-res (>500x reduction).
			const FocusMap::Geometry g4k = FocusMap::Geometry::Make(3840, 2160);
			const size_t full4kBytes = size_t(3840) * size_t(2160) * sizeof(float);
			const size_t block4kBytes = FocusMap::EdgeBlockSumsPayloadBytes(g4k.gw, g4k.gh);
			Assert::IsTrue(block4kBytes * 500u < full4kBytes, L"4K GPU block-sums payload is >500x smaller than full-res R32F");

			VramUsersResetGuard vramGuard;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_log log = fixture.Log();

			constexpr int kW = 128, kH = 96;
			const FocusMap::Geometry gFull = FocusMap::Geometry::Make(kW, kH);
			FocusMap::Geometry gActive = FocusMap::Geometry::Make(kW, kH);
			gActive.SetActiveRect(0, 12, kW, kH - 12);   // rows 0..11 and 84..95 are bright letterbox bar borders

			std::vector<float> edgeVals(size_t(kW) * size_t(kH), 0.0f);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
					edgeVals[size_t(y) * size_t(kW) + size_t(x)] = (y < 12 || y >= kH - 12) ? 200.0f : 5.0f;

			ScopedPlTex edgeTex(gpu, MakeSampleableR32f(gpu, kW, kH, edgeVals.data()));

			auto waitReady = [](EdgeMapCpuReadback& rb, uint64_t seq) {
				for (int ms = 0; ms < 2000; ++ms)
				{
					rb.Poll();
					if (rb.HasReady(seq))
						return true;
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				return false;
			};

			// 1. Protected path: ScheduleBlockSumsGpu with active rect [0, 128) x [12, 84).
			EdgeMapCpuReadback rbActive;
			rbActive.SetDemand(true);
			Assert::IsTrue(rbActive.ScheduleBlockSumsGpu(log, gpu, 10u, edgeTex.tex, 0, 12, kW, kH - 12),
				L"ScheduleBlockSumsGpu submits frame 10");
			const uint64_t fullResVram = uint64_t(kEdgeMapReadbackSlots) * uint64_t(kW) * uint64_t(kH) * sizeof(float) * 2u;
			const uint64_t expectedBlockVram = uint64_t(kEdgeMapReadbackSlots) * uint64_t(gActive.gw) * uint64_t(gActive.gh) * 16u * 2u;
			Assert::AreEqual(expectedBlockVram, rbActive.DeclaredVramBytes(), L"block-sums staging VRAM is tiny (gw*gh RGBA32F)");
			Assert::IsTrue(rbActive.DeclaredVramBytes() * 10u < fullResVram, L"staging VRAM reduced >10x even at 128x96");
			Assert::IsTrue(waitReady(rbActive, 10u), L"block-sums readback became Ready on WARP");

			// Acquire through SkeletonMemo + FocusMapFill and compare every block against CPU FocusMap::EdgeSums.
			SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());
			Assert::IsTrue(memo.RegisterOwnerFill(kEdgeMap, AcquireForm::Cpu, kEdgeMapUnit, MakeEdgeMapCpuOwnerFill(&rbActive))
				== SkeletonMemo::Registration::Registered);

			memo.OnSeal(11u);
			const AcquireResult rEdge = memo.Acquire(kEdgeMap, 10u, AcquireForm::Cpu);
			Assert::IsTrue(rEdge.Ok() && rEdge.cpu != nullptr, L"kEdgeMap CPU Acquire returns GPU-reduced EMBS payload");
			Assert::AreEqual(FocusMap::EdgeBlockSumsPayloadBytes(gActive.gw, gActive.gh), rEdge.cpuBytes,
				L"payload size equals 16 + gw * gh * 8 bytes (NOT full-res)");

			std::vector<float> gpuS2, gpuS4, cpuS2, cpuS4;
			Assert::IsTrue(FocusMap::UnpackEdgeBlockSums(gActive, rEdge.cpu, rEdge.cpuBytes, gpuS2, gpuS4),
				L"EMBS payload unpacks cleanly");
			std::vector<uint8_t> edgeRawBytes(edgeVals.size() * sizeof(float));
			std::memcpy(edgeRawBytes.data(), edgeVals.data(), edgeRawBytes.size());
			FocusMap::EdgeSums(gActive, edgeRawBytes.data(), cpuS2, cpuS4);
			for (size_t i = 0; i < gActive.Blocks(); ++i)
			{
				Assert::AreEqual(cpuS2[i], gpuS2[i], (std::max)(1e-3f, 1e-4f * cpuS2[i]), L"GPU block sum2 matches CPU active-rect EdgeSums");
				Assert::AreEqual(cpuS4[i], gpuS4[i], (std::max)(1e-1f, 1e-4f * cpuS4[i]), L"GPU block sum4 matches CPU active-rect EdgeSums");
			}

			// Wire FocusMapFill end-to-end on the GPU-reduced EMBS payload.
			std::vector<float> p11(gActive.Blocks() * RegionEvidence::kPrecursorChannels, 0.0f);
			for (size_t i = 0; i < gActive.Blocks(); ++i)
			{
				float* b = &p11[i * RegionEvidence::kPrecursorChannels];
				b[RegionEvidence::kCoverage] = 1.0f;
				b[RegionEvidence::kStatN] = 2.0f;
				b[RegionEvidence::kE1] = 42.0f;
				b[RegionEvidence::kE2] = 10.0f;
				b[RegionEvidence::kE3] = 3.0f;
			}
			OwnerFill f11;
			f11.keepFrames = 2;
			f11.fill = [&p11](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& o) {
				o.bytes.resize(p11.size() * sizeof(float));
				std::memcpy(o.bytes.data(), p11.data(), o.bytes.size());
				return true;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kEdgeMapUnit, f11) == SkeletonMemo::Registration::Registered);
			FocusMap::FillConfig fcfg;
			fcfg.geometry = [kW, kH](uint64_t, int& w, int& h) { w = kW; h = kH; return true; };
			Assert::IsTrue(memo.RegisterOwnerFill(kFocusMap, AcquireForm::Cpu, FocusMap::kUnitPath, FocusMap::MakeOwnerFill(fcfg))
				== SkeletonMemo::Registration::Registered);

			const AcquireResult rFocus = memo.Acquire(kFocusMap, 11u, AcquireForm::Cpu);
			Assert::IsTrue(rFocus.Ok() && rFocus.cpu != nullptr, L"FocusMapFill succeeds directly from GPU-reduced EMBS payload");
			const size_t straddleIdx = static_cast<size_t>(1) * gActive.gw + 4u;
			Assert::IsTrue(FocusMap::Unpack(rFocus.cpu + straddleIdx * FocusMap::kBytesPerBlock).defocus > 0.9f,
				L"straddling block row by=1 reads defocused with zero letterbox bar bleed");

			// 2. Mandatory same-input negative control: full-frame reduction (no active rect) bleeds bar edge into by=1.
			EdgeMapCpuReadback rbUnclamped;
			rbUnclamped.SetDemand(true);
			Assert::IsTrue(rbUnclamped.ScheduleBlockSumsGpu(log, gpu, 20u, edgeTex.tex),
				L"negative control: unclamped ScheduleBlockSumsGpu submits frame 20");
			Assert::IsTrue(waitReady(rbUnclamped, 20u), L"unclamped readback became Ready");
			std::vector<uint8_t> unclampedBytes;
			bool pending = false;
			std::string why;
			Assert::IsTrue(rbUnclamped.PollAndTake(20u, unclampedBytes, pending, why), L"unclamped PollAndTake succeeded");
			std::vector<float> naiveS2, naiveS4;
			Assert::IsTrue(FocusMap::UnpackEdgeBlockSums(gFull, unclampedBytes.data(), unclampedBytes.size(), naiveS2, naiveS4));
			Assert::IsTrue(naiveS2[straddleIdx] > gpuS2[straddleIdx] * 100.0f,
				L"negative control: without active rect, letterbox bar bleeds >100x larger sum2 into straddling block");

			rbActive.SetDemand(false);
			rbUnclamped.SetDemand(false);
		}

		// Deep-Dive 03b REG-01 + REG-05 + REG-07:
		//   1) EdgeMapModule::OnFrame acquires EdgeMapVariantFor(w, h, activeRect) BEFORE scheduling CPU block-sums
		//      readback (0 bar-edge Sobel spike on row ay0, shared memo hit with cropped GPU readers; same-input
		//      negative control on uncropped VariantKey{} spikes |G| = 1760 on row ay0).
		//   2) Non-finite float pixels (NaN / +Inf / huge 1e20f) are sanitized via floatBitsToUint bit-mask in
		//      EdgeMapHeaderGlsl, EdgeMapCropHeaderGlsl, MeasureLumaGlsl, and EdgeBlockSumsReadbackDevice.
		//   3) PollAndTake queries ring_->WasFailed(seq, epoch_) so non-zero epoch failures report "failed"
		//      and never leak into subsequent epochs on the same seq.
		BEGIN_TEST_METHOD_ATTRIBUTE(EdgeMapModuleOnFrameSchedulesCroppedVariantWithoutBarBleedAndHonoursEpochFailure)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EdgeMapModuleOnFrameSchedulesCroppedVariantWithoutBarBleedAndHonoursEpochFailure)
		{
			using namespace VpSkeleton;
			using namespace Vpv::Regions;

			VramUsersResetGuard vramGuard;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_log log = fixture.Log();

			struct ScopedDispatch
			{
				pl_dispatch dp = nullptr;
				explicit ScopedDispatch(pl_dispatch d) : dp(d) {}
				~ScopedDispatch() { if (dp) pl_dispatch_destroy(&dp); }
			} disp(pl_dispatch_create(log, gpu));
			Assert::IsNotNull(disp.dp, L"pl_dispatch created");

			struct LocalOwnerDevice final : IOwnerGpuDevice
			{
				pl_gpu g = nullptr;
				pl_dispatch d = nullptr;
				LocalOwnerDevice(pl_gpu gpuIn, pl_dispatch dpIn) : g(gpuIn), d(dpIn) {}
				void* OwnerGpu() const override { return const_cast<void*>(static_cast<const void*>(g)); }
				void* OwnerDispatch() const override { return d; }
				uint64_t OwnerMaxSharedMemory() const override { return g ? g->glsl.max_shmem_size : 0u; }
				bool CreateOwnerTexture(const TexShape& shape, GpuMemoHandle& out, std::string& why) override
				{
					const int comps = shape.fmt == TexFormat::RG32F ? 2 : (shape.fmt == TexFormat::RGBA32F ? 4 : 1);
					pl_fmt fmt = pl_find_fmt(g, PL_FMT_FLOAT, comps, 32, 32,
						static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
					if (!fmt)
					{
						why = "no float format";
						return false;
					}
					pl_tex_params tp{};
					tp.w = static_cast<int>(shape.w);
					tp.h = static_cast<int>(shape.h);
					tp.format = fmt;
					tp.sampleable = true;
					tp.storable = true;
					tp.blit_src = true;
					pl_tex tex = pl_tex_create(g, &tp);
					if (!tex)
					{
						why = "pl_tex_create failed";
						return false;
					}
					pl_gpu gpuCap = g;
					out.resource = const_cast<void*>(static_cast<const void*>(tex));
					out.width = shape.w;
					out.height = shape.h;
					out.format = static_cast<uint32_t>(shape.fmt);
					out.bytes = ShapeBytes(shape);
					out.keepAlive = std::shared_ptr<void>(out.resource, [gpuCap](void* p) {
						pl_tex t = static_cast<pl_tex>(p);
						if (gpuCap && t)
							pl_tex_destroy(gpuCap, &t);
					});
					return true;
				}
			};

			struct LocalDemandModule final : Vpv::Hub::ISkeletonModule, Vpv::Skeleton::IExternalDemand
			{
				std::shared_ptr<SkeletonMemo> memo;
				const void* expectedHost = nullptr;
				pl_gpu hostGpu = nullptr;
				const char* Name() const override { return "test.reg01.edgemap_demand"; }
				void* Query(const char* id) override
				{
					return (id != nullptr && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<ConsumerDecl>&,
					const std::vector<ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				Vpv::Skeleton::FrameMemo MemoFor(const void* host, uint64_t seq) override
				{
					Vpv::Skeleton::FrameMemo fm;
					if (host == expectedHost && memo)
					{
						fm.memo = memo;
						fm.host = host;
						fm.seq = seq;
						fm.gpu = hostGpu;
					}
					return fm;
				}
				SkeletonMemo::Registration RegisterOwnerFill(ProductId id, AcquireForm form,
					const std::string& unit, OwnerFill fill) override
				{
					return memo ? memo->RegisterOwnerFill(id, form, unit, std::move(fill))
						: SkeletonMemo::Registration::NotInCatalog;
				}
				bool UnregisterOwnerFill(ProductId id, AcquireForm form, const std::string& unit) override
				{
					return memo && memo->UnregisterOwnerFill(id, form, unit);
				}
			};

			struct HubGuard
			{
				const void* host = nullptr;
				explicit HubGuard(const void* h) : host(h) { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
				~HubGuard()
				{
					if (host)
						Vpv::Capture::SourcePlanes::Forget(host);
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
			};

			int hostTag = 0;
			LocalOwnerDevice ownerDev(gpu, disp.dp);
			std::shared_ptr<SkeletonMemo> memo = std::make_shared<SkeletonMemo>();
			HubGuard hubGuard(&hostTag);
			struct MemoGpuSpotGuard
			{
				std::shared_ptr<SkeletonMemo> m;
				~MemoGpuSpotGuard()
				{
					if (m)
					{
						m->ReleaseGpuSpots();
						m->SetGpuDevice(nullptr);
					}
				}
			} spotGuard{ memo };
			memo->SetHost(&hostTag);
			memo->SetRenderThread(std::this_thread::get_id());
			memo->SetGpuDispatcherPresent(true);
			memo->SetGpuBudget(true, uint64_t(1) << 26);
			memo->SetGpuDevice(&ownerDev);
			Assert::IsTrue(memo->RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
				== SkeletonMemo::Registration::Registered, L"P13 registered");

			std::unique_ptr<LocalDemandModule> demandMod(new LocalDemandModule());
			demandMod->memo = memo;
			demandMod->expectedHost = &hostTag;
			demandMod->hostGpu = gpu;
			LocalDemandModule* demandPtr = demandMod.get();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(demandMod));

			constexpr int kW = 64, kH = 48, kBar = 16;
			std::vector<uint16_t> raw10(size_t(kW) * size_t(kH), 0u);
			for (int y = 0; y < kH; ++y)
			{
				const uint16_t code10 = (y < kBar || y >= kH - kBar) ? uint16_t(940u) : uint16_t(500u);
				for (int x = 0; x < kW; ++x)
					raw10[size_t(y) * size_t(kW) + size_t(x)] = static_cast<uint16_t>(code10 << 6);
			}
			pl_fmt r16Fmt = pl_find_named_fmt(gpu, "r16");
			Assert::IsNotNull(r16Fmt, L"r16 format");
			pl_tex_params lumaTp{};
			lumaTp.w = kW;
			lumaTp.h = kH;
			lumaTp.format = r16Fmt;
			lumaTp.sampleable = true;
			lumaTp.initial_data = raw10.data();
			ScopedPlTex lumaTex(gpu, pl_tex_create(gpu, &lumaTp));
			Assert::IsNotNull(lumaTex.tex, L"r16 luma texture created");

			pl_frame frame{};
			frame.num_planes = 1;
			frame.planes[0].texture = lumaTex.tex;
			frame.planes[0].components = 1;
			frame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			frame.repr.sys = PL_COLOR_SYSTEM_BT_709;
			frame.repr.levels = PL_COLOR_LEVELS_LIMITED;
			frame.repr.bits.sample_depth = 16;
			frame.repr.bits.color_depth = 10;
			frame.repr.bits.bit_shift = 6;
			frame.color = pl_color_space_bt709;
			frame.crop = { 0.0f, float(kBar), float(kW), float(kH - kBar) };
			Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&hostTag, 10u, 1, frame), L"OfferFrame(10)");

			EdgeMapModule edgeMod;
			RendererExtension::LifecycleFacts gpuCreated{};
			gpuCreated.host = &hostTag;
			gpuCreated.kind = RendererExtension::Lifecycle::GpuCreated;
			gpuCreated.gpu = gpu;
			edgeMod.OnLifecycle(gpuCreated);
			edgeMod.SetCpuDemand(&hostTag, true, demandPtr);

			RendererExtension::FrameContext fc{};
			fc.host = &hostTag;
			fc.phase = RendererExtension::FramePhase::Entrance;
			fc.seq = 10;
			fc.image = &frame;
			edgeMod.OnFrame(fc);

			// REG-01: OnFrame computed the CROPPED kEdgeMap variant once; a cropped GPU reader reuses it (0 extra fills).
			const GrainSplit::Gpu::ActiveRect cropRect{ 0, kBar, kW, kH - kBar };
			const VariantKey cropKey = EdgeMapVariantFor(kW, kH, cropRect);
			Assert::AreEqual(uint64_t(1), memo->CountersOf(kEdgeMap).ownerFillCalls, L"OnFrame ran 1 cropped kEdgeMap fill");
			const AcquireResult reusedCrop = memo->Acquire(kEdgeMap, 10u, AcquireForm::Gpu, cropKey);
			Assert::IsTrue(reusedCrop.Ok() && reusedCrop.status == AcquireStatus::Reused,
				L"cropped GPU reader hits memo spot populated by EdgeMapModule::OnFrame");

			EdgeMapCpuReadback* rb = edgeMod.ReadbackFor(&hostTag);
			Assert::IsNotNull(rb, L"host readback active");
			bool ready10 = false;
			for (int ms = 0; ms < 2000; ++ms)
			{
				rb->Poll();
				if (rb->HasReady(10u)) { ready10 = true; break; }
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			Assert::IsTrue(ready10, L"cropped OnFrame block-sums readback became Ready");
			FocusMap::Geometry geom = FocusMap::Geometry::Make(kW, kH);
			geom.SetActiveRect(0, kBar, kW, kH - kBar);

			// Same-input negative control (run before OnSeal(11u) releases frame-scoped GPU spots for seq 10):
			// uncropped VariantKey{} on frame 10 bleeds the 940->500 bar step onto active row y=16 (|G|=1760).
			const AcquireResult uncroppedGpu = memo->Acquire(kEdgeMap, 10u, AcquireForm::Gpu, VariantKey{});
			Assert::IsTrue(uncroppedGpu.Ok() && uncroppedGpu.status == AcquireStatus::FilledAtRead,
				L"negative control: uncropped VariantKey{} was NOT what OnFrame acquired");
			EdgeMapCpuReadback rbNaive;
			rbNaive.SetDemand(true);
			Assert::IsTrue(rbNaive.ScheduleBlockSumsGpu(log, gpu, 10u, static_cast<pl_tex>(uncroppedGpu.gpu.resource), 0, kBar, kW, kH - kBar));
			bool naiveReady = false;
			for (int ms = 0; ms < 2000; ++ms)
			{
				rbNaive.Poll();
				if (rbNaive.HasReady(10u)) { naiveReady = true; break; }
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			Assert::IsTrue(naiveReady);
			std::vector<uint8_t> naiveBytes;
			bool pend = false;
			std::string why;
			Assert::IsTrue(rbNaive.PollAndTake(10u, naiveBytes, pend, why));
			std::vector<float> naiveS2, naiveS4;
			Assert::IsTrue(FocusMap::UnpackEdgeBlockSums(geom, naiveBytes.data(), naiveBytes.size(), naiveS2, naiveS4));
			const size_t topActiveRowBlock = static_cast<size_t>(kBar / geom.block) * static_cast<size_t>(geom.gw);
			Assert::IsTrue(naiveS2[topActiveRowBlock] > 2.0e7f,
				L"negative control: uncropped Sobel bleeds >2e7 sum2 into top active block row y=16");
			rbNaive.SetDemand(false);

			memo->OnSeal(11u);
			const AcquireResult cpu10 = memo->Acquire(kEdgeMap, 10u, AcquireForm::Cpu);
			Assert::IsTrue(cpu10.Ok() && cpu10.cpu != nullptr, L"CPU kEdgeMap acquired");
			std::vector<float> cropS2, cropS4;
			Assert::IsTrue(FocusMap::UnpackEdgeBlockSums(geom, cpu10.cpu, cpu10.cpuBytes, cropS2, cropS4));
			for (size_t i = 0; i < cropS2.size(); ++i)
			{
				Assert::AreEqual(0.0f, cropS2[i], 1e-4f, L"REG-01: uniform active picture has 0 bar-edge Sobel bleed in every block");
				Assert::AreEqual(0.0f, cropS4[i], 1e-4f, L"REG-01: uniform active picture has 0 sum4 bar-edge bleed");
			}

			// REG-07: NaN / +Inf / 1e20f sanitization in EdgeMapCropHeaderGlsl, MeasureLumaGlsl (stage variant), and EdgeBlockSumsReadbackDevice.
			uint32_t nanBits = 0x7fc00000u, infBits = 0x7f800000u;
			float qnan = 0.0f, pinf = 0.0f;
			std::memcpy(&qnan, &nanBits, sizeof(float));
			std::memcpy(&pinf, &infBits, sizeof(float));

			std::vector<float> nanLuma(size_t(kW) * size_t(kH), 0.5f);
			nanLuma[size_t(20) * kW + 20] = qnan;
			nanLuma[size_t(24) * kW + 30] = pinf;
			ScopedPlTex nanLumaTex(gpu, MakeSampleableR32f(gpu, kW, kH, nanLuma.data()));
			pl_frame nanFrame = frame;
			nanFrame.planes[0].texture = nanLumaTex.tex;
			nanFrame.repr.bits = {};
			nanFrame.repr.bits.color_depth = 10;
			Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&hostTag, 12u, 1, nanFrame));
			const AcquireResult nanCropEdge = memo->Acquire(kEdgeMap, 12u, AcquireForm::Gpu, cropKey);
			Assert::IsTrue(nanCropEdge.Ok() && nanCropEdge.gpu.resource != nullptr, L"REG-07: cropped EdgeMap succeeds on NaN/Inf float luma");

			// Stage variant with NaN/Inf HDR PQ RGBA32F stage picture:
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(rgba32f);
			std::vector<float> stageData(size_t(kW) * size_t(kH) * 4u, 0.5f);
			stageData[(size_t(10) * kW + 10) * 4u + 0] = qnan;
			stageData[(size_t(15) * kW + 15) * 4u + 1] = pinf;
			pl_tex_params stp{};
			stp.w = kW;
			stp.h = kH;
			stp.format = rgba32f;
			stp.sampleable = true;
			stp.initial_data = stageData.data();
			ScopedPlTex stageTex(gpu, pl_tex_create(gpu, &stp));
			Vpv::Capture::StagePicture sp{};
			sp.seq = 12u;
			sp.stage = 1u;
			sp.ordinal = 0u;
			sp.tex = stageTex.tex;
			sp.color.primaries = PL_COLOR_PRIM_BT_2020;
			sp.color.transfer = PL_COLOR_TRC_PQ;
			sp.system = PL_COLOR_SYSTEM_BT_2020_NC;
			sp.primaries = PL_COLOR_PRIM_BT_2020;
			Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferStage(&hostTag, sp));
			const AcquireResult stageEdge = memo->Acquire(kEdgeMap, 12u, AcquireForm::Gpu, EdgeMapStageKey(1u, kW, kH, 0u));
			Assert::IsTrue(stageEdge.Ok() && stageEdge.gpu.resource != nullptr, L"REG-07: stage EdgeMap succeeds on NaN/Inf PQ stage picture");
			{
				pl_tex stOut = static_cast<pl_tex>(stageEdge.gpu.resource);
				pl_tex_params dlTp{};
				dlTp.w = kW;
				dlTp.h = kH;
				dlTp.format = stOut->params.format;
				dlTp.host_readable = true;
				dlTp.blit_dst = true;
				ScopedPlTex readable(gpu, pl_tex_create(gpu, &dlTp));
				pl_tex_blit_params bp{};
				bp.src = stOut;
				bp.dst = readable.tex;
				pl_tex_blit(gpu, &bp);
				std::vector<float> rg(size_t(kW) * size_t(kH) * 2u, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = readable.tex;
				dl.ptr = rg.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				for (size_t i = 0; i < rg.size(); ++i)
					Assert::IsTrue(std::isfinite(rg[i]), L"REG-07: zero NaN/Inf Sobel or luma texels in stage EdgeMap output");
			}

			// EdgeBlockSumsReadbackDevice sanitizes NaN, +Inf, and 1e20f (v^4 overflow) texels:
			std::vector<float> wildEdge(size_t(kW) * size_t(kH), 10.0f);
			wildEdge[0] = qnan;
			wildEdge[1] = pinf;
			wildEdge[2] = 1.0e20f;
			ScopedPlTex wildTex(gpu, MakeSampleableR32f(gpu, kW, kH, wildEdge.data()));
			EdgeMapCpuReadback rbWild;
			rbWild.SetDemand(true);
			Assert::IsTrue(rbWild.ScheduleBlockSumsGpu(log, gpu, 14u, wildTex.tex));
			bool wildReady = false;
			for (int ms = 0; ms < 2000; ++ms)
			{
				rbWild.Poll();
				if (rbWild.HasReady(14u)) { wildReady = true; break; }
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			Assert::IsTrue(wildReady);
			std::vector<uint8_t> wildBytes;
			Assert::IsTrue(rbWild.PollAndTake(14u, wildBytes, pend, why));
			const FocusMap::Geometry gFull = FocusMap::Geometry::Make(kW, kH);
			std::vector<float> wildS2, wildS4;
			Assert::IsTrue(FocusMap::UnpackEdgeBlockSums(gFull, wildBytes.data(), wildBytes.size(), wildS2, wildS4));
			for (size_t i = 0; i < wildS2.size(); ++i)
			{
				Assert::IsTrue(std::isfinite(wildS2[i]) && std::isfinite(wildS4[i]),
					L"REG-07: block sums stay finite under NaN/Inf/1e20f texels");
			}
			Assert::AreEqual(61.0f * 100.0f, wildS2[0], 1e-1f, L"REG-07: block 0 sums the 61 finite 10.0f pixels and zeroes the 3 wild pixels");
			rbWild.SetDemand(false);

			// REG-05: WasFailed(seq, epoch_) reports "failed" at non-zero epoch and does NOT leak across epoch bumps.
			struct FailingEpochDevice final : IReadbackDevice
			{
				bool failSlot = false;
				bool CopyToStaging(ProductId, uint64_t, int) override { return true; }
				bool QueryDone(int) override { return false; }
				bool QueryFailed(int) const override { return failSlot; }
				void Discard(int) override { failSlot = false; }
				const void* MapNoWait(int, size_t*) override { return nullptr; }
				void Unmap(int) override {}
			} failDev;

			EdgeMapCpuReadback rbEpoch;
			rbEpoch.AttachExternalDevice(&failDev, kEdgeMapReadbackSlots, 0u);
			rbEpoch.SetDemand(true);
			rbEpoch.SetEpoch(2u);
			Assert::IsTrue(rbEpoch.ScheduleExternal(7u), L"REG-05: scheduled seq=7 at epoch=2");
			failDev.failSlot = true;
			rbEpoch.Poll();
			std::vector<uint8_t> epBytes;
			bool epPend = false;
			std::string epWhy;
			Assert::IsFalse(rbEpoch.PollAndTake(7u, epBytes, epPend, epWhy));
			Assert::IsFalse(epPend);
			Assert::IsTrue(epWhy.find("failed") != std::string::npos,
				L"REG-05: WasFailed(seq, epoch_) matches non-zero epoch=2 failure");

			// Negative control across epoch boundary: bumping to epoch=3 on unscheduled seq=7 must NOT report epoch=2's failure.
			rbEpoch.SetEpoch(3u);
			std::string ep3Why;
			Assert::IsFalse(rbEpoch.PollAndTake(7u, epBytes, epPend, ep3Why));
			Assert::IsTrue(ep3Why.find("not scheduled") != std::string::npos,
				L"REG-05 negative control: epoch=2 failure on seq=7 does not leak into epoch=3");
			rbEpoch.SetDemand(false);
			edgeMod.SetCpuDemand(&hostTag, false, demandPtr);
		}

		// AUD02-G27: Full-range EdgeMapFill scales (sum2, sum4) by (valScale^2, valScale^4) across 8/10/12-bit
		// vs limited range (1.3638x higher sum4/sum2 at 10-bit), and armed DeferredCopies holds outPending until Flush().
		BEGIN_TEST_METHOD_ATTRIBUTE(FullRangeEdgeMapFillScalesValScaleAcrossBitDepthsAndHonorsDeferredCopies)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FullRangeEdgeMapFillScalesValScaleAcrossBitDepthsAndHonorsDeferredCopies)
		{
			using namespace VpSkeleton;
			using namespace Vpv::Regions;

			std::string plLog;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP libplacebo GPU fixture");
			fixture.CaptureLog(&plLog);
			pl_gpu gpu = fixture.Gpu();
			pl_log log = fixture.Log();

			struct ScopedDispatch
			{
				pl_dispatch dp = nullptr;
				explicit ScopedDispatch(pl_dispatch d) : dp(d) {}
				~ScopedDispatch() { if (dp) pl_dispatch_destroy(&dp); }
			} disp(pl_dispatch_create(log, gpu));
			Assert::IsNotNull(disp.dp, L"pl_dispatch created");

			struct LocalOwnerDevice final : IOwnerGpuDevice
			{
				pl_gpu g = nullptr;
				pl_dispatch d = nullptr;
				LocalOwnerDevice(pl_gpu gpuIn, pl_dispatch dpIn) : g(gpuIn), d(dpIn) {}
				void* OwnerGpu() const override { return const_cast<void*>(static_cast<const void*>(g)); }
				void* OwnerDispatch() const override { return d; }
				uint64_t OwnerMaxSharedMemory() const override { return g ? g->glsl.max_shmem_size : 0u; }
				bool CreateOwnerTexture(const TexShape& shape, GpuMemoHandle& out, std::string& why) override
				{
					const int comps = shape.fmt == TexFormat::RG32F ? 2 : (shape.fmt == TexFormat::RGBA32F ? 4 : 1);
					pl_fmt fmt = pl_find_fmt(g, PL_FMT_FLOAT, comps, 32, 32,
						static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
					if (!fmt)
					{
						why = "no float format";
						return false;
					}
					pl_tex_params tp{};
					tp.w = static_cast<int>(shape.w);
					tp.h = static_cast<int>(shape.h);
					tp.format = fmt;
					tp.sampleable = true;
					tp.storable = true;
					tp.blit_src = true;
					pl_tex tex = pl_tex_create(g, &tp);
					if (!tex)
					{
						why = "pl_tex_create failed";
						return false;
					}
					pl_gpu gpuCap = g;
					out.resource = const_cast<void*>(static_cast<const void*>(tex));
					out.width = shape.w;
					out.height = shape.h;
					out.format = static_cast<uint32_t>(shape.fmt);
					out.bytes = ShapeBytes(shape);
					out.keepAlive = std::shared_ptr<void>(out.resource, [gpuCap](void* p) {
						pl_tex t = static_cast<pl_tex>(p);
						if (gpuCap && t)
							pl_tex_destroy(gpuCap, &t);
					});
					return true;
				}
			};

			struct LocalDemandModule final : Vpv::Hub::ISkeletonModule, Vpv::Skeleton::IExternalDemand
			{
				std::shared_ptr<SkeletonMemo> memo;
				const void* expectedHost = nullptr;
				pl_gpu hostGpu = nullptr;
				const char* Name() const override { return "test.aud02_g27.edgemap_demand"; }
				void* Query(const char* id) override
				{
					return (id != nullptr && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<ConsumerDecl>&,
					const std::vector<ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				Vpv::Skeleton::FrameMemo MemoFor(const void* host, uint64_t seq) override
				{
					Vpv::Skeleton::FrameMemo fm;
					if (host == expectedHost && memo)
					{
						fm.memo = memo;
						fm.host = host;
						fm.seq = seq;
						fm.gpu = hostGpu;
					}
					return fm;
				}
				SkeletonMemo::Registration RegisterOwnerFill(ProductId id, AcquireForm form,
					const std::string& unit, OwnerFill fill) override
				{
					return memo ? memo->RegisterOwnerFill(id, form, unit, std::move(fill))
						: SkeletonMemo::Registration::NotInCatalog;
				}
				SkeletonMemo::Registration ReplaceOwnerFill(ProductId id, AcquireForm form,
					const std::string& unit, OwnerFill fill) override
				{
					return memo ? memo->ReplaceOwnerFill(id, form, unit, std::move(fill))
						: SkeletonMemo::Registration::NotInCatalog;
				}
				bool UnregisterOwnerFill(ProductId id, AcquireForm form, const std::string& unit) override
				{
					return memo && memo->UnregisterOwnerFill(id, form, unit);
				}
			};

			struct HubGuard
			{
				const void* host = nullptr;
				explicit HubGuard(const void* h) : host(h) { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
				~HubGuard()
				{
					if (host)
						Vpv::Capture::SourcePlanes::Forget(host);
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
			};

			struct MemoGpuSpotGuard
			{
				std::shared_ptr<SkeletonMemo> m;
				~MemoGpuSpotGuard()
				{
					if (m)
					{
						m->ReleaseGpuSpots();
						m->SetGpuDevice(nullptr);
					}
				}
			};

			struct DeferredFlushGuard
			{
				~DeferredFlushGuard()
				{
					if (LedDrive::DeferredCopies::ForThisThread().Armed() || LedDrive::DeferredCopies::ForThisThread().Pending() > 0u)
						LedDrive::DeferredCopies::ForThisThread().Flush();
				}
			};

			struct CpuDemandGuard
			{
				EdgeMapModule* mod = nullptr;
				const void* host = nullptr;
				Vpv::Skeleton::IExternalDemand* demand = nullptr;
				~CpuDemandGuard()
				{
					if (mod && host)
						mod->SetCpuDemand(host, false, demand);
				}
			};

			int hostTag = 0;
			LocalOwnerDevice ownerDev(gpu, disp.dp);
			std::shared_ptr<SkeletonMemo> memo = std::make_shared<SkeletonMemo>();
			HubGuard hubGuard(&hostTag);
			MemoGpuSpotGuard spotGuard{ memo };

			memo->SetHost(&hostTag);
			memo->SetRenderThread(std::this_thread::get_id());
			memo->SetGpuDispatcherPresent(true);
			memo->SetGpuBudget(true, uint64_t(1) << 26);
			memo->SetGpuDevice(&ownerDev);
			Assert::IsTrue(memo->RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
				== SkeletonMemo::Registration::Registered);

			std::unique_ptr<LocalDemandModule> demandMod(new LocalDemandModule());
			demandMod->memo = memo;
			demandMod->expectedHost = &hostTag;
			demandMod->hostGpu = gpu;
			LocalDemandModule* demandPtr = demandMod.get();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(demandMod));

			EdgeMapModule edgeMod;
			CpuDemandGuard cpuDemandGuard{ &edgeMod, &hostTag, demandPtr };
			DeferredFlushGuard deferredGuard;
			RendererExtension::LifecycleFacts gpuCreated{};
			gpuCreated.host = &hostTag;
			gpuCreated.kind = RendererExtension::Lifecycle::GpuCreated;
			gpuCreated.gpu = gpu;
			edgeMod.OnLifecycle(gpuCreated);
			edgeMod.SetCpuDemand(&hostTag, true, demandPtr);
			EdgeMapCpuReadback* rb = edgeMod.ReadbackFor(&hostTag);
			Assert::IsNotNull(rb);

			constexpr int kW = 64, kH = 48;
			pl_fmt r16Fmt = pl_find_named_fmt(gpu, "r16");
			Assert::IsNotNull(r16Fmt);
			const FocusMap::Geometry geom = FocusMap::Geometry::Make(kW, kH);
			uint64_t seq = 1u;

			auto measureEdge = [&](int bits, bool fullRange, float& outSum2, float& outSum4) {
				const int shift = 16 - bits;
				const uint16_t lo = static_cast<uint16_t>((bits == 8 ? 40u : bits == 10 ? 160u : 640u) << shift);
				const uint16_t hi = static_cast<uint16_t>((bits == 8 ? 200u : bits == 10 ? 800u : 3200u) << shift);
				std::vector<uint16_t> raw(size_t(kW) * size_t(kH), lo);
				for (int y = 0; y < kH; ++y)
					for (int x = kW / 2; x < kW; ++x)
						raw[size_t(y) * size_t(kW) + size_t(x)] = hi;
				pl_tex_params tp{};
				tp.w = kW;
				tp.h = kH;
				tp.format = r16Fmt;
				tp.sampleable = true;
				tp.initial_data = raw.data();
				ScopedPlTex tex(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(tex.tex);

				pl_frame frame{};
				frame.num_planes = 1;
				frame.planes[0].texture = tex.tex;
				frame.planes[0].components = 1;
				frame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				frame.repr.sys = PL_COLOR_SYSTEM_BT_709;
				frame.repr.levels = fullRange ? PL_COLOR_LEVELS_FULL : PL_COLOR_LEVELS_LIMITED;
				frame.repr.bits.sample_depth = 16;
				frame.repr.bits.color_depth = bits;
				frame.repr.bits.bit_shift = shift;
				frame.color = pl_color_space_bt709;

				const uint64_t s = seq++;
				Vpv::Capture::SourcePlanes::BeginFrame(&hostTag);
				Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&hostTag, s, 1, frame));
				RendererExtension::FrameContext fc{};
				fc.host = &hostTag;
				fc.phase = RendererExtension::FramePhase::Entrance;
				fc.seq = s;
				fc.image = &frame;
				edgeMod.OnFrame(fc);

				bool ready = false;
				for (int ms = 0; ms < 2000; ++ms)
				{
					rb->Poll();
					if (rb->HasReady(s)) { ready = true; break; }
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				Assert::IsTrue(ready, L"EdgeMap readback ready");
				std::vector<uint8_t> bytes;
				bool pending = false;
				std::string why;
				Assert::IsTrue(rb->PollAndTake(s, bytes, pending, why));
				std::vector<float> s2, s4;
				Assert::IsTrue(FocusMap::UnpackEdgeBlockSums(geom, bytes.data(), bytes.size(), s2, s4));
				const size_t edgeBlk = static_cast<size_t>(kW / 2 / geom.block);
				outSum2 = s2[edgeBlk];
				outSum4 = s4[edgeBlk];
				memo->OnSeal(s + 1u);
			};

			for (int bits : { 8, 10, 12 })
			{
				float limS2 = 0.0f, limS4 = 0.0f, fullS2 = 0.0f, fullS4 = 0.0f;
				measureEdge(bits, false, limS2, limS4);
				measureEdge(bits, true, fullS2, fullS4);
				Assert::IsTrue(limS2 > 1e4f && limS4 > 1e6f, L"step edge produces strong positive sums");
				const double rawSpan10 = static_cast<double>((1 << bits) - 1) * std::ldexp(1.0, 10 - bits);
				const double valScale = 876.0 / rawSpan10;
				const double r2 = double(fullS2) / double(limS2);
				const double r4 = double(fullS4) / double(limS4);
				Assert::AreEqual(valScale * valScale, r2, 1e-2, L"fullRange sum2 scales by valScale^2");
				Assert::AreEqual(valScale * valScale * valScale * valScale, r4, 1e-2, L"fullRange sum4 scales by valScale^4");
				if (bits == 10)
				{
					const double peakRatio = (double(limS4) / double(limS2)) / (double(fullS4) / double(fullS2));
					Assert::AreEqual(1.0 / (valScale * valScale), peakRatio, 1e-2, L"10-bit limited peak is ~1.3638x full-range peak");
				}
			}

			// Armed DeferredCopies holds outPending == true until Flush().
			{
				std::vector<uint16_t> rawDef(size_t(kW) * size_t(kH), static_cast<uint16_t>(400u << 6));
				pl_tex_params tpDef{};
				tpDef.w = kW;
				tpDef.h = kH;
				tpDef.format = r16Fmt;
				tpDef.sampleable = true;
				tpDef.initial_data = rawDef.data();
				ScopedPlTex texDef(gpu, pl_tex_create(gpu, &tpDef));
				Assert::IsNotNull(texDef.tex);
				DeferredFlushGuard innerDeferredGuard;
				pl_frame frameDef{};
				frameDef.num_planes = 1;
				frameDef.planes[0].texture = texDef.tex;
				frameDef.planes[0].components = 1;
				frameDef.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				frameDef.repr.sys = PL_COLOR_SYSTEM_BT_709;
				frameDef.repr.levels = PL_COLOR_LEVELS_LIMITED;
				frameDef.repr.bits.sample_depth = 16;
				frameDef.repr.bits.color_depth = 10;
				frameDef.repr.bits.bit_shift = 6;
				frameDef.color = pl_color_space_bt709;

				const uint64_t defSeq = seq++;
				Vpv::Capture::SourcePlanes::BeginFrame(&hostTag);
				Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&hostTag, defSeq, 1, frameDef));
				LedDrive::DeferredCopies::ForThisThread().Arm();
				RendererExtension::FrameContext fcDef{};
				fcDef.host = &hostTag;
				fcDef.phase = RendererExtension::FramePhase::Entrance;
				fcDef.seq = defSeq;
				fcDef.image = &frameDef;
				edgeMod.OnFrame(fcDef);

				Assert::IsTrue(LedDrive::DeferredCopies::ForThisThread().Pending() >= 1u,
					L"armed DeferredCopies queues EdgeMap native copy");
				std::vector<uint8_t> defBytes;
				bool defPending = false;
				std::string defWhy;
				Assert::IsFalse(rb->PollAndTake(defSeq, defBytes, defPending, defWhy));
				Assert::IsTrue(defPending, L"armed DeferredCopies holds outPending == true before Flush()");

				LedDrive::DeferredCopies::ForThisThread().Flush();
				bool defReady = false;
				for (int ms = 0; ms < 2000; ++ms)
				{
					rb->Poll();
					if (rb->HasReady(defSeq)) { defReady = true; break; }
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				Assert::IsTrue(defReady, L"Flush() releases deferred copy to Ready");
				Assert::IsTrue(rb->PollAndTake(defSeq, defBytes, defPending, defWhy) && !defPending);
			}
			edgeMod.SetCpuDemand(&hostTag, false, demandPtr);
			AssertCleanLibplaceboLog(plLog);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OffRenderThreadSettingsAppliedToOriginalDefersEdgeMapAndP11CropStagingReleaseToRenderDrain)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OffRenderThreadSettingsAppliedToOriginalDefersEdgeMapAndP11CropStagingReleaseToRenderDrain)
		{
			using namespace VpSkeleton;
			using namespace Vpv::Regions;

			VramUsersResetGuard vramGuard;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_log log = fixture.Log();

			constexpr int kW = 32, kH = 24;
			std::vector<float> r32Data(size_t(kW) * size_t(kH), 128.0f);
			ScopedPlTex edgeTex(gpu, MakeSampleableR32f(gpu, kW, kH, r32Data.data()));

			pl_fmt rgba32Fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(rgba32Fmt, L"no sampleable RGBA32F format on libplacebo device");
			std::vector<float> rgbaData(size_t(16) * size_t(12) * 4u, 1.0f);
			auto makeRgba = [&]() -> pl_tex {
				pl_tex_params tp{};
				tp.w = 16;
				tp.h = 12;
				tp.format = rgba32Fmt;
				tp.sampleable = true;
				tp.initial_data = rgbaData.data();
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t);
				return t;
			};
			ScopedPlTex p11T0(gpu, makeRgba());
			ScopedPlTex p11T1(gpu, makeRgba());
			ScopedPlTex p11T2(gpu, makeRgba());
			ScopedPlTex p11T3(gpu, makeRgba());
			ScopedPlTex p11T4(gpu, makeRgba());
			ScopedPlTex p11T5(gpu, makeRgba());
			static_assert(kP11CropTerms == 6, "P11CropFill schedules 6 RGBA32F terms");
			const pl_tex p11Terms[kP11CropTerms] = {
				p11T0.tex, p11T1.tex, p11T2.tex, p11T3.tex, p11T4.tex, p11T5.tex
			};

			int hostAsync = 1;
			int hostSync = 2;
			EdgeMapModule edgeMod;
			P11CropModule p11Mod;

			struct ModuleHostCleanup
			{
				EdgeMapModule* edge;
				P11CropModule* p11;
				const void* h1;
				const void* h2;
				~ModuleHostCleanup()
				{
					Vpv::Hub::ExtensionHub::Instance().DrainOriginalPathwayRenderThread(h1);
					Vpv::Hub::ExtensionHub::Instance().ForgetHost(h1);
					Vpv::Hub::ExtensionHub::Instance().DrainOriginalPathwayRenderThread(h2);
					Vpv::Hub::ExtensionHub::Instance().ForgetHost(h2);
					edge->Forget(h1);
					edge->Forget(h2);
					p11->Forget(h1);
					p11->Forget(h2);
				}
			} cleanup{ &edgeMod, &p11Mod, &hostAsync, &hostSync };

			const uint16_t edgeVramId = ProductVramUserId(kEdgeMap);
			const uint16_t p11VramId = ProductVramUserId(kP11RegionBlockStats);

			// 1. Register render thread via GpuCreated on hostAsync and allocate live D3D11 staging rings on both modules.
			{
				RendererExtension::LifecycleFacts gc{};
				gc.host = &hostAsync;
				gc.kind = RendererExtension::Lifecycle::GpuCreated;
				gc.gpu = gpu;
				edgeMod.OnLifecycle(gc);
				p11Mod.OnLifecycle(gc);
			}
			EdgeMapCpuReadback* edgeRb = edgeMod.ReadbackFor(&hostAsync);
			P11CpuReadback* p11Rb = p11Mod.ReadbackFor(&hostAsync);
			Assert::IsNotNull(edgeRb);
			Assert::IsNotNull(p11Rb);
			edgeRb->SetDemand(true);
			p11Rb->SetDemand(true);
			Assert::IsTrue(edgeRb->ScheduleGpu(log, gpu, 10u, edgeTex.tex));
			Assert::IsTrue(p11Rb->ScheduleGpu(log, gpu, 10u, p11Terms));
			Assert::IsTrue(edgeRb->DeclaredVramBytes() > 0u, L"EdgeMap staging VRAM must be declared");
			Assert::IsTrue(p11Rb->DeclaredVramBytes() > 0u, L"P11 staging VRAM must be declared");
			Assert::IsTrue(FindVramHeldBytes(edgeVramId, nullptr));
			Assert::IsTrue(FindVramHeldBytes(p11VramId, nullptr));

			// 2. Pass-A HIGH-1 Rule-2 siblings: off-render-thread SettingsApplied(code = 1) (live VP-V -> Original switch).
			// Must immediately disable CPU demand (blocking new submits) WITHOUT destroying D3D11 staging textures off-thread!
			std::thread offThreadOriginal([&]() {
				RendererExtension::LifecycleFacts toOrig{};
				toOrig.host = &hostAsync;
				toOrig.kind = RendererExtension::Lifecycle::SettingsApplied;
				toOrig.code = 1;
				edgeMod.OnLifecycle(toOrig);
				p11Mod.OnLifecycle(toOrig);
			});
			offThreadOriginal.join();

			Assert::IsFalse(edgeMod.HasCpuDemand(&hostAsync),
				L"off-render-thread Original switch must immediately stop EdgeMap CPU demand");
			Assert::IsFalse(p11Mod.HasCpuDemand(&hostAsync),
				L"off-render-thread Original switch must immediately stop P11 CPU demand");
			Assert::IsFalse(edgeRb->ScheduleGpu(log, gpu, 11u, edgeTex.tex),
				L"EdgeMap ScheduleGpu must refuse new submits after off-thread DeferDemandOff");
			Assert::IsFalse(p11Rb->ScheduleGpu(log, gpu, 11u, p11Terms),
				L"P11 ScheduleGpu must refuse new submits after off-thread DeferDemandOff");
			Assert::IsTrue(edgeRb->DeclaredVramBytes() > 0u,
				L"EdgeMap D3D11 staging textures must NOT be destroyed off the render thread");
			Assert::IsTrue(p11Rb->DeclaredVramBytes() > 0u,
				L"P11 D3D11 staging textures must NOT be destroyed off the render thread");
			Assert::IsTrue(Vpv::Hub::ExtensionHub::Instance().HasPendingOriginalDrain(&hostAsync),
				L"off-render-thread Original switch must mark pending render-thread Original drain");

			// 3. Render-thread OnOriginalPathwayRenderDrain releases 100% of deferred staging VRAM cleanly.
			edgeMod.OnOriginalPathwayRenderDrain(&hostAsync);
			p11Mod.OnOriginalPathwayRenderDrain(&hostAsync);
			Assert::AreEqual(uint64_t(0), edgeRb->DeclaredVramBytes(),
				L"OnOriginalPathwayRenderDrain must release EdgeMap staging VRAM on render thread");
			Assert::AreEqual(uint64_t(0), p11Rb->DeclaredVramBytes(),
				L"OnOriginalPathwayRenderDrain must release P11 staging VRAM on render thread");
			Assert::IsFalse(FindVramHeldBytes(edgeVramId, nullptr));
			Assert::IsFalse(FindVramHeldBytes(p11VramId, nullptr));

			// 4. Same-render-thread control (Rule 3): SettingsApplied(code = 1) on the render thread releases synchronously.
			Vpv::Hub::ExtensionHub::Instance().DrainOriginalPathwayRenderThread(&hostAsync);
			{
				RendererExtension::LifecycleFacts gc{};
				gc.host = &hostSync;
				gc.kind = RendererExtension::Lifecycle::GpuCreated;
				gc.gpu = gpu;
				edgeMod.OnLifecycle(gc);
				p11Mod.OnLifecycle(gc);
			}
			EdgeMapCpuReadback* syncEdgeRb = edgeMod.ReadbackFor(&hostSync);
			P11CpuReadback* syncP11Rb = p11Mod.ReadbackFor(&hostSync);
			Assert::IsNotNull(syncEdgeRb);
			Assert::IsNotNull(syncP11Rb);
			syncEdgeRb->SetDemand(true);
			syncP11Rb->SetDemand(true);
			Assert::IsTrue(syncEdgeRb->ScheduleGpu(log, gpu, 20u, edgeTex.tex));
			Assert::IsTrue(syncP11Rb->ScheduleGpu(log, gpu, 20u, p11Terms));
			Assert::IsTrue(syncEdgeRb->DeclaredVramBytes() > 0u && syncP11Rb->DeclaredVramBytes() > 0u);

			RendererExtension::LifecycleFacts syncOrig{};
			syncOrig.host = &hostSync;
			syncOrig.kind = RendererExtension::Lifecycle::SettingsApplied;
			syncOrig.code = 1;
			edgeMod.OnLifecycle(syncOrig);
			p11Mod.OnLifecycle(syncOrig);
			Assert::AreEqual(uint64_t(0), syncEdgeRb->DeclaredVramBytes(),
				L"same-render-thread Original switch must release EdgeMap staging VRAM synchronously");
			Assert::AreEqual(uint64_t(0), syncP11Rb->DeclaredVramBytes(),
				L"same-render-thread Original switch must release P11 staging VRAM synchronously");
			Assert::IsFalse(Vpv::Hub::ExtensionHub::Instance().HasPendingOriginalDrain(&hostSync),
				L"same-render-thread Original switch must not leave pending Original drain");
		}
	};
}
