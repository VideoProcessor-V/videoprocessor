// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// 12BIT-SWEEP item #50 (refs/119 row #50; brief-libplacebo-50-plane-check): does libplacebo's plane merge
// (renderer.c merge_fmt, reached from want_merge: deband / plane hooks / complex plane scaling / film grain) pick the
// 16-bit half pair (rg16hf) for FLOAT Cb + Cr planes that were handed in as 32-bit float? Beta libplacebo (API 388)
// only (the host links libplacebo-beta); the check reads libplacebo's own log: it creates the renderer's log at TRACE,
// collects every line, and looks for "Merging plane" (renderer.c, PL_TRACE) and the texture-creation lines of gpu.c
// ("(Re)creating WxHxD texture with format NAME: tag", PL_DEBUG).
//
// Isolation: params.fbo_float32 = true, so every FBO libplacebo creates through find_fbo_format is rg32f/rgba32f; a
// two-component half-float texture can then only come from merge_fmt (pl_find_fmt, min_depth 0 for FLOAT planes).
// Positive control: the same frame with r16hf chroma planes must merge into rg16hf (it is the format the float inputs
// would wrongly collapse to), so a pass of the f32 case is not vacuous.
//
// GPU: VP_TEST_GPU=hardware (first NVIDIA adapter) for the hardware answer (D3D11 format list order decides the pick;
// WARP runs the same code with its own list). Report-only extras: the full created-format list goes to the test log.
// No VP code is touched; Original pathway unaffected (test-only).
#include <CppUnitTest.h>

#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <cstdint>
#include <string>
#include <vector>

#include <libplacebo/d3d11.h>
#include <libplacebo/log.h>
#include <libplacebo/renderer.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	struct TraceSink
	{
		std::vector<std::string> lines;
		static void Callback(void* priv, enum pl_log_level, const char* message)
		{
			if (priv && message) static_cast<TraceSink*>(priv)->lines.emplace_back(message);
		}
	};

	struct ProbeResult
	{
		bool rendered = false;
		int mergeLines = 0;
		std::vector<std::string> createdFormats;   // one entry per "(Re)creating" line (the format name)
		std::vector<std::string> mergeContext;      // the "Merging plane" lines and the next created texture lines
	};

	std::string FormatNameOf(const std::string& line)
	{
		const std::string key = " texture with format ";
		const size_t at = line.find(key);
		if (at == std::string::npos) return std::string();
		const size_t begin = at + key.size();
		const size_t end = line.find(':', begin);
		return line.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
	}

	// kind: 0 = float32 planes, 1 = float16 planes, 2 = unorm16 planes (all with separate Cb and Cr planes);
	// 3 = VP's shape: Y r32f + ONE interleaved CbCr rg32f plane (num_planes 2).
	ProbeResult RunProbe(int kind)
	{
		ProbeResult result;
		TraceSink sink;
		pl_log_params logParams{};
		logParams.log_cb = &TraceSink::Callback;
		logParams.log_priv = &sink;
		logParams.log_level = PL_LOG_TRACE;
		pl_log log = pl_log_create(PL_API_VER, &logParams);
		Assert::IsNotNull(log, L"pl_log_create failed");

		std::string device;
		const pl_d3d11_params deviceParams = ExtendedRangeGpuProbe::TestDeviceParams(&device);
		Logger::WriteMessage(("Plane merge probe on: " + device + "\n").c_str());
		pl_d3d11 d3d11 = pl_d3d11_create(log, &deviceParams);
		Assert::IsNotNull(d3d11, L"pl_d3d11_create failed");
		pl_gpu gpu = d3d11->gpu;
		pl_renderer renderer = pl_renderer_create(log, gpu);
		Assert::IsNotNull(renderer, L"pl_renderer_create failed");

		const int W = 128, H = 72, CW = W / 2, CH = H / 2;
		const enum pl_fmt_caps caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
		const bool vpShape = kind == 3;
		pl_fmt planeFmt = kind == 1 ? pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 16, 16, caps)
			: kind == 2 ? pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, caps)
			: pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, caps);
		Assert::IsNotNull(planeFmt, L"no one-component plane format");
		pl_fmt lumaFmt = planeFmt;
		pl_fmt chromaFmt = vpShape ? pl_find_fmt(gpu, PL_FMT_FLOAT, 2, 32, 32, caps) : planeFmt;
		Assert::IsNotNull(chromaFmt, L"no two-component f32 chroma format");

		std::vector<float> lumaF(static_cast<size_t>(W) * H), cbF(static_cast<size_t>(CW) * CH), crF(cbF.size()), cbcrF(cbF.size() * 2);
		for (size_t i = 0; i < lumaF.size(); ++i) lumaF[i] = 0.25f + 0.5f * static_cast<float>(i % W) / W;
		for (size_t i = 0; i < cbF.size(); ++i)
		{
			cbF[i] = 0.45f + 0.1f * static_cast<float>(i % CW) / CW; crF[i] = 0.55f;
			cbcrF[2 * i] = cbF[i]; cbcrF[2 * i + 1] = crF[i];
		}
		// Half-float constants (1.0 = 0x3C00, 0.5 = 0x3800, 0.25 = 0x3400) and unorm16 mid values.
		std::vector<uint16_t> lumaH(lumaF.size(), 0x3400), cbH(cbF.size(), 0x3800), crH(cbF.size(), 0x3800);
		std::vector<uint16_t> lumaU(lumaF.size(), 16384), cbU(cbF.size(), 32768), crU(cbF.size(), 32768);

		auto makePlane = [&](pl_fmt fmt, int w, int h, const void* data) {
			pl_tex_params p{};
			p.w = w; p.h = h; p.format = fmt; p.sampleable = true; p.initial_data = data;
			pl_tex t = pl_tex_create(gpu, &p);
			Assert::IsNotNull(t, L"plane texture create failed");
			return t;
		};
		const void* lumaData = kind == 1 ? static_cast<const void*>(lumaH.data()) : kind == 2 ? static_cast<const void*>(lumaU.data())
			: static_cast<const void*>(lumaF.data());
		const void* cbData = kind == 1 ? static_cast<const void*>(cbH.data()) : kind == 2 ? static_cast<const void*>(cbU.data())
			: vpShape ? static_cast<const void*>(cbcrF.data()) : static_cast<const void*>(cbF.data());
		const void* crData = kind == 1 ? static_cast<const void*>(crH.data()) : kind == 2 ? static_cast<const void*>(crU.data())
			: static_cast<const void*>(crF.data());
		pl_tex y = makePlane(lumaFmt, W, H, lumaData);
		pl_tex cb = makePlane(chromaFmt, CW, CH, cbData);
		pl_tex cr = vpShape ? nullptr : makePlane(chromaFmt, CW, CH, crData);

		pl_fmt targetFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
			static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_BLITTABLE));
		Assert::IsNotNull(targetFmt, L"no renderable rgba8 target");
		pl_tex_params tp{};
		tp.w = W; tp.h = H; tp.format = targetFmt; tp.renderable = true; tp.blit_dst = true;
		pl_tex target = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(target, L"target texture create failed");

		pl_frame image{};
		image.num_planes = vpShape ? 2 : 3;
		image.planes[0].texture = y;  image.planes[0].components = 1; image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
		image.planes[1].texture = cb; image.planes[1].components = vpShape ? 2 : 1;
		image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
		if (vpShape) image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
		else
		{
			image.planes[2].texture = cr; image.planes[2].components = 1; image.planes[2].component_mapping[0] = PL_CHANNEL_CR;
		}
		image.repr.sys = PL_COLOR_SYSTEM_BT_709;
		image.repr.levels = PL_COLOR_LEVELS_FULL;   // float planes hold normalised values
		image.color = pl_color_space_bt709;
		pl_frame_set_chroma_location(&image, PL_CHROMA_LEFT);

		pl_frame out{};
		out.num_planes = 1;
		out.planes[0].texture = target; out.planes[0].components = 4;
		out.planes[0].component_mapping[0] = PL_CHANNEL_R; out.planes[0].component_mapping[1] = PL_CHANNEL_G;
		out.planes[0].component_mapping[2] = PL_CHANNEL_B; out.planes[0].component_mapping[3] = PL_CHANNEL_A;
		out.repr = pl_color_repr_rgb;
		out.color = pl_color_space_srgb;

		pl_render_params params = pl_render_default_params;
		params.deband_params = &pl_deband_default_params;   // want_merge: debanding
		params.upscaler = &pl_filter_ewa_lanczos;           // want_merge: complex plane scaling
		params.plane_upscaler = &pl_filter_ewa_lanczos;
		params.dither_params = nullptr;
		params.fbo_float32 = true;                          // FBOs rg32f/rgba32f: a half pair can only come from merge_fmt

		result.rendered = pl_render_image(renderer, &image, &out, &params);

		for (size_t i = 0; i < sink.lines.size(); ++i)
		{
			const std::string& line = sink.lines[i];
			if (line.find("Merging plane") != std::string::npos)
			{
				++result.mergeLines;
				result.mergeContext.push_back(line);
			}
			const std::string name = FormatNameOf(line);
			if (!name.empty())
			{
				result.createdFormats.push_back(name);
				if (result.mergeLines > 0) result.mergeContext.push_back("  created " + name);
			}
		}

		pl_tex_destroy(gpu, &y); pl_tex_destroy(gpu, &cb); if (cr) pl_tex_destroy(gpu, &cr); pl_tex_destroy(gpu, &target);
		pl_renderer_destroy(&renderer);
		pl_d3d11_destroy(&d3d11);
		pl_log_destroy(&log);
		return result;
	}

	bool Contains(const std::vector<std::string>& names, const char* name)
	{
		for (const std::string& n : names) if (n == name) return true;
		return false;
	}

	void Report(const char* label, const ProbeResult& r)
	{
		std::string text = std::string(label) + ": rendered=" + (r.rendered ? "yes" : "no") +
			", 'Merging plane' lines=" + std::to_string(r.mergeLines) + "\n  created formats:";
		for (const std::string& n : r.createdFormats) text += " " + n;
		text += "\n";
		for (const std::string& c : r.mergeContext) text += "  " + c + "\n";
		Logger::WriteMessage(text.c_str());
	}
}

TEST_CLASS(PlaneMergeFormatProbe)
{
public:
	// 12-bit requirement (refs/119 #50): float32 chroma handed to the plane merge must not be narrowed to half float. With SEPARATE
	// Cb and Cr planes libplacebo merge_fmt picks the first two-component float format (rg16hf on D3D11; min_depth 0 for FLOAT).
	// This is a DOCUMENTED FAIL (coordinator ruling): the assertion is not loosened; it stays red until lane LP-MERGEFMT lands.
	// VP itself never builds this image (see VpShapedFrameNeverMergesPlanes); the red result is the "before" number.
	BEGIN_TEST_METHOD_ATTRIBUTE(SplitFloat32ChromaKeepsFullPrecisionOnMerge)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(SplitFloat32ChromaKeepsFullPrecisionOnMerge)
	{
		const ProbeResult f32 = RunProbe(0);
		Report("split f32 chroma", f32);
		Assert::IsTrue(f32.rendered, L"f32 frame did not render");
		Assert::IsTrue(f32.mergeLines > 0, L"f32: no 'Merging plane' line: the merge path was not reached, the result is inconclusive");
		Assert::IsFalse(Contains(f32.createdFormats, "rg16hf"),
			L"#50 HIT (documented FAIL, lane LP-MERGEFMT): f32 Cb/Cr merged into rg16hf; read the created-format list in the log");
		Assert::IsTrue(Contains(f32.createdFormats, "rg32f"), L"f32: no rg32f texture created");
	}

	// Positive control: r16hf chroma planes DO merge into rg16hf, so the rg16hf search in the f32 case is not vacuous.
	BEGIN_TEST_METHOD_ATTRIBUTE(SplitFloat16ChromaMergesIntoRg16hfControl)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(SplitFloat16ChromaMergesIntoRg16hfControl)
	{
		const ProbeResult f16 = RunProbe(1);
		Report("split f16 chroma (control)", f16);
		Assert::IsTrue(f16.rendered, L"f16 frame did not render");
		Assert::IsTrue(f16.mergeLines > 0, L"control: no 'Merging plane' line (the merge path is not exercised)");
		Assert::IsTrue(Contains(f16.createdFormats, "rg16hf"), L"control: no rg16hf texture (the probe cannot see the merge format)");
	}

	// Control: unorm16 chroma planes keep 16 bits (sample_depth inferred from the texture), so the merge is unorm rg16, not rg16hf.
	BEGIN_TEST_METHOD_ATTRIBUTE(SplitUnorm16ChromaMergesIntoUnormRg16)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(SplitUnorm16ChromaMergesIntoUnormRg16)
	{
		const ProbeResult u16 = RunProbe(2);
		Report("split unorm16 chroma (control)", u16);
		Assert::IsTrue(u16.rendered, L"unorm16 frame did not render");
		Assert::IsTrue(u16.mergeLines > 0, L"control: no 'Merging plane' line (the merge path is not exercised)");
		Assert::IsFalse(Contains(u16.createdFormats, "rg16hf"), L"control: unorm16 chroma merged into rg16hf");
		Assert::IsTrue(Contains(u16.createdFormats, "rg16"), L"control: no unorm rg16 texture (the probe cannot tell formats apart; read the log)");
	}

	// #50 NOT HIT: VP's frame shape (Y + one interleaved CbCr plane), f32, deband + EWA: no plane merge, so no merge format pick.
	BEGIN_TEST_METHOD_ATTRIBUTE(VpShapedFrameNeverMergesPlanes)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(VpShapedFrameNeverMergesPlanes)
	{
		const ProbeResult vp = RunProbe(3);
		Report("VP shape (Y r32f + CbCr rg32f)", vp);
		Assert::IsTrue(vp.rendered, L"VP-shaped frame did not render");
		Assert::IsFalse(Contains(vp.createdFormats, "rg16hf"), L"#50 HIT: a half-float pair was created for VP's frame shape; see the log");
		Assert::IsTrue(Contains(vp.createdFormats, "rg32f") || Contains(vp.createdFormats, "rgba32f"), L"VP shape: no 32-bit float FBO created (fbo_float32 path not exercised, result inconclusive)");
		Assert::AreEqual(0, vp.mergeLines, L"VP's Y + CbCr frame produced 'Merging plane' lines");
	}
};
