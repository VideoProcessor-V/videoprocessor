// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Batch 8 Repair & Fast-Objects regression tests (real production calls + in-test negative controls):
//   - F115: DebandYield::Decide does not yield libplacebo deband when VP deband threshold is 0 (negative control: threshold > 0)
//   - F120: DetailPulse::Scale matches 1080p-relative ScaleForHeight so 4K uses scale 2.0 (negative control: 1080p stays 1.0)
//   - F17:  VpDebander floors YCbCr luma splitScale at >= 1.0 on 720p (negative control: old 0.5 lane key is NOT requested)
//   - F16:  VpDebander P12 JND direction is stronger in shadows (high V) and gentler in highlights (low V)
//   - F150: FastObjectResidualRef chroma SNR denominator includes local luma noise variance floor (negative control: real strong chroma object still boosts SNR)
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/control/skeleton/gpu/SkeletonGpuDispatcher.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuGrainKernel.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuJobs.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/light_level/LightLevelLut.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectResidualRef.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/repair/deband/DebandYield.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/support/DebandSharedProductsRig.h>

#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <random>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(Batch8RepairRegressionTests)
	{
	public:
		TEST_METHOD(DebandYieldZeroThresholdDoesNotYieldF115)
		{
			Vpv::DebandYield::BillDebandSnapshot bill{};
			bill.eligible = true;
			bill.on = true;

			// Positive (F115): when VP deband threshold is 0 (clean 8-bit signal), libplacebo must NOT yield.
			Assert::IsFalse(Vpv::DebandYield::Decide(bill, true, "auto", true, false, false, 0.0),
				L"F115: deband_vp=auto with vpThreshold=0.0 must not yield libplacebo deband");
			Assert::IsFalse(Vpv::DebandYield::Decide(bill, true, "on", true, false, false, 0.0),
				L"F115: deband_vp=on with vpThreshold=0.0 must not yield libplacebo deband");

			// Negative controls:
			// (a) Positive VP deband threshold MUST yield on eligible SDR frame.
			Assert::IsTrue(Vpv::DebandYield::Decide(bill, true, "auto", true, false, false, 1.5),
				L"F115 negative control: positive vpThreshold=1.5 must yield libplacebo deband");
			// (b) Legacy callers omitting vpThreshold (default -1.0) preserve yield behavior.
			Assert::IsTrue(Vpv::DebandYield::Decide(bill, true, "auto", true, false, false),
				L"F115 negative control: omitted vpThreshold preserves existing SDR yield behavior");
			// (c) Original pathway and HDR sources continue to refuse yield even with positive threshold.
			Assert::IsFalse(Vpv::DebandYield::Decide(bill, true, "auto", true, true, false, 1.5),
				L"F115 negative control: originalPathway=true must never yield");
			Assert::IsFalse(Vpv::DebandYield::Decide(bill, true, "auto", true, false, true, 1.5),
				L"F115 negative control: HDR source must never yield");
		}

		TEST_METHOD(DetailPulseScaleMatchesScaleForHeightAt4kF120)
		{
			// Positive (F120): 4K (2160 lines) must use scale 2.0, matching GrainSplit::LevelGpu::ScaleForHeight(2160).
			const double scale4k = DetailPulse::Scale(2160.0);
			const double lane4k = GrainSplit::LevelGpu::ScaleForHeight(2160);
			Assert::AreEqual(2.0, scale4k, 1e-9, L"F120: DetailPulse::Scale(2160.0) must equal 2.0");
			Assert::AreEqual(lane4k, scale4k, 1e-9, L"F120: DetailPulse::Scale(2160.0) must match ScaleForHeight(2160)");

			// Negative controls:
			// (a) 1080p and 720p must stay floored at 1.0 (never inflated toward 2.0 or shrunk below 1.0).
			const double scale1080 = DetailPulse::Scale(1080.0);
			const double scale720 = DetailPulse::Scale(720.0);
			Assert::AreEqual(1.0, scale1080, 1e-9, L"F120 negative control: 1080p scale must remain 1.0");
			Assert::AreEqual(1.0, scale720, 1e-9, L"F120 negative control: 720p scale must floor at 1.0");
			Assert::IsTrue(scale4k > scale1080 + 0.5, L"F120 negative control: 4K scale strictly exceeds 1080p scale");

			// (b) A4 / F120: kMaxScale is 4.0 (fits <32 KB shmem); 8K (4320 lines) reaches full 4.0 and taller planes clamp at 4.0.
			Assert::AreEqual(4.0, DetailPulse::kMaxScale, 1e-9,
				L"A4/F120: DetailPulse::kMaxScale must be 4.0");
			Assert::AreEqual(4.0, DetailPulse::Scale(4320.0), 1e-9,
				L"A4/F120: DetailPulse::Scale(4320.0) must reach 4.0 at 8K");
			Assert::AreEqual(DetailPulse::kMaxScale, DetailPulse::Scale(8640.0), 1e-9,
				L"F120: DetailPulse::Scale must clamp at kMaxScale for taller planes");

			// (c) A4: TextureRestore::Scale uses the exact same 1080p-relative scale law and kMaxScale = 4.0.
			Assert::AreEqual(4.0, TextureRestore::kMaxScale, 1e-9,
				L"A4: TextureRestore::kMaxScale must be 4.0");
			Assert::AreEqual(1.0, TextureRestore::Scale(1080.0), 1e-9,
				L"A4: TextureRestore::Scale(1080.0) must be 1.0");
			Assert::AreEqual(2.0, TextureRestore::Scale(2160.0), 1e-9,
				L"A4: TextureRestore::Scale(2160.0) must be 2.0 at 4K");
			Assert::AreEqual(4.0, TextureRestore::Scale(4320.0), 1e-9,
				L"A4: TextureRestore::Scale(4320.0) must be 4.0 at 8K");
			Assert::AreEqual(TextureRestore::kMaxScale, TextureRestore::Scale(8640.0), 1e-9,
				L"A4: TextureRestore::Scale must clamp at kMaxScale for taller planes");
			Assert::AreEqual(1.0, TextureRestore::Scale(std::numeric_limits<double>::quiet_NaN()), 1e-9,
				L"A4: TextureRestore::Scale(NaN) must fail closed to 1.0");
			Assert::AreEqual(1.0, TextureRestore::Scale(std::numeric_limits<double>::infinity()), 1e-9,
				L"A4: TextureRestore::Scale(+Inf) must fail closed to 1.0");
			Assert::AreEqual(1.0, TextureRestore::Scale(0.0), 1e-9,
				L"A4: TextureRestore::Scale(0.0) must fail closed to 1.0");

			// (d) Non-finite and non-positive planeLines fail closed to 1.0 (M2 guard).
			Assert::AreEqual(1.0, DetailPulse::Scale(std::numeric_limits<double>::quiet_NaN()), 1e-9,
				L"F120: DetailPulse::Scale(NaN) must fail closed to 1.0");
			Assert::AreEqual(1.0, DetailPulse::Scale(std::numeric_limits<double>::infinity()), 1e-9,
				L"F120: DetailPulse::Scale(+Inf) must fail closed to 1.0");
			Assert::AreEqual(1.0, DetailPulse::Scale(-std::numeric_limits<double>::infinity()), 1e-9,
				L"F120: DetailPulse::Scale(-Inf) must fail closed to 1.0");
			Assert::AreEqual(1.0, DetailPulse::Scale(0.0), 1e-9,
				L"F120: DetailPulse::Scale(0.0) must fail closed to 1.0");
			Assert::AreEqual(1.0, DetailPulse::Scale(-1080.0), 1e-9,
				L"F120: DetailPulse::Scale(-1080.0) must fail closed to 1.0");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VpDebanderLumaLowBandFloorAndJndDirectionF17F16)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpDebanderLumaLowBandFloorAndJndDirectionF17F16)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP/GPU test device");
			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu);

			struct DispatchGuard { pl_dispatch d = nullptr; ~DispatchGuard() { pl_dispatch_destroy(&d); } } dispGuard{ pl_dispatch_create(fixture.Log(), gpu) };
			Assert::IsNotNull(dispGuard.d);
			pl_dispatch dispatch = dispGuard.d;

			struct TexGuard
			{
				pl_gpu g = nullptr;
				pl_tex tex = nullptr;
				TexGuard(pl_gpu gpuIn, pl_tex texIn) : g(gpuIn), tex(texIn) {}
				~TexGuard() { pl_tex_destroy(g, &tex); }
			};

			// ---- Part A (F17): YCbCr luma splitScale is floored at >= 1.0 on 720p ----
			{
				const int W = 64;
				const int H = 720;
				const double radiusScale720 = 720.0 / 1080.0;

				std::mt19937 rng(170720u);
				std::uniform_int_distribution<int> jitter(-2, 2);
				std::vector<uint16_t> srcData(static_cast<size_t>(W) * H);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						const int band = 4 * (100 + ((x / 16 + y / 32) % 32)) + jitter(rng);
						srcData[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((std::min)(1023, (std::max)(0, band)) << 6);
					}
				}
				pl_fmt r16 = pl_find_named_fmt(gpu, "r16");
				Assert::IsNotNull(r16);
				pl_tex_params sp{};
				sp.w = W; sp.h = H; sp.format = r16; sp.sampleable = true; sp.initial_data = srcData.data();
				TexGuard srcTex(gpu, pl_tex_create(gpu, &sp));
				Assert::IsNotNull(srcTex.tex);

				pl_frame frame{};
				frame.num_planes = 1;
				frame.planes[0].texture = srcTex.tex;
				frame.planes[0].components = 1;
				frame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				frame.repr.sys = PL_COLOR_SYSTEM_BT_709;
				frame.repr.levels = PL_COLOR_LEVELS_LIMITED;
				frame.repr.bits.sample_depth = 16;
				frame.repr.bits.color_depth = 10;
				frame.repr.bits.bit_shift = 6;
				frame.color = pl_color_space_bt709;

				TexGuard p11Zero(gpu, VpvTestSupport::UploadZeroP11(gpu, W, H));
				Assert::IsNotNull(p11Zero.tex);

				// Batch 3A + A1 (F34/F183): unified VariantFor stamps limited range and default (=clean) planeForm.
				const VpSkeleton::VariantKey keyScale10 = GrainSplit::Gpu::VariantFor(
					W, H, 1.0, 10, {}, 0, VpSkeleton::kRangeLimited, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
				const VpSkeleton::VariantKey keyScale05 = GrainSplit::Gpu::VariantFor(
					W, H, 0.5, 10, {}, 0, VpSkeleton::kRangeLimited, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
				Assert::AreEqual(1.0, GrainSplit::Gpu::LumaSplitScaleForHeight(H), 1e-9,
					L"A2/F17: LumaSplitScaleForHeight(720) must equal 1.0");
				Assert::IsTrue(!(keyScale10 == keyScale05),
					L"F17 negative control precondition: scale=1.0 and old scale=0.5 P10 keys must be distinct");

				GrainSplit::Gpu::Splitter splitter;
				struct SplitCleanup { pl_gpu g; GrainSplit::Gpu::Splitter& s; ~SplitCleanup() { s.Release(g); } } splitCleanup{ gpu, splitter };
				GrainSplit::Gpu::Options sopt;
				sopt.seq = 7201u;
				sopt.storage = GrainSplit::Storage::Full;
				const double cu = VpvGpu::CodeUnit(srcTex.tex, frame.repr.bits, 10);
				Assert::IsTrue(splitter.Compute(gpu, dispatch, srcTex.tex, 0, cu, 1.0, GrainSplit::Gpu::BlockFor(1.0), GrainSplit::Params{}, sopt),
					L"F17: scale=1.0 P10 grain split must compute");
				auto p10FrameScale10 = std::make_shared<GrainSplit::Gpu::Frame>(splitter.Out());

				Vpv::Skeleton::OwnerGpuDevice ownerDev(gpu);
				VpSkeleton::SkeletonMemo memo;
				struct MemoCleanup
				{
					Vpv::Skeleton::OwnerGpuDevice& d;
					VpSkeleton::SkeletonMemo& m;
					~MemoCleanup() { m.ReleaseGpuSpots(); d.Release(); }
				} memoCleanup{ ownerDev, memo };
				int hostTag = 0;
				memo.SetHost(&hostTag);
				memo.SetRenderThread(std::this_thread::get_id());
				memo.SetGpuDispatcherPresent(true);
				memo.SetGpuBudget(true, uint64_t(1) << 28);
				memo.SetGpuDevice(&ownerDev);
				VpvTestSupport::ServePlainP11(memo, p11Zero.tex);

				int scale10Hits = 0;
				int scale05Hits = 0;
				VpSkeleton::OwnerFill p10Fill;
				p10Fill.view = true;
				p10Fill.frameScoped = true;
				p10Fill.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
				p10Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool {
					if (req.variant == keyScale10)
					{
						++scale10Hits;
						out.gpu.resource = static_cast<void*>(p10FrameScale10.get());
						out.gpu.keepAlive = p10FrameScale10;
						out.gpu.width = static_cast<uint32_t>(W);
						out.gpu.height = static_cast<uint32_t>(H);
						return true;
					}
					if (req.variant == keyScale05)
						++scale05Hits;
					return false;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(p10Fill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

				VpDebander::Params params;
				params.thresholdCodes = 6.0;
				params.colorDepth = 10;
				params.radiusScale = radiusScale720;
				params.grainGuard = true;
				params.grainSplit = true;
				params.sequence = 7201u;
				params.memo = &memo;

				VpDebander::Module mod;
				struct ModCleanup { pl_gpu g; VpDebander::Module& m; ~ModCleanup() { m.Release(g); } } mc{ gpu, mod };
				pl_frame outFrame{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, frame, params, outFrame), L"F17: VpDebander::Apply must succeed on 720p YCbCr luma");
				Assert::AreEqual(1, scale10Hits, L"F17: 720p YCbCr luma deband must request wide low-band scale >= 1.0");
				Assert::AreEqual(0, scale05Hits, L"F17 negative control: 720p YCbCr luma deband must NOT request narrow 0.5 scale");
				Assert::IsTrue(VpvTestSupport::PauseReason(mod).empty(),
					L"F17: VpDebander must serve the 720p frame using the scale=1.0 P10 split without pausing");
			}

			// ---- Part B (F16): Reverse shadow/highlight JND direction (stronger when V high, gentler when V low) ----
			{
				const int W = 256;
				const int H = 128;
				pl_fmt r32f = pl_find_named_fmt(gpu, "r32f");
				pl_fmt rgba32f = pl_find_named_fmt(gpu, "rgba32f");
				Assert::IsNotNull(r32f);
				Assert::IsNotNull(rgba32f);

				// 8-code step at x = 128 (500 on left, 508 on right) in 10-bit normalized float codes.
				// Base threshold = 6.0 codes:
				//   - High V (shadows, ll.z = 5.0 -> clamp to 1.5x -> thr_local = 9.0 > 8.0): smooths across x = 128.
				//   - Low V  (highlights, ll.z = 0.05 -> clamp to 0.5x -> thr_local = 3.0 < 8.0): preserves x = 128 exact.
				std::vector<float> srcLuma(static_cast<size_t>(W) * H, 500.0f / 1023.0f);
				for (int y = 0; y < H; ++y)
					for (int x = 128; x < W; ++x)
						srcLuma[static_cast<size_t>(y) * W + x] = 508.0f / 1023.0f;

				pl_tex_params tp{};
				tp.w = W; tp.h = H; tp.format = r32f; tp.sampleable = true; tp.initial_data = srcLuma.data();
				TexGuard srcTex(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(srcTex.tex);

				const int rb = RegionEvidence::BlockSizeFor(H);
				const int gw = (W + rb - 1) / rb;
				const int gh = (H + rb - 1) / rb;
				std::vector<float> p12ShadowData(static_cast<size_t>(gw) * gh * 4, 0.0f);
				std::vector<float> p12BrightData(static_cast<size_t>(gw) * gh * 4, 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(gw) * gh; ++i)
				{
					p12ShadowData[i * 4 + 2] = 5.0f;  p12ShadowData[i * 4 + 3] = 1.0f;  // high V -> 1.5x (stronger in shadows)
					p12BrightData[i * 4 + 2] = 0.05f; p12BrightData[i * 4 + 3] = 1.0f;  // low V  -> 0.5x (gentler in bright areas)
				}
				pl_tex_params ltp{};
				ltp.w = gw; ltp.h = gh; ltp.format = rgba32f; ltp.sampleable = true;
				ltp.initial_data = p12ShadowData.data();
				TexGuard p12ShadowTex(gpu, pl_tex_create(gpu, &ltp));
				ltp.initial_data = p12BrightData.data();
				TexGuard p12BrightTex(gpu, pl_tex_create(gpu, &ltp));
				Assert::IsNotNull(p12ShadowTex.tex);
				Assert::IsNotNull(p12BrightTex.tex);

				auto makeYcbcrFrame = [&](pl_tex lumaTex) -> pl_frame {
					pl_frame f{};
					f.num_planes = 1;
					f.planes[0].texture = lumaTex;
					f.planes[0].components = 1;
					f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
					f.repr.sys = PL_COLOR_SYSTEM_BT_709;
					f.repr.levels = PL_COLOR_LEVELS_LIMITED;
					f.repr.bits.sample_depth = 10;
					f.repr.bits.color_depth = 10;
					f.repr.bits.bit_shift = 0;
					f.color = pl_color_space_bt709;
					return f;
				};

				auto downloadCodes = [&](pl_tex tex) -> std::vector<double> {
					pl_tex_params rp{};
					rp.w = tex->params.w; rp.h = tex->params.h; rp.format = tex->params.format;
					rp.host_readable = true; rp.blit_dst = true;
					TexGuard readable(gpu, pl_tex_create(gpu, &rp));
					Assert::IsNotNull(readable.tex);
					pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable.tex;
					pl_tex_blit(gpu, &bp);
					std::vector<float> raw(static_cast<size_t>(rp.w) * rp.h);
					pl_tex_transfer_params dl{}; dl.tex = readable.tex; dl.ptr = raw.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					std::vector<double> out(raw.size());
					for (size_t i = 0; i < raw.size(); ++i)
						out[i] = static_cast<double>(raw[i]) * 1023.0;
					return out;
				};

				Vpv::Skeleton::OwnerGpuDevice ownerDev(gpu);
				VpSkeleton::SkeletonMemo memo;
				struct MemoCleanup
				{
					Vpv::Skeleton::OwnerGpuDevice& d;
					VpSkeleton::SkeletonMemo& m;
					~MemoCleanup() { m.ReleaseGpuSpots(); d.Release(); }
				} memoCleanup{ ownerDev, memo };
				int hostTag = 0;
				memo.SetHost(&hostTag);
				memo.SetRenderThread(std::this_thread::get_id());
				memo.SetGpuDispatcherPresent(true);
				memo.SetGpuBudget(true, uint64_t(1) << 28);
				memo.SetGpuDevice(&ownerDev);

				pl_tex activeP12 = p12ShadowTex.tex;
				VpSkeleton::OwnerFill p12Fill;
				p12Fill.view = true;
				p12Fill.frameScoped = true;
				p12Fill.fill = [&](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					out.gpu.resource = const_cast<void*>(static_cast<const void*>(activeP12));
					out.gpu.width = static_cast<uint32_t>(gw);
					out.gpu.height = static_cast<uint32_t>(gh);
					out.gpu.bytes = 0;
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP12LightLevel, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP12LightLevel), std::move(p12Fill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

				VpDebander::Params p;
				p.thresholdCodes = 6.0;
				p.colorDepth = 10;
				p.radiusScale = 1.0;
				p.grainGuard = false;
				p.grainSplit = false;
				p.memo = &memo;

				VpDebander::Module mod;
				struct ModCleanup { pl_gpu g; VpDebander::Module& m; ~ModCleanup() { m.Release(g); } } mc{ gpu, mod };

				p.sequence = 1601u;
				pl_frame outShadow{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, makeYcbcrFrame(srcTex.tex), p, outShadow), L"F16: shadow P12 Apply must succeed");
				const std::vector<double> codesShadow = downloadCodes(outShadow.planes[0].texture);
				memo.OnSeal(1601u);

				activeP12 = p12BrightTex.tex;
				p.sequence = 1602u;
				pl_frame outBright{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, makeYcbcrFrame(srcTex.tex), p, outBright), L"F16: bright P12 Apply must succeed");
				const std::vector<double> codesBright = downloadCodes(outBright.planes[0].texture);
				memo.OnSeal(1602u);

				double diffShadow = 0.0;
				double diffBright = 0.0;
				for (int y = 24; y < H - 24; ++y)
				{
					diffShadow += std::fabs(codesShadow[static_cast<size_t>(y) * W + 127] - 500.0);
					diffBright += std::fabs(codesBright[static_cast<size_t>(y) * W + 127] - 500.0);
				}
				diffShadow /= static_cast<double>(H - 48);
				diffBright /= static_cast<double>(H - 48);

				Assert::IsTrue(diffShadow > 0.4,
					L"F16: high V (shadows, 1.5x thr = 9.0) must smooth across the 8-code step");
				Assert::IsTrue(diffBright < 0.01,
					L"F16 negative control: low V (bright highlights, 0.5x thr = 3.0) must preserve the 8-code step exact");
				Assert::IsTrue(diffShadow > diffBright + 0.3,
					L"F16: shadow debanding must be strictly stronger than bright-area debanding");

				// Audit D S11 (F16 mid-grey zero point): on a real 100-nit gamma 2.4 limited curve, bright skies
				// around code 480 have raw V ~ 0.29 (which previously dropped to 0.5x -> thr 3.0 and left a 5-code sky
				// band untouched). Dividing V by mid-grey V_mid keeps bright skies near 1.0x so a 5-code sky step
				// debands cleanly while dark ramps (code 144, raw V ~ 1.0) still boost to 1.5x.
				LightLevel::Settings llSdr;
				llSdr.displayWhiteNits = 100.0;
				llSdr.sdrTargetNits = 100.0;
				llSdr.transfer = LightLevel::Transfer::Bt1886;
				LightLevel::Context llCtx;
				llCtx.kind = LightLevel::Context::Sdr;
				llCtx.fullRange = false;
				const LightLevel::Lut sdrLut = LightLevel::Build(llSdr, llCtx);
				const float vSky = static_cast<float>(sdrLut.e[480].V);    // ~0.29 on gamma 2.4 limited
				const float vDark = static_cast<float>(sdrLut.e[144].V);   // ~1.00 on gamma 2.4 limited
				Assert::IsTrue(vSky > 0.2f && vSky < 0.45f, L"F16 precondition: bright sky code 480 raw V < 0.5");
				Assert::IsTrue(vDark > 0.8f, L"F16 precondition: dark ramp code 144 raw V > 0.8");

				std::vector<float> skyStepLuma(static_cast<size_t>(W) * H, 480.0f / 1023.0f);
				for (int y = 0; y < H; ++y)
					for (int x = 128; x < W; ++x)
						skyStepLuma[static_cast<size_t>(y) * W + x] = 485.0f / 1023.0f;   // 5-code sky band step
				tp.initial_data = skyStepLuma.data();
				TexGuard skyStepTex(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(skyStepTex.tex);

				std::vector<float> p12SkyData(static_cast<size_t>(gw) * gh * 4, 0.0f);
				std::vector<float> p12DarkData(static_cast<size_t>(gw) * gh * 4, 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(gw) * gh; ++i)
				{
					p12SkyData[i * 4 + 2] = vSky;   p12SkyData[i * 4 + 3] = 1.0f;
					p12DarkData[i * 4 + 2] = vDark; p12DarkData[i * 4 + 3] = 1.0f;
				}
				ltp.initial_data = p12SkyData.data();
				TexGuard p12SkyTex(gpu, pl_tex_create(gpu, &ltp));
				ltp.initial_data = p12DarkData.data();
				TexGuard p12DarkTex(gpu, pl_tex_create(gpu, &ltp));
				Assert::IsNotNull(p12SkyTex.tex);
				Assert::IsNotNull(p12DarkTex.tex);

				activeP12 = p12SkyTex.tex;
				p.sequence = 1603u;
				pl_frame outSky{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, makeYcbcrFrame(skyStepTex.tex), p, outSky), L"F16: bright sky P12 Apply must succeed");
				const std::vector<double> codesSky = downloadCodes(outSky.planes[0].texture);
				memo.OnSeal(1603u);

				activeP12 = p12DarkTex.tex;
				p.sequence = 1604u;
				pl_frame outDark{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, makeYcbcrFrame(srcTex.tex), p, outDark), L"F16: dark ramp P12 Apply must succeed");
				const std::vector<double> codesDark = downloadCodes(outDark.planes[0].texture);
				memo.OnSeal(1604u);

				double diffSky = 0.0;
				double diffDark = 0.0;
				for (int y = 24; y < H - 24; ++y)
				{
					diffSky += std::fabs(codesSky[static_cast<size_t>(y) * W + 127] - 480.0);
					diffDark += std::fabs(codesDark[static_cast<size_t>(y) * W + 127] - 500.0);
				}
				diffSky /= static_cast<double>(H - 48);
				diffDark /= static_cast<double>(H - 48);

				Assert::IsTrue(diffSky > 0.2,
					L"F16 S11: mid-grey normalized V must deband a 5-code bright-sky step (not collapse to 0.5x)");
				Assert::IsTrue(diffDark > 0.4,
					L"F16 S11: dark ramp (code 144, V ~ 1.0) must still boost to 1.5x and deband the 8-code step");
			}

			// ---- Part C (A9): SkeletonGpuDispatcher tap ring fallback emits no idle Released, yet clears cleanly after Engage ----
			{
				Vpv::Skeleton::SkeletonGpuDispatcher disp(gpu);
				auto findTapRing = [](const std::vector<FallbackCatalog::Decision>& decs) -> const FallbackCatalog::Decision* {
					for (const auto& d : decs)
						if (d.id == "skeleton tap ring")
							return &d;
					return nullptr;
				};
				// 1. Idle (never engaged): must NOT emit a spurious Released("skeleton tap ring") entry.
				const std::vector<FallbackCatalog::Decision> idleDecs = disp.Fallbacks();
				Assert::IsNull(findTapRing(idleDecs),
					L"A9: unengaged SkeletonGpuDispatcher must not emit an idle Released entry for skeleton tap ring");

				// 2. Engage via ring > kMaxTapRing - 1 (raw > 7), then clear via Release() -> emits Released ONCE.
				disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new VpLaneProducts::GrainSplitKernel()));
				const VpSkeleton::Registry reg = VpSkeleton::SkeletonProducts(false);
				VpSkeleton::Graph bigGraph;
				bigGraph.valid = true;
				VpSkeleton::Node n{};
				n.id = VpSkeleton::kP10GrainSplit;
				n.backend = VpSkeleton::Backend::GpuCompute;
				n.ring = static_cast<uint8_t>(Vpv::Skeleton::SkeletonGpuDispatcher::kMaxTapRing + 2u);
				n.livePool = 1u;
				bigGraph.nodes.push_back(n);
				VpSkeleton::TierPlan plan;
				VpSkeleton::TierEntry te{};
				te.id = VpSkeleton::kP10GrainSplit;
				te.backend = VpSkeleton::Backend::GpuCompute;
				te.grant = VpSkeleton::Grant::Lane;
				plan.entries.push_back(te);
				(void)disp.Configure(bigGraph, reg, plan, VpSkeleton::Dims{ 64u, 64u });
				const std::vector<FallbackCatalog::Decision> engDecs = disp.Fallbacks();
				const FallbackCatalog::Decision* eng = findTapRing(engDecs);
				Assert::IsNotNull(eng, L"A9: clamped tap ring must emit an Engaged decision");
				Assert::IsTrue(eng->engaged, L"A9: clamped tap ring decision must be Engaged");

				// 3. Release/clear: emits Released ONCE so an engaged line clears cleanly, then returns to silent idle.
				disp.Release();
				const std::vector<FallbackCatalog::Decision> relDecs = disp.Fallbacks();
				const FallbackCatalog::Decision* rel = findTapRing(relDecs);
				Assert::IsNotNull(rel, L"A9: clearing an engaged tap ring fallback must emit Released once");
				Assert::IsFalse(rel->engaged, L"A9: clearing decision must be Released (engaged == false)");
				const std::vector<FallbackCatalog::Decision> afterDecs = disp.Fallbacks();
				Assert::IsNull(findTapRing(afterDecs), L"A9: subsequent Fallbacks() after release must not repeat idle Released");
			}
		}

		TEST_METHOD(FastObjectResidualRefChromaSnrNoiseFloorGuardF150)
		{
			using namespace FastObjects;

			// 320 x 240 half-res (640 x 480 source px): kMaxMinorAxisFrac * picH = 0.03 * 480 = 14.4 source px,
			// so a compact 3 x 3 half-res (6 x 6 source px) ball cleanly passes Stage A's minor-axis size gate.
			const int W = 320;
			const int H = 240;
			const size_t N = static_cast<size_t>(W) * H;

			// Static background with significant luma grain floor (uniformGrainSigma = 0.02 -> rmsSigmaY >= 0.028)
			// and artificially zero chroma grain floor (uniformChromaGrainSigma = 0.0 -> baseDiffVarCb ~ twoSigmaQ2).
			// A small luma seed at (160, 120) triggers blob extraction; inject a tiny sub-luma-noise chroma fluctuation
			// (dCb = 0.004 << rmsSigmaY). Without F150's localNoiseVarFloor, cbSnr blows up to ~29x; with F150 it stays small and finite.
			std::vector<float> bgY(N, 0.5f);
			std::vector<float> curY(N, 0.5f);
			std::vector<float> bgCb(N, 0.0f);
			std::vector<float> bgCr(N, 0.0f);
			std::vector<float> curCbWeak(N, 0.0f);
			std::vector<float> curCrWeak(N, 0.0f);
			std::vector<float> curCbStrong(N, 0.0f);
			std::vector<float> curCrStrong(N, 0.0f);

			for (int y = 119; y <= 121; ++y)
			{
				for (int x = 159; x <= 161; ++x)
				{
					const size_t idx = static_cast<size_t>(y) * W + static_cast<size_t>(x);
					curY[idx] = 0.68f;        // ~6.4 sigma luma seed so the blob enters chroma SNR integration
					curCbWeak[idx] = 0.004f;  // tiny sub-grain chroma wobble (<< rmsSigmaY ~ 0.028)
					curCrWeak[idx] = 0.004f;
					curCbStrong[idx] = 0.25f; // real strong chroma object (>> rmsSigmaY)
					curCrStrong[idx] = -0.25f;
				}
			}

			Config cfg;
			cfg.enabled = true;
			cfg.enableChromaResidual = true;

			ResidualInput inWeak;
			inWeak.lumaPrev = bgY.data();
			inWeak.lumaCur = curY.data();
			inWeak.lumaNext = bgY.data();
			inWeak.cbPrev = bgCb.data();
			inWeak.cbCur = curCbWeak.data();
			inWeak.cbNext = bgCb.data();
			inWeak.crPrev = bgCr.data();
			inWeak.crCur = curCrWeak.data();
			inWeak.crNext = bgCr.data();
			inWeak.width = W;
			inWeak.height = H;
			inWeak.sourceScale = 2.0f;
			inWeak.camPrevToCur = IdentityHomography();
			inWeak.camCurToNext = IdentityHomography();
			inWeak.camPrevUsable = true;
			inWeak.camNextUsable = true;
			inWeak.uniformGrainSigma = 0.02;
			inWeak.uniformChromaGrainSigma = 0.0;

			ResidualWorkspace ws;
			ResidualOutput outWeak;
			Assert::IsTrue(DetectFastObjectBlobs(cfg, inWeak, ws, outWeak), L"F150: Stage A must execute on weak-chroma input");
			Assert::IsTrue(outWeak.chromaUsed, L"F150: chroma path must be active");
			Assert::IsTrue(outWeak.blobCount >= 1u, L"F150: seeded luma blob must be extracted");
			const BlobCandidate& bWeak = outWeak.blobs[0];
			Assert::IsTrue(std::isfinite(bWeak.intSnr) && std::isfinite(bWeak.lumaIntSnr),
				L"F150: blob SNR must remain strictly finite under zero-mean chroma noise floor");
			Assert::IsTrue(bWeak.intSnr < bWeak.lumaIntSnr + 1.0f,
				L"F150: sub-grain chroma wobble must not inflate intSnr above lumaIntSnr when floored by local luma noise variance");

			// Negative control (same geometry, same zero chroma noise floor, real strong chroma signal):
			// Genuine chroma contrast >> rmsSigmaY MUST still produce a large finite SNR boost.
			ResidualInput inStrong = inWeak;
			inStrong.cbCur = curCbStrong.data();
			inStrong.crCur = curCrStrong.data();

			ResidualOutput outStrong;
			Assert::IsTrue(DetectFastObjectBlobs(cfg, inStrong, ws, outStrong), L"F150 negative control: Stage A must execute on strong-chroma input");
			Assert::IsTrue(outStrong.blobCount >= 1u, L"F150 negative control: strong-chroma blob must be extracted");
			const BlobCandidate& bStrong = outStrong.blobs[0];
			Assert::IsTrue(std::isfinite(bStrong.intSnr), L"F150 negative control: strong-chroma intSnr must be finite");
			Assert::IsTrue(bStrong.intSnr > bStrong.lumaIntSnr + 5.0f,
				L"F150 negative control: real strong chroma object must still substantially boost intSnr");
		}

		// F174 Half B: DejudderWarp frame-trust pass skips the unused coarse brightness histogram
		// (hist_a, hist_b, cut_hist, hist_bins_) when U7_SCENE is active, while keeping it on the
		// standalone !u7Known path (in-test negative control on the exact same textures) and preserving
		// U7 cut detection.
		BEGIN_TEST_METHOD_ATTRIBUTE(F174HalfB_FrameTrustSkipsCoarseHistogramWhenU7SceneActive)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F174HalfB_FrameTrustSkipsCoarseHistogramWhenU7SceneActive)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"F174: WARP GPU fixture failed");
			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu);

			const pl_fmt fmt16 = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE));
			Assert::IsNotNull(fmt16, L"F174: R16 format unavailable");

			const int W = 128, H = 128;
			std::vector<uint16_t> dataA(static_cast<size_t>(W) * H, 0u);
			std::vector<uint16_t> dataB(static_cast<size_t>(W) * H, 0u);
			for (int y = 0; y < H; ++y)
			{
				for (int x = 0; x < W; ++x)
				{
					const int cA = 160 + ((x * 5 + y * 3) % 480);
					const int xShifted = (x + 2 < W) ? (x + 2) : (W - 1);
					const int cB = 160 + ((xShifted * 5 + y * 3) % 480);
					dataA[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(cA << 6);
					dataB[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(cB << 6);
				}
			}

			auto makeLumaTex = [&](const std::vector<uint16_t>& pixels) -> pl_tex {
				pl_tex_params tp{};
				tp.w = W;
				tp.h = H;
				tp.format = fmt16;
				tp.sampleable = true;
				tp.initial_data = pixels.data();
				return pl_tex_create(gpu, &tp);
			};
			pl_tex texA = makeLumaTex(dataA);
			pl_tex texB = makeLumaTex(dataB);
			struct TexGuard
			{
				pl_gpu g;
				pl_tex* a;
				pl_tex* b;
				~TexGuard()
				{
					if (g && a && *a) pl_tex_destroy(g, a);
					if (g && b && *b) pl_tex_destroy(g, b);
				}
			} guard{ gpu, &texA, &texB };
			Assert::IsNotNull(texA);
			Assert::IsNotNull(texB);

			Dejudder::Planes planeA{};
			planeA.luma = texA;
			planeA.sequence = 1u;
			Dejudder::Planes planeB{};
			planeB.luma = texB;
			planeB.sequence = 2u;

			Dejudder::Settings settings{};
			settings.regionalHold = true;
			settings.globalPrior = false;
			settings.fadeMatch = false;
			settings.pictureArea = false;
			settings.hostReadable = true;

			struct DebugLogGuard
			{
				TargetLutGpuFixture& fix;
				explicit DebugLogGuard(TargetLutGpuFixture& f) : fix(f) {}
				void Attach(std::string* sink)
				{
					pl_log_params lp{};
					lp.log_level = PL_LOG_DEBUG;
					lp.log_priv = sink;
					lp.log_cb = [](void* priv, enum pl_log_level, const char* msg) {
						if (priv && msg)
							*static_cast<std::string*>(priv) += std::string(msg) + "\n";
					};
					pl_log_update(fix.Log(), &lp);
				}
				~DebugLogGuard() { fix.CaptureLog(nullptr); }
			} logGuard(fixture);

			// 1. Protected leg: regionalHold=true + U7_SCENE active -> no coarse histogram bindings or code.
			std::string u7Log;
			logGuard.Attach(&u7Log);
			{
				Dejudder::MotionWarp warpU7(fixture.Log(), gpu, settings);
				static bool s_injectCut = false;
				s_injectCut = false;
				warpU7.SetSceneVerdictReader([](uint64_t, bool& cut, bool& fade, const char**) -> bool {
					cut = s_injectCut;
					fade = false;
					return true;
				});
				warpU7.SetSkeletonMemo(nullptr, 2u);
				Assert::IsTrue(warpU7.Estimate(planeA, planeB), L"F174: U7_SCENE Estimate must succeed");
				Assert::AreEqual(uint64_t(1), warpU7.U7SceneHits(), L"F174: U7_SCENE verdict must be consumed");
				Assert::IsTrue(u7Log.find("#define hist_a ") == std::string::npos
					&& u7Log.find("#define hist_b ") == std::string::npos
					&& u7Log.find("#define cut_hist ") == std::string::npos,
					L"F174 Half B: frame-trust pass must skip coarse histogram bindings when U7_SCENE is active");

				// Verify U7 cut still triggers hold cleanly under the guarded shader.
				s_injectCut = true;
				planeB.sequence = 3u;
				warpU7.SetSkeletonMemo(nullptr, 3u);
				Assert::IsTrue(warpU7.Estimate(planeA, planeB), L"F174: U7 cut Estimate must succeed");
				pl_gpu_finish(gpu);
				uint16_t halfPx[4] = { 0x3C00u, 0x3C00u, 0x3C00u, 0x3C00u };
				pl_tex_transfer_params dl{};
				dl.tex = warpU7.FrameTrust();
				dl.ptr = halfPx;
				Assert::IsNotNull(dl.tex);
				Assert::AreEqual(16, dl.tex->params.format->component_depth[0],
					L"F174: FrameTrust is rgba16f");
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"F174: download FrameTrust");
				auto halfToFloat = [](uint16_t h) -> float {
					const uint32_t sign = (static_cast<uint32_t>(h & 0x8000u)) << 16;
					const uint32_t exp = (h >> 10) & 0x1Fu;
					const uint32_t mant = h & 0x03FFu;
					uint32_t bits = sign;
					if (exp == 0u) {
						if (mant != 0u) {
							float v = std::ldexp(static_cast<float>(mant), -24);
							return sign ? -v : v;
						}
					} else if (exp == 31u) {
						bits |= 0x7F800000u | (mant << 13);
					} else {
						bits |= ((exp + 112u) << 23) | (mant << 13);
					}
					float out = 0.0f;
					std::memcpy(&out, &bits, sizeof(out));
					return out;
				};
				Assert::AreEqual(0.0f, halfToFloat(halfPx[0]), 1e-5f, L"F174: U7 cut must report 0.0 trust share");
				Assert::AreEqual(0.0f, halfToFloat(halfPx[1]), 1e-5f, L"F174: U7 cut must report 0.0 strength scale");
			}

			// 2. Negative control (exact same textures & regionalHold=true, but !u7Known):
			//    standalone path MUST still compile and bind hist_a / hist_b / cut_hist.
			std::string standaloneLog;
			logGuard.Attach(&standaloneLog);
			{
				planeB.sequence = 4u;
				Dejudder::MotionWarp warpPlain(fixture.Log(), gpu, settings);
				Assert::IsTrue(warpPlain.Estimate(planeA, planeB), L"F174 negative control: standalone Estimate must succeed");
				pl_gpu_finish(gpu);
				Assert::IsTrue(standaloneLog.find("#define hist_a ") != std::string::npos
					&& standaloneLog.find("#define hist_b ") != std::string::npos
					&& standaloneLog.find("#define cut_hist ") != std::string::npos,
					L"F174 negative control: standalone (!U7_SCENE) frame-trust pass must still bind coarse histogram");
			}
		}

		// A2 / F17: at <=720p (RegionEvidence::BlockSizeFor(h) == 8), lane P10 GrainSplitKernel uses
		// LumaSplitScaleForHeight(h) == 1.0 (B == 16) while lane P11 RegionStatsKernel keeps B == 8.
		// Verify P10 + P11 configure, dispatch, and consume nested P10 bands (BandsUsed() == true) without mismatch.
		BEGIN_TEST_METHOD_ATTRIBUTE(A2_720pNestedBlockGrid_LaneP10AndP11AgreeWithoutMismatch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(A2_720pNestedBlockGrid_LaneP10AndP11AgreeWithoutMismatch)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"A2: WARP GPU fixture failed");
			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu);

			// 128 x 64 exercises the <=720p branch: BlockSizeFor(64) == 8, LumaSplitScaleForHeight(64) == 1.0, BlockFor(1.0) == 16.
			const VpSkeleton::Dims dims{ 128u, 64u };
			Assert::AreEqual(8, RegionEvidence::BlockSizeFor(int(dims.height)), L"precondition: P11 B == 8 for <=720p");
			Assert::AreEqual(1.0, GrainSplit::Gpu::LumaSplitScaleForHeight(int(dims.height)), 0.0, L"precondition: P10 scale == 1.0");
			Assert::AreEqual(16, GrainSplit::Gpu::BlockFor(GrainSplit::Gpu::LumaSplitScaleForHeight(int(dims.height))),
				L"precondition: P10 B == 16");

			// Mirror SkeletonModule::Bundle::MakeRegistry at <=720p (P10 keeps shift 4; P11/P12 use shift 3).
			VpSkeleton::Registry tap = VpLaneProducts::TapFormProducts(VpSkeleton::SkeletonProducts(true), 8);
			std::vector<VpSkeleton::ProductDecl> decls = tap.All();
			for (VpSkeleton::ProductDecl& p : decls)
			{
				if (p.id == VpSkeleton::kP10GrainSplit)
				{
					const size_t n = p.size.termCount < p.size.terms.size() ? size_t(p.size.termCount) : p.size.terms.size();
					for (size_t i = 0; i < n; ++i)
						if (p.size.terms[i].shift == 3u)
							p.size.terms[i].shift = 4u;
				}
			}
			const VpSkeleton::Registry reg(std::move(decls));

			VpSkeleton::ConsumerDecl c;
			c.id = 1;
			VpSkeleton::AddConsume(c, VpSkeleton::kP11RegionBlockStats);
			VpSkeleton::GraphSettings gs;
			gs.dims = dims;
			gs.queueDepth = 4;
			gs.laneLead = 1;
			const VpSkeleton::Graph graph = VpSkeleton::BuildGraph(reg, std::vector<VpSkeleton::ConsumerDecl>{ c }, gs);
			VpSkeleton::TierPlan plan;
			for (VpSkeleton::ProductId id : { VpSkeleton::kP10GrainSplit, VpSkeleton::kP11RegionBlockStats })
			{
				VpSkeleton::TierEntry e;
				e.id = id;
				e.backend = VpSkeleton::Backend::GpuCompute;
				e.grant = VpSkeleton::Grant::Lane;
				plan.entries.push_back(e);
			}

			Vpv::Skeleton::SkeletonGpuDispatcher disp(gpu, true);
			auto* grainKernel = new VpLaneProducts::GrainSplitKernel(GrainSplit::Storage::Compact);
			auto* regionKernel = new VpLaneProducts::RegionStatsKernel();
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(grainKernel));
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(regionKernel));
			Assert::IsTrue(disp.Configure(graph, reg, plan, dims), L"A2: <=720p P10(B=16) + P11(B=8) Configure must succeed");

			const VpSkeleton::Node* n10 = nullptr;
			const VpSkeleton::Node* n11 = nullptr;
			for (const VpSkeleton::Node& n : graph.nodes)
			{
				if (n.id == VpSkeleton::kP10GrainSplit) n10 = &n;
				if (n.id == VpSkeleton::kP11RegionBlockStats) n11 = &n;
			}
			Assert::IsNotNull(n10);
			Assert::IsNotNull(n11);

			std::vector<uint16_t> codes(static_cast<size_t>(dims.width) * dims.height, 0u);
			uint32_t seed = 202612u;
			for (size_t i = 0; i < codes.size(); ++i)
			{
				seed = seed * 1664525u + 1013904223u;
				codes[i] = static_cast<uint16_t>(240 + int((seed >> 16) % 61u));
			}
			const uint64_t seq = uint64_t(n10->ring) * 2u;   // maps cleanly to ringSlot 0 (seq % ring == 0)
			VpSkeleton::SourceFrameView view{};
			view.seq = seq;
			view.luma = codes.data();
			view.width = dims.width;
			view.height = dims.height;
			view.strideSamples = dims.width;
			view.msbShift = 6u;

			VpSkeleton::LaneJobContext job10{};
			job10.node = n10;
			job10.seq = seq;
			job10.ringSlot = 0;
			job10.source = &view;
			const uint32_t steps10 = VpLaneProducts::StepsFor(VpSkeleton::kP10GrainSplit, dims);
			for (uint32_t s = 0; s < steps10; ++s)
				Assert::IsTrue(disp.Dispatch(job10, s, steps10), L"A2: P10 lane step must succeed at <=720p");

			// Confirm P10 produced 8x4 blocks (B=16, scale=1.0).
			const GrainSplit::Gpu::Frame& p10Frame = grainKernel->LastFrame(false);
			Assert::AreEqual(16, p10Frame.B, L"A2: P10 lane frame must use B=16 at <=720p");
			Assert::AreEqual(1.0, p10Frame.scale, 0.0, L"A2: P10 lane frame must use scale=1.0 at <=720p");
			Assert::AreEqual(8, p10Frame.bw, L"A2: P10 block grid width == 128/16 == 8");
			Assert::AreEqual(4, p10Frame.bh, L"A2: P10 block grid height == 64/16 == 4");

			// Run P11 (B=8, grid 16x8) consuming P10's 8x4 nested blocks.
			VpSkeleton::SlotSet set10(VpSkeleton::kP10GrainSplit, uint16_t(n10->ring), uint16_t(n10->livePool));
			VpSkeleton::LaneInputs pins{};
			pins.count = n11->inputCount;
			for (size_t k = 0; k < n11->inputCount; ++k)
			{
				pins.liveIndex[k] = -1;
				pins.seqs[k] = seq;
				pins.sets[k] = (n11->inputs[k].product == VpSkeleton::kP10GrainSplit) ? &set10 : nullptr;
			}
			VpSkeleton::LaneJobContext job11{};
			job11.node = n11;
			job11.seq = seq;
			job11.ringSlot = 0;
			job11.source = &view;
			job11.inputs = &pins;
			Assert::IsTrue(disp.Dispatch(job11, 0, 1), L"A2: P11 lane step must succeed consuming nested P10 B=16 bands");
			Assert::IsTrue(regionKernel->BandsUsed(), L"A2: P11 must accept nested <=720p P10 (B=16) bands without fallback");
			Assert::IsTrue(regionKernel->BandsWhy().empty(), L"A2: P11 BandsWhy must be empty when nested bands succeed");

			// Negative control: P11 without P10 input must visibly report !BandsUsed().
			pins.count = 0;
			job11.seq = seq + 1u;
			view.seq = seq + 1u;
			const uint32_t steps11 = VpLaneProducts::StepsFor(VpSkeleton::kP11RegionBlockStats, dims);
			for (uint32_t s = 0; s < steps11; ++s)
				Assert::IsTrue(disp.Dispatch(job11, s, steps11), L"A2 negative control: P11 without P10 still runs");
			Assert::IsFalse(regionKernel->BandsUsed(), L"A2 negative control: missing P10 must report BandsUsed() == false");
			disp.Release();
			pl_gpu_finish(gpu);
		}
	};
}
