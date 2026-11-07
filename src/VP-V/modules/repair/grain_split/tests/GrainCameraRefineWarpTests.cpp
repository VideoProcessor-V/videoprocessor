// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// K5-1 WARP test: the GLSL of GrainCameraRefine (gcr_prev_centre, plus the accessor it calls) on the libplacebo WARP device
// equals the CPU mirror (GrainCameraRefine::PrevCentreMirror) texel for texel. WARP unless VP_TEST_GPU=hardware
// (TargetLutGpuFixture). The camera-off case has no shader text at all (GlslText(false) is empty).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/repair/grain_split/GrainCameraRefine.h>
#include <VP-V/modules/motion/estimation/global_model/CameraAccessor.h>
#include <VP-V/modules/motion/estimation/global_model/CameraAccessorGlsl.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

namespace VideoProcessorTest
{
	namespace
	{
		void CheckGcr(bool ok, const std::string& what)
		{
			if (ok)
				return;
			Logger::WriteMessage((what + "\n").c_str());
			Assert::Fail(std::wstring(what.begin(), what.end()).c_str());
		}

		pl_tex GcrRgba32f(pl_gpu gpu, int w, int h, const float* data, bool storable)
		{
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | (storable ? PL_FMT_CAP_STORABLE : 0)));
			Assert::IsNotNull(fmt, L"no rgba32f format");
			pl_tex_params params{};
			params.w = w;
			params.h = h;
			params.format = fmt;
			params.sampleable = true;
			params.storable = storable;
			params.host_readable = storable;
			params.initial_data = data;
			pl_tex tex = pl_tex_create(gpu, &params);
			Assert::IsNotNull(tex, L"cannot create the texture");
			return tex;
		}

		pl_shader_desc GcrSampled(const char* name, pl_tex tex)
		{
			pl_shader_desc desc{};
			desc.desc.name = name;
			desc.desc.type = PL_DESC_SAMPLED_TEX;
			desc.binding.object = tex;
			desc.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
			desc.binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
			return desc;
		}

		pl_shader_desc GcrStorage(const char* name, pl_tex tex)
		{
			pl_shader_desc desc{};
			desc.desc.name = name;
			desc.desc.type = PL_DESC_STORAGE_IMG;
			desc.desc.access = PL_DESC_ACCESS_WRITEONLY;
			desc.binding.object = tex;
			return desc;
		}

		bool GcrRun(pl_dispatch dispatch, const char* header, const char* body, const pl_shader_desc* desc, int numDesc,
			const pl_shader_var* vars, int numVars, int w, int h)
		{
			pl_custom_shader custom{};
			custom.description = "VideoProcessor grain camera refine test";
			custom.header = header;
			custom.body = body;
			custom.input = PL_SHADER_SIG_NONE;
			custom.output = PL_SHADER_SIG_NONE;
			custom.descriptors = desc;
			custom.num_descriptors = numDesc;
			custom.variables = vars;
			custom.num_variables = numVars;
			custom.compute = true;
			custom.compute_group_size[0] = 8;
			custom.compute_group_size[1] = 8;
			pl_shader sh = pl_dispatch_begin(dispatch);
			if (!pl_shader_custom(sh, &custom))
			{
				pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			pl_dispatch_compute_params compute{};
			compute.shader = &sh;
			compute.dispatch_size[0] = (w + 7) / 8;
			compute.dispatch_size[1] = (h + 7) / 8;
			compute.dispatch_size[2] = 1;
			return pl_dispatch_compute(dispatch, &compute);
		}
	}

	TEST_CLASS(GrainCameraRefineWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(PrevCentreShaderMatchesTheCpuMirror)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PrevCentreShaderMatchesTheCpuMirror)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);

			// Every kind of block: Camera / Object / Unknown labels, model vectors, today's vectors.
			const int gw = 8, gh = 4;
			const size_t n = static_cast<size_t>(gw) * gh;
			const float kBlock = 16.0f;
			auto blocks = std::make_shared<CameraModel::BlockData>();
			blocks->gridW = gw;
			blocks->gridH = gh;
			blocks->blockSize = kBlock;
			blocks->label.assign(n, 0);
			blocks->resX.assign(n, 0.0f);
			blocks->resY.assign(n, 0.0f);
			blocks->modelX.assign(n, 0.0f);
			blocks->modelY.assign(n, 0.0f);
			blocks->objectId.assign(n, 0);
			blocks->tinyMover.assign(n, 0);
			blocks->excluded.assign(n, 0);
			blocks->absThresholdPx = 0.75f;
			blocks->relThreshold = 0.05f;
			std::vector<float> todays(n * 4, 0.0f), modelTex(n * 4, 0.0f);
			for (size_t i = 0; i < n; ++i)
			{
				const CameraModel::Label labels[4] = { CameraModel::Label::Camera, CameraModel::Label::Object,
					CameraModel::Label::Unknown, CameraModel::Label::Camera };
				const CameraModel::Label label = labels[i % 4];
				blocks->label[i] = static_cast<uint8_t>(label);
				blocks->modelX[i] = -12.0f + 0.41f * static_cast<float>(i);
				blocks->modelY[i] = 2.0f - 0.13f * static_cast<float>(i);
				// Today's vector: zero for an untrusted block, nonzero for others.
				todays[i * 4 + 0] = (i % 3 == 0) ? 0.0f : 0.5f * static_cast<float>(i % 5) - 1.0f;
				todays[i * 4 + 1] = (i % 3 == 0) ? 0.0f : 0.25f - 0.125f * static_cast<float>(i % 7);
				// The LabelPass output layout: model, |res|, label code.
				modelTex[i * 4 + 0] = blocks->modelX[i];
				modelTex[i * 4 + 1] = blocks->modelY[i];
				modelTex[i * 4 + 2] = 0.0f;
				modelTex[i * 4 + 3] = static_cast<float>(static_cast<int>(label));
			}
			CameraModel::CameraMotion rec;
			rec.valid = true;
			rec.reason = CameraModel::Reason::Ok;
			rec.blocks = blocks;

			pl_tex todaysTex = GcrRgba32f(gpu, gw, gh, todays.data(), false);
			pl_tex modelTexture = GcrRgba32f(gpu, gw, gh, modelTex.data(), false);
			std::vector<float> zero(n * 4, 0.0f);
			pl_tex outTex = GcrRgba32f(gpu, gw, gh, zero.data(), true);

			Assert::IsTrue(GrainCameraRefine::GlslText(false).empty(), L"a consumer that is off has no shader text");
			const std::string header = std::string(CameraModel::CameraFieldVectorGlsl()) + GrainCameraRefine::GlslText(true);
			static const char* const kBody = R"GLSL(
ivec2 blk = ivec2(gl_GlobalInvocationID.xy);
if (blk.x < camera_grid.x && blk.y < camera_grid.y) {
    vec2 t = texelFetch(test_todays, blk, 0).xy;
    vec2 c = (vec2(blk) + vec2(0.5)) * 16.0;
    bool comp;
    vec2 p = gcr_prev_centre(blk, c, t, comp);
    imageStore(test_out, blk, vec4(p, comp ? 1.0 : 0.0, 0.0));
}
)GLSL";

			struct Case { bool enabled; double confidence; const char* name; };
			const Case cases[] = {
				{ true, 0.95, "weight 1" },
				{ true, 0.75, "weight 0.5" },
				{ false, 0.95, "disabled (camera_enabled 0)" } };
			int compensatedSeen = 0, plainSeen = 0;
			for (const Case& cs : cases)
			{
				CameraModel::Policy p = CameraModel::PolicyFor(CameraModel::Consumer::GrainMap);
				p.enabled = cs.enabled;
				p.curve = CameraModel::BlendCurve::Linear;
				p.rateLimit = 1.0;
				rec.confidence = cs.confidence;
				CameraModel::BlendState state;
				state.Update(p, &rec);
				const CameraModel::AccessorConstants ac = CameraModel::MakeAccessorConstants(p, state, &rec);
				const int enabled = ac.enabled, prefer = ac.prefer;
				const float weight = ac.weight, absThr = ac.absThr, relThr = ac.relThr;
				const int grid[2] = { ac.gridW > 0 ? ac.gridW : gw, ac.gridH > 0 ? ac.gridH : gh };
				const pl_shader_var vars[6] = { { pl_var_int("camera_enabled"), &enabled, true }, { pl_var_float("camera_weight"), &weight, true },
					{ pl_var_int("camera_prefer"), &prefer, true }, { pl_var_float("camera_abs_thr"), &absThr, true },
					{ pl_var_float("camera_rel_thr"), &relThr, true }, { pl_var_ivec2("camera_grid"), grid, true } };
				const pl_shader_desc desc[3] = { GcrSampled("camera_model", modelTexture), GcrSampled("test_todays", todaysTex),
					GcrStorage("test_out", outTex) };
				CheckGcr(GcrRun(dispatch, header.c_str(), kBody, desc, 3, vars, 6, gw, gh), std::string(cs.name) + ": the shader failed");
				std::vector<float> got(n * 4);
				pl_tex_transfer_params d{};
				d.tex = outTex;
				d.ptr = got.data();
				Assert::IsTrue(pl_tex_download(gpu, &d), L"the texture is not host-readable");
				int mismatches = 0;
				for (size_t i = 0; i < n; ++i)
				{
					const int bx = static_cast<int>(i % gw), by = static_cast<int>(i / gw);
					float px = 0, py = 0;
					const bool comp = GrainCameraRefine::PrevCentreMirror(p, state, &rec, bx, by, (bx + 0.5f) * kBlock,
						(by + 0.5f) * kBlock, todays[i * 4], todays[i * 4 + 1], px, py);
					if (comp)
						++compensatedSeen;
					else
						++plainSeen;
					const bool okFlag = (got[i * 4 + 2] > 0.5f) == comp;
					const bool okPos = std::fabs(got[i * 4] - px) <= 1e-5f * std::max(std::fabs(px), 1.0f) &&
						std::fabs(got[i * 4 + 1] - py) <= 1e-5f * std::max(std::fabs(py), 1.0f);
					if (!okFlag || !okPos)
						++mismatches;
				}
				CheckGcr(mismatches == 0, std::string(cs.name) + ": shader and CPU mirror differ on " + std::to_string(mismatches) + " blocks");
			}
			CheckGcr(compensatedSeen > 0 && plainSeen > 0, "the grid must reach both the camera and the plain rule");
			pl_tex_destroy(gpu, &todaysTex);
			pl_tex_destroy(gpu, &modelTexture);
			pl_tex_destroy(gpu, &outTex);
			pl_dispatch_destroy(&dispatch);
		}
	};
}
