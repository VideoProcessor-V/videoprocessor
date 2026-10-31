// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// The one-axis sharp branch (adaptive_upscale_one_axis, owner 2026-10-31; OneAxisSharp.h):
//  - AdaptiveScalingOneAxisSharpTests (CPU): the key, the de-blur filter (KernelInverse::
//    RegularisedInverse), the WENO weights, no overshoot, the unchanged axis bit-exact, grain safety,
//    a soft source recovered, determinism, and the stage's status never claiming a branch early.
//  - AdaptiveScalingOneAxisSharpHookTests (GpuWarp, WARP unless VP_TEST_GPU=hardware): the shaders
//    compile and match the CPU reference, the unchanged axis is bit-exact on the GPU, two-axis frames
//    ignore the key, the motion-adapted weight applies, and the status names the branch that ran.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleStage.h>
#include <VP-V/modules/scaling/output/OneAxisSharp.h>

#include <cmath>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		using OneAxisSharp::Branch;
		const Branch kSharpBranches[] = { Branch::SharpKernel, Branch::EdgeDirected };

		OneAxisSharp::Plane NoisePlane(int w, int h, unsigned seed, float mean = 0.5f, float sigma = 0.08f)
		{
			OneAxisSharp::Plane p;
			p.w = w;
			p.h = h;
			p.v.resize(static_cast<size_t>(w) * h);
			std::mt19937 rng(seed);
			std::normal_distribution<float> n(0.0f, sigma);
			for (float& v : p.v) v = (std::min)((std::max)(mean + n(rng), 0.0f), 1.0f);
			return p;
		}

		// Mean squared first difference along x (alongX) or y: the high-frequency energy on that axis.
		double AxisEnergy(const OneAxisSharp::Plane& p, bool alongX)
		{
			double sum = 0.0;
			long count = 0;
			for (int y = 0; y + (alongX ? 0 : 1) < p.h; ++y)
				for (int x = 0; x + (alongX ? 1 : 0) < p.w; ++x)
				{
					const double d = alongX ? p.At(x + 1, y) - p.At(x, y) : p.At(x, y + 1) - p.At(x, y);
					sum += d * d;
					++count;
				}
			return count ? sum / count : 0.0;
		}

		bool StatusHas(const std::vector<std::string>& lines, const char* part)
		{
			for (const std::string& l : lines)
				if (l.find(part) != std::string::npos) return true;
			return false;
		}

		struct SharpStageFixture
		{
			AdaptiveDownscale::Module module;
			AdaptiveDownscaleStage::Stage stage{ module };
			AdaptiveDownscale::Settings settings;
			double weight = 1.0;
			bool grainWanted = false;
			bool noSsim = false;
			AdaptiveDownscaleStage::Host host;
			SharpStageFixture()
			{
				host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
				host.bitrate = [](double& q) { q = 1.0; return false; };
				host.nlsMapping = []() { return NlsMaskMapping::Mapping(); };
				host.ssimInChain = []() { return true; };
				host.motion = []() { return AdaptiveDownscaleStage::MotionSource(); };
				host.publishStatus = []() {};
				host.isPrescaler = [](const pl_hook*) { return false; };
			}
			AdaptiveDownscaleStage::Frame Frame(float sw, float sh, float tw, float th)
			{
				AdaptiveDownscaleStage::Frame f;
				f.adaptive = &settings;
				f.adaptiveUpscale = true;
				f.sourceSequence = 5;
				f.nominalSourceRateHz = 24.0;
				f.sourceCrop = pl_rect2df{ 0.0f, 0.0f, sw, sh };
				f.targetCrop = pl_rect2df{ 0.0f, 0.0f, tw, th };
				return f;
			}
			void Run(const AdaptiveDownscaleStage::Frame& f, std::vector<const pl_hook*>& hooks)
			{
				stage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
			}
		};
	}

	TEST_CLASS(AdaptiveScalingOneAxisSharpTests)
	{
	public:
		TEST_METHOD(KeyParsesAndDefaultsToFaithful)
		{
			for (Branch b : { Branch::Faithful, Branch::SharpKernel, Branch::EdgeDirected })
			{
				Branch parsed = Branch::Faithful;
				Assert::IsTrue(OneAxisSharp::Parse(OneAxisSharp::Name(b), parsed));
				Assert::IsTrue(parsed == b, L"name round trip");
			}
			Branch keep = Branch::EdgeDirected;
			Assert::IsFalse(OneAxisSharp::Parse("sharp", keep));
			Assert::IsTrue(keep == Branch::EdgeDirected, L"an invalid value keeps the current one");
			AdaptiveDownscale::Settings a, b;
			Assert::IsTrue(a.oneAxisBranch == Branch::Faithful, L"default: faithful (today's form)");
			b.oneAxisBranch = Branch::SharpKernel;
			Assert::IsFalse(a == b, L"part of the settings' equality (settings changes are seen)");
		}

		TEST_METHOD(DeblurTapsAreTheRegularisedInverse)
		{
			const std::vector<float>& c = OneAxisSharp::DeblurTaps();
			Assert::AreEqual(size_t(2 * OneAxisSharp::kDeblurRadius + 1), c.size());
			double dc = 0.0, nyquist = 0.0, half = 0.0;
			for (int k = -OneAxisSharp::kDeblurRadius; k <= OneAxisSharp::kDeblurRadius; ++k)
			{
				const double v = c[static_cast<size_t>(k + OneAxisSharp::kDeblurRadius)];
				Assert::AreEqual(v, static_cast<double>(c[static_cast<size_t>(-k + OneAxisSharp::kDeblurRadius)]), 1e-7, L"symmetric");
				dc += v;
				nyquist += v * std::cos(3.14159265358979 * k);
				half += v * std::cos(3.14159265358979 * 0.5 * k);
			}
			Assert::AreEqual(1.0, dc, 1e-6, L"DC 1: flat areas unchanged");
			Assert::IsTrue(half > 1.3 && half < 1.5, L"about x1.4 at half the source Nyquist");
			Assert::IsTrue(nyquist > 1.9 && nyquist < 2.3, L"about x2.1 at Nyquist (bounded by the regularisation)");
			// The machinery itself: with a tiny lambda and a long filter the result inverts the blur.
			const std::vector<double> blur = { 1.0 / 6.0, 4.0 / 6.0, 1.0 / 6.0 };
			const std::vector<double> inv = KernelInverse::RegularisedInverse(blur, 1e-9, 24);
			for (int d = -6; d <= 6; ++d)
			{
				double acc = 0.0;
				for (int k = -1; k <= 1; ++k)
				{
					const int i = d - k + 24;
					if (i >= 0 && i < static_cast<int>(inv.size())) acc += blur[static_cast<size_t>(k + 1)] * inv[static_cast<size_t>(i)];
				}
				Assert::AreEqual(d == 0 ? 1.0 : 0.0, acc, 1e-4, L"blur * inverse = identity");
			}
		}

		TEST_METHOD(WenoLinearWeightsReproduceAQuintic)
		{
			const double c[6] = { 0.4, 0.03, -0.012, 0.004, -0.0006, 0.00003 };
			auto poly = [&](double x) { double v = 0.0, p = 1.0; for (double k : c) { v += k * p; p *= x; } return v; };
			for (float t : { 0.0f, 0.125f, 0.37f, 0.5f, 0.81f, 0.999f })
			{
				float f[6];
				for (int k = 0; k < 6; ++k) f[k] = static_cast<float>(poly(k - 2));
				Assert::AreEqual(poly(t), static_cast<double>(OneAxisSharp::Weno(f, t, true)), 2e-5, L"the linear weights are the quintic");
				// A straight line: every stencil exact, so the nonlinear form is exact too.
				for (int k = 0; k < 6; ++k) f[k] = 0.2f + 0.05f * (k - 2);
				Assert::AreEqual(0.2 + 0.05 * t, static_cast<double>(OneAxisSharp::Weno(f, t)), 1e-5);
			}
		}

		TEST_METHOD(SharpBranchesNeverOvershootTheLocalRange)
		{
			// A step and a three-sample line, upscaled 4:3 along x: the sharp branches stay inside the
			// levels present (no halo); the faithful branch without anti-ringing rings (the test means something).
			for (int shape = 0; shape < 2; ++shape)
			{
				OneAxisSharp::Plane p;
				p.w = 40;
				p.h = 1;
				p.v.assign(40, 0.2f);
				for (int x = 0; x < 40; ++x)
					if (shape == 0 ? x >= 20 : (x >= 19 && x < 22)) p.v[static_cast<size_t>(x)] = 0.8f;
				const int ow = 40 * 4 / 3;
				const float step = 40.0f / ow;
				const OneAxisSharp::Plane ringing = OneAxisSharp::Resample(p, true, 0.0f, step, 0.0f, 1.0f, ow, 1, Branch::Faithful, 0.0f);
				float rmin = 1.0f, rmax = 0.0f;
				for (float v : ringing.v) { rmin = (std::min)(rmin, v); rmax = (std::max)(rmax, v); }
				Assert::IsTrue(rmin < 0.19f && rmax > 0.81f, L"plain Lanczos rings here");
				for (Branch b : kSharpBranches)
				{
					const OneAxisSharp::Plane o = OneAxisSharp::Resample(p, true, 0.0f, step, 0.0f, 1.0f, ow, 1, b, 0.5f);
					for (float v : o.v)
						Assert::IsTrue(v >= 0.2f - 1e-6f && v <= 0.8f + 1e-6f, L"sharp branch outside the local range");
				}
			}
			// Random content: every sample inside the range of its four nearest source samples.
			const OneAxisSharp::Plane n = NoisePlane(64, 4, 7);
			const int ow = 85;
			const float step = 64.0f / ow;
			for (Branch b : kSharpBranches)
			{
				const OneAxisSharp::Plane o = OneAxisSharp::Resample(n, true, 0.0f, step, 0.0f, 1.0f, ow, 4, b, 0.5f);
				for (int y = 0; y < 4; ++y)
					for (int x = 0; x < ow; ++x)
					{
						const int j = static_cast<int>(std::floor(OneAxisSharp::Position(0.0f, step, x)));
						float lo = 1.0f, hi = 0.0f;
						for (int k = -1; k <= 2; ++k)
						{
							const float s = n.At((std::min)((std::max)(j + k, 0), 63), y);
							lo = (std::min)(lo, s);
							hi = (std::max)(hi, s);
						}
						const float v = o.At(x, y);
						Assert::IsTrue(v >= lo && v <= hi);
					}
			}
		}

		TEST_METHOD(UnchangedAxisIsBitExact)
		{
			// Each output line reads only its own source line: changing every other source line leaves
			// the output lines of the unchanged ones bit-identical (both axes, every branch).
			const OneAxisSharp::Plane a = NoisePlane(48, 32, 11);
			OneAxisSharp::Plane bx = a, by = a;
			for (int y = 0; y < 32; ++y)
				for (int x = 0; x < 48; ++x)
				{
					if (y % 2) bx.v[static_cast<size_t>(y) * 48 + x] = 1.0f - bx.v[static_cast<size_t>(y) * 48 + x];
					if (x % 2) by.v[static_cast<size_t>(y) * 48 + x] = 1.0f - by.v[static_cast<size_t>(y) * 48 + x];
				}
			for (Branch b : { Branch::Faithful, Branch::SharpKernel, Branch::EdgeDirected })
			{
				// Width enlarged 48 -> 64, height 1:1.
				const OneAxisSharp::Plane ox = OneAxisSharp::Resample(a, true, 0.0f, 0.75f, 0.0f, 1.0f, 64, 32, b, 0.5f);
				const OneAxisSharp::Plane oxb = OneAxisSharp::Resample(bx, true, 0.0f, 0.75f, 0.0f, 1.0f, 64, 32, b, 0.5f);
				for (int y = 0; y < 32; y += 2)
					Assert::AreEqual(0, std::memcmp(&ox.v[static_cast<size_t>(y) * 64], &oxb.v[static_cast<size_t>(y) * 64], 64 * sizeof(float)),
						L"H only: an unchanged row's output moved");
				// Height enlarged 32 -> 48, width 1:1.
				const OneAxisSharp::Plane oy = OneAxisSharp::Resample(a, false, 0.0f, 32.0f / 48.0f, 0.0f, 1.0f, 48, 48, b, 0.5f);
				const OneAxisSharp::Plane oyb = OneAxisSharp::Resample(by, false, 0.0f, 32.0f / 48.0f, 0.0f, 1.0f, 48, 48, b, 0.5f);
				for (int y = 0; y < 48; ++y)
					for (int x = 0; x < 48; x += 2)
						Assert::IsTrue(std::memcmp(&oy.v[static_cast<size_t>(y) * 48 + x], &oyb.v[static_cast<size_t>(y) * 48 + x], sizeof(float)) == 0,
							L"V only: an unchanged column's output moved");
			}
			// The unchanged axis' index is the source index itself (also for a crop starting within half a pixel).
			for (int q = 0; q < 1080; ++q)
			{
				Assert::AreEqual(q, OneAxisSharp::FixedIndex(0.0f, 1.0f, q, 1080));
				Assert::AreEqual(q + 2, OneAxisSharp::FixedIndex(2.3f, 1.0f, q, 1090));
			}
		}

		TEST_METHOD(SharpBranchesKeepGrainAndTheBlendIsGrainSafe)
		{
			// Grain (white noise) upscaled along x: no sharp branch smooths it below the faithful one.
			const OneAxisSharp::Plane n = NoisePlane(160, 24, 3, 0.5f, 0.04f);
			const OneAxisSharp::Plane f = OneAxisSharp::Resample(n, true, 0.0f, 0.75f, 0.0f, 1.0f, 213, 24, Branch::Faithful, 0.5f);
			const double ef = AxisEnergy(f, true);
			for (Branch b : kSharpBranches)
			{
				const OneAxisSharp::Plane s = OneAxisSharp::Resample(n, true, 0.0f, 0.75f, 0.0f, 1.0f, 213, 24, b, 0.5f);
				Assert::IsTrue(AxisEnergy(s, true) >= ef, L"a sharp branch averaged grain away");
				// The blend: w = 0 is the faithful branch exactly; the distance to it grows with w.
				for (size_t i = 0; i < s.v.size(); i += 17)
				{
					Assert::IsTrue(OneAxisSharp::Blend(f.v[i], s.v[i], 0.0f) == f.v[i]);
					Assert::IsTrue(OneAxisSharp::Blend(f.v[i], s.v[i], -1.0f) == f.v[i], L"w clamped");
					float last = 0.0f;
					for (float w : { 0.25f, 0.5f, 0.75f, 1.0f })
					{
						const float d = std::fabs(OneAxisSharp::Blend(f.v[i], s.v[i], w) - f.v[i]);
						Assert::IsTrue(d + 1e-7f >= last);
						last = d;
					}
				}
			}
		}

		TEST_METHOD(SharpBranchesRecoverASoftSource)
		{
			// A band-limited signal sampled through the soft-source model (cubic B-spline): the sharp
			// branches come closer to the true signal at the new positions than the faithful one.
			auto signal = [](double x) { return 0.5 + 0.2 * std::sin(0.9 * x) + 0.1 * std::sin(2.3 * x + 1.0) + 0.1 * std::sin(0.3 * x); };
			OneAxisSharp::Plane p;
			p.w = 200;
			p.h = 1;
			for (int x = 0; x < 200; ++x)
				p.v.push_back(static_cast<float>(signal(x - 1) / 6.0 + 4.0 * signal(x) / 6.0 + signal(x + 1) / 6.0));
			const int ow = 266;
			const float step = 200.0f / ow;
			auto error = [&](Branch b) {
				const OneAxisSharp::Plane o = OneAxisSharp::Resample(p, true, 0.0f, step, 0.0f, 1.0f, ow, 1, b, 0.5f);
				double sum = 0.0;
				int count = 0;
				for (int x = 20; x < ow - 20; ++x)
				{
					const double e = o.v[static_cast<size_t>(x)] - signal(OneAxisSharp::Position(0.0f, step, x));
					sum += e * e;
					++count;
				}
				return std::sqrt(sum / count);
			};
			const double faithful = error(Branch::Faithful);
			Assert::IsTrue(error(Branch::SharpKernel) < 0.85 * faithful, L"sharp_kernel recovers the soft source");
			Assert::IsTrue(error(Branch::EdgeDirected) < faithful, L"edge_directed recovers some of it");
		}

		TEST_METHOD(OneAxisReferenceIsDeterministic)
		{
			const OneAxisSharp::Plane n = NoisePlane(57, 19, 5);
			for (Branch b : { Branch::Faithful, Branch::SharpKernel, Branch::EdgeDirected })
				for (bool alongX : { true, false })
				{
					const int ow = alongX ? 80 : 57, oh = alongX ? 19 : 27;
					const float step = alongX ? 57.0f / 80.0f : 19.0f / 27.0f;
					const OneAxisSharp::Plane r1 = OneAxisSharp::Resample(n, alongX, 0.0f, step, 0.0f, 1.0f, ow, oh, b, 0.5f);
					const OneAxisSharp::Plane r2 = OneAxisSharp::Resample(n, alongX, 0.0f, step, 0.0f, 1.0f, ow, oh, b, 0.5f);
					Assert::AreEqual(0, std::memcmp(r1.v.data(), r2.v.data(), r1.v.size() * sizeof(float)));
				}
			// The generated shader carries the CPU's taps (9 digits) in a fixed order.
			const std::string body = OneAxisSharp::GlslDeblurBody();
			Assert::IsTrue(body == OneAxisSharp::GlslDeblurBody());
			Assert::IsTrue(body.find("OA_POS(i + (-4)") != std::string::npos && body.find("OA_POS(i + (4)") != std::string::npos);
		}

		TEST_METHOD(StageNeverClaimsTheBranchBeforeItRan)
		{
			SharpStageFixture x;
			x.settings.oneAxisBranch = Branch::SharpKernel;
			std::vector<const pl_hook*> hooks;
			x.Run(x.Frame(1440, 1080, 1920, 1080), hooks);
			Assert::IsTrue(x.stage.OneAxisThisFrame());
			Assert::IsTrue(x.module.LastOneAxisBranch() == Branch::Faithful, L"nothing measured yet");
			const std::vector<std::string> lines = x.stage.StatusLines();
			Assert::IsTrue(StatusHas(lines, "Adaptive upscale: not applied"));
			Assert::IsFalse(StatusHas(lines, "sharp kernel"), L"no claim before the module ran");
			// Two axes: the key plays no part.
			hooks.clear();
			x.Run(x.Frame(1280, 720, 1920, 1080), hooks);
			Assert::IsFalse(x.stage.OneAxisThisFrame());
		}
	};

	TEST_CLASS(AdaptiveScalingOneAxisSharpHookTests)
	{
		struct Gpu
		{
			TargetLutGpuFixture fixture;
			pl_gpu gpu = nullptr;
			pl_fmt srcFmt = nullptr, dstFmt = nullptr, f4 = nullptr, f1 = nullptr;
			bool Create()
			{
				if (!fixture.Create()) return false;
				gpu = fixture.Gpu();
				srcFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
				dstFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				f4 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
				f1 = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
				return srcFmt && dstFmt && f4 && f1;
			}
			// A grey picture; `alter` (when set) changes the value at (x, y).
			pl_tex Picture(int w, int h, OneAxisSharp::Plane& plane, const std::function<bool(int, int)>& alter = nullptr)
			{
				plane.w = w;
				plane.h = h;
				plane.v.assign(static_cast<size_t>(w) * h, 0.0f);
				std::vector<uint16_t> px(static_cast<size_t>(w) * h * 4);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						double v = 0.45 + 0.2 * std::sin(x * 0.61) * std::cos(y * 0.43) + 0.12 * std::sin((x + 2 * y) * 1.3) + (((x / 7 + y / 5) % 2) ? 0.1 : -0.1);
						if (alter && alter(x, y)) v = 1.0 - v;
						const uint16_t c = static_cast<uint16_t>(std::lround(v * 65535.0));
						plane.v[static_cast<size_t>(y) * w + x] = c / 65535.0f;
						uint16_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
						p[0] = p[1] = p[2] = c;
						p[3] = 65535;
					}
				pl_tex_params tp{};
				tp.w = w; tp.h = h; tp.format = srcFmt; tp.sampleable = true; tp.initial_data = px.data();
				return pl_tex_create(gpu, &tp);
			}
			pl_tex Field(int bw, int bh, float vx)
			{
				std::vector<float> v(static_cast<size_t>(bw) * bh * 4);
				for (size_t i = 0; i < v.size(); i += 4) { v[i] = vx; v[i + 1] = 0.0f; v[i + 2] = 1.0f; v[i + 3] = 0.0f; }
				pl_tex_params tp{};
				tp.w = bw; tp.h = bh; tp.format = f4; tp.sampleable = true; tp.initial_data = v.data();
				return pl_tex_create(gpu, &tp);
			}
			pl_tex Trust(float share)
			{
				pl_tex_params tp{};
				tp.w = 1; tp.h = 1; tp.format = f1; tp.sampleable = true; tp.initial_data = &share;
				return pl_tex_create(gpu, &tp);
			}
			// Scaling in the picture's own (encoded) domain, so the CPU reference sees the same values.
			std::vector<RgbaPixel> Render(const pl_hook* const* hooks, int numHooks, pl_tex src, int ow, int oh)
			{
				pl_tex_params tp{};
				tp.w = ow; tp.h = oh; tp.format = dstFmt; tp.renderable = true; tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.sigmoid_params = nullptr;
				params.disable_linear_scaling = true;
				params.downscaler = &pl_filter_bilinear;
				params.upscaler = &pl_filter_bilinear;
				params.hooks = hooks;
				params.num_hooks = numHooks;
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
				pl_gpu_finish(gpu);
				std::vector<RgbaPixel> px(static_cast<size_t>(ow) * oh);
				pl_tex_transfer_params dl{};
				dl.tex = target;
				dl.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				pl_tex_destroy(gpu, &target);
				return px;
			}
			// The module alone on a one-axis (or two-axis) upscale; grain floor 1 makes the grain term 1
			// (w = w_base exactly), no residual hold, no grain map.
			std::vector<RgbaPixel> RenderModule(pl_tex src, int sw, int sh, int ow, int oh, Branch branch, float wBase,
				bool oneAxis, Branch* ran = nullptr, const AdaptiveDownscale::Motion* motion = nullptr)
			{
				AdaptiveDownscale::Module module;
				AdaptiveDownscale::Settings st;
				st.cnnResidualStabilise = false;
				st.grainMap = false;
				st.grainFloor = 1.0f;
				st.oneAxisBranch = branch;
				st.motionAdaptive = motion != nullptr;
				module.SetFrame(st, 1, 1.0f / 24.0f);
				AdaptiveDownscale::Upscale up;
				up.on = true;
				up.wBase = wBase;
				up.nativeHeight = static_cast<float>(sh);
				up.nativeWidth = static_cast<float>(sw);
				up.oneAxis = oneAxis;
				module.SetUpscale(up);
				if (motion) module.SetMotion(*motion);
				const pl_hook* hooks[2] = { module.Measure(), module.Blend() };
				std::vector<RgbaPixel> px = Render(hooks, 2, src, ow, oh);
				Assert::IsTrue(module.Active() && module.Failures() == 0, L"the module did not run");
				if (ran) *ran = module.LastOneAxisBranch();
				module.Release();
				return px;
			}
		};

		static int MaxDiff(const std::vector<RgbaPixel>& a, const std::vector<RgbaPixel>& b, const std::function<bool(size_t)>& use = nullptr)
		{
			int m = 0;
			for (size_t i = 0; i < a.size(); ++i)
			{
				if (use && !use(i)) continue;
				for (int c = 0; c < 3; ++c)
				{
					const int d = std::abs(int((&a[i].r)[c]) - int((&b[i].r)[c]));
					m = d > m ? d : m;
				}
			}
			return m;
		}

		static int MaxDiffToPlane(const std::vector<RgbaPixel>& px, const OneAxisSharp::Plane& ref)
		{
			int m = 0;
			for (size_t i = 0; i < px.size(); ++i)
			{
				const int expected = static_cast<int>(std::lround((std::min)((std::max)(ref.v[i], 0.0f), 1.0f) * 255.0f));
				const int d = std::abs(int(px[i].r) - expected);
				m = d > m ? d : m;
			}
			return m;
		}

	public:
		TEST_METHOD(OneAxisBranchesMatchTheCpuReference)
		{
			Gpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			g.fixture.CaptureLog(&log);
			const int w = 96, h = 64;
			OneAxisSharp::Plane plane;
			pl_tex src = g.Picture(w, h, plane);
			struct Geometry { int ow, oh; bool alongX; };
			for (const Geometry& geo : { Geometry{ 128, 64, true }, Geometry{ 96, 96, false } })
			{
				const float step = geo.alongX ? static_cast<float>(w) / geo.ow : static_cast<float>(h) / geo.oh;
				for (Branch b : kSharpBranches)
				{
					Branch ran = Branch::Faithful;
					// w_base 0: the 1-D faithful branch (the default anti-ringing 0.5).
					const std::vector<RgbaPixel> fa = g.RenderModule(src, w, h, geo.ow, geo.oh, b, 0.0f, true, &ran);
					Assert::IsTrue(ran == b, L"the branch ran");
					Assert::IsTrue(MaxDiffToPlane(fa, OneAxisSharp::Resample(plane, geo.alongX, 0.0f, step, 0.0f, 1.0f, geo.ow, geo.oh,
						Branch::Faithful, 0.5f)) <= 1, L"faithful branch vs the CPU reference");
					// w_base 1 (grain term 1): the sharp branch's luma (a grey picture: the output).
					const std::vector<RgbaPixel> sh = g.RenderModule(src, w, h, geo.ow, geo.oh, b, 1.0f, true);
					Assert::IsTrue(MaxDiffToPlane(sh, OneAxisSharp::Resample(plane, geo.alongX, 0.0f, step, 0.0f, 1.0f, geo.ow, geo.oh,
						b, 0.5f)) <= 1, L"sharp branch vs the CPU reference");
					Assert::IsTrue(MaxDiff(fa, sh) > 0, L"the branches must differ for the test to mean anything");
				}
			}
			pl_tex_destroy(g.gpu, &src);
			g.fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(UnchangedAxisIsBitExactOnTheGpu)
		{
			Gpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			g.fixture.CaptureLog(&log);
			const int w = 96, h = 64;
			OneAxisSharp::Plane pa, pRows, pCols;
			pl_tex a = g.Picture(w, h, pa);
			pl_tex oddRows = g.Picture(w, h, pRows, [](int, int y) { return (y % 2) != 0; });
			pl_tex oddCols = g.Picture(w, h, pCols, [](int x, int) { return (x % 2) != 0; });
			for (Branch b : kSharpBranches)
				for (float wBase : { 0.5f, 1.0f })
				{
					// H only: the even output rows show the even source rows alone.
					const int ow = 128;
					const auto x0 = g.RenderModule(a, w, h, ow, h, b, wBase, true);
					const auto x1 = g.RenderModule(oddRows, w, h, ow, h, b, wBase, true);
					Assert::AreEqual(0, MaxDiff(x0, x1, [&](size_t i) { return (i / ow) % 2 == 0; }), L"H only: an unchanged row moved");
					Assert::IsTrue(MaxDiff(x0, x1) > 0);
					// V only: the even output columns show the even source columns alone.
					const int oh = 96;
					const auto y0 = g.RenderModule(a, w, h, w, oh, b, wBase, true);
					const auto y1 = g.RenderModule(oddCols, w, h, w, oh, b, wBase, true);
					Assert::AreEqual(0, MaxDiff(y0, y1, [&](size_t i) { return (i % w) % 2 == 0; }), L"V only: an unchanged column moved");
				}
			for (pl_tex* t : { &a, &oddRows, &oddCols }) pl_tex_destroy(g.gpu, t);
			g.fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(TwoAxisFramesIgnoreTheKeyAndMotionAdaptsTheWeight)
		{
			Gpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			g.fixture.CaptureLog(&log);
			const int w = 96, h = 64;
			OneAxisSharp::Plane plane;
			pl_tex src = g.Picture(w, h, plane);
			Branch ran = Branch::SharpKernel;
			const auto two = g.RenderModule(src, w, h, 128, 96, Branch::Faithful, 1.0f, false);
			Assert::AreEqual(0, MaxDiff(two, g.RenderModule(src, w, h, 128, 96, Branch::EdgeDirected, 1.0f, false, &ran)),
				L"two axes: the key plays no part");
			Assert::IsTrue(ran == Branch::Faithful);
			// Motion-adapted weight: fast motion everywhere with floor 0 -> w 0 -> the faithful branch.
			pl_tex trust = g.Trust(1.0f);
			pl_tex fast = g.Field(w / 16, h / 16, 16.0f);
			AdaptiveDownscale::Motion m;
			m.field = fast;
			m.frameTrust = trust;
			m.sourceCrop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
			const auto faithful = g.RenderModule(src, w, h, 128, h, Branch::SharpKernel, 0.0f, true);
			const auto sharp = g.RenderModule(src, w, h, 128, h, Branch::SharpKernel, 1.0f, true);
			Assert::IsTrue(MaxDiff(faithful, sharp) > 0);
			Assert::AreEqual(0, MaxDiff(faithful, g.RenderModule(src, w, h, 128, h, Branch::SharpKernel, 1.0f, true, nullptr, &m)),
				L"fast motion: the faithful branch");
			for (pl_tex* t : { &src, &trust, &fast }) pl_tex_destroy(g.gpu, t);
			g.fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(StatusNamesTheBranchThatRan)
		{
			Gpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			g.fixture.CaptureLog(&log);
			const int w = 96, h = 64;
			OneAxisSharp::Plane plane;
			pl_tex src = g.Picture(w, h, plane);
			for (Branch b : { Branch::Faithful, Branch::EdgeDirected, Branch::SharpKernel })
			{
				SharpStageFixture x;
				x.settings.oneAxisBranch = b;
				std::vector<const pl_hook*> hooks;
				const AdaptiveDownscaleStage::Frame f = x.Frame(static_cast<float>(w), static_cast<float>(h), 128.0f, static_cast<float>(h));
				x.Run(f, hooks);
				g.Render(hooks.data(), static_cast<int>(hooks.size()), src, 128, h);
				Assert::IsTrue(x.module.Active() && x.module.Failures() == 0);
				const std::vector<std::string> lines = x.stage.StatusLines();
				if (b == Branch::Faithful)
					Assert::IsTrue(StatusHas(lines, "Adaptive upscale: faithful only (one-axis upscale)"));
				else
					Assert::IsTrue(StatusHas(lines, (std::string("Adaptive upscale: one-axis ") + OneAxisSharp::Describe(b) +
						" + faithful blend (one-axis upscale)").c_str()), L"the status names the branch");
				x.module.Release();
			}
			pl_tex_destroy(g.gpu, &src);
			g.fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}
	};
}
