// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V GPU hook tests (moved out of Bill's LibplaceboLutParserTests.cpp; test names unchanged).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/motion/estimation/global_model/CameraGuidanceGpu.h>
#include <VP-V/modules/scaling/geometry/NlsRetryHooks.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTypes.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/motion/estimation/MatcherSettings.h>
#include <fstream>

namespace VideoProcessorTest
{
	namespace DejudderHookTestDetail
	{
		struct PlTexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex* tex = nullptr;
			PlTexGuard(pl_gpu g, pl_tex* t) : gpu(g), tex(t) {}
			PlTexGuard(const PlTexGuard&) = delete;
			PlTexGuard& operator=(const PlTexGuard&) = delete;
			~PlTexGuard() { if (gpu && tex && *tex) pl_tex_destroy(gpu, tex); }
		};

		struct ScopedLogCapture
		{
			TargetLutGpuFixture& fixture;
			bool active = true;
			ScopedLogCapture(TargetLutGpuFixture& f, std::string& log) : fixture(f) { fixture.CaptureLog(&log); }
			ScopedLogCapture(const ScopedLogCapture&) = delete;
			ScopedLogCapture& operator=(const ScopedLogCapture&) = delete;
			void Stop()
			{
				if (active)
				{
					fixture.CaptureLog(nullptr);
					active = false;
				}
			}
			~ScopedLogCapture() { Stop(); }
		};
	}

	TEST_CLASS(DejudderHookTests)
	{
	public:


        // Hunt 2 10-layout T6 (M1): a failing NLS hook makes libplacebo draw a plain stretch
        // into the NLS screen rectangle; the de-judder cache copied that picture at
        // PRE_OUTPUT. The recovery's redraw into the linear fit must leave no cached picture
        // (the renderer invalidates the cache in the fallback, so this frame's extras hold).
        // Without the invalidation the stale full-width stretch stays cached (the defect).
        BEGIN_TEST_METHOD_ATTRIBUTE(NlsHookFailureRetryLeavesNoStaleDejudderCache)
            TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
        END_TEST_METHOD_ATTRIBUTE()
        TEST_METHOD(NlsHookFailureRetryLeavesNoStaleDejudderCache) {
            TargetLutGpuFixture fixture;Assert::IsTrue(fixture.Create());
            const pl_gpu gpu=fixture.Gpu();
            const pl_fmt format=pl_find_fmt(gpu,PL_FMT_UNORM,4,8,8,static_cast<pl_fmt_caps>(
                PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_HOST_READABLE|PL_FMT_CAP_BLITTABLE));
            Assert::IsNotNull(format);
            std::vector<RgbaPixel> white(16*16,RgbaPixel{255,255,255,255});
            pl_tex_params sourceParams{};sourceParams.w=16;sourceParams.h=16;sourceParams.format=format;
            sourceParams.sampleable=true;sourceParams.initial_data=white.data();
            pl_tex source=pl_tex_create(gpu,&sourceParams);
            DejudderHookTestDetail::PlTexGuard sourceGuard(gpu,&source);
            Assert::IsNotNull(source);
            pl_tex_params targetParams{};targetParams.w=32;targetParams.h=16;targetParams.format=format;
            targetParams.renderable=true;targetParams.host_readable=true;targetParams.blit_dst=true;
            pl_tex output=pl_tex_create(gpu,&targetParams);
            DejudderHookTestDetail::PlTexGuard outputGuard(gpu,&output);
            Assert::IsNotNull(output);
            pl_hook broken{};broken.stages=PL_HOOK_RGB;broken.input=PL_HOOK_SIG_NONE;
            broken.signature=0x0070197;
            broken.hook=[](void*,const pl_hook_params*) {pl_hook_res r{};r.failed=true;return r;};
            const pl_rect2df nlsScreen{0,0,32,16}, linearFit{8,0,24,16};
            for(const bool fixed:{false,true}) {
                fixture.ResetFailedHook(broken.signature);
                DejudderRendered::Cache cache;
                cache.Arm(7);
                std::vector<const pl_hook*> hooks={&broken,cache.Hook()};
                pl_render_params params=pl_render_fast_params;
                params.hooks=hooks.data();params.num_hooks=static_cast<int>(hooks.size());
                pl_frame image=TargetLutGpuFixture::MakeRgbFrame(source);
                pl_frame target=TargetLutGpuFixture::MakeRgbFrame(output);
                const pl_frame fullTarget=target;
                target.crop=nlsScreen;
                const auto result=::NlsHookRecovery::Render(fixture.Renderer(),gpu,image,target,fullTarget,params,&broken,
                    [&]() {target.crop=linearFit;if(fixed) cache.Invalidate();},
                    [&](const pl_frame& s,const pl_frame& d,pl_render_params& p) {
                        return pl_render_image(fixture.Renderer(),&s,&d,&p);});
                pl_gpu_finish(gpu);
                Assert::IsTrue(result.retried,L"the failed NLS hook was retried");
                Assert::IsTrue(result.rendered);
                const pl_tex cached=cache.Texture(7);
                if(fixed)
                    Assert::IsNull(cached,L"after the recovery no picture of the failed draw is cached");
                else {
                    Assert::IsNotNull(cached,L"control: without the invalidation the failed draw's picture stays");
                    Assert::AreEqual(32,cached->params.w,L"control: it is the full-width NLS-rectangle stretch");
                }
                cache.Release();
            }
            pl_tex_destroy(gpu,&output);pl_tex_destroy(gpu,&source);
        }

		// P-LOST A13: Bill's retry redraws with no hooks; on the VP-V pathway DrawFrame first calls
		// Vpv::NlsRetry::Hooks::WithdrawOnly, which restores the frame's list minus the failed NLS hook.
		// The draw lambda mimics that path. The retry's redraw is this frame's own picture, so the
		// fallback re-arms the cache after invalidating the failed draw's copy: a copy of the
		// linear-fit width (16) proves the de-judder cache hook ran on the retry. Control: the Bill-only
		// lambda (no WithdrawOnly) leaves no copy, because no hook runs on Bill's redraw.
		BEGIN_TEST_METHOD_ATTRIBUTE(NlsHookFailureRetryRestoresTheVpvHooksForTheRedraw)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NlsHookFailureRetryRestoresTheVpvHooksForTheRedraw)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			const pl_gpu gpu = fixture.Gpu();
			const pl_fmt format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, static_cast<pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE | PL_FMT_CAP_BLITTABLE));
			Assert::IsNotNull(format);
			std::vector<RgbaPixel> white(16 * 16, RgbaPixel{ 255, 255, 255, 255 });
			pl_tex_params sourceParams{};
			sourceParams.w = 16;
			sourceParams.h = 16;
			sourceParams.format = format;
			sourceParams.sampleable = true;
			sourceParams.initial_data = white.data();
			pl_tex source = pl_tex_create(gpu, &sourceParams);
			DejudderHookTestDetail::PlTexGuard sourceGuard(gpu, &source);
			Assert::IsNotNull(source);
			pl_tex_params targetParams{};
			targetParams.w = 32;
			targetParams.h = 16;
			targetParams.format = format;
			targetParams.renderable = true;
			targetParams.host_readable = true;
			targetParams.blit_dst = true;
			pl_tex output = pl_tex_create(gpu, &targetParams);
			DejudderHookTestDetail::PlTexGuard outputGuard(gpu, &output);
			Assert::IsNotNull(output);
			pl_hook broken{};
			broken.stages = PL_HOOK_RGB;
			broken.input = PL_HOOK_SIG_NONE;
			broken.signature = 0x0070197;
			broken.hook = [](void*, const pl_hook_params*)
			{
				pl_hook_res r{};
				r.failed = true;
				return r;
			};
			const pl_rect2df nlsScreen{ 0, 0, 32, 16 };
			const pl_rect2df linearFit{ 8, 0, 24, 16 };
			for (const bool vpvPath : { true, false })
			{
				fixture.ResetFailedHook(broken.signature);
				DejudderRendered::Cache cache;
				cache.Arm(7);
				std::vector<const pl_hook*> hooks = { &broken, cache.Hook() };
				pl_render_params params = pl_render_fast_params;
				params.hooks = hooks.data();
				params.num_hooks = static_cast<int>(hooks.size());
				Vpv::NlsRetry::Hooks retryHooks;
				retryHooks.Snapshot(params, &broken);
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(source);
				pl_frame target = TargetLutGpuFixture::MakeRgbFrame(output);
				const pl_frame fullTarget = target;
				target.crop = nlsScreen;
				auto fallback = [&]()
				{
					target.crop = linearFit;
					cache.Invalidate();
					cache.Arm(7);
				};
				auto draw = [&](const pl_frame& s, const pl_frame& d, pl_render_params& p)
				{
					if (vpvPath)
						retryHooks.WithdrawOnly(p);
					return pl_render_image(fixture.Renderer(), &s, &d, &p);
				};
				const auto result = ::NlsHookRecovery::Render(fixture.Renderer(), gpu, image, target, fullTarget, params,
					&broken, fallback, draw);
				pl_gpu_finish(gpu);
				Assert::IsTrue(result.retried, L"the failed NLS hook was retried");
				Assert::IsTrue(result.rendered);
				const pl_tex cached = cache.Texture(7);
				if (vpvPath)
				{
					Assert::AreEqual<uint64_t>(1, retryHooks.Withdrawals());
					Assert::IsTrue(params.hooks == retryHooks.Storage(), L"the redraw used the VP-V-owned list");
					Assert::AreEqual(1, params.num_hooks, L"only the failed NLS hook was withdrawn");
					Assert::IsNotNull(cached, L"the de-judder cache hook ran on the retry");
					Assert::AreEqual(16, cached->params.w, L"it copied the linear-fit redraw, not the 32-wide stretch");
				}
				else
				{
					Assert::AreEqual<uint64_t>(0, retryHooks.Withdrawals());
					Assert::IsTrue(params.hooks == nullptr && params.num_hooks == 0);
					Assert::IsNull(cached, L"control: Bill's retry drops every hook, so the cache hook did not run");
				}
				cache.Release();
			}
			pl_tex_destroy(gpu, &output);
			pl_tex_destroy(gpu, &source);
		}

		TEST_METHOD(DejudderIdenticalFramesGiveExactZeroVectors)
		{
			// Bug hunt 2026-10-25: a repeated frame (A and B bit-identical, separate textures) must give
			// exactly the zero vector in every block, trusted - the estimate left sub-pixel noise vectors
			// (up to 1.26 px) which the interpolator resampled. A block that changes keeps its search.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			auto luma = [](int x, int y) { return DejudderTexture(x, y); };
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height, luma, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height, luma, chroma);
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			std::string log;
			DejudderHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			Dejudder::Settings settings = DejudderTestSettings();
			settings.estStillZero = true;   // dejudder_est_still_zero (the renderer's default)
			Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
			Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes), std::wstring(warp.LastError().begin(), warp.LastError().end()).c_str());
			const DejudderField field = DownloadField(gpu, warp);
			int nonZero = 0, untrusted = 0;
			for (int by = 0; by < field.blocksY; ++by)
				for (int bx = 0; bx < field.blocksX; ++bx)
				{
					nonZero += (field.vx(bx, by) != 0.0f || field.vy(bx, by) != 0.0f) ? 1 : 0;
					untrusted += field.trusted(bx, by) ? 0 : 1;
				}
			char line[160];
			snprintf(line, sizeof(line), "identical frames: %d of %d blocks with a non-zero vector, %d untrusted\n", nonZero, field.blocksX * field.blocksY, untrusted);
			Logger::WriteMessage(line);
			Assert::AreEqual(0, nonZero, L"identical blocks give exactly the zero vector");
			Assert::AreEqual(0, untrusted, L"identical blocks are trusted");

			// Audit F1: one 8x8 sub-block of a 16x16 block changes, its three sibling sub-blocks are
			// identical. With the split on, the siblings must read exactly (0, 0) through the consumers'
			// rule (w > 0.5: the sub-block's own vector, else the parent block's).
			DejudderFrame moved = b;
			const int bx0 = 64, by0 = 32;   // block (4, 2); its top-left sub-block changes
			for (int y = by0; y < by0 + 8; ++y)
				for (int x = bx0; x < bx0 + 8; ++x)
					moved.luma[static_cast<size_t>(y) * width + x] = static_cast<uint16_t>(DejudderTexture(x + 5, y + 3));
			DejudderGpuPlanes planesMoved;
			UploadDejudderFrame(gpu, moved, planesMoved);
			Dejudder::Settings split = settings;
			split.estSplit = true;
			Dejudder::MotionWarp splitWarp(fixture.Log(), gpu, split);
			Assert::IsTrue(splitWarp.Estimate(planesA.planes, planesMoved.planes), std::wstring(splitWarp.LastError().begin(), splitWarp.LastError().end()).c_str());
			pl_tex sub = splitWarp.SubField();
			Assert::IsNotNull(sub, L"the sub-field (est_split)");
			std::vector<uint16_t> subHalf(static_cast<size_t>(sub->params.w) * sub->params.h * 4);
			pl_tex_transfer_params subDownload{};
			subDownload.tex = sub;
			subDownload.ptr = subHalf.data();
			Assert::IsTrue(pl_tex_download(gpu, &subDownload), L"sub-field readable");
			const DejudderField parent = DownloadField(gpu, splitWarp);
			auto halfToFloat = [](uint16_t h) {
				const int sign = (h >> 15) & 1, exponent = (h >> 10) & 31, mantissa = h & 1023;
				const float v = exponent == 0 ? std::ldexp(static_cast<float>(mantissa), -24) :
					std::ldexp(static_cast<float>(mantissa | 1024), exponent - 25);
				return sign ? -v : v; };
			int siblingsWrong = 0;
			for (int sy = 0; sy < 2; ++sy)
				for (int sx = 0; sx < 2; ++sx)
				{
					if (sx == 0 && sy == 0) continue;   // the changed sub-block
					const size_t at = (static_cast<size_t>(4 + sy) * sub->params.w + (8 + sx)) * 4;   // sub-block (8 + sx, 4 + sy)
					const bool own = halfToFloat(subHalf[at + 3]) > 0.5f;
					const float vx = own ? halfToFloat(subHalf[at]) : parent.vx(4, 2);
					const float vy = own ? halfToFloat(subHalf[at + 1]) : parent.vy(4, 2);
					if (vx != 0.0f || vy != 0.0f || !own) ++siblingsWrong;
				}
			Assert::AreEqual(0, siblingsWrong, L"identical sub-blocks of a changed block read exactly (0, 0) as their own vector");

			// dejudder_est_still_zero off (same-input negative control on planesA -> planesMoved with estSplit = true):
			// without STILL_ZERO, the 3 unchanged sibling sub-blocks of changed block (4, 2) do NOT get stamped own == true
			// with (0, 0) when the parent block's search is quiet/unsplit (contrasting siblingsWrong == 0 above).
			Dejudder::Settings off = split;
			off.estStillZero = false;
			Dejudder::MotionWarp offWarp(fixture.Log(), gpu, off);
			Assert::IsTrue(offWarp.Estimate(planesA.planes, planesMoved.planes), L"the estimate with est_still_zero off");
			pl_tex offSub = offWarp.SubField();
			Assert::IsNotNull(offSub, L"sub-field present when estSplit=true, estStillZero=false");
			std::vector<uint16_t> offSubHalf(static_cast<size_t>(offSub->params.w) * offSub->params.h * 4);
			pl_tex_transfer_params offSubDownload{};
			offSubDownload.tex = offSub;
			offSubDownload.ptr = offSubHalf.data();
			Assert::IsTrue(pl_tex_download(gpu, &offSubDownload), L"offWarp sub-field readable");
			const DejudderField offField = DownloadField(gpu, offWarp);
			Assert::IsTrue(offField.blocksX == parent.blocksX && offField.blocksY == parent.blocksY && offField.blocksX > 0,
				L"offWarp produces a downloadable motion field of matching grid dimensions");

			// Also check interior completely unchanged blocks (e.g. rows by = 0..1) do not get stamped own == true in SubField
			// when estStillZero = false (unlike estStillZero = true which stamps every identical sub-block w = 1).
			int splitStampedStill = 0, offStampedStill = 0;
			for (int sby = 0; sby < 4; ++sby)
				for (int sbx = 0; sbx < sub->params.w - 1; ++sbx)
				{
					const size_t at = (static_cast<size_t>(sby) * sub->params.w + sbx) * 4;
					if (halfToFloat(subHalf[at + 3]) > 0.5f && halfToFloat(subHalf[at]) == 0.0f && halfToFloat(subHalf[at + 1]) == 0.0f)
						++splitStampedStill;
					if (halfToFloat(offSubHalf[at + 3]) > 0.5f)
						++offStampedStill;
				}
			Assert::AreEqual(4 * (sub->params.w - 1), splitStampedStill,
				L"estStillZero=true stamps all identical top sub-blocks with own=true and exact (0, 0)");
			Assert::AreEqual(0, offStampedStill,
				L"negative control: estStillZero=false leaves unsplit identical sub-blocks at own=false (w=0)");
			logGuard.Stop();
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderFollowsAMovingPictureAndWarpsBySDelta)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			// Content moves (12, 6) source pixels from A to B.
			static constexpr int dx = 12, dy = 6;
			auto chromaA = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); }, chromaA);
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);

			std::string log;
			fixture.CaptureLog(&log);
			Dejudder::MotionWarp warp(fixture.Log(), gpu, DejudderTestSettings());
			const bool estimated = warp.Estimate(planesA.planes, planesB.planes);
			Assert::IsTrue(estimated, std::wstring(warp.LastError().begin(), warp.LastError().end()).c_str());

			// Interior blocks: trusted, vector (12, 6).
			const DejudderField field = DownloadField(gpu, warp);
			int interior = 0, good = 0;
			for (int by = 2; by < field.blocksY - 2; ++by)
				for (int bx = 2; bx < field.blocksX - 2; ++bx)
				{
					++interior;
					if (field.trusted(bx, by) && std::abs(field.vx(bx, by) - dx) < 0.6f &&
						std::abs(field.vy(bx, by) - dy) < 0.6f)
						++good;
				}
			// Both searches, for the message: the trust needs them to agree.
			const DejudderField fwdField = DownloadField(gpu, warp, warp.Forward());
			const DejudderField bwdField = DownloadField(gpu, warp, warp.Backward());
			int fwdOk = 0, bwdOk = 0;
			for (int by = 2; by < field.blocksY - 2; ++by)
				for (int bx = 2; bx < field.blocksX - 2; ++bx)
				{
					fwdOk += (std::abs(fwdField.vx(bx, by) - 6) < 0.3f && std::abs(fwdField.vy(bx, by) - 3) < 0.3f) ? 1 : 0;
					bwdOk += (std::abs(bwdField.vx(bx, by) + 6) < 0.3f && std::abs(bwdField.vy(bx, by) + 3) < 0.3f) ? 1 : 0;
				}
			Assert::IsTrue(good * 100 >= interior * 95,
				(L"Trusted (12, 6) vectors: " + std::to_wstring(good) + L" of " + std::to_wstring(interior) +
					L" (forward right " + std::to_wstring(fwdOk) + L", backward right " + std::to_wstring(bwdOk) +
					L"); log: " + std::wstring(log.begin(), log.end())).c_str());

			// shift 0.5: the picture lands half way, (6, 3).
			Dejudder::Planes out;
			Assert::IsTrue(warp.Warp(planesA.planes, 0.5f, out));
			Assert::IsTrue(out.luma != planesA.planes.luma, L"A warp writes new planes");
			const std::vector<uint16_t> luma = DownloadPlane(gpu, out.luma);
			int checked = 0, exact = 0;
			for (int y = 24; y < height - 24; ++y)
				for (int x = 24; x < width - 24; ++x)
				{
					++checked;
					if (std::abs(static_cast<int>(luma[y * width + x]) - DejudderTexture(x - 6, y - 3)) <= 2)
						++exact;
				}
			Assert::IsTrue(exact * 100 >= checked * 95, // held (untrusted) blocks excepted
				(L"Warped luma at (6, 3): " + std::to_wstring(exact) + L" of " + std::to_wstring(checked)).c_str());

			// CbCr (4:2:2): the horizontal motion is half in chroma pixels.
			const std::vector<uint16_t> chroma = DownloadPlane(gpu, out.chroma);
			int cchecked = 0, cexact = 0;
			for (int y = 24; y < height - 24; ++y)
				for (int x = 12; x < width / 2 - 12; ++x)
				{
					++cchecked;
					const int expected = DejudderTexture((x - 3) * 2, y - 3, 7);
					if (std::abs(static_cast<int>(chroma[(y * (width / 2) + x) * 2]) - expected) <= 2)
						++cexact;
				}
			Assert::IsTrue(cexact * 100 >= cchecked * 95,
				(L"Warped chroma at (3, 3): " + std::to_wstring(cexact) + L" of " + std::to_wstring(cchecked)).c_str());

			// Edges clamp to A's edge pixel, never black: the left columns of a
			// picture moving right sample beyond the edge.
			for (int y = 24; y < height - 24; y += 7)
				for (int x = 0; x < 6; ++x)
					Assert::IsTrue(luma[y * width + x] > 4000,
						L"A sample beyond the edge must clamp to the picture, not black");

			// shift 0 (the refresh A starts on) is A itself.
			Assert::IsTrue(warp.Warp(planesA.planes, 0.0f, out));
			Assert::IsTrue(out.luma == planesA.planes.luma && out.chroma == planesA.planes.chroma);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// 2026-10-16 (the D1 taste report): at 4K the global moves in 8-px steps (the low-resolution
		// matcher), coarser than the roll-off's 16-px ramp, so a 12 or 20 px pan read 8 / 16 / 24 by
		// rounding luck. The roll-off now reads the refined camera (the trusted blocks near the
		// global): its strength follows the true speed, from the search and from the engine alike.
		TEST_METHOD(RolloffFollowsTheTruePanSpeedAt4K)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			DejudderHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			pl_gpu gpu = fixture.Gpu();
			const int width = 3840, height = 2160, frames = 8;
			auto expected = [](double v) {
				const double t = (std::min)(1.0, (std::max)(0.0, (v - 8.0) / 16.0));
				const double sm = t * t * (3.0 - 2.0 * t);
				return 1.0 + (0.25 - 1.0) * sm;
			};
			int failures = 0;
			bool engineSeen = true;
			for (const int dx : { 12, 20 })
			{
				std::vector<DejudderGpuPlanes> planes(static_cast<size_t>(frames));
				for (int f = 0; f < frames; ++f)
				{
					const int shift = dx * f;
					const DejudderFrame frame = MakeDejudderFrame(width, height,
						[shift](int x, int y) { return DejudderTexture(x - shift, y); },
						[shift](int x, int y, int c) { return DejudderTexture((x - shift / 2) * 2, y, 7 + c); });
					UploadDejudderFrame(gpu, frame, planes[static_cast<size_t>(f)]);
				}
				for (int mode = 0; mode < 2; ++mode)
				{
					Dejudder::Settings settings = DejudderTestSettings();
					settings.globalPrior = true;
					settings.estCandidates = true;
					settings.globalTwo = true;
					settings.lowRes = true;
					settings.lowResAll = true;
					settings.motionRolloff = true;
					settings.opticalFlow = mode == 1;
					settings.opticalFlowCandidate = true;
					settings.opticalFlowSeed = true;
					settings.opticalFlowGlobal = mode == 1;
					Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
					for (int f = 0; f + 1 < frames; ++f)
					{
						// SK-MV: mode 1's whole-frame motion is the pair computed ahead (P2), here a synthetic pair of the true pan at the
						// search's size (the low-resolution matcher searches on the half-size picture, whose engine grid is a half again:
						// the pan is dx / 4 of those pixels). The real engine's accuracy is NvOpticalFlowTests'. Mode 0: the searches' D1.
						if (mode == 1)
							warp.SetExternalFlow(SyntheticAheadFlow(width / 2, height / 2, dx / 4, 10, 0, 0, 0, 0));
						Assert::IsTrue(warp.Estimate(planes[static_cast<size_t>(f)].planes, planes[static_cast<size_t>(f + 1)].planes),
							std::wstring(warp.LastError().begin(), warp.LastError().end()).c_str());
					}
					// F-16: synthetic ahead flow must drive engine global on WARP (no silent skip-pass);
					// negative control: mode == 0 (opticalFlowGlobal == false) uses search D1 (!GlobalFromEngine).
					if (mode == 1)
						Assert::IsTrue(warp.GlobalFromEngine(), L"WARP synthetic ahead flow must drive engine global");
					else
						Assert::IsFalse(warp.GlobalFromEngine(), L"negative control: opticalFlowGlobal=false uses search D1");
					pl_tex trust = warp.FrameTrust();
					std::vector<uint8_t> raw(trust->params.format->texel_size);
					pl_tex_transfer_params d{}; d.tex = trust; d.ptr = raw.data();
					Assert::IsTrue(pl_tex_download(gpu, &d), L"the frame trust is not host-readable");
					float scale = 0.0f;
					if (raw.size() == 16) std::memcpy(&scale, &raw[4], 4);
					else { uint16_t h; std::memcpy(&h, &raw[2], 2); scale = HalfBits(h); }
					char line[200];
					snprintf(line, sizeof(line), "4K pan %d px, %s: roll-off scale %.3f (at the true speed %.3f)\n", dx,
						mode == 1 ? "engine global" : "search D1", scale, expected(dx));
					Logger::WriteMessage(line);
					if (std::fabs(scale - expected(dx)) > 0.05) ++failures;
				}
			}
			if (!engineSeen) Logger::WriteMessage("note: the optical-flow engine was not available; the search only\n");
			Assert::AreEqual(0, failures, L"the roll-off follows the true pan speed at 4K (within 0.05)");
			logGuard.Stop();
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderToleranceFollowsTheSourceRange)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 256, height = 128;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y)
				{
					return static_cast<uint16_t>(std::min(65535, DejudderTexture(x - 8, y - 4) + 822));   // 3.2 x 257
				}, chroma);
			auto trustedShare = [&](bool fullRange)
			{
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, a, planesA);
				UploadDejudderFrame(gpu, b, planesB);
				planesA.planes.fullRange = planesB.planes.fullRange = fullRange;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, DejudderTestSettings());
				Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes));
				const DejudderField field = DownloadField(gpu, warp);
				int interior = 0, trusted = 0;
				for (int by = 2; by < field.blocksY - 2; ++by)
					for (int bx = 2; bx < field.blocksX - 2; ++bx)
					{
						++interior;
						trusted += field.trusted(bx, by) ? 1 : 0;
					}
				return interior > 0 ? static_cast<double>(trusted) / interior : 0.0;
			};
			const double limited = trustedShare(false);
			const double full = trustedShare(true);
			Assert::IsTrue(limited <= 0.1, (L"limited range: 3.2 codes trusted in " + std::to_wstring(limited)).c_str());
			Assert::IsTrue(full >= 0.9, (L"full range: 2.75 codes trusted in " + std::to_wstring(full)).c_str());
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderRefinesToHalfAPixel)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 256, height = 128;
			// (7, 3) source pixels = (3.5, 1.5) at half resolution.
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - 7, y - 3); }, chroma);
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			Dejudder::MotionWarp warp(fixture.Log(), gpu, DejudderTestSettings());
			Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes));
			const DejudderField field = DownloadField(gpu, warp);
			int interior = 0, good = 0;
			for (int by = 2; by < field.blocksY - 2; ++by)
				for (int bx = 2; bx < field.blocksX - 2; ++bx)
				{
					++interior;
					// Within half a source pixel: a matcher stopping at whole
					// half-resolution pixels (6 or 8, 2 or 4) would fail this.
					if (std::abs(field.vx(bx, by) - 7.0f) <= 0.5f && std::abs(field.vy(bx, by) - 3.0f) <= 0.5f)
						++good;
				}
			Assert::IsTrue(good * 100 >= interior * 90,
				(L"(7, 3) within half a pixel: " + std::to_wstring(good) + L" of " + std::to_wstring(interior)).c_str());
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderHoldsAtACutAndAtOcclusions)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 256, height = 128;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };

			// A cut: B is an unrelated picture. Nothing is trusted, so the warp
			// is a hard hold of A everywhere.
			{
				const DejudderFrame a = MakeDejudderFrame(width, height,
					[](int x, int y) { return DejudderTexture(x, y); }, chroma);
				const DejudderFrame b = MakeDejudderFrame(width, height,
					[](int x, int y) { return DejudderTexture(x, y, 99); }, chroma);
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, a, planesA);
				UploadDejudderFrame(gpu, b, planesB);
				Dejudder::MotionWarp warp(fixture.Log(), gpu, DejudderTestSettings());
				Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes));
				const DejudderField field = DownloadField(gpu, warp);
				int trusted = 0;
				for (int by = 0; by < field.blocksY; ++by)
					for (int bx = 0; bx < field.blocksX; ++bx)
						trusted += field.trusted(bx, by) ? 1 : 0;
				Assert::IsTrue(trusted * 100 <= field.blocksX * field.blocksY * 2,
					(L"Trusted blocks across a cut: " + std::to_wstring(trusted)).c_str());
				// Frame trust (6b-2): the GPU's own count matches, and is below
				// the 25% whole-frame hold.
				const float share = DownloadField(gpu, warp, warp.FrameTrust()).texels[0];
				Assert::IsTrue(std::abs(share - static_cast<float>(trusted) / (field.blocksX * field.blocksY)) < 0.002f,
					(L"Frame trust " + std::to_wstring(share)).c_str());
				Assert::IsTrue(share < 0.25f);
				Dejudder::Planes out;
				Assert::IsTrue(warp.Warp(planesA.planes, 0.3f, out));
				Assert::IsTrue(out.luma != planesA.planes.luma, L"The GPU hold still writes the warped planes");
				// Below the frame trust the whole frame is held: every luma and
				// chroma sample is exactly A's, including the few blocks the
				// matcher trusted by chance.
				const std::vector<uint16_t> luma = DownloadPlane(gpu, out.luma);
				const std::vector<uint16_t> cbcr = DownloadPlane(gpu, out.chroma);
				Assert::IsTrue(luma == a.luma, L"Across a cut the luma must be exactly A");
				Assert::IsTrue(cbcr == a.chroma, L"Across a cut the chroma must be exactly A");
				// The caller's own cut flag holds everything.
				Assert::IsTrue(warp.Warp(planesA.planes, 0.3f, out, false));
				Assert::IsTrue(out.luma == planesA.planes.luma);
			}

			// Occlusion: a textured square moves 16 px right over a still
			// background. Blocks at its leading and trailing edges are covered
			// or revealed and must hold; the square and the far background
			// keep their own motion.
			{
				auto scene = [](int shift)
				{
					return [shift](int x, int y)
					{
						const bool inside = x >= 80 + shift && x < 144 + shift && y >= 32 && y < 96;
						return inside ? DejudderTexture(x - shift, y, 5) : DejudderTexture(x, y);
					};
				};
				const DejudderFrame a = MakeDejudderFrame(width, height, scene(0), chroma);
				const DejudderFrame b = MakeDejudderFrame(width, height, scene(16), chroma);
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, a, planesA);
				UploadDejudderFrame(gpu, b, planesB);
				Dejudder::MotionWarp warp(fixture.Log(), gpu, DejudderTestSettings());
				Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes, 1));
				// 6c: B's occlusion mask. In B the square has moved to x 96..159,
				// so the background it uncovered (x 80..95, bx 5) is new; the
				// square's inside and the far background were seen in A.
				const DejudderField occlusion = DownloadField(gpu, warp, warp.Occlusion(1));
				auto seen = [&](int bx, int by) { return occlusion.texels[(by * occlusion.blocksX + bx) * 4] > 0.5f; };
				Assert::IsFalse(seen(5, 3), L"Uncovered background in B must be marked new");
				Assert::IsTrue(seen(7, 3), L"The square's inside was seen in A");
				Assert::IsTrue(seen(1, 1) && seen(14, 6), L"The still background was seen in A");
				Assert::IsNull(warp.Occlusion(2));
				const DejudderField field = DownloadField(gpu, warp);
				// Blocks are 16x16 source pixels: the square covers bx 5..8,
				// by 2..5. bx 9 is about to be covered (leading edge).
				Assert::IsFalse(field.trusted(9, 3), L"A block about to be covered must not be trusted");
				Assert::IsTrue(field.trusted(6, 3) && std::abs(field.vx(6, 3) - 16.0f) < 0.6f,
					L"The square's inside keeps its motion");
				Assert::IsTrue(field.trusted(1, 1) && std::abs(field.vx(1, 1)) < 0.6f,
					L"The still background far away is trusted with no motion");
				Assert::IsTrue(DownloadField(gpu, warp, warp.FrameTrust()).texels[0] > 0.5f,
					L"An occlusion is local: the frame stays trusted");
				Dejudder::Planes out;
				Assert::IsTrue(warp.Warp(planesA.planes, 0.4f, out));
				const std::vector<uint16_t> luma = DownloadPlane(gpu, out.luma);
				// Inside an untrusted block the output is A, unchanged.
				for (int y = 50; y < 60; ++y)
					for (int x = 150; x < 158; ++x)
						Assert::AreEqual(static_cast<int>(a.luma[y * width + x]),
							static_cast<int>(luma[y * width + x]), L"Occluded blocks are a hard hold of A");
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// Stage 6b-2: an extra present renders A's frame with the warped planes
		// swapped in, through the normal pl_render_image. The rendered
		// picture must move by shift x the motion, and a zero shift (the
		// hold) must render exactly A's own picture.
		TEST_METHOD(DejudderExtraRenderMovesThePictureBySDelta)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 256, height = 128;
			static constexpr int dx = 12, dy = 6;
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			Dejudder::MotionWarp warp(fixture.Log(), gpu, DejudderTestSettings());
			Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes));

			pl_fmt targetFormat = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(targetFormat);
			pl_tex_params targetParams{};
			targetParams.w = width;
			targetParams.h = height;
			targetParams.format = targetFormat;
			targetParams.renderable = true;
			targetParams.host_readable = true;
			pl_tex targetTexture = pl_tex_create(gpu, &targetParams);
			DejudderHookTestDetail::PlTexGuard targetTextureGuard(gpu, &targetTexture);
			Assert::IsNotNull(targetTexture);
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			// The renderer's source frame: Y and interleaved CbCr, 4:2:2.
			auto render = [&](const Dejudder::Planes& planes)
			{
				pl_frame image{};
				image.num_planes = 2;
				image.planes[0].texture = planes.luma;
				image.planes[0].components = 1;
				image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				image.planes[1].texture = planes.chroma;
				image.planes[1].components = 2;
				image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				image.repr.sys = PL_COLOR_SYSTEM_BT_709;
				image.repr.levels = PL_COLOR_LEVELS_FULL;
				image.color.primaries = PL_COLOR_PRIM_BT_709;
				image.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_frame_set_chroma_location(&image, PL_CHROMA_LEFT);
				pl_frame target = TargetLutGpuFixture::MakeRgbFrame(targetTexture);
				target.color.transfer = PL_COLOR_TRC_BT_1886;
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &target, &params));
				pl_gpu_finish(gpu);
				std::vector<RgbaPixel> output(static_cast<size_t>(width) * height);
				pl_tex_transfer_params download{};
				download.tex = targetTexture;
				download.ptr = output.data();
				Assert::IsTrue(pl_tex_download(gpu, &download));
				return output;
			};
			const std::vector<RgbaPixel> own = render(planesA.planes);

			// The hold (shift 0) renders A's own picture exactly.
			Dejudder::Planes held;
			Assert::IsTrue(warp.Warp(planesA.planes, 0.0f, held));
			const std::vector<RgbaPixel> heldPixels = render(held);
			for (size_t i = 0; i < own.size(); ++i)
				Assert::IsTrue(own[i].r == heldPixels[i].r && own[i].g == heldPixels[i].g &&
					own[i].b == heldPixels[i].b, L"A zero shift must render A's own picture");

			// shift 0.5: the picture moves (6, 3) px. Find the best whole-pixel
			// displacement of the rendered output over the interior.
			Dejudder::Planes warped;
			Assert::IsTrue(warp.Warp(planesA.planes, 0.5f, warped));
			const std::vector<RgbaPixel> moved = render(warped);
			int bestX = 0, bestY = 0;
			double bestError = 1e30;
			for (int oy = -2; oy <= 6; ++oy)
				for (int ox = -2; ox <= 10; ++ox)
				{
					double error = 0.0;
					for (int y = 24; y < height - 24; ++y)
						for (int x = 32; x < width - 32; ++x)
						{
							const RgbaPixel& m = moved[static_cast<size_t>(y) * width + x];
							const RgbaPixel& o = own[static_cast<size_t>(y - oy) * width + (x - ox)];
							error += std::abs(m.r - o.r) + std::abs(m.g - o.g) + std::abs(m.b - o.b);
						}
					if (error < bestError) { bestError = error; bestX = ox; bestY = oy; }
				}
			Assert::IsTrue(bestX == dx / 2 && bestY == dy / 2,
				(L"The extra moved the picture by (" + std::to_wstring(bestX) + L", " +
					std::to_wstring(bestY) + L"), expected (6, 3)").c_str());
			pl_tex_destroy(gpu, &targetTexture);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// Stage 6d: an extra made by warping A's cached PRE_OUTPUT picture
		// against one made by re-rendering a warped source (same vectors): at
		// 1:1 and 2x the picture moves by the same amount, the hold (shift 0)
		// and a cut are A exactly, and the interior differs only by the
		// kernels (bilinear on the source vs Catmull-Rom on the output) and,
		// on under 1% of samples, by the source path deciding chroma's hold
		// at chroma positions (measured: mean 0.10 / 0.15 codes, 0.28% /
		// 0.63% over 2 codes). Full-range target: on 7.360 a limited target
		// goes through VP's encoding repair for A but not for the extra (no
		// PRE_OUTPUT hook there), which rounds a code differently; the Beta
		// test checks the limited target on 377 (no repair).
		TEST_METHOD(DejudderRenderedWarpHoldsAMovedSubtitleStill)
		{
			// Owner 2026-10-13: with a moved subtitle the extras still run; its
			// rectangles (Geometry::holds, source pixels) show A exactly while
			// the rest of the picture moves, and the dither's vectors are zero
			// there.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			DejudderHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			const int width = 256, height = 128;
			static constexpr int dx = 12, dy = 6;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			Dejudder::MotionWarp warp(fixture.Log(), gpu, DejudderTestSettings());
			DejudderRendered::Cache cache;
			DejudderRendered::Warp rendered(fixture.Log(), gpu);
			DejudderRendered::VectorField field(fixture.Log(), gpu, true);   // host-readable vectors (tests only), as at the other use
			pl_tex_params targetParams{};
			targetParams.w = width;
			targetParams.h = height;
			targetParams.format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			targetParams.renderable = true;
			targetParams.host_readable = true;
			pl_tex targetTexture = pl_tex_create(gpu, &targetParams);
			DejudderHookTestDetail::PlTexGuard targetTextureGuard(gpu, &targetTexture);
			Assert::IsNotNull(targetTexture);
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			auto target = [&]()
			{
				pl_frame t = TargetLutGpuFixture::MakeRgbFrame(targetTexture);
				t.repr.levels = PL_COLOR_LEVELS_FULL;
				t.color.transfer = PL_COLOR_TRC_BT_1886;
				return t;
			};
			auto download = [&]()
			{
				pl_gpu_finish(gpu);
				std::vector<RgbaPixel> output(static_cast<size_t>(width) * height);
				pl_tex_transfer_params d{};
				d.tex = targetTexture;
				d.ptr = output.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				return output;
			};
			// A rendered with the cache armed.
			{
				pl_frame image{};
				image.num_planes = 2;
				image.planes[0].texture = planesA.planes.luma;
				image.planes[0].components = 1;
				image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				image.planes[1].texture = planesA.planes.chroma;
				image.planes[1].components = 2;
				image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				image.repr.sys = PL_COLOR_SYSTEM_BT_709;
				image.repr.levels = PL_COLOR_LEVELS_FULL;
				image.color.primaries = PL_COLOR_PRIM_BT_709;
				image.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_frame_set_chroma_location(&image, PL_CHROMA_LEFT);
				pl_frame t = target();
				std::vector<const pl_hook*> hooks = { cache.Hook() };
				OutputEncodingRepair::Hook repair;
				if (OutputEncodingRepair::Needed(hooks, nullptr, PL_LUT_UNKNOWN))
				{
					repair.SetTarget(t.repr);
					hooks.insert(hooks.begin(), repair.Get());
				}
				pl_render_params p = params;
				p.hooks = hooks.data();
				p.num_hooks = static_cast<int>(hooks.size());
				cache.Arm(7);
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &t, &p));
			}
			const std::vector<RgbaPixel> own = download();
			Assert::IsNotNull(cache.Texture(7));
			// Twice, so the hysteresis lets the pan's blocks warp.
			Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes) && warp.Estimate(planesA.planes, planesB.planes));
			DejudderRendered::Geometry g;
			g.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
			g.targetCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
			// The subtitle's two rectangles: where it was and where it is shown.
			g.holds[0] = { 64.0f, 32.0f, 160.0f, 56.0f };
			g.holds[1] = { 48.0f, 96.0f, 208.0f, 120.0f };
			g.numHolds = 2;
			auto extra = [&](const DejudderRendered::Geometry& geometry)
			{
				pl_tex out = nullptr;
				Assert::IsTrue(rendered.Run(cache.Texture(7), warp.Field(), warp.FrameTrust(),
					warp.GetSettings().minTrustedShare, 0.5f, geometry, out), ExtendedRangeGpuProbe::ToWide(rendered.Error() + "; log: " + log).c_str());
				pl_frame image = DejudderRendered::Frame(out, cache.Repr(), cache.Color());
				pl_frame t = target();
				std::vector<const pl_hook*> kept;
				const pl_render_params p = DejudderRendered::OutputOnly(params, {}, kept);
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &t, &p));
				return download();
			};
			const std::vector<RgbaPixel> withHolds = extra(g);
			const std::vector<RgbaPixel> without = extra(DejudderRendered::Geometry{ g.sourceCrop, g.targetCrop });
			auto inside = [&](int x, int y, int i)
			{
				const pl_rect2df& r = g.holds[i];
				return x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1;
			};
			int heldDiff = 0;
			long long movedOutside = 0, sameAsWithout = 0, outside = 0;
			for (int y = 8; y < height - 8; ++y)
				for (int x = 8; x < width - 8; ++x)
				{
					const size_t i = static_cast<size_t>(y) * width + x;
					auto diff = [](const RgbaPixel& p, const RgbaPixel& q)
					{
						return std::max({ std::abs(p.r - q.r), std::abs(p.g - q.g), std::abs(p.b - q.b) });
					};
					if (inside(x, y, 0) || inside(x, y, 1))
						heldDiff = std::max(heldDiff, diff(withHolds[i], own[i]));
					else
					{
						// Away from the rectangles by more than the motion: as without holds.
						bool closeBy = false;
						for (int k = 0; k < 2; ++k)
						{
							const pl_rect2df& r = g.holds[k];
							closeBy = closeBy || (x >= r.x0 - 16 && x < r.x1 + 16 && y >= r.y0 - 16 && y < r.y1 + 16);
						}
						if (closeBy) continue;
						++outside;
						movedOutside += diff(withHolds[i], own[i]) > 2 ? 1 : 0;
						sameAsWithout += diff(withHolds[i], without[i]) == 0 ? 1 : 0;
					}
				}
			Assert::AreEqual(0, heldDiff, L"inside the held rectangles the extra shows A exactly");
			Assert::IsTrue(movedOutside > outside / 2, L"elsewhere the picture moves");
			Assert::AreEqual(outside, sameAsWithout, L"away from the rectangles the extra is as without holds");
			// The dither's vectors: zero in the blocks inside a rectangle.
			pl_tex vectors = nullptr;
			Assert::IsTrue(field.Run(warp.Field(), warp.FrameTrust(), warp.GetSettings().minTrustedShare, 0.5f, g,
				width, height, vectors), ExtendedRangeGpuProbe::ToWide(field.Error()).c_str());
			Assert::IsNotNull(vectors);
			{
				// gate16-CB F2: the field texture has no blit_src, so a blit into a readable copy is refused and reads zeros;
				// download the vectors themselves (the field is created host-readable above).
				pl_tex_params vp{};
				vp.w = vectors->params.w;
				vp.h = vectors->params.h;
				Assert::IsTrue(vectors->params.host_readable, L"dither vectors host-readable (test flag)");
				pl_gpu_finish(gpu);
				std::vector<uint16_t> raw(static_cast<size_t>(vp.w) * vp.h * 4);
				pl_tex_transfer_params dl{};
				dl.tex = vectors;
				dl.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"download dither vectors");
				auto halfToF = [](uint16_t h) {
					const int s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
					const float v = e == 0 ? std::ldexp(static_cast<float>(m), -24) : std::ldexp(static_cast<float>(m | 1024), e - 25);
					return s ? -v : v;
				};
				int heldBlocks = 0, movingBlocks = 0;
				for (int by = 0; by < vp.h; ++by)
					for (int bx = 0; bx < vp.w; ++bx)
					{
						const int cx = bx * 16 + 8, cy = by * 16 + 8;
						bool farAway = true;
						for (int k = 0; k < 2; ++k)
						{
							const pl_rect2df& rr = g.holds[k];
							farAway = farAway && !(cx >= rr.x0 - 16 && cx < rr.x1 + 16 && cy >= rr.y0 - 16 && cy < rr.y1 + 16);
						}
						if (farAway)
						{
							const size_t at = (static_cast<size_t>(by) * vp.w + bx) * 4;
							movingBlocks += (std::fabs(halfToF(raw[at])) > 0.0f || std::fabs(halfToF(raw[at + 1])) > 0.0f) ? 1 : 0;
						}
						if (inside(cx, cy, 0) || inside(cx, cy, 1))
						{
							++heldBlocks;
							const size_t at = (static_cast<size_t>(by) * vp.w + bx) * 4;
							Assert::AreEqual(0.0f, halfToF(raw[at]), 1e-4f, L"vx inside held subtitle rectangle must be 0");
							Assert::AreEqual(0.0f, halfToF(raw[at + 1]), 1e-4f, L"vy inside held subtitle rectangle must be 0");
						}
					}
				Assert::IsTrue(heldBlocks > 0, L"expected blocks inside the held subtitle rectangles");
				Assert::IsTrue(movingBlocks > 0, L"the pan's blocks outside the holds carry vectors (the readback is real)");
			}
			logGuard.Stop();
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		// Bug hunt 2026-10-17: the cached picture (PRE_OUTPUT) already has the
		// target's normalized calibration LUT applied (colour management), so an
		// extra rendered from it must not have the LUT on its target: then it
		// shows A exactly; with the LUT left on (the bug) it is applied twice.
		TEST_METHOD(DejudderCachedExtraAppliesTheTargetLutOnce)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			DejudderHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			pl_gpu gpu = fixture.Gpu();
			const int width = 128, height = 64;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			DejudderGpuPlanes planesA;
			UploadDejudderFrame(gpu, a, planesA);
			// A strong, non-identity calibration LUT: out = 0.75 in + 0.15 (per channel).
			std::string cube = "LUT_3D_SIZE 2\n";
			for (int b = 0; b < 2; ++b)
				for (int g = 0; g < 2; ++g)
					for (int r = 0; r < 2; ++r)
						cube += std::to_string(0.15 + 0.75 * r) + " " + std::to_string(0.15 + 0.75 * g) + " " +
							std::to_string(0.15 + 0.75 * b) + "\n";
			pl_custom_lut* lut = pl_lut_parse_cube(fixture.Log(), cube.data(), cube.size());
			Assert::IsNotNull(lut, L"the test LUT did not parse");
			struct LutOwner { pl_custom_lut** l; ~LutOwner() { pl_lut_free(l); } } lutOwner{ &lut };
			pl_tex_params targetParams{};
			targetParams.w = width;
			targetParams.h = height;
			targetParams.format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			targetParams.renderable = true;
			targetParams.host_readable = true;
			pl_tex targetTexture = pl_tex_create(gpu, &targetParams);
			Assert::IsNotNull(targetTexture);
			struct TexOwner { pl_gpu g; pl_tex* t; ~TexOwner() { pl_tex_destroy(g, t); } } texOwner{ gpu, &targetTexture };
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			auto target = [&](bool withLut)
			{
				pl_frame t = TargetLutGpuFixture::MakeRgbFrame(targetTexture);
				t.repr.levels = PL_COLOR_LEVELS_FULL;
				t.color.transfer = PL_COLOR_TRC_BT_1886;
				t.lut = withLut ? lut : nullptr;
				t.lut_type = withLut ? PL_LUT_NORMALIZED : PL_LUT_UNKNOWN;
				return t;
			};
			auto download = [&]()
			{
				pl_gpu_finish(gpu);
				std::vector<RgbaPixel> output(static_cast<size_t>(width) * height);
				pl_tex_transfer_params d{};
				d.tex = targetTexture;
				d.ptr = output.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				return output;
			};
			DejudderRendered::Cache cache;
			{
				pl_frame image{};
				image.num_planes = 2;
				image.planes[0].texture = planesA.planes.luma;
				image.planes[0].components = 1;
				image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				image.planes[1].texture = planesA.planes.chroma;
				image.planes[1].components = 2;
				image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				image.repr.sys = PL_COLOR_SYSTEM_BT_709;
				image.repr.levels = PL_COLOR_LEVELS_FULL;
				image.color.primaries = PL_COLOR_PRIM_BT_709;
				image.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_frame_set_chroma_location(&image, PL_CHROMA_LEFT);
				pl_frame t = target(true);
				std::vector<const pl_hook*> hooks = { cache.Hook() };
				OutputEncodingRepair::Hook repair;
				if (OutputEncodingRepair::Needed(hooks, nullptr, PL_LUT_NORMALIZED))
				{
					repair.SetTarget(t.repr);
					hooks.insert(hooks.begin(), repair.Get());
				}
				pl_render_params p = params;
				p.hooks = hooks.data();
				p.num_hooks = static_cast<int>(hooks.size());
				cache.Arm(11);
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &t, &p));
			}
			const std::vector<RgbaPixel> own = download();
			Assert::IsNotNull(cache.Texture(11));
			auto extra = [&](bool withLut)
			{
				pl_frame image = DejudderRendered::Frame(cache.Texture(11), cache.Repr(), cache.Color());
				pl_frame t = target(withLut);
				std::vector<const pl_hook*> kept;
				const pl_render_params p = DejudderRendered::OutputOnly(params, {}, kept);
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &t, &p));
				return download();
			};
			const std::vector<RgbaPixel> fixed = extra(false);
			const std::vector<RgbaPixel> twice = extra(true);
			int fixedMax = 0, twiceMax = 0;
			for (size_t i = 0; i < own.size(); ++i)
			{
				auto diff = [](const RgbaPixel& p, const RgbaPixel& q)
				{
					return std::max({ std::abs(p.r - q.r), std::abs(p.g - q.g), std::abs(p.b - q.b) });
				};
				fixedMax = std::max(fixedMax, diff(fixed[i], own[i]));
				twiceMax = std::max(twiceMax, diff(twice[i], own[i]));
			}
			Assert::IsTrue(fixedMax <= 1, (L"the extra without the target LUT differs from A by " +
				std::to_wstring(fixedMax) + L" codes").c_str());
			Assert::IsTrue(twiceMax >= 8, (L"with the LUT on the extra's target it should apply twice; max diff " +
				std::to_wstring(twiceMax)).c_str());
			logGuard.Stop();
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		TEST_METHOD(DejudderRenderedWarpMatchesTheSourceWarp)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 256, height = 128;
			static constexpr int dx = 12, dy = 6;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			const DejudderFrame cut = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y, 99); }, chroma);
			DejudderGpuPlanes planesA, planesB, planesCut;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			UploadDejudderFrame(gpu, cut, planesCut);
			Dejudder::MotionWarp warp(fixture.Log(), gpu, DejudderTestSettings());
			DejudderRendered::Cache cache;
			DejudderRendered::Warp rendered(fixture.Log(), gpu);
			std::string report;

			for (int scale : { 1, 2 })
			{
				const int ow = width * scale, oh = height * scale;
				pl_fmt targetFormat = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				pl_tex_params targetParams{};
				targetParams.w = ow;
				targetParams.h = oh;
				targetParams.format = targetFormat;
				targetParams.renderable = true;
				targetParams.host_readable = true;
				pl_tex targetTexture = pl_tex_create(gpu, &targetParams);
				DejudderHookTestDetail::PlTexGuard targetTextureGuard(gpu, &targetTexture);
				Assert::IsNotNull(targetTexture);
				pl_render_params params = pl_render_fast_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				auto target = [&]()
				{
					pl_frame t = TargetLutGpuFixture::MakeRgbFrame(targetTexture);
					t.repr.levels = PL_COLOR_LEVELS_FULL;
					t.color.transfer = PL_COLOR_TRC_BT_1886;
					return t;
				};
				auto download = [&]()
				{
					pl_gpu_finish(gpu);
					std::vector<RgbaPixel> output(static_cast<size_t>(ow) * oh);
					pl_tex_transfer_params d{};
					d.tex = targetTexture;
					d.ptr = output.data();
					Assert::IsTrue(pl_tex_download(gpu, &d));
					return output;
				};
				// The renderer's source frame, with the given hooks.
				auto renderSource = [&](const Dejudder::Planes& planes, std::vector<const pl_hook*> hooks)
				{
					pl_frame image{};
					image.num_planes = 2;
					image.planes[0].texture = planes.luma;
					image.planes[0].components = 1;
					image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
					image.planes[1].texture = planes.chroma;
					image.planes[1].components = 2;
					image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
					image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
					image.repr.sys = PL_COLOR_SYSTEM_BT_709;
					image.repr.levels = PL_COLOR_LEVELS_FULL;
					image.color.primaries = PL_COLOR_PRIM_BT_709;
					image.color.transfer = PL_COLOR_TRC_BT_1886;
					pl_frame_set_chroma_location(&image, PL_CHROMA_LEFT);
					pl_frame t = target();
					// libplacebo 7.360.1's PRE_OUTPUT bug: the renderer adds the
					// repair when a texture-input PRE_OUTPUT hook is present.
					OutputEncodingRepair::Hook repair;
					if (OutputEncodingRepair::Needed(hooks, nullptr, PL_LUT_UNKNOWN))
					{
						repair.SetTarget(t.repr);
						hooks.insert(hooks.begin(), repair.Get());
					}
					pl_render_params p = params;
					p.hooks = hooks.empty() ? nullptr : hooks.data();
					p.num_hooks = static_cast<int>(hooks.size());
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &t, &p));
					return download();
				};
				auto renderCached = [&](float shift, uint64_t sequence)
				{
					pl_tex out = nullptr;
					DejudderRendered::Geometry g;
					g.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
					g.targetCrop = { 0.0f, 0.0f, static_cast<float>(ow), static_cast<float>(oh) };
					Assert::IsTrue(rendered.Run(cache.Texture(sequence), warp.Field(), warp.FrameTrust(),
						warp.GetSettings().minTrustedShare, shift, g, out), ExtendedRangeGpuProbe::ToWide(rendered.Error()).c_str());
					pl_frame image = DejudderRendered::Frame(out, cache.Repr(), cache.Color());
					pl_frame t = target();
					std::vector<const pl_hook*> kept;
					const pl_render_params p = DejudderRendered::OutputOnly(params, {}, kept);
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &t, &p));
					return download();
				};
				auto best = [&](const std::vector<RgbaPixel>& moved, const std::vector<RgbaPixel>& own, int& bx, int& by)
				{
					double bestError = 1e30;
					for (int oy = -2; oy <= 4 * scale; ++oy)
						for (int ox = -2; ox <= 7 * scale; ++ox)
						{
							double error = 0.0;
							for (int y = 24 * scale; y < oh - 24 * scale; ++y)
								for (int x = 32 * scale; x < ow - 32 * scale; ++x)
								{
									const RgbaPixel& m = moved[static_cast<size_t>(y) * ow + x];
									const RgbaPixel& o = own[static_cast<size_t>(y - oy) * ow + (x - ox)];
									error += std::abs(m.r - o.r) + std::abs(m.g - o.g) + std::abs(m.b - o.b);
								}
							if (error < bestError) { bestError = error; bx = ox; by = oy; }
						}
				};

				// A with the cache armed: the picture is unchanged by the hook.
				const std::vector<RgbaPixel> own = renderSource(planesA.planes, {});
				cache.Arm(7);
				const std::vector<RgbaPixel> cachedOwn = renderSource(planesA.planes, { cache.Hook() });
				Assert::IsNotNull(cache.Texture(7), L"The cache hook did not keep A's picture");
				Assert::IsNull(cache.Texture(8));
				// The hook makes libplacebo keep A's picture in its 16-bit float
				// intermediate (as the LED measurement hook already does): at
				// most a code of rounding, and the encoding unchanged.
				{
					int maxDiff = 0;
					for (size_t i = 0; i < own.size(); ++i)
						maxDiff = std::max({ maxDiff, std::abs(own[i].r - cachedOwn[i].r), std::abs(own[i].g - cachedOwn[i].g),
							std::abs(own[i].b - cachedOwn[i].b) });
					report += "scale " + std::to_string(scale) + ": cache hook max " + std::to_string(maxDiff) + "; ";
					Assert::IsTrue(maxDiff <= 1, ExtendedRangeGpuProbe::ToWide("The cache hook changed A's picture: " + report).c_str());
				}

				Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes));
				// Hold: A exactly.
				const std::vector<RgbaPixel> held = renderCached(0.0f, 7);
				int heldMax = 0;
				for (size_t i = 0; i < own.size(); ++i)
					heldMax = std::max({ heldMax, std::abs(cachedOwn[i].r - held[i].r), std::abs(cachedOwn[i].g - held[i].g),
						std::abs(cachedOwn[i].b - held[i].b) });
				report += "hold max " + std::to_string(heldMax);
				Assert::AreEqual(0, heldMax, ExtendedRangeGpuProbe::ToWide("A zero shift must show A exactly\n" + report).c_str());

				// shift 0.5 by both paths.
				Dejudder::Planes warpedPlanes;
				Assert::IsTrue(warp.Warp(planesA.planes, 0.5f, warpedPlanes));
				const std::vector<RgbaPixel> bySource = renderSource(warpedPlanes, {});
				const std::vector<RgbaPixel> byRendered = renderCached(0.5f, 7);
				int sx = 0, sy = 0, rx = 0, ry = 0;
				best(bySource, own, sx, sy);
				best(byRendered, own, rx, ry);
				double sum = 0.0;
				int maxDiff = 0, count = 0, over2 = 0;
				for (int y = 24 * scale; y < oh - 24 * scale; ++y)
					for (int x = 32 * scale; x < ow - 32 * scale; ++x)
					{
						const RgbaPixel& m = bySource[static_cast<size_t>(y) * ow + x];
						const RgbaPixel& r = byRendered[static_cast<size_t>(y) * ow + x];
						for (int d : { std::abs(m.r - r.r), std::abs(m.g - r.g), std::abs(m.b - r.b) })
						{
							sum += d;
							maxDiff = std::max(maxDiff, d);
							over2 += d > 2 ? 1 : 0;
							++count;
						}
					}
				char line[200];
				std::snprintf(line, sizeof(line), "; moved source (%d,%d) rendered (%d,%d); interior diff mean %.3f max %d, %.2f%% over 2 codes\n",
					sx, sy, rx, ry, sum / count, maxDiff, 100.0 * over2 / count);
				report += line;
				Assert::IsTrue(rx == dx * scale / 2 && ry == dy * scale / 2 && sx == rx && sy == ry,
					ExtendedRangeGpuProbe::ToWide("The rendered extra moved differently\n" + report).c_str());
				Assert::IsTrue(sum / count <= 0.5 && over2 <= count / 100,
					ExtendedRangeGpuProbe::ToWide("The rendered extra differs from the source extra: " + report).c_str());

				// A cut (nothing trusted): A exactly.
				Assert::IsTrue(warp.Estimate(planesA.planes, planesCut.planes));
				const std::vector<RgbaPixel> atCut = renderCached(0.5f, 7);
				for (size_t i = 0; i < own.size(); ++i)
					Assert::IsTrue(cachedOwn[i].r == atCut[i].r && cachedOwn[i].g == atCut[i].g && cachedOwn[i].b == atCut[i].b,
						L"A cut must show A exactly");
				pl_tex_destroy(gpu, &targetTexture);
			}
			// Audit stage10-6d item 2: a fractional destination rectangle.
			// libplacebo renders onto it rounded; the extra uses the same
			// rounding, so a hold is still A exactly (not a resample).
			{
				const auto r = DejudderRendered::Rounded({ 0.0f, 0.0f, 256.0f, 128.0f },
					{ 10.4f, 5.6f, 250.3f, 120.5f }, 256.0f, 128.0f);
				Assert::IsTrue(r.target.x0 == 10.0f && r.target.y0 == 6.0f && r.target.x1 == 250.0f && r.target.y1 == 121.0f);
				Assert::AreEqual(-0.4f * 256.0f / 239.9f, r.source.x0, 1e-4f);
				pl_fmt targetFormat = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				pl_tex_params tp{};
				tp.w = width;
				tp.h = height;
				tp.format = targetFormat;
				tp.renderable = true;
				tp.host_readable = true;
				tp.blit_dst = true;
				pl_tex targetTexture = pl_tex_create(gpu, &tp);
				DejudderHookTestDetail::PlTexGuard targetTextureGuard(gpu, &targetTexture);
				pl_render_params params = pl_render_fast_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				const pl_rect2df fractional = { 10.4f, 5.6f, 250.3f, 120.5f };
				auto frameTarget = [&](const pl_rect2df& crop)
				{
					pl_frame t = TargetLutGpuFixture::MakeRgbFrame(targetTexture);
					t.color.transfer = PL_COLOR_TRC_BT_1886;
					t.crop = crop;
					return t;
				};
				auto download = [&]()
				{
					pl_gpu_finish(gpu);
					std::vector<RgbaPixel> output(static_cast<size_t>(width) * height);
					pl_tex_transfer_params d{};
					d.tex = targetTexture;
					d.ptr = output.data();
					Assert::IsTrue(pl_tex_download(gpu, &d));
					return output;
				};
				pl_frame image{};
				image.num_planes = 2;
				image.planes[0].texture = planesA.planes.luma;
				image.planes[0].components = 1;
				image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				image.planes[1].texture = planesA.planes.chroma;
				image.planes[1].components = 2;
				image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				image.repr.sys = PL_COLOR_SYSTEM_BT_709;
				image.repr.levels = PL_COLOR_LEVELS_FULL;
				image.color.primaries = PL_COLOR_PRIM_BT_709;
				image.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_frame_set_chroma_location(&image, PL_CHROMA_LEFT);
				std::vector<const pl_hook*> hooks = { cache.Hook() };
				OutputEncodingRepair::Hook repair;
				pl_frame t = frameTarget(fractional);
				if (OutputEncodingRepair::Needed(hooks, nullptr, PL_LUT_UNKNOWN))
				{
					repair.SetTarget(t.repr);
					hooks.insert(hooks.begin(), repair.Get());
				}
				pl_render_params p = params;
				p.hooks = hooks.data();
				p.num_hooks = static_cast<int>(hooks.size());
				const float black[] = { 0.0f, 0.0f, 0.0f };
				pl_frame_clear(gpu, &t, black);
				cache.Arm(9);
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &t, &p));
				const std::vector<RgbaPixel> shown = download();
				Assert::IsNotNull(cache.Texture(9));
				Assert::IsTrue(cache.Texture(9)->params.w == 240 && cache.Texture(9)->params.h == 115,
					L"The cache is not libplacebo's rounded rectangle");
				const auto rounded = DejudderRendered::Rounded(image.crop.x1 > 0 ? image.crop :
					pl_rect2df{ 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) }, fractional,
					static_cast<float>(width), static_cast<float>(height));
				DejudderRendered::Geometry g;
				g.sourceCrop = rounded.source;
				g.targetCrop = rounded.target;
				pl_tex out = nullptr;
				Assert::IsTrue(rendered.Run(cache.Texture(9), warp.Field(), warp.FrameTrust(),
					warp.GetSettings().minTrustedShare, 0.0f, g, out));
				pl_frame held = DejudderRendered::Frame(out, cache.Repr(), cache.Color());
				pl_frame ht = frameTarget(rounded.target);
				std::vector<const pl_hook*> kept;
				const pl_render_params hp = DejudderRendered::OutputOnly(params, {}, kept);
				pl_frame_clear(gpu, &ht, black);
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &held, &ht, &hp));
				const std::vector<RgbaPixel> heldPixels = download();
				int maxDiff = 0;
				for (int y = 6; y < 121; ++y)
					for (int x = 10; x < 250; ++x)
					{
						const RgbaPixel& a1 = shown[static_cast<size_t>(y) * width + x];
						const RgbaPixel& b1 = heldPixels[static_cast<size_t>(y) * width + x];
						maxDiff = std::max({ maxDiff, std::abs(a1.r - b1.r), std::abs(a1.g - b1.g), std::abs(a1.b - b1.b) });
					}
				report += "fractional crop: hold max " + std::to_string(maxDiff) + "\n";
				Assert::AreEqual(0, maxDiff, ExtendedRangeGpuProbe::ToWide("A fractional crop resampled the extra: " + report).c_str());
				pl_tex_destroy(gpu, &targetTexture);
			}
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			// 7.360.1 logs its PRE_OUTPUT encoding bug for the cache hook (a
			// texture-input PRE_OUTPUT hook); VP's repair is in A's chain.
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
			Assert::IsTrue(cache.Copies() == 3 && cache.Failed() == 0);
			cache.Release();
			Assert::IsNull(cache.Texture(9), L"Release must drop the cached picture");
		}

		TEST_METHOD(DejudderGlobalPriorFindsAPanBeyondTheCoarseRange)
		{
			// D1: a pan of (140, -20) source px per frame is beyond the coarse
			// search (about +-126 px with the refinements): without the prior the
			// blocks miss it; with it they are within half a pixel, and both warps
			// move the picture by shift x the pan.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 512, height = 256;
			static constexpr int dx = 140, dy = -20;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			// Blocks whose content stays in the picture in both frames.
			std::wstring misses;
			auto countRight = [&](const DejudderField& field)
			{
				int total = 0, right = 0;
				misses.clear();
				for (int by = 3; by < field.blocksY - 3; ++by)
					for (int bx = 1; bx * 16 + 16 + dx < width - 16; ++bx)
					{
						++total;
						const bool ok = field.trusted(bx, by) && std::fabs(field.vx(bx, by) - dx) <= 0.5f &&
							std::fabs(field.vy(bx, by) - dy) <= 0.5f;
						right += ok ? 1 : 0;
						if (!ok && misses.size() < 600)
							misses += L" (" + std::to_wstring(bx) + L"," + std::to_wstring(by) + L": " +
								std::to_wstring(field.vx(bx, by)) + L"," + std::to_wstring(field.vy(bx, by)) +
								(field.trusted(bx, by) ? L" t)" : L" u)");
					}
				return std::make_pair(right, total);
			};
			Dejudder::Settings settings = DejudderTestSettings();
			Dejudder::MotionWarp without(fixture.Log(), gpu, settings);
			Assert::IsTrue(without.Estimate(planesA.planes, planesB.planes));
			const auto off = countRight(DownloadField(gpu, without));
			settings.globalPrior = true;
			Dejudder::MotionWarp with(fixture.Log(), gpu, settings);
			Assert::IsTrue(with.Estimate(planesA.planes, planesB.planes), ExtendedRangeGpuProbe::ToWide(with.LastError()).c_str());
			const auto on = countRight(DownloadField(gpu, with));
			const DejudderField global = DownloadField(gpu, with, with.GlobalVector());
			const std::wstring message = L"right blocks without the prior " + std::to_wstring(off.first) + L", with " +
				std::to_wstring(on.first) + L" of " + std::to_wstring(on.second) + L"; global (1/8 texels) " +
				std::to_wstring(global.texels[0]) + L", " + std::to_wstring(global.texels[1]) + L" ratio " +
				std::to_wstring(global.texels[2]) + L"; misses:" + misses + L"; log: " + std::wstring(log.begin(), log.end());
			Assert::IsTrue(off.first * 100 < off.second * 20, (L"the pan should be beyond the plain search: " + message).c_str());
			Assert::IsTrue(on.first * 100 >= on.second * 95, message.c_str());
			Assert::IsTrue(std::fabs(global.texels[0] - dx / 8.0f) <= 0.5f && std::fabs(global.texels[1] - dy / 8.0f) <= 0.5f &&
				global.texels[2] < 0.9f, message.c_str());

			// shift 0.5: (70, -10), both paths, on blocks whose content stays in the
			// picture (from x 352 on it leaves at 140 px per frame: those hold).
			const BothPaths warped = WarpBothPaths(fixture, with, a, planesA.planes, 0.5f);
			auto expected = [](int x, int y) { return DejudderTexture(x - 70, y + 10); };
			const double sourceOk = MatchingPercent(warped.source, width, 96, 40, 340, height - 40, expected, kSourceTolerance);
			const double renderedOk = MatchingPercent(warped.rendered, width, 96, 40, 340, height - 40, expected, kRenderedTolerance);
			Assert::IsTrue(sourceOk >= 90.0 && renderedOk >= 90.0, (L"warped by (70, -10): source " +
				std::to_wstring(sourceOk) + L"%, rendered " + std::to_wstring(renderedOk) + L"%; " + message).c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderMotionScaledStrength)
		{
			// D2: a static scene gives scale 0; a pan of 8 px with lo 0 / hi 16
			// gives 0.5, and both warps then move the picture by shift x 0.5 x 8.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 256, height = 128;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			const DejudderFrame pan = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - 8, y); },
				[](int x, int y, int c) { return DejudderTexture((x - 4) * 2, y, 7 + c); });
			DejudderGpuPlanes planesA, planesPan;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, pan, planesPan);
			Dejudder::Settings settings = DejudderTestSettings();
			settings.motionScaleLo = 0.0f;
			settings.motionScaleHi = 16.0f;
			settings.strengthRate = 1.0f;   // the rate limit has its own test
			{
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				Assert::IsTrue(warp.Estimate(planesA.planes, planesA.planes));
				const auto trust = DownloadFrameTrust(gpu, warp);
				Assert::IsTrue(trust[0] > 0.9f && trust[1] == 0.0f,
					(L"static: share " + std::to_wstring(trust[0]) + L", scale " + std::to_wstring(trust[1])).c_str());
			}
			Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
			Assert::IsTrue(warp.Estimate(planesA.planes, planesPan.planes));
			const auto trust = DownloadFrameTrust(gpu, warp);
			Assert::IsTrue(std::fabs(trust[2] - 8.0f) < 0.3f && std::fabs(trust[1] - 0.5f) < 0.02f,
				(L"pan 8: mean |v| " + std::to_wstring(trust[2]) + L", scale " + std::to_wstring(trust[1])).c_str());
			// shift = 0.5 / scale: the warps apply the GPU's scale, so the picture
			// lands exactly 4 px on (8 px if the scale were ignored).
			const BothPaths warped = WarpBothPaths(fixture, warp, a, planesA.planes, 0.5f / trust[1]);
			auto expected = [](int x, int y) { return DejudderTexture(x - 4, y); };
			const double sourceOk = MatchingPercent(warped.source, width, 24, 24, width - 24, height - 24, expected, kSourceTolerance);
			const double renderedOk = MatchingPercent(warped.rendered, width, 24, 24, width - 24, height - 24, expected, kRenderedTolerance);
			auto unscaled = [](int x, int y) { return DejudderTexture(x - 8, y); };
			const double sourceUnscaled = MatchingPercent(warped.source, width, 24, 24, width - 24, height - 24, unscaled, kSourceTolerance);
			Assert::IsTrue(sourceOk >= 90.0 && renderedOk >= 90.0 && sourceUnscaled < 50.0, (L"shift x scale 0.5 = 4 px: source " +
				std::to_wstring(sourceOk) + L"%, rendered " + std::to_wstring(renderedOk) + L"% (unscaled 8 px " +
				std::to_wstring(sourceUnscaled) + L"%)").c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderTrustAdaptiveStrengthAndRateLimit)
		{
			// D4: half the picture cut (salt-99) gives a share between the hold
			// and full strength, so the scale is between 0 and 1 and both warps
			// move the trusted half by shift x scale; a full cut holds (share
			// below the minimum, scale 0). Then the rate limit: static -> pan
			// with D2 ramps by 0.25 per source frame.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 256, height = 128;
			static constexpr int dx = 12, dy = 6;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			const DejudderFrame half = MakeDejudderFrame(width, height,
				[](int x, int y) { return x < 128 ? DejudderTexture(x, y, 99) : DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return x < 64 ? DejudderTexture(x * 2, y, 99 + c) : DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			const DejudderFrame cut = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y, 99); }, chroma);
			DejudderGpuPlanes planesA, planesHalf, planesCut;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, half, planesHalf);
			UploadDejudderFrame(gpu, cut, planesCut);
			Dejudder::Settings settings = DejudderTestSettings();
			settings.trustScaleFull = 0.9f;
			settings.strengthRate = 1.0f;
			{
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				Assert::IsTrue(warp.Estimate(planesA.planes, planesHalf.planes));
				const auto trust = DownloadFrameTrust(gpu, warp);
				const float expectedScale = (trust[0] - 0.25f) / (0.9f - 0.25f);
				Assert::IsTrue(trust[0] > 0.3f && trust[0] < 0.6f && std::fabs(trust[1] - expectedScale) < 0.01f &&
					trust[1] > 0.05f && trust[1] < 0.95f,
					(L"half cut: share " + std::to_wstring(trust[0]) + L", scale " + std::to_wstring(trust[1])).c_str());
				// The trusted (right) half moves by shift x scale x (12, 6): with
				// shift = 1 / scale it lands at the full motion.
				const BothPaths warped = WarpBothPaths(fixture, warp, a, planesA.planes, 1.0f / trust[1]);
				auto expected = [](int x, int y) { return DejudderTexture(x - dx, y - dy); };
				const double sourceOk = MatchingPercent(warped.source, width, 160, 24, width - 24, height - 24, expected, kSourceTolerance);
				const double renderedOk = MatchingPercent(warped.rendered, width, 160, 24, width - 24, height - 24, expected, kRenderedTolerance);
				Assert::IsTrue(sourceOk >= 85.0 && renderedOk >= 85.0, (L"half cut, trusted half: source " +
					std::to_wstring(sourceOk) + L"%, rendered " + std::to_wstring(renderedOk) + L"%").c_str());
				Assert::IsTrue(warp.Estimate(planesA.planes, planesCut.planes));
				const auto cutTrust = DownloadFrameTrust(gpu, warp);
				Assert::IsTrue(cutTrust[0] < 0.25f && cutTrust[1] == 0.0f,
					(L"full cut: share " + std::to_wstring(cutTrust[0]) + L", scale " + std::to_wstring(cutTrust[1])).c_str());
				const BothPaths held = WarpBothPaths(fixture, warp, a, planesA.planes, 0.5f);
				auto own = [](int x, int y) { return DejudderTexture(x, y); };
				Assert::IsTrue(MatchingPercent(held.source, width, 0, 0, width, height, own, kSourceTolerance) == 100.0 &&
					MatchingPercent(held.rendered, width, 0, 0, width, height, own, kRenderedTolerance) == 100.0,
					L"a full cut holds A in both paths");
			}
			// The rate limit (D2 on: static, then three pan frames).
			Dejudder::Settings ramp = DejudderTestSettings();
			ramp.motionScaleLo = 0.25f;
			ramp.motionScaleHi = 1.5f;
			ramp.strengthRate = 0.25f;
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes planesB;
			UploadDejudderFrame(gpu, b, planesB);
			Dejudder::MotionWarp warp(fixture.Log(), gpu, ramp);
			std::wstring sequence;
			float scales[4] = {};
			for (int frame = 0; frame < 4; ++frame)
			{
				Assert::IsTrue(warp.Estimate(planesA.planes, frame == 0 ? planesA.planes : planesB.planes));
				scales[frame] = DownloadFrameTrust(gpu, warp)[1];
				sequence += std::to_wstring(scales[frame]) + L" ";
			}
			Assert::IsTrue(scales[0] == 0.0f && std::fabs(scales[1] - 0.25f) < 0.01f && std::fabs(scales[2] - 0.5f) < 0.01f &&
				std::fabs(scales[3] - 0.75f) < 0.01f, (L"static then pan: " + sequence).c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderVectorSmoothing)
		{
			// D3 on constructed fields over real planes (A: a pan of (12, 6)
			// with a 48x48 object that is gone in B). A trusted isolated outlier
			// cannot be made from real frames (the search window's margin breaks
			// its neighbours' trust too), so the raw field is built from the
			// real one and passed to Smooth():
			// - block (2, 2) set to a trusted (20, 6): replaced by the median (12, 6);
			// - block (12, 5) set untrusted; its content matches at (12, 6): promoted;
			// - the object's centre block (7, 3) untrusted with its 8 neighbours
			//   set to a trusted (12, 6): its own content (the object) does not
			//   match there (planner answer 4), so it stays held.
			// Then the whole Estimate with D3 on keeps the pan, and both warps
			// move the former outlier with the pan.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 256, height = 128;
			static constexpr int dx = 12, dy = 6, ox = 96, oy = 32;
			auto inA = [](int x, int y) { return x >= ox && x < ox + 48 && y >= oy && y < oy + 48; };
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[&](int x, int y) { return inA(x, y) ? DejudderTexture(x, y, 55) : DejudderTexture(x, y); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			Dejudder::Settings settings = DejudderTestSettings();
			Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
			Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes));
			const DejudderField real = DownloadField(gpu, warp);
			Assert::IsTrue(real.trusted(2, 2) && real.trusted(12, 5) && !real.trusted(7, 3),
				L"the real field: (2, 2) and (12, 5) trusted, the object's centre held");

			std::vector<float> texels = real.texels;
			auto set = [&](int bx, int by, float vx, float vy, float trust)
			{
				float* t = &texels[(by * real.blocksX + bx) * 4];
				t[0] = vx; t[1] = vy; t[2] = trust;
			};
			set(2, 2, 20.0f, 6.0f, 1.0f);
			set(12, 5, 0.0f, 0.0f, 0.0f);
			for (int by = 2; by <= 4; ++by)
				for (int bx = 6; bx <= 8; ++bx)
					if (bx != 7 || by != 3)
						set(bx, by, static_cast<float>(dx), static_cast<float>(dy), 1.0f);
			std::vector<uint16_t> halfs(texels.size());
			for (size_t i = 0; i < texels.size(); ++i)
				halfs[i] = FloatToHalf(texels[i]);
			pl_tex_params rp{};
			rp.w = real.blocksX;
			rp.h = real.blocksY;
			rp.format = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			rp.sampleable = true;
			rp.initial_data = halfs.data();
			pl_tex raw = rp.format ? pl_tex_create(gpu, &rp) : nullptr;
			DejudderHookTestDetail::PlTexGuard rawGuard(gpu, &raw);
			Assert::IsNotNull(raw);
			const bool smoothed = warp.Smooth(raw);
			pl_tex_destroy(gpu, &raw);
			Assert::IsTrue(smoothed, ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
			const DejudderField after = DownloadField(gpu, warp);
			auto describe = [&](int bx, int by)
			{
				return L"(" + std::to_wstring(after.vx(bx, by)) + L", " + std::to_wstring(after.vy(bx, by)) +
					(after.trusted(bx, by) ? L", trusted)" : L", held)");
			};
			const std::wstring message = L"outlier " + describe(2, 2) + L"; promoted " + describe(12, 5) +
				L"; object centre " + describe(7, 3);
			auto isPan = [&](int bx, int by)
			{
				return after.trusted(bx, by) && std::fabs(after.vx(bx, by) - dx) < 0.6f && std::fabs(after.vy(bx, by) - dy) < 0.6f;
			};
			Assert::IsTrue(isPan(2, 2), (L"the outlier takes the median: " + message).c_str());
			Assert::IsTrue(isPan(12, 5), (L"a matching block is promoted: " + message).c_str());
			Assert::IsFalse(after.trusted(7, 3), (L"new content is not promoted: " + message).c_str());

			// Both warps move the former outlier block with the pan (shift 0.5).
			const BothPaths warped = WarpBothPaths(fixture, warp, a, planesA.planes, 0.5f);
			auto expected = [](int x, int y) { return DejudderTexture(x - 6, y - 3); };
			const double sourceOk = MatchingPercent(warped.source, width, 40, 38, 52, 50, expected, kSourceTolerance);
			const double renderedOk = MatchingPercent(warped.rendered, width, 40, 38, 52, 50, expected, kRenderedTolerance);
			Assert::IsTrue(sourceOk >= 90.0 && renderedOk >= 90.0, (L"the former outlier warped with the pan: source " +
				std::to_wstring(sourceOk) + L"%, rendered " + std::to_wstring(renderedOk) + L"%").c_str());

			// The whole Estimate with D3 on: the pan unchanged away from the object.
			settings.vectorSmooth = true;
			Dejudder::MotionWarp smooth(fixture.Log(), gpu, settings);
			Assert::IsTrue(smooth.Estimate(planesA.planes, planesB.planes), ExtendedRangeGpuProbe::ToWide(smooth.LastError()).c_str());
			const DejudderField full = DownloadField(gpu, smooth);
			int interior = 0, right = 0;
			for (int by = 2; by < full.blocksY - 2; ++by)
				for (int bx = 2; bx < full.blocksX - 2; ++bx)
				{
					if (bx >= 5 && bx <= 9 && by >= 1 && by <= 5)
						continue;   // the object and its margin
					++interior;
					right += (full.trusted(bx, by) && std::fabs(full.vx(bx, by) - dx) < 0.6f && std::fabs(full.vy(bx, by) - dy) < 0.6f) ? 1 : 0;
				}
			Assert::IsTrue(right * 100 >= interior * 95, (L"the pan with D3 on: " + std::to_wstring(right) + L" of " +
				std::to_wstring(interior)).c_str());
			Assert::IsFalse(full.trusted(7, 3), L"the object's centre stays held with D3 on");
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderOcclusionFillFromB)
		{
			// D5 (source warp): an object in A that is gone in B leaves its
			// place as new content in B. With the fill on, the held place shows
			// B there; off (and in the rendered path, not wired yet) it holds A.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 256, height = 128;
			static constexpr int dx = 12, dy = 6, ox = 96, oy = 32;
			auto inA = [](int x, int y) { return x >= ox && x < ox + 48 && y >= oy && y < oy + 48; };
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[&](int x, int y) { return inA(x, y) ? DejudderTexture(x, y, 55) : DejudderTexture(x, y); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			auto inner = [&](const std::vector<float>& image, bool fromB)
			{
				// The object's interior, away from its edges (blocks of 16).
				return MatchingPercent(image, width, ox + 16, oy + 16, ox + 32, oy + 32,
					[&](int x, int y) { return fromB ? b.luma[y * width + x] : a.luma[y * width + x]; },
					kSourceTolerance + 1.0f);
			};
			Dejudder::Settings settings = DejudderTestSettings();
			Dejudder::MotionWarp off(fixture.Log(), gpu, settings);
			Assert::IsTrue(off.Estimate(planesA.planes, planesB.planes));
			const BothPaths held = WarpBothPaths(fixture, off, a, planesA.planes, 0.5f);
			settings.occlusionFill = true;
			Dejudder::MotionWarp on(fixture.Log(), gpu, settings);
			Assert::IsTrue(on.Estimate(planesA.planes, planesB.planes), ExtendedRangeGpuProbe::ToWide(on.LastError()).c_str());
			const BothPaths filled = WarpBothPaths(fixture, on, a, planesA.planes, 0.5f);
			const double heldA = inner(held.source, false), filledB = inner(filled.source, true);
			Assert::IsTrue(heldA >= 95.0 && filledB >= 95.0, (L"object place: off holds A " + std::to_wstring(heldA) +
				L"%, on shows B " + std::to_wstring(filledB) + L"%").c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderGlobalTwoFindsTwoMotionsBeyondTheCoarseRange)
		{
			// M2 (owner 2026-10-13 night): the top half pans +140 px and the
			// bottom half -140 px, both beyond the coarse search; D1 alone is not
			// confident (two equal candidates) so neither half is found. With
			// the second candidate both halves are within half a pixel.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 512, height = 256;
			static constexpr int dx = 140;
			auto lumaA = [](int x, int y) { return y < 128 ? DejudderTexture(x, y, 3) : DejudderTexture(x, y, 9); };
			auto lumaB = [](int x, int y) { return y < 128 ? DejudderTexture(x - dx, y, 3) : DejudderTexture(x + dx, y, 9); };
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height, lumaA, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height, lumaB,
				[](int x, int y, int c) { return DejudderTexture((x - (y < 128 ? dx : -dx) / 2) * 2, y, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			auto count = [&](const DejudderField& field, bool top)
			{
				int total = 0, right = 0;
				const int want = top ? dx : -dx;
				for (int by = top ? 2 : 10; by < (top ? 6 : field.blocksY - 2); ++by)
					for (int bx = 1; bx < field.blocksX - 1; ++bx)
					{
						const int x0 = bx * 16;
						if (top ? x0 + 16 + dx >= width - 16 : x0 - dx < 16) continue;   // leaves the picture
						++total;
						right += field.trusted(bx, by) && std::fabs(field.vx(bx, by) - want) <= 0.5f && std::fabs(field.vy(bx, by)) <= 0.5f ? 1 : 0;
					}
				return std::make_pair(right, total);
			};
			auto run = [&](bool two)
			{
				Dejudder::Settings settings = DejudderTestSettings();
				settings.globalPrior = true;
				settings.globalTwo = two;
				settings.minTrustedShare = 0.0f;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes), ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
				const DejudderField field = DownloadField(gpu, warp);
				return std::make_pair(count(field, true), count(field, false));
			};
			const auto one = run(false), two = run(true);
			const std::wstring message = L"right blocks, one candidate: top " + std::to_wstring(one.first.first) + L"/" +
				std::to_wstring(one.first.second) + L", bottom " + std::to_wstring(one.second.first) + L"/" + std::to_wstring(one.second.second) +
				L"; two: top " + std::to_wstring(two.first.first) + L"/" + std::to_wstring(two.first.second) + L", bottom " +
				std::to_wstring(two.second.first) + L"/" + std::to_wstring(two.second.second) + L"; log: " + std::wstring(log.begin(), log.end());
			Assert::IsTrue(one.first.first * 100 < one.first.second * 50 || one.second.first * 100 < one.second.second * 50,
				(L"one candidate should miss a half: " + message).c_str());
			Assert::IsTrue(two.first.first * 100 >= two.first.second * 90 && two.second.first * 100 >= two.second.second * 90, message.c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderRegionalHoldWarpsTheMatchedAreaUnlessACut)
		{
			// M3 (planner Q9): a band pans 8 px while the rest of the picture is
			// new noise every frame (hard motion: few blocks match, the picture's
			// brightness distribution unchanged). Off: the whole frame holds. On:
			// the band's blocks warp (FrameTrust().r at least min_share, the
			// band trusted) - and no cut. A real cut (new, darker content) still
			// holds the whole frame with the regional hold on.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 512, height = 512;
			static constexpr int dx = 8;
			auto noise = [](int x, int y, unsigned seed)
			{
				const unsigned h = (static_cast<unsigned>(x) * 73856093u) ^ (static_cast<unsigned>(y) * 19349663u) ^ (seed * 83492791u);
				return static_cast<uint16_t>(8000 + ((h * 2654435761u) >> 16) % 40000u);
			};
			auto band = [](int y) { return y >= 192 && y < 288; };   // 6 block rows of 16 (under a quarter)
			auto chroma = [](int x, int y, int c) { return static_cast<uint16_t>(32768 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[&](int x, int y) { return band(y) ? DejudderTexture(x, y, 5) : noise(x, y, 1); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[&](int x, int y) { return band(y) ? DejudderTexture(x - dx, y, 5) : noise(x, y, 2); }, chroma);
			const DejudderFrame cut = MakeDejudderFrame(width, height,
				[&](int x, int y) { return static_cast<uint16_t>(2000 + (DejudderTexture(x, y, 77) - 8000) / 8); }, chroma);
			DejudderGpuPlanes planesA, planesB, planesCut;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			UploadDejudderFrame(gpu, cut, planesCut);
			struct Result { float r = 0, share = 0; int bandTrusted = 0, bandTotal = 0; };
			auto run = [&](bool regional, const Dejudder::Planes& second)
			{
				Dejudder::Settings settings = DejudderTestSettings();
				settings.globalPrior = true;
				settings.regionalHold = regional;
				settings.minTrustedShare = 0.25f;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				Assert::IsTrue(warp.Estimate(planesA.planes, second), ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
				Result result;
				result.r = DownloadFrameTrust(gpu, warp)[0];
				const DejudderField field = DownloadField(gpu, warp);
				int trusted = 0;
				for (int by = 0; by < field.blocksY; ++by)
					for (int bx = 0; bx < field.blocksX; ++bx)
					{
						trusted += field.trusted(bx, by) ? 1 : 0;
						if (by >= 13 && by < 17 && bx >= 1 && bx < field.blocksX - 2)
						{
							++result.bandTotal;
							result.bandTrusted += field.trusted(bx, by) && std::fabs(field.vx(bx, by) - dx) <= 0.5f ? 1 : 0;
						}
					}
				result.share = static_cast<float>(trusted) / (field.blocksX * field.blocksY);
				return result;
			};
			const Result off = run(false, planesB.planes), on = run(true, planesB.planes), cutOn = run(true, planesCut.planes);
			const std::wstring message = L"off: r " + std::to_wstring(off.r) + L" share " + std::to_wstring(off.share) + L"; on: r " +
				std::to_wstring(on.r) + L" share " + std::to_wstring(on.share) + L" band " + std::to_wstring(on.bandTrusted) + L"/" +
				std::to_wstring(on.bandTotal) + L"; cut (on): r " + std::to_wstring(cutOn.r) + L" share " + std::to_wstring(cutOn.share) +
				L"; log: " + std::wstring(log.begin(), log.end());
			Assert::IsTrue(off.share < 0.25f && off.r < 0.25f, (L"hard motion: few blocks match, off holds the frame: " + message).c_str());
			Assert::IsTrue(on.r >= 0.25f, (L"on: not a cut, the holds stay per block: " + message).c_str());
			Assert::IsTrue(on.bandTrusted * 100 >= on.bandTotal * 80, (L"on: the band is trusted: " + message).c_str());
			Assert::IsTrue(cutOn.r < 0.25f, (L"a real cut still holds the whole frame: " + message).c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderTextureToleranceTrustsGrainyTextureWithoutFlatFalseMatches)
		{
			// M1: a pan of 6 px with fresh grain on a detailed texture: the
			// correct match differs by more than the fixed tolerance, so few
			// blocks are trusted; with the texture allowance most are, with the
			// right vector. Off is today exactly (the same field).
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 512, height = 256;
			static constexpr int dx = 6;
			auto grain = [](int x, int y, unsigned seed)
			{
				const unsigned h = (static_cast<unsigned>(x) * 73856093u) ^ (static_cast<unsigned>(y) * 19349663u) ^ (seed * 83492791u);
				return static_cast<int>(((h * 2654435761u) >> 16) % 8000u) - 4000;
			};
			auto chroma = [](int x, int y, int c) { return static_cast<uint16_t>(32768 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[&](int x, int y) { return static_cast<uint16_t>(DejudderTexture(x, y, 11) + grain(x, y, 1)); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[&](int x, int y) { return static_cast<uint16_t>(DejudderTexture(x - dx, y, 11) + grain(x, y, 2)); }, chroma);
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			auto run = [&](float textureTolerance)
			{
				Dejudder::Settings settings = DejudderTestSettings();
				settings.globalPrior = true;
				settings.matchTolerance = 3.0f;
				settings.textureTolerance = textureTolerance;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes), ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
				const DejudderField field = DownloadField(gpu, warp);
				int trusted = 0, right = 0, total = 0;
				for (int by = 1; by < field.blocksY - 1; ++by)
					for (int bx = 1; bx < field.blocksX - 2; ++bx)
					{
						++total;
						trusted += field.trusted(bx, by) ? 1 : 0;
						right += field.trusted(bx, by) && std::fabs(field.vx(bx, by) - dx) <= 0.5f && std::fabs(field.vy(bx, by)) <= 0.5f ? 1 : 0;
					}
				return std::make_tuple(trusted, right, total);
			};
			const auto off = run(0.0f), on = run(0.5f);
			const std::wstring message = L"trusted / right / blocks: off " + std::to_wstring(std::get<0>(off)) + L"/" +
				std::to_wstring(std::get<1>(off)) + L"/" + std::to_wstring(std::get<2>(off)) + L", allowance 0.5 " +
				std::to_wstring(std::get<0>(on)) + L"/" + std::to_wstring(std::get<1>(on)) + L"/" + std::to_wstring(std::get<2>(on)) +
				L"; log: " + std::wstring(log.begin(), log.end());
			Assert::IsTrue(std::get<0>(off) * 100 < std::get<2>(off) * 50, (L"grain: the fixed tolerance trusts few: " + message).c_str());
			Assert::IsTrue(std::get<1>(on) * 100 >= std::get<2>(on) * 80, (L"the allowance trusts most, rightly: " + message).c_str());
			Assert::IsTrue(std::get<0>(on) - std::get<1>(on) <= std::get<2>(on) / 50, (L"and no wrong trusted vectors: " + message).c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderFadeMatchFollowsASmoothFadeAndHoldsAFlash)
		{
			// M4 (planner Q11): a pan of 6 px while the picture darkens 6% a
			// frame. Without the fade match the blocks do not match (held).
			// With it, from the second pair of the fade on, the blocks match with
			// the right vector and the strength is the floor; a one-frame flash
			// (a bright frame between two normal ones) is not a smooth fade and
			// holds.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 512, height = 256;
			auto frame = [&](int shift, double level)
			{
				return MakeDejudderFrame(width, height, [=](int x, int y) {
					return static_cast<uint16_t>(4096 + (DejudderTexture(x - shift, y, 13) - 4096) * level); },
					[](int x, int y, int c) { return static_cast<uint16_t>(32768 + c); });
			};
			std::vector<DejudderFrame> fade;
			for (int f = 0; f < 4; ++f) fade.push_back(frame(6 * f, 1.0 - 0.06 * f));
			std::vector<std::unique_ptr<DejudderGpuPlanes>> up;
			for (const DejudderFrame& f : fade) { up.push_back(std::make_unique<DejudderGpuPlanes>()); UploadDejudderFrame(gpu, f, *up.back()); }
			struct Result { int right = 0, total = 0; float scale = 0; };
			auto run = [&](bool fadeMatch, const std::vector<Dejudder::Planes>& seq)
			{
				Dejudder::Settings settings = DejudderTestSettings();
				settings.globalPrior = true;
				settings.fadeMatch = fadeMatch;
				settings.fadeFloor = 0.25f;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				for (size_t k = 0; k + 1 < seq.size(); ++k)
				{
					const bool estimated = warp.Estimate(seq[k], seq[k + 1]);
					Assert::IsTrue(estimated, (L"estimate " + std::to_wstring(k) + (fadeMatch ? L" (fade match): " : L": ") +
						ExtendedRangeGpuProbe::ToWide(warp.LastError()) + L"; log: " + std::wstring(log.begin(), log.end())).c_str());
				}
				const DejudderField field = DownloadField(gpu, warp);
				Result r;
				for (int by = 1; by < field.blocksY - 1; ++by)
					for (int bx = 1; bx < field.blocksX - 2; ++bx)
					{
						++r.total;
						r.right += field.trusted(bx, by) && std::fabs(field.vx(bx, by) - 6.0f) <= 0.5f ? 1 : 0;
					}
				r.scale = DownloadFrameTrust(gpu, warp)[1];
				return r;
			};
			std::vector<Dejudder::Planes> seq;
			for (auto& p : up) seq.push_back(p->planes);
			const Result off = run(false, seq), on = run(true, seq);
			// A flash: normal, bright (x1.4), normal again; the last pair is
			// bright -> normal after normal -> bright: not the same direction.
			const DejudderFrame bright = frame(6, 1.4), normal2 = frame(12, 1.0);
			DejudderGpuPlanes pBright, pNormal2;
			UploadDejudderFrame(gpu, bright, pBright);
			UploadDejudderFrame(gpu, normal2, pNormal2);
			const Result flash = run(true, { up[0]->planes, pBright.planes, pNormal2.planes });
			const std::wstring message = L"right / blocks (strength): off " + std::to_wstring(off.right) + L"/" + std::to_wstring(off.total) +
				L" (" + std::to_wstring(off.scale) + L"), fade match " + std::to_wstring(on.right) + L"/" + std::to_wstring(on.total) + L" (" +
				std::to_wstring(on.scale) + L"), flash " + std::to_wstring(flash.right) + L"/" + std::to_wstring(flash.total) + L" (" +
				std::to_wstring(flash.scale) + L"); log: " + std::wstring(log.begin(), log.end());
			Assert::IsTrue(off.right * 100 < off.total * 30, (L"a fade: the plain match fails: " + message).c_str());
			Assert::IsTrue(on.right * 100 >= on.total * 80, (L"the fade match follows the pan: " + message).c_str());
			Assert::IsTrue(std::fabs(on.scale - 0.25f) < 0.02f, (L"at the floor strength: " + message).c_str());
			Assert::IsTrue(flash.right * 100 < flash.total * 30, (L"a flash holds: " + message).c_str());
			// A pan whose mean brightness changes as brighter content enters (a
			// vertical gradient panned 8 px a frame) is not a fade: full strength.
			std::vector<std::unique_ptr<DejudderGpuPlanes>> pan;
			std::vector<Dejudder::Planes> panSeq;
			for (int f = 0; f < 5; ++f)
			{
				const DejudderFrame frame = MakeDejudderFrame(width, height, [f](int x, int y) {
					return static_cast<uint16_t>(std::min(65535, 2000 + (DejudderTexture(x, y - 8 * f, 13) - 8000) / 2 + (y - 8 * f + 64) * 150)); },
					[](int x, int y, int c) { return static_cast<uint16_t>(32768 + c); });
				pan.push_back(std::make_unique<DejudderGpuPlanes>());
				UploadDejudderFrame(gpu, frame, *pan.back());
				panSeq.push_back(pan.back()->planes);
			}
			const Result panned = run(true, panSeq);
			Assert::IsTrue(panned.scale > 0.99f, (L"a pan that changes the mean is not a fade (strength " + std::to_wstring(panned.scale) + L")").c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderRolloffStartsOneFrameEarlierWithTheEstimateAhead)
		{
			// Planner Q7: a pan that accelerates past roll_lo (6 px, then 30 px).
			// After the fast pair is estimated ahead, the slow pair's extras use
			// the lower strength (the roll-off starts one frame earlier), at most
			// one rate step below the slow pair's; without R-A the snapshot is
			// returned as is. Both stay rate-limited.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 256, height = 128;
			auto at = [&](int shift)
			{
				return MakeDejudderFrame(width, height, [shift](int x, int y) { return DejudderTexture(x - shift, y); },
					[shift](int x, int y, int c) { return DejudderTexture((x - shift / 2) * 2, y, 7 + c); });
			};
			const DejudderFrame f0 = at(0), f1 = at(6), f2 = at(36);
			DejudderGpuPlanes p0, p1, p2;
			UploadDejudderFrame(gpu, f0, p0);
			UploadDejudderFrame(gpu, f1, p1);
			UploadDejudderFrame(gpu, f2, p2);
			auto read = [&](pl_tex t)
			{
				std::array<float, 4> out{};
				std::vector<uint16_t> half(4);
				pl_tex_transfer_params d{};
				d.tex = t;
				d.ptr = half.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				for (int k = 0; k < 4; ++k)
				{
					const uint16_t h = half[k];
					const int e = (h >> 10) & 31, m = h & 1023;
					out[k] = (e == 0 ? std::ldexp(static_cast<float>(m), -24) : std::ldexp(1.0f + m / 1024.0f, e - 15)) * ((h & 0x8000) ? -1.0f : 1.0f);
				}
				return out;
			};
			auto run = [&](bool rolloff)
			{
				Dejudder::Settings settings = DejudderTestSettings();
				settings.globalPrior = true;
				settings.motionRolloff = rolloff;
				settings.rollLo = 8.0f;
				settings.rollHi = 24.0f;
				settings.rollFloor = 0.25f;
				settings.strengthRate = 0.25f;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				for (int i = 0; i < 4; ++i)   // the slow pair settles
					Assert::IsTrue(warp.Estimate(p0.planes, p1.planes), ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
				Assert::IsTrue(warp.SnapshotForWarp());
				const float slow = read(warp.SnapFrameTrust())[1];
				Assert::IsTrue(warp.Estimate(p1.planes, p2.planes), ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
				const float next = read(warp.FrameTrust())[1];
				const float ahead = read(warp.LookAheadTrust())[1];
				return std::make_tuple(slow, next, ahead);
			};
			const auto on = run(true), off = run(false);
			const std::wstring message = L"R-A on: slow " + std::to_wstring(std::get<0>(on)) + L", next " + std::to_wstring(std::get<1>(on)) +
				L", ahead " + std::to_wstring(std::get<2>(on)) + L"; off: slow " + std::to_wstring(std::get<0>(off)) + L", ahead " +
				std::to_wstring(std::get<2>(off)) + L"; log: " + std::wstring(log.begin(), log.end());
			Assert::IsTrue(std::get<0>(on) > 0.95f, (L"the slow pan: full strength: " + message).c_str());
			Assert::IsTrue(std::get<2>(on) < std::get<0>(on) - 0.1f, (L"the roll-off starts with the estimate ahead: " + message).c_str());
			Assert::IsTrue(std::get<0>(on) - std::get<2>(on) <= 0.25f + 1e-3f, (L"one rate step at most: " + message).c_str());
			Assert::IsTrue(std::fabs(std::get<2>(off) - std::get<0>(off)) < 1e-3f, (L"R-A off: the snapshot as is: " + message).c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderVerifyWithdrawsTrustFromBlocksWhosePixelsDoNotFollow)
		{
			// M5: a pan of 8 px with small static patches (8x8 source px, +30
			// codes) in some blocks: at a loose tolerance (8) those blocks match
			// on average and are trusted; their patch pixels mispredict, so the
			// pixel check withdraws their trust; blocks without a patch stay.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 512, height = 256;
			static constexpr int dx = 8;
			auto patch = [](int x, int y) { return (x / 16) % 4 == 2 && (y / 16) % 3 == 1 && x % 16 < 8 && y % 16 < 8; };
			auto smooth = [](int x, int y) { return static_cast<int>(DejudderTexture(x, y, 21)) / 2 + 12000; };
			auto chroma = [](int x, int y, int c) { return static_cast<uint16_t>(32768 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[&](int x, int y) { return static_cast<uint16_t>(smooth(x, y) + (patch(x, y) ? 10280 : 0)); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[&](int x, int y) { return static_cast<uint16_t>(smooth(x - dx, y) + (patch(x, y) ? 10280 : 0)); }, chroma);
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			auto run = [&](bool verify)
			{
				Dejudder::Settings settings = DejudderTestSettings();
				settings.globalPrior = true;
				settings.matchTolerance = 8.0f;
				settings.consistencyPixels = 2.0f;
				settings.minTrustedShare = 0.0f;
				settings.verifyPixels = verify;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				const bool estimated = warp.Estimate(planesA.planes, planesB.planes);
				Assert::IsTrue(estimated, ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
				const DejudderField field = DownloadField(gpu, warp);
				int patchTrusted = 0, patchTotal = 0, cleanTrusted = 0, cleanTotal = 0;
				for (int by = 1; by < field.blocksY - 1; ++by)
					for (int bx = 1; bx < field.blocksX - 2; ++bx)
					{
						const bool hasPatch = patch(bx * 16, by * 16);
						// Clean: neither a patch nor one landing in it from a neighbour.
						const bool clean = !hasPatch && !patch(bx * 16 + 16, by * 16) && !patch(bx * 16 - 16, by * 16);
						if (hasPatch) { ++patchTotal; patchTrusted += field.trusted(bx, by) ? 1 : 0; }
						if (clean) { ++cleanTotal; cleanTrusted += field.trusted(bx, by) ? 1 : 0; }
					}
				return std::make_tuple(patchTrusted, patchTotal, cleanTrusted, cleanTotal);
			};
			const auto off = run(false), on = run(true);
			const std::wstring message = L"patch blocks trusted: off " + std::to_wstring(std::get<0>(off)) + L"/" + std::to_wstring(std::get<1>(off)) +
				L", verify " + std::to_wstring(std::get<0>(on)) + L"/" + std::to_wstring(std::get<1>(on)) + L"; clean blocks trusted: off " +
				std::to_wstring(std::get<2>(off)) + L"/" + std::to_wstring(std::get<3>(off)) + L", verify " + std::to_wstring(std::get<2>(on)) +
				L"/" + std::to_wstring(std::get<3>(on)) + L"; log: " + std::wstring(log.begin(), log.end());
			Assert::IsTrue(std::get<0>(off) * 100 >= std::get<1>(off) * 60, (L"loose tolerance: the patch blocks pass on average: " + message).c_str());
			Assert::IsTrue(std::get<0>(on) * 100 <= std::get<1>(on) * 10, (L"the pixel check withdraws them: " + message).c_str());
			Assert::IsTrue(std::get<2>(on) * 100 >= std::get<3>(on) * 95 && std::get<2>(on) >= std::get<2>(off) - 1,
				(L"clean blocks keep their trust: " + message).c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderPixelTrustMovesBothPathsAlike)
		{
			// M6: a pan of (10, 4) where a band of blocks fails the block test
			// (fresh noise in A's band... only in B: the band's match fails, its
			// trusted neighbours carry it). Both warps with pixel trust move
			// the trusted area by s x pan and agree with each other; a cut
			// still holds the whole frame in both.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 512, height = 256;
			static constexpr int dx = 10, dy = 4;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			Dejudder::Settings settings = DejudderTestSettings();
			settings.globalPrior = true;
			settings.pixelTrust = true;
			settings.pixelTrustLo = 3.0f;
			settings.pixelTrustHi = 8.0f;
			Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
			Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes) && warp.Estimate(planesA.planes, planesB.planes),
				ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
			Assert::IsNotNull(warp.PixelMask(), L"the pixel weights exist");
			const BothPaths warped = WarpBothPaths(fixture, warp, a, planesA.planes, 0.5f);
			auto expected = [](int x, int y) { return DejudderTexture(x - 5, y - 2); };
			const double sourceOk = MatchingPercent(warped.source, width, 48, 32, width - 48, height - 32, expected, kSourceTolerance);
			const double renderedOk = MatchingPercent(warped.rendered, width, 48, 32, width - 48, height - 32, expected, kRenderedTolerance);
			Assert::IsTrue(sourceOk >= 90.0 && renderedOk >= 90.0, (L"pixel trust moves the pan by half: source " +
				std::to_wstring(sourceOk) + L"%, rendered " + std::to_wstring(renderedOk) + L"%; log: " + std::wstring(log.begin(), log.end())).c_str());
			// A cut (B another picture): both hold.
			const DejudderFrame c = MakeDejudderFrame(width, height,
				[](int x, int y) { return static_cast<uint16_t>(2000 + (DejudderTexture(x, y, 99) - 8000) / 6); }, chroma);
			DejudderGpuPlanes planesC;
			UploadDejudderFrame(gpu, c, planesC);
			Assert::IsTrue(warp.Estimate(planesA.planes, planesC.planes), ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
			const BothPaths held = WarpBothPaths(fixture, warp, a, planesA.planes, 0.5f);
			auto same = [](int x, int y) { return DejudderTexture(x, y); };
			const double sourceHeld = MatchingPercent(held.source, width, 16, 16, width - 16, height - 16, same, kSourceTolerance);
			const double renderedHeld = MatchingPercent(held.rendered, width, 16, 16, width - 16, height - 16, same, kRenderedTolerance);
			Assert::IsTrue(sourceHeld >= 99.0 && renderedHeld >= 99.0, (L"a cut holds in both: source " + std::to_wstring(sourceHeld) +
				L"%, rendered " + std::to_wstring(renderedHeld) + L"%").c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderMotionRolloffKeepsFastMotionsStrobing)
		{
			// Delta 14 R-A: pans at 2, 12 and 30 source px per frame give the
			// strength 0 (below D2's rise), full, and the floor (above the
			// roll-off); off, the fast pan keeps full strength (D2 alone).
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			DejudderHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			DejudderGpuPlanes planesA;
			UploadDejudderFrame(gpu, a, planesA);
			auto scaleFor = [&](int dx, bool rolloff)
			{
				const DejudderFrame b = MakeDejudderFrame(width, height, [dx](int x, int y) { return DejudderTexture(x - dx, y); },
					[dx](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y, 7 + c); });
				DejudderGpuPlanes planesB;
				UploadDejudderFrame(gpu, b, planesB);
				Dejudder::Settings settings = DejudderTestSettings();
				settings.globalPrior = true;
				settings.motionScaleLo = 3.0f;
				settings.motionScaleHi = 6.0f;
				settings.trustScaleFull = 0.0f;
				settings.motionRolloff = rolloff;
				settings.rollLo = 16.0f;
				settings.rollHi = 26.0f;
				settings.rollFloor = 0.25f;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				// The first frame starts at its own value; more settle within D2's rate.
				for (int i = 0; i < 6; ++i)
					Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes), ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
				const auto trust = DownloadFrameTrust(gpu, warp);
				return std::make_pair(trust[1], trust[2]);
			};
			const auto slow = scaleFor(2, true), medium = scaleFor(12, true), fast = scaleFor(30, true), fastOff = scaleFor(30, false);
			const std::wstring report = L"scale (mean |v|): 2 px " + std::to_wstring(slow.first) + L" (" + std::to_wstring(slow.second) +
				L"), 12 px " + std::to_wstring(medium.first) + L" (" + std::to_wstring(medium.second) + L"), 30 px " +
				std::to_wstring(fast.first) + L" (" + std::to_wstring(fast.second) + L"), 30 px off " + std::to_wstring(fastOff.first);
			Assert::IsTrue(slow.first < 0.02f, (L"a slow pan: below D2's rise; " + report).c_str());
			Assert::IsTrue(medium.first > 0.98f, (L"a medium pan: full; " + report).c_str());
			Assert::IsTrue(std::fabs(fast.first - 0.25f) < 0.03f, (L"a fast pan: the floor; " + report).c_str());
			Assert::IsTrue(fastOff.first > 0.98f, (L"off: D2 alone, full; " + report).c_str());
			logGuard.Stop();
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderObjectStrengthSplitsTheCameraFromObjects)
		{
			// Delta 14 R-B: a pan of (12, 6) with an object moving (-10, 0)
			// against it. At object_strength 0.5 the background moves by the
			// full s x pan and the object by s x (pan + 0.5 x (object - pan)),
			// in the dither's vectors and in both warps; 1.0 is today exactly.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			DejudderHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			static constexpr int dx = 12, dy = 6, ox = 96, oy = 40, ow = 64, oh = 48, odx = -10;
			auto inA = [](int x, int y) { return x >= ox && x < ox + ow && y >= oy && y < oy + oh; };
			auto inB = [](int x, int y) { return x >= ox + odx && x < ox + odx + ow && y >= oy && y < oy + oh; };
			auto object = [](int x, int y) { return DejudderTexture(x, y, 41); };
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[&](int x, int y) { return inA(x, y) ? object(x - ox, y - oy) : DejudderTexture(x, y); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[&](int x, int y) { return inB(x, y) ? object(x - ox - odx, y - oy) : DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			struct Run { std::vector<float> vectors; BothPaths paths; float camX = 0, camY = 0; };
			auto run = [&](float objectStrength)
			{
				Dejudder::Settings settings = DejudderTestSettings();
				settings.globalPrior = true;
				settings.objectStrength = objectStrength;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes) && warp.Estimate(planesA.planes, planesB.planes),
					ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
				Run r;
				// The dither's vectors (output px per block, 1:1), shift 0.5.
				DejudderRendered::VectorField field(fixture.Log(), gpu, true);
				DejudderRendered::Geometry g;
				g.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
				g.targetCrop = g.sourceCrop;
				pl_tex vectors = nullptr;
				Assert::IsTrue(field.Run(warp.Field(), warp.FrameTrust(), warp.GetSettings().minTrustedShare, 0.5f, g, width, height,
					vectors, warp.SubField(), &warp.GetSettings(), warp.Camera()), ExtendedRangeGpuProbe::ToWide(field.Error()).c_str());
				std::vector<uint16_t> half(static_cast<size_t>(vectors->params.w) * vectors->params.h * 4);
				pl_tex_transfer_params d{};
				d.tex = vectors;
				d.ptr = half.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				for (uint16_t h : half) r.vectors.push_back(HalfBits(h));
				uint16_t gv[4] = {};
				d.tex = warp.Camera() ? warp.Camera() : warp.GlobalVector();
				d.ptr = gv;
				const float unit = warp.Camera() ? 1.0f : 8.0f;
				if (pl_tex_download(gpu, &d)) { r.camX = HalfBits(gv[0]) * unit; r.camY = HalfBits(gv[1]) * unit; }
				r.paths = WarpBothPaths(fixture, warp, a, planesA.planes, 0.5f);
				return r;
			};
			const Run split = run(0.5f), today = run(1.0f);
			const int bw = (width + 15) / 16;
			auto vectorAt = [&](const Run& r, int x, int y)
			{
				const size_t i = (static_cast<size_t>(y / 16) * bw + x / 16) * 4;
				return std::make_pair(r.vectors[i], r.vectors[i + 1]);
			};
			const auto bgSplit = vectorAt(split, 24, 104), objSplit = vectorAt(split, ox + 32, oy + 24);
			const auto bgToday = vectorAt(today, 24, 104), objToday = vectorAt(today, ox + 32, oy + 24);
			auto text = [](std::pair<float, float> v) { return L"(" + std::to_wstring(v.first) + L", " + std::to_wstring(v.second) + L")"; };
			const std::wstring report = L"camera (" + std::to_wstring(split.camX) + L", " + std::to_wstring(split.camY) +
				L"); 0.5: background " + text(bgSplit) + L", object " + text(objSplit) + L"; 1.0: background " + text(bgToday) +
				L", object " + text(objToday);
			// Today: the object at s x its own motion; the background at s x pan.
			Assert::IsTrue(std::fabs(objToday.first - 0.5f * odx) < 0.75f && std::fabs(bgToday.first - 0.5f * dx) < 0.75f &&
				std::fabs(bgToday.second - 0.5f * dy) < 0.75f, (L"today; " + report).c_str());
			// Split: the background unchanged, the object half-way to the camera.
			const float expectX = 0.5f * (dx + 0.5f * (odx - dx)), expectY = 0.5f * (dy + 0.5f * (0 - dy));
			Assert::IsTrue(std::fabs(bgSplit.first - bgToday.first) < 0.05f && std::fabs(bgSplit.second - bgToday.second) < 0.05f,
				(L"0.5: the camera smoothed fully; " + report).c_str());
			Assert::IsTrue(std::fabs(objSplit.first - expectX) < 0.75f && std::fabs(objSplit.second - expectY) < 0.75f,
				(L"0.5: the object at s x (pan + 0.5 x (object - pan)); " + report).c_str());
			// Both warps: the object's interior moves differently, the far
			// background not at all; the two paths agree with each other.
			auto region = [&](const std::vector<float>& image, int x0, int y0, int x1, int y1, const std::vector<float>& other)
			{
				double sum = 0.0;
				int n = 0;
				for (int y = y0; y < y1; ++y)
					for (int x = x0; x < x1; ++x)
					{
						sum += std::fabs(image[static_cast<size_t>(y) * width + x] - other[static_cast<size_t>(y) * width + x]);
						++n;
					}
				return sum / n / 256.0;   // 8-bit codes
			};
			for (int path = 0; path < 2; ++path)
			{
				const std::vector<float>& s05 = path == 0 ? split.paths.source : split.paths.rendered;
				const std::vector<float>& s10 = path == 0 ? today.paths.source : today.paths.rendered;
				const wchar_t* name = path == 0 ? L"source warp" : L"rendered warp";
				Assert::IsTrue(region(s05, ox + 16, oy + 12, ox + ow - 16, oy + oh - 12, s10) > 2.0,
					(std::wstring(name) + L": the object's interior moves by the split; " + report).c_str());
				Assert::IsTrue(region(s05, 8, 100, 72, 120, s10) < 0.05, (std::wstring(name) + L": the far background as today; " + report).c_str());
			}
			Assert::IsTrue(region(split.paths.source, ox + 16, oy + 12, ox + ow - 16, oy + oh - 12, split.paths.rendered) < 2.0,
				(L"the two paths agree on the split object; " + report).c_str());
			logGuard.Stop();
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		TEST_METHOD(DejudderEstimateAheadFallsBackForEachReason)
		{
			// Estimate ahead (owner 2026-10-13): every reason not to estimate
			// ahead falls back to the estimate before the frame (Consume false),
			// and none of them runs the matcher early.
			using Schedule = Dejudder::AheadSchedule;
			using Reason = Schedule::Reason;
			int estimates = 0, snapshots = 0, uploads = 0;
			Schedule::Steps steps;
			steps.snapshot = [&]() { ++snapshots; return true; };
			steps.uploadAfter = [&]() { ++uploads; return true; };
			steps.estimate = [&](uint64_t, uint64_t) { ++estimates; return true; };
			auto ok = []() { Schedule::Conditions c; c.source = 10; c.next = 11; c.after = 12; c.estimated = 10; return c; };
			struct Case { const wchar_t* name; Schedule::Conditions c; Reason expected; };
			std::vector<Case> cases;
			{ auto c = ok(); c.enabled = false; cases.push_back({ L"off", c, Reason::Off }); }
			{ auto c = ok(); c.renderedWarp = false; cases.push_back({ L"source warp", c, Reason::SourceWarp }); }
			{ auto c = ok(); c.active = false; cases.push_back({ L"not active", c, Reason::NotActive }); }
			{ auto c = ok(); c.next = 0; cases.push_back({ L"no next", c, Reason::NoNext }); }
			{ auto c = ok(); c.after = 0; cases.push_back({ L"frame after next not supplied", c, Reason::NoAfter }); }
			{ auto c = ok(); c.after = 0; c.afterGap = true; cases.push_back({ L"frame after next follows a gap", c, Reason::AfterGap }); }
			{ auto c = ok(); c.after = 11; cases.push_back({ L"after = next", c, Reason::AfterNotNew }); }
			{ auto c = ok(); c.estimated = 9; cases.push_back({ L"pair not estimated", c, Reason::NotEstimated }); }
			{ auto c = ok(); c.layoutMatches = false; cases.push_back({ L"layout", c, Reason::Layout }); }
			for (const Case& k : cases)
			{
				Schedule schedule;
				Assert::IsFalse(schedule.TryAhead(k.c, steps), k.name);
				Assert::IsTrue(schedule.LastReason() == k.expected, k.name);
				Assert::IsFalse(schedule.Consume(11, 12), k.name);   // B's frame: estimated now
				Assert::AreEqual(1ull, schedule.Sequential(), k.name);
			}
			Assert::AreEqual(0, estimates + snapshots + uploads, L"no reason to skip ran any step");
			// Failed steps: a failed copy leaves the extras on the matcher's
			// own field; a failed upload or estimate keeps the copy in use and
			// estimates at B's frame.
			{
				Schedule schedule;
				Schedule::Steps failing = steps;
				failing.snapshot = []() { return false; };
				Assert::IsFalse(schedule.TryAhead(ok(), failing));
				Assert::IsTrue(schedule.LastReason() == Reason::SnapshotFailed);
				Assert::IsFalse(schedule.Consume(11, 12));
			}
			for (int which = 0; which < 2; ++which)
			{
				Schedule schedule;
				Schedule::Steps failing = steps;
				if (which == 0) failing.uploadAfter = []() { return false; };
				else failing.estimate = [](uint64_t, uint64_t) { return false; };
				Assert::IsTrue(schedule.TryAhead(ok(), failing), L"the copy stays in use");
				Assert::IsTrue(schedule.LastReason() == (which == 0 ? Reason::UploadFailed : Reason::EstimateFailed));
				Assert::IsFalse(schedule.Consume(11, 12), L"nothing estimated ahead: estimated now");
			}
			// The path that works: estimated ahead, then taken at B's frame once.
			{
				Schedule schedule;
				estimates = 0;
				Assert::IsTrue(schedule.TryAhead(ok(), steps));
				Assert::IsTrue(schedule.LastReason() == Reason::Ahead);
				Assert::AreEqual(1, estimates);
				Assert::IsTrue(schedule.Consume(11, 12), L"B's frame takes the estimate made ahead");
				Assert::IsFalse(schedule.Consume(11, 12), L"only once");
				Assert::AreEqual(1ull, schedule.Hits());
			}
			// Estimated ahead for a C that did not come next: re-estimated.
			{
				Schedule schedule;
				Assert::IsTrue(schedule.TryAhead(ok(), steps));
				Assert::IsFalse(schedule.Consume(11, 13), L"another next frame: estimated now");
				Assert::AreEqual(1ull, schedule.Misses());
			}
		}

		TEST_METHOD(DejudderEstimateAheadMatchesTheSequentialPath)
		{
			// Estimate ahead (owner 2026-10-13), driven by the renderer's own
			// schedule over a seven-frame sequence with changing motion. The
			// frame after next is withheld at frame 2's extras (the fallback is
			// forced) and replaced by another frame at frame 4's (estimated ahead
			// for a pair that does not come). Every frame's path is recorded and
			// checked; up to the replaced frame every output (field, trust,
			// sub-field, the dither's mask, the grain) equals the sequential
			// estimate byte for byte, and the extras' copy equals the outputs they
			// replace.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			DejudderHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128, frames = 7;
			static const int panX[frames] = { 0, 6, 13, 18, 22, 29, 33 };
			static const int panY[frames] = { 0, 2, 3, 6, 9, 10, 12 };
			std::vector<DejudderGpuPlanes> planes(frames);
			for (int f = 0; f < frames; ++f)
			{
				const int px = panX[f], py = panY[f];
				const DejudderFrame frame = MakeDejudderFrame(width, height,
					[px, py](int x, int y) { return DejudderTexture(x - px, y - py); },
					[px, py](int x, int y, int c) { return DejudderTexture((x - px / 2) * 2, y - py, 7 + c); });
				UploadDejudderFrame(gpu, frame, planes[f]);
			}
			Dejudder::Settings settings = DejudderTestSettings();
			settings.estSplit = true;
			auto download = [&](pl_tex tex)
			{
				std::vector<uint16_t> half;
				if (!tex) return half;
				half.resize(static_cast<size_t>(tex->params.w) * tex->params.h * 4);
				pl_tex_transfer_params d{};
				d.tex = tex;
				d.ptr = half.data();
				Assert::IsTrue(pl_tex_download(gpu, &d), L"not host-readable");
				return half;
			};
			struct Outputs { std::vector<uint16_t> field, trust, sub, mask, grain; };
			auto outputs = [&](Dejudder::MotionWarp& w, int slot)
			{
				return Outputs{ download(w.Field()), download(w.FrameTrust()), download(w.SubField()),
					download(w.Occlusion(slot)), download(w.GrainError()) };
			};
			auto same = [](const Outputs& a, const Outputs& b)
			{
				return a.field == b.field && a.trust == b.trust && a.sub == b.sub && a.mask == b.mask && a.grain == b.grain;
			};
			// The pair (n, n+1) writes its mask into slot n % 2 on both paths.
			auto estimate = [&](Dejudder::MotionWarp& w, int a, int b)
			{
				return w.Estimate(planes[a].planes, planes[b].planes, a % 2, true);
			};
			// Sequential: every frame estimated before its render.
			Dejudder::MotionWarp sequential(fixture.Log(), gpu, settings);
			std::vector<Outputs> expected;
			for (int n = 0; n + 1 < frames; ++n)
			{
				Assert::IsTrue(estimate(sequential, n, n + 1), ExtendedRangeGpuProbe::ToWide(sequential.LastError()).c_str());
				expected.push_back(outputs(sequential, n % 2));
			}
			// Estimate ahead through the schedule. Frame ids are the frame
			// indices + 1 (0 = none); frame 99 is the replacement.
			Dejudder::MotionWarp ahead(fixture.Log(), gpu, settings);
			Dejudder::AheadSchedule schedule;
			std::wstring paths;
			int estimated = -1;
			int replacedAt = -1;
			for (int n = 0; n + 1 < frames; ++n)
			{
				// Frame n: its estimate, or the one made ahead.
				const uint64_t idA = n + 1, idB = n + 2;
				if (schedule.Consume(idA, idB))
					paths += L"ahead ";
				else
				{
					Assert::IsTrue(estimate(ahead, n, n + 1), ExtendedRangeGpuProbe::ToWide(ahead.LastError()).c_str());
					paths += L"before ";
				}
				estimated = n;
				const Outputs got = outputs(ahead, n % 2);
				if (replacedAt < 0 || n < replacedAt + 1)
					Assert::IsTrue(same(got, expected[n]),
						(L"frame " + std::to_wstring(n) + L" differs from the sequential estimate; paths: " + paths).c_str());
				// Frame n's first extra: the next pair, ahead when C is supplied.
				if (n + 2 >= frames)
					continue;
				Dejudder::AheadSchedule::Conditions c;
				c.source = idA;
				c.next = idB;
				c.after = n == 2 ? 0 : (n == 4 ? 99 : static_cast<uint64_t>(n + 3));
				c.estimated = static_cast<uint64_t>(estimated + 1);
				Dejudder::AheadSchedule::Steps steps;
				steps.snapshot = [&]() { return ahead.SnapshotForWarp(); };
				steps.uploadAfter = []() { return true; };
				steps.estimate = [&](uint64_t b, uint64_t after)
				{
					const int bi = static_cast<int>(b) - 1;
					const int ci = after == 99 ? 0 : static_cast<int>(after) - 1;   // the replacement: another picture
					return ahead.Estimate(planes[bi].planes, planes[ci].planes, bi % 2, true);
				};
				const bool copy = schedule.TryAhead(c, steps);
				if (n == 4)
					replacedAt = n;
				Assert::IsTrue(copy == (n != 2), (L"frame " + std::to_wstring(n) + L": the copy is used exactly when C is supplied").c_str());
				if (copy)
				{
					// The extras read the copy: frame n's own outputs.
					Assert::IsTrue(download(ahead.SnapField()) == got.field && download(ahead.SnapFrameTrust()) == got.trust &&
						download(ahead.SnapSubField()) == got.sub,
						(L"frame " + std::to_wstring(n) + L": the extras' copy is the frame's own field").c_str());
				}
			}
			// 0 before (the start), 1 2 ahead, 3 before (C withheld at 2), 4
			// ahead, 5 before (C replaced at 4: estimated again).
			Assert::AreEqual(std::wstring(L"before ahead ahead before ahead before "), paths, paths.c_str());
			Assert::AreEqual(3ull, schedule.Hits());
			Assert::AreEqual(3ull, schedule.Sequential());
			Assert::AreEqual(1ull, schedule.Misses());
			Assert::AreEqual(1ull, schedule.Count(Dejudder::AheadSchedule::Reason::NoAfter));
			logGuard.Stop();
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderSnapshotKeepsTheWarpInputsWhileTheNextPairIsEstimated)
		{
			// Estimate ahead (owner 2026-10-13): the copy of (A, B)'s field,
			// trust and sub-field is exact, and survives the estimate of (B, C)
			// (a different pan) that overwrites the matcher's own.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			DejudderHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x - 12, y - 6); },
				[](int x, int y, int c) { return DejudderTexture((x - 6) * 2, y - 6, 7 + c); });
			const DejudderFrame c = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x - 4, y - 10); },
				[](int x, int y, int c) { return DejudderTexture((x - 2) * 2, y - 10, 7 + c); });
			DejudderGpuPlanes planesA, planesB, planesC;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			UploadDejudderFrame(gpu, c, planesC);
			Dejudder::Settings settings = DejudderTestSettings();
			settings.estSplit = true;
			Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
			auto download = [&](pl_tex tex)
			{
				Assert::IsNotNull(tex);
				std::vector<uint16_t> half(static_cast<size_t>(tex->params.w) * tex->params.h * 4);
				pl_tex_transfer_params d{};
				d.tex = tex;
				d.ptr = half.data();
				Assert::IsTrue(pl_tex_download(gpu, &d), L"not host-readable");
				return half;
			};
			// Twice, so the hysteresis lets the pan's blocks warp.
			Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes) && warp.Estimate(planesA.planes, planesB.planes),
				ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
			const std::vector<uint16_t> field = download(warp.Field()), trust = download(warp.FrameTrust()),
				sub = download(warp.SubField());
			Assert::IsTrue(warp.SnapshotForWarp(), ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
			Assert::IsTrue(download(warp.SnapField()) == field && download(warp.SnapFrameTrust()) == trust &&
				download(warp.SnapSubField()) == sub, L"the copy is exact");
			Assert::IsTrue(warp.Estimate(planesB.planes, planesC.planes), ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
			Assert::IsTrue(download(warp.Field()) != field, L"the next pair's field differs (a different pan)");
			Assert::IsTrue(download(warp.SnapField()) == field && download(warp.SnapFrameTrust()) == trust &&
				download(warp.SnapSubField()) == sub, L"the copy survives the next estimate");
			logGuard.Stop();
			AssertCleanLibplaceboLog(log);
		}

		// ---- Delta 9, synthesis-lite (docs/VP-delta-8-9-10.md).

		TEST_METHOD(HoldFeatherSoftensTheHeldBoundary)
		{
			// H1: an object in A gone in B leaves held blocks inside a pan.
			// With a 4 px feather, every pixel of a warped block is
			// A + smoothstep(distance to a held neighbour block) x (the
			// unfeathered warp - A), in both warp paths; off is the hard edge.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 256, height = 128;
			static constexpr int dx = 12, dy = 6, ox = 96, oy = 32;
			auto inA = [](int x, int y) { return x >= ox && x < ox + 48 && y >= oy && y < oy + 48; };
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[&](int x, int y) { return inA(x, y) ? DejudderTexture(x, y, 55) : DejudderTexture(x, y); }, chroma);
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			auto run = [&](float feather, DejudderField& field)
			{
				Dejudder::Settings settings = DejudderTestSettings();
				settings.holdFeatherPx = feather;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes));
				field = DownloadField(gpu, warp);
				return WarpBothPaths(fixture, warp, a, planesA.planes, 0.5f);
			};
			DejudderField field, fieldOn;
			const BothPaths hard = run(0.0f, field);
			const BothPaths soft = run(4.0f, fieldOn);
			Assert::IsTrue(field.texels == fieldOn.texels, L"the feather does not change the field");
			int held = 0;
			for (int by = 0; by < field.blocksY; ++by)
				for (int bx = 0; bx < field.blocksX; ++bx)
					held += field.trusted(bx, by) ? 0 : 1;
			Assert::IsTrue(held > 0, L"some blocks should be held");
			auto clampd = [](double v, double lo, double hi) { return std::min(std::max(v, lo), hi); };
			auto smooth = [&](double e, double x) { const double t = clampd(x / e, 0.0, 1.0); return t * t * (3.0 - 2.0 * t); };
			double worstSource = 0.0, worstRendered = 0.0;
			int banded = 0;
			for (int y = 8; y < height - 8; ++y)
				for (int x = 8; x < width - 8; ++x)
				{
					const int bx = x / 16, by = y / 16;
					if (!field.trusted(bx, by))
						continue;
					double d = 1e9;
					for (int ny = -1; ny <= 1; ++ny)
						for (int nx = -1; nx <= 1; ++nx)
						{
							const int cx = bx + nx, cy = by + ny;
							if ((nx == 0 && ny == 0) || cx < 0 || cy < 0 || cx >= field.blocksX || cy >= field.blocksY ||
								field.trusted(cx, cy))
								continue;
							const double px = x + 0.5, py = y + 0.5;
							const double qx = clampd(px, cx * 16.0, cx * 16.0 + 16.0), qy = clampd(py, cy * 16.0, cy * 16.0 + 16.0);
							d = std::min(d, std::hypot(px - qx, py - qy));
						}
					const double w = smooth(4.0, d);
					if (w < 1.0) ++banded;
					const size_t i = static_cast<size_t>(y) * width + x;
					const double av = a.luma[i];
					worstSource = std::max(worstSource, std::fabs(soft.source[i] - (av + w * (hard.source[i] - av))));
					worstRendered = std::max(worstRendered, std::fabs(soft.rendered[i] - (av + w * (hard.rendered[i] - av))));
				}
			const std::wstring message = L"pixels in the band " + std::to_wstring(banded) + L"; worst deviation from the feather: source " +
				std::to_wstring(worstSource) + L", rendered " + std::to_wstring(worstRendered) + L" (16-bit codes); log: " +
				std::wstring(log.begin(), log.end());
			Assert::IsTrue(banded > 50, message.c_str());
			Assert::IsTrue(worstSource <= 2.0 && worstRendered <= 96.0, message.c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(HoldHysteresisNeedsTwoFrames)
		{
			// H2 (2 frames): block (5, 3) is matchable in P and not in Q (its
			// landing in B replaced). P, P: it warps. Q, P, Q, P: it stays
			// warping. Q, Q: it holds after the second. P then a cut: every
			// block holds at once.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 256, height = 128;
			static constexpr int dx = 12, dy = 6, bx = 5, by = 3;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			auto landing = [](int x, int y)
			{
				return x >= bx * 16 + dx - 4 && x < bx * 16 + dx + 20 && y >= by * 16 + dy - 4 && y < by * 16 + dy + 20;
			};
			const DejudderFrame p = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			const DejudderFrame q = MakeDejudderFrame(width, height,
				[&](int x, int y) { return landing(x, y) ? DejudderTexture(x, y, 33) : DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			const DejudderFrame cut = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y, 99); }, chroma);
			DejudderGpuPlanes pa, pp, pq, pc;
			UploadDejudderFrame(gpu, a, pa);
			UploadDejudderFrame(gpu, p, pp);
			UploadDejudderFrame(gpu, q, pq);
			UploadDejudderFrame(gpu, cut, pc);
			Dejudder::Settings settings = DejudderTestSettings();
			settings.holdHysteresis = 2;
			Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
			std::wstring sequence;
			auto step = [&](const Dejudder::Planes& b, const wchar_t* name)
			{
				Assert::IsTrue(warp.Estimate(pa.planes, b), ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
				const DejudderField f = DownloadField(gpu, warp);
				int trustedOthers = 0;
				for (int y = 2; y < f.blocksY - 2; ++y)
					for (int x = 2; x < f.blocksX - 3; ++x)
						if ((x != bx || y != by) && std::abs(x - bx) > 1 && std::abs(y - by) > 1)
							trustedOthers += f.trusted(x, y) ? 1 : 0;
				sequence += std::wstring(name) + (f.trusted(bx, by) ? L"=warp " : L"=hold ");
				return std::make_pair(f.trusted(bx, by), trustedOthers);
			};
			const bool first = step(pp.planes, L"P").first;
			const bool second = step(pp.planes, L"P").first;
			bool alternating = true;
			for (int i = 0; i < 2; ++i)
			{
				alternating = step(pq.planes, L"Q").first && alternating;
				alternating = step(pp.planes, L"P").first && alternating;
			}
			const bool q1 = step(pq.planes, L"Q").first;
			const bool q2 = step(pq.planes, L"Q").first;
			const int othersBefore = step(pp.planes, L"P").second;
			const auto afterCut = step(pc.planes, L"cut");
			const std::wstring message = sequence + L"; log: " + std::wstring(log.begin(), log.end());
			Assert::IsTrue(!first && second, (L"warps after two trusted frames: " + message).c_str());
			Assert::IsTrue(alternating, (L"an alternating block keeps warping: " + message).c_str());
			Assert::IsTrue(q1 && !q2, (L"holds after two untrusted frames: " + message).c_str());
			Assert::IsTrue(othersBefore > 0 && afterCut.second == 0 && !afterCut.first, (L"a cut holds at once: " + message).c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(BlockTaperWarpsMarginalBlocksAtARampedStrength)
		{
			// H3: block (5, 3)'s landing in B carries noise. With the tolerance
			// at 0.8 x its SAD and the taper's end at 1.2 x, it is held without
			// the taper and warps at half strength with it (the ramp's middle):
			// at shift 1 it moves by (6, 3), not (12, 6), in both warp paths.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 256, height = 128;
			static constexpr int dx = 12, dy = 6, bx = 5, by = 3;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			DejudderFrame b = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			for (int y = by * 16 - 4 + dy; y < by * 16 + 20 + dy; ++y)
				for (int x = bx * 16 - 4 + dx; x < bx * 16 + 20 + dx; ++x)
					b.luma[static_cast<size_t>(y) * width + x] = static_cast<uint16_t>(
						b.luma[static_cast<size_t>(y) * width + x] + NoiseCode(x, y, 5, 1500));
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			float sad = 0.0f;
			{
				Dejudder::MotionWarp probe(fixture.Log(), gpu, DejudderTestSettings());
				Assert::IsTrue(probe.Estimate(planesA.planes, planesB.planes));
				const DejudderField f = DownloadField(gpu, probe, probe.Forward());
				sad = f.texels[(by * f.blocksX + bx) * 4 + 2];
			}
			Assert::IsTrue(sad > 0.5f, (L"the noise should cost the block's match: SAD " + std::to_wstring(sad)).c_str());
			auto run = [&](bool taper, bool& trusted)
			{
				Dejudder::Settings settings = DejudderTestSettings();
				settings.matchTolerance = 0.8f * sad;
				settings.blockTaper = taper;
				settings.taperSad = 1.2f * sad;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes));
				trusted = DownloadField(gpu, warp).trusted(bx, by);
				return WarpBothPaths(fixture, warp, a, planesA.planes, 1.0f);
			};
			bool heldTrusted = true, taperTrusted = false;
			const BothPaths held = run(false, heldTrusted);
			const BothPaths tapered = run(true, taperTrusted);
			auto inBlock = [&](const std::vector<float>& image, int sx, int sy, float tolerance)
			{
				return MatchingPercent(image, width, bx * 16 + 3, by * 16 + 3, bx * 16 + 13, by * 16 + 13,
					[&](int x, int y) { return a.luma[static_cast<size_t>(y - sy) * width + x - sx]; }, tolerance);
			};
			const double heldSource = inBlock(held.source, 0, 0, kSourceTolerance), heldRendered = inBlock(held.rendered, 0, 0, kRenderedTolerance);
			const double halfSource = inBlock(tapered.source, 6, 3, kSourceTolerance), halfRendered = inBlock(tapered.rendered, 6, 3, kRenderedTolerance);
			const std::wstring message = L"SAD " + std::to_wstring(sad) + L"; off: trusted " + std::to_wstring(heldTrusted) +
				L", held " + std::to_wstring(heldSource) + L"% / " + std::to_wstring(heldRendered) + L"%; on: trusted " +
				std::to_wstring(taperTrusted) + L", moved (6, 3) " + std::to_wstring(halfSource) + L"% / " +
				std::to_wstring(halfRendered) + L"%; log: " + std::wstring(log.begin(), log.end());
			Assert::IsTrue(!heldTrusted && heldSource >= 95.0 && heldRendered >= 95.0, (L"off: held; " + message).c_str());
			Assert::IsTrue(taperTrusted && halfSource >= 90.0 && halfRendered >= 90.0, (L"on: half strength; " + message).c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderGrainErrorSeparatesNoiseFromTexture)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			std::string log;
			fixture.CaptureLog(&log);
			Dejudder::MotionWarp warp(fixture.Log(), gpu, DejudderTestSettings());
			std::string report;
			for (int fade = 0; fade <= 2; fade += 2)
			{
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, GrainFrame(width, height, 0, 8, 4, 0), planesA);
				UploadDejudderFrame(gpu, GrainFrame(width, height, 1, 8, 4, fade), planesB);
				Assert::IsNull(warp.GrainError(), L"no grain error before an estimate asks for it");
				Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes, -1, true),
					std::wstring(warp.LastError().begin(), warp.LastError().end()).c_str());
				const DejudderField field = DownloadField(gpu, warp);
				const DejudderField grain = DownloadField(gpu, warp, warp.GrainError());
				double clean = 0.0, noisy = 0.0;
				int nClean = 0, nNoisy = 0, untrusted = 0;
				for (int by = 1; by < field.blocksY - 1; ++by)
					for (int bx = 1; bx < field.blocksX - 1; ++bx)
					{
						if (bx == field.blocksX / 2 - 1 || bx == field.blocksX / 2)
							continue;   // the boundary blocks see both
						if (!field.trusted(bx, by)) { ++untrusted; continue; }
						const float e = grain.texels[(by * grain.blocksX + bx) * 4];
						if (bx < field.blocksX / 2) { clean += e; ++nClean; }
						else { noisy += e; ++nNoisy; }
					}
				Assert::IsTrue(nClean > 10 && nNoisy > 10, L"too few trusted blocks");
				clean /= nClean;
				noisy /= nNoisy;
				char line[200];
				std::snprintf(line, sizeof(line), "fade %d: clean %.3f noisy %.3f (expected ~%.2f) untrusted %d\n",
					fade, clean, noisy, 0.564 * 3.0, untrusted);
				report += line;
				Assert::IsTrue(clean < 0.35 && noisy > 1.2 && noisy < 2.2, ExtendedRangeGpuProbe::ToWide(report).c_str());
				// Without asking, the next estimate drops it.
				Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes));
				Assert::IsNull(warp.GrainError());
			}
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(DejudderRenderedWarpKeepsGrainRms)
		{
			// The de-judder's rendered warp (Catmull-Rom at the output resolution; no switch):
			// grain rendered at 2x keeps 0.95x or more at fractional output shifts (audit:
			// 0.96-0.98x). The source warp (dejudder_source_warp_filter): catmull keeps more than
			// the hardware's bilinear at a fractional shift; bilinear is the never-switched
			// matcher's output byte for byte.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 128, height = 64, ow = width * 2, oh = height * 2;
			// The rendered picture: white grain at the source resolution, upscaled 2x (Catmull-Rom).
			std::mt19937 rng(51u);
			const GrainModel::Image g = GrainModel::Grain(width, height, 2.0, false, rng);
			GrainModel::Image up(ow, oh);
			for (int y = 0; y < oh; ++y)
				for (int x = 0; x < ow; ++x)
					up.at(x, y) = GrainModel::Catmull(g, (x + 0.5) / 2.0, (y + 0.5) / 2.0);
			std::vector<uint16_t> rgba(static_cast<size_t>(ow) * oh * 4);
			for (size_t i = 0; i < up.v.size(); ++i)
			{
				const uint16_t v = static_cast<uint16_t>(std::lround(30000.0 + kGrainCode16 * up.v[i]));
				rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = v;
				rgba[i * 4 + 3] = 65535;
			}
			pl_tex_params cp{};
			cp.w = ow; cp.h = oh;
			cp.format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			cp.sampleable = true;
			cp.initial_data = rgba.data();
			pl_tex cached = pl_tex_create(gpu, &cp);
			DejudderHookTestDetail::PlTexGuard cachedGuard(gpu, &cached);
			Assert::IsNotNull(cached);
			const double vx = 12.0, vy = 6.0;   // source px per frame
			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[&](int, int) { return std::array<float, 4>{ static_cast<float>(vx), static_cast<float>(vy), 1.0f, 0.0f }; }, field);
			DejudderRendered::Warp rendered(fixture.Log(), gpu, true);
			DejudderRendered::Geometry geometry;
			geometry.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
			geometry.targetCrop = { 0.0f, 0.0f, static_cast<float>(ow), static_cast<float>(oh) };
			const double source = GrainModel::Rms(up, 24);
			for (float shift : { 0.15f, 0.3f, 0.55f })
			{
				pl_tex out = nullptr;
				Assert::IsTrue(rendered.Run(cached, field.field, field.trust, 0.25f, shift, geometry, out),
					ExtendedRangeGpuProbe::ToWide(rendered.Error()).c_str());
				std::vector<float> px(static_cast<size_t>(out->params.w) * out->params.h * out->params.format->num_components);
				pl_tex_transfer_params d{}; d.tex = out; d.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				const int nc = out->params.format->num_components;
				GrainModel::Image w(ow, oh);
				for (size_t i = 0; i < w.v.size(); ++i) w.v[i] = (px[i * nc] * 65535.0 - 30000.0) / kGrainCode16;
				const double r = GrainModel::Rms(w, 24) / source;
				char text[120];
				snprintf(text, sizeof(text), "rendered warp shift %.2f (output px %.2f, %.2f): grain %.3f", shift, shift * vx * 2, shift * vy * 2, r);
				Logger::WriteMessage(text);
				Assert::IsTrue(r >= 0.95 && r < 1.05, std::wstring(text, text + strlen(text)).c_str());
			}
			pl_tex_destroy(gpu, &cached);

			// The source warp: two matchers on the same pair (B = A moved by (12, 6), the same grain).
			const GrainFrames gf = MakeGrainFrames(256, 128, 1, 0.0, 0.0, 3.0, true, 52u);
			const DejudderFrame& a = gf.frames[0];
			const DejudderFrame b = MakeDejudderFrame(256, 128,
				[&](int x, int y) { return a.luma[static_cast<size_t>((std::max)(0, y - 6)) * 256 + (std::max)(0, x - 12)]; },
				[&](int x, int y, int c) { return a.chroma[(static_cast<size_t>((std::max)(0, y - 6)) * 128 + (std::max)(0, x - 6)) * 2 + c]; });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			Dejudder::Settings bilinearSettings = DejudderTestSettings();
			Dejudder::Settings catmullSettings = DejudderTestSettings();
			catmullSettings.sourceWarpCatmull = true;
			bilinearSettings.sourceWarpCatmull = false;
			Assert::IsTrue(Dejudder::Settings().sourceWarpCatmull, L"the object's default is the faithful Catmull-Rom (integration 2026-10-17)");
			Dejudder::MotionWarp never(fixture.Log(), gpu, DejudderTestSettings());
			Dejudder::MotionWarp bilinear(fixture.Log(), gpu, bilinearSettings);
			Dejudder::MotionWarp catmull(fixture.Log(), gpu, catmullSettings);
			for (Dejudder::MotionWarp* m : { &never, &bilinear, &catmull })
				Assert::IsTrue(m->Estimate(planesA.planes, planesB.planes), ExtendedRangeGpuProbe::ToWide(m->LastError()).c_str());
			Dejudder::Planes outNever, outBilinear, outCatmull;
			Assert::IsTrue(never.Warp(planesA.planes, 0.3f, outNever));
			Assert::IsTrue(bilinear.Warp(planesA.planes, 0.3f, outBilinear));
			Assert::IsTrue(catmull.Warp(planesA.planes, 0.3f, outCatmull));
			const std::vector<uint16_t> lumaNever = DownloadPlane(gpu, outNever.luma);
			Assert::IsTrue(DownloadPlane(gpu, outBilinear.luma) == lumaNever, L"bilinear: the established warp byte for byte");
			Assert::IsTrue(DownloadPlane(gpu, outBilinear.chroma) == DownloadPlane(gpu, outNever.chroma), L"bilinear chroma byte for byte");
			// The warped picture minus the picture at (3.6, 1.8): its grain.
			auto grainOf = [&](const std::vector<uint16_t>& luma) {
				GrainModel::Image w(256, 128);
				for (int y = 0; y < 128; ++y)
					for (int x = 0; x < 256; ++x)
						w.at(x, y) = (luma[static_cast<size_t>(y) * 256 + x] - GrainTexture16(x + 0.5 - 3.6, y + 0.5 - 1.8)) / kGrainCode16;
				return w;
			};
			const double src = GrainModel::Rms(gf.lumaGrain[0], 32);
			const double rBil = GrainModel::Rms(grainOf(lumaNever), 32) / src;
			const double rCat = GrainModel::Rms(grainOf(DownloadPlane(gpu, outCatmull.luma)), 32) / src;
			char text[160];
			snprintf(text, sizeof(text), "source warp at (3.6, 1.8), soft grain: catmull %.3f, bilinear %.3f", rCat, rBil);
			Logger::WriteMessage(text);
			const std::wstring wtext(text, text + strlen(text));
			Assert::IsTrue(rCat > rBil + 0.05, wtext.c_str());
			Assert::IsTrue(rCat >= 0.9 && rCat < 1.05, wtext.c_str());
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// Step-5 Package J#3 (MC-WARP: GEM-141, GEM-145, GEM-217):
		// 1) GEM-141 lazy warpedLuma/warpedChroma: Estimate on a non-storable chroma plane succeeds
		//    and drives DejudderRendered::Warp without allocating source warp planes, whereas
		//    MotionWarp::Warp(shift > 0) lazily refuses with "plane format not storable:" (same-input
		//    negative control); on storable 4:2:2 planes, mismatched 4:2:0 Warp is refused with
		//    "Warp without a matching Estimate", valid matching Warp lazily allocates distinct planes,
		//    and a subsequent luma-only Estimate invalidates those planes.
		// 2) GEM-141 zero-motion texelFetch short-circuit & GEM-217 Cache::Apply blit_dst fast path:
		//    on a 256x128 50%-static / occluded-seam / panning-(8,0) frame pair, Cache records one
		//    blittable copy, static left-half output matches cached A bit-for-bit (0 codes across RGB),
		//    and panning right half shifts cleanly by (4, 0) at shift=0.5 (negative control: differs
		//    strictly from unwarped A).
		// 3) GEM-145 hold_weight interior early-out + feather boundary parity (holdFeatherPx = 4):
		//    interior panning pixels (distance >= 4 from all 4 block edges) match hard-edge warp
		//    bit-for-bit, while feather-band pixels adjacent to the untrusted seam blend cleanly
		//    between A and hard-edge warp (negative control: differs from both hard-edge and A).
		BEGIN_TEST_METHOD_ATTRIBUTE(McWarpStaticAndPanParityFeatherAndCacheBlitWorkOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(McWarpStaticAndPanParityFeatherAndCacheBlitWorkOnWarp)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			};
			struct LogGuard
			{
				TargetLutGpuFixture& f;
				~LogGuard() { f.CaptureLog(nullptr); }
			};

			const int width = 256, height = 128;
			static constexpr int dx = 8;
			// Left half [0, 128): bit-identical static texture (blocks 0..7 -> exact zero vector).
			// Seam column [128, 144): uncorrelated disappearing/uncovered strip (block 8 -> untrusted hold).
			// Right half [144, 256): clean horizontal pan by (+8, 0) (blocks 10..14 -> trusted pan).
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) {
					if (x < 128) return DejudderTexture(x, y, 0);
					if (x < 144) return DejudderTexture(x, y, 55);
					return DejudderTexture(x, y, 17);
				},
				[](int cx, int y, int c) {
					return cx < 72 ? DejudderTexture(cx * 2, y, 7 + c) : DejudderTexture(cx * 2, y, 23 + c);
				});
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) {
					if (x < 128) return DejudderTexture(x, y, 0);
					if (x < 144) return DejudderTexture(x, y, 99);
					return DejudderTexture(x - dx, y, 17);
				},
				[](int cx, int y, int c) {
					return cx < 72 ? DejudderTexture(cx * 2, y, 7 + c) : DejudderTexture((cx - dx / 2) * 2, y, 23 + c);
				});
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);

			Dejudder::Settings settings = DejudderTestSettings();
			settings.estStillZero = true;
			settings.holdFeatherPx = 4.0f;
			Dejudder::Settings settingsNoFeather = settings;
			settingsNoFeather.holdFeatherPx = 0.0f;

			// Part 1 (GEM-141 red-green proof): Estimate must NOT eagerly allocate warpedLuma/warpedChroma.
			// With a sampleable non-storable chroma texture, pre-fix EnsureTextures failed Estimate with
			// "plane format not storable:"; post-fix Estimate succeeds and only Warp(shift > 0) rejects it.
			TexGuard nonStorableChroma{ gpu, nullptr };
			for (int pass = 0; pass < 2 && !nonStorableChroma.tex; ++pass)
			{
				for (int i = 0; i < gpu->num_formats && !nonStorableChroma.tex; ++i)
				{
					pl_fmt f = gpu->formats[i];
					if (!f || f->opaque || f->emulated || f->num_planes != 0 || f->texel_size == 0)
						continue;
					if ((f->caps & PL_FMT_CAP_SAMPLEABLE) == 0 || (f->caps & PL_FMT_CAP_STORABLE) != 0)
						continue;
					if (pass == 0 && (f->type != PL_FMT_UNORM || f->num_components < 2))
						continue;
					pl_tex_params cp{};
					cp.w = width / 2;
					cp.h = height;
					cp.format = f;
					cp.sampleable = true;
					nonStorableChroma.tex = pl_tex_create(gpu, &cp);
				}
			}
			Assert::IsNotNull(nonStorableChroma.tex, L"D3D11/WARP must expose a sampleable non-storable format");
			// Start log capture AFTER the format-probing loop so rejected probe formats never pollute log.
			std::string log;
			fixture.CaptureLog(&log);
			LogGuard logGuard{ fixture };
			Dejudder::Planes lazyA = planesA.planes;
			Dejudder::Planes lazyB = planesB.planes;
			lazyA.chroma = nonStorableChroma.tex;
			lazyB.chroma = nonStorableChroma.tex;
			Dejudder::MotionWarp lazyWarp(fixture.Log(), gpu, settings);
			Assert::IsTrue(lazyWarp.Estimate(lazyA, lazyB),
				ExtendedRangeGpuProbe::ToWide("GEM-141: Estimate must not eagerly allocate warpedChroma: " + lazyWarp.LastError()).c_str());
			Assert::IsNotNull(lazyWarp.Field());
			Assert::IsNotNull(lazyWarp.FrameTrust());
			{
				Dejudder::Planes holdOut{};
				Assert::IsTrue(lazyWarp.Warp(lazyA, 0.0f, holdOut), L"shift == 0 hold must not allocate warped planes");
				Assert::IsTrue(holdOut.luma == lazyA.luma && holdOut.chroma == lazyA.chroma);
				Dejudder::Planes failOut{};
				Assert::IsFalse(lazyWarp.Warp(lazyA, 0.5f, failOut),
					L"negative control: source Warp(shift > 0) must lazily enforce storable chroma on demand");
				Assert::IsTrue(lazyWarp.LastError().rfind("plane format not storable:", 0) == 0,
					ExtendedRangeGpuProbe::ToWide("unexpected lazyWarp error: " + lazyWarp.LastError()).c_str());
			}

			// Part 2: Estimate on the storable 4:2:2 pair and verify all three motion regions exist.
			Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
			Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes),
				ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
			const DejudderField field = DownloadField(gpu, warp);
			Assert::AreEqual(16, field.blocksX);
			Assert::AreEqual(8, field.blocksY);
			for (int by = 0; by < field.blocksY; ++by)
			{
				for (int bx = 0; bx < 8; ++bx)
				{
					Assert::IsTrue(field.trusted(bx, by), L"static left-half blocks must be trusted");
					Assert::AreEqual(0.0f, field.vx(bx, by), 0.0f, L"static left-half vx must be exact 0");
					Assert::AreEqual(0.0f, field.vy(bx, by), 0.0f, L"static left-half vy must be exact 0");
				}
				Assert::IsFalse(field.trusted(8, by), L"occluded seam column (bx == 8) must be untrusted/held");
			}
			for (int by = 1; by < field.blocksY - 1; ++by)
				for (int bx = 11; bx <= 13; ++bx)
				{
					Assert::IsTrue(field.trusted(bx, by), L"panning right-half interior blocks must be trusted");
					Assert::IsTrue(std::fabs(field.vx(bx, by) - static_cast<float>(dx)) <= 0.5f &&
						std::fabs(field.vy(bx, by)) <= 0.5f,
						L"panning right-half interior must estimate (+8, 0)");
				}

			// Part 3 (GEM-217 + GEM-141 + GEM-145): Cache A at PRE_OUTPUT and run DejudderRendered::Warp.
			pl_tex_params targetParams{};
			targetParams.w = width;
			targetParams.h = height;
			targetParams.format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(targetParams.format);
			targetParams.renderable = true;
			targetParams.host_readable = true;
			TexGuard targetTex{ gpu, pl_tex_create(gpu, &targetParams) };
			Assert::IsNotNull(targetTex.tex);
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			auto makeTarget = [&]()
			{
				pl_frame t = TargetLutGpuFixture::MakeRgbFrame(targetTex.tex);
				t.repr.levels = PL_COLOR_LEVELS_FULL;
				t.color.transfer = PL_COLOR_TRC_BT_1886;
				return t;
			};
			auto downloadTarget = [&]()
			{
				pl_gpu_finish(gpu);
				std::vector<RgbaPixel> output(static_cast<size_t>(width) * height);
				pl_tex_transfer_params d{};
				d.tex = targetTex.tex;
				d.ptr = output.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				return output;
			};

			DejudderRendered::Cache cache;
			DejudderRendered::Warp rendered(fixture.Log(), gpu);
			{
				pl_frame image{};
				image.num_planes = 2;
				image.planes[0].texture = planesA.planes.luma;
				image.planes[0].components = 1;
				image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				image.planes[1].texture = planesA.planes.chroma;
				image.planes[1].components = 2;
				image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				image.repr.sys = PL_COLOR_SYSTEM_BT_709;
				image.repr.levels = PL_COLOR_LEVELS_FULL;
				image.color.primaries = PL_COLOR_PRIM_BT_709;
				image.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_frame_set_chroma_location(&image, PL_CHROMA_LEFT);
				pl_frame t = makeTarget();
				std::vector<const pl_hook*> hooks = { cache.Hook() };
				OutputEncodingRepair::Hook repair;
				if (OutputEncodingRepair::Needed(hooks, nullptr, PL_LUT_UNKNOWN))
				{
					repair.SetTarget(t.repr);
					hooks.insert(hooks.begin(), repair.Get());
				}
				pl_render_params p = params;
				p.hooks = hooks.data();
				p.num_hooks = static_cast<int>(hooks.size());
				cache.Arm(7);
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &t, &p));
			}
			const std::vector<RgbaPixel> own = downloadTarget();
			Assert::AreEqual(1ULL, cache.Copies(), L"GEM-217: Cache::Apply must increment Copies() once");
			Assert::AreEqual(0ULL, cache.Failed(), L"GEM-217: Cache::Apply must not fail");
			Assert::AreEqual(0ULL, cache.Blits(),
				L"GEM-217 negative control: rgba16f PRE_OUTPUT FBO must fall back to compute, not blit");
			const pl_tex cachedTex = cache.Texture(7);
			Assert::IsNotNull(cachedTex, L"cached texture for sequence 7 must be present");
			Assert::AreEqual(width, cachedTex->params.w);
			Assert::AreEqual(height, cachedTex->params.h);
			if ((cachedTex->params.format->caps & PL_FMT_CAP_BLITTABLE) != 0)
				Assert::IsTrue(cachedTex->params.blit_dst,
					L"GEM-217: cache texture must enable blit_dst for pl_tex_blit fast path");

			// Hoist float32 readback helper for both Part 3b (Cache::Apply blit parity) and GEM-145 feather parity
			// (verifies mix(cached, rw_cubic, hw) directly in the unclamped PRE_OUTPUT float domain before 8-bit UNORM clamping).
			struct DispatchGuard
			{
				pl_dispatch dp = nullptr;
				~DispatchGuard() { if (dp) pl_dispatch_destroy(&dp); }
			};
			DispatchGuard dispatchGuard{ pl_dispatch_create(fixture.Log(), gpu) };
			Assert::IsNotNull(dispatchGuard.dp, L"pl_dispatch for Cache::Apply blit proof");

			const pl_fmt f32Fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_LINEAR |
				PL_FMT_CAP_BLITTABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(f32Fmt, L"WARP must expose blitable, storable, host-readable rgba32f");
			Assert::IsTrue(f32Fmt == cachedTex->params.format,
				L"rgba32f format must match Cache::Apply's StorageFormat");

			auto readbackFloatTex = [&](pl_tex srcTex) -> std::vector<float>
			{
				pl_tex_params dp{};
				dp.w = srcTex->params.w;
				dp.h = srcTex->params.h;
				dp.format = f32Fmt;
				dp.storable = true;
				dp.host_readable = true;
				TexGuard staging{ gpu, pl_tex_create(gpu, &dp) };
				Assert::IsNotNull(staging.tex, L"float32 staging texture for bit-exact readback");

				pl_shader_desc descs[2]{};
				descs[0].desc.name = "src";
				descs[0].desc.type = PL_DESC_SAMPLED_TEX;
				descs[0].binding.object = srcTex;
				descs[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
				descs[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
				descs[1].desc.name = "dst";
				descs[1].desc.type = PL_DESC_STORAGE_IMG;
				descs[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
				descs[1].binding.object = staging.tex;

				pl_custom_shader custom{};
				custom.description = "test readback rgba32f";
				custom.body =
					"ivec2 q = ivec2(gl_GlobalInvocationID.xy);\n"
					"if (q.x < imageSize(dst).x && q.y < imageSize(dst).y)\n"
					"    imageStore(dst, q, texelFetch(src, q, 0));\n";
				custom.input = PL_SHADER_SIG_NONE;
				custom.output = PL_SHADER_SIG_NONE;
				custom.descriptors = descs;
				custom.num_descriptors = 2;
				custom.compute = true;
				custom.compute_group_size[0] = 16;
				custom.compute_group_size[1] = 16;

				pl_shader sh = pl_dispatch_begin(dispatchGuard.dp);
				const bool built = pl_shader_custom(sh, &custom);
				if (!built)
					pl_dispatch_abort(dispatchGuard.dp, &sh);
				Assert::IsTrue(built, L"readback compute shader build failed");
				pl_dispatch_compute_params cp{};
				cp.shader = &sh;
				cp.dispatch_size[0] = (dp.w + 15) / 16;
				cp.dispatch_size[1] = (dp.h + 15) / 16;
				cp.dispatch_size[2] = 1;
				Assert::IsTrue(pl_dispatch_compute(dispatchGuard.dp, &cp), L"readback compute dispatch failed");
				pl_gpu_finish(gpu);

				std::vector<float> out(static_cast<size_t>(dp.w) * dp.h * 4, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = staging.tex;
				dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"readback staging download failed");
				return out;
			};

			// Part 3b (GEM-217 runtime proof + same-input negative control): exercise Cache::Apply's
			// pl_tex_blit fast path directly with a matching rgba32f blit_src texture (independent of
			// libplacebo's output_fbo_float32 option), verify Blits() == 1 and bit-exact pixel parity,
			// then feed the exact same pixels via a non-blittable (blit_src = false) rgba32f texture
			// as a negative control proving fallback to compute leaves Blits() == 0 with bit-exact parity.
			{
				const int bw = 64, bh = 32;
				std::vector<float> srcPixels(static_cast<size_t>(bw) * bh * 4);
				for (int y = 0; y < bh; ++y)
					for (int x = 0; x < bw; ++x)
					{
						const size_t base = (static_cast<size_t>(y) * bw + x) * 4;
						// Exact IEEE-754 float32 values including extended range (<0, >1) and sub-fp16 mantissa bit.
						srcPixels[base + 0] = -0.25f + static_cast<float>(x) * 0.03125f + 1.0f / 65536.0f;
						srcPixels[base + 1] = 0.125f + static_cast<float>(y) * 0.0625f;
						srcPixels[base + 2] = static_cast<float>((x * 7 + y * 13) & 63) * 0.03125f;
						srcPixels[base + 3] = 1.0f;
					}

				pl_tex_params srcParams{};
				srcParams.w = bw;
				srcParams.h = bh;
				srcParams.format = f32Fmt;
				srcParams.sampleable = true;
				srcParams.blit_src = true;
				srcParams.initial_data = srcPixels.data();
				TexGuard blitSrc{ gpu, pl_tex_create(gpu, &srcParams) };
				Assert::IsNotNull(blitSrc.tex, L"rgba32f blit_src source texture");

				srcParams.blit_src = false;
				TexGuard noBlitSrc{ gpu, pl_tex_create(gpu, &srcParams) };
				Assert::IsNotNull(noBlitSrc.tex, L"rgba32f non-blitable negative-control source texture");

				pl_hook_params hp{};
				hp.gpu = gpu;
				hp.dispatch = dispatchGuard.dp;
				hp.tex = blitSrc.tex;
				hp.repr.levels = PL_COLOR_LEVELS_FULL;
				hp.color.transfer = PL_COLOR_TRC_BT_1886;

				DejudderRendered::Cache blitCache;
				blitCache.Arm(99);
				const pl_hook_res blitRes = blitCache.Hook()->hook(blitCache.Hook()->priv, &hp);
				Assert::IsFalse(blitRes.failed, L"GEM-217: blit-path Cache::Apply hook must succeed");
				Assert::AreEqual(static_cast<int>(PL_HOOK_SIG_NONE), static_cast<int>(blitRes.output));
				Assert::AreEqual(1ULL, blitCache.Copies(), L"GEM-217: blit-path Cache::Apply must increment Copies()");
				Assert::AreEqual(1ULL, blitCache.Blits(), L"GEM-217: matching rgba32f blit_src must execute pl_tex_blit");
				Assert::AreEqual(0ULL, blitCache.Failed(), L"GEM-217: blit-path Cache::Apply must not fail");
				Assert::IsNotNull(blitCache.Texture(99), L"GEM-217: blit-path cached texture must be present");
				Assert::IsTrue(blitCache.Repr().levels == PL_COLOR_LEVELS_FULL &&
					blitCache.Color().transfer == PL_COLOR_TRC_BT_1886);
				const std::vector<float> blitOut = readbackFloatTex(blitCache.Texture(99));
				Assert::AreEqual(0, std::memcmp(blitOut.data(), srcPixels.data(), srcPixels.size() * sizeof(float)),
					L"GEM-217: pl_tex_blit cached texture must match source rgba32f bit-for-bit");

				// Same-input negative control: identical pixels & format, only blit_src = false -> compute fallback.
				DejudderRendered::Cache noBlitCache;
				noBlitCache.Arm(100);
				hp.tex = noBlitSrc.tex;
				const pl_hook_res noBlitRes = noBlitCache.Hook()->hook(noBlitCache.Hook()->priv, &hp);
				Assert::IsFalse(noBlitRes.failed, L"GEM-217 negative control: compute-fallback Cache::Apply must succeed");
				Assert::AreEqual(static_cast<int>(PL_HOOK_SIG_NONE), static_cast<int>(noBlitRes.output));
				Assert::AreEqual(1ULL, noBlitCache.Copies(), L"GEM-217 negative control: compute fallback must increment Copies()");
				Assert::AreEqual(0ULL, noBlitCache.Blits(),
					L"GEM-217 negative control: blit_src = false must NOT take pl_tex_blit fast path");
				Assert::AreEqual(0ULL, noBlitCache.Failed(), L"GEM-217 negative control: compute fallback must not fail");
				Assert::IsNotNull(noBlitCache.Texture(100), L"GEM-217 negative control: fallback cached texture must be present");
				const std::vector<float> computeOut = readbackFloatTex(noBlitCache.Texture(100));
				Assert::AreEqual(0, std::memcmp(computeOut.data(), srcPixels.data(), srcPixels.size() * sizeof(float)),
					L"GEM-217 negative control: compute fallback must also match source rgba32f bit-for-bit");

				noBlitCache.Release();
				Assert::IsNull(noBlitCache.Texture(100));
				blitCache.Release();
				Assert::IsNull(blitCache.Texture(99));
			}

			DejudderRendered::Geometry g;
			g.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
			g.targetCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };

			// Verify rendered warp runs cleanly using the estimate-only (non-storable chroma) field too.
			{
				pl_tex lazyRenderedOut = nullptr;
				Assert::IsTrue(rendered.Run(cachedTex, lazyWarp.Field(), lazyWarp.FrameTrust(),
					lazyWarp.GetSettings().minTrustedShare, 0.5f, g, lazyRenderedOut, nullptr, &settings),
					ExtendedRangeGpuProbe::ToWide("rendered warp with estimate-only field: " + rendered.Error()).c_str());
				Assert::IsNotNull(lazyRenderedOut);
			}

			auto renderExtra = [&](const Dejudder::Settings& matcherSettings, pl_tex* dispOut, std::vector<float>& outFloat)
			{
				pl_tex out = nullptr;
				Assert::IsTrue(rendered.Run(cachedTex, warp.Field(), warp.FrameTrust(),
					warp.GetSettings().minTrustedShare, 0.5f, g, out, nullptr, &matcherSettings,
					nullptr, nullptr, nullptr, dispOut, 1.0f),
					ExtendedRangeGpuProbe::ToWide(rendered.Error() + "; log: " + log).c_str());
				outFloat = readbackFloatTex(out);
				pl_frame image = DejudderRendered::Frame(out, cache.Repr(), cache.Color());
				pl_frame t = makeTarget();
				std::vector<const pl_hook*> kept;
				const pl_render_params p = DejudderRendered::OutputOnly(params, {}, kept);
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &t, &p));
				return downloadTarget();
			};

			const std::vector<float> ownFloat = readbackFloatTex(cachedTex);
			std::vector<float> hardFloat, softFloat;
			const std::vector<RgbaPixel> hardPixels = renderExtra(settingsNoFeather, nullptr, hardFloat);
			pl_tex dispTex = nullptr;
			const std::vector<RgbaPixel> softPixels = renderExtra(settings, &dispTex, softFloat);
			Assert::IsNotNull(dispTex, L"WRITE_DISP must produce displacement texture");
			Assert::AreEqual(width, dispTex->params.w);
			Assert::AreEqual(height, dispTex->params.h);
			Assert::AreEqual(16, dispTex->params.format->component_depth[0],
				L"GEM-141: displacement texture must stay rgba16f");

			auto rgbDiff = [](const RgbaPixel& p, const RgbaPixel& q)
			{
				return std::max({ std::abs(p.r - q.r), std::abs(p.g - q.g), std::abs(p.b - q.b) });
			};

			// Static left half [0, 128): bit-exact 0-code match across R, G, B (GEM-141 texelFetch short-circuit + GEM-217 blit).
			int maxStaticSoftDiff = 0, maxStaticHardDiff = 0;
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < 128; ++x)
				{
					const size_t i = static_cast<size_t>(y) * width + x;
					maxStaticSoftDiff = (std::max)(maxStaticSoftDiff, rgbDiff(softPixels[i], own[i]));
					maxStaticHardDiff = (std::max)(maxStaticHardDiff, rgbDiff(hardPixels[i], own[i]));
				}
			Assert::AreEqual(0, maxStaticSoftDiff, L"static left half (feathered) must match cached A bit-for-bit");
			Assert::AreEqual(0, maxStaticHardDiff, L"static left half (hard) must match cached A bit-for-bit");

			// Panning right interior [176, 224) x [16, 112): exact (+4, 0) shift + same-input negative control vs unwarped A.
			double bestError = 1e30, unwarpedError = 0.0;
			int bestX = 0, bestY = 0;
			int panTotal = 0, panDiffFromOwn = 0;
			for (int y = 16; y < height - 16; ++y)
				for (int x = 176; x < 224; ++x)
				{
					const size_t i = static_cast<size_t>(y) * width + x;
					++panTotal;
					if (rgbDiff(softPixels[i], own[i]) > 2)
						++panDiffFromOwn;
					unwarpedError += std::abs(softPixels[i].r - own[i].r) +
						std::abs(softPixels[i].g - own[i].g) + std::abs(softPixels[i].b - own[i].b);
				}
			for (int oy = -4; oy <= 4; ++oy)
				for (int ox = -8; ox <= 8; ++ox)
				{
					double error = 0.0;
					for (int y = 16; y < height - 16; ++y)
						for (int x = 176; x < 224; ++x)
						{
							const RgbaPixel& m = softPixels[static_cast<size_t>(y) * width + x];
							const RgbaPixel& o = own[static_cast<size_t>(y - oy) * width + (x - ox)];
							error += std::abs(m.r - o.r) + std::abs(m.g - o.g) + std::abs(m.b - o.b);
						}
					if (error < bestError) { bestError = error; bestX = ox; bestY = oy; }
				}
			Assert::IsTrue(panDiffFromOwn > panTotal / 2,
				L"negative control: panning right half must differ strictly from unwarped A (not a pass-through)");
			Assert::IsTrue(bestX == dx / 2 && bestY == 0,
				(L"panning right half shifted by (" + std::to_wstring(bestX) + L", " +
					std::to_wstring(bestY) + L"), expected (4, 0)").c_str());
			Assert::IsTrue(bestError * 4 < unwarpedError,
				L"shifted panning alignment error must be far smaller than unwarped error");

			// GEM-145 hold_weight interior early-out + feather boundary parity.
			auto clampd = [](double v, double lo, double hi) { return (std::min)((std::max)(v, lo), hi); };
			auto smooth = [&](double e, double x) { const double t = clampd(x / e, 0.0, 1.0); return t * t * (3.0 - 2.0 * t); };
			int interiorCount = 0, interiorMaxDiff = 0;
			int bandedPixels = 0, bandedChangedFromHard = 0, bandedChangedFromOwn = 0;
			double worstFeatherErr = 0.0;
			for (int y = 16; y < height - 16; ++y)
				for (int x = 144; x < 240; ++x)
				{
					const int bx = x / 16, by = y / 16;
					if (!field.trusted(bx, by))
						continue;
					const size_t i = static_cast<size_t>(y) * width + x;
					const int lx = x % 16, ly = y % 16;
					if (lx >= 4 && lx <= 11 && ly >= 4 && ly <= 11)
					{
						// Distance >= 4.0 from all 4 block edges -> GEM-145 early-out returns 1.0 identically.
						++interiorCount;
						interiorMaxDiff = (std::max)(interiorMaxDiff, rgbDiff(softPixels[i], hardPixels[i]));
					}
					double d = 1e9;
					for (int ny = -1; ny <= 1; ++ny)
						for (int nx = -1; nx <= 1; ++nx)
						{
							const int cx = bx + nx, cy = by + ny;
							if ((nx == 0 && ny == 0) || cx < 0 || cy < 0 || cx >= field.blocksX || cy >= field.blocksY ||
								field.trusted(cx, cy))
								continue;
							const double px = x + 0.5, py = y + 0.5;
							const double qx = clampd(px, cx * 16.0, cx * 16.0 + 16.0);
							const double qy = clampd(py, cy * 16.0, cy * 16.0 + 16.0);
							d = (std::min)(d, std::hypot(px - qx, py - qy));
						}
					const double hw = smooth(4.0, d);
					if (hw > 0.0 && hw < 1.0)
					{
						++bandedPixels;
						if (rgbDiff(softPixels[i], hardPixels[i]) > 0) ++bandedChangedFromHard;
						if (rgbDiff(softPixels[i], own[i]) > 0) ++bandedChangedFromOwn;
						// Check mix(cached, rw_cubic, hw) in the unclamped PRE_OUTPUT float domain
						// (avoids 8-bit UNORM clamping of Catmull-Rom >1/<0 overshoots in hardPixels).
						const size_t fi = i * 4u;
						const double er = 255.0 * std::fabs(softFloat[fi + 0] - (ownFloat[fi + 0] + hw * (hardFloat[fi + 0] - ownFloat[fi + 0])));
						const double eg = 255.0 * std::fabs(softFloat[fi + 1] - (ownFloat[fi + 1] + hw * (hardFloat[fi + 1] - ownFloat[fi + 1])));
						const double eb = 255.0 * std::fabs(softFloat[fi + 2] - (ownFloat[fi + 2] + hw * (hardFloat[fi + 2] - ownFloat[fi + 2])));
						worstFeatherErr = (std::max)(worstFeatherErr, (std::max)(er, (std::max)(eg, eb)));
					}
				}
			Assert::IsTrue(interiorCount > 1000, L"expected interior panning pixels exercising GEM-145 early-out");
			Assert::AreEqual(0, interiorMaxDiff,
				L"GEM-145: interior pixels (distance >= feather from all 4 block edges) must match hard-edge warp bit-for-bit");
			Assert::IsTrue(bandedPixels > 50, L"expected feather-band pixels adjacent to untrusted seam");
			Assert::IsTrue(bandedChangedFromHard > 20,
				L"negative control: feather-band pixels must blend away from hard-edge warp (early-out must not misfire)");
			Assert::IsTrue(bandedChangedFromOwn > 20,
				L"negative control: feather-band pixels must not collapse to unwarped A");
			Assert::IsTrue(worstFeatherErr <= 2.0,
				(L"feather-band worst RGB deviation " + std::to_wstring(worstFeatherErr) + L" exceeded 2 codes").c_str());

			// Part 4 (GEM-141): Layout mismatch refusal before lazy allocation, then valid lazy source Warp,
			// then stale warped-plane invalidation after a luma-only Estimate.
			pl_fmt rg16 = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_LINEAR | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rg16);
			std::vector<uint16_t> chroma420Data(static_cast<size_t>(width / 2) * (height / 2) * 2, 32768u);
			pl_tex_params c420p{};
			c420p.w = width / 2;
			c420p.h = height / 2;
			c420p.format = rg16;
			c420p.sampleable = true;
			c420p.host_readable = true;
			c420p.initial_data = chroma420Data.data();
			TexGuard mismatchChroma{ gpu, pl_tex_create(gpu, &c420p) };
			Assert::IsNotNull(mismatchChroma.tex);

			Dejudder::Planes mismatchedA = planesA.planes;
			mismatchedA.chroma = mismatchChroma.tex;
			mismatchedA.chromaShiftY = 1;
			Dejudder::Planes mismatchOut{};
			Assert::IsFalse(warp.Warp(mismatchedA, 0.5f, mismatchOut),
				L"mismatched 4:2:0 chroma layout must be refused by Warp");
			Assert::IsTrue(warp.LastError() == "Warp without a matching Estimate",
				ExtendedRangeGpuProbe::ToWide("unexpected mismatch error: " + warp.LastError()).c_str());
			Assert::IsTrue(mismatchOut.luma == mismatchedA.luma && mismatchOut.chroma == mismatchedA.chroma,
				L"refused mismatch must leave output planes pointing to input (no warped planes returned)");

			Dejudder::Planes validOut{};
			Assert::IsTrue(warp.Warp(planesA.planes, 0.5f, validOut),
				ExtendedRangeGpuProbe::ToWide("valid matching source Warp failed: " + warp.LastError()).c_str());
			Assert::IsNotNull(validOut.luma);
			Assert::IsNotNull(validOut.chroma);
			Assert::IsTrue(validOut.luma != planesA.planes.luma && validOut.chroma != planesA.planes.chroma,
				L"GEM-141: valid matching Warp must lazily allocate distinct warpedLuma and warpedChroma");
			const std::vector<uint16_t> warpedLuma = DownloadPlane(gpu, validOut.luma);
			int maxSrcStaticDiff = 0;
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < 128; ++x)
				{
					const size_t i = static_cast<size_t>(y) * width + x;
					maxSrcStaticDiff = (std::max)(maxSrcStaticDiff, std::abs(static_cast<int>(warpedLuma[i]) - static_cast<int>(a.luma[i])));
				}
			Assert::AreEqual(0, maxSrcStaticDiff, L"source Warp static left half must match A luma bit-for-bit");
			long long srcUnwarpedErr = 0, srcShiftedErr = 0;
			int srcPanDiff = 0;
			for (int y = 16; y < height - 16; ++y)
				for (int x = 176; x < 224; ++x)
				{
					const size_t i = static_cast<size_t>(y) * width + x;
					const size_t shiftedIdx = static_cast<size_t>(y) * width + (x - dx / 2);
					const int dUnwarped = std::abs(static_cast<int>(warpedLuma[i]) - static_cast<int>(a.luma[i]));
					const int dShifted = std::abs(static_cast<int>(warpedLuma[i]) - static_cast<int>(a.luma[shiftedIdx]));
					if (dUnwarped > 512) ++srcPanDiff;
					srcUnwarpedErr += dUnwarped;
					srcShiftedErr += dShifted;
				}
			Assert::IsTrue(srcPanDiff > panTotal / 2 && srcShiftedErr * 4 < srcUnwarpedErr,
				L"source Warp panning right half must shift by (+4, 0) rather than pass through unwarped A");

			// Stale warped-plane invalidation: luma-only Estimate must drop prior 4:2:2 layout so old Warp is refused.
			Dejudder::Planes lumaOnlyA = planesA.planes;
			Dejudder::Planes lumaOnlyB = planesB.planes;
			lumaOnlyA.chroma = nullptr;
			lumaOnlyB.chroma = nullptr;
			Assert::IsTrue(warp.Estimate(lumaOnlyA, lumaOnlyB),
				ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());
			Dejudder::Planes afterLumaOnlyOut{};
			Assert::IsFalse(warp.Warp(planesA.planes, 0.5f, afterLumaOnlyOut),
				L"4:2:2 Warp must be refused after luma-only Estimate invalidated cached warped planes");
			Assert::IsTrue(warp.LastError() == "Warp without a matching Estimate",
				ExtendedRangeGpuProbe::ToWide("unexpected post-luma-only error: " + warp.LastError()).c_str());

			cache.Release();
			Assert::IsNull(cache.Texture(7));
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		// W23-Final J#7 (MC-CHURN GEM-147 / GEM-148):
		// 1. Cached shader headers + dynamic land_a uniform across Dejudder::MotionWarp::Warp and DejudderRendered::Warp::Run
		//    (landingCheck = 0.0f vs 0.5f vs 4.0f, repeated calls bit-exact, 0.5f actively rejects divergent seam landings).
		// 2. GEM-148 CameraSkipSearches pl_tex_clear_ex overwrites live Forward()/Backward() with exact (0, 0, 1e4, 1) on every block.
		TEST_METHOD(McChurnHeaderCacheLandAUniformAndCameraSkipClearParity)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const int width = 256, height = 128;
			static constexpr int dxRight = 20;
			// Diverging seam at x = 128: left half static (dx = 0), right half moves +20 px right.
			// Between block col 7 (center 120, v = 0) and col 8 (center 136, v = +20), landing error reaches ~2.37 px at shift 0.5:
			//   land_a = 0.5f rejects seam pixels (m = 0 -> held at A), while land_a = 4.0f and 0.0f accept them.
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return x >= 128 + dxRight ? DejudderTexture(x - dxRight, y) : DejudderTexture(x, y); },
				[](int x, int y, int c) { return x >= 64 + dxRight / 2 ? DejudderTexture((x - dxRight / 2) * 2, y, 7 + c) : DejudderTexture(x * 2, y, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);

			// Part 1: MotionWarp::Warp + RenderedWarp::Run header cache & dynamic land_a uniform parity.
			Dejudder::Settings base = DejudderTestSettings();
			base.pixelTrust = true;
			// Keep matchTolerance = 3.0f for normal block search, while keeping pix_mask ~1.0 across the seam so land_a is isolated.
			base.pixelTrustLo = 40.0f;
			base.pixelTrustHi = 80.0f;

			// Upload cached RGB picture of A once for DejudderRendered::Warp::Run.
			std::vector<float> cachedTexels(a.luma.size() * 4);
			for (size_t i = 0; i < a.luma.size(); ++i)
			{
				const float v = a.luma[i] / 65535.0f;
				cachedTexels[i * 4] = cachedTexels[i * 4 + 1] = cachedTexels[i * 4 + 2] = v;
				cachedTexels[i * 4 + 3] = 1.0f;
			}
			pl_tex_params cp{};
			cp.w = width;
			cp.h = height;
			cp.format = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			cp.sampleable = true;
			cp.initial_data = cachedTexels.data();
			pl_tex cachedTex = cp.format ? pl_tex_create(gpu, &cp) : nullptr;
			DejudderHookTestDetail::PlTexGuard cachedTexGuard(gpu, &cachedTex);
			Assert::IsNotNull(cachedTex, L"cached rgba32f texture for RenderedWarp");

			DejudderRendered::Warp rendered(fixture.Log(), gpu, true);
			DejudderRendered::Geometry geom;
			geom.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
			geom.targetCrop = geom.sourceCrop;

			auto downloadRendered = [&](pl_tex warpedTex) -> std::vector<float> {
				Assert::IsNotNull(warpedTex);
				const bool float32 = warpedTex->params.format->component_depth[0] == 32;
				std::vector<float> full(float32 ? a.luma.size() * 4 : 0);
				std::vector<uint16_t> half(float32 ? 0 : a.luma.size() * 4);
				pl_tex_transfer_params d{};
				d.tex = warpedTex;
				d.ptr = float32 ? static_cast<void*>(full.data()) : static_cast<void*>(half.data());
				Assert::IsTrue(pl_tex_download(gpu, &d), L"rendered warp output must be host-readable");
				std::vector<float> out(a.luma.size());
				for (size_t i = 0; i < a.luma.size(); ++i)
					out[i] = (float32 ? full[i * 4] : HalfBits(half[i * 4])) * 65535.0f;
				return out;
			};

			struct WarpOutputs
			{
				std::vector<uint16_t> src1, src2;
				std::vector<float> ren1, ren2;
			};
			auto runForLanding = [&](float landingCheck) -> WarpOutputs {
				Dejudder::Settings s = base;
				s.landingCheck = landingCheck;
				Dejudder::MotionWarp w(fixture.Log(), gpu, s);
				Assert::IsTrue(w.Estimate(planesA.planes, planesB.planes),
					ExtendedRangeGpuProbe::ToWide(w.LastError()).c_str());

				WarpOutputs o;
				Dejudder::Planes out1{}, out2{};
				Assert::IsTrue(w.Warp(planesA.planes, 0.5f, out1), ExtendedRangeGpuProbe::ToWide(w.LastError()).c_str());
				o.src1 = DownloadPlane(gpu, out1.luma);
				Assert::IsTrue(w.Warp(planesA.planes, 0.5f, out2), ExtendedRangeGpuProbe::ToWide(w.LastError()).c_str());
				o.src2 = DownloadPlane(gpu, out2.luma);

				pl_tex rw1 = nullptr, rw2 = nullptr;
				Assert::IsTrue(rendered.Run(cachedTex, w.Field(), w.FrameTrust(), s.minTrustedShare,
					0.5f, geom, rw1, w.SubField(), &s, w.Camera(), w.PixelMask(), w.VectorOk()),
					ExtendedRangeGpuProbe::ToWide(rendered.Error()).c_str());
				pl_gpu_finish(gpu);
				o.ren1 = downloadRendered(rw1);
				Assert::IsTrue(rendered.Run(cachedTex, w.Field(), w.FrameTrust(), s.minTrustedShare,
					0.5f, geom, rw2, w.SubField(), &s, w.Camera(), w.PixelMask(), w.VectorOk()),
					ExtendedRangeGpuProbe::ToWide(rendered.Error()).c_str());
				pl_gpu_finish(gpu);
				o.ren2 = downloadRendered(rw2);
				return o;
			};

			const WarpOutputs landOff = runForLanding(0.0f);
			const WarpOutputs landStrict = runForLanding(0.5f);
			const WarpOutputs landLoose = runForLanding(4.0f);
			pl_tex_destroy(gpu, &cachedTex);

			// Bit-exact repeatability across cached header hit paths (source + rendered).
			Assert::IsTrue(landOff.src1 == landOff.src2, L"MotionWarp::Warp landingCheck=0.0 repeat must be bit-exact");
			Assert::IsTrue(landStrict.src1 == landStrict.src2, L"MotionWarp::Warp landingCheck=0.5 repeat must be bit-exact");
			Assert::IsTrue(landLoose.src1 == landLoose.src2, L"MotionWarp::Warp landingCheck=4.0 repeat must be bit-exact");
			Assert::IsTrue(landOff.ren1 == landOff.ren2, L"RenderedWarp::Run landingCheck=0.0 repeat must be bit-exact");
			Assert::IsTrue(landStrict.ren1 == landStrict.ren2, L"RenderedWarp::Run landingCheck=0.5 repeat must be bit-exact");
			Assert::IsTrue(landLoose.ren1 == landLoose.ren2, L"RenderedWarp::Run landingCheck=4.0 repeat must be bit-exact");

			// Seam band [120, 168) x [16, height-16): covers the full v = 0 -> +20 transition peak around x = 144..152;
			// landingCheck = 0.5f rejects divergent landings (collapsing closer to A) relative to BOTH landingCheck = 0.0f (off)
			// AND landingCheck = 4.0f (same cached #define LAND_A 1 header key!).
			int srcDiff05vs00 = 0, srcDiff05vs40 = 0;
			int renDiff05vs00 = 0, renDiff05vs40 = 0;
			double srcErrToA00 = 0.0, srcErrToA05 = 0.0;
			double renErrToA00 = 0.0, renErrToA05 = 0.0;
			for (int y = 16; y < height - 16; ++y)
				for (int x = 120; x < 168; ++x)
				{
					const size_t i = static_cast<size_t>(y) * width + x;
					if (std::abs(static_cast<int>(landStrict.src1[i]) - static_cast<int>(landOff.src1[i])) > 256)
						++srcDiff05vs00;
					if (std::abs(static_cast<int>(landStrict.src1[i]) - static_cast<int>(landLoose.src1[i])) > 256)
						++srcDiff05vs40;
					srcErrToA00 += std::abs(static_cast<int>(landOff.src1[i]) - static_cast<int>(a.luma[i]));
					srcErrToA05 += std::abs(static_cast<int>(landStrict.src1[i]) - static_cast<int>(a.luma[i]));

					if (std::fabs(landStrict.ren1[i] - landOff.ren1[i]) > 256.0f)
						++renDiff05vs00;
					if (std::fabs(landStrict.ren1[i] - landLoose.ren1[i]) > 256.0f)
						++renDiff05vs40;
					renErrToA00 += std::fabs(landOff.ren1[i] - static_cast<float>(a.luma[i]));
					renErrToA05 += std::fabs(landStrict.ren1[i] - static_cast<float>(a.luma[i]));
				}
			Assert::IsTrue(srcDiff05vs00 > 100 && srcErrToA05 < srcErrToA00,
				L"MotionWarp negative control: land_a=0.5f actively rejects divergent seam pixels vs landingCheck=0.0f");
			Assert::IsTrue(srcDiff05vs40 > 100,
				L"MotionWarp GEM-147: land_a=0.5f and land_a=4.0f share cached LAND_A header yet produce distinct uniform-driven results");
			Assert::IsTrue(renDiff05vs00 > 100 && renErrToA05 < renErrToA00,
				L"RenderedWarp negative control: land_a=0.5f actively rejects divergent seam pixels vs landingCheck=0.0f");
			Assert::IsTrue(renDiff05vs40 > 100,
				L"RenderedWarp GEM-147: land_a=0.5f and land_a=4.0f share cached LAND_A header yet produce distinct uniform-driven results");

			// Part 2 (GEM-148): CameraSkipSearches pl_tex_clear_ex overwrites live Forward()/Backward() with (0, 0, 1e4, 1).
			{
				Dejudder::MotionWarp skipWarp(fixture.Log(), gpu, DejudderTestSettings());
				// Negative control: unskipped Estimate writes finite SAD < 100 into Forward() and Backward().
				Assert::IsTrue(skipWarp.Estimate(planesA.planes, planesB.planes),
					ExtendedRangeGpuProbe::ToWide(skipWarp.LastError()).c_str());
				Assert::IsFalse(skipWarp.CameraGuidanceUsed().matcherSkipped, L"negative control: unskipped estimate");
				const DejudderField fwdLive = DownloadField(gpu, skipWarp, skipWarp.Forward());
				const DejudderField bwdLive = DownloadField(gpu, skipWarp, skipWarp.Backward());
				float minLiveFwdSad = 1e9f, minLiveBwdSad = 1e9f;
				for (int by = 1; by + 1 < fwdLive.blocksY; ++by)
					for (int bx = 1; bx + 1 < fwdLive.blocksX; ++bx)
					{
						minLiveFwdSad = (std::min)(minLiveFwdSad, fwdLive.texels[(static_cast<size_t>(by) * fwdLive.blocksX + bx) * 4 + 2]);
						minLiveBwdSad = (std::min)(minLiveBwdSad, bwdLive.texels[(static_cast<size_t>(by) * bwdLive.blocksX + bx) * 4 + 2]);
					}
				Assert::IsTrue(minLiveFwdSad < 100.0f && minLiveBwdSad < 100.0f,
					L"negative control: live unskipped Estimate writes finite SAD < 100 before CameraSkipSearches");

				// Now skip searches on the SAME MotionWarp instance so pl_tex_clear_ex must overwrite live search data.
				auto skipGuidance = std::make_shared<CameraModel::GuidanceFrame>();
				skipGuidance->active = true;
				skipGuidance->skipMatcher = true;
				skipWarp.SetCameraGuidance(skipGuidance);
				Assert::IsTrue(skipWarp.Estimate(planesA.planes, planesB.planes),
					ExtendedRangeGpuProbe::ToWide(skipWarp.LastError()).c_str());
				Assert::IsTrue(skipWarp.CameraGuidanceUsed().matcherSkipped, L"CameraSkipSearches engaged");

				const DejudderField fwdSkipped = DownloadField(gpu, skipWarp, skipWarp.Forward());
				const DejudderField bwdSkipped = DownloadField(gpu, skipWarp, skipWarp.Backward());
				const float expected[4] = { 0.0f, 0.0f, 1.0e4f, 1.0f };
				float maxAbsErr = 0.0f;
				for (const DejudderField* f : { &fwdSkipped, &bwdSkipped })
				{
					Assert::IsTrue(f->blocksX > 0 && f->blocksY > 0);
					for (int by = 0; by < f->blocksY; ++by)
						for (int bx = 0; bx < f->blocksX; ++bx)
						{
							const size_t baseIdx = (static_cast<size_t>(by) * f->blocksX + bx) * 4;
							for (int c = 0; c < 4; ++c)
								maxAbsErr = (std::max)(maxAbsErr, std::fabs(f->texels[baseIdx + c] - expected[c]));
						}
				}
				Assert::IsTrue(maxAbsErr < 1e-2f,
					(L"GEM-148 pl_tex_clear_ex must fill every Forward/Backward texel with (0, 0, 1e4, 1); maxAbsErr=" +
						std::to_wstring(maxAbsErr)).c_str());
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// W4-4a (GEM-120):
		// 1. Live non-fade path (u7Known && !u7Fade) dispatches 0 FadeMatch / fade-apply passes and matches fadeMatch=false bit-for-bit.
		// 2. Standalone (!u7Known) non-fade GPU early-out (FADE_SKIP_IF_INACTIVE) leaves halfB/l1B/l2B and chained reuseA halfA
		//    bit-identical to plain Downsample without any blocking GPU readback.
		// 3. Same-pipeline genuine fade negative control proves FadeMatch + RebuildBWithFade still fire and rescue block trust
		//    where fadeMatch=false collapses, and chained steady post-fade reuseA restores plain halfA from halfK cleanly.
		TEST_METHOD(Gem120FadeMatchSkipsNonFadeWithoutReadbackAndRescuesRealFade)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const int width = 512, height = 256;
			auto makePanFadeFrame = [&](int shift, double level, uint64_t seq) -> std::unique_ptr<DejudderGpuPlanes> {
				const DejudderFrame f = MakeDejudderFrame(width, height,
					[=](int x, int y) {
						return static_cast<uint16_t>(4096 + (DejudderTexture(x - shift, y, 13) - 4096) * level);
					},
					[](int, int, int c) { return static_cast<uint16_t>(32768 + c); });
				std::unique_ptr<DejudderGpuPlanes> up(new DejudderGpuPlanes());
				UploadDejudderFrame(gpu, f, *up);
				up->planes.sequence = seq;
				return up;
			};

			auto downloadScalarLevel = [&](pl_tex tex) -> std::vector<uint16_t> {
				Assert::IsNotNull(tex);
				const size_t n = size_t(tex->params.w) * size_t(tex->params.h) * size_t(tex->params.format->texel_size / 2);
				std::vector<uint16_t> raw(n);
				pl_tex_transfer_params d{};
				d.tex = tex;
				d.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &d), L"pyramid level must be host-readable");
				return raw;
			};

			// 1 & 2. Non-fade 3-frame pan (seq 10, 11, 12; level = 1.0 constant): compare fadeMatch=false baseline vs
			//        u7Known && !u7Fade (0 fade passes) and standalone !u7Known GPU early-out (FADE_SKIP_IF_INACTIVE + reuseA).
			{
				std::vector<std::unique_ptr<DejudderGpuPlanes>> steady;
				for (int i = 0; i < 3; ++i)
					steady.push_back(makePanFadeFrame(6 * i, 1.0, uint64_t(10 + i)));

				Dejudder::Settings base = DejudderTestSettings();
				base.globalPrior = true;
				base.fadeFloor = 0.25f;

				Dejudder::Settings sPlain = base;
				sPlain.fadeMatch = false;
				Dejudder::MotionWarp warpPlain(fixture.Log(), gpu, sPlain);
				warpPlain.SetPassTiming(true, true);

				Dejudder::Settings sU7 = base;
				sU7.fadeMatch = true;
				Dejudder::MotionWarp warpU7(fixture.Log(), gpu, sU7);
				warpU7.SetPassTiming(true, true);
				warpU7.SetSceneVerdictReader([](uint64_t, bool& cut, bool& fade, const char**) -> bool {
					cut = false;
					fade = false;
					return true;
				});

				Dejudder::Settings sStandalone = base;
				sStandalone.fadeMatch = true;
				Dejudder::MotionWarp warpStandalone(fixture.Log(), gpu, sStandalone);
				warpStandalone.SetPassTiming(true, true);

				for (size_t k = 0; k + 1 < steady.size(); ++k)
				{
					warpU7.SetSkeletonMemo(nullptr, steady[k + 1]->planes.sequence);
					Assert::IsTrue(warpPlain.Estimate(steady[k]->planes, steady[k + 1]->planes));
					Assert::IsTrue(warpU7.Estimate(steady[k]->planes, steady[k + 1]->planes));
					Assert::IsTrue(warpStandalone.Estimate(steady[k]->planes, steady[k + 1]->planes));
				}

				// U7 non-fade path dispatches ZERO FadeMatch / fade-apply passes.
				Assert::AreEqual(uint64_t(2), warpU7.U7SceneHits(), L"GEM-120: u7Known hit on both non-fade pairs");
				Assert::AreEqual(size_t(0), warpU7.PassMs().count("VideoProcessor de-judder: fade test (M4)"),
					L"GEM-120: u7Known && !u7Fade dispatches 0 fade test passes");
				Assert::AreEqual(size_t(0), warpU7.PassMs().count("VideoProcessor de-judder: half-resolution luma after the fade (M4)"),
					L"GEM-120: u7Known && !u7Fade dispatches 0 RebuildBWithFade passes");
				Assert::AreEqual(size_t(1), warpStandalone.PassMs().count("VideoProcessor de-judder: fade test (M4)"),
					L"standalone !u7Known runs GPU fade test without CPU readback");

				// Both U7 skip and standalone GPU early-out leave halfA (via reuseA), halfB, l1B, l2B, and Field() bit-identical!
				Assert::AreEqual(uint64_t(1), warpPlain.ReusedPlanesForTest());
				Assert::AreEqual(uint64_t(1), warpStandalone.ReusedPlanesForTest());
				for (int lvl = 0; lvl <= 2; ++lvl)
				{
					Assert::IsTrue(downloadScalarLevel(warpU7.Level(lvl, true)) == downloadScalarLevel(warpPlain.Level(lvl, true)),
						L"GEM-120: u7Known non-fade B pyramid level bit-identical to plain");
					Assert::IsTrue(downloadScalarLevel(warpStandalone.Level(lvl, true)) == downloadScalarLevel(warpPlain.Level(lvl, true)),
						L"GEM-120: standalone GPU early-out B pyramid level bit-identical to plain");
					Assert::IsTrue(downloadScalarLevel(warpStandalone.Level(lvl, false)) == downloadScalarLevel(warpPlain.Level(lvl, false)),
						L"GEM-120: standalone GPU early-out reuseA pyramid level bit-identical to plain");
				}
				Assert::IsTrue(DownloadField(gpu, warpU7).texels == DownloadField(gpu, warpPlain).texels,
					L"GEM-120: u7Known non-fade field bit-identical to plain");
				Assert::IsTrue(DownloadField(gpu, warpStandalone).texels == DownloadField(gpu, warpPlain).texels,
					L"GEM-120: standalone GPU early-out field bit-identical to plain");
			}

			// 3. Same-pipeline genuine fade negative control (4 fade frames darkening 6%/frame + 1 steady post-fade frame):
			//    proves FadeMatch + RebuildBWithFade fire on real fades (rescuing trust vs fadeMatch=false collapse) AND
			//    RESTORE_PLAIN_IF_FADE_BODY restores plain halfA on the post-fade pair!
			{
				std::vector<std::unique_ptr<DejudderGpuPlanes>> fadeSeq;
				for (int f = 0; f < 4; ++f)
					fadeSeq.push_back(makePanFadeFrame(6 * f, 1.0 - 0.06 * f, uint64_t(30 + f)));
				// Frame 4 (seq 34): steady post-fade frame at the same brightness as frame 3 (1.0 - 0.18 = 0.82), panned +6 px.
				fadeSeq.push_back(makePanFadeFrame(6 * 4, 1.0 - 0.06 * 3, 34u));

				auto countRight = [&](const Dejudder::MotionWarp& w, int& totalOut) -> int {
					const DejudderField fld = DownloadField(gpu, w);
					int right = 0;
					totalOut = 0;
					for (int by = 1; by < fld.blocksY - 1; ++by)
						for (int bx = 1; bx < fld.blocksX - 2; ++bx)
						{
							++totalOut;
							if (fld.trusted(bx, by) && std::fabs(fld.vx(bx, by) - 6.0f) <= 0.5f)
								++right;
						}
					return right;
				};

				Dejudder::Settings sOff = DejudderTestSettings();
				sOff.globalPrior = true;
				sOff.fadeMatch = false;
				sOff.fadeFloor = 0.25f;
				Dejudder::MotionWarp warpOff(fixture.Log(), gpu, sOff);

				Dejudder::Settings sOn = sOff;
				sOn.fadeMatch = true;
				Dejudder::MotionWarp warpOn(fixture.Log(), gpu, sOn);

				for (size_t k = 0; k < 3; ++k)
				{
					Assert::IsTrue(warpOff.Estimate(fadeSeq[k]->planes, fadeSeq[k + 1]->planes));
					Assert::IsTrue(warpOn.Estimate(fadeSeq[k]->planes, fadeSeq[k + 1]->planes));
				}
				int totalFade = 0;
				const int offRight = countRight(warpOff, totalFade);
				const int onRight = countRight(warpOn, totalFade);
				Assert::IsTrue(offRight * 100 < totalFade * 30,
					L"GEM-120 negative control: without FadeMatch, genuine 6%/frame fade collapses block trust below 30%");
				Assert::IsTrue(onRight * 100 >= totalFade * 80,
					L"GEM-120: FadeMatch + RebuildBWithFade fire on genuine fade and rescue >= 80% block trust");
				Assert::IsTrue(downloadScalarLevel(warpOn.Level(0, true)) != downloadScalarLevel(warpOff.Level(0, true)),
					L"GEM-120: active fade rewrites halfB with gain/offset (not skipped)");

				// Chained steady pair 3 -> 4 (seq 33 -> 34): reuseA restores plain frame 3 from halfK so steady match succeeds!
				Assert::IsTrue(warpOn.Estimate(fadeSeq[3]->planes, fadeSeq[4]->planes));
				Assert::AreEqual(uint64_t(3), warpOn.ReusedPlanesForTest(), L"GEM-120: all chained pairs reused B->A");
				int totalPost = 0;
				const int postRight = countRight(warpOn, totalPost);
				Assert::IsTrue(postRight * 100 >= totalPost * 85,
					L"GEM-120: post-fade reuseA restores plain halfA from halfK so steady post-fade pair stays >= 85% trusted");
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// W4-6.8 (T2#5): DejudderRendered::Warp & VectorField per-pixel 3x3 P7/P9 projective homography on P8 == Camera:
		// 1. 1.5% camera zoom + 1 deg rotation smooth checkerboard reduces corner warp RMSE by >= 80% vs 16x16 block-quantized
		//    translation negative control, and keeps FIELD_BODY (VPVEC) displacement consistent with WARP_BODY (VPPIX).
		// 2. P8 == MovingObject keeps local P3 vector (and rw_object_scale subtracts exact per-pixel v_cam when objectStrength < 1).
		// 3. rw_held subtitle rectangle stays 100% bit-exact to cached with zero displacement, and BTB/WTW stay unclamped.
		TEST_METHOD(T25RenderedWarpHomographyZoomRotationCornerErrorObjectKeepAndSubtitleHold)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const int width = 640, height = 384;
			const int blocksX = width / 16, blocksY = height / 16;   // 40 x 24
			const double cx = 0.5 * width, cy = 0.5 * height;
			const double zoom = 1.015;
			const double theta = 1.0 * 3.14159265358979323846 / 180.0;
			const double zc = zoom * std::cos(theta), zs = zoom * std::sin(theta);

			// Direct source-pixel row-major 3x3 homography H_pix = T(cx, cy) * R_zoom * T(-cx, -cy) (A -> B).
			const float homography[9] = {
				static_cast<float>(zc),  static_cast<float>(-zs), static_cast<float>(cx - zc * cx + zs * cy),
				static_cast<float>(zs),  static_cast<float>(zc),  static_cast<float>(cy - zs * cx - zc * cy),
				0.0f,                    0.0f,                    1.0f
			};
			auto camVecAt = [&](double x, double y) -> std::pair<double, double> {
				const double nx = homography[0] * x + homography[1] * y + homography[2];
				const double ny = homography[3] * x + homography[4] * y + homography[5];
				return std::make_pair(nx - x, ny - y);
			};

			// Bandlimited smooth checkerboard in A with extended-range BTB (-0.12) and WTW (+1.18) sentinel patches,
			// plus crisp subtitle pattern inside held rect [240, 320, 400, 360).
			auto patternA = [](double x, double y) -> float {
				const double k = 2.0 * 3.14159265358979323846 / 8.0;
				return static_cast<float>(0.5 + 0.45 * std::sin(k * x) * std::sin(k * y));
			};
			std::vector<float> cachedRgba(size_t(width) * size_t(height) * 4u, 0.0f);
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < width; ++x)
				{
					float v = patternA(x + 0.5, y + 0.5);
					// Subtitle hold rectangle [240, 400) x [320, 360) with crisp alternating 1-px strokes.
					if (x >= 240 && x < 400 && y >= 320 && y < 360)
						v = ((x + y) & 1) ? 0.95f : 0.05f;
					// Extended-range stationary sentinel block (bx=20, by=12 -> x in [320,336), y in [192,208)): BTB & WTW.
					if (x >= 320 && x < 328 && y >= 192 && y < 208)
						v = -0.12f;
					else if (x >= 328 && x < 336 && y >= 192 && y < 208)
						v = 1.18f;
					const size_t idx = (size_t(y) * size_t(width) + size_t(x)) * 4u;
					cachedRgba[idx] = v;
					cachedRgba[idx + 1] = v * 0.8f;
					cachedRgba[idx + 2] = 1.0f - v * 0.5f;
					cachedRgba[idx + 3] = 1.0f;
				}

			pl_tex cachedTex = MakeFloatTexture(gpu, width, height, cachedRgba);
			DejudderHookTestDetail::PlTexGuard cachedTexGuard(gpu, &cachedTex);

			// Build 16x16 P3 field (integer-pel quantized camera vectors on Camera blocks; local (+10, -4) on MovingObject
			// blocks [10..13] x [6..8]; exact (0, 0) on BTB/WTW block (20, 12)) and P8 camera labels (1 = Camera, 2 = Object).
			auto isMovingObjBlock = [](int bx, int by) { return bx >= 10 && bx <= 13 && by >= 6 && by <= 8; };
			auto isBtbWtwBlock = [](int bx, int by) { return bx == 20 && by == 12; };
			std::vector<float> fieldData(size_t(blocksX) * size_t(blocksY) * 4u, 0.0f);
			std::vector<float> labelData(size_t(blocksX) * size_t(blocksY) * 4u, 0.0f);
			for (int by = 0; by < blocksY; ++by)
				for (int bx = 0; bx < blocksX; ++bx)
				{
					const size_t base = (size_t(by) * size_t(blocksX) + size_t(bx)) * 4u;
					if (isMovingObjBlock(bx, by))
					{
						fieldData[base + 0] = 10.0f;
						fieldData[base + 1] = -4.0f;
						fieldData[base + 2] = 1.0f;
						labelData[base + 3] = 2.0f;   // CameraModel::Label::Object == 2 in RGBA .a
					}
					else if (isBtbWtwBlock(bx, by))
					{
						fieldData[base + 0] = 0.0f;
						fieldData[base + 1] = 0.0f;
						fieldData[base + 2] = 1.0f;
						labelData[base + 3] = 2.0f;   // Object label with (0, 0) -> tests exact zero-copy & unclamped BTB/WTW
					}
					else
					{
						const std::pair<double, double> vc = camVecAt(bx * 16.0 + 8.0, by * 16.0 + 8.0);
						fieldData[base + 0] = static_cast<float>(std::lround(vc.first));
						fieldData[base + 1] = static_cast<float>(std::lround(vc.second));
						fieldData[base + 2] = 1.0f;
						labelData[base + 3] = 1.0f;   // CameraModel::Label::Camera == 1 in RGBA .a
					}
				}

			pl_tex fieldTex = UploadVectors(gpu, fieldData, blocksX, blocksY);
			DejudderHookTestDetail::PlTexGuard fieldTexGuard(gpu, &fieldTex);
			pl_tex trustTex = UploadVectors(gpu, { 1.0f, 1.0f, 0.0f, 1.0f }, 1, 1);
			DejudderHookTestDetail::PlTexGuard trustTexGuard(gpu, &trustTex);
			pl_tex labelsTex = MakeFloatTexture(gpu, blocksX, blocksY, labelData);
			DejudderHookTestDetail::PlTexGuard labelsTexGuard(gpu, &labelsTex);
			Assert::IsTrue(fieldTex != nullptr && trustTex != nullptr && labelsTex != nullptr);

			DejudderRendered::Geometry geom;
			geom.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
			geom.targetCrop = geom.sourceCrop;
			geom.holds[0] = { 240.0f, 320.0f, 400.0f, 360.0f };
			geom.numHolds = 1;

			Dejudder::Settings ws = DejudderTestSettings();
			ws.pixelTrust = false;
			ws.holdFeatherPx = 0.0f;
			ws.blockTaper = false;
			const float shift = 0.8f;

			auto downloadRgbaTex = [&](pl_tex t) -> std::vector<float> {
				Assert::IsNotNull(t);
				const size_t pixels = size_t(t->params.w) * size_t(t->params.h);
				const bool f32 = t->params.format->component_depth[0] == 32;
				std::vector<float> out(pixels * 4u, 0.0f);
				if (f32)
				{
					pl_tex_transfer_params d{};
					d.tex = t;
					d.ptr = out.data();
					Assert::IsTrue(pl_tex_download(gpu, &d));
				}
				else
				{
					std::vector<uint16_t> halfs(pixels * 4u);
					pl_tex_transfer_params d{};
					d.tex = t;
					d.ptr = halfs.data();
					Assert::IsTrue(pl_tex_download(gpu, &d));
					for (size_t i = 0; i < halfs.size(); ++i)
						out[i] = HalfBits(halfs[i]);
				}
				return out;
			};

			DejudderRendered::Warp warpHomog(fixture.Log(), gpu, true);
			DejudderRendered::Warp warpBlock(fixture.Log(), gpu, true);
			DejudderRendered::VectorField vecField(fixture.Log(), gpu, true);

			pl_tex outHomog = nullptr, dispHomog = nullptr, outBlock = nullptr, vpvecTex = nullptr;
			Assert::IsTrue(warpHomog.Run(cachedTex, fieldTex, trustTex, ws.minTrustedShare, shift, geom, outHomog,
				nullptr, &ws, nullptr, nullptr, nullptr, &dispHomog, 1.0f, homography, labelsTex),
				ExtendedRangeGpuProbe::ToWide(warpHomog.Error()).c_str());
			Assert::IsTrue(warpBlock.Run(cachedTex, fieldTex, trustTex, ws.minTrustedShare, shift, geom, outBlock,
				nullptr, &ws, nullptr, nullptr, nullptr, nullptr, 1.0f, nullptr, nullptr),
				ExtendedRangeGpuProbe::ToWide(warpBlock.Error()).c_str());
			Assert::IsTrue(vecField.Run(fieldTex, trustTex, ws.minTrustedShare, shift, geom, width, height, vpvecTex,
				nullptr, &ws, nullptr, false, homography, labelsTex),
				ExtendedRangeGpuProbe::ToWide(vecField.Error()).c_str());
			pl_gpu_finish(gpu);

			const std::vector<float> imgHomog = downloadRgbaTex(outHomog);
			const std::vector<float> imgBlock = downloadRgbaTex(outBlock);
			const std::vector<float> vppix = downloadRgbaTex(dispHomog);
			Assert::IsTrue(vpvecTex->params.w == blocksX && vpvecTex->params.h == blocksY,
				L"T2#5: VectorField outputs one texel per 16x16 block");
			const std::vector<float> vpvec = downloadRgbaTex(vpvecTex);

			// Exact inverse of x_extra = x_A + shift * (H * x_A - x_A) = ((1 - shift) * I + shift * H) * x_A.
			const double m00 = (1.0 - shift) + shift * zc, m01 = -shift * zs;
			const double m10 = shift * zs,                 m11 = (1.0 - shift) + shift * zc;
			const double det = m00 * m11 - m01 * m10;

			// 1. Evaluate corner RMSE across all 4 corner regions ([16, 128) and [width-128, width-16) x [16, 96) and [height-96, height-16)).
			double sqHomog = 0.0, sqBlock = 0.0;
			int cornerCount = 0;
			float maxDispMismatch = 0.0f;
			for (int cyBand = 0; cyBand < 2; ++cyBand)
			{
				const int y0 = cyBand == 0 ? 16 : (height - 96);
				const int y1 = cyBand == 0 ? 96 : (height - 16);
				for (int cxBand = 0; cxBand < 2; ++cxBand)
				{
					const int x0 = cxBand == 0 ? 16 : (width - 128);
					const int x1 = cxBand == 0 ? 128 : (width - 16);
					for (int y = y0; y < y1; ++y)
						for (int x = x0; x < x1; ++x)
						{
							const double px = x + 0.5 - cx, py = y + 0.5 - cy;
							const double srcX = cx + (m11 * px - m01 * py) / det;
							const double srcY = cy + (-m10 * px + m00 * py) / det;
							const float truth = patternA(srcX, srcY);
							const size_t idx = (size_t(y) * size_t(width) + size_t(x)) * 4u;
							const double eh = double(imgHomog[idx]) - double(truth);
							const double eb = double(imgBlock[idx]) - double(truth);
							sqHomog += eh * eh;
							sqBlock += eb * eb;
							++cornerCount;

							// FIELD_BODY evaluates at 16x16 block centre vec2(b * 16) + vec2(8.0); compare with WARP_BODY at block centre pixel.
							if ((x & 15) == 8 && (y & 15) == 8)
							{
								const size_t blkIdx = (size_t(y / 16) * size_t(blocksX) + size_t(x / 16)) * 4u;
								const float dxDiff = std::fabs(vppix[idx] - vpvec[blkIdx]);
								const float dyDiff = std::fabs(vppix[idx + 1] - vpvec[blkIdx + 1]);
								maxDispMismatch = (std::max)(maxDispMismatch, (std::max)(dxDiff, dyDiff));
							}
						}
				}
			}
			const double rmseHomog = std::sqrt(sqHomog / double(cornerCount));
			const double rmseBlock = std::sqrt(sqBlock / double(cornerCount));
			Assert::IsTrue(rmseBlock > 0.025,
				(L"T2#5 negative control: 16x16 block-quantized translation leaves high corner RMSE=" + std::to_wstring(rmseBlock)).c_str());
			Assert::IsTrue(rmseHomog <= 0.20 * rmseBlock,
				(L"T2#5: 3x3 P7 homography must cut corner RMSE by >= 80% (homog=" + std::to_wstring(rmseHomog) +
					L" vs block=" + std::to_wstring(rmseBlock) + L")").c_str());
			Assert::IsTrue(maxDispMismatch < 0.02f,
				(L"T2#5: FIELD_BODY (VPVEC) and WARP_BODY (VPPIX) displacements match on camera corners; maxDiff=" +
					std::to_wstring(maxDispMismatch)).c_str());

			// 2. P8 == MovingObject interior (blocks 11..12 x 7 -> x in [176, 208), y in [112, 128)) keeps local P3 (+10, -4),
			//    matching block-warp output and carrying (8.0, -3.2) in both VPPIX and VPVEC!
			for (int y = 114; y < 126; ++y)
				for (int x = 178; x < 206; ++x)
				{
					const size_t idx = (size_t(y) * size_t(width) + size_t(x)) * 4u;
					const size_t blkIdx = (size_t(y / 16) * size_t(blocksX) + size_t(x / 16)) * 4u;
					Assert::AreEqual(imgBlock[idx], imgHomog[idx], 1e-6f,
						L"T2#5: P8==MovingObject keeps local P3 warp instead of camera homography");
					Assert::AreEqual(8.0f, vppix[idx], 0.02f, L"T2#5: MovingObject VPPIX.x == shift * 10");
					Assert::AreEqual(-3.2f, vppix[idx + 1], 0.02f, L"T2#5: MovingObject VPPIX.y == shift * -4");
					Assert::AreEqual(vppix[idx], vpvec[blkIdx], 0.02f, L"T2#5: MovingObject VPVEC.x == VPPIX.x");
					Assert::AreEqual(vppix[idx + 1], vpvec[blkIdx + 1], 0.02f, L"T2#5: MovingObject VPVEC.y == VPPIX.y");
				}

			// Also verify rw_object_scale (objectStrength = 0.5): MovingObject gets vc + 0.5 * (va - vc) in VPVEC!
			{
				Dejudder::Settings objSettings = ws;
				objSettings.objectStrength = 0.5f;
				pl_tex objVecTex = nullptr;
				Assert::IsTrue(vecField.Run(fieldTex, trustTex, objSettings.minTrustedShare, shift, geom, width, height, objVecTex,
					nullptr, &objSettings, nullptr, false, homography, labelsTex));
				pl_gpu_finish(gpu);
				Assert::IsTrue(objVecTex->params.w == blocksX && objVecTex->params.h == blocksY);
				const std::vector<float> objVec = downloadRgbaTex(objVecTex);
				const int bx = 12, by = 7;
				const std::pair<double, double> vc = camVecAt(bx * 16.0 + 8.0, by * 16.0 + 8.0);
				const float expectDx = static_cast<float>(shift * (vc.first + 0.5 * (10.0 - vc.first)));
				const float expectDy = static_cast<float>(shift * (vc.second + 0.5 * (-4.0 - vc.second)));
				const size_t blkIdx = (size_t(by) * size_t(blocksX) + size_t(bx)) * 4u;
				Assert::AreEqual(expectDx, objVec[blkIdx], 0.03f, L"T2#5: rw_object_scale uses exact v_cam X");
				Assert::AreEqual(expectDy, objVec[blkIdx + 1], 0.03f, L"T2#5: rw_object_scale uses exact v_cam Y");
			}

			// 3. rw_held subtitle rect [240, 400) x [320, 360) stays 100% bit-exact to cached with (0, 0) displacement,
			//    and BTB (-0.12) / WTW (+1.18) pass through unclamped!
			for (int y = 320; y < 360; ++y)
				for (int x = 240; x < 400; ++x)
				{
					const size_t idx = (size_t(y) * size_t(width) + size_t(x)) * 4u;
					Assert::AreEqual(0, std::memcmp(&cachedRgba[idx], &imgHomog[idx], 4u * sizeof(float)),
						L"T2#5: rw_held subtitle texel is bit-exact to cached");
					Assert::AreEqual(0.0f, vppix[idx], 0.0f, L"T2#5: held subtitle VPPIX.x == 0");
					Assert::AreEqual(0.0f, vppix[idx + 1], 0.0f, L"T2#5: held subtitle VPPIX.y == 0");
					// FIELD_BODY evaluates rw_held at block centre (bx * 16 + 8, by * 16 + 8), inside [320, 360) for y < 352.
					if (y < 352)
					{
						const size_t blkIdx = (size_t(y / 16) * size_t(blocksX) + size_t(x / 16)) * 4u;
						Assert::AreEqual(0.0f, vpvec[blkIdx], 0.0f, L"T2#5: held subtitle VPVEC.x == 0");
						Assert::AreEqual(0.0f, vpvec[blkIdx + 1], 0.0f, L"T2#5: held subtitle VPVEC.y == 0");
					}
				}
			const size_t btbIdx = (size_t(200) * size_t(width) + size_t(324)) * 4u;
			const size_t wtwIdx = (size_t(200) * size_t(width) + size_t(332)) * 4u;
			Assert::AreEqual(-0.12f, imgHomog[btbIdx], 1e-6f, L"T2#5: BTB < 0 preserved unclamped");
			Assert::AreEqual(1.18f, imgHomog[wtwIdx], 1e-6f, L"T2#5: WTW > 1 preserved unclamped");

			pl_tex_destroy(gpu, &labelsTex);
			pl_tex_destroy(gpu, &trustTex);
			pl_tex_destroy(gpu, &fieldTex);
			pl_tex_destroy(gpu, &cachedTex);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// LS-MO-CONS item 1 (MOB-8): the rendered warp's P8 camera-label pitch is the label grid's own cell size,
		// derived from the picture and grid sizes as FrameInterpolator's DeriveGridPitch does, not 16 x field / labels.
		// Fixture: a 264 x 136 source (264 = 16 x 16 + 8, 136 = 16 x 8 + 8, so W mod 16 and H mod 16 lie in (0, 8]).
		// The matcher field is ceil(W / 16) x ceil(H / 16) = 17 x 9. A label grid built at 8 px is ceil(W / 8) x ceil(H / 8)
		// = 33 x 17, so its cell is exactly 8 x 8 source px. The old formula gives 16 x 17 / 33 = 8.24 and 16 x 9 / 17 = 8.47,
		// so the label looked up drifts by up to 7.8 px (x) and 7.5 px (y) at the far edge and the camera/object split lands
		// on the wrong pixels (red on the base). Negative control: a 16 px label grid (17 x 9) gives 16 by both formulas,
		// so the output is the same as today's, pixel for pixel.
		// Picture: a ramp code(x, y) = 2000 + 150 x + 97 y (16-bit codes; at most 54545 < 65535). Camera pixels move by
		// shift x the homography's translation = 0.5 x (4, 2) = (2, 1) px (strength_scale = trust.g = 1, slope 1 at 1:1), an
		// exact texel offset (Catmull-Rom weights 0, 1, 0, 0), so a camera pixel shows code(x - 2, y - 1) and a non-camera
		// pixel (zero field vector) keeps code(x, y). The two candidates differ by 2 x 150 + 97 = 397 codes; a pixel is
		// classified when it lies within a quarter of that (99 codes, well above the 32-code rgba16f step near the top
		// of the ramp) of one candidate. The vector field (one texel per 16 x 16 block, centre 16 b + 8) is checked the
		// same way: a camera block carries (2, 1) output px, a non-camera block (0, 0).
		BEGIN_TEST_METHOD_ATTRIBUTE(RenderedWarpCameraLabelPitchFollowsTheLabelGrid)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RenderedWarpCameraLabelPitchFollowsTheLabelGrid)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const int width = 264, height = 136;
			const int fieldW = (width + 15) / 16, fieldH = (height + 15) / 16;   // 17 x 9, the matcher's 16 px grid
			Assert::IsTrue(width % 16 > 0 && width % 16 <= 8 && height % 16 > 0 && height % 16 <= 8,
				L"fixture: W mod 16 and H mod 16 in (0, 8], where ceil(W / 8) != 2 ceil(W / 16)");
			auto code = [](int x, int y) { return 2000.0 + 150.0 * x + 97.0 * y; };
			const double separation = 150.0 * 2.0 + 97.0 * 1.0;   // code(x, y) - code(x - 2, y - 1)
			const double tolerance = 0.25 * separation;

			std::vector<float> cachedRgba(static_cast<size_t>(width) * height * 4u, 1.0f);
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < width; ++x)
				{
					const float v = static_cast<float>(code(x, y) / 65535.0);
					const size_t i = (static_cast<size_t>(y) * width + x) * 4u;
					cachedRgba[i] = cachedRgba[i + 1] = cachedRgba[i + 2] = v;
				}
			pl_tex cachedTex = MakeFloatTexture(gpu, width, height, cachedRgba);
			DejudderHookTestDetail::PlTexGuard cachedTexGuard(gpu, &cachedTex);
			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[](int, int) { return std::array<float, 4>{ 0.0f, 0.0f, 1.0f, 0.0f }; }, field);
			Assert::IsTrue(field.field->params.w == fieldW && field.field->params.h == fieldH, L"fixture: the 16 px field grid");
			const float homography[9] = { 1.0f, 0.0f, 4.0f, 0.0f, 1.0f, 2.0f, 0.0f, 0.0f, 1.0f };
			const float shift = 0.5f;
			const double moveX = 0.5 * 4.0, moveY = 0.5 * 2.0;
			DejudderRendered::Geometry geometry;
			geometry.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
			geometry.targetCrop = geometry.sourceCrop;

			// Label code: Camera (1) where Fx(lx) == Fy(ly), Object (2) elsewhere; phase-shifting Fy by 1 cell keeps
			// 2x2-cell camera/object blocks while preventing simultaneous X/Y parity flips from cancelling at block centres 16 b + 8.
			auto runOfX = [](int l) { const int m = l % 4; return m == 1 || m == 2; };
			auto runOfY = [](int l) { const int m = l % 4; return m == 0 || m == 1; };
			auto cameraAt = [&](double sx, double sy, double pitchX, double pitchY, int gridW, int gridH) {
				const int lx = (std::min)(gridW - 1, (std::max)(0, static_cast<int>(std::floor(sx / pitchX))));
				const int ly = (std::min)(gridH - 1, (std::max)(0, static_cast<int>(std::floor(sy / pitchY))));
				return runOfX(lx) == runOfY(ly);
			};
			auto download = [&](pl_tex t) {
				Assert::IsNotNull(t);
				const size_t texels = static_cast<size_t>(t->params.w) * t->params.h;
				std::vector<float> out(texels * 4u, 0.0f);
				pl_tex_transfer_params d{};
				d.tex = t;
				if (t->params.format->component_depth[0] == 32)
				{
					d.ptr = out.data();
					Assert::IsTrue(pl_tex_download(gpu, &d));
				}
				else
				{
					std::vector<uint16_t> halfs(texels * 4u);
					d.ptr = halfs.data();
					Assert::IsTrue(pl_tex_download(gpu, &d));
					for (size_t i = 0; i < halfs.size(); ++i)
						out[i] = HalfBits(halfs[i]);
				}
				return out;
			};

			for (const int labelBlock : { 8, 16 })
			{
				const int gridW = (width + labelBlock - 1) / labelBlock, gridH = (height + labelBlock - 1) / labelBlock;
				// The grid is built as ceil(size / block), so its cell is exactly `labelBlock` source px on both axes.
				const double pitch = static_cast<double>(labelBlock);
				// Today's formula, in float as RenderedWarp computes it (for the discrimination check only).
				const double oldPitchX = 16.0f * static_cast<float>(fieldW) / static_cast<float>(gridW);
				const double oldPitchY = 16.0f * static_cast<float>(fieldH) / static_cast<float>(gridH);
				std::vector<float> labelData(static_cast<size_t>(gridW) * gridH * 4u, 0.0f);
				for (int ly = 0; ly < gridH; ++ly)
					for (int lx = 0; lx < gridW; ++lx)
						labelData[(static_cast<size_t>(ly) * gridW + lx) * 4u + 3u] = runOfX(lx) == runOfY(ly) ? 1.0f : 2.0f;
				pl_tex labelsTex = MakeFloatTexture(gpu, gridW, gridH, labelData);
				DejudderHookTestDetail::PlTexGuard labelsTexGuard(gpu, &labelsTex);
				const std::wstring grid = L"label grid " + std::to_wstring(gridW) + L" x " + std::to_wstring(gridH) +
					L" (" + std::to_wstring(labelBlock) + L" px cells)";

				DejudderRendered::Warp warp(fixture.Log(), gpu, true);
				pl_tex out = nullptr;
				Assert::IsTrue(warp.Run(cachedTex, field.field, field.trust, 0.25f, shift, geometry, out,
					nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 1.0f, homography, labelsTex),
					ExtendedRangeGpuProbe::ToWide(warp.Error()).c_str());
				DejudderRendered::VectorField vectorField(fixture.Log(), gpu, true);
				pl_tex vectors = nullptr;
				Assert::IsTrue(vectorField.Run(field.field, field.trust, 0.25f, shift, geometry, width, height, vectors,
					nullptr, nullptr, nullptr, false, homography, labelsTex),
					ExtendedRangeGpuProbe::ToWide(vectorField.Error()).c_str());
				pl_gpu_finish(gpu);
				const std::vector<float> picture = download(out);
				const std::vector<float> blocks = download(vectors);

				int wrong = 0, unclassified = 0, camera = 0, object = 0, oldDiffers = 0;
				for (int y = 4; y < height; ++y)
					for (int x = 4; x < width; ++x)
					{
						const double sx = x + 0.5, sy = y + 0.5;
						const bool expectCamera = cameraAt(sx, sy, pitch, pitch, gridW, gridH);
						if (expectCamera != cameraAt(sx, sy, oldPitchX, oldPitchY, gridW, gridH))
							++oldDiffers;
						const double seen = picture[(static_cast<size_t>(y) * width + x) * 4u] * 65535.0;
						const bool movedLike = std::fabs(seen - code(x - static_cast<int>(moveX), y - static_cast<int>(moveY))) < tolerance;
						const bool heldLike = std::fabs(seen - code(x, y)) < tolerance;
						if (movedLike == heldLike)
							++unclassified;
						else if (movedLike != expectCamera)
							++wrong;
						expectCamera ? ++camera : ++object;
					}
				Assert::IsTrue(camera > 0 && object > 0, (L"fixture: both labels present; " + grid).c_str());
				if (labelBlock == 16)
					Assert::AreEqual(0, oldDiffers, (L"negative control: at 16 px cells both pitches are 16; " + grid).c_str());
				else
					Assert::IsTrue(oldDiffers > 0, (L"fixture discriminates: 16 x field / labels mislabels pixels; " + grid).c_str());
				Assert::AreEqual(0, unclassified, (L"every pixel is either moved by (2, 1) or held; " + grid).c_str());
				Assert::AreEqual(0, wrong, (L"rendered warp: camera pixels follow the label grid's own cell (" +
					std::to_wstring(oldDiffers) + L" pixels differ under 16 x field / labels); " + grid).c_str());

				// The vector field: block centres inside the picture (16 b + 8 < size).
				const int blocksX = vectors->params.w;
				int wrongBlocks = 0, oldDiffersBlocks = 0;
				for (int by = 0; by * 16 + 8 < height; ++by)
					for (int bx = 0; bx * 16 + 8 < width; ++bx)
					{
						const double cxp = bx * 16.0 + 8.0, cyp = by * 16.0 + 8.0;
						const bool expectCamera = cameraAt(cxp, cyp, pitch, pitch, gridW, gridH);
						if (expectCamera != cameraAt(cxp, cyp, oldPitchX, oldPitchY, gridW, gridH))
							++oldDiffersBlocks;
						const size_t i = (static_cast<size_t>(by) * blocksX + bx) * 4u;
						const double wantX = expectCamera ? moveX : 0.0, wantY = expectCamera ? moveY : 0.0;
						if (std::fabs(blocks[i] - wantX) > 0.01 || std::fabs(blocks[i + 1] - wantY) > 0.01)
							++wrongBlocks;
					}
				if (labelBlock == 16)
					Assert::AreEqual(0, oldDiffersBlocks, (L"negative control (vector field): both pitches agree; " + grid).c_str());
				else
					Assert::IsTrue(oldDiffersBlocks > 0, (L"fixture discriminates at block centres; " + grid).c_str());
				Assert::AreEqual(0, wrongBlocks, (L"vector field: camera blocks follow the label grid's own cell; " + grid).c_str());
				pl_tex_destroy(gpu, &labelsTex);
			}
			pl_tex_destroy(gpu, &cachedTex);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Step5BRenderedWarpAdvectsFastObjectCapsuleInsteadOfStaticHoldFreeze)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step5BRenderedWarpAdvectsFastObjectCapsuleInsteadOfStaticHoldFreeze)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const int width = 192, height = 112;
			const pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE));
			const pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(rgba32f);
			Assert::IsNotNull(r32f);

			// Cached frame A: background horizontal gradient + bright shutter-blurred sports ball at p0 = (72, 56), half-chord (8, 0), r = 4.
			std::vector<float> srcPx(static_cast<size_t>(width * height * 4), 1.0f);
			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < width; ++x)
				{
					float v = 0.15f + 0.20f * (static_cast<float>(x) / static_cast<float>(width));
					const float dx = (static_cast<float>(x) + 0.5f) - 72.0f;
					const float dy = (static_cast<float>(y) + 0.5f) - 56.0f;
					const float t = (std::max)(-1.0f, (std::min)(1.0f, dx / 8.0f));
					if (std::hypot(dx - t * 8.0f, dy) <= 4.0f)
						v = 0.95f;
					float* p = &srcPx[(static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4u];
					p[0] = p[1] = p[2] = v;
					p[3] = 1.0f;
				}
			}

			pl_tex_params cp{};
			cp.w = width; cp.h = height; cp.format = rgba32f; cp.sampleable = true; cp.initial_data = srcPx.data();
			pl_tex cachedTex = pl_tex_create(gpu, &cp);
			DejudderHookTestDetail::PlTexGuard cachedTexGuard(gpu, &cachedTex);
			Assert::IsNotNull(cachedTex);

			const int bw = width / 16, bh = height / 16;
			std::vector<float> fieldData(static_cast<size_t>(bw * bh * 4), 0.0f);
			for (int i = 0; i < bw * bh; ++i)
			{
				fieldData[static_cast<size_t>(i) * 4u + 0u] = -4.0f; // background pans left by 4 px
				fieldData[static_cast<size_t>(i) * 4u + 2u] = 1.0f;  // trusted
			}
			pl_tex_params fp{};
			fp.w = bw; fp.h = bh; fp.format = rgba32f; fp.sampleable = true; fp.initial_data = fieldData.data();
			pl_tex fieldTex = pl_tex_create(gpu, &fp);
			DejudderHookTestDetail::PlTexGuard fieldTexGuard(gpu, &fieldTex);
			const float trustVal = 1.0f;
			pl_tex_params tp{};
			tp.w = 1; tp.h = 1; tp.format = r32f; tp.sampleable = true; tp.initial_data = &trustVal;
			pl_tex trustTex = pl_tex_create(gpu, &tp);
			DejudderHookTestDetail::PlTexGuard trustTexGuard(gpu, &trustTex);

			Dejudder::Settings warpSettings;
			warpSettings.holdFeatherPx = 4.0f;

			// 1) Negative control: legacy static Geometry::holds freezes the ball at p0=(72, 56) while leaving pShift=(104, 56) empty!
			DejudderRendered::Geometry legacyHoldGeo;
			legacyHoldGeo.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
			legacyHoldGeo.targetCrop = legacyHoldGeo.sourceCrop;
			legacyHoldGeo.holds[0] = { 58.0f, 48.0f, 86.0f, 64.0f };
			legacyHoldGeo.numHolds = 1;

			DejudderRendered::Warp warpHold(fixture.Log(), gpu, true);
			pl_tex holdOutTex = nullptr;
			Assert::IsTrue(warpHold.Run(cachedTex, fieldTex, trustTex, 0.25f, 0.5f, legacyHoldGeo, holdOutTex, nullptr, &warpSettings));
			std::vector<float> holdPx(static_cast<size_t>(width * height * 4), 0.0f);
			{
				pl_tex_transfer_params dl{}; dl.tex = holdOutTex; dl.ptr = holdPx.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
			}
			Assert::IsTrue(holdPx[(56u * width + 72u) * 4u] > 0.90f && holdPx[(56u * width + 104u) * 4u] < 0.40f,
				L"Negative control: static Geometry::holds freezes fast object at p0=(72,56) instead of advecting to pShift=(104,56)");

			// 2) Step 5B FastObjectWarpCapsule: advects ball + blur wings smoothly to pShift=(104, 56) and disoccludes p0=(72, 56)!
			DejudderRendered::Geometry foGeo;
			foGeo.sourceCrop = legacyHoldGeo.sourceCrop;
			foGeo.targetCrop = legacyHoldGeo.targetCrop;
			foGeo.numFastObjects = 1;
			foGeo.fastObjects[0].p0X = 72.0f; foGeo.fastObjects[0].p0Y = 56.0f;
			foGeo.fastObjects[0].pShiftX = 104.0f; foGeo.fastObjects[0].pShiftY = 56.0f;
			foGeo.fastObjects[0].radiusPx = 4.0f;
			foGeo.fastObjects[0].h0X = 8.0f; foGeo.fastObjects[0].h0Y = 0.0f;
			foGeo.fastObjects[0].hShiftX = 8.0f; foGeo.fastObjects[0].hShiftY = 0.0f;

			DejudderRendered::Warp warpFo(fixture.Log(), gpu, true);
			pl_tex foOutTex = nullptr;
			Assert::IsTrue(warpFo.Run(cachedTex, fieldTex, trustTex, 0.25f, 0.5f, foGeo, foOutTex, nullptr, &warpSettings));
			std::vector<float> foPx(static_cast<size_t>(width * height * 4), 0.0f);
			{
				pl_tex_transfer_params dl{}; dl.tex = foOutTex; dl.ptr = foPx.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
			}
			Assert::IsTrue(foPx[(56u * width + 104u) * 4u] > 0.90f && foPx[(56u * width + 111u) * 4u] > 0.90f,
				L"Step 5B FastObjectWarpCapsule must advect ball center (104,56) and blur wing (111,56) to phase shift");
			Assert::IsTrue(foPx[(56u * width + 72u) * 4u] < 0.40f,
				L"Step 5B FastObjectWarpCapsule must disocclude vacated p0=(72,56) cleanly without frozen double-ball");

			pl_tex_destroy(gpu, &trustTex);
			pl_tex_destroy(gpu, &fieldTex);
			pl_tex_destroy(gpu, &cachedTex);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}
	};

	TEST_CLASS(DejudderFastObjectHoldsSeam23Tests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(EightHoldSlotsCoverSubtitleAndFastObjectHoldsInBothWarpAndVectorField)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EightHoldSlotsCoverSubtitleAndFastObjectHoldsInBothWarpAndVectorField)
		{
			Assert::AreEqual(8, int(DejudderRendered::Geometry::kMaxHolds));

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const int width = 320, height = 192;
			std::vector<float> cachedRgba(static_cast<size_t>(width) * height * 4u, 1.0f);
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < width; ++x)
				{
					const float v = static_cast<float>((2000.0 + 120.0 * x + 80.0 * y) / 65535.0);
					const size_t i = (static_cast<size_t>(y) * width + x) * 4u;
					cachedRgba[i] = cachedRgba[i + 1] = cachedRgba[i + 2] = v;
				}
			pl_tex cachedTex = MakeFloatTexture(gpu, width, height, cachedRgba);
			DejudderHookTestDetail::PlTexGuard cachedTexGuard(gpu, &cachedTex);

			// Trusted camera pan field (+4, +2) source px -> extra shift 0.5 moves unheld pixels by (+2, +1)
			// in both toNext = false (0.5 * (4, 2)) and toNext = true ((1 - 0.5) * (4, 2)).
			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[](int, int) { return std::array<float, 4>{ 4.0f, 2.0f, 1.0f, 0.0f }; }, field);

			// 4 subtitle hold boxes (slots 0..3) + 4 fast-object hold boxes derived from FastObjectTrack capsules (slots 4..7),
			// placed on 8 distinct 32x32 block-aligned tiles so every slot covers 2x2 sigma-delta 16-px blocks cleanly.
			DejudderRendered::Geometry geo8;
			geo8.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
			geo8.targetCrop = geo8.sourceCrop;
			const pl_rect2df subtitleRects[4] = {
				{ 16.0f, 16.0f, 48.0f, 48.0f },
				{ 80.0f, 16.0f, 112.0f, 48.0f },
				{ 144.0f, 16.0f, 176.0f, 48.0f },
				{ 208.0f, 16.0f, 240.0f, 48.0f },
			};
			for (int i = 0; i < 4; ++i)
				geo8.holds[geo8.numHolds++] = subtitleRects[i];

			const float foCentres[4][2] = {
				{ 32.0f, 128.0f },
				{ 96.0f, 128.0f },
				{ 160.0f, 128.0f },
				{ 224.0f, 128.0f },
			};
			for (int i = 0; i < 4; ++i)
			{
				FastObjects::FastObjectTrack trk;
				trk.id = static_cast<uint32_t>(i + 1);
				trk.state = FastObjects::ValidityState::Valid;
				trk.cx = foCentres[i][0];
				trk.cy = foCentres[i][1];
				trk.radiusPx = 12.0f;
				trk.disocclusionCapsule.x0 = trk.cx - 4.0f;
				trk.disocclusionCapsule.y0 = trk.cy;
				trk.disocclusionCapsule.x1 = trk.cx + 4.0f;
				trk.disocclusionCapsule.y1 = trk.cy;
				trk.disocclusionCapsule.radiusPx = 12.0f;
				geo8.holds[geo8.numHolds++] = TrackHoldRect(trk, width, height);
			}
			Assert::AreEqual(8, geo8.numHolds);

			// Negative-control geometry: capped at 4 holds (slots 0..3 only, fast-object holds 4..7 dropped).
			DejudderRendered::Geometry geo4 = geo8;
			geo4.numHolds = 4;

			DejudderRendered::Warp warp(fixture.Log(), gpu, true);
			DejudderRendered::VectorField vectorField(fixture.Log(), gpu, true);

			pl_tex warped8 = nullptr, vecExtra8 = nullptr, vecNext8 = nullptr, vecExtra4 = nullptr;
			Assert::IsTrue(warp.Run(cachedTex, field.field, field.trust, 0.25f, 0.5f, geo8, warped8),
				ExtendedRangeGpuProbe::ToWide(warp.Error()).c_str());
			Assert::IsTrue(vectorField.Run(field.field, field.trust, 0.25f, 0.5f, geo8, width, height, vecExtra8,
				nullptr, nullptr, nullptr, /*toNext=*/false),
				ExtendedRangeGpuProbe::ToWide(vectorField.Error()).c_str());
			const std::vector<float> blocksExtra8 = DownloadTex(gpu, vecExtra8);

			Assert::IsTrue(vectorField.Run(field.field, field.trust, 0.25f, 0.5f, geo8, width, height, vecNext8,
				nullptr, nullptr, nullptr, /*toNext=*/true),
				ExtendedRangeGpuProbe::ToWide(vectorField.Error()).c_str());
			const std::vector<float> blocksNext8 = DownloadTex(gpu, vecNext8);

			Assert::IsTrue(vectorField.Run(field.field, field.trust, 0.25f, 0.5f, geo4, width, height, vecExtra4,
				nullptr, nullptr, nullptr, /*toNext=*/false),
				ExtendedRangeGpuProbe::ToWide(vectorField.Error()).c_str());
			const std::vector<float> blocksExtra4 = DownloadTex(gpu, vecExtra4);

			const std::vector<float> pic8 = DownloadTex(gpu, warped8);
			const int blocksX = (width + 15) / 16;

			// Verify every one of the 8 hold slots (0..3 subtitle + 4..7 fast-object) holds A's pixel in Warp::Run
			// AND zeros sigma-delta vectors in VectorField::Run for BOTH toNext = false and toNext = true,
			// whereas the 4-slot negative control leaks pan vectors (+2, +1) into slots 4..7.
			for (int slot = 0; slot < 8; ++slot)
			{
				const pl_rect2df r = geo8.holds[slot];
				const int px = static_cast<int>(0.5f * (r.x0 + r.x1));
				const int py = static_cast<int>(0.5f * (r.y0 + r.y1));
				const double seenCode = pic8[(static_cast<size_t>(py) * width + px) * 4u] * 65535.0;
				const double heldCode = 2000.0 + 120.0 * px + 80.0 * py;
				Assert::IsTrue(std::fabs(seenCode - heldCode) < 30.0,
					(L"Warp::Run must hold pixel in hold slot " + std::to_wstring(slot)).c_str());

				const int bx = px / 16, by = py / 16;
				const size_t bi = (static_cast<size_t>(by) * blocksX + bx) * 4u;
				Assert::AreEqual(0.0f, blocksExtra8[bi], 0.01f,
					(L"VectorField(toNext=false) must zero vx in hold slot " + std::to_wstring(slot)).c_str());
				Assert::AreEqual(0.0f, blocksExtra8[bi + 1u], 0.01f,
					(L"VectorField(toNext=false) must zero vy in hold slot " + std::to_wstring(slot)).c_str());
				Assert::AreEqual(0.0f, blocksNext8[bi], 0.01f,
					(L"VectorField(toNext=true) must zero vx in hold slot " + std::to_wstring(slot)).c_str());
				Assert::AreEqual(0.0f, blocksNext8[bi + 1u], 0.01f,
					(L"VectorField(toNext=true) must zero vy in hold slot " + std::to_wstring(slot)).c_str());

				if (slot >= 4)
				{
					Assert::AreEqual(2.0f, blocksExtra4[bi], 0.02f,
						L"negative control: 4-slot cap / missing fast-object hold leaks camera pan vx into sigma-delta vectors");
					Assert::AreEqual(1.0f, blocksExtra4[bi + 1u], 0.02f,
						L"negative control: 4-slot cap / missing fast-object hold leaks camera pan vy into sigma-delta vectors");
				}
			}

			// Background unheld block (bx = 18, by = 5 -> centre (296, 88)) still carries full (+2, +1) motion vector.
			const size_t bgIdx = (static_cast<size_t>(5) * blocksX + 18u) * 4u;
			Assert::AreEqual(2.0f, blocksExtra8[bgIdx], 0.02f);
			Assert::AreEqual(1.0f, blocksExtra8[bgIdx + 1u], 0.02f);
			Assert::AreEqual(2.0f, blocksNext8[bgIdx], 0.02f);
			Assert::AreEqual(1.0f, blocksNext8[bgIdx + 1u], 0.02f);

			pl_tex_destroy(gpu, &cachedTex);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// Red-green regression + Step-0 diagnostic for scrolling vertical bar deflection, mid-band bulge,
		// and detached Frame-A white slivers in both DejudderRendered::Warp::Run and Dejudder::MotionWarp::Warp.
		BEGIN_TEST_METHOD_ATTRIBUTE(CompactPanBar_RenderedAndMotionWarp_StraightEdgeNoBulgeNoSliver)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CompactPanBar_RenderedAndMotionWarp_StraightEdgeNoBulgeNoSliver)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			DejudderHookTestDetail::ScopedLogCapture logGuard(fixture, log);

			const int W = 640, H = 360;
			const double edgeX0 = 180.0;
			const double dx = 28.0;
			const double barW = 44.0;
			const int cleanY0 = (H * 35) / 100;
			const int cleanY1 = (H * 65) / 100;

			auto smoothEdge = [](double x, double center, double lo, double hi) -> double {
				const double t = (std::max)(0.0, (std::min)(1.0, (x - center + 1.5) / 3.0));
				const double s = t * t * (3.0 - 2.0 * t);
				return lo + (hi - lo) * s;
			};

			auto buildCompactPanBar = [&](double edgeX) -> DejudderFrame {
				auto luma = [&](int x, int y) -> uint16_t {
					const bool clean = (y >= cleanY0 && y < cleanY1);
					const int bgBase = clean ? 220 : (220 + ((y / 12) % 4) * 18);
					const double shifted = static_cast<double>(x) - edgeX;
					double yVal = clean
						? static_cast<double>(bgBase)
						: (static_cast<double>(bgBase) + 36.0 * std::sin(shifted * 0.08) * std::cos(static_cast<double>(y) * 0.11));
					if (shifted >= -2.5 && shifted <= barW + 2.5)
					{
						const double lead = smoothEdge(shifted, 0.0, 0.0, 1.0);
						const double trail = smoothEdge(shifted, barW, 1.0, 0.0);
						const double mask = (std::min)(lead, trail);
						yVal = yVal * (1.0 - mask) + 840.0 * mask;
					}
					const int code10 = (std::max)(64, (std::min)(940, static_cast<int>(std::llround(yVal))));
					return static_cast<uint16_t>(code10 << 6);
				};
				auto chroma = [](int, int, int) -> uint16_t { return 32768u; };
				return MakeDejudderFrame(W, H, luma, chroma);
			};

			struct BarMetrics
			{
				double meanLeft = 0.0;
				double meanRight = 0.0;
				double maxLeftDev = 0.0;
				double maxRightDev = 0.0;
				double maxLeftJump = 0.0;
				double maxRightJump = 0.0;
				double midBulgeLeft = 0.0;
				double midBulgeRight = 0.0;
				int sliverPixels = 0;
				int maxSliverRun = 0;
				int validRows = 0;
			};

			auto measureBar = [&](const std::vector<float>& img16) -> BarMetrics {
				BarMetrics m{};
				// Midpoint threshold between flat background (220) and bar (840): 530 (10-bit) -> 530*64 in 16-bit.
				const double thresh = 530.0 * 64.0;
				// Detached sliver threshold: background max is 220 + 54 + 36 = 310; +155 codes = 465 (10-bit).
				const double sliverThresh = 465.0 * 64.0;
				std::vector<double> xL(H, -1.0), xR(H, -1.0);
				// Exclude top/bottom 16 px border margin where boundary clamping occurs.
				const int yStart = 16, yEnd = H - 16;
				double sumL = 0.0, sumR = 0.0;
				double sumMidL = 0.0, sumMidR = 0.0;
				double sumOutL = 0.0, sumOutR = 0.0;
				int nMid = 0, nOut = 0;

				for (int y = yStart; y < yEnd; ++y)
				{
					// Find longest contiguous bright run (the main bar) in [edgeX0 - 32, edgeX0 + barW + dx + 32].
					const int xMin = (std::max)(16, static_cast<int>(edgeX0) - 32);
					const int xMax = (std::min)(W - 16, static_cast<int>(edgeX0 + barW + dx) + 32);
					int bestStart = -1, bestEnd = -1, curStart = -1;
					for (int x = xMin; x < xMax; ++x)
					{
						const bool hi = img16[static_cast<size_t>(y) * W + x] >= thresh;
						if (hi && curStart < 0) curStart = x;
						if ((!hi || x + 1 == xMax) && curStart >= 0)
						{
							const int curEnd = hi ? (x + 1) : x;
							if (curEnd - curStart > bestEnd - bestStart)
							{
								bestStart = curStart;
								bestEnd = curEnd;
							}
							curStart = -1;
						}
					}
					if (bestStart > xMin && bestEnd < xMax && (bestEnd - bestStart) >= 16)
					{
						auto subEdge = [&](int xEdge) -> double {
							const double v0 = img16[static_cast<size_t>(y) * W + (xEdge - 1)];
							const double v1 = img16[static_cast<size_t>(y) * W + xEdge];
							const double denom = v1 - v0;
							if (std::fabs(denom) < 1.0) return static_cast<double>(xEdge);
							const double frac = (std::max)(0.0, (std::min)(1.0, (thresh - v0) / denom));
							return static_cast<double>(xEdge - 1) + frac;
						};
						xL[y] = subEdge(bestStart);
						xR[y] = subEdge(bestEnd);
						sumL += xL[y];
						sumR += xR[y];
						++m.validRows;
						if (y >= cleanY0 + 4 && y < cleanY1 - 4)
						{
							sumMidL += xL[y];
							sumMidR += xR[y];
							++nMid;
						}
						else if (y < cleanY0 - 4 || y >= cleanY1 + 4)
						{
							sumOutL += xL[y];
							sumOutR += xR[y];
							++nOut;
						}
					}
				}
				if (m.validRows > 0)
				{
					m.meanLeft = sumL / m.validRows;
					m.meanRight = sumR / m.validRows;
					if (nMid > 0 && nOut > 0)
					{
						m.midBulgeLeft = std::fabs((sumMidL / nMid) - (sumOutL / nOut));
						m.midBulgeRight = std::fabs((sumMidR / nMid) - (sumOutR / nOut));
					}
					for (int y = yStart; y < yEnd; ++y)
					{
						if (xL[y] >= 0.0)
						{
							m.maxLeftDev = (std::max)(m.maxLeftDev, std::fabs(xL[y] - m.meanLeft));
							m.maxRightDev = (std::max)(m.maxRightDev, std::fabs(xR[y] - m.meanRight));
							if (y > yStart && xL[y - 1] >= 0.0)
							{
								m.maxLeftJump = (std::max)(m.maxLeftJump, std::fabs(xL[y] - xL[y - 1]));
								m.maxRightJump = (std::max)(m.maxRightJump, std::fabs(xR[y] - xR[y - 1]));
							}
						}
					}
					// Scan outside [meanLeft - 4, meanRight + 4] for detached bright vertical slivers.
					const int xScan0 = (std::max)(16, static_cast<int>(edgeX0) - 40);
					const int xScan1 = (std::min)(W - 16, static_cast<int>(edgeX0 + barW + dx) + 40);
					const int barExcl0 = static_cast<int>(std::floor(m.meanLeft)) - 4;
					const int barExcl1 = static_cast<int>(std::ceil(m.meanRight)) + 4;
					for (int x = xScan0; x < xScan1; ++x)
					{
						if (x >= barExcl0 && x <= barExcl1)
							continue;
						int run = 0;
						for (int y = yStart; y < yEnd; ++y)
						{
							if (img16[static_cast<size_t>(y) * W + x] >= sliverThresh)
							{
								++m.sliverPixels;
								++run;
								if (run > m.maxSliverRun) m.maxSliverRun = run;
							}
							else
							{
								run = 0;
							}
						}
					}
				}
				return m;
			};

			const DejudderFrame a = buildCompactPanBar(edgeX0);
			const DejudderFrame b = buildCompactPanBar(edgeX0 + dx);
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);

			// Production-matched matcher settings (MatcherSettingsFromProfile defaults).
			Dejudder::Settings settings = DejudderTestSettings();
			settings.globalPrior = true;
			settings.globalTwo = true;
			settings.regionalHold = true;
			settings.textureTolerance = 0.25f;
			settings.verifyPixels = true;
			settings.vectorSmooth = true;
			settings.estQpel = true;
			settings.estStillZero = true;
			settings.pixelTrust = true;
			settings.pixelTrustedVectors = true;
			settings.pixelTrustMotion = true;
			settings.pixelTrustLo = 3.0f;
			settings.pixelTrustHi = 8.0f;
			settings.landingCheck = 1.5f;
			settings.hostReadable = true;

			Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
			Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes) && warp.Estimate(planesA.planes, planesB.planes),
				ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());

			const DejudderField field = DownloadField(gpu, warp);
			const BothPaths warped = WarpBothPaths(fixture, warp, a, planesA.planes, 0.5f);

			// Step-0 diagnostic dump of field vectors across top (by=4), middle (by=11), bottom (by=18) rows.
			auto dumpFieldRow = [&](const char* label, int by) {
				std::string line = std::string("[STEP0 FIELD ") + label + " by=" + std::to_string(by) + "]:";
				for (int bx = 8; bx <= 18 && bx < field.blocksX; ++bx)
				{
					char buf[64];
					snprintf(buf, sizeof(buf), " b%d=(%.1f,%.1f,z=%.0f)", bx, field.vx(bx, by), field.vy(bx, by),
						field.trusted(bx, by) ? 1.0f : 0.0f);
					line += buf;
				}
				line += "\n";
				Logger::WriteMessage(line.c_str());
			};
			dumpFieldRow("TOP", 4);
			dumpFieldRow("MID", 11);
			dumpFieldRow("BOT", 18);

			// Also dump pix_mask slice across bar at top (hy=32) and mid (hy=90).
			if (warp.PixelMask())
			{
				pl_tex pm = warp.PixelMask();
				pl_gpu_finish(gpu);
				const int pmW = pm->params.w, pmH = pm->params.h;
				std::vector<uint16_t> pmRaw(static_cast<size_t>(pmW) * pmH, 0u);
				pl_tex_transfer_params dl{};
				dl.tex = pm;
				dl.ptr = pmRaw.data();
				if (pl_tex_download(gpu, &dl))
				{
					auto dumpMaskRow = [&](const char* label, int hy) {
						std::string line = std::string("[STEP0 PIXMASK ") + label + " hy=" + std::to_string(hy) + "]:";
						for (int hx = 84; hx <= 122 && hx < pmW; hx += 2)
						{
							const float v = pmRaw[static_cast<size_t>(hy) * pmW + hx] / 65535.0f;
							char buf[32];
							snprintf(buf, sizeof(buf), " %d:%.2f", hx * 2, v);
							line += buf;
						}
						line += "\n";
						Logger::WriteMessage(line.c_str());
					};
					dumpMaskRow("TOP", 32);
					dumpMaskRow("MID", 90);
				}
			}

			const BarMetrics rm = measureBar(warped.rendered);
			const BarMetrics sm = measureBar(warped.source);
			char summary[512];
			snprintf(summary, sizeof(summary),
				"[STEP0 METRICS] Rendered: L=%.2f(dev=%.2f,jump=%.2f,bulge=%.2f) R=%.2f(dev=%.2f,jump=%.2f,bulge=%.2f) slivers=%d(run=%d) | "
				"Source: L=%.2f(dev=%.2f,jump=%.2f,bulge=%.2f) R=%.2f(dev=%.2f,jump=%.2f,bulge=%.2f) slivers=%d(run=%d)\n",
				rm.meanLeft, rm.maxLeftDev, rm.maxLeftJump, rm.midBulgeLeft,
				rm.meanRight, rm.maxRightDev, rm.maxRightJump, rm.midBulgeRight, rm.sliverPixels, rm.maxSliverRun,
				sm.meanLeft, sm.maxLeftDev, sm.maxLeftJump, sm.midBulgeLeft,
				sm.meanRight, sm.maxRightDev, sm.maxRightJump, sm.midBulgeRight, sm.sliverPixels, sm.maxSliverRun);
			Logger::WriteMessage(summary);

			// Synthetic negative controls proving the detector catches deflection, mid-band bulge, and detached slivers.
			{
				std::vector<float> cleanRef(static_cast<size_t>(W) * H);
				const DejudderFrame expected = buildCompactPanBar(edgeX0 + 0.5 * dx);
				for (size_t i = 0; i < cleanRef.size(); ++i) cleanRef[i] = static_cast<float>(expected.luma[i]);
				const BarMetrics cm = measureBar(cleanRef);
				Assert::IsTrue(cm.maxLeftDev <= 0.25 && cm.maxRightDev <= 0.25 && cm.sliverPixels == 0,
					L"Clean reference bar must pass straightness & zero-sliver detector");

				// Inject a 2 px mid-band bulge + 1x6 detached sliver -> detector MUST flag it.
				std::vector<float> bad = cleanRef;
				for (int y = cleanY0 + 8; y < cleanY1 - 8; ++y)
					for (int x = static_cast<int>(edgeX0 + 0.5 * dx) - 3; x < static_cast<int>(edgeX0 + 0.5 * dx) + 2; ++x)
						bad[static_cast<size_t>(y) * W + x] = static_cast<float>(840 << 6);
				for (int y = 60; y < 66; ++y)
					bad[static_cast<size_t>(y) * W + static_cast<int>(edgeX0 + 0.5 * dx + barW) + 10] = static_cast<float>(840 << 6);
				const BarMetrics bm = measureBar(bad);
				Assert::IsTrue(bm.midBulgeLeft >= 1.5 && bm.maxSliverRun >= 6,
					L"Negative control: detector must catch synthetic mid-band bulge and detached white sliver");
			}

			// Geometry-derived straightness, mid-band bulge, zero-sliver, and Rendered-vs-Source parity assertions.
			Assert::IsTrue(rm.validRows >= H - 40 && sm.validRows >= H - 40, L"Bar must remain intact across all active rows");
			Assert::IsTrue(rm.maxLeftDev <= 0.75 && rm.maxRightDev <= 0.75,
				ExtendedRangeGpuProbe::ToWide(std::string("RenderedWarp bar edge deflection exceeds 0.75 px: ") + summary).c_str());
			Assert::IsTrue(rm.midBulgeLeft <= 0.50 && rm.midBulgeRight <= 0.50,
				ExtendedRangeGpuProbe::ToWide(std::string("RenderedWarp mid-band bulge exceeds 0.50 px: ") + summary).c_str());
			Assert::IsTrue(rm.maxLeftJump <= 1.00 && rm.maxRightJump <= 1.00,
				ExtendedRangeGpuProbe::ToWide(std::string("RenderedWarp inter-row edge jump exceeds 1.00 px: ") + summary).c_str());
			Assert::IsTrue(rm.maxSliverRun < 3 && rm.sliverPixels < 2,
				ExtendedRangeGpuProbe::ToWide(std::string("RenderedWarp produced detached white sliver: ") + summary).c_str());
			Assert::IsTrue(sm.maxLeftDev <= 0.75 && sm.maxRightDev <= 0.75 &&
				sm.midBulgeLeft <= 0.50 && sm.midBulgeRight <= 0.50 &&
				sm.maxSliverRun < 3 && sm.sliverPixels < 2,
				ExtendedRangeGpuProbe::ToWide(std::string("MotionWarp source bar deflection/sliver detected: ") + summary).c_str());
			Assert::IsTrue(std::fabs(rm.meanLeft - sm.meanLeft) <= 0.50 && std::fabs(rm.meanRight - sm.meanRight) <= 0.50,
				ExtendedRangeGpuProbe::ToWide(std::string("RenderedWarp vs MotionWarp parity exceeded 0.50 px: ") + summary).c_str());
			Assert::IsTrue(std::fabs(rm.meanLeft - (edgeX0 + 0.5 * dx)) <= 1.0 &&
				std::fabs(rm.meanRight - (edgeX0 + barW + 0.5 * dx)) <= 1.0,
				ExtendedRangeGpuProbe::ToWide(std::string("Warped bar must land at exact midpoint shift: ") + summary).c_str());

			logGuard.Stop();
			AssertCleanLibplaceboLog(log);
		}

		// Exact 1280x720 LiveDj-05-Extra reproduction using full MatcherSettingsFromProfile production defaults.
		BEGIN_TEST_METHOD_ATTRIBUTE(LivePanBar720p_ProductionSettings_StraightEdgeNoBulgeNoSliver)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LivePanBar720p_ProductionSettings_StraightEdgeNoBulgeNoSliver)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			DejudderHookTestDetail::ScopedLogCapture logGuard(fixture, log);

			const int W = 1280, H = 720;
			const double edgeX0 = 394.0;
			const double dx = 32.0;
			const double barW = 160.0;
			const int cleanY0 = (H * 860) / 2160;
			const int cleanY1 = (H * 1300) / 2160;

			auto smoothEdge = [](double x, double center, double lo, double hi) -> double {
				const double t = (std::max)(0.0, (std::min)(1.0, (x - center + 1.5) / 3.0));
				const double s = t * t * (3.0 - 2.0 * t);
				return lo + (hi - lo) * s;
			};

			auto build720PanBar = [&](double edgeX, int markerSlot) -> DejudderFrame {
				const int markerX0 = 16 + markerSlot * 24;
				const int markerX1 = markerX0 + 16;
				auto luma = [&](int x, int y) -> uint16_t {
					const bool inMarker = (y >= 4 && y < 12);
					const bool clean = (y >= cleanY0 && y < cleanY1);
					const int bgBase = (clean || y < 20) ? 220 : (220 + ((y / 32) % 4) * 16);
					double yVal = static_cast<double>(bgBase);
					if (y < 20)
					{
						if (inMarker && x >= markerX0 && x < markerX1)
							yVal = 840.0;
					}
					else
					{
						const double shifted = static_cast<double>(x) - edgeX;
						yVal = clean ? static_cast<double>(bgBase)
							: (static_cast<double>(bgBase) + 32.0 * std::sin(shifted * 0.025));
						if (shifted >= -2.0 && shifted <= barW + 2.0)
						{
							const double lead = smoothEdge(shifted, 0.0, 0.0, 1.0);
							const double trail = smoothEdge(shifted, barW, 1.0, 0.0);
							const double mask = (std::min)(lead, trail);
							yVal = yVal * (1.0 - mask) + 840.0 * mask;
						}
					}
					const int code10 = (std::max)(64, (std::min)(940, static_cast<int>(std::llround(yVal))));
					return static_cast<uint16_t>(code10 << 6);
				};
				auto chroma = [](int, int, int) -> uint16_t { return 32768u; };
				return MakeDejudderFrame(W, H, luma, chroma);
			};

			const DejudderFrame a = build720PanBar(edgeX0, 10);
			const DejudderFrame b = build720PanBar(edgeX0 + dx, 11);
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);

			VpvRenderer::Fields prof{};
			prof.dejudderStrength = 0.5;
			prof.dejudderStrengthEven = 0.5;
			prof.opticalFlow = false;
			Dejudder::Settings settings = MatcherSettingsFromProfile::MatcherSettings(prof, Dejudder::Settings{});
			settings.sourceHz = 24.0;
			settings.hostReadable = true;

			Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
			Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes) && warp.Estimate(planesA.planes, planesB.planes),
				ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());

			const DejudderField gv = DownloadField(gpu, warp, warp.GlobalVector());
			if (!gv.texels.empty())
			{
				char gbuf[128];
				snprintf(gbuf, sizeof(gbuf), "[720P GV] vx=%.2f vy=%.2f ambig=%.3f valid=%.1f (srcPx=%.1f,%.1f)\n",
					gv.texels[0], gv.texels[1], gv.texels[2], gv.texels[3], gv.texels[0] * 8.0f, gv.texels[1] * 8.0f);
				Logger::WriteMessage(gbuf);
			}
			const DejudderField field = DownloadField(gpu, warp);
			for (int by : { 3, 12, 22, 32, 42 })
			{
				if (by >= field.blocksY) continue;
				std::string line = "[720P FIELD by=" + std::to_string(by) + "]:";
				for (int bx = 22; bx <= 38 && bx < field.blocksX; ++bx)
				{
					char buf[64];
					snprintf(buf, sizeof(buf), " b%d=(%.1f,%.1f,z=%.0f)", bx, field.vx(bx, by), field.vy(bx, by),
						field.trusted(bx, by) ? 1.0f : 0.0f);
					line += buf;
				}
				line += "\n";
				Logger::WriteMessage(line.c_str());
			}

			const BothPaths warped = WarpBothPaths(fixture, warp, a, planesA.planes, 0.25f);
			const double thresh = 530.0 * 64.0;
			double minL = 1e9, maxL = -1e9, minR = 1e9, maxR = -1e9;
			for (int y = 32; y < H - 32; ++y)
			{
				int xL = -1, xR = -1;
				for (int x = 350; x < 620; ++x)
				{
					const bool hi = warped.rendered[static_cast<size_t>(y) * W + x] >= thresh;
					if (hi && xL < 0) xL = x;
					if (hi) xR = x;
				}
				if (xL > 350 && xR < 619)
				{
					minL = (std::min)(minL, static_cast<double>(xL));
					maxL = (std::max)(maxL, static_cast<double>(xL));
					minR = (std::min)(minR, static_cast<double>(xR));
					maxR = (std::max)(maxR, static_cast<double>(xR));
				}
			}
			char mbuf[256];
			snprintf(mbuf, sizeof(mbuf), "[720P METRICS shift=0.25] L=[%.1f..%.1f] (span=%.1f) R=[%.1f..%.1f] (span=%.1f) expectedL=%.1f expectedR=%.1f\n",
				minL, maxL, maxL - minL, minR, maxR, maxR - minR, edgeX0 + 0.25 * dx, edgeX0 + barW + 0.25 * dx);
			Logger::WriteMessage(mbuf);
			Assert::IsTrue((maxL - minL) <= 2.0 && (maxR - minR) <= 2.0,
				ExtendedRangeGpuProbe::ToWide(std::string("720p production-settings bar edge bent/stepped: ") + mbuf).c_str());
			Assert::IsTrue(std::fabs(0.5 * (minL + maxL) - (edgeX0 + 0.25 * dx)) <= 1.5,
				ExtendedRangeGpuProbe::ToWide(std::string("720p bar failed to shift by 0.25*dx: ") + mbuf).c_str());

			// NVOF-seeded subcase: Turing/Ampere NVOF outputs (0, 0) inside flat white bar interior and flat grey
			// middle band while outputting (+16, 0) half-res on the textured top/bottom bands. REFINE_BODY must
			// resolve those 0D aperture-ambiguous flat blocks to the confident global pan (+32, 0) instead of
			// letting (0, 0) poison RenderedWarp / FrameInterpolator.
			{
				auto flow = SyntheticAheadFlow(W, H, static_cast<int>(dx / 2.0), 10, 0, 0, 0, 0, 0);
				for (int cy = 0; cy < flow->gridH; ++cy)
				{
					const int fy = cy * 8 + 4;
					const bool inCleanBand = (fy >= cleanY0 && fy < cleanY1);
					for (int cx = 0; cx < flow->gridW; ++cx)
					{
						const int fx = cx * 8 + 4;
						const bool inBarInterior = (fx >= static_cast<int>(edgeX0) + 16 && fx < static_cast<int>(edgeX0 + barW) - 16);
						if (inCleanBand || inBarInterior)
						{
							const size_t idx = (static_cast<size_t>(cy) * flow->gridW + cx) * 2u;
							flow->forward[idx] = 0;
							flow->forward[idx + 1] = 0;
							flow->backward[idx] = 0;
							flow->backward[idx + 1] = 0;
						}
					}
				}
				MotionAhead::FlowGlobal(flow->forward, flow->forwardCost, flow->gridW, flow->gridH, flow->global[0], flow->second[0]);
				MotionAhead::FlowGlobal(flow->backward, flow->backwardCost, flow->gridW, flow->gridH, flow->global[1], flow->second[1]);
				MotionAhead::FlowExtras(*flow);

				VpvRenderer::Fields ofProf = prof;
				ofProf.opticalFlow = true;
				ofProf.opticalFlowGlobal = true;
				Dejudder::Settings ofSettings = MatcherSettingsFromProfile::MatcherSettings(ofProf, Dejudder::Settings{});
				ofSettings.sourceHz = 24.0;
				ofSettings.hostReadable = true;
				Dejudder::MotionWarp ofWarp(fixture.Log(), gpu, ofSettings);
				ofWarp.SetExternalFlow(flow);
				Assert::IsTrue(ofWarp.Estimate(planesA.planes, planesB.planes) && ofWarp.Estimate(planesA.planes, planesB.planes),
					ExtendedRangeGpuProbe::ToWide(ofWarp.LastError()).c_str());

				const BothPaths ofWarped = WarpBothPaths(fixture, ofWarp, a, planesA.planes, 0.25f);
				double ofMinL = 1e9, ofMaxL = -1e9, ofMinR = 1e9, ofMaxR = -1e9;
				for (int y = 32; y < H - 32; ++y)
				{
					int xL = -1, xR = -1;
					for (int x = 350; x < 620; ++x)
					{
						const bool hi = ofWarped.rendered[static_cast<size_t>(y) * W + x] >= thresh;
						if (hi && xL < 0) xL = x;
						if (hi) xR = x;
					}
					if (xL > 350 && xR < 619)
					{
						ofMinL = (std::min)(ofMinL, static_cast<double>(xL));
						ofMaxL = (std::max)(ofMaxL, static_cast<double>(xL));
						ofMinR = (std::min)(ofMinR, static_cast<double>(xR));
						ofMaxR = (std::max)(ofMaxR, static_cast<double>(xR));
					}
				}
				char ofBuf[256];
				snprintf(ofBuf, sizeof(ofBuf), "[720P NVOF-FLAT-ZERO shift=0.25] L=[%.1f..%.1f] (span=%.1f) R=[%.1f..%.1f] (span=%.1f)\n",
					ofMinL, ofMaxL, ofMaxL - ofMinL, ofMinR, ofMaxR, ofMaxR - ofMinR);
				Logger::WriteMessage(ofBuf);
				Assert::IsTrue((ofMaxL - ofMinL) <= 2.0 && (ofMaxR - ofMinR) <= 2.0,
					ExtendedRangeGpuProbe::ToWide(std::string("NVOF flat-zero bar bent/stepped: ") + ofBuf).c_str());
				Assert::IsTrue(std::fabs(0.5 * (ofMinL + ofMaxL) - (edgeX0 + 0.25 * dx)) <= 1.5,
					ExtendedRangeGpuProbe::ToWide(std::string("NVOF flat-zero bar failed to shift: ") + ofBuf).c_str());
			}

			logGuard.Stop();
			AssertCleanLibplaceboLog(log);
		}

		// Motion aperture sibling sweep regressions (M1 seam gvDom rescue + static-subtitle negative control,
		// M3 VERIFY_BODY moving-edge next to still neighbor, M4 OF_TO_SEARCH_BODY divergent-cell tie-break).
		BEGIN_TEST_METHOD_ATTRIBUTE(MotionApertureSweep_RefineSeamRescueVerifyAndSplitCellGuard)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MotionApertureSweep_RefineSeamRescueVerifyAndSplitCellGuard)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			DejudderHookTestDetail::ScopedLogCapture logGuard(fixture, log);

			// Subtest A (M1): Panning textured/flat seam with flat-zero NVOF neighbors + static textured overlay negative control.
			{
				const int W = 512, H = 256;
				const int dx = 16;
				const int cleanY0 = 112, cleanY1 = 176;
				// End static overlay 4 px inside bx=26 (subX1=428) so bx=27's 12x12 half-res matching apron [428..450]
				// stays purely on moving background while its left neighbor bx=26 is a trusted still (0,0) block.
				const int subX0 = 336, subX1 = 428, subY0 = 32, subY1 = 96;

				auto makeFrame = [&](int shiftX) -> DejudderFrame {
					auto luma = [&](int x, int y) -> uint16_t {
						if (x >= subX0 && x < subX1 && y >= subY0 && y < subY1)
						{
							const bool chk = (((x - subX0) / 4 + (y - subY0) / 4) & 1) != 0;
							return static_cast<uint16_t>((chk ? 860 : 120) << 6);
						}
						if (y >= cleanY0 && y < cleanY1)
							return static_cast<uint16_t>(220 << 6);
						const int sx = x - shiftX;
						const double v = 420.0 + 180.0 * std::sin(sx * 0.14) * std::cos(y * 0.17) + 60.0 * std::sin(sx * 0.31 + y * 0.23);
						const int c10 = (std::max)(64, (std::min)(940, static_cast<int>(std::llround(v))));
						return static_cast<uint16_t>(c10 << 6);
					};
					return MakeDejudderFrame(W, H, luma, [](int, int, int) -> uint16_t { return 32768u; });
				};

				DejudderGpuPlanes pa, pb;
				UploadDejudderFrame(gpu, makeFrame(0), pa);
				UploadDejudderFrame(gpu, makeFrame(dx), pb);

				auto flow = SyntheticAheadFlow(W, H, dx / 2, 10, 0, 0, 0, 0, 0);
				for (int cy = 0; cy < flow->gridH; ++cy)
				{
					const int fy = cy * 8 + 4;
					for (int cx = 0; cx < flow->gridW; ++cx)
					{
						const int fx = cx * 8 + 4;
						const bool inClean = (fy >= cleanY0 - 8 && fy < cleanY1);
						const bool inSub = (fx >= subX0 && fx < subX1 && fy >= subY0 && fy < subY1);
						if (inClean || inSub)
						{
							const size_t idx = (static_cast<size_t>(cy) * flow->gridW + cx) * 2u;
							flow->forward[idx] = 0;
							flow->forward[idx + 1] = 0;
							flow->backward[idx] = 0;
							flow->backward[idx + 1] = 0;
						}
					}
				}
				MotionAhead::FlowGlobal(flow->forward, flow->forwardCost, flow->gridW, flow->gridH, flow->global[0], flow->second[0]);
				MotionAhead::FlowGlobal(flow->backward, flow->backwardCost, flow->gridW, flow->gridH, flow->global[1], flow->second[1]);
				MotionAhead::FlowExtras(*flow);

				VpvRenderer::Fields prof{};
				prof.dejudderStrength = 0.5;
				prof.dejudderStrengthEven = 0.5;
				prof.opticalFlow = true;
				prof.opticalFlowGlobal = true;
				Dejudder::Settings st = MatcherSettingsFromProfile::MatcherSettings(prof, Dejudder::Settings{});
				st.sourceHz = 24.0;
				st.hostReadable = true;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, st);
				warp.SetExternalFlow(flow);
				Assert::IsTrue(warp.Estimate(pa.planes, pb.planes) && warp.Estimate(pa.planes, pb.planes),
					ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());

				const DejudderField f = DownloadField(gpu, warp);
				// Seam row at cleanY0 (by = 112 / 16 - 1 = 6): textured half-block bordering flat-zero NVOF neighbors must resolve to (+16, 0).
				int seamRescued = 0;
				for (int bx = 4; bx <= 16; ++bx)
				{
					if (std::fabs(f.vx(bx, 6) - static_cast<float>(dx)) <= 1.5f && std::fabs(f.vy(bx, 6)) <= 1.5f)
						++seamRescued;
				}
				Assert::IsTrue(seamRescued >= 10,
					(L"M1 seam rescue: textured-to-flat seam blocks must resolve to confident global pan (+16,0), rescued=" +
						std::to_wstring(seamRescued)).c_str());

				// Negative control: static textured subtitle interior MUST stay locked at (0, 0), never dragged by gvDom.
				for (int by = 3; by <= 4; ++by)
					for (int bx = 22; bx <= 25; ++bx)
					{
						Assert::IsTrue(std::fabs(f.vx(bx, by)) <= 1.0f && std::fabs(f.vy(bx, by)) <= 1.0f,
							(L"M1 negative control: static textured overlay must remain locked at (0,0), got (" +
								std::to_wstring(f.vx(bx, by)) + L"," + std::to_wstring(f.vy(bx, by)) + L")").c_str());
					}

				// Subtest B (M3): Moving textured blocks immediately right of the static overlay (subX1 = 432 -> bx=27,
				// non-occluded during rightward +16 pan and bordering trusted still block bx=26) must stay trusted in VERIFY_BODY.
				int adjMovingTrusted = 0;
				for (int by = 2; by <= 5; ++by)
				{
					const int bx = 27;
					if (f.trusted(bx, by) && std::fabs(f.vx(bx, by) - static_cast<float>(dx)) <= 2.0f)
						++adjMovingTrusted;
				}
				Assert::IsTrue(adjMovingTrusted >= 3,
					(L"M3 verify: moving blocks bordering static overlay must stay trusted, got " +
						std::to_wstring(adjMovingTrusted)).c_str());
			}

			// Subtest C (M4): Divergent 2x2 optical-flow cell [(0,0),(0,0),(14,0),(14,0)] over flat tie region must NOT emit phantom midpoint (7,0).
			{
				const int W = 256, H = 128;
				const DejudderFrame flat = MakeDejudderFrame(W, H,
					[](int, int) -> uint16_t { return static_cast<uint16_t>(300 << 6); },
					[](int, int, int) -> uint16_t { return 32768u; });
				DejudderGpuPlanes pa, pb;
				UploadDejudderFrame(gpu, flat, pa);
				UploadDejudderFrame(gpu, flat, pb);

				auto flow = SyntheticAheadFlow(W, H, 0, 10, 0, 0, 0, 0, 0);
				for (int cy = 0; cy < flow->gridH; ++cy)
					for (int cx = 0; cx < flow->gridW; ++cx)
					{
						// Top row of each 2x2 block = (0,0), bottom row = (+14 half-res px = +28 src px) -> midpoint = (7,0).
						const int16_t vxQ5 = ((cy & 1) == 1) ? static_cast<int16_t>(14 * 32) : static_cast<int16_t>(0);
						const size_t idx = (static_cast<size_t>(cy) * flow->gridW + cx) * 2u;
						flow->forward[idx] = vxQ5;
						flow->forward[idx + 1] = 0;
						flow->backward[idx] = static_cast<int16_t>(-vxQ5);
						flow->backward[idx + 1] = 0;
					}
				std::memset(flow->global, 0, sizeof(flow->global));
				MotionAhead::FlowExtras(*flow);

				VpvRenderer::Fields prof{};
				prof.dejudderStrength = 0.5;
				prof.dejudderStrengthEven = 0.5;
				prof.opticalFlow = true;
				prof.opticalFlowGlobal = false;
				Dejudder::Settings st = MatcherSettingsFromProfile::MatcherSettings(prof, Dejudder::Settings{});
				st.sourceHz = 24.0;
				st.hostReadable = true;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, st);
				warp.SetExternalFlow(flow);
				Assert::IsTrue(warp.Estimate(pa.planes, pb.planes) && warp.Estimate(pa.planes, pb.planes),
					ExtendedRangeGpuProbe::ToWide(warp.LastError()).c_str());

				const DejudderField f = DownloadField(gpu, warp);
				for (int by = 2; by < f.blocksY - 2; ++by)
					for (int bx = 2; bx < f.blocksX - 2; ++bx)
					{
						const float vx = f.vx(bx, by);
						Assert::IsTrue(std::fabs(vx - 14.0f) > 2.0f,
							(L"M4 split-cell tie-break: must NOT emit phantom midpoint (14 src px / 7 half-res), got vx=" +
								std::to_wstring(vx)).c_str());
						Assert::IsTrue(std::fabs(vx) <= 1.0f,
							(L"M4 split-cell tie-break: smallest-norm actual cell (0,0) must win exact flat tie, got vx=" +
								std::to_wstring(vx)).c_str());
					}
			}

			logGuard.Stop();
			AssertCleanLibplaceboLog(log);
		}

	private:
		static pl_rect2df TrackHoldRect(const FastObjects::FastObjectTrack& trk, int w, int h)
		{
			const FastObjects::Capsule& cap = trk.disocclusionCapsule;
			const float pad = (std::max)(trk.radiusPx, cap.radiusPx) + 4.0f;
			pl_rect2df hr;
			hr.x0 = (std::max)(0.0f, (std::min)(trk.cx, (std::min)(cap.x0, cap.x1)) - pad);
			hr.y0 = (std::max)(0.0f, (std::min)(trk.cy, (std::min)(cap.y0, cap.y1)) - pad);
			hr.x1 = (std::min)(static_cast<float>(w), (std::max)(trk.cx, (std::max)(cap.x0, cap.x1)) + pad);
			hr.y1 = (std::min)(static_cast<float>(h), (std::max)(trk.cy, (std::max)(cap.y0, cap.y1)) + pad);
			return hr;
		}

		static std::vector<float> DownloadTex(pl_gpu gpu, pl_tex t)
		{
			Assert::IsNotNull(t);
			pl_gpu_finish(gpu);
			const size_t texels = static_cast<size_t>(t->params.w) * t->params.h;
			std::vector<float> out(texels * 4u, 0.0f);
			pl_tex_transfer_params d{};
			d.tex = t;
			if (t->params.format->component_depth[0] == 32)
			{
				d.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
			}
			else
			{
				std::vector<uint16_t> halfs(texels * 4u);
				d.ptr = halfs.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				for (size_t i = 0; i < halfs.size(); ++i)
					out[i] = HalfBits(halfs[i]);
			}
			return out;
		}
	};
}
