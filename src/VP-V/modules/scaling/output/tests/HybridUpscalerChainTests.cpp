// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Q2-B3 + G12 + B4 (CPU): adversarial verification of hybrid upscaler config keys,
// cnn_residual_stabilise -> sharp_residual_stabilise migration, G12 VP-V default Lanczos downscaler
// vs Original Hermite negative control, and Rebase -> Route4k -> AdaptiveDownscaleStage chain
// no-double-upscale invariant.
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <RendererConfigView.h>
#include <RendererProfileConfig.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/editor/SharpResidualMigration.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleStage.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>
#include <VP-V/modules/scaling/route_4k/Route4k.h>
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <libplacebo/filters.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>
#include <windows.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace HybridUpscalerChainDetail
	{
		inline std::wstring Wide(const std::string& s)
		{
			return std::wstring(s.begin(), s.end());
		}

		inline bool HasDelta(const std::vector<const char*>& delta, const char* key)
		{
			for (const char* k : delta)
				if (k && std::strcmp(k, key) == 0)
					return true;
			return false;
		}

		struct TempCfgScope
		{
			std::string path;
			TempCfgScope()
			{
				char dir[MAX_PATH] = {};
				GetTempPathA(MAX_PATH, dir);
				static unsigned long counter = 0;
				++counter;
				path = std::string(dir) + "vpv_hybrid_chain_" + std::to_string(GetCurrentProcessId()) + "_"
					+ std::to_string(counter) + ".cfg";
			}
			~TempCfgScope()
			{
				if (!path.empty())
					std::remove(path.c_str());
			}
			TempCfgScope(const TempCfgScope&) = delete;
			TempCfgScope& operator=(const TempCfgScope&) = delete;
		};
	}

	// An environment value (empty when unset), without the deprecated getenv.
	inline std::string VpTestEnv(const char* name)
	{
		char* buf = nullptr;
		size_t len = 0;
		std::string v;
		if (_dupenv_s(&buf, &len, name) == 0 && buf)
			v = buf;
		free(buf);
		return v;
	}

	TEST_CLASS(HybridUpscalerChainTests)
	{
	public:
		// Audit 2026-11-28 H6 (refs/123 N7.7 / M1 V1-V5): the production END placement (AdaptiveDownscaleStage::Register +
		// ApplyLight + the module's hooks in pl_render_image; the sharp branch = the main scaler override, the alias-safe branch =
		// ScalerPass(upscale_safe); kP10gGrainLevel from the production single-frame grain law GrainSplit::Compute on the decoded
		// frame) on CODED real footage (x264 8-bit, x265 10-bit; tools/scaler_coded_fixtures.py) at the real ratios 1080->2160,
		// 1080->1600, 720->2160, 576->2160 (PAR) and 1440->2160, against the sharp branch alone (separable Lanczos-3, antiring
		// 0.5: the standard single pass). Asserted:
		//   grain kept, two-sided, full band: HP RMS(hybrid) / HP RMS(sharp) in [0.95, 1.05] flat and dark-flat, [0.90, 1.10] texture;
		//   BTB / WTW: the below-black and above-white patches written into the source before encoding stay below code 64 and
		//   above 940 (10-bit scale) through the hybrid;
		//   ringing: the hybrid's overshoot beyond the source's local range near edges is not above the sharp single pass's.
		// Reported: PSNR against the 4K master for the x2 / x3 / PAR rows. VP_TEST_SCALER_CODED_DIR names the fixture folder;
		// SKIP-NO-FOOTAGE without it (a failure under VP_TEST_REQUIRE_FOOTAGE=1). CSV at VP_TEST_SCALER_CODED_OUT.
		BEGIN_TEST_METHOD_ATTRIBUTE(HybridUpscalerCodedFootage)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HybridUpscalerCodedFootage)
		{
			struct Fixture { std::string name, kase, codec, file, truth; int bits = 0, w = 0, h = 0, outW = 0, outH = 0, btb = 0, wtw = 0; };
			const std::string dir = VpTestEnv("VP_TEST_SCALER_CODED_DIR");
			const std::string safeOverride = VpTestEnv("VP_TEST_SCALER_SAFE");
			// Measurement knobs (M2a; unset = the product defaults): VP_TEST_SCALER_GRAIN_FLOOR (1 = the grain term never leans
			// safe: owner decision 2 option b), VP_TEST_SCALER_WBASE (0 = the alias-safe branch alone), VP_TEST_SCALER_CODED_DUMP
			// (a folder: each fixture's hybrid and sharp-alone luma as 16-bit gray, for the scratch edge / aliasing analysis).
			const std::string floorOverride = VpTestEnv("VP_TEST_SCALER_GRAIN_FLOOR");
			const std::string wBaseOverride = VpTestEnv("VP_TEST_SCALER_WBASE");
			const std::string dumpDir = VpTestEnv("VP_TEST_SCALER_CODED_DUMP");
			std::vector<Fixture> fixtures;
			if (!dir.empty())
			{
				std::ifstream list(dir + "/scaler-coded.txt");
				Fixture f;
				while (list >> f.name >> f.kase >> f.codec >> f.bits >> f.file >> f.w >> f.h >> f.outW >> f.outH >> f.btb >> f.wtw >> f.truth)
					fixtures.push_back(f);
			}
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, "HybridUpscalerCodedFootage",
				!fixtures.empty(), "VP_TEST_SCALER_CODED_DIR must name a folder made by tools/scaler_coded_fixtures.py"))
				return;
			auto readGray16 = [](const std::string& path, int w, int h, std::vector<float>& out) {
				std::ifstream f(path, std::ios::binary);
				std::vector<uint16_t> raw(static_cast<size_t>(w) * h);
				f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size() * 2));
				if (!f) return false;
				out.resize(raw.size());
				for (size_t i = 0; i < raw.size(); ++i) out[i] = raw[i] / 65535.0f;
				return true;
			};
			// Box mean over (2r+1)^2 (clamped), the CPU helper of the zone and band metrics.
			auto box = [](const std::vector<double>& a, int w, int h, int r) {
				std::vector<double> ii(static_cast<size_t>(w + 1) * (h + 1), 0.0), out(a.size());
				for (int y = 0; y < h; ++y)
				{
					double row = 0.0;
					for (int x = 0; x < w; ++x)
					{
						row += a[static_cast<size_t>(y) * w + x];
						ii[static_cast<size_t>(y + 1) * (w + 1) + x + 1] = ii[static_cast<size_t>(y) * (w + 1) + x + 1] + row;
					}
				}
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						const int x0 = (std::max)(0, x - r), x1 = (std::min)(w, x + r + 1), y0 = (std::max)(0, y - r), y1 = (std::min)(h, y + r + 1);
						const double s = ii[static_cast<size_t>(y1) * (w + 1) + x1] - ii[static_cast<size_t>(y0) * (w + 1) + x1] -
							ii[static_cast<size_t>(y1) * (w + 1) + x0] + ii[static_cast<size_t>(y0) * (w + 1) + x0];
						out[static_cast<size_t>(y) * w + x] = s / ((x1 - x0) * (y1 - y0));
					}
				return out;
			};
			auto percentile = [](const std::vector<double>& all, double p) {
				std::vector<double> v;
				v.reserve(all.size() / 7 + 1);
				for (size_t i = 0; i < all.size(); i += 7) v.push_back(all[i]);   // a strided sample is enough for a zone threshold
				std::sort(v.begin(), v.end());
				return v[static_cast<size_t>(p * (v.size() - 1))];
			};

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rgba32f);
			std::string csv = "name,case,codec,ret_flat,ret_dark,ret_tex,ring_hybrid,ring_sharp,psnr_hybrid,psnr_sharp,btb,wtw\n";
			std::vector<std::string> failures;
			for (const Fixture& fx : fixtures)
			{
				std::vector<float> y;
				Assert::IsTrue(readGray16(dir + "/" + fx.file, fx.w, fx.h, y), (L"fixture read: " + std::wstring(fx.file.begin(), fx.file.end())).c_str());
				std::vector<float> rgba(y.size() * 4);
				for (size_t i = 0; i < y.size(); ++i) { rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = y[i]; rgba[i * 4 + 3] = 1.0f; }
				pl_tex_params sp{};
				sp.w = fx.w; sp.h = fx.h; sp.format = rgba32f; sp.sampleable = true; sp.initial_data = rgba.data();
				pl_tex src = pl_tex_create(gpu, &sp);
				// kP10gGrainLevel from the production single-frame law on the decoded luma (10-bit-equivalent codes).
				GrainSplit::Plane yp(fx.w, fx.h);
				for (size_t i = 0; i < y.size(); ++i) yp.v[i] = y[i] * 1023.0;
				const GrainSplit::Split split = GrainSplit::Compute(yp, 1.0, 16);
				std::vector<float> lv(static_cast<size_t>(split.bw) * split.bh * 4, 0.0f);
				for (size_t b = 0; b < split.N.size(); ++b) lv[b * 4] = static_cast<float>(split.N[b]);
				pl_tex_params lp{};
				lp.w = split.bw; lp.h = split.bh; lp.format = rgba32f; lp.sampleable = true; lp.initial_data = lv.data();
				pl_tex level = pl_tex_create(gpu, &lp);
				pl_tex_params tp{};
				tp.w = fx.outW; tp.h = fx.outH; tp.format = rgba32f; tp.renderable = true; tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				Assert::IsTrue(src && level && target);
				// sharpControl: the hybrid stage with w = 1 everywhere (grain_floor 1 -> g = 1 -> eg = 1; w_base 1; motion strength 0;
				// bitrate off): by the law exactly the sharp branch, but through the SAME hooked intermediates as the hybrid.
				auto render = [&](bool hybrid, bool sharpControl = false) {
					AdaptiveDownscale::Module mod;
					AdaptiveDownscaleStage::Stage stage{ mod };
					AdaptiveDownscale::Settings st;   // the production defaults
					// VP_TEST_SCALER_SAFE: an alias-safe candidate to measure (M2a); unset = the product default (upscale_safe).
					if (!safeOverride.empty()) st.upscaleSafe = safeOverride;
					if (!floorOverride.empty()) st.grainFloor = static_cast<float>(std::atof(floorOverride.c_str()));
					if (sharpControl) st.grainFloor = 1.0f;
					AdaptiveDownscaleStage::Frame f;
					f.adaptive = &st;
					f.adaptiveUpscale = hybrid;
					if (!wBaseOverride.empty()) f.upscaleWBase = std::atof(wBaseOverride.c_str());
					if (sharpControl) f.upscaleWBase = 1.0;
					f.lowBitrateOff = true;
					f.fboFloat32 = 1;
					f.sourceSequence = 1;
					f.nominalSourceRateHz = 24.0;
					f.vectorsRun = false;
					f.sourceCrop = { 0.0f, 0.0f, static_cast<float>(fx.w), static_cast<float>(fx.h) };
					f.targetCrop = { 0.0f, 0.0f, static_cast<float>(fx.outW), static_cast<float>(fx.outH) };
					AdaptiveDownscaleStage::Host host;
					host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
					host.bitrate = [](double& q) { q = 1.0; return false; };
					host.nlsMapping = []() { return NlsMaskMapping::Mapping{}; };
					host.ssimInChain = []() { return false; };
					host.motion = []() { return AdaptiveDownscaleStage::MotionSource{}; };
					host.publishStatus = []() {};
					host.acquire = [&](VpSkeleton::ProductId id, uint64_t, const VpSkeleton::VariantKey&) {
						VpSkeleton::AcquireResult ar;
						if (id == VpSkeleton::kP10gGrainLevel)
						{
							ar.status = VpSkeleton::AcquireStatus::Reused;
							ar.gpu.resource = const_cast<void*>(static_cast<const void*>(level));
							ar.gpu.width = split.bw;
							ar.gpu.height = split.bh;
						}
						return ar;
					};
					double weight = 1.0;
					bool grainWanted = false, noSsim = false;
					std::vector<const pl_hook*> hooks;
					stage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
					pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
					pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
					// Opus review 2026-11-29 H-2: the fixtures hold the Y plane's RAW codes (code / (2^bits - 1)), so the picture is
					// LIMITED range: the below-black patch (32 / 1023) decodes below 0 and the above-white patch (1000 / 1023) above 1,
					// where a clamp would act. Tagged FULL (before) both patches sat inside [0, 1] and no clip could show.
					image.repr.levels = out.repr.levels = PL_COLOR_LEVELS_LIMITED;
					image.color.transfer = out.color.transfer = PL_COLOR_TRC_BT_1886;
					pl_render_params params = pl_render_default_params;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
					params.fbo_float32 = true;
#endif
					params.dither_params = nullptr;
					params.error_diffusion = nullptr;
					pl_filter_config sharp = ScalerPass::FilterConfig(Route4k::DefaultSharpFilter());
					sharp.antiring = 0.5f;
					params.upscaler = &sharp;              // the reference: the sharp branch alone (the stage overrides the same)
					params.antiringing_strength = 0.5f;
					params.sigmoid_params = nullptr;       // the production upscale light (linear, no sigmoid)
					params.hooks = hooks.empty() ? nullptr : hooks.data();
					params.num_hooks = static_cast<int>(hooks.size());
					AdaptiveDownscaleStage::Light light;
					light.sourceCrop = f.sourceCrop;
					light.targetCrop = f.targetCrop;
					light.slotRuns = true;
					stage.ApplyLight(params, light);
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
					pl_gpu_finish(gpu);
					if (hybrid)
						Assert::IsTrue(mod.Active() && mod.Failures() == 0 && mod.PublishedGrainUsed(), L"the hybrid ran with the grain level");
					std::vector<float> o(static_cast<size_t>(fx.outW) * fx.outH * 4);
					pl_tex_transfer_params dl{};
					dl.tex = target; dl.ptr = o.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					mod.Release();
					std::vector<double> luma(static_cast<size_t>(fx.outW) * fx.outH);
					for (size_t i = 0; i < luma.size(); ++i) luma[i] = o[i * 4 + 1];
					return luma;
				};
				// The grain / ringing / PSNR reference is the sharp branch through the hybrid's own intermediates (sharpControl). On
				// stable libplacebo-360 (this test DLL, no PL_RENDER_PARAMS_FBO_FLOAT32) the hooked picture is an rgba16f FBO: the plain
				// hook-free sharp pass differs from it by up to one binary16 ULP (measured 2^-11 on every fixture, 2026-11-28 floor1
				// arm), and on clean flats that rounding noise alone read as "grain retention" 1.02-1.11 (the sintel / merdark x265 rows
				// of the b4 and b7 runs were this artifact, identical for hermite, Catmull-Rom and w = 1). The control is checked
				// against the plain sharp pass within that ULP, so it cannot drift from "the standard single pass".
				const std::vector<double> hyb = render(true), plain = render(false), ref = render(true, true);
				{
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
					const double controlTol = 2e-4;
#else
					// FP16-BOUNDS (waiver check 11-29): one binary16 ULP at the plain pass's largest value (+2^-20). With the LIMITED tag
					// the above-white patch decodes above 1, so the ULP there is 2^-10; on pictures below 1 it is 2^-11.
					double vMax = 0.0;
					for (double v : plain) vMax = (std::max)(vMax, std::fabs(v));
					int e2 = 0;
					std::frexp(vMax, &e2);
					const double controlTol = std::ldexp(1.0, e2 - 11) + std::ldexp(1.0, -20);
#endif
					double worst = 0.0;
					for (size_t i = 0; i < ref.size(); ++i) worst = (std::max)(worst, std::fabs(ref[i] - plain[i]));
					if (!(worst <= controlTol))
						failures.push_back(fx.name + " " + fx.kase + " " + fx.codec + ": sharp control drifts from the plain sharp pass (" +
							std::to_string(worst) + ")");
				}
				const int W = fx.outW, H = fx.outH;
				if (!dumpDir.empty())
				{
					auto dump = [&](const std::vector<double>& v, const char* arm) {
						std::vector<uint16_t> q(v.size());
						for (size_t i = 0; i < v.size(); ++i)
							q[i] = static_cast<uint16_t>(std::lround((std::max)(0.0, (std::min)(1.0, v[i])) * 65535.0));
						std::ofstream ofs(dumpDir + "/" + fx.name + "_" + fx.kase + "_" + fx.codec + "_" + arm + ".gray16", std::ios::binary | std::ios::trunc);
						ofs.write(reinterpret_cast<const char*>(q.data()), static_cast<std::streamsize>(q.size() * 2));
					};
					dump(hyb, "hyb");
					dump(ref, "ref");
				}
				const double sx = static_cast<double>(fx.w) / W, syy = static_cast<double>(fx.h) / H;
				const int r = (std::max)(2, static_cast<int>(std::lround(3.0 / (std::min)(sx, syy))));
				const std::vector<double> m = box(ref, W, H, r);
				std::vector<double> sq(ref.size());
				for (size_t i = 0; i < ref.size(); ++i) sq[i] = ref[i] * ref[i];
				const std::vector<double> m2 = box(sq, W, H, r);
				std::vector<double> sd(ref.size()), gr(ref.size(), 0.0);
				for (size_t i = 0; i < ref.size(); ++i) sd[i] = std::sqrt((std::max)(m2[i] - m[i] * m[i], 0.0));
				for (int yy = 1; yy < H - 1; ++yy)
					for (int x = 1; x < W - 1; ++x)
					{
						const size_t i = static_cast<size_t>(yy) * W + x;
						gr[i] = std::hypot(ref[i + 1] - ref[i - 1], ref[i + W] - ref[i - W]);
					}
				const std::vector<double> edge = box(gr, W, H, r);
				const double sd30 = percentile(sd, 0.30), sd40 = percentile(sd, 0.40), sd70 = percentile(sd, 0.70), e95 = percentile(edge, 0.95);
				const std::vector<double> hh = box(hyb, W, H, 2), hr = box(ref, W, H, 2);
				double acc[3][2] = {};
				size_t cnt[3] = {};
				const int margin = 4 * r + 80;   // away from the frame border and the BTB / WTW patches
				for (int yy = margin; yy < H - 8 * r; ++yy)
					for (int x = 8 * r; x < W - 8 * r; ++x)
					{
						const size_t i = static_cast<size_t>(yy) * W + x;
						int z = -1;
						if (sd[i] <= sd30 && m[i] > 0.15) z = 0;
						else if (sd[i] <= sd40 && m[i] <= 0.15) z = 1;
						else if (sd[i] >= sd70 && edge[i] < e95) z = 2;
						if (z < 0) continue;
						const double a = hyb[i] - hh[i], b = ref[i] - hr[i];
						acc[z][0] += a * a; acc[z][1] += b * b; ++cnt[z];
					}
				double ret[3] = { -1.0, -1.0, -1.0 };
				for (int z = 0; z < 3; ++z)
					if (cnt[z] > 2000 && acc[z][1] > 0.0) ret[z] = std::sqrt(acc[z][0] / acc[z][1]);
				// Ringing: overshoot beyond the 2x2 source neighbourhood's range at the output pixel's source position, near edges.
				double ringH = 0.0, ringR = 0.0;
				size_t ringN = 0;
				for (int yy = 8; yy < H - 8; ++yy)
					for (int x = 8; x < W - 8; ++x)
					{
						const double u = (x + 0.5) * sx - 0.5, v = (yy + 0.5) * syy - 0.5;
						const int x0 = (std::max)(0, (std::min)(fx.w - 2, static_cast<int>(std::floor(u))));
						const int y0 = (std::max)(0, (std::min)(fx.h - 2, static_cast<int>(std::floor(v))));
						const double s00 = y[static_cast<size_t>(y0) * fx.w + x0], s10 = y[static_cast<size_t>(y0) * fx.w + x0 + 1];
						const double s01 = y[static_cast<size_t>(y0 + 1) * fx.w + x0], s11 = y[static_cast<size_t>(y0 + 1) * fx.w + x0 + 1];
						const double lo = (std::min)((std::min)(s00, s10), (std::min)(s01, s11)), hi = (std::max)((std::max)(s00, s10), (std::max)(s01, s11));
						if (hi - lo < 0.08) continue;
						const size_t i = static_cast<size_t>(yy) * W + x;
						ringH += (std::max)(0.0, (std::max)(hyb[i] - hi, lo - hyb[i]));
						ringR += (std::max)(0.0, (std::max)(ref[i] - hi, lo - ref[i]));
						++ringN;
					}
				ringH /= (std::max)(ringN, static_cast<size_t>(1));
				ringR /= (std::max)(ringN, static_cast<size_t>(1));
				// BTB / WTW patches (source 64x64 at the top corners). Opus review H-2: the WORST output pixel over a band across the
				// whole patch interior (source 4..60 px: every pixel at least 4 source px from the patch edge, outside the support of
				// every branch kernel at ratio >= 1), not one centre pixel that any normalised kernel reproduces.
				double btb = 0.0, wtw = 1.0e9;
				{
					const int y0 = static_cast<int>(std::ceil(4.0 / syy)), y1 = static_cast<int>(std::floor(60.0 / syy));
					const int bx0 = static_cast<int>(std::ceil(4.0 / sx)), bx1 = static_cast<int>(std::floor(60.0 / sx));
					const int wx0 = static_cast<int>(std::ceil((fx.w - 60.0) / sx)), wx1 = static_cast<int>(std::floor((fx.w - 4.0) / sx));
					for (int yy = y0; yy < y1; ++yy)
					{
						for (int x = bx0; x < bx1; ++x) btb = (std::max)(btb, hyb[static_cast<size_t>(yy) * W + x]);
						for (int x = wx0; x < wx1; ++x) wtw = (std::min)(wtw, hyb[static_cast<size_t>(yy) * W + x]);
					}
				}
				// PSNR against the 4K master where the output is its raster.
				double psnrH = 0.0, psnrR = 0.0;
				if (fx.truth != "-")
				{
					std::vector<float> truth;
					if (readGray16(dir + "/" + fx.truth, W, H, truth))
					{
						double eh = 0.0, er = 0.0;
						size_t n = 0;
						for (int yy = 80; yy < H - 16; ++yy)
							for (int x = 16; x < W - 16; ++x)
							{
								const size_t i = static_cast<size_t>(yy) * W + x;
								eh += (hyb[i] - truth[i]) * (hyb[i] - truth[i]);
								er += (ref[i] - truth[i]) * (ref[i] - truth[i]);
								++n;
							}
						psnrH = 10.0 * std::log10(1.0 / (std::max)(eh / n, 1e-12));
						psnrR = 10.0 * std::log10(1.0 / (std::max)(er / n, 1e-12));
					}
				}
				char line[400];
				std::snprintf(line, sizeof line,
					"SCALER-CODED %s %s %s ret_flat=%.4f ret_dark=%.4f ret_tex=%.4f ring_hybrid=%.6f ring_sharp=%.6f psnr_hybrid=%.3f psnr_sharp=%.3f btb=%.1f wtw=%.1f (10-bit codes)\n",
					fx.name.c_str(), fx.kase.c_str(), fx.codec.c_str(), ret[0], ret[1], ret[2], ringH, ringR, psnrH, psnrR, btb * 1023.0, wtw * 1023.0);
				Logger::WriteMessage(line);
				csv += fx.name + "," + fx.kase + "," + fx.codec + "," + std::to_string(ret[0]) + "," + std::to_string(ret[1]) + "," +
					std::to_string(ret[2]) + "," + std::to_string(ringH) + "," + std::to_string(ringR) + "," + std::to_string(psnrH) + "," +
					std::to_string(psnrR) + "," + std::to_string(btb * 1023.0) + "," + std::to_string(wtw * 1023.0) + "\n";
				const std::string id = fx.name + " " + fx.kase + " " + fx.codec;
				const double lo[3] = { 0.95, 0.95, 0.90 }, hi[3] = { 1.05, 1.05, 1.10 };
				const char* zn[3] = { "flat", "dark-flat", "texture" };
				for (int z = 0; z < 3; ++z)
					if (ret[z] >= 0.0 && (ret[z] < lo[z] || ret[z] > hi[z]))
						failures.push_back(id + ": grain " + zn[z] + " " + std::to_string(ret[z]));
				// Derived bars (10-bit-equivalent codes): halfway between the patch's own code and the nominal limit a clamp would
				// write (black 16/255, white 235/255 of 1023 = 64.2 / 942.7). Patches: 10-bit 32 / 1000, 8-bit 8 / 250 (32.1 / 1003).
				const double top = static_cast<double>((1 << fx.bits) - 1);
				const double patchB = fx.btb * 1023.0 / top, patchW = fx.wtw * 1023.0 / top;
				const double barB = 0.5 * (patchB + 16.0 / 255.0 * 1023.0), barW = 0.5 * (patchW + 235.0 / 255.0 * 1023.0);
				if (!(btb * 1023.0 < barB)) failures.push_back(id + ": BTB lost (worst " + std::to_string(btb * 1023.0) + " >= " + std::to_string(barB) + ")");
				if (!(wtw * 1023.0 > barW)) failures.push_back(id + ": WTW lost (worst " + std::to_string(wtw * 1023.0) + " <= " + std::to_string(barW) + ")");
				if (ringH > ringR * 1.02 + 1e-6) failures.push_back(id + ": ringing above the sharp pass");
				pl_tex_destroy(gpu, &src);
				pl_tex_destroy(gpu, &level);
				pl_tex_destroy(gpu, &target);
			}
			const std::string codedOut = VpTestEnv("VP_TEST_SCALER_CODED_OUT");
			if (const char* outPath = codedOut.empty() ? nullptr : codedOut.c_str())
			{
				std::ofstream ofs(outPath, std::ios::binary | std::ios::trunc);
				ofs << csv;
			}
			std::string all;
			for (const std::string& f : failures) all += f + "\n";
			Logger::WriteMessage(("SCALER-CODED failures: " + std::to_string(failures.size()) + "\n" + all).c_str());
			Assert::IsTrue(failures.empty(), std::wstring(all.begin(), all.end()).c_str());
		}

		// Audit 2026-11-28 H6 / N7.8 (refs/123 M1 V4, the M1 harness's ramp_precision law: f32 vs exact, 12-bit within 1 LSB): the
		// production end placement on a smooth 12-bit RAMP keeps 12-bit precision - the picture of (ramp + 0.4 LSB) minus the
		// picture of the ramp is 0.4 LSB within 1 LSB at every interior pixel (the hybrid is linear in the picture on a ramp:
		// fixed weights), so no 8- / 10- / 16-bit-float step sits anywhere in the chain. Negative control: the same through an
		// 8-bit target fails. The kernel-shape error against the analytic ramp is REPORTED (a soft kernel is not linear-exact).
		BEGIN_TEST_METHOD_ATTRIBUTE(HybridUpscaler12BitRampWithinOneLsb)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HybridUpscaler12BitRampWithinOneLsb)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int sw = 320, sh = 180, ow = 640, oh = 360;
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			auto ramp = [](double u, double v) { return 0.15 + 0.6 * u + 0.1 * v; };   // 12-bit exact at the source centres
			std::vector<float> px(static_cast<size_t>(sw) * sh * 4);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
				{
					const double c = std::round(ramp((x + 0.5) / sw, (y + 0.5) / sh) * 4095.0) / 4095.0;
					float* p = &px[(static_cast<size_t>(y) * sw + x) * 4];
					p[0] = p[1] = p[2] = static_cast<float>(c); p[3] = 1.0f;
				}
			const float delta = static_cast<float>(0.4 / 4095.0);
			std::vector<float> pxd = px;
			for (size_t i = 0; i < pxd.size(); ++i) if (i % 4 != 3) pxd[i] += delta;
			pl_tex_params sp{}; sp.w = sw; sp.h = sh; sp.format = rgba32f; sp.sampleable = true; sp.initial_data = px.data();
			pl_tex src = pl_tex_create(gpu, &sp);
			sp.initial_data = pxd.data();
			pl_tex srcd = pl_tex_create(gpu, &sp);
			pl_tex_params tp{}; tp.w = ow; tp.h = oh; tp.format = rgba32f; tp.renderable = true; tp.host_readable = true;
			pl_tex target = pl_tex_create(gpu, &tp);
			pl_fmt rgba8 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			tp.format = rgba8;
			pl_tex target8 = pl_tex_create(gpu, &tp);
			Assert::IsTrue(src && srcd && target && target8);
			auto run = [&](bool hybrid, const pl_filter_config* forced, pl_tex input, pl_tex dst) {
				AdaptiveDownscale::Module mod;
				AdaptiveDownscaleStage::Stage stage{ mod };
				AdaptiveDownscale::Settings st;
				AdaptiveDownscaleStage::Frame f;
				f.adaptive = &st; f.adaptiveUpscale = hybrid; f.lowBitrateOff = true; f.fboFloat32 = 1; f.sourceSequence = 1;
				f.vectorsRun = false;
				f.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				f.targetCrop = { 0.0f, 0.0f, static_cast<float>(ow), static_cast<float>(oh) };
				AdaptiveDownscaleStage::Host host;
				host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
				host.bitrate = [](double& q) { q = 1.0; return false; };
				host.nlsMapping = []() { return NlsMaskMapping::Mapping{}; };
				host.ssimInChain = []() { return false; };
				host.motion = []() { return AdaptiveDownscaleStage::MotionSource{}; };
				host.publishStatus = []() {};
				host.acquire = [](VpSkeleton::ProductId, uint64_t, const VpSkeleton::VariantKey&) { return VpSkeleton::AcquireResult(); };
				double weight = 1.0; bool gw = false, ns = false;
				std::vector<const pl_hook*> hooks;
				stage.Register(f, host, { weight, gw, ns }, hooks);
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(input), out = TargetLutGpuFixture::MakeRgbFrame(dst);
				image.repr.levels = out.repr.levels = PL_COLOR_LEVELS_FULL;
				image.color.transfer = out.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_render_params params = pl_render_default_params;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
				params.fbo_float32 = true;
#endif
				params.dither_params = nullptr; params.error_diffusion = nullptr; params.sigmoid_params = nullptr;
				params.disable_linear_scaling = true;   // the ramp is linear in codes (gamma light)
				params.upscaler = forced ? forced : &pl_filter_lanczos;
				params.hooks = hooks.empty() ? nullptr : hooks.data();
				params.num_hooks = static_cast<int>(hooks.size());
				AdaptiveDownscaleStage::Light light;
				light.sourceCrop = f.sourceCrop; light.targetCrop = f.targetCrop; light.slotRuns = true; light.upscaleGamma = true;
				stage.ApplyLight(params, light);
				if (forced) params.upscaler = forced;
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
				pl_gpu_finish(gpu);
				if (hybrid) Assert::IsTrue(mod.Active() && mod.Failures() == 0);
				std::vector<float> o(static_cast<size_t>(ow) * oh * 4);
				if (dst == target)
				{
					pl_tex_transfer_params dl{}; dl.tex = dst; dl.ptr = o.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
				}
				else
				{
					std::vector<uint8_t> o8(o.size());
					pl_tex_transfer_params dl{}; dl.tex = dst; dl.ptr = o8.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					for (size_t i = 0; i < o.size(); ++i) o[i] = o8[i] / 255.0f;
				}
				mod.Release();
				return o;
			};
			auto analytic = [&](const std::vector<float>& o) {
				double worst = 0.0;
				for (int y = 16; y < oh - 16; ++y)
					for (int x = 16; x < ow - 16; ++x)
						worst = (std::max)(worst, std::fabs(o[(static_cast<size_t>(y) * ow + x) * 4 + 1] - ramp((x + 0.5) / ow, (y + 0.5) / oh)));
				return worst * 4095.0;
			};
			auto linearity = [&](const std::vector<float>& a, const std::vector<float>& b) {
				double worst = 0.0;
				for (int y = 16; y < oh - 16; ++y)
					for (int x = 16; x < ow - 16; ++x)
					{
						const size_t i = (static_cast<size_t>(y) * ow + x) * 4 + 1;
						worst = (std::max)(worst, static_cast<double>(std::fabs((b[i] - a[i]) - delta)));
					}
				return worst * 4095.0;
			};
			const std::vector<float> h0 = run(true, nullptr, src, target), h1 = run(true, nullptr, srcd, target);
			const std::vector<float> e0 = run(true, nullptr, src, target8), e1 = run(true, nullptr, srcd, target8);
			const pl_filter_config sharpOnly = ScalerPass::FilterConfig(Route4k::DefaultSharpFilter());
			const std::vector<float> s0 = run(false, &sharpOnly, src, target);
			const double hybridLin = linearity(h0, h1), eightLin = linearity(e0, e1);
			char line[240];
			std::snprintf(line, sizeof line, "12-bit ramp: hybrid precision %.3f LSB (8-bit control %.3f LSB); shape vs analytic: hybrid %.3f LSB, sharp alone %.3f LSB\n",
				hybridLin, eightLin, analytic(h0), analytic(s0));
			Logger::WriteMessage(line);
			// Beta libplacebo (rgba32f FBOs, the production renderer): within 1 LSB. Stable libplacebo-360 (this test DLL, no
			// PL_RENDER_PARAMS_FBO_FLOAT32): the hybrid path has TWO rgba16f intermediates (the main scaler's hooked picture and
			// the blend output); each rounds by <= 1/2 binary16 ULP, so the offset difference of two renders is <= 2 ULP =
			// 2 x 2^-11 = 4 12-bit LSB in [0.5, 1) (the precedent of AdaptiveMotionUpgradeTests.cpp: 2 LSB for one stage). The
			// 8-bit control (> 16 LSB) still fails it; the 12-bit-within-1-LSB claim itself needs the Beta build.
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
			const double precisionLsb = 1.0;
#else
			const double precisionLsb = 4.0;
#endif
			Assert::IsTrue(hybridLin <= precisionLsb, L"the hybrid keeps the intermediates' precision (offset linearity)");
			Assert::IsTrue(eightLin > precisionLsb, L"negative control: an 8-bit step in the chain breaks the bound");
			for (pl_tex* t : { &src, &srcd, &target, &target8 }) pl_tex_destroy(gpu, t);
		}

		// Audit 2026-11-28 H5 (refs/123 N5 / M3; MEM vp-gpu-timing-clocks): the END placement's GPU cost on the real adapter,
		// as wall time per frame (render + pl_gpu_finish; libplacebo per-pass timers printed as information), 1080p -> 2160p (x2) and
		// -> 2560x1440 (a 16:10 display fit, x1.33), plus the 4K route's passes (pl_dispatch_callback on its dispatch). Arms:
		//   bill     = Bill's default upscaler (ewa_lanczossharp polar), no hooks
		//   sharp    = the sharp branch alone (separable lanczos3, antiring 0.5)
		//   hybrid   = the full end placement (sharp main scaler + measure + alias-safe hermite ScalerPass + blend; edge map, grain)
		//   hybridM  = hybrid with the motion term (strength 1, a synthetic trusted field: the motion-map pass)
		//   hybridCR = hybrid with the Catmull-Rom alias-safe branch (owner decision 2 option a)
		// Each arm reports the steady median / p90 (after 60 warm-up frames) and the cold median (the first 10 frames) apart.
		// Opt-in (VP_TEST_BENCH=1, VP_TEST_GPU=hardware): a measurement, report only; the clocks / pstate are logged by the run
		// script around it (nvidia-smi). Output lines "SCALER-BENCH <arm> <out> median_ms=<..> p90_ms=<..>" and the per-pass
		// medians; optional CSV at VP_TEST_SCALER_BENCH_OUT.
		BEGIN_TEST_METHOD_ATTRIBUTE(HybridUpscalerCostBench)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HybridUpscalerCostBench)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "HybridUpscalerCostBench",
				HardwarePrerequisites::BenchOptedIn() && ExtendedRangeGpuProbe::OnHardwareGpu(),
				"VP_TEST_BENCH=1 and VP_TEST_GPU=hardware are required for the scaler cost bench"))
				return;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int sw = 1920, sh = 1080;
			pl_fmt rgba16 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			pl_fmt target16 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE));
			Assert::IsTrue(rgba16 && rgba32f && target16);
			// A grainy, textured, edged picture (all three blend zones present).
			std::vector<uint16_t> px(static_cast<size_t>(sw) * sh * 4);
			uint32_t rng = 0x9e3779b9u;
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
				{
					rng = rng * 1664525u + 1013904223u;
					const double grain = (static_cast<double>(rng >> 8) / 16777216.0 - 0.5) * 0.03;
					const double v = 0.45 + 0.2 * std::sin(x * 0.07) * std::cos(y * 0.05) + ((x / 64 + y / 64) & 1 ? 0.15 : -0.15) + grain;
					const uint16_t c = static_cast<uint16_t>(std::lround((std::max)(0.0, (std::min)(1.0, v)) * 65535.0));
					uint16_t* p = &px[(static_cast<size_t>(y) * sw + x) * 4];
					p[0] = p[1] = p[2] = c; p[3] = 65535;
				}
			pl_tex_params sp{};
			sp.w = sw; sp.h = sh; sp.format = rgba16; sp.sampleable = true; sp.initial_data = px.data();
			pl_tex src = pl_tex_create(gpu, &sp);
			Assert::IsNotNull(src);
			const int bw = (sw + 15) / 16, bh = (sh + 15) / 16;
			std::vector<float> level(static_cast<size_t>(bw) * bh * 4, 0.0f), fieldPx(static_cast<size_t>(bw) * bh * 4, 0.0f);
			for (size_t i = 0; i < level.size(); i += 4) { level[i] = (i / 4) % 3 == 0 ? 36.0f : 4.0f; fieldPx[i] = 3.0f; fieldPx[i + 2] = 1.0f; }
			pl_tex_params lp{};
			lp.w = bw; lp.h = bh; lp.format = rgba32f; lp.sampleable = true; lp.initial_data = level.data();
			pl_tex levelTex = pl_tex_create(gpu, &lp);
			lp.initial_data = fieldPx.data();
			pl_tex fieldTex = pl_tex_create(gpu, &lp);
			const float one = 1.0f;
			pl_tex_params tpp{};
			tpp.w = 1; tpp.h = 1; tpp.format = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE); tpp.sampleable = true; tpp.initial_data = &one;
			pl_tex trustTex = pl_tex_create(gpu, &tpp);
			Assert::IsTrue(levelTex && fieldTex && trustTex);

			struct PassAcc { std::map<std::string, std::vector<double>> byPass; std::vector<double> frame, cold; double current = 0.0; };
			auto collect = [](void* priv, const pl_render_info* info) {
				PassAcc* a = static_cast<PassAcc*>(priv);
				if (!info || !info->pass) return;
				const double ms = static_cast<double>(info->pass->average) * 1e-6;   // information only (asynchronous timer queries)
				const char* d = info->pass->shader && info->pass->shader->description ? info->pass->shader->description : "pass";
				a->byPass[d].push_back(ms);
			};
			auto median = [](std::vector<double> v) { if (v.empty()) return 0.0; std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
			auto p90 = [](std::vector<double> v) { if (v.empty()) return 0.0; std::sort(v.begin(), v.end()); return v[(v.size() * 9) / 10]; };
			// The frame figure is WALL time per frame (pl_render_image + pl_gpu_finish, steady_clock): libplacebo's
			// per-pass timers are asynchronous query results (a stale or repeated value per pass), so they are printed per pass
			// as information only. The finish per frame adds one small sync bubble to every arm alike.
			// The pattern of colour/sdr_tone_shape/tests/ColourShaderGpuTiming.cpp (steady_clock around render + finish).
			auto nowMs = []() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
			std::string csv = "arm,out,median_ms,p90_ms,cold_median_ms\n";
			const int warm = 60, frames = 240;
			const struct { int w, h; const char* name; } outs[] = { { 3840, 2160, "2160p" }, { 2560, 1440, "1440p(16:10 fit)" } };
			for (const auto& o : outs)
			{
				pl_tex_params tp{};
				tp.w = o.w; tp.h = o.h; tp.format = target16; tp.renderable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(target);
				for (int arm = 0; arm < 5; ++arm)
				{
					const char* armName = arm == 0 ? "bill" : arm == 1 ? "sharp" : arm == 2 ? "hybrid" : arm == 3 ? "hybridM" : "hybridCR";
					AdaptiveDownscale::Module module;
					AdaptiveDownscale::Settings st;
					st.float32Picture = true;
					st.cnnResidualStabilise = false;
					if (arm == 3) st.motionStrength = 1.0f;
					if (arm == 4) st.upscaleSafe = "catmull_rom";   // the M2a alias-safe candidate (owner decision 2 option a); see safeFilter below
					PassAcc acc;
					pl_filter_config sharpCfg = ScalerPass::FilterConfig(Route4k::DefaultSharpFilter());
					sharpCfg.antiring = 0.5f;
					for (int f = 0; f < warm + frames; ++f)
					{
						std::vector<const pl_hook*> hooks;
						if (arm >= 2)
						{
							module.SetFrame(st, static_cast<uint64_t>(f + 1), 1.0f / 24.0f);
							AdaptiveDownscale::Upscale up;
							up.on = true; up.wBase = 1.0f; up.nativeWidth = static_cast<float>(sw); up.nativeHeight = static_cast<float>(sh);
							// The module is driven directly here (no Stage), so the alias-safe kernel goes into Upscale::safeFilter (the stage
							// sets it from upscale_safe); st.upscaleSafe alone does not reach the module (b7 bench: hybridCR ran hermite).
							if (arm == 4) Assert::IsTrue(ScalerKernels::ParseToken("catmull_rom", up.safeFilter), L"catmull_rom parses");
							module.SetUpscale(up);
							AdaptiveDownscale::GrainLevelSource gl;
							gl.level = levelTex; gl.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
							module.SetGrainLevel(gl);
							if (arm == 3)
							{
								AdaptiveDownscale::Motion m;
								m.field = fieldTex; m.frameTrust = trustTex;
								m.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
								module.SetMotion(m);
							}
							hooks = { module.Measure(), module.Blend() };
						}
						pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
						pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
						image.color.transfer = out.color.transfer = PL_COLOR_TRC_BT_1886;
						pl_render_params params = pl_render_default_params;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
						params.fbo_float32 = true;
#endif
						params.upscaler = arm == 0 ? &pl_filter_ewa_lanczossharp : &sharpCfg;
						params.antiringing_strength = arm == 0 ? 0.0f : 0.5f;
						params.sigmoid_params = nullptr;
						params.hooks = hooks.empty() ? nullptr : hooks.data();
						params.num_hooks = static_cast<int>(hooks.size());
						params.info_callback = collect;
						params.info_priv = &acc;
						const double t0 = nowMs();
						Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
						pl_gpu_finish(gpu);
						acc.current = nowMs() - t0;
						if (f >= warm)
							acc.frame.push_back(acc.current);
						else if (f < 10)
							acc.cold.push_back(acc.current);   // cold: the first frames (clocks still ramping)
					}
					pl_gpu_finish(gpu);
					if (arm >= 2)
						Assert::IsTrue(module.Active() && module.Failures() == 0, L"the hybrid ran on every frame");
					char line[256];
					std::snprintf(line, sizeof line, "SCALER-BENCH %s %s median_ms=%.3f p90_ms=%.3f cold_median_ms=%.3f\n", armName, o.name,
						median(acc.frame), p90(acc.frame), median(acc.cold));
					Logger::WriteMessage(line);
					csv += std::string(armName) + "," + o.name + "," + std::to_string(median(acc.frame)) + "," + std::to_string(p90(acc.frame)) + "," +
						std::to_string(median(acc.cold)) + "\n";
					for (const auto& kv : acc.byPass)
					{
						std::snprintf(line, sizeof line, "SCALER-BENCH   %s %s pass '%s' median_ms=%.3f (n=%zu)\n", armName, o.name,
							kv.first.c_str(), median(kv.second), kv.second.size());
						Logger::WriteMessage(line);
					}
					Assert::IsTrue(median(acc.frame) > 0.0, L"timers delivered");
					module.Release();
				}
				pl_tex_destroy(gpu, &target);
			}

			// The 4K route at x2 (live edge map + grain level, hermite / lanczos3, Catmull-Rom chroma on two 4:2:0 planes).
			{
				std::vector<float> y(static_cast<size_t>(sw) * sh), c(static_cast<size_t>(sw / 2) * (sh / 2), 0.5f), e(static_cast<size_t>(sw) * sh, 60.0f);
				for (size_t i = 0; i < y.size(); ++i) y[i] = px[i * 4] / 65535.0f;
				pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
				pl_tex_params yp{}; yp.w = sw; yp.h = sh; yp.format = r32f; yp.sampleable = true; yp.initial_data = y.data();
				pl_tex yTex = pl_tex_create(gpu, &yp);
				yp.initial_data = e.data();
				pl_tex eTex = pl_tex_create(gpu, &yp);
				pl_tex_params cp{}; cp.w = sw / 2; cp.h = sh / 2; cp.format = r32f; cp.sampleable = true; cp.initial_data = c.data();
				pl_tex cbTex = pl_tex_create(gpu, &cp), crTex = pl_tex_create(gpu, &cp);
				Assert::IsTrue(yTex && eTex && cbTex && crTex);
				pl_frame f{};
				f.num_planes = 3;
				f.planes[0].texture = yTex; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.planes[1].texture = cbTex; f.planes[1].components = 1; f.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				f.planes[2].texture = crTex; f.planes[2].components = 1; f.planes[2].component_mapping[0] = PL_CHANNEL_CR;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				Route4k::Config rc;
				rc.mode = Route4k::Mode::Always4k;
				Assert::IsTrue(Route4k::ParseTarget("3840x2160", rc.target, rc.rasterW, rc.rasterH));
				const Route4k::PlanResult plan = Route4k::Plan(sw, sh, sw, sh, 2560, 1440, false, true, false, rc);
				Assert::IsTrue(plan.shouldRun && plan.geometry.dstW == 3840);
				Route4k::Terms terms;
				terms.edgeMap = eTex; terms.grainLevel = levelTex; terms.deliveredW = sw; terms.deliveredH = sh;
				pl_dispatch dp = pl_dispatch_create(fixture.Log(), gpu);
				struct DispAcc { double current = 0.0; std::map<std::string, std::vector<double>> byPass; } dacc;
				pl_dispatch_callback(dp, &dacc, [](void* priv, const pl_dispatch_info* info) {
					DispAcc* a = static_cast<DispAcc*>(priv);
					const double ms = static_cast<double>(info->average) * 1e-6;   // information only
					a->byPass[info->shader && info->shader->description ? info->shader->description : "pass"].push_back(ms);
				});
				Route4k::Module mod;
				std::vector<double> frameMs, coldMs;
				for (int i = 0; i < warm + frames; ++i)
				{
					pl_frame routed{};
					const double t0 = nowMs();
					Assert::IsTrue(mod.Apply(gpu, dp, f, plan, rc, routed, 0, terms), L"route ran");
					pl_gpu_finish(gpu);
					dacc.current = nowMs() - t0;
					if (i >= warm) frameMs.push_back(dacc.current);
					else if (i < 10) coldMs.push_back(dacc.current);
				}
				pl_gpu_finish(gpu);
				char line[256];
				std::snprintf(line, sizeof line, "SCALER-BENCH route4k 1080p->2160p median_ms=%.3f p90_ms=%.3f cold_median_ms=%.3f\n", median(frameMs), p90(frameMs), median(coldMs));
				Logger::WriteMessage(line);
				csv += "route4k,2160p," + std::to_string(median(frameMs)) + "," + std::to_string(p90(frameMs)) + "," + std::to_string(median(coldMs)) + "\n";
				for (const auto& kv : dacc.byPass)
				{
					std::snprintf(line, sizeof line, "SCALER-BENCH   route4k pass '%s' median_ms=%.3f (n=%zu)\n", kv.first.c_str(), median(kv.second), kv.second.size());
					Logger::WriteMessage(line);
				}
				mod.Release(gpu);
				pl_dispatch_destroy(&dp);
				for (pl_tex* t : { &yTex, &eTex, &cbTex, &crTex }) pl_tex_destroy(gpu, t);
			}
			const std::string benchOut = VpTestEnv("VP_TEST_SCALER_BENCH_OUT");
			if (const char* outPath = benchOut.empty() ? nullptr : benchOut.c_str())
			{
				std::ofstream ofs(outPath, std::ios::binary | std::ios::trunc);
				ofs << csv;
			}
			for (pl_tex* t : { &src, &levelTex, &fieldTex, &trustTex }) pl_tex_destroy(gpu, t);
		}

		// Audit 2026-11-28 B1 / M4 / M2 (CPU, the stage only): on a hybrid frame the SHARP branch is libplacebo's main scaler
		// overridden from upscale_sharp + upscale_sharp_antiring (Bill's upscaler replaced only there); a token outside its role's
		// list is replaced visibly; a non-hybrid frame leaves Bill's upscaler alone; the downscale form takes its motion through
		// Acquire with the validity verdict (no host std::function vector read), visibly when absent. Red on d01f67e84 (no
		// override existed: ApplyLight never touched params.upscaler).
		BEGIN_TEST_METHOD_ATTRIBUTE(HybridSharpBranchOverridesBillUpscalerOnlyOnHybridFrames)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HybridSharpBranchOverridesBillUpscalerOnlyOnHybridFrames)
		{
			AdaptiveDownscale::Module module;
			AdaptiveDownscaleStage::Stage stage{ module };
			AdaptiveDownscale::Settings st;
			AdaptiveDownscaleStage::Frame f;
			f.adaptive = &st;
			f.adaptiveUpscale = true;
			f.lowBitrateOff = true;
			f.sourceSequence = 1;
			f.nominalSourceRateHz = 24.0;
			f.sourceCrop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
			f.targetCrop = { 0.0f, 0.0f, 3840.0f, 2160.0f };
			f.vectorsRun = false;
			st.upscaleSharp = "lanczos4";
			st.upscaleSafe = "mitchell";
			st.upscaleSharpAntiring = 0.3;
			int motionCalls = 0;
			AdaptiveDownscaleStage::Host host;
			host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
			host.bitrate = [](double& q) { q = 1.0; return false; };
			host.nlsMapping = []() { return NlsMaskMapping::Mapping{}; };
			host.ssimInChain = []() { return true; };
			host.motion = [&motionCalls]() { ++motionCalls; return AdaptiveDownscaleStage::MotionSource{}; };
			host.publishStatus = []() {};
			host.acquire = [](VpSkeleton::ProductId, uint64_t, const VpSkeleton::VariantKey&) { return VpSkeleton::AcquireResult(); };
			double weight = 1.0;
			bool grainWanted = false, noSsim = false;
			std::vector<const pl_hook*> hooks;
			stage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
			Assert::IsTrue(stage.UpscaleThisFrame(), L"premise: a hybrid upscale frame");
			const pl_filter_config* ov = stage.SharpOverride();
			Assert::IsNotNull(ov, L"B1: the sharp branch overrides Bill's upscaler on a hybrid frame");
			Assert::AreEqual(4.0f, ov->radius, 1e-6f, L"upscale_sharp lanczos4 drives the main scaler's kernel");
			Assert::IsTrue(!ov->polar && ov->kernel == pl_filter_lanczos.kernel, L"separable Lanczos");
			Assert::AreEqual(0.3f, ov->antiring, 1e-6f, L"upscale_sharp_antiring drives the sharp branch");
			pl_render_params params = pl_render_default_params;
			params.upscaler = &pl_filter_ewa_lanczossharp;   // Bill's key
			AdaptiveDownscaleStage::Light light;
			light.sourceCrop = f.sourceCrop;
			light.targetCrop = f.targetCrop;
			light.slotRuns = true;
			stage.ApplyLight(params, light);
			Assert::IsTrue(params.upscaler == ov, L"ApplyLight installs the override");
			Assert::AreEqual(0.3f, params.antiringing_strength, 1e-6f);
			Assert::IsTrue(stage.BranchNote().empty(), L"both tokens are in their roles: no note");
			// (The "hybrid <sharp> / <safe>" status line is the measured frame's: covered by the GPU tests, the module ran there.)

			// M4: a sharp token as the alias-safe branch (and the reverse) is replaced by the role's default, visibly.
			st.upscaleSharp = "hermite";
			st.upscaleSafe = "lanczos3";
			f.sourceSequence = 2;
			hooks.clear();
			stage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
			Assert::IsTrue(stage.BranchNote().find("upscale_sharp 'hermite'") != std::string::npos &&
				stage.BranchNote().find("upscale_safe 'lanczos3'") != std::string::npos, L"role violations are named");
			Assert::AreEqual(3.0f, stage.SharpOverride()->radius, 1e-6f, L"the sharp role's default (lanczos3)");

			// Not a hybrid frame (adaptive_upscale off): Bill's upscaler stays.
			f.adaptiveUpscale = false;
			st.upscaleSharp = "lanczos4";
			st.upscaleSafe = "mitchell";
			f.sourceSequence = 3;
			hooks.clear();
			stage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
			Assert::IsNull(stage.SharpOverride(), L"no override without the hybrid");
			pl_render_params bill = pl_render_default_params;
			bill.upscaler = &pl_filter_ewa_lanczossharp;
			stage.ApplyLight(bill, light);
			Assert::IsTrue(bill.upscaler == &pl_filter_ewa_lanczossharp, L"Bill's upscaler untouched off the hybrid");

			// M2: the downscale form reads motion through Acquire with the validity verdict; P3 absent -> the plain blend,
			// visibly, and the host std::function is not the motion source.
			AdaptiveDownscale::Settings mst;
			mst.motionStrength = 0.5f;
			AdaptiveDownscaleStage::Frame d = f;
			d.adaptive = &mst;
			d.adaptiveDownscale = true;
			d.vectorsRun = true;
			d.sourceCrop = { 0.0f, 0.0f, 3840.0f, 2160.0f };
			d.targetCrop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
			d.sourceSequence = 4;
			hooks.clear();
			stage.Register(d, host, { weight, grainWanted, noSsim }, hooks);
			Assert::IsFalse(stage.UpscaleThisFrame());
			Assert::IsTrue(stage.DownscaleMotionCause().find("kP3AnalysisField") != std::string::npos,
				(L"M2: the downscale verdict names the absent P3 read, got: " +
					std::wstring(stage.DownscaleMotionCause().begin(), stage.DownscaleMotionCause().end())).c_str());
			bool shown = false;
			for (const std::string& line : stage.StatusLines())
				shown = shown || line.find("Adaptive downscale motion: no vectors (plain blend)") != std::string::npos;
			Assert::IsTrue(shown, L"M2: the plain blend on missing vectors is visible");
			Assert::IsNull(module.MotionMap(), L"no motion map from a host-path read");
		}

		TEST_METHOD(B3SchemaValidationAndConservativeM4Defaults)
		{
			using namespace HybridUpscalerChainDetail;

			auto schemaValid = [](const char* key, const char* val) {
				std::string expected;
				return RendererProfileConfig::ValidateProfileSetting("input", key, val, expected);
			};

			// upscale_route
			for (const char* ok : { "off", "rebased_only", "always_4k" })
				Assert::IsTrue(schemaValid("upscale_route", ok), (L"upscale_route must accept " + Wide(ok)).c_str());
			for (const char* bad : { "on", "2x", "zzz", "" })
				Assert::IsFalse(schemaValid("upscale_route", bad), (L"negative control: upscale_route must reject " + Wide(bad)).c_str());

			// Audit 2026-11-28 M4 (WAIVER-SCALER-FIX-M4; refs/123 B3): each branch from its role's list. upscale_sharp: the sharp
			// kernels; upscale_safe: the soft, non-ringing ones (Mitchell added; the duplicate "bicubic" = Catmull-Rom removed).
			for (const char* ok : { "lanczos3", "lanczos2", "lanczos4", "ewa_lanczossharp" })
				Assert::IsTrue(schemaValid("upscale_sharp", ok), (L"upscale_sharp must accept " + Wide(ok)).c_str());
			for (const char* bad : { "hermite", "catmull_rom", "mitchell", "bicubic", "bilinear", "box", "invalid_k", "" })
				Assert::IsFalse(schemaValid("upscale_sharp", bad), (L"negative control: upscale_sharp must reject " + Wide(bad)).c_str());

			// upscale_safe
			for (const char* ok : { "hermite", "catmull_rom", "mitchell" })
				Assert::IsTrue(schemaValid("upscale_safe", ok), (L"upscale_safe must accept " + Wide(ok)).c_str());
			for (const char* bad : { "lanczos3", "lanczos2", "lanczos4", "ewa_lanczossharp", "bicubic", "bilinear", "box", "invalid_k", "" })
				Assert::IsFalse(schemaValid("upscale_safe", bad), (L"negative control: upscale_safe must reject " + Wide(bad)).c_str());

			// Audit 2026-11-28 H3: upscale_route_target
			for (const char* ok : { "3840x2160", "display_fit" })
				Assert::IsTrue(schemaValid("upscale_route_target", ok), (L"upscale_route_target must accept " + Wide(ok)).c_str());
			for (const char* bad : { "4k", "3840", "auto", "" })
				Assert::IsFalse(schemaValid("upscale_route_target", bad), (L"upscale_route_target must reject " + Wide(bad)).c_str());

			// upscale_sharp_antiring
			for (const char* ok : { "0.0", "0.5", "1.0", "0", "1" })
				Assert::IsTrue(schemaValid("upscale_sharp_antiring", ok), (L"upscale_sharp_antiring must accept " + Wide(ok)).c_str());
			for (const char* bad : { "-0.1", "1.5", "abc", "" })
				Assert::IsFalse(schemaValid("upscale_sharp_antiring", bad), (L"negative control: upscale_sharp_antiring must reject " + Wide(bad)).c_str());

			// sharp_residual_stabilise + legacy alias cnn_residual_stabilise
			for (const char* ok : { "on", "off" })
			{
				Assert::IsTrue(schemaValid("sharp_residual_stabilise", ok), (L"sharp_residual_stabilise must accept " + Wide(ok)).c_str());
				Assert::IsTrue(schemaValid("cnn_residual_stabilise", ok), (L"legacy cnn_residual_stabilise must still accept " + Wide(ok)).c_str());
			}
			for (const char* bad : { "auto", "1", "zzz", "" })
			{
				Assert::IsFalse(schemaValid("sharp_residual_stabilise", bad), (L"negative control: sharp_residual_stabilise must reject " + Wide(bad)).c_str());
				Assert::IsFalse(schemaValid("cnn_residual_stabilise", bad), (L"negative control: cnn_residual_stabilise must reject " + Wide(bad)).c_str());
			}

			// Conservative M4 defaults on VpvRenderer::Fields
			const VpvRenderer::Fields def{};
			Assert::IsFalse(def.adaptiveUpscale, L"M4 default: adaptiveUpscale == false");
			Assert::AreEqual(0.0f, def.adaptive.motionStrength, 1e-7f, L"M4 default: motionStrength == 0.0f");
			Assert::AreEqual(std::string("off"), def.upscaleRoute, L"M4 default: upscaleRoute == off");
			Assert::AreEqual(std::string("lanczos3"), def.upscaleSharp, L"M4 default: upscaleSharp == lanczos3");
			Assert::AreEqual(std::string("catmull_rom"), def.upscaleSafe, L"default upscaleSafe == catmull_rom (owner OD 11-29 ~09:00)");
			Assert::AreEqual(0.5, def.upscaleSharpAntiring, 1e-9, L"M4 default: upscaleSharpAntiring == 0.5");
			Assert::IsTrue(def.adaptive.cnnResidualStabilise, L"M4 default: cnnResidualStabilise == true");
		}

		// Opus review 2026-11-29 M-2 (rule 24) + owner OD 11-29 ~09:00: ONE soft-default definition, Catmull-Rom, read by every
		// placement. Before 3faede13f there were three code owners (ScalerPass.cpp DefaultAliasSafe, Route4k.h DefaultSafeFilter,
		// the AdaptiveDownscale.h literal) and no token; observed red at 3faede13f (one definition, still hermite): the pins fail.
		BEGIN_TEST_METHOD_ATTRIBUTE(SoftDefaultIsCatmullRomAndOneTokenForEveryPlacement)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SoftDefaultIsCatmullRomAndOneTokenForEveryPlacement)
		{
			const ScalerKernels::Spec d = ScalerKernels::DefaultAliasSafe();
			Assert::IsTrue(d.kind == ScalerKernels::Kind::CatmullRom && d.radius == 2 && std::fabs(d.B) < 1e-12 &&
				std::fabs(d.C - 0.5) < 1e-12, L"the soft default is Catmull-Rom (bicubic B = 0, C = 0.5; owner OD 11-29 ~09:00)");
			Assert::AreEqual(std::string("catmull_rom"), std::string(ScalerKernels::kDefaultAliasSafeToken));
			ScalerKernels::Spec parsed;
			Assert::IsTrue(ScalerKernels::ParseToken(ScalerKernels::kDefaultAliasSafeToken, parsed), L"the token is a table token");
			auto same = [](const ScalerKernels::Spec& a, const ScalerKernels::Spec& b) {
				return a.kind == b.kind && a.radius == b.radius && a.B == b.B && a.C == b.C;
			};
			Assert::IsTrue(same(parsed, d), L"DefaultAliasSafe() == ParseToken(kDefaultAliasSafeToken)");
			// Every placement and every settings holder resolves the same token.
			Assert::IsTrue(same(Route4k::Config().safeFilter, d), L"the 4K route's default alias-safe branch");
			Assert::IsTrue(same(Route4k::DefaultSafeFilter(), d), L"Route4k::DefaultSafeFilter");
			Assert::IsTrue(same(AdaptiveDownscale::Upscale().safeFilter, d), L"the end placement's default alias-safe branch");
			Assert::IsTrue(same(AdaptiveDownscale::DefaultAliasSafeFilter(), d), L"AdaptiveDownscale::DefaultAliasSafeFilter");
			Assert::AreEqual(std::string(ScalerKernels::kDefaultAliasSafeToken), AdaptiveDownscale::Settings().upscaleSafe,
				L"AdaptiveDownscale::Settings default token");
			const VpvRenderer::Fields def{};
			Assert::AreEqual(std::string(ScalerKernels::kDefaultAliasSafeToken), def.upscaleSafe, L"VpvRenderer::Fields default token");
			VpvRenderer::Fields orig{};
			orig.pipelineOriginalPathway = true;
			VpvRendererSettings::PostLoad(orig, false, nullptr);
			Assert::AreEqual(std::string(ScalerKernels::kDefaultAliasSafeToken), orig.upscaleSafe, L"the Original-pathway value");
			Assert::IsFalse(orig.adaptiveUpscale, L"Original keeps the hybrid off");
			for (const auto& entry : OriginalPathway::Overrides())
				if (std::strcmp(entry.key, "upscale_safe") == 0)
					Assert::AreEqual(std::string(ScalerKernels::kDefaultAliasSafeToken), std::string(entry.value),
						L"the OriginalPathway table row");
			// Unchanged by decision: the hybrid stays off at both placements.
			Assert::IsFalse(def.adaptiveUpscale, L"adaptive_upscale default OFF");
			Assert::AreEqual(std::string("off"), def.upscaleRoute, L"upscale_route default off");
		}

		TEST_METHOD(B3RendererSettingsLifecycleOriginalResetAndDelta)
		{
			using namespace HybridUpscalerChainDetail;

			TempCfgScope tmp;
			auto writeAndLoad = [&](const std::string& body, VpvRenderer::Fields& outFields, bool checkSchema) {
				{
					std::ofstream out(tmp.path, std::ios::trunc | std::ios::binary);
					out << "[general]\nrenderer: VideoProcessor Renderer (Alpha)\n[vprenderer.Default]\nquality: high\n"
						<< body;
				}
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(tmp.path, ConfigFile::ReadPolicy::Fresh), L"temp config load failed");
				if (checkSchema)
				{
					std::string err;
					Assert::IsTrue(MainConfigSchema::Validate(cfg, err),
						(L"MainConfigSchema::Validate rejected valid B3 keys: " + Wide(err)).c_str());
				}
				VpvRendererSettings::ReadProfile(cfg, "vprenderer.Default", "Default", false, outFields);
			};

			// 1. Non-default load of all 5 B3 keys.
			VpvRenderer::Fields loaded{};
			writeAndLoad(
				"upscale_route: always_4k\n"
				"upscale_sharp: ewa_lanczossharp\n"
				"upscale_safe: mitchell\n"
				"upscale_sharp_antiring: 0.75\n"
				"sharp_residual_stabilise: off\n",
				loaded, true);
			Assert::AreEqual(std::string("always_4k"), loaded.upscaleRoute);
			Assert::AreEqual(std::string("ewa_lanczossharp"), loaded.upscaleSharp);
			Assert::AreEqual(std::string("mitchell"), loaded.upscaleSafe);
			Assert::AreEqual(0.75, loaded.upscaleSharpAntiring, 1e-9);
			Assert::IsFalse(loaded.adaptive.cnnResidualStabilise);

			// 2. sharp_residual_stabilise takes precedence over legacy cnn_residual_stabilise when both appear.
			{
				VpvRenderer::Fields precOn{};
				writeAndLoad("cnn_residual_stabilise: off\nsharp_residual_stabilise: on\n", precOn, true);
				Assert::IsTrue(precOn.adaptive.cnnResidualStabilise,
					L"sharp_residual_stabilise=on must override legacy cnn_residual_stabilise=off");

				VpvRenderer::Fields precOff{};
				writeAndLoad("sharp_residual_stabilise: off\ncnn_residual_stabilise: on\n", precOff, true);
				Assert::IsFalse(precOff.adaptive.cnnResidualStabilise,
					L"sharp_residual_stabilise=off must override legacy cnn_residual_stabilise=on regardless of line order");

				VpvRenderer::Fields legacyOnly{};
				writeAndLoad("cnn_residual_stabilise: off\n", legacyOnly, true);
				Assert::IsFalse(legacyOnly.adaptive.cnnResidualStabilise,
					L"legacy cnn_residual_stabilise alone must still set adaptive.cnnResidualStabilise");
			}

			// 3. Negative control: invalid values retain prior valid settings untouched.
			{
				VpvRenderer::Fields retain = loaded;
				writeAndLoad(
					"upscale_route: 2x\n"
					"upscale_sharp: bogus_sharp\n"
					"upscale_safe: bogus_safe\n"
					"upscale_sharp_antiring: 1.5\n",
					retain, false);
				Assert::AreEqual(std::string("always_4k"), retain.upscaleRoute, L"invalid upscale_route must retain prior value");
				Assert::AreEqual(std::string("ewa_lanczossharp"), retain.upscaleSharp, L"invalid upscale_sharp must retain prior value");
				Assert::AreEqual(std::string("mitchell"), retain.upscaleSafe, L"invalid upscale_safe must retain prior value");
				Assert::AreEqual(0.75, retain.upscaleSharpAntiring, 1e-9, L"invalid upscale_sharp_antiring must retain prior value");
			}

			// 4. PostLoad: Original pathway resets all 5 keys while VP-V pathway preserves them (same-input negative control).
			{
				VpvRenderer::Fields vpv = loaded;
				vpv.adaptive.cnnResidualStabilise = true;
				VpvRenderer::Fields orig = vpv;

				vpv.pipelineOriginalPathway = false;
				VpvRendererSettings::PostLoad(vpv, false, nullptr);
				Assert::AreEqual(std::string("always_4k"), vpv.upscaleRoute, L"VP-V pathway preserves upscaleRoute");
				Assert::AreEqual(std::string("ewa_lanczossharp"), vpv.upscaleSharp, L"VP-V pathway preserves upscaleSharp");
				Assert::AreEqual(std::string("mitchell"), vpv.upscaleSafe, L"VP-V pathway preserves upscaleSafe");
				Assert::AreEqual(0.75, vpv.upscaleSharpAntiring, 1e-9, L"VP-V pathway preserves upscaleSharpAntiring");
				Assert::IsTrue(vpv.adaptive.cnnResidualStabilise, L"VP-V pathway preserves cnnResidualStabilise");

				orig.pipelineOriginalPathway = true;
				VpvRendererSettings::PostLoad(orig, false, nullptr);
				Assert::AreEqual(std::string("off"), orig.upscaleRoute, L"Original pathway resets upscaleRoute to off");
				Assert::AreEqual(std::string("lanczos3"), orig.upscaleSharp, L"Original pathway resets upscaleSharp to lanczos3");
				Assert::AreEqual(std::string("catmull_rom"), orig.upscaleSafe, L"Original pathway resets upscaleSafe to the default catmull_rom");
				Assert::AreEqual(0.5, orig.upscaleSharpAntiring, 1e-9, L"Original pathway resets upscaleSharpAntiring to 0.5");
				Assert::IsFalse(orig.adaptive.cnnResidualStabilise, L"Original pathway resets cnnResidualStabilise to false");

				// Verify OriginalPathway::Overrides() table carries every B3 key.
				const auto& ov = OriginalPathway::Overrides();
				auto findOv = [&](const char* key) -> const OriginalPathway::Override* {
					for (const auto& entry : ov)
						if (std::strcmp(entry.key, key) == 0)
							return &entry;
					return nullptr;
				};
				Assert::IsTrue(findOv("upscale_route") && std::strcmp(findOv("upscale_route")->value, "off") == 0);
				Assert::IsTrue(findOv("upscale_sharp") && std::strcmp(findOv("upscale_sharp")->value, "lanczos3") == 0);
				Assert::IsTrue(findOv("upscale_safe") && std::strcmp(findOv("upscale_safe")->value, "catmull_rom") == 0);
				Assert::IsTrue(findOv("upscale_sharp_antiring") && std::strcmp(findOv("upscale_sharp_antiring")->value, "0.5") == 0);
				Assert::IsTrue(findOv("sharp_residual_stabilise") && std::strcmp(findOv("sharp_residual_stabilise")->value, "off") == 0);
			}

			// 5. Fingerprint, AppendDelta, CopyLive, and Describe reflect every B3 field.
			{
				const VpvRenderer::Fields base{};
				const std::string baseFp = VpvRendererSettings::Fingerprint(base, true);

				auto checkSensitivity = [&](const VpvRenderer::Fields& mod, const char* expectedDeltaKey) {
					Assert::AreNotEqual(baseFp, VpvRendererSettings::Fingerprint(mod, true),
						(L"Fingerprint must reflect change in " + Wide(expectedDeltaKey)).c_str());
					std::vector<const char*> delta;
					VpvRendererSettings::AppendDelta(base, mod, delta);
					Assert::IsTrue(HasDelta(delta, expectedDeltaKey),
						(L"AppendDelta must report " + Wide(expectedDeltaKey)).c_str());
				};

				{ VpvRenderer::Fields m = base; m.upscaleRoute = "rebased_only"; checkSensitivity(m, "upscale_route"); }
				{ VpvRenderer::Fields m = base; m.upscaleSharp = "lanczos4"; checkSensitivity(m, "upscale_sharp"); }
				{ VpvRenderer::Fields m = base; m.upscaleSafe = "mitchell"; checkSensitivity(m, "upscale_safe"); }
				{ VpvRenderer::Fields m = base; m.upscaleRouteTarget = "display_fit"; checkSensitivity(m, "upscale_route_target"); }
				{ VpvRenderer::Fields m = base; m.upscaleSharpAntiring = 0.25; checkSensitivity(m, "upscale_sharp_antiring"); }
				{ VpvRenderer::Fields m = base; m.adaptive.cnnResidualStabilise = false; checkSensitivity(m, "adaptive_downscale"); }

				VpvRenderer::Fields dst{};
				VpvRendererSettings::CopyLive(dst, loaded);
				Assert::AreEqual(loaded.upscaleRoute, dst.upscaleRoute);
				Assert::AreEqual(loaded.upscaleSharp, dst.upscaleSharp);
				Assert::AreEqual(loaded.upscaleSafe, dst.upscaleSafe);
				Assert::AreEqual(loaded.upscaleSharpAntiring, dst.upscaleSharpAntiring, 1e-9);
				Assert::AreEqual(loaded.adaptive.cnnResidualStabilise, dst.adaptive.cnnResidualStabilise);

				const Dejudder::Settings ms{};
				const std::string desc = VpvRendererSettings::Describe(loaded, "", ms, "Default");
				Assert::IsTrue(desc.find("\nupscale_route=always_4k\n") != std::string::npos);
				Assert::IsTrue(desc.find("\nupscale_sharp=ewa_lanczossharp\n") != std::string::npos);
				Assert::IsTrue(desc.find("\nupscale_safe=mitchell\n") != std::string::npos);
				Assert::IsTrue(desc.find("\nupscale_sharp_antiring=0.75\n") != std::string::npos);
				Assert::IsTrue(desc.find("\nsharp_residual_stabilise=off\n") != std::string::npos);
				Assert::IsTrue(desc.find("\ncnn_residual_stabilise=off\n") != std::string::npos);
			}
		}

		TEST_METHOD(B3SharpResidualMigrationHelperAndPrecedenceNegativeControl)
		{
			// 1. Legacy cnn_residual_stabilise migrates cleanly to sharp_residual_stabilise and removes legacy key.
			{
				std::map<std::string, std::string> sec;
				sec["cnn_residual_stabilise"] = "off";
				sec["quality"] = "high";
				Assert::IsTrue(Vpv::MigrateSharpResidualStabiliseSection(sec),
					L"legacy cnn_residual_stabilise must migrate and return true");
				Assert::IsTrue(sec.find("cnn_residual_stabilise") == sec.end(),
					L"legacy cnn_residual_stabilise must be removed after migration");
				Assert::IsTrue(sec.find("sharp_residual_stabilise") != sec.end() && sec["sharp_residual_stabilise"] == "off",
					L"migrated sharp_residual_stabilise must preserve legacy value 'off'");
				Assert::AreEqual(std::string("high"), sec["quality"], L"unrelated keys untouched");
			}

			// 2. Precedence vs legacy-only contrast: explicit sharp_residual_stabilise=on MUST survive
			//    stale cnn_residual_stabilise=off, whereas an otherwise-identical section carrying only
			//    cnn_residual_stabilise=off migrates to sharp_residual_stabilise=off.
			{
				std::map<std::string, std::string> withExplicit;
				withExplicit["sharp_residual_stabilise"] = "on";
				withExplicit["cnn_residual_stabilise"] = "off";

				std::map<std::string, std::string> legacyOnly;
				legacyOnly["cnn_residual_stabilise"] = "off";

				Assert::IsTrue(Vpv::MigrateSharpResidualStabiliseSection(legacyOnly),
					L"legacy-only section must report a migration");
				Assert::AreEqual(std::string("off"), legacyOnly["sharp_residual_stabilise"],
					L"contrast baseline: legacy-only cnn_residual_stabilise=off migrates to off");

				Assert::IsTrue(Vpv::MigrateSharpResidualStabiliseSection(withExplicit),
					L"removing stale legacy key must report a change (true)");
				Assert::IsTrue(withExplicit.find("cnn_residual_stabilise") == withExplicit.end(),
					L"stale cnn_residual_stabilise must be removed");
				Assert::AreEqual(std::string("on"), withExplicit["sharp_residual_stabilise"],
					L"existing sharp_residual_stabilise=on must take precedence over stale cnn_residual_stabilise=off");
			}

			// 3. Already-clean section with no cnn_residual_stabilise is a no-op (returns false).
			{
				std::map<std::string, std::string> clean;
				clean["sharp_residual_stabilise"] = "on";
				Assert::IsFalse(Vpv::MigrateSharpResidualStabiliseSection(clean),
					L"already-clean section must return false (no-op)");
				Assert::AreEqual(std::string("on"), clean["sharp_residual_stabilise"]);
			}

			// 4. Case-insensitive legacy key handling.
			{
				std::map<std::string, std::string> mixed;
				mixed["CNN_Residual_Stabilise"] = "off";
				Assert::IsTrue(Vpv::MigrateSharpResidualStabiliseSection(mixed));
				Assert::IsTrue(mixed.find("CNN_Residual_Stabilise") == mixed.end());
				Assert::AreEqual(std::string("off"), mixed["sharp_residual_stabilise"]);
			}
		}

		TEST_METHOD(G12VpvDefaultDownscalerLanczosVsOriginalHermiteNegativeControl)
		{
			AdaptiveDownscale::Module module;
			AdaptiveDownscaleStage::Stage stage{ module };

			// Premise: upstream libplacebo default downscaler is Hermite.
			Assert::IsTrue(pl_render_default_params.downscaler == &pl_filter_hermite,
				L"premise: pl_render_default_params.downscaler must start as &pl_filter_hermite");

			// Drive all 4 G12 eligibility axes through real ConfigFile + RendererConfigView + VpvRendererSettings
			// + PipelineSlots::Registry + AdaptiveDownscaleStage::UseVpvDefaultDownscaler (mirrors CoreSegments.inl).
			// Note: legacy "[vprenderer] quality: high + downscaler: auto" is migrated by QualityProfileMigration
			// into explicit "[vprenderer.scaling.default] downscaler: hermite" (freezing Bill's retired preset).
			// A clean/modern VP-V config leaves downscaler="auto" and quality="high" unless explicitly overridden.
			auto applyForHostConfig = [&](bool originalPathway, const char* extraConfigText,
				const char* expectedDownscaler, const char* expectedQuality, bool slotEnabled) -> const pl_filter_config*
			{
				HybridUpscalerChainDetail::TempCfgScope cfgScope;
				{
					std::ofstream ofs(cfgScope.path, std::ios::binary | std::ios::trunc);
					ofs << "[vpv]\n"
						<< "pipeline_original_pathway: " << (originalPathway ? "on" : "off") << "\n"
						<< extraConfigText;
				}
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(cfgScope.path, ConfigFile::ReadPolicy::Fresh), L"temp config load failed");

				RendererConfigView rView(cfg);
				std::string downscalerVal = "auto";
				std::string qualityVal = "high";
				(void)rView.TryGetDisplayString("downscaler", downscalerVal);
				(void)cfg.TryGetString("vprenderer.scaling.default", "downscaler", downscalerVal);
				(void)rView.TryGetDisplayString("quality", qualityVal);
				Assert::AreEqual(std::string(expectedDownscaler), downscalerVal, L"resolved downscaler setting mismatch");
				Assert::AreEqual(std::string(expectedQuality), qualityVal, L"resolved quality setting mismatch");

				VpvRenderer::Fields fields{};
				VpvRendererSettings::ReadGlobal(cfg, fields);
				VpvRendererSettings::PostLoad(fields, false, nullptr);
				Assert::AreEqual(originalPathway, fields.pipelineOriginalPathway);

				PipelineSlots::Registry slots;
				if (fields.pipelineOriginalPathway)
					slots.ApplyOriginalPathway();
				if (!slotEnabled)
					slots.SetEnabled(PipelineSlots::Id::ScalingOutput, false);

				AdaptiveDownscaleStage::Light light;
				light.sourceCrop = { 0.0f, 0.0f, 3840.0f, 2160.0f };
				light.targetCrop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
				light.slotRuns = slots.Runs(PipelineSlots::Id::ScalingOutput);
				light.vpvDefaultDownscaler = AdaptiveDownscaleStage::UseVpvDefaultDownscaler(
					slots.OriginalPathway(), downscalerVal, qualityVal);

				pl_render_params params = pl_render_default_params;
				if (downscalerVal == "mitchell")
					params.downscaler = &pl_filter_mitchell;
				else if (downscalerVal == "hermite")
					params.downscaler = &pl_filter_hermite;
				stage.ApplyLight(params, light);
				return params.downscaler;
			};

			// 1. VP-V pathway (clean modern config: originalPathway == false, downscaler == "auto", quality == "high", slotRuns == true): Lanczos.
			Assert::IsTrue(applyForHostConfig(false, "", "auto", "high", true) == &pl_filter_lanczos,
				L"G12: VP-V default downscaler (auto, quality=high) must select &pl_filter_lanczos");
			Assert::IsTrue(applyForHostConfig(false, "[vpvr.display]\ndownscaler: auto\nquality: high\n", "auto", "high", true) == &pl_filter_lanczos,
				L"G12: explicit downscaler=auto, quality=high on VP-V must select &pl_filter_lanczos");

			// 2. Axis 1 negative control — Original pathway on the exact same auto/high configs: keeps upstream &pl_filter_hermite.
			Assert::IsTrue(applyForHostConfig(true, "", "auto", "high", true) == &pl_filter_hermite,
				L"negative control (Original pathway, clean config): must keep &pl_filter_hermite");
			Assert::IsTrue(applyForHostConfig(true, "[vpvr.display]\ndownscaler: auto\nquality: high\n", "auto", "high", true) == &pl_filter_hermite,
				L"negative control (Original pathway, explicit auto): must keep &pl_filter_hermite");

			// 3. Axis 2 negative control — explicit user downscaler != "auto" (both canonical [vprenderer.scaling.default]
			//    and legacy [vprenderer] migrated by QualityProfileMigration): preserves &pl_filter_mitchell.
			Assert::IsTrue(applyForHostConfig(false, "[vprenderer.scaling.default]\ndownscaler: mitchell\n", "mitchell", "high", true) == &pl_filter_mitchell,
				L"negative control (canonical downscaler=mitchell): explicit user downscaler choice must remain &pl_filter_mitchell");
			Assert::IsTrue(applyForHostConfig(false, "[vprenderer]\ndownscaler: mitchell\nquality: high\n", "mitchell", "high", true) == &pl_filter_mitchell,
				L"negative control (migrated downscaler=mitchell): explicit user downscaler choice must remain &pl_filter_mitchell");

			// 4. Axis 3 negative control — quality == "fast" with downscaler == "auto": keeps upstream &pl_filter_hermite.
			Assert::IsTrue(applyForHostConfig(false, "[vpvr.display]\ndownscaler: auto\nquality: fast\n", "auto", "fast", true) == &pl_filter_hermite,
				L"negative control (quality=fast): fast profile must keep &pl_filter_hermite");

			// 5. Axis 4 negative control — slotRuns == false (pipeline_slots_off: scaling.output): keeps &pl_filter_hermite,
			//    including when vpvDefaultDownscaler is passed true directly.
			Assert::IsTrue(applyForHostConfig(false, "", "auto", "high", false) == &pl_filter_hermite,
				L"negative control (slot off): disabling scaling.output must keep &pl_filter_hermite");
			pl_render_params paramsSlotOff = pl_render_default_params;
			AdaptiveDownscaleStage::Light slotOffLight;
			slotOffLight.sourceCrop = { 0.0f, 0.0f, 3840.0f, 2160.0f };
			slotOffLight.targetCrop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
			slotOffLight.slotRuns = false;
			slotOffLight.vpvDefaultDownscaler = true;
			stage.ApplyLight(paramsSlotOff, slotOffLight);
			Assert::IsTrue(paramsSlotOff.downscaler == &pl_filter_hermite,
				L"G12: slotRuns == false must leave downscaler as &pl_filter_hermite even when vpvDefaultDownscaler == true");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(B4EndToEndScalingChainRebaseRoute4kOutputNoDoubleUpscale)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(B4EndToEndScalingChainRebaseRoute4kOutputNoDoubleUpscale)
		{
			using namespace HybridUpscalerChainDetail;

			// S3-B2: Real WARP GPU execution of SourceRebase::Module::Apply -> Route4k::Module::Apply ->
			// AdaptiveDownscaleStage::Stage::Register + pl_render_image using actual stage outputs (zero hand-stuffed
			// crop literals!), plus honest verification of the EntranceSegment Stage::Route4k wiring invariant.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);

			const int delivW = 128, delivH = 72;   // 2:1 re-based to 64x36, routed back to 128x72 on WARP
			const int cw = delivW / 2, ch = delivH / 2;
			std::vector<uint16_t> lumaData(static_cast<size_t>(delivW) * delivH, 0u);
			std::vector<uint16_t> chromaData(static_cast<size_t>(cw) * ch * 2u, 32768u);
			for (int y = 0; y < delivH; ++y)
				for (int x = 0; x < delivW; ++x)
				{
					const double v = (((x / 8) + (y / 8)) & 1) ? 0.78 : 0.22;
					lumaData[static_cast<size_t>(y) * delivW + x] = static_cast<uint16_t>(std::lround(v * 65535.0));
				}
			for (int y = 0; y < ch; ++y)
				for (int x = 0; x < cw; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * cw + x) * 2u;
					chromaData[idx + 0] = static_cast<uint16_t>(std::lround((0.40 + 0.15 * ((x / 4) & 1)) * 65535.0));
					chromaData[idx + 1] = static_cast<uint16_t>(std::lround((0.60 - 0.15 * ((y / 4) & 1)) * 65535.0));
				}

			pl_tex_params lp{};
			lp.w = delivW; lp.h = delivH; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.initial_data = lumaData.data();
			pl_tex rawLuma = pl_tex_create(gpu, &lp);
			pl_tex_params cp{};
			cp.w = cw; cp.h = ch; cp.format = pl_find_named_fmt(gpu, "rg16"); cp.sampleable = true; cp.initial_data = chromaData.data();
			pl_tex rawChroma = pl_tex_create(gpu, &cp);
			pl_fmt outFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			pl_tex_params tp{};
			tp.w = delivW; tp.h = delivH; tp.format = outFmt; tp.renderable = true; tp.host_readable = true;
			pl_tex targetTex = pl_tex_create(gpu, &tp);

			SourceRebase::Module rebaseMod;
			Route4k::Module routeMod;
			AdaptiveDownscale::Module outModRouted, outModUnrouted;

			struct ChainCleanup
			{
				pl_gpu g;
				pl_dispatch* disp;
				SourceRebase::Module& reb;
				Route4k::Module& rte;
				AdaptiveDownscale::Module& m1;
				AdaptiveDownscale::Module& m2;
				pl_tex* y;
				pl_tex* uv;
				pl_tex* tgt;
				~ChainCleanup()
				{
					m1.Release();
					m2.Release();
					rte.Release(g);
					reb.Release(g);
					if (tgt && *tgt) pl_tex_destroy(g, tgt);
					if (uv && *uv) pl_tex_destroy(g, uv);
					if (y && *y) pl_tex_destroy(g, y);
					if (disp && *disp) pl_dispatch_destroy(disp);
				}
			} cleanup{ gpu, &dispatch, rebaseMod, routeMod, outModRouted, outModUnrouted, &rawLuma, &rawChroma, &targetTex };

			Assert::IsTrue(rawLuma != nullptr && rawChroma != nullptr && targetTex != nullptr);

			pl_frame delivered{};
			delivered.num_planes = 2;
			delivered.planes[0].texture = rawLuma;
			delivered.planes[0].components = 1;
			delivered.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			delivered.planes[1].texture = rawChroma;
			delivered.planes[1].components = 2;
			delivered.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			delivered.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			delivered.planes[1].shift_x = -0.5f;
			delivered.planes[1].shift_y = 0.0f;
			delivered.repr.sys = PL_COLOR_SYSTEM_BT_709;
			delivered.repr.levels = PL_COLOR_LEVELS_LIMITED;
			delivered.repr.bits.sample_depth = 16;
			delivered.repr.bits.color_depth = 16;
			delivered.color = pl_color_space_bt709;
			delivered.crop = { 0.0f, 0.0f, static_cast<float>(delivW), static_cast<float>(delivH) };

			// Step 1: Real SourceRebase::Module::Apply (2:1 downscale 128x72 -> 64x36).
			const double rebaseFactor = 0.5;
			pl_frame rebased{};
			Assert::IsTrue(rebaseMod.Apply(gpu, dispatch, delivered, rebaseFactor, rebaseFactor, rebased),
				Wide("SourceRebase::Apply failed: " + rebaseMod.LastError()).c_str());
			Assert::AreEqual(delivW / 2, rebased.planes[0].texture->params.w);
			Assert::AreEqual(delivH / 2, rebased.planes[0].texture->params.h);
			Assert::AreEqual(static_cast<float>(delivW / 2), rebased.crop.x1, 1e-5f);
			Assert::AreEqual(static_cast<float>(delivH / 2), rebased.crop.y1, 1e-5f);

			// Step 2: Real Route4k::Plan + Route4k::Module::Apply on the actual rebased pl_frame (64x36 -> 128x72).
			Route4k::Config rCfg;
			rCfg.mode = Route4k::Mode::RebasedOnly;
			const int rebW = rebased.planes[0].texture->params.w;
			const int rebH = rebased.planes[0].texture->params.h;
			const Route4k::PlanResult plan = Route4k::Plan(rebW, rebH, delivW, delivH, delivW, delivH, true, true, false, rCfg);
			Assert::IsTrue(plan.shouldRun && plan.geometry.dstW == delivW && plan.geometry.dstH == delivH);

			pl_frame routed{};
			Assert::IsTrue(routeMod.Apply(gpu, dispatch, rebased, plan, rCfg, routed, 0),
				Wide("Route4k::Apply failed: " + routeMod.LastError()).c_str());
			Assert::AreEqual(delivW, routed.planes[0].texture->params.w);
			Assert::AreEqual(delivH, routed.planes[0].texture->params.h);
			Assert::AreEqual(cw, routed.planes[1].texture->params.w);
			Assert::AreEqual(ch, routed.planes[1].texture->params.h);
			Assert::AreEqual(static_cast<float>(delivW), routed.crop.x1, 1e-5f);
			Assert::AreEqual(static_cast<float>(delivH), routed.crop.y1, 1e-5f);

			AdaptiveDownscale::Settings settings;
			AdaptiveDownscaleStage::Host host;
			host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
			host.bitrate = [](double& q) { q = 1.0; return false; };
			host.nlsMapping = []() { return NlsMaskMapping::Mapping{}; };
			host.ssimInChain = []() { return false; };
			host.motion = []() { return AdaptiveDownscaleStage::MotionSource{}; };
			host.publishStatus = []() {};

			pl_frame targetFrame = TargetLutGpuFixture::MakeRgbFrame(targetTex);
			targetFrame.crop = { 0.0f, 0.0f, static_cast<float>(delivW), static_cast<float>(delivH) };

			// Step 3a: Routed GPU chain output fed into AdaptiveDownscaleStage::Register + pl_render_image -> ZERO double-upscale!
			{
				AdaptiveDownscaleStage::Stage stage{ outModRouted };
				AdaptiveDownscaleStage::Frame f;
				f.adaptive = &settings;
				f.adaptiveUpscale = true;
				f.lowBitrateOff = true;
				f.sourceSequence = 1;
				f.nominalSourceRateHz = 24.0;
				f.sourceCrop = routed.crop;   // actual Route4k GPU output crop
				f.targetCrop = targetFrame.crop;
				// Effective post-Entrance factor: rebaseFactor (0.5) * plan.geometry.factorY (2.0) == 1.0 on raw crop, or 1.0 on routed.crop.
				f.rebaseFactor = 1.0;
				f.rebaseFactorX = 1.0;

				double weight = 1.0;
				bool grainWanted = false, noSsim = false;
				std::vector<const pl_hook*> hooks;
				stage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
				Assert::IsFalse(stage.UpscaleThisFrame(),
					L"B4 WARP chain: after SourceRebase -> Route4k restores target size, AdaptiveDownscaleStage must NOT upscale a second time");
				Assert::AreEqual(size_t(0), hooks.size());

				pl_render_params rparams = pl_render_default_params;
				rparams.dither_params = nullptr;
				rparams.error_diffusion = nullptr;
				rparams.hooks = hooks.empty() ? nullptr : hooks.data();
				rparams.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &routed, &targetFrame, &rparams),
					L"pl_render_image on SourceRebase -> Route4k output frame must succeed cleanly");
				pl_gpu_finish(gpu);
			}

			// Step 3b: Mandatory same-input negative control (upscale_route = off on the exact same rebased GPU frame):
			//          Route4k::Apply passes rebased 64x36 through -> AdaptiveDownscaleStage DOES register Measure + Blend upscale hooks!
			{
				Route4k::Config offCfg = rCfg;
				offCfg.mode = Route4k::Mode::Off;
				const Route4k::PlanResult offPlan = Route4k::Plan(rebW, rebH, delivW, delivH, delivW, delivH, true, true, false, offCfg);
				pl_frame unrouted{};
				Assert::IsTrue(routeMod.Apply(gpu, dispatch, rebased, offPlan, offCfg, unrouted, 1));
				Assert::IsTrue(unrouted.planes[0].texture == rebased.planes[0].texture);

				AdaptiveDownscaleStage::Stage unroutedStage{ outModUnrouted };
				AdaptiveDownscaleStage::Frame f;
				f.adaptive = &settings;
				f.adaptiveUpscale = true;
				f.lowBitrateOff = true;
				f.sourceSequence = 1;
				f.nominalSourceRateHz = 24.0;
				f.sourceCrop = unrouted.crop;   // actual unrouted 64x36 rebased crop
				f.targetCrop = targetFrame.crop;
				f.rebaseFactor = 1.0;
				f.rebaseFactorX = 1.0;

				double weight = 1.0;
				bool grainWanted = false, noSsim = false;
				std::vector<const pl_hook*> hooks;
				unroutedStage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
				Assert::IsTrue(unroutedStage.UpscaleThisFrame(),
					L"negative control: with upscale_route=off on rebased frame, AdaptiveDownscaleStage DOES trigger upscale");
				Assert::AreEqual(size_t(2), hooks.size());

				pl_render_params rparams = pl_render_default_params;
				rparams.dither_params = nullptr;
				rparams.error_diffusion = nullptr;
				rparams.hooks = hooks.data();
				rparams.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &unrouted, &targetFrame, &rparams),
					L"negative control pl_render_image with AdaptiveDownscaleStage upscale hooks must execute cleanly");
				pl_gpu_finish(gpu);
				Assert::IsTrue(outModUnrouted.Active() && outModUnrouted.Failures() == 0);
			}

			// Step 4 (S3-B2 host-seam invariant): if PipelineSlots marks Id::ScalingRoute4k as Status::Built,
			// EntranceSegment::Wired(Stage::Route4k) MUST be true (never a Built slot backed by a no-op Placeholder!).
			const PipelineSlots::Info& routeSlot = PipelineSlots::Get(PipelineSlots::Id::ScalingRoute4k);
			Assert::IsTrue(EntranceSegment::StageFor(PipelineSlots::Id::ScalingRoute4k) == EntranceSegment::Stage::Route4k);
			if (routeSlot.status == PipelineSlots::Status::Built)
			{
				Assert::IsTrue(EntranceSegment::Wired(EntranceSegment::Stage::Route4k),
					L"S3-B2: PipelineSlots::Id::ScalingRoute4k is Status::Built, so EntranceSegment::Wired(Stage::Route4k) must be true (not a no-op Placeholder)");
			}

			// Step 5 (S5-H1 / PROD-H1 / S1-M2 + S5-M2): Drive real EntranceSegment::Segment::PlanRoute4k -> PostScalingFactorX/Y ->
			// AdaptiveDownscaleStage::Stage::Register(raw delivered.crop, PostScalingFactorX/Y) -> EntranceSegment::Segment::Run
			// -> pl_render_image across:
			//   [0] 16:9 full-frame 128x72 -> 128x72 swapchain,
			//   [1] baked-bar 2.40:1 (128x54 inside 128x72) -> 256x108 active on 256x160 (16:10) swapchain (display-fit raster 256x144 != 256x160 != 256x108),
			//   [2] unbarred 16:9 (128x72 full active) -> 256x144 active letterboxed on 256x160 (16:10) swapchain (display-fit raster 256x144 != 256x160),
			//   [3] unbarred 2.29:1 scope (128x56 full active) -> 256x112 active letterboxed on 256x144 (16:9) swapchain (display-fit raster 256x112 != 256x144),
			// mirrored 1:1 against CoreSegments.inl where CollectFrameHooks runs before DrawFrame calls entrance.Run.
			{
				class TestEntranceHost final : public EntranceSegment::Host
				{
				public:
					pl_gpu gpu_ = nullptr;
					pl_dispatch dispatch_ = nullptr;
					std::string engagedFallback;
					TestEntranceHost(pl_gpu g, pl_dispatch d) : gpu_(g), dispatch_(d) {}
					pl_gpu Gpu() const override { return gpu_; }
					pl_dispatch Dispatch() override { return dispatch_; }
					void EngageFallback(const std::string& id, const std::string& text) override { engagedFallback = id + ": " + text; }
					void ReleaseFallback(const std::string&) override { engagedFallback.clear(); }
					bool FieldAhead(uint64_t, uint64_t, std::string& why) override { why = "unused"; return false; }
					Field FieldOf(uint64_t) const override { return Field{}; }
					NextUpload Next() const override { return NextUpload{}; }
				} entHost(gpu, dispatch);

				pl_tex_params tp16x10 = tp;
				tp16x10.w = 256;
				tp16x10.h = 160;
				pl_tex targetTex16x10 = pl_tex_create(gpu, &tp16x10);
				pl_tex_params tp16x9Up = tp;
				tp16x9Up.w = 256;
				tp16x9Up.h = 144;
				pl_tex targetTex16x9Up = pl_tex_create(gpu, &tp16x9Up);
				const int unbarredScopeH = 56;
				pl_tex_params yScopeParams{};
				yScopeParams.w = delivW;
				yScopeParams.h = unbarredScopeH;
				yScopeParams.format = rawLuma->params.format;
				yScopeParams.sampleable = true;
				yScopeParams.initial_data = lumaData.data();
				pl_tex scopeLuma = pl_tex_create(gpu, &yScopeParams);
				pl_tex_params uvScopeParams{};
				uvScopeParams.w = cw;
				uvScopeParams.h = unbarredScopeH / 2;
				uvScopeParams.format = rawChroma->params.format;
				uvScopeParams.sampleable = true;
				uvScopeParams.initial_data = chromaData.data();
				pl_tex scopeChroma = pl_tex_create(gpu, &uvScopeParams);

				PipelineSlots::Registry entSlots;
				const bool entranceOnceOff = false;
				const double zeroDeband = 0.0;
				const bool detailOff = false;
				EntranceSegment::Bindings entBindings{};
				entBindings.sourceRebase = &rebaseMod;
				entBindings.slots = &entSlots;
				entBindings.entranceOnceSetting = &entranceOnceOff;
				entBindings.rebaseFactor = &rebaseFactor;
				entBindings.rebaseFactorX = &rebaseFactor;
				entBindings.debandThreshold = &zeroDeband;
				entBindings.detailPulseRuns = &detailOff;
				entBindings.textureRestoreRuns = &detailOff;

				EntranceSegment::Segment entrance(entHost, entBindings);
				// Audit 2026-11-28 H3 (WAIVER-SCALER-FIX-H3): the route's default target is the 4K processing raster now; this chain test
				// pins the DISPLAY-FIT variant (upscale_route_target = display_fit), the pre-fix behaviour it was written for.
				{
					EntranceSegment::Segment::Route4kInputs dfInputs;
					dfInputs.target = "display_fit";
					entrance.SetRoute4kInputs(dfInputs);
				}
				struct EntranceGuard
				{
					EntranceSegment::Segment& seg;
					pl_gpu g;
					pl_tex* t1610;
					pl_tex* t169;
					pl_tex* sY;
					pl_tex* sUv;
					~EntranceGuard()
					{
						seg.ReleaseDevice(g);
						if (sUv && *sUv) pl_tex_destroy(g, sUv);
						if (sY && *sY) pl_tex_destroy(g, sY);
						if (t169 && *t169) pl_tex_destroy(g, t169);
						if (t1610 && *t1610) pl_tex_destroy(g, t1610);
					}
				} entGuard{ entrance, gpu, &targetTex16x10, &targetTex16x9Up, &scopeLuma, &scopeChroma };
				Assert::IsTrue(targetTex16x10 != nullptr && targetTex16x9Up != nullptr && scopeLuma != nullptr && scopeChroma != nullptr);

				pl_frame unbarredScopeDelivered = delivered;
				unbarredScopeDelivered.planes[0].texture = scopeLuma;
				unbarredScopeDelivered.planes[1].texture = scopeChroma;

				struct DisplayFitCase
				{
					const pl_frame* srcBase;
					int srcW, srcH;
					pl_rect2df srcCrop;
					pl_tex tgtTex;
					int tgtTexW, tgtTexH;
					pl_rect2df tgtCrop;
					int expectedDstW, expectedDstH;
					double expectedPostScale;
				};
				const DisplayFitCase cases[4] = {
					// [0] 16:9 128x72 -> 128x72
					{ &delivered, delivW, delivH, { 0.0f, 0.0f, 128.0f, 72.0f }, targetTex, delivW, delivH, { 0.0f, 0.0f, 128.0f, 72.0f }, 128, 72, 1.0 },
					// [1] Baked-bar 2.40:1 (128x54 inside 128x72) -> 256x108 on 256x160 (16:10) swapchain: display-fit raster = 256x144 (!= 256x160 and != 256x108)
					{ &delivered, delivW, delivH, { 0.0f, 9.0f, 128.0f, 63.0f }, targetTex16x10, 256, 160, { 0.0f, 26.0f, 256.0f, 134.0f }, 256, 144, 2.0 },
					// [2] Unbarred 16:9 (128x72) -> 256x144 letterboxed on 256x160 (16:10) swapchain: display-fit raster = 256x144 (!= 256x160)
					{ &delivered, delivW, delivH, { 0.0f, 0.0f, 128.0f, 72.0f }, targetTex16x10, 256, 160, { 0.0f, 8.0f, 256.0f, 152.0f }, 256, 144, 2.0 },
					// [3] Unbarred 2.29:1 scope (128x56) -> 256x112 letterboxed on 256x144 (16:9) swapchain: display-fit raster = 256x112 (!= 256x144)
					{ &unbarredScopeDelivered, delivW, unbarredScopeH, { 0.0f, 0.0f, 128.0f, 56.0f }, targetTex16x9Up, 256, 144, { 0.0f, 16.0f, 256.0f, 128.0f }, 256, 112, 2.0 }
				};

				uint64_t seq = 10u;
				for (int caseIdx = 0; caseIdx < 4; ++caseIdx)
				{
					const DisplayFitCase& tc = cases[caseIdx];
					pl_frame scopeDelivered = *tc.srcBase;
					scopeDelivered.crop = tc.srcCrop;
					pl_frame scopeTarget = TargetLutGpuFixture::MakeRgbFrame(tc.tgtTex);
					scopeTarget.crop = tc.tgtCrop;

					// Pre-fix negative control on non-matching display rasters ([1..3]): omitting sourceCrop reverts to targetTexW x targetTexH,
					// distorting PostScalingFactorY != expectedPostScale (e.g. 160/72 = 2.222 or 144/56 = 2.571 instead of 2.0)!
					if (tc.tgtTexH != tc.expectedDstH)
					{
						entrance.PlanRoute4k("rebased_only", "catmull_rom", "hermite", 0.5, 1,
							tc.srcW, tc.srcH, scopeTarget.crop, tc.tgtTexW, tc.tgtTexH, false, pl_rect2df{});
						Assert::AreEqual(static_cast<double>(tc.tgtTexH) / static_cast<double>(tc.srcH), entrance.PostScalingFactorY(), 1e-6,
							L"negative control: pre-PROD-H1 targetTexH sizing distorts PostScalingFactorY on non-matching display aspect");
						Assert::IsTrue(std::fabs(entrance.PostScalingFactorY() - tc.expectedPostScale) > 0.2,
							L"negative control: pre-PROD-H1 PostScalingFactorY must diverge > 0.2 from isotropic display-fit scale");
					}

					// (a) upscale_route = rebased_only: PlanRoute4k derives display-fit full-raster dst from delivered * (targetCrop / sourceCrop),
					//     matching targetCrop active scale 1:1 -> zero double-upscale and zero vertical stretch!
					entrance.PlanRoute4k("rebased_only", "catmull_rom", "hermite", 0.5, 1,
						tc.srcW, tc.srcH, scopeTarget.crop, tc.tgtTexW, tc.tgtTexH, false, scopeDelivered.crop);
					Assert::AreEqual(tc.expectedPostScale, entrance.PostScalingFactorX(), 1e-6,
						L"EntranceSegment::PostScalingFactorX must match isotropic display-fit active scale");
					Assert::AreEqual(tc.expectedPostScale, entrance.PostScalingFactorY(), 1e-6,
						L"EntranceSegment::PostScalingFactorY must match isotropic display-fit active scale across 16:10 & unbarred scope");

					AdaptiveDownscale::Module segOutRouted;
					AdaptiveDownscaleStage::Stage segStageRouted{ segOutRouted };
					AdaptiveDownscaleStage::Frame fRouted{};
					fRouted.adaptive = &settings;
					fRouted.adaptiveUpscale = true;
					fRouted.lowBitrateOff = true;
					fRouted.sourceSequence = seq;
					fRouted.nominalSourceRateHz = 24.0;
					fRouted.sourceCrop = scopeDelivered.crop;   // raw pre-entrance renderImage.crop (CoreSegments.inl order)
					fRouted.targetCrop = scopeTarget.crop;
					fRouted.rebaseFactor = entrance.PostScalingFactorY();
					fRouted.rebaseFactorX = entrance.PostScalingFactorX();

					double weight = 1.0;
					bool grainWanted = false, noSsim = false;
					std::vector<const pl_hook*> hooks;
					segStageRouted.Register(fRouted, host, { weight, grainWanted, noSsim }, hooks);
					Assert::IsFalse(segStageRouted.UpscaleThisFrame(),
						L"EntranceSegment -> AdaptiveDownscaleStage: routed 16:9, 16:10, and unbarred scope frames must NOT double-upscale");
					Assert::AreEqual(size_t(0), hooks.size());

					EntranceSegment::Request req{};
					req.path = EntranceSegment::Path::Main;
					req.sequence = seq++;
					req.source = &scopeDelivered;
					pl_frame entOut = scopeDelivered;
					Assert::IsTrue(entrance.Run(req, entOut));
					Assert::IsTrue(entHost.engagedFallback.find("4K route: off") == std::string::npos, Wide(entHost.engagedFallback).c_str());
					Assert::AreEqual(tc.expectedDstW, entOut.planes[0].texture->params.w);
					Assert::AreEqual(tc.expectedDstH, entOut.planes[0].texture->params.h);
					Assert::AreEqual(static_cast<float>(scopeDelivered.crop.y0 * tc.expectedPostScale), entOut.crop.y0, 1e-4f);
					Assert::AreEqual(static_cast<float>(scopeDelivered.crop.y1 * tc.expectedPostScale), entOut.crop.y1, 1e-4f);

					pl_render_params rparams = pl_render_default_params;
					rparams.dither_params = nullptr;
					rparams.error_diffusion = nullptr;
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &entOut, &scopeTarget, &rparams));
					pl_gpu_finish(gpu);
					segOutRouted.Release();

					// (b) Same-input negative control on EntranceSegment: upscale_route = off keeps PostScalingFactorX/Y == 0.5
					//     and immediately releases the "4K route" fallback (S1 P-H2), so AdaptiveDownscaleStage registers its upscale hooks!
					entrance.PlanRoute4k("off", "catmull_rom", "hermite", 0.5, 1,
						tc.srcW, tc.srcH, scopeTarget.crop, tc.tgtTexW, tc.tgtTexH, false, scopeDelivered.crop);
					Assert::IsTrue(entHost.engagedFallback.empty(), Wide(entHost.engagedFallback).c_str());
					Assert::AreEqual(0.5, entrance.PostScalingFactorX(), 1e-6);
					Assert::AreEqual(0.5, entrance.PostScalingFactorY(), 1e-6);

					AdaptiveDownscale::Module segOutOff;
					AdaptiveDownscaleStage::Stage segStageOff{ segOutOff };
					AdaptiveDownscaleStage::Frame fOff = fRouted;
					fOff.sourceSequence = seq;
					fOff.rebaseFactor = entrance.PostScalingFactorY();
					fOff.rebaseFactorX = entrance.PostScalingFactorX();
					hooks.clear();
					segStageOff.Register(fOff, host, { weight, grainWanted, noSsim }, hooks);
					Assert::IsTrue(segStageOff.UpscaleThisFrame(),
						L"negative control: EntranceSegment with upscale_route=off keeps PostScalingFactor=0.5 so output scaler runs");
					Assert::AreEqual(size_t(2), hooks.size());

					EntranceSegment::Request reqOff{};
					reqOff.path = EntranceSegment::Path::Main;
					reqOff.sequence = seq++;
					reqOff.source = &scopeDelivered;
					pl_frame entOffOut = scopeDelivered;
					Assert::IsTrue(entrance.Run(reqOff, entOffOut));
					Assert::AreEqual(tc.srcW / 2, entOffOut.planes[0].texture->params.w);
					Assert::AreEqual(tc.srcH / 2, entOffOut.planes[0].texture->params.h);

					rparams.hooks = hooks.data();
					rparams.num_hooks = static_cast<int>(hooks.size());
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &entOffOut, &scopeTarget, &rparams));
					pl_gpu_finish(gpu);
					Assert::IsTrue(segOutOff.Active() && segOutOff.Failures() == 0);
					segOutOff.Release();
				}
			}
		}
	};
}
