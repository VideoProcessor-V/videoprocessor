// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Audit regression tests (CPU + GpuWarp) with in-test negative controls for:
//   M1-01: MotionAhead::Producer::DrainStagingSets non-discard failure cleanup & pending future release
//   M1-02: occlusion mask slot allocation & MotionWarmupJob interpolator occlusion pre-warm
//   M1-03: 2.39:1 active-picture letterbox clamp & !cropSized RenderedWarp guard
//   M1-04: 2-level 8K lowRes MotionWarp::HasSearchHistory() frameTrust propagation
//   M3-03: FrameInterpolator oriented shutter capsule, 2-leg Impulse trail & mid-corridor Either fill
//   M3-04: RenderedWarp FastObjectWarp capsule warp + origin disocclusion fill (no static holds freeze)
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/ShaderCompileCounter.h>
#include <VP-V/modules/motion/consumers/FrameInterpolator.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/consumers/RenderedWarp.h>
#include <VP-V/modules/motion/estimation/MotionWarmup.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/MotionWarmupJob.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectOverlay.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <libplacebo/cache.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace GroupAMotionWarpTestDetail
	{
		struct OwnedPlCache
		{
			pl_cache cache = nullptr;
			OwnedPlCache()
			{
				pl_cache_params p{};
				cache = pl_cache_create(&p);
			}
			~OwnedPlCache() { pl_cache_destroy(&cache); }
		};

		struct ScopedGpuCache
		{
			pl_gpu gpu = nullptr;
			ScopedGpuCache(pl_gpu g, pl_cache c) : gpu(g) { pl_gpu_set_cache(gpu, c); }
			~ScopedGpuCache() { if (gpu) pl_gpu_set_cache(gpu, nullptr); }
		};

		struct ScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			~ScopedPlTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		};

		inline FastObjects::FastObjectTrack MakeValidTrack(uint32_t id, float cx, float cy, float vx, float vy,
			float radiusPx, float capRadiusPx, float confidence, float streakLenPx = 0.0f, float streakAngleRad = 0.0f)
		{
			FastObjects::FastObjectTrack trk{};
			trk.id = id;
			trk.type = FastObjects::TrajectoryType::LinearGlide;
			trk.state = FastObjects::ValidityState::Valid;
			trk.cx = cx;
			trk.cy = cy;
			trk.vx = vx;
			trk.vy = vy;
			trk.radiusPx = radiusPx;
			trk.streakLenPx = streakLenPx;
			trk.streakAngleRad = streakAngleRad;
			trk.confidence = confidence;
			trk.pairSeconds = 1.0f / 24.0f;
			trk.disocclusionCapsule.x0 = cx;
			trk.disocclusionCapsule.y0 = cy;
			trk.disocclusionCapsule.x1 = cx + vx;
			trk.disocclusionCapsule.y1 = cy + vy;
			trk.disocclusionCapsule.radiusPx = capRadiusPx;
			return trk;
		}

		inline std::vector<float> DownloadRgba32f(pl_gpu gpu, pl_tex tex)
		{
			Assert::IsNotNull(tex);
			std::vector<float> out(static_cast<size_t>(tex->params.w) * static_cast<size_t>(tex->params.h) * 4u, 0.0f);
			pl_tex_transfer_params xfer{};
			xfer.tex = tex;
			xfer.ptr = out.data();
			Assert::IsTrue(pl_tex_download(gpu, &xfer), L"rgba32f pl_tex_download failed");
			return out;
		}
	}

	TEST_CLASS(GroupAMotionWarpCpuAuditFixTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(M101StagingDrainNullContextClearsAllSubmittedSlotsAndAnswersUnavailable)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M101StagingDrainNullContextClearsAllSubmittedSlotsAndAnswersUnavailable)
		{
			MotionAhead::Producer producer;
			const auto res = producer.ProbeStagingDrainOnFailureForTest(nullptr, nullptr, false, -1);
			Assert::IsTrue(res.drainReturn, L"M1-01: null-context DrainStagingSets returns true after clearing ring");
			Assert::AreEqual(static_cast<size_t>(0), res.submittedRemaining, L"M1-01: zero Submitted slots remain");
			Assert::IsTrue(res.slot0Free && res.slot1Free, L"M1-01: both staging slots freed");
			Assert::IsTrue(res.slot1FutureReady, L"M1-01: pending OnDemand future answered without hang");
			Assert::AreEqual(static_cast<int>(MotionAhead::OnDemand::Status::Unavailable), static_cast<int>(res.slot1Status));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M102OcclusionMaskAllocationPolicyAndNegativeControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M102OcclusionMaskAllocationPolicyAndNegativeControl)
		{
			using InterpolationPolicy::Mode;
			Assert::IsFalse(Interpolator::WantEstimateOcclusionMask(false, Mode::Off, false, false),
				L"negative control: pure de-judder with mask/interp/gap-fill all off allocates no mask slot");
			Assert::IsTrue(Interpolator::WantEstimateOcclusionMask(true, Mode::Off, false, false),
				L"explicit occlusionMask allocates mask slot");
			Assert::IsTrue(Interpolator::WantEstimateOcclusionMask(false, Mode::Auto, false, false),
				L"M1-02: interpolation Auto allocates mask slot even with occlusionMask off");
			Assert::IsTrue(Interpolator::WantEstimateOcclusionMask(false, Mode::Always, false, false),
				L"M1-02: interpolation Always allocates mask slot even with occlusionMask off");
			Assert::IsTrue(Interpolator::WantEstimateOcclusionMask(false, Mode::Off, true, false),
				L"M1-02: interpolationFillGaps (default on) allocates mask slot");
			Assert::IsTrue(Interpolator::WantEstimateOcclusionMask(false, Mode::Off, false, true),
				L"M1-02: standalone gap fill allocates mask slot");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M103ActivePictureRectAndGeometryInvalidation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M103ActivePictureRectAndGeometryInvalidation)
		{
			Interpolator::Motion m;
			Assert::IsFalse(m.hasActivePicture);
			Assert::IsFalse(Interpolator::ApplyActivePictureRect(m, false, 1920, 1080, 0, 140, 1920, 940, 1920, 1080),
				L"negative control: unavailable dejudderPicture leaves hasActivePicture false");
			Assert::IsFalse(Interpolator::ApplyActivePictureRect(m, true, 3840, 2160, 0, 280, 3840, 1880, 1920, 1080),
				L"negative control: mismatched raster dimensions rejected");
			Assert::IsFalse(Interpolator::ApplyActivePictureRect(m, true, 1920, 1080, 0, 940, 1920, 140, 1920, 1080),
				L"negative control: inverted rectangle rejected");

			Assert::IsTrue(Interpolator::ApplyActivePictureRect(m, true, 1920, 1080, 0, 140, 1920, 940, 1920, 1080));
			Assert::IsTrue(m.hasActivePicture);
			Assert::AreEqual(0.0f, m.picX0);
			Assert::AreEqual(140.0f, m.picY0);
			Assert::AreEqual(1920.0f, m.picX1);
			Assert::AreEqual(940.0f, m.picY1);

			DejudderRendered::Geometry gA{ { 0.0f, 0.0f, 1920.0f, 1080.0f }, { 0.0f, 0.0f, 1920.0f, 1080.0f } };
			DejudderRendered::Geometry gB = gA;
			Assert::IsTrue(Vpv::MotionHost::SameGeometry(gA, gB));
			gB.hasActiveSourceRect = true;
			gB.activeSourceRect = { 0.0f, 140.0f, 1920.0f, 940.0f };
			Assert::IsFalse(Vpv::MotionHost::SameGeometry(gA, gB),
				L"M1-03: activeSourceRect engagement must invalidate cached geometry equality");
			gA.hasActiveSourceRect = true;
			gA.activeSourceRect = { 0.0f, 132.0f, 1920.0f, 948.0f };
			Assert::IsFalse(Vpv::MotionHost::SameGeometry(gA, gB),
				L"M1-03: differing activeSourceRect bounds must not compare equal");
			gA.activeSourceRect = gB.activeSourceRect;
			Assert::IsTrue(Vpv::MotionHost::SameGeometry(gA, gB));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M303PopulateInterpolatorFastObjectsOrientedCapsuleAndImpulse)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M303PopulateInterpolatorFastObjectsOrientedCapsuleAndImpulse)
		{
			using namespace GroupAMotionWarpTestDetail;
			FastObjects::FastObjectTrackSet ts{};
			ts.hasFrame = true;
			ts.frameIndex = 42u;
			ts.count = 3u;
			// Track 0: Predicted (must be rejected even with high confidence).
			ts.tracks[0] = MakeValidTrack(1u, 30.0f, 30.0f, 20.0f, 0.0f, 4.0f, 5.0f, 0.99f, 12.0f, 0.0f);
			ts.tracks[0].state = FastObjects::ValidityState::Predicted;
			// Track 1: Valid LinearGlide with 16 px shutter streak at 30 deg, confidence 0.75.
			const float angle = 0.5235987756f;
			ts.tracks[1] = MakeValidTrack(2u, 50.0f, 60.0f, 24.0f, 12.0f, 4.0f, 6.0f, 0.75f, 16.0f, angle);
			// Track 2: Valid Impulse bounce at tau = 0.4 from (100, 100) -> vertex (130, 140) -> p1 (160, 100), confidence 0.92.
			ts.tracks[2] = MakeValidTrack(3u, 100.0f, 100.0f, 60.0f, 0.0f, 5.0f, 7.0f, 0.92f, 20.0f, 0.0f);
			ts.tracks[2].type = FastObjects::TrajectoryType::Impulse;
			ts.tracks[2].hasImpulse = true;
			ts.tracks[2].impulseTau = 0.4f;
			ts.tracks[2].impulseX = 130.0f;
			ts.tracks[2].impulseY = 140.0f;

			Interpolator::Motion mPre, mPost;
			Vpv::MotionHost::PopulateInterpolatorFastObjects(&ts, 0.2f, mPre, 42u);
			Vpv::MotionHost::PopulateInterpolatorFastObjects(&ts, 0.8f, mPost, 42u);
			Assert::AreEqual(2, mPre.fastObjectCount, L"Predicted track must be filtered out; 2 Valid tracks kept");

			// Highest confidence (Track 2, 0.92) comes first; pre-bounce leg (30, 40) -> unit (0.6, 0.8) * halfLen 10 = (6, 8).
			Assert::IsTrue(mPre.fastObjects[0].hasImpulse);
			Assert::AreEqual(130.0f, mPre.fastObjects[0].impulseX, 1e-4f);
			Assert::AreEqual(140.0f, mPre.fastObjects[0].impulseY, 1e-4f);
			Assert::AreEqual(6.0f, mPre.fastObjects[0].halfAxisAlphaX, 1e-3f);
			Assert::AreEqual(8.0f, mPre.fastObjects[0].halfAxisAlphaY, 1e-3f);
			// Post-bounce leg (30, -40) -> unit (0.6, -0.8) * halfLen 10 = (6, -8).
			Assert::AreEqual(6.0f, mPost.fastObjects[0].halfAxisAlphaX, 1e-3f);
			Assert::AreEqual(-8.0f, mPost.fastObjects[0].halfAxisAlphaY, 1e-3f);

			// Second entry (Track 1, 0.75): halfLen 8 * (cos 30, sin 30).
			Assert::IsFalse(mPre.fastObjects[1].hasImpulse);
			Assert::AreEqual(8.0f * std::cos(angle), mPre.fastObjects[1].halfAxisAlphaX, 1e-3f);
			Assert::AreEqual(8.0f * std::sin(angle), mPre.fastObjects[1].halfAxisAlphaY, 1e-3f);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M304RenderedWarpPopulateFastObjectsPreservesSubtitleHoldsAndSortsConfidence)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M304RenderedWarpPopulateFastObjectsPreservesSubtitleHoldsAndSortsConfidence)
		{
			using namespace GroupAMotionWarpTestDetail;
			DejudderRendered::Geometry geo{ { 0.0f, 0.0f, 1920.0f, 1080.0f }, { 0.0f, 0.0f, 1920.0f, 1080.0f } };
			geo.holds[0] = { 200.0f, 920.0f, 1720.0f, 1020.0f };
			geo.numHolds = 1;

			FastObjects::FastObjectTrackSet ts{};
			ts.hasFrame = true;
			ts.frameIndex = 99u;
			ts.count = 6u;
			const float confs[5] = { 0.55f, 0.91f, 0.42f, 0.84f, 0.73f };
			for (int i = 0; i < 5; ++i)
				ts.tracks[i] = MakeValidTrack(static_cast<uint32_t>(i + 1), 100.0f * (i + 1), 200.0f, 20.0f, 0.0f, 4.0f, 6.0f, confs[i], 10.0f, 0.0f);
			ts.tracks[5] = MakeValidTrack(6u, 900.0f, 200.0f, 30.0f, 0.0f, 5.0f, 7.0f, 0.99f);
			ts.tracks[5].type = FastObjects::TrajectoryType::Clutter;

			DejudderRendered::PopulateFastObjects(&ts, 99u, 0.5f, geo);
			Assert::AreEqual(1, geo.numHolds, L"M3-04: subtitle holds count must remain untouched");
			Assert::AreEqual(200.0f, geo.holds[0].x0);
			Assert::AreEqual(5, geo.numFastObjects, L"all 5 measured-valid tracks selected within kMaxFastObjects=8 (Clutter 0.99 rejected)");
			// Expected descending confidence order: i=1 (0.91, p0X=200), i=3 (0.84, p0X=400), i=4 (0.73, p0X=500), i=0 (0.55, p0X=100), i=2 (0.42, p0X=300).
			Assert::AreEqual(200.0f, geo.fastObjects[0].p0X, 1e-3f);
			Assert::AreEqual(210.0f, geo.fastObjects[0].pShiftX, 1e-3f);
			Assert::AreEqual(5.0f, geo.fastObjects[0].hShiftX, 1e-3f);
			Assert::AreEqual(400.0f, geo.fastObjects[1].p0X, 1e-3f);
			Assert::AreEqual(500.0f, geo.fastObjects[2].p0X, 1e-3f);
			Assert::AreEqual(100.0f, geo.fastObjects[3].p0X, 1e-3f);
			Assert::AreEqual(300.0f, geo.fastObjects[4].p0X, 1e-3f);

			// Negative control: frameIndex mismatch populates zero fast objects.
			DejudderRendered::PopulateFastObjects(&ts, 100u, 0.5f, geo);
			Assert::AreEqual(0, geo.numFastObjects);
		}
	};

	TEST_CLASS(GroupAMotionWarpGpuAuditFixTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(M101StagingDrainD3d11MapFailureReleasesRemainingSubmittedSlotsWithoutHang)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M101StagingDrainD3d11MapFailureReleasesRemainingSubmittedSlotsWithoutHang)
		{
			CComPtr<ID3D11Device> dev;
			CComPtr<ID3D11DeviceContext> ctx;
			D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
			const HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
				nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"M101StagingDrainD3d11MapFailureReleasesRemainingSubmittedSlotsWithoutHang",
				SUCCEEDED(hr) && dev != nullptr && ctx != nullptr, "Could not create WARP D3D11 device"))
				return;

			MotionAhead::Producer producer;
			// Non-discard failure: slot 0 fails MapAndForwardStagingSet; DrainStagingSets(false, -1) MUST still answer & free slot 1!
			const auto failAll = producer.ProbeStagingDrainOnFailureForTest(dev, ctx, false, -1);
			Assert::IsFalse(failAll.drainReturn, L"M1-01: map failure on slot 0 reports false from DrainStagingSets(false, -1)");
			Assert::AreEqual(static_cast<size_t>(0), failAll.submittedRemaining, L"M1-01: zero wedged Submitted slots remain after non-discard failure");
			Assert::IsTrue(failAll.slot0Free && failAll.slot1Free, L"M1-01: both slot 0 and slot 1 released to Free");
			Assert::IsTrue(failAll.slot1FutureReady, L"M1-01: trailing slot 1 OnDemand future must not hang unanswered");
			Assert::AreEqual(static_cast<int>(MotionAhead::OnDemand::Status::Unavailable), static_cast<int>(failAll.slot1Status));

			// Positive control: discard=true drains both submitted slots cleanly without attempting MapAndForwardStagingSet, answering Late.
			const auto discardAll = producer.ProbeStagingDrainOnFailureForTest(dev, ctx, true, -1);
			Assert::IsTrue(discardAll.drainReturn, L"positive control: discard=true drains cleanly");
			Assert::AreEqual(static_cast<size_t>(0), discardAll.submittedRemaining);
			Assert::IsTrue(discardAll.slot0Free && discardAll.slot1Free && discardAll.slot1FutureReady);
			Assert::AreEqual(static_cast<int>(MotionAhead::OnDemand::Status::Late), static_cast<int>(discardAll.slot1Status));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M102MotionWarmupPrewarmsInterpolatorOcclusionWithoutMaskHook)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M102MotionWarmupPrewarmsInterpolatorOcclusionWithoutMaskHook)
		{
			using namespace GroupAMotionWarpTestDetail;
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"M102MotionWarmupPrewarmsInterpolatorOcclusionWithoutMaskHook",
				fixture.Create(), "Could not create libplacebo D3D11 device"))
				return;

			pl_gpu gpu = fixture.Gpu();
			const int width = 128, height = 64;
			const DejudderFrame fa = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame fb = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - 8, y - 4); },
				[](int x, int y, int c) { return DejudderTexture((x - 4) * 2, y - 4, 7 + c); });
			DejudderGpuPlanes pa, pb;
			UploadDejudderFrame(gpu, fa, pa);
			UploadDejudderFrame(gpu, fb, pb);

			pl_tex_params tp{};
			tp.w = width; tp.h = height;
			tp.format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			tp.renderable = true; tp.host_readable = true;
			ScopedPlTex targetTex{ gpu, pl_tex_create(gpu, &tp) };
			Assert::IsNotNull(targetTex.tex);

			pl_frame srcFrame{};
			srcFrame.num_planes = 2;
			srcFrame.planes[0].texture = pa.planes.luma; srcFrame.planes[0].components = 1; srcFrame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			srcFrame.planes[1].texture = pa.planes.chroma; srcFrame.planes[1].components = 2;
			srcFrame.planes[1].component_mapping[0] = PL_CHANNEL_CB; srcFrame.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			srcFrame.repr.sys = PL_COLOR_SYSTEM_BT_709; srcFrame.repr.levels = PL_COLOR_LEVELS_LIMITED;
			srcFrame.color.primaries = PL_COLOR_PRIM_BT_709; srcFrame.color.transfer = PL_COLOR_TRC_BT_1886;
			pl_frame_set_chroma_location(&srcFrame, PL_CHROMA_LEFT);
			pl_frame dstFrame = TargetLutGpuFixture::MakeRgbFrame(targetTex.tex);
			dstFrame.repr.levels = PL_COLOR_LEVELS_LIMITED; dstFrame.color.transfer = PL_COLOR_TRC_BT_1886;
			pl_render_params rparams = pl_render_fast_params;
			rparams.dither_params = nullptr; rparams.error_diffusion = nullptr;

			VpMotionWarmup::Plan plan;
			plan.luma = { "r16", width, height };
			plan.chroma = { "rg16", width / 2, height };
			plan.matcher = DejudderTestSettings();

			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC adesc{};
			Assert::IsTrue(SUCCEEDED(fixture.Device()->QueryInterface(IID_PPV_ARGS(dxgiDev.GetAddressOf()))));
			Assert::IsTrue(SUCCEEDED(dxgiDev->GetAdapter(adapter.GetAddressOf())));
			Assert::IsTrue(SUCCEEDED(adapter->GetDesc(&adesc)));

			auto runArm = [&](bool warmInterpolator) -> unsigned long long {
				VpMotionWarmup::Contract c;
				c.path = VpMotionWarmup::LumaPath::Yuv;
				c.planeFormats = { "r16", "rg16" };
				c.chromaShiftX = -0.5; c.chromaShiftY = 0.0;
				c.matchWidth = width; c.matchHeight = height;
				c.occlusionMask = false;
				c.interpolator = warmInterpolator;
				c.grain = static_cast<int>(InterpolationPolicy::Grain::Preserve);
				c.targetFormat = tp.format->name;
				c.revision = 1;

				VpMotionWarmup::Job job(srcFrame, dstFrame, rparams, c, plan);
				job.adapter = adesc.AdapterLuid;
				job.featureLevel = fixture.Device()->GetFeatureLevel();
				std::vector<uint8_t> blob;
				bool ok = false;
				std::thread worker([&]() { ok = job.Compile(blob); });
				worker.join();
				Assert::IsTrue(ok && !blob.empty());

				ShaderCompileCounter counter;
				OwnedPlCache shared;
				Assert::IsTrue(counter.AdoptWorkerCache(shared.cache, blob.data(), blob.size()) > 0);
				ScopedGpuCache attach(gpu, shared.cache);

				Dejudder::MotionWarp matcher(fixture.Log(), gpu, plan.matcher);
				Interpolator::FrameInterpolator interp(fixture.Log(), gpu, false);
				interp.SetGrain(InterpolationPolicy::Grain::Preserve);

				const unsigned long long before = static_cast<unsigned long long>(counter.Snapshot().renderCompiles);
				counter.FrameBegin(shared.cache);
				Assert::IsTrue(matcher.Estimate(pa.planes, pa.planes, 0, false));
				Assert::IsTrue(matcher.Estimate(pa.planes, pb.planes, 0, false));
				Assert::IsNotNull(matcher.Occlusion(0), L"M1-02: maskSlot=0 must populate B's occlusion texture");
				Interpolator::Motion mot;
				mot.field = matcher.Field();
				mot.frameTrust = matcher.FrameTrust();
				mot.subField = matcher.SubField();
				mot.occlusionB = matcher.Occlusion(0);
				mot.softOcclusion = true;
				mot.minTrustedShare = matcher.GetSettings().minTrustedShare;
				Dejudder::Planes out;
				Assert::IsTrue(interp.Run(pa.planes, pb.planes, mot, 0.5f, InterpolationPolicy::Fallback::Hold, out));
				pl_gpu_finish(gpu);
				counter.FrameEnd(shared.cache, 1);
				return static_cast<unsigned long long>(counter.Snapshot().renderCompiles) - before;
			};

			Assert::IsTrue(runArm(false) >= 1ull,
				L"negative control: without contract.interpolator, live maskSlot=0 + soft-occlusion interpolator compiles on render thread");
			Assert::AreEqual(0ull, runArm(true),
				L"M1-02: contract.interpolator=true with occlusionMask=false must pre-warm maskSlot=0 and soft-occlusion interpolator (0 render compiles)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M103ActivePictureLetterboxClampAcrossInterpolatorSourceWarpAndRenderedWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M103ActivePictureLetterboxClampAcrossInterpolatorSourceWarpAndRenderedWarp)
		{
			using namespace GroupAMotionWarpTestDetail;
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"M103ActivePictureLetterboxClampAcrossInterpolatorSourceWarpAndRenderedWarp",
				fixture.Create(), "Could not create libplacebo D3D11 device"))
				return;

			pl_gpu gpu = fixture.Gpu();
			const int width = 128, height = 64, barTop = 16, barBot = 48;
			const uint16_t kBarA = 1000u, kBarB = 5000u, kActA = 40000u, kActB = 52000u;

			// 1. FrameInterpolator: vertical pan vy = +12 px (top active rows 16..21 have la.y < 16 outside active picture while lb.y in active picture -> wb = 1.0 -> kActB; bars hold kBarA).
			{
				const DejudderFrame fa = MakeDejudderFrame(width, height,
					[&](int, int y) { return (y < barTop || y >= barBot) ? kBarA : kActA; },
					[&](int, int y, int) { return (y < barTop || y >= barBot) ? kBarA : kActA; });
				const DejudderFrame fb = MakeDejudderFrame(width, height,
					[&](int, int y) { return (y < barTop || y >= barBot) ? kBarB : kActB; },
					[&](int, int y, int) { return (y < barTop || y >= barBot) ? kBarB : kActB; });
				DejudderGpuPlanes pa, pb;
				UploadDejudderFrame(gpu, fa, pa);
				UploadDejudderFrame(gpu, fb, pb);

				InterpolatorField fld;
				MakeInterpolatorField(gpu, width, height, 1.0f,
					[](int, int) { return std::array<float, 4>{ 0.0f, 12.0f, 1.0f, 0.0f }; }, fld);

				Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
				for (auto grainMode : { InterpolationPolicy::Grain::Blend, InterpolationPolicy::Grain::Preserve })
				{
					interp.SetGrain(grainMode);
					Interpolator::Motion motUnclamped = InterpolatorMotion(fld);
					motUnclamped.softOcclusion = false;
					Dejudder::Planes outUnclamped;
					Assert::IsTrue(interp.Run(pa.planes, pb.planes, motUnclamped, 0.5f, InterpolationPolicy::Fallback::Hold, outUnclamped));
					const std::vector<uint16_t> lumaUnclamped = DownloadPlane(gpu, outUnclamped.luma);
					// Negative control: at y = 17 (la.y = 11.5 in top bar kBarA=1000, lb.y = 23.5 in active kActB=52000), unclamped blends bar into active picture (~26500).
					Assert::IsTrue(lumaUnclamped[17u * width + 64u] < 35000u,
						L"negative control: without active-picture clamp, FrameInterpolator bleeds top black bar into active picture");

					Interpolator::Motion motClamped = motUnclamped;
					Assert::IsTrue(Interpolator::ApplyActivePictureRect(motClamped, true, width, height, 0, barTop, width, barBot, width, height));
					Dejudder::Planes outClamped;
					Assert::IsTrue(interp.Run(pa.planes, pb.planes, motClamped, 0.5f, InterpolationPolicy::Fallback::Hold, outClamped));
					const std::vector<uint16_t> lumaClamped = DownloadPlane(gpu, outClamped.luma);

					// Bars hold a0 (kBarA) untouched.
					Assert::AreEqual(int(kBarA), int(lumaClamped[4u * width + 64u]), L"M1-03: top letterbox bar held as a0");
					Assert::AreEqual(int(kBarA), int(lumaClamped[56u * width + 64u]), L"M1-03: bottom letterbox bar held as a0");
					// Entering top border (!aIn && bIn, y=17 -> la.y=11.5 < 16, lb.y=23.5 in [16,48)) uses sb (kActB=52000).
					Assert::IsTrue(std::abs(int(lumaClamped[17u * width + 64u]) - int(kActB)) <= 64,
						L"M1-03: !aIn && bIn selects Frame B active sample with zero bar bleed");
					// Exiting bottom border (aIn && !bIn, y=45 -> la.y=39.5 in [16,48), lb.y=51.5 >= 48) uses sa (kActA=40000).
					Assert::IsTrue(std::abs(int(lumaClamped[45u * width + 64u]) - int(kActA)) <= 64,
						L"M1-03: aIn && !bIn selects Frame A active sample with zero bar bleed");
				}
			}

			// 2. Dejudder::MotionWarp::Warp: textured vertical pan inside [barTop2, barBot2), dark bar code 500 outside.
			{
				const int w2 = 256, h2 = 192, barTop2 = 32, barBot2 = 160;
				auto texVal = [](int x, int y) -> uint16_t {
					return static_cast<uint16_t>(36000u + static_cast<uint32_t>(DejudderTexture(x, y)) / 3u);
				};
				const int dy = 16;
				// Estimate pure vertical pan (0, +16) on full-frame textured pair so both MotionWarp instances share
				// an identical trusted (0, +16) field at row barTop2, then Warp a letterboxed frame with dark bars (500).
				const DejudderFrame faTex = MakeDejudderFrame(w2, h2,
					[&](int x, int y) { return DejudderTexture(x, y); },
					[&](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
				const DejudderFrame fbTex = MakeDejudderFrame(w2, h2,
					[&](int x, int y) { return DejudderTexture(x, y - dy); },
					[&](int x, int y, int c) { return DejudderTexture(x * 2, y - dy, 7 + c); });
				const DejudderFrame faBar = MakeDejudderFrame(w2, h2,
					[&](int x, int y) { return (y < barTop2 || y >= barBot2) ? uint16_t(500u) : texVal(x, y); },
					[&](int x, int y, int) { return (y < barTop2 || y >= barBot2) ? uint16_t(500u) : texVal(x * 2, y); });
				DejudderGpuPlanes paTex, pbTex, paBar;
				UploadDejudderFrame(gpu, faTex, paTex);
				UploadDejudderFrame(gpu, fbTex, pbTex);
				UploadDejudderFrame(gpu, faBar, paBar);

				Dejudder::Settings s = DejudderTestSettings();
				s.holdHysteresis = 1;
				s.holdFeatherPx = 0.0f;
				s.sourceWarpCatmull = true;
				Dejudder::MotionWarp mwNoPic(fixture.Log(), gpu, s), mwPic(fixture.Log(), gpu, s);

				mwNoPic.SetPictureArea(0, 0, 0, 0);
				Assert::IsTrue(mwNoPic.Estimate(paTex.planes, pbTex.planes) && mwNoPic.Estimate(paTex.planes, pbTex.planes));
				Dejudder::Planes wNoPic;
				Assert::IsTrue(mwNoPic.Warp(paBar.planes, 0.5f, wNoPic, true));
				const std::vector<uint16_t> lNoPic = DownloadPlane(gpu, wNoPic.luma);

				mwPic.SetPictureArea(0, barTop2, w2, barBot2);
				Assert::IsTrue(mwPic.Estimate(paTex.planes, pbTex.planes) && mwPic.Estimate(paTex.planes, pbTex.planes));
				Dejudder::Planes wPic;
				Assert::IsTrue(mwPic.Warp(paBar.planes, 0.5f, wPic, true));
				const std::vector<uint16_t> lPic = DownloadPlane(gpu, wPic.luma);

				// Negative control: without SetPictureArea, row barTop2 (y=32, c-shift*vy = 24.5 in bar 500) pulls dark bar codes (< 20000).
				Assert::IsTrue(lNoPic[static_cast<size_t>(barTop2) * w2 + 128u] < 20000u,
					L"negative control: without active picture UV clamp, source Warp samples dark letterbox bar");
				// With SetPictureArea, row barTop2 clamps UV to y=32.5 (>= 34000) and bar row y=8 holds 500 exactly.
				Assert::IsTrue(lPic[static_cast<size_t>(barTop2) * w2 + 128u] >= 34000u,
					L"M1-03: source Warp clamps warped UV to active picture inset by 0.5 texel");
				Assert::AreEqual(500, int(lPic[8u * w2 + 128u]), L"M1-03: source Warp holds pixels outside active picture");
			}

			// 3. DejudderRendered::Warp::Run: !cropSized outer-bar guard + activeSourceRect clamp.
			{
				std::vector<float> cachedRgba(static_cast<size_t>(width) * height * 4u, 0.0f);
				for (int y = 0; y < height; ++y)
					for (int x = 0; x < width; ++x)
					{
						const float v = (y < barTop || y >= barBot) ? 0.02f : 0.85f;
						const size_t idx = (static_cast<size_t>(y) * width + x) * 4u;
						cachedRgba[idx + 0] = v; cachedRgba[idx + 1] = v; cachedRgba[idx + 2] = v; cachedRgba[idx + 3] = 1.0f;
					}
				ScopedPlTex cachedTex{ gpu, MakeFloatTexture(gpu, width, height, cachedRgba) };
				InterpolatorField fld;
				MakeInterpolatorField(gpu, width, height, 1.0f,
					[](int, int) { return std::array<float, 4>{ 0.0f, 12.0f, 1.0f, 0.0f }; }, fld);

				DejudderRendered::Warp rw(fixture.Log(), gpu, true);
				// Negative control: full-frame geometry without activeSourceRect bleeds dark bar (0.02) into y = barTop (16).
				DejudderRendered::Geometry gFull{ { 0.0f, 0.0f, float(width), float(height) }, { 0.0f, 0.0f, float(width), float(height) } };
				pl_tex outFull = nullptr;
				Assert::IsTrue(rw.Run(cachedTex.tex, fld.field, fld.trust, 0.25f, 0.5f, gFull, outFull));
				const std::vector<float> pixFull = DownloadRgba32f(gpu, outFull);
				Assert::IsTrue(pixFull[(static_cast<size_t>(barTop) * width + 64u) * 4u] < 0.3f,
					L"negative control: without activeSourceRect, RenderedWarp samples dark letterbox bar");

				// Protected arm A: activeSourceRect = [0, barTop, width, barBot] on cropSized cache.
				DejudderRendered::Geometry gAct = gFull;
				gAct.hasActiveSourceRect = true;
				gAct.activeSourceRect = { 0.0f, float(barTop), float(width), float(barBot) };
				pl_tex outAct = nullptr;
				Assert::IsTrue(rw.Run(cachedTex.tex, fld.field, fld.trust, 0.25f, 0.5f, gAct, outAct));
				const std::vector<float> pixAct = DownloadRgba32f(gpu, outAct);
				Assert::IsTrue(pixAct[(static_cast<size_t>(barTop) * width + 64u) * 4u] > 0.80f,
					L"M1-03: RenderedWarp active_min+0.5 clamp prevents dark bar bleed into active picture");
				Assert::AreEqual(0.02f, pixAct[(4u * width + 64u) * 4u], 1e-4f, L"M1-03: letterbox bar held untouched");

				// Protected arm B: !cropSized (cached is 128x64 full target, targetCrop is [0, 16, 128, 48]).
				DejudderRendered::Geometry gSub{ { 0.0f, float(barTop), float(width), float(barBot) },
					{ 0.0f, float(barTop), float(width), float(barBot) } };
				pl_tex outSub = nullptr;
				Assert::IsTrue(rw.Run(cachedTex.tex, fld.field, fld.trust, 0.25f, 0.5f, gSub, outSub));
				const std::vector<float> pixSub = DownloadRgba32f(gpu, outSub);
				Assert::IsTrue(pixSub[(static_cast<size_t>(barTop) * width + 64u) * 4u] > 0.80f,
					L"M1-03: !cropSized targetCrop clamps rw_cubic inside [crop_min+0.5, crop_max-0.5]");
				Assert::AreEqual(0.02f, pixSub[(4u * width + 64u) * 4u], 1e-4f,
					L"M1-03: !cropSized pixels outside [crop_min, crop_max) hold cached texel");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M104TwoLevel8kLowResHasSearchHistoryPropagatesFrameTrust)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M104TwoLevel8kLowResHasSearchHistoryPropagatesFrameTrust)
		{
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"M104TwoLevel8kLowResHasSearchHistoryPropagatesFrameTrust",
				fixture.Create(), "Could not create libplacebo D3D11 device"))
				return;

			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			// height = 3072 -> outer HalvesForSearch() (3072^2 >= 2*1080^2) -> inner height = 1536 -> inner HalvesForSearch() (1536^2 = 2,359,296 >= 2,332,800) -> leaf 768.
			const int width = 512, height = 3072;
			const DejudderFrame fa = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame fb = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - 8, y - 16); },
				[](int x, int y, int c) { return DejudderTexture((x - 4) * 2, y - 16, 7 + c); });
			DejudderGpuPlanes pa, pb;
			UploadDejudderFrame(gpu, fa, pa);
			UploadDejudderFrame(gpu, fb, pb);

			Dejudder::Settings s = DejudderTestSettings();
			s.estCandidates = true;
			s.estGate = true;
			s.lowRes = true;
			s.lowResAll = false;
			s.hostReadable = true;
			Dejudder::MotionWarp warp8k(fixture.Log(), gpu, s);

			// Negative control / initial state: no search history before first Estimate.
			Assert::IsFalse(warp8k.HasSearchHistory(), L"precondition: HasSearchHistory() must be false before Estimate 1");

			Assert::IsTrue(warp8k.Estimate(pa.planes, pb.planes), L"Estimate 1 on 2-level lowRes (3072 lines) failed");
			Assert::IsTrue(warp8k.HasSearchHistory(),
				L"M1-04: HasSearchHistory() must recurse through intermediate lowRes inner to leaf searcher after Estimate 1");

			Assert::IsTrue(warp8k.Estimate(pa.planes, pb.planes), L"Estimate 2 on 2-level lowRes (propagating frameTrust) failed");
			pl_tex trustTex = warp8k.FrameTrust();
			Assert::IsNotNull(trustTex);
			Assert::IsTrue(trustTex->params.w == 1 && trustTex->params.h == 1 && trustTex->params.format != nullptr);
			std::vector<uint8_t> trustRaw(trustTex->params.format->texel_size, 0u);
			pl_tex_transfer_params ttp{};
			ttp.tex = trustTex;
			ttp.ptr = trustRaw.data();
			Assert::IsTrue(pl_tex_download(gpu, &ttp), L"pl_tex_download(FrameTrust) failed");
			float trustVal = 0.0f;
			if (trustRaw.size() == 16u)
			{
				std::memcpy(&trustVal, trustRaw.data(), sizeof(float));
			}
			else if (trustRaw.size() == 8u)
			{
				uint16_t h0 = 0u;
				std::memcpy(&h0, trustRaw.data(), sizeof(uint16_t));
				trustVal = HalfBits(h0);
			}
			else
			{
				Assert::Fail(L"Unexpected FrameTrust texel_size");
			}
			Assert::IsTrue(std::isfinite(trustVal) && trustVal > 0.5f,
				L"M1-04: 2-level 8K lowRes Estimate 2 must produce finite high frameTrust without uninitialized read");

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M303InterpolatorOrientedShutterCapsuleImpulseTrailAndMidCorridorEitherFill)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M303InterpolatorOrientedShutterCapsuleImpulseTrailAndMidCorridorEitherFill)
		{
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"M303InterpolatorOrientedShutterCapsuleImpulseTrailAndMidCorridorEitherFill",
				fixture.Create(), "Could not create libplacebo D3D11 device"))
				return;

			pl_gpu gpu = fixture.Gpu();
			const int width = 160, height = 96;
			const uint16_t kBgA = 12000u, kBgB = 22000u, kBall = 60000u, kPoison = 2000u;

			// Frame A: horizontally streaked ball at p0=(32, 48) with minor radius 3, halfChord=(7, 0) (total x span [22..42], y [45..51]).
			// Also place poison band at y in [10..20] so bad block vector vy=-36 pulls kPoison=2000 if fo_sample returns 0!
			auto inStreak = [](int x, int y, float cx, float cy) {
				const float clampedX = (std::max)(cx - 7.0f, (std::min)(cx + 7.0f, x + 0.5f));
				const float dx = (x + 0.5f) - clampedX, dy = (y + 0.5f) - cy;
				return (dx * dx + dy * dy) <= 9.0f;
			};
			// Frame B: ball after V-bounce at pImp=(80, 76) lands at p1=(128, 48).
			const DejudderFrame fa = MakeDejudderFrame(width, height,
				[&](int x, int y) { return (y >= 8 && y < 20) ? kPoison : (inStreak(x, y, 32.0f, 48.0f) ? kBall : kBgA); },
				[&](int, int, int) { return uint16_t(32768u); });
			const DejudderFrame fb = MakeDejudderFrame(width, height,
				[&](int x, int y) { return (y >= 8 && y < 20) ? kPoison : (inStreak(x, y, 128.0f, 48.0f) ? kBall : kBgB); },
				[&](int, int, int) { return uint16_t(32768u); });
			DejudderGpuPlanes pa, pb;
			UploadDejudderFrame(gpu, fa, pa);
			UploadDejudderFrame(gpu, fb, pb);

			// Poison block field: trusted vector (0, 60) so at t=0.4, lp - 0.4*(0,60) = lp - (0,24); for y=36..40 that samples y=12..16 (kPoison=2000) unless fo_sample handles it!
			InterpolatorField poisonField;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[](int, int) { return std::array<float, 4>{ 0.0f, 60.0f, 1.0f, 0.0f }; }, poisonField);

			Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
			interp.SetGrain(InterpolationPolicy::Grain::Blend);

			// At t = 0.25 on 2-leg bounce (p0=(32,48) -> pImp=(80,68) at tau=0.5 -> p1=(128,48)): pos(0.25) = (56, 58).
			Interpolator::Motion mot = InterpolatorMotion(poisonField);
			mot.fastObjectCount = 1;
			auto& fo = mot.fastObjects[0];
			fo.posX = 56.0f; fo.posY = 58.0f;
			fo.radiusPx = 3.0f;
			fo.p0X = 32.0f; fo.p0Y = 48.0f;
			fo.p1X = 128.0f; fo.p1Y = 48.0f;
			fo.toPrevX = 32.0f - 56.0f; fo.toPrevY = 48.0f - 58.0f;
			fo.toNextX = 128.0f - 56.0f; fo.toNextY = 48.0f - 58.0f;
			fo.capRadiusPx = 5.0f;
			fo.halfAxisAlphaX = 7.0f; fo.halfAxisAlphaY = 0.0f;
			fo.hasImpulse = true; fo.impulseX = 80.0f; fo.impulseY = 68.0f;

			Dejudder::Planes outFixed;
			Assert::IsTrue(interp.Run(pa.planes, pb.planes, mot, 0.25f, InterpolationPolicy::Fallback::Hold, outFixed));
			const std::vector<uint16_t> lFixed = DownloadPlane(gpu, outFixed.luma);

			// (i) Blur-wing pixel at (63, 58): |dx| = 7.5 > radius 3.0, but within capsule [49..63] +- 3 -> warps kBall (60000)!
			Assert::IsTrue(lFixed[58u * width + 63u] > 55000u,
				L"M3-03: shutter-wing pixel inside oriented capsule must warp ball (foHit == 1)");
			// Negative control: zeroing halfAxisAlpha misses the wing at (63, 58).
			Interpolator::Motion motCircle = mot;
			motCircle.fastObjects[0].halfAxisAlphaX = 0.0f;
			Dejudder::Planes outCircle;
			Assert::IsTrue(interp.Run(pa.planes, pb.planes, motCircle, 0.25f, InterpolationPolicy::Fallback::Hold, outCircle));
			const std::vector<uint16_t> lCircle = DownloadPlane(gpu, outCircle.luma);
			Assert::IsTrue(lCircle[58u * width + 63u] < 30000u,
				L"negative control: unoriented circle misses shutter-streak wing");

			// (ii) Mid-corridor bounce vertex (80, 67): far from straight chord y=48 (19 px away > capRadius 5!), on 2-leg impulse vertex (!u0 && !u1 -> anyEither).
			// At phase 0.25 (< 0.5), returns 3 -> fills clean kBgA (12000); at phase 0.75 (> 0.5), returns 2 -> fills clean kBgB (22000).
			Assert::AreEqual(int(kBgA), int(lFixed[67u * width + 80u]),
				L"M3-03: 2-leg impulse mid-corridor pixel (!u0 && !u1) at t=0.25 must fill from nearer Frame A (kBgA)");
			Dejudder::Planes outLate;
			mot.fastObjects[0].posX = 104.0f; mot.fastObjects[0].posY = 58.0f;
			mot.fastObjects[0].toPrevX = 32.0f - 104.0f; mot.fastObjects[0].toPrevY = 48.0f - 58.0f;
			mot.fastObjects[0].toNextX = 128.0f - 104.0f; mot.fastObjects[0].toNextY = 48.0f - 58.0f;
			Assert::IsTrue(interp.Run(pa.planes, pb.planes, mot, 0.75f, InterpolationPolicy::Fallback::Hold, outLate));
			const std::vector<uint16_t> lLate = DownloadPlane(gpu, outLate.luma);
			Assert::AreEqual(int(kBgB), int(lLate[67u * width + 80u]),
				L"M3-03: 2-leg impulse mid-corridor pixel (!u0 && !u1) at t=0.75 must fill from nearer Frame B (kBgB)");

			// Negative control for 2-leg impulse: with hasImpulse = false, (80, 67) misses straight chord y=48 and falls back to poisoned block vector!
			Interpolator::Motion motStraight = mot;
			motStraight.fastObjects[0].hasImpulse = false;
			Dejudder::Planes outStraight;
			Assert::IsTrue(interp.Run(pa.planes, pb.planes, motStraight, 0.75f, InterpolationPolicy::Fallback::Hold, outStraight));
			const std::vector<uint16_t> lStraight = DownloadPlane(gpu, outStraight.luma);
			Assert::AreNotEqual(int(kBgB), int(lStraight[67u * width + 80u]),
				L"negative control: straight chord misses 2-leg bounce vertex corridor");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M304RenderedWarpFastObjectCapsuleWarpsBallAndFillsOriginDisocclusion)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M304RenderedWarpFastObjectCapsuleWarpsBallAndFillsOriginDisocclusion)
		{
			using namespace GroupAMotionWarpTestDetail;
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"M304RenderedWarpFastObjectCapsuleWarpsBallAndFillsOriginDisocclusion",
				fixture.Create(), "Could not create libplacebo D3D11 device"))
				return;

			pl_gpu gpu = fixture.Gpu();
			const int width = 128, height = 64;
			// Cached Frame A: green turf (0.20) everywhere except bright white streaked ball (0.95) at p0=(36, 32) with radius=3, halfChord=(5, 0).
			std::vector<float> cachedRgba(static_cast<size_t>(width) * height * 4u, 0.0f);
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < width; ++x)
				{
					const float cx = (std::max)(31.0f, (std::min)(41.0f, x + 0.5f));
					const float dx = (x + 0.5f) - cx, dy = (y + 0.5f) - 32.0f;
					const float v = (dx * dx + dy * dy <= 9.0f) ? 0.95f : 0.20f;
					const size_t i = (static_cast<size_t>(y) * width + x) * 4u;
					cachedRgba[i + 0] = v; cachedRgba[i + 1] = v; cachedRgba[i + 2] = v; cachedRgba[i + 3] = 1.0f;
				}
			ScopedPlTex cachedTex{ gpu, MakeFloatTexture(gpu, width, height, cachedRgba) };
			// Block matcher missed the small fast ball: zero vectors everywhere.
			InterpolatorField zeroField;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[](int, int) { return std::array<float, 4>{ 0.0f, 0.0f, 1.0f, 0.0f }; }, zeroField);

			FastObjects::FastObjectTrackSet ts{};
			ts.hasFrame = true;
			ts.frameIndex = 7u;
			ts.count = 1u;
			ts.tracks[0] = MakeValidTrack(1u, 36.0f, 32.0f, 48.0f, 0.0f, 3.0f, 4.0f, 0.95f, 10.0f, 0.0f);

			DejudderRendered::Warp rw(fixture.Log(), gpu, true);
			DejudderRendered::Geometry geo{ { 0.0f, 0.0f, float(width), float(height) }, { 0.0f, 0.0f, float(width), float(height) } };

			// Negative control (old behavior: static rectangular hold spanning p0..pos): ball freezes at p0=(36,32) and never reaches pos=(60,32)!
			DejudderRendered::Geometry geoHold = geo;
			geoHold.holds[0] = { 28.0f, 26.0f, 68.0f, 38.0f };
			geoHold.numHolds = 1;
			pl_tex outHold = nullptr;
			Assert::IsTrue(rw.Run(cachedTex.tex, zeroField.field, zeroField.trust, 0.25f, 0.5f, geoHold, outHold));
			const std::vector<float> pixHold = DownloadRgba32f(gpu, outHold);
			Assert::IsTrue(pixHold[(32u * width + 60u) * 4u] < 0.30f && pixHold[(32u * width + 36u) * 4u] > 0.90f,
				L"negative control: static rectangular hold freezes ball at p0 and leaves pos(0.5) empty");

			// M3-04 fix: PopulateFastObjects warps capsule + wings from p0=(36,32) to pos(0.5)=(60,32) and fills p0=(36,32) with clean adjacent turf (0.20)!
			DejudderRendered::PopulateFastObjects(&ts, 7u, 0.5f, geo);
			Assert::AreEqual(0, geo.numHolds);
			Assert::AreEqual(1, geo.numFastObjects);
			pl_tex outFo = nullptr;
			Assert::IsTrue(rw.Run(cachedTex.tex, zeroField.field, zeroField.trust, 0.25f, 0.5f, geo, outFo));
			const std::vector<float> pixFo = DownloadRgba32f(gpu, outFo);

			Assert::IsTrue(pixFo[(32u * width + 60u) * 4u] > 0.90f,
				L"M3-04: ball center warped smoothly to pos(shift)=(60, 32)");
			Assert::IsTrue(pixFo[(32u * width + 65u) * 4u] > 0.90f,
				L"M3-04: shutter blur wing (+5 px) warped smoothly with ball capsule");
			Assert::IsTrue(pixFo[(32u * width + 36u) * 4u] < 0.30f,
				L"M3-04: Frame-A origin p0=(36, 32) disocclusion filled with clean adjacent turf (no duplicate ghost ball)");
		}

  BEGIN_TEST_METHOD_ATTRIBUTE(P108AndP202PreserveActiveClampCatmullBorderTapClampAndFlippedCropWarp)
   TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
  END_TEST_METHOD_ATTRIBUTE()
  TEST_METHOD(P108AndP202PreserveActiveClampCatmullBorderTapClampAndFlippedCropWarp)
  {
   using namespace GroupAMotionWarpTestDetail;
   TargetLutGpuFixture fixture;
   if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
    "P108AndP202PreserveActiveClampCatmullBorderTapClampAndFlippedCropWarp",
    fixture.Create(), "Could not create libplacebo D3D11 device"))
    return;
   pl_gpu gpu = fixture.Gpu();
   const int width = 128, height = 64, barTop = 16, barBot = 48;
   {
    const uint16_t kBar = 1000u, kAct = 40000u;
    const DejudderFrame fa = MakeDejudderFrame(width, height,
     [&](int, int y) { return (y < barTop || y >= barBot) ? kBar : kAct; },
     [&](int, int y, int) { return (y < barTop || y >= barBot) ? kBar : kAct; });
    DejudderGpuPlanes pa, pb;
    UploadDejudderFrame(gpu, fa, pa); UploadDejudderFrame(gpu, fa, pb);
    InterpolatorField subFld;
    MakeInterpolatorField(gpu, width, height, 1.0f,
     [](int, int) { return std::array<float, 4>{ 0.0f, 0.75f, 1.0f, 0.0f }; }, subFld);
    Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
    interp.SetGrain(InterpolationPolicy::Grain::Preserve);
    Interpolator::Motion motUnclamped = InterpolatorMotion(subFld);
    motUnclamped.softOcclusion = false;
    Dejudder::Planes outU, outC;
    Assert::IsTrue(interp.Run(pa.planes, pb.planes, motUnclamped, 0.5f, InterpolationPolicy::Fallback::Hold, outU));
    Assert::IsTrue(DownloadPlane(gpu, outU.luma)[static_cast<size_t>(barTop) * width + 64u] > 41000u);
    Interpolator::Motion motC = motUnclamped;
    Assert::IsTrue(Interpolator::ApplyActivePictureRect(motC, true, width, height, 0, barTop, width, barBot, width, height));
    motC.fastObjectCount = 1;
    motC.fastObjects[0].posX = 32.0f; motC.fastObjects[0].posY = 26.0f;
    motC.fastObjects[0].toPrevY = -16.0f; motC.fastObjects[0].toNextY = 16.0f;
    motC.fastObjects[0].p0X = 32.0f; motC.fastObjects[0].p0Y = 10.0f;
    motC.fastObjects[0].p1X = 32.0f; motC.fastObjects[0].p1Y = 42.0f;
    motC.fastObjects[0].radiusPx = 4.0f; motC.fastObjects[0].capRadiusPx = 5.0f;
    Assert::IsTrue(interp.Run(pa.planes, pb.planes, motC, 0.5f, InterpolationPolicy::Fallback::Hold, outC));
    const std::vector<uint16_t> lC = DownloadPlane(gpu, outC.luma);
    Assert::IsTrue(std::abs(int(lC[static_cast<size_t>(barTop) * width + 64u]) - int(kAct)) <= 8);
    Assert::IsTrue(std::abs(int(lC[18u * width + 32u]) - int(kAct)) <= 8);
    Assert::IsTrue(std::abs(int(lC[26u * width + 32u]) - int(kAct)) <= 8);
   }
   {
    std::vector<float> cachedRgba(static_cast<size_t>(width) * height * 4u, 0.0f);
    for (int y = 0; y < height; ++y)
     for (int x = 0; x < width; ++x)
     {
      const float v = (y < barTop || y >= barBot) ? 0.02f : 0.85f;
      const size_t i = (static_cast<size_t>(y) * width + x) * 4u;
      cachedRgba[i] = v; cachedRgba[i + 1] = v; cachedRgba[i + 2] = v; cachedRgba[i + 3] = 1.0f;
     }
    ScopedPlTex cachedTex{ gpu, MakeFloatTexture(gpu, width, height, cachedRgba) };
    InterpolatorField subFld;
    MakeInterpolatorField(gpu, width, height, 1.0f,
     [](int, int) { return std::array<float, 4>{ 0.0f, -0.75f, 1.0f, 0.0f }; }, subFld);
    DejudderRendered::Warp rw(fixture.Log(), gpu, true);
    DejudderRendered::Geometry gFull{ { 0.0f, 0.0f, float(width), float(height) }, { 0.0f, 0.0f, float(width), float(height) } };
    pl_tex outNo = nullptr, outYes = nullptr;
    Assert::IsTrue(rw.Run(cachedTex.tex, subFld.field, subFld.trust, 0.25f, 0.5f, gFull, outNo));
    Assert::IsTrue(DownloadRgba32f(gpu, outNo)[(static_cast<size_t>(barTop) * width + 64u) * 4u] > 0.89f);
    DejudderRendered::Geometry gAct = gFull;
    gAct.hasActiveSourceRect = true; gAct.activeSourceRect = { 0.0f, float(barTop), float(width), float(barBot) };
    Assert::IsTrue(rw.Run(cachedTex.tex, subFld.field, subFld.trust, 0.25f, 0.5f, gAct, outYes));
    Assert::AreEqual(0.85f, DownloadRgba32f(gpu, outYes)[(static_cast<size_t>(barTop) * width + 64u) * 4u], 1e-4f);

    const int w2 = 256, h2 = 192, bt2 = 32, bb2 = 160;
    const DejudderFrame faT = MakeDejudderFrame(w2, h2, [](int x, int y) { return DejudderTexture(x, y); }, [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
    const DejudderFrame fbT = MakeDejudderFrame(w2, h2, [](int x, int y) { return DejudderTexture(x, y + 6); }, [](int x, int y, int c) { return DejudderTexture(x * 2, y + 6, 7 + c); });
    const DejudderFrame faB = MakeDejudderFrame(w2, h2, [&](int, int y) { return (y < bt2 || y >= bb2) ? uint16_t(500u) : uint16_t(40000u); }, [&](int, int y, int) { return (y < bt2 || y >= bb2) ? uint16_t(500u) : uint16_t(40000u); });
    DejudderGpuPlanes paT, pbT, paB;
    UploadDejudderFrame(gpu, faT, paT); UploadDejudderFrame(gpu, fbT, pbT); UploadDejudderFrame(gpu, faB, paB);
    Dejudder::Settings sw = DejudderTestSettings();
    sw.holdHysteresis = 1; sw.holdFeatherPx = 0.0f; sw.sourceWarpCatmull = true;
    Dejudder::MotionWarp mwNo(fixture.Log(), gpu, sw), mwYes(fixture.Log(), gpu, sw);
    mwNo.SetPictureArea(0, 0, 0, 0); mwYes.SetPictureArea(0, bt2, w2, bb2);
    Assert::IsTrue(mwNo.Estimate(paT.planes, pbT.planes) && mwNo.Estimate(paT.planes, pbT.planes));
    Assert::IsTrue(mwYes.Estimate(paT.planes, pbT.planes) && mwYes.Estimate(paT.planes, pbT.planes));
    Dejudder::Planes wNo, wYes;
    Assert::IsTrue(mwNo.Warp(paB.planes, 0.0625f, wNo, true) && mwYes.Warp(paB.planes, 0.0625f, wYes, true));
    Assert::IsTrue(DownloadPlane(gpu, wNo.luma)[static_cast<size_t>(bt2) * w2 + 128u] > 41500u);
    Assert::IsTrue(std::abs(int(DownloadPlane(gpu, wYes.luma)[static_cast<size_t>(bt2) * w2 + 128u]) - 40000) <= 8);
   }
   {
    std::vector<float> rampRgba(static_cast<size_t>(width) * height * 4u, 0.0f);
    for (int y = 0; y < height; ++y)
     for (int x = 0; x < width; ++x)
     {
      const float v = 0.10f + 0.80f * (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
      const size_t i = (static_cast<size_t>(y) * width + x) * 4u;
      rampRgba[i] = v; rampRgba[i + 1] = v; rampRgba[i + 2] = v; rampRgba[i + 3] = 1.0f;
     }
    ScopedPlTex rampTex{ gpu, MakeFloatTexture(gpu, width, height, rampRgba) };
    InterpolatorField panFld;
    MakeInterpolatorField(gpu, width, height, 1.0f,
     [](int, int) { return std::array<float, 4>{ 16.0f, 0.0f, 1.0f, 0.0f }; }, panFld);
    Dejudder::Settings fs = DejudderTestSettings(); fs.holdFeatherPx = 4.0f;
    DejudderRendered::Geometry gFlip{};
    gFlip.sourceCrop = { 16.0f, 0.0f, 112.0f, float(height) };
    gFlip.targetCrop = { 112.0f, 0.0f, 16.0f, float(height) };
    gFlip.hasActiveSourceRect = true; gFlip.activeSourceRect = { 16.0f, float(barTop), 112.0f, float(barBot) };
    DejudderRendered::Warp rwFlip(fixture.Log(), gpu, true);
    pl_tex outFlip = nullptr, vecTex = nullptr;
    Assert::IsTrue(rwFlip.Run(rampTex.tex, panFld.field, panFld.trust, 0.25f, 0.5f, gFlip, outFlip, nullptr, &fs));
    Assert::AreEqual(0.10f + 0.80f * 72.5f / float(width), DownloadRgba32f(gpu, outFlip)[(32u * width + 64u) * 4u], 2e-3f);
    DejudderRendered::VectorField vfFlip(fixture.Log(), gpu, true);
    Assert::IsTrue(vfFlip.Run(panFld.field, panFld.trust, 0.25f, 0.5f, gFlip, width, height, vecTex, nullptr, &fs));
    const int bw = DejudderRendered::VectorField::Blocks(width), bh = DejudderRendered::VectorField::Blocks(height);
    std::vector<uint16_t> halfs(static_cast<size_t>(bw) * bh * 4u, 0u);
    pl_tex_transfer_params dl{}; dl.tex = vecTex; dl.ptr = halfs.data();
    Assert::IsTrue(pl_tex_download(gpu, &dl));
    Assert::AreEqual(-8.0f, HalfBits(halfs[(2u * bw + 4u) * 4u]), 0.05f);
    Assert::AreEqual(0.0f, HalfBits(halfs[(0u * bw + 4u) * 4u]), 1e-4f);
   }
  }
	};
}
