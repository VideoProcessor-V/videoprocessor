// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>

// Camera consumers, lane A (T4, T5): the adaptive-downscale grain map with the camera-compensated previous position, run through
// the module's real Measure hook on the GPU. The inputs are synthetic (a block grid of grain energy that pans one block per frame,
// a measured field that says "no motion" and a P8 label grid that says "Camera, one block per frame") so the expected map is known:
// compensated, the map follows the content; uncompensated (today's), it smears behind it. Camera off / absent / not-Camera labels /
// a wrong grid are compared byte for byte with today's map.
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>

#include <cstring>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		constexpr int kW = 256, kH = 128;       // source: 16 x 8 blocks of 16 px
		constexpr int kBw = 16, kBh = 8;

		pl_tex MakeRgba32f(pl_gpu gpu, const std::vector<float>& data)
		{
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(fmt, L"no rgba32f format");
			pl_tex_params params{};
			params.w = kBw;
			params.h = kBh;
			params.format = fmt;
			params.sampleable = true;
			params.initial_data = data.data();
			pl_tex tex = pl_tex_create(gpu, &params);
			Assert::IsNotNull(tex, L"cannot create the texture");
			return tex;
		}

		struct Rig
		{
			TargetLutGpuFixture fixture;
			pl_gpu gpu = nullptr;
			const pl_hook* ssim = nullptr;
			pl_tex source = nullptr, field = nullptr, error = nullptr, trust = nullptr, labels = nullptr, notCameraLabels = nullptr;
			pl_fmt dstFmt = nullptr;

			~Rig()
			{
				// the fixture (declared first) is still alive here
				if (gpu)
				{
					pl_tex_destroy(gpu, &source);
					pl_tex_destroy(gpu, &field);
					pl_tex_destroy(gpu, &error);
					pl_tex_destroy(gpu, &trust);
					pl_tex_destroy(gpu, &labels);
					pl_tex_destroy(gpu, &notCameraLabels);
					if (ssim)
						pl_mpv_user_shader_destroy(&ssim);
				}
			}

			void Start()
			{
				Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
				gpu = fixture.Gpu();
				const std::string text = LoadBundledShader("SSimDownscaler.glsl");
				ssim = pl_mpv_user_shader_parse(gpu, text.data(), text.size());
				Assert::IsNotNull(ssim);
				pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
				dstFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				Assert::IsTrue(srcFmt && dstFmt);
				std::vector<uint16_t> px(static_cast<size_t>(kW) * kH * 4, 32768);
				for (size_t i = 3; i < px.size(); i += 4) px[i] = 65535;
				pl_tex_params tp{};
				tp.w = kW; tp.h = kH; tp.format = srcFmt; tp.sampleable = true; tp.initial_data = px.data();
				source = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(source);
				// The measured field: every block trusted, no motion (the camera pans, the measurement misses it).
				std::vector<float> f;
				for (int i = 0; i < kBw * kBh; ++i) { f.push_back(0.0f); f.push_back(0.0f); f.push_back(1.0f); f.push_back(0.0f); }
				field = MakeRgba32f(gpu, f);
				trust = pl_tex_create(gpu, [&] {
					static const float t[4] = { 1.0f, 1.0f, 0.0f, 0.0f };
					pl_tex_params p{};
					p.w = 1; p.h = 1; p.format = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
					p.sampleable = true; p.initial_data = t;
					return p;
				}());
				Assert::IsNotNull(trust);
				// P8: every block Camera, model = one block (16 px) to the right per frame.
				std::vector<float> l, n;
				for (int i = 0; i < kBw * kBh; ++i)
				{
					l.push_back(16.0f); l.push_back(0.0f); l.push_back(0.0f); l.push_back(1.0f);
					n.push_back(16.0f); n.push_back(0.0f); n.push_back(0.0f); n.push_back(3.0f);   // Hold: not a Camera label
				}
				labels = MakeRgba32f(gpu, l);
				notCameraLabels = MakeRgba32f(gpu, n);
			}

			// Grain energy per block: texture (energy 0, target 1) in block column `band`, strong noise elsewhere (target = the floor).
			void SetBand(int band)
			{
				std::vector<float> e;
				for (int by = 0; by < kBh; ++by)
					for (int bx = 0; bx < kBw; ++bx)
					{
						e.push_back(bx == band ? 0.0f : 1.0e6f);
						e.push_back(0.0f); e.push_back(0.0f); e.push_back(0.0f);
					}
				error = MakeRgba32f(gpu, e);
			}

			// One render of source frame `sequence` through the module's hooks, the band at block column `band`.
			void Frame(AdaptiveDownscale::Module& module, const AdaptiveDownscale::Settings& st, uint64_t sequence, int band,
				const AdaptiveDownscale::CameraGrain* camera)
			{
				pl_tex previousError = error;   // freed once the module no longer holds it (after the new field is set)
				error = nullptr;
				SetBand(band);
				module.SetFrame(st, sequence, 1.0f / 24.0f);
				module.ClearGrainField();
				AdaptiveDownscale::GrainField gf;
				gf.error = error;
				gf.field = field;
				gf.frameTrust = trust;
				gf.minTrustedShare = 0.25f;
				gf.sourceCrop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };
				module.SetGrainField(gf);
				pl_tex_destroy(gpu, &previousError);
				if (camera)
					module.SetCameraGrain(*camera);
				pl_tex_params tp{};
				tp.w = kW / 2; tp.h = kH / 2; tp.format = dstFmt; tp.renderable = true; tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(target);
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(source);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.downscaler = &pl_filter_mitchell;
				const pl_hook* hooks[3] = { module.Measure(), ssim, module.Blend() };
				params.hooks = hooks;
				params.num_hooks = 3;
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params), L"the render failed");
				pl_gpu_finish(gpu);
				pl_tex_destroy(gpu, &target);
				Assert::IsTrue(module.Failures() == 0, L"a pass of the module failed");
			}

			std::vector<float> Map(const AdaptiveDownscale::Module& module)
			{
				pl_tex map = module.GrainMap();
				Assert::IsNotNull(map, L"no grain map");
				Assert::AreEqual(kBw, map->params.w);
				Assert::AreEqual(kBh, map->params.h);
				std::vector<float> t(static_cast<size_t>(kBw) * kBh * 4);
				pl_tex_transfer_params d{};
				d.tex = map;
				d.ptr = t.data();
				pl_gpu_finish(gpu);
				Assert::IsTrue(pl_tex_download(gpu, &d), L"the map is not readable");
				return t;
			}

			AdaptiveDownscale::CameraGrain Camera(pl_tex l, bool wanted = true, int gridW = kBw, int gridH = kBh) const
			{
				AdaptiveDownscale::CameraGrain c;
				c.wanted = wanted;
				c.labels = l;
				c.gridW = gridW;
				c.gridH = gridH;
				c.weight = 1.0f;
				c.prefer = 0;
				c.absThr = 0.5f;
				c.relThr = 0.0625f;
				return c;
			}
		};

		AdaptiveDownscale::Settings MapSettings()
		{
			AdaptiveDownscale::Settings st;
			st.grainSmoothMs = 0.0f;
			st.grainMapSmoothMs = 100.0f;   // a one-pole step well below 1 per frame, so a smear is visible
			st.grainFloor = 0.4f;
			st.shadowBias = 0.0f;
			return st;
		}

		float At(const std::vector<float>& map, int bx, int by) { return map[(static_cast<size_t>(by) * kBw + bx) * 4]; }

		void AssertSameMap(const std::vector<float>& a, const std::vector<float>& b, const wchar_t* what)
		{
			Assert::AreEqual(a.size(), b.size());
			Assert::IsTrue(std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0, what);
		}

		// Two frames: the band at column 4, then at column 5 (one block of pan).
		struct TwoFrames
		{
			std::vector<float> map;
			AdaptiveDownscale::CameraGrainState state = AdaptiveDownscale::CameraGrainState::Off;
			unsigned long long frames = 0, late = 0;
			unsigned int stamp = 0;
		};

		TwoFrames Run(Rig& rig, const AdaptiveDownscale::CameraGrain* camera, bool setBeforeFirst = true)
		{
			AdaptiveDownscale::Module module;
			module.hostReadableMap = true;
			const AdaptiveDownscale::Settings st = MapSettings();
			rig.Frame(module, st, 1, 4, setBeforeFirst ? camera : nullptr);
			rig.Frame(module, st, 2, 5, camera);
			TwoFrames r;
			r.map = rig.Map(module);
			r.state = module.LastCameraGrainState();
			r.frames = module.CameraGrainFrames();
			r.late = module.CameraGrainLateFrames();
			r.stamp = module.MapVariantStamp();
			return r;
		}
	}

	TEST_CLASS(AdaptiveDownscaleCameraGpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(PanCompensationFollowsTheContentWhereTodaysMapSmears)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PanCompensationFollowsTheContentWhereTodaysMapSmears)
		{
			Rig rig;
			rig.Start();
			const AdaptiveDownscale::CameraGrain cam = rig.Camera(rig.labels);
			const TwoFrames today = Run(rig, nullptr);
			const TwoFrames comp = Run(rig, &cam);
			Assert::IsTrue(comp.state == AdaptiveDownscale::CameraGrainState::Compensated);
			Assert::AreEqual(2ULL, comp.frames);
			Assert::AreEqual(0ULL, comp.late);
			Assert::IsTrue(today.state == AdaptiveDownscale::CameraGrainState::Off);
			Assert::AreEqual(0ULL, today.frames);
			// The textured band moved to column 5. Compensated, the previous position of block 5 is block 4 (value 1): the map stays
			// 1 on the band and at the floor behind it; today's map (previous = same block) is still near the floor on the band's
			// new leading block and still high on the block it left.
			for (int by = 0; by < kBh; ++by)
			{
				const float lead = At(comp.map, 5, by), leadToday = At(today.map, 5, by);
				const float trail = At(comp.map, 4, by), trailToday = At(today.map, 4, by);
				Assert::IsTrue(lead > 0.99f, L"compensated: the band's new block carries the previous block's 1");
				Assert::IsTrue(leadToday < 0.8f, L"today: the new block ramps up from the floor");
				Assert::IsTrue(lead - leadToday > 0.2f, L"the compensated map follows the content");
				Assert::IsTrue(trail < 0.45f, L"compensated: the block the band left is at the floor");
				Assert::IsTrue(trailToday > 0.7f, L"today: the block the band left is still high");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CameraOffIsByteIdenticalToTodaysMap)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraOffIsByteIdenticalToTodaysMap)
		{
			Rig rig;
			rig.Start();
			const AdaptiveDownscale::CameraGrain off = rig.Camera(rig.labels, false);   // labels present but the consumer is off
			const TwoFrames never = Run(rig, nullptr);
			const TwoFrames offRun = Run(rig, &off);
			AssertSameMap(never.map, offRun.map, L"camera_use_grain off: today's map");
			Assert::IsTrue(offRun.state == AdaptiveDownscale::CameraGrainState::Off);
			Assert::AreEqual(0ULL, offRun.frames);
			Assert::AreEqual(0ULL, offRun.late);
			Assert::AreEqual(never.stamp, offRun.stamp, L"the off variant is today's shader (same variant stamp)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AbsentLabelsRunTodaysMapAndCountLate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AbsentLabelsRunTodaysMapAndCountLate)
		{
			Rig rig;
			rig.Start();
			const AdaptiveDownscale::CameraGrain late = rig.Camera(nullptr);   // wanted, P8 absent or late
			const TwoFrames never = Run(rig, nullptr);
			const TwoFrames lateRun = Run(rig, &late);
			AssertSameMap(never.map, lateRun.map, L"P8 late: the uncompensated map is today's");
			Assert::IsTrue(lateRun.state == AdaptiveDownscale::CameraGrainState::Late);
			Assert::AreEqual(0ULL, lateRun.frames);
			Assert::AreEqual(2ULL, lateRun.late, L"both frames counted late (never silent)");
			Assert::AreEqual(never.stamp, lateRun.stamp);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AGridThatIsNotTheMapsOwnRunsTodaysMapAndCountsLate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AGridThatIsNotTheMapsOwnRunsTodaysMapAndCountsLate)
		{
			Rig rig;
			rig.Start();
			const AdaptiveDownscale::CameraGrain wrong = rig.Camera(rig.labels, true, kBw - 1, kBh);
			const TwoFrames never = Run(rig, nullptr);
			const TwoFrames wrongRun = Run(rig, &wrong);
			AssertSameMap(never.map, wrongRun.map, L"a grid mismatch: today's map");
			Assert::IsTrue(wrongRun.state == AdaptiveDownscale::CameraGrainState::Late);
			Assert::AreEqual(2ULL, wrongRun.late);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LabelsThatSayNotCameraKeepTodaysVectorBlockByBlock)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LabelsThatSayNotCameraKeepTodaysVectorBlockByBlock)
		{
			Rig rig;
			rig.Start();
			const AdaptiveDownscale::CameraGrain hold = rig.Camera(rig.notCameraLabels);
			const TwoFrames never = Run(rig, nullptr);
			const TwoFrames holdRun = Run(rig, &hold);
			Assert::IsTrue(holdRun.state == AdaptiveDownscale::CameraGrainState::Compensated, L"the camera variant ran");
			Assert::AreEqual(2ULL, holdRun.frames);
			AssertSameMap(never.map, holdRun.map, L"no block says Camera: every block keeps its measured vector, so today's map");
			Assert::IsTrue(never.stamp != holdRun.stamp, L"the variant is the camera one");
		}
	};
}
