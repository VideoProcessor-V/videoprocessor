#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <VP-V/segments/OutputSegments.h>
#include <VP-V/segments/OutputSegmentsMerge.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutStage.h>
#include <VP-V/modules/drive/led_measure/LedMeasurementHook.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>
#include <VP-V/modules/output/dither/SigmaDeltaDomain.h>
#include <VP-V/modules/motion/consumers/OcclusionMaskHook.h>
#include <VP-V/core/vprenderer/HookSegment.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/shaders/custom.h>

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// GPU fixture for the output segments (P7-06: Category "GpuWarp", runs on D3D11 WARP by default via
// ExtendedRangeGpuProbe::TestDeviceParams, or on hardware with VP_TEST_GPU=hardware).
//
// It renders a grey ramp with BTB (code 4) and WTW (code 1019) columns through VP's real S2
// stages (the SDR tone shape and LED compensation GLSL files from shaders\, the LED measurement
// hook and the VP calibration LUT stage with an affine 17^3 LUT):
//   1. commit 1: today's hook list vs the S2 segment's list -> 0 codes (byte-identical);
//   2. commit 2: the separate list vs the merged list (one PRE_OUTPUT hook via HookSegment)
//      -> at most 1 code at 10 bits, and the BTB/WTW columns unchanged.
namespace OutputSegmentsGpuTestsNs
{
	using PipelineSlots::Id;
	using ExtendedRangeGpuProbe::ToWide;

	bool AppendColorBody(pl_shader sh, const char* body, int outputW = 0, int outputH = 0)
	{
		pl_custom_shader cs{};
		cs.input = PL_SHADER_SIG_COLOR;
		cs.output = PL_SHADER_SIG_COLOR;
		cs.output_w = outputW;
		cs.output_h = outputH;
		cs.body = body;
		return pl_shader_custom(sh, &cs);
	}

	inline void RectOutputSize(const pl_rect2df& rect, int& outW, int& outH)
	{
		outW = static_cast<int>(std::lround(std::fabs(rect.x1 - rect.x0)));
		outH = static_cast<int>(std::lround(std::fabs(rect.y1 - rect.y0)));
	}

	std::string ShaderDir()
	{
		std::string file = __FILE__;   // ...\src\VP-V\tests\OutputSegmentsGpuTests.cpp
		for (int up = 0; up < 4; ++up)
			file = file.substr(0, file.find_last_of("\\/"));
		return file + "\\shaders\\";
	}

	CustomHookChain::Loader RealLoader(pl_gpu gpu)
	{
		return {
			[](const std::string& name, std::string& source, std::string& reason)
			{
				std::ifstream in(ShaderDir() + name, std::ios::binary);
				if (!in) { reason = "cannot open " + name; return false; }
				std::stringstream ss;
				ss << in.rdbuf();
				source = ss.str();
				return true;
			},
			[gpu](const std::string& source) { return pl_mpv_user_shader_parse(gpu, source.c_str(), source.size()); },
			[](const pl_hook*& hook) { pl_mpv_user_shader_destroy(&hook); }
		};
	}

	std::vector<float> AffineLut(int n)
	{
		std::vector<float> d(static_cast<size_t>(n) * n * n * 3);
		size_t k = 0;
		for (int b = 0; b < n; ++b)
			for (int g = 0; g < n; ++g)
				for (int r = 0; r < n; ++r)
				{
					d[k++] = 0.02f + 0.95f * r / (n - 1);
					d[k++] = 0.02f + 0.95f * g / (n - 1);
					d[k++] = 0.02f + 0.95f * b / (n - 1);
				}
		return d;
	}

	ConfiguredShaderRule Rule(const char* name, const char* file)
	{
		ConfiguredShaderRule r;
		r.name = name;
		r.label = name;
		r.filename = file;
		return r;
	}

	bool IsLibplaceboSlowTimingNote(std::string line)
	{
		while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
			line.pop_back();
		static const std::string slow = "(slow!)";
		return line.compare(0, 6, "Spent ") == 0 && line.find(" ms ") != std::string::npos &&
			line.size() >= slow.size() && line.compare(line.size() - slow.size(), slow.size(), slow) == 0;
	}

	std::string WithoutLibplaceboTimingNotes(const std::string& log, bool allowPreOutputBug = false)
	{
		std::string remaining;
		std::istringstream lines(log);
		for (std::string entry; std::getline(lines, entry);)
		{
			if (IsLibplaceboSlowTimingNote(entry))
				continue;
			if (allowPreOutputBug && entry.find("Attempted to modify an immutable shader!") != std::string::npos)
				continue;
			remaining += entry + "\n";
		}
		return remaining;
	}

	struct ScopedWarpRig
	{
		// Forward lifetime order: btbWtwGuard -> capturedLog -> log -> d3d -> renderer.
		// Reverse unwinding destroys renderer -> d3d -> detaches & destroys log -> capturedLog -> restores switch.
		ExtendedRangeGpuProbe::ScopedLimitedRangeBtbWtw btbWtwGuard{ true };
		std::string capturedLog;
		pl_log log = nullptr;
		pl_d3d11 d3d = nullptr;
		pl_gpu gpu = nullptr;
		pl_renderer renderer = nullptr;

		explicit ScopedWarpRig(bool logDeviceName = true)
		{
			pl_log_params logParams{};
			logParams.log_level = PL_LOG_WARN;
			logParams.log_priv = &capturedLog;
			logParams.log_cb = [](void* priv, enum pl_log_level, const char* msg) {
				if (priv && msg)
					*static_cast<std::string*>(priv) += std::string(msg) + "\n";
			};
			log = pl_log_create(PL_API_VER, &logParams);
			Assert::IsNotNull(log, L"Could not create pl_log");
			std::string device;
			const pl_d3d11_params deviceParams = ExtendedRangeGpuProbe::TestDeviceParams(&device);
			if (logDeviceName)
				Logger::WriteMessage(("GPU tests on: " + device + "\n").c_str());
			d3d = pl_d3d11_create(log, &deviceParams);
			Assert::IsNotNull(d3d, L"Could not create the libplacebo test device");
			gpu = d3d->gpu;
			renderer = pl_renderer_create(log, gpu);
			Assert::IsNotNull(renderer, L"Could not create pl_renderer");
		}

		~ScopedWarpRig()
		{
			pl_renderer_destroy(&renderer);
			pl_d3d11_destroy(&d3d);
			gpu = nullptr;
			if (log)
			{
				pl_log_params silent{};
				silent.log_level = PL_LOG_NONE;
				pl_log_update(log, &silent);
				pl_log_destroy(&log);
			}
		}

		void AssertCleanLog(bool allowPreOutputBug = true) const
		{
			const std::string remaining = WithoutLibplaceboTimingNotes(capturedLog, allowPreOutputBug);
			Assert::IsTrue(remaining.empty(), ToWide("libplacebo logged a warning or error: " + remaining).c_str());
		}

		ScopedWarpRig(const ScopedWarpRig&) = delete;
		ScopedWarpRig& operator=(const ScopedWarpRig&) = delete;
	};

	struct ScopedPlTex
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		ScopedPlTex(pl_gpu g, pl_tex t) noexcept : gpu(g), tex(t) {}
		~ScopedPlTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		pl_tex get() const noexcept { return tex; }
		ScopedPlTex(const ScopedPlTex&) = delete;
		ScopedPlTex& operator=(const ScopedPlTex&) = delete;
	};

	struct ScopedCalLutRelease
	{
		CalibrationLutStage::Hook& lut;
		pl_gpu gpu = nullptr;
		ScopedCalLutRelease(CalibrationLutStage::Hook& h, pl_gpu g) noexcept : lut(h), gpu(g) {}
		~ScopedCalLutRelease() { lut.Release(gpu); }
		ScopedCalLutRelease(const ScopedCalLutRelease&) = delete;
		ScopedCalLutRelease& operator=(const ScopedCalLutRelease&) = delete;
	};

	struct ScopedMeasureRelease
	{
		LedDrive::MeasurementHook& measure;
		explicit ScopedMeasureRelease(LedDrive::MeasurementHook& m) noexcept : measure(m) {}
		~ScopedMeasureRelease() { measure.Release(); }
		ScopedMeasureRelease(const ScopedMeasureRelease&) = delete;
		ScopedMeasureRelease& operator=(const ScopedMeasureRelease&) = delete;
	};

	struct ScopedRunnerRelease
	{
		HookSegment::Runner& runner;
		explicit ScopedRunnerRelease(HookSegment::Runner& r) noexcept : runner(r) {}
		~ScopedRunnerRelease() { runner.Release(); }
		ScopedRunnerRelease(const ScopedRunnerRelease&) = delete;
		ScopedRunnerRelease& operator=(const ScopedRunnerRelease&) = delete;
	};

	struct ScopedMergerRelease
	{
		OutputSegments::Merger& merger;
		explicit ScopedMergerRelease(OutputSegments::Merger& m) noexcept : merger(m) {}
		~ScopedMergerRelease() { merger.Release(); }
		ScopedMergerRelease(const ScopedMergerRelease&) = delete;
		ScopedMergerRelease& operator=(const ScopedMergerRelease&) = delete;
	};

	TEST_CLASS(OutputSegmentsGpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(OutputSegmentsGpuSeparateIsByteIdenticalMergedWithinOneCode)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OutputSegmentsGpuSeparateIsByteIdenticalMergedWithinOneCode)
		{
			ScopedWarpRig rig;
			pl_gpu gpu = rig.gpu;
			pl_renderer renderer = rig.renderer;
			{
				CustomHookChain::Chain tone(RealLoader(gpu)), dv(RealLoader(gpu)), comp(RealLoader(gpu));
				tone.Configure({ Rule("sdr_tone_shape", "SDR tone shape.glsl") });
				comp.Configure({ Rule("led_compensation", "LED compensation.glsl") });
				CustomHookChain::TemplateValues values;
				values.outputWidth = 11 * 32;
				values.outputHeight = 16;
				tone.Ensure(values);
				comp.Ensure(values);
				LedDrive::MeasurementHook measure;
				ScopedMeasureRelease measureGuard(measure);
				CalibrationLutStage::Hook lut;
				ScopedCalLutRelease lutGuard(lut, gpu);
				const std::vector<float> lutData = AffineLut(17);
				pl_custom_lut customLut{};
				customLut.signature = 0x5347;
				customLut.size[0] = customLut.size[1] = customLut.size[2] = 17;
				customLut.data = lutData.data();
				lut.SetLut(&customLut);

				OutputSegments::ColourFrame f;
				f.toneShape = true;
				f.tone = { 1.2, 0.6, 0.8, 2.2, 0.0 };
				f.ledBlock = true;
				f.ledMeasure = true;
				f.ledCompensation = true;
				f.compensation.gain = 1.4;
				f.compensation.boost = 1.03;
				f.calibrationLut = true;
				std::vector<const pl_hook*> user;
				f.userPreOutput = &user;

				// Today's assembly (the same modules, in the order RenderLocked pushes them).
				std::vector<const pl_hook*> legacy;
				tone.Collect(false, legacy);
				legacy.push_back(measure.Hook());
				comp.Collect(false, legacy);
				legacy.push_back(lut.Get());
				// The segment's list (sets the same parameters on the same hooks).
				std::vector<const pl_hook*> segmentList;
				OutputSegments::OutputColourSegment s2(tone, dv, measure, comp, lut);
				PipelineSlots::Registry registry;
				s2.Collect(f, registry, segmentList, [](size_t, Id) {});
				Assert::AreEqual<size_t>(4, segmentList.size(), L"TD-17: all 4 S2 hooks (tone, measure, comp, lut) must load");
				Assert::IsTrue(segmentList == legacy, L"commit 1: the segment's hook list differs from today's");

				const std::vector<int> codes = { 4, 16, 40, 64, 100, 300, 600, 900, 940, 980, 1019 };
				const ExtendedRangeGpuProbe::Planes planes = ExtendedRangeGpuProbe::Greys(codes, 32, 16);
				ExtendedRangeGpuProbe::Case c;
				c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				c.extraHooks = legacy;
				const ExtendedRangeGpuProbe::Result separate = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
				c.extraHooks = segmentList;
				const ExtendedRangeGpuProbe::Result moved = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
				Assert::IsTrue(separate.ok && moved.ok, ToWide(separate.error + " / " + moved.error).c_str());
				Assert::AreEqual(0, ExtendedRangeGpuProbe::Compare(separate, moved).max, L"commit 1 must be byte-identical");

				// Note (audit M5): this commit-1 render comparison adds little, since the lists are already
				// asserted equal above; the list equality IS the byte-identity proof. It stays as a smoke
				// test of the segment's parameters on the real shaders.

				// Commit 2: one PRE_OUTPUT hook, internal hand-offs. Both output-pass formats: the fork's
				// output_fbo_float32 on (rgba32f) and off (libplacebo's default), audit M1: the merged
				// hand-offs must take libplacebo's own format either way.
				HookSegment::Runner runner(gpu);
				ScopedRunnerRelease runnerGuard(runner);
				runner.SetSampleEvery(1);
				for (int outputFloat32 = 1; outputFloat32 >= 0; --outputFloat32)
				{
					c.outputFloat32 = outputFloat32 != 0;
					c.extraHooks.clear();
					const ExtendedRangeGpuProbe::Result unhooked = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
					c.extraHooks = legacy;
					const ExtendedRangeGpuProbe::Result base = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
					std::vector<const pl_hook*> merged;
					runner.Fuse(segmentList, merged, [&](const pl_hook* h) { return s2.Member(h); });
					Assert::AreEqual<size_t>(1, merged.size(), L"the S2 run must become one hook");
					c.extraHooks = merged;
					const ExtendedRangeGpuProbe::Result one = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
					Assert::IsTrue(unhooked.ok && base.ok && one.ok, ToWide(unhooked.error + " / " + base.error + " / " + one.error).c_str());
					Assert::IsTrue(ExtendedRangeGpuProbe::Compare(unhooked, one).max > 20,
						L"TD-17 negative control: S2 merged output must measurably diverge from unhooked baseline (> 20 codes)");
					Assert::IsTrue(runner.TakeFailures().empty(), L"an inner stage failed in the merged hook");
					const pl_render_errors errors = pl_renderer_get_errors(renderer);
					Assert::IsTrue(runner.DisabledRuns(&errors).empty(), L"libplacebo disabled the merged hook (audit H2)");
					const ExtendedRangeGpuProbe::Difference d = ExtendedRangeGpuProbe::Compare(base, one);
					const std::vector<int> a = ExtendedRangeGpuProbe::Columns(base, int(codes.size()), 1.0);
					const std::vector<int> b = ExtendedRangeGpuProbe::Columns(one, int(codes.size()), 1.0);
					const std::string text = std::string(outputFloat32 ? "output fp32: " : "output default: ") +
						"separate " + ExtendedRangeGpuProbe::Join(a) + " | merged " + ExtendedRangeGpuProbe::Join(b) +
						" | max " + std::to_string(d.max) + " mean " + std::to_string(d.mean);
					Logger::WriteMessage(text.c_str());
					Assert::IsTrue(d.max <= 1, ToWide("commit 2 tolerance (<= 1 code): " + text).c_str());
					Assert::AreEqual(a.front(), b.front(), ToWide("BTB column changed: " + text).c_str());
					Assert::AreEqual(a.back(), b.back(), ToWide("WTW column changed: " + text).c_str());
				}
				// S3 merged coverage (CS-E4): see OutputSegmentsGpuMergedS3SigmaDeltaMatchesSeparate below.
			}
			rig.AssertCleanLog(true);
		}

		// CS-E4: merged S3 (OutputFinishSegment: encoding repair + occlusion mask + real sigma-delta)
		// keeps dither last, runs without disabled hooks/failures, and matches the separate S3 chain.
		BEGIN_TEST_METHOD_ATTRIBUTE(OutputSegmentsGpuMergedS3SigmaDeltaMatchesSeparate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OutputSegmentsGpuMergedS3SigmaDeltaMatchesSeparate)
		{
			ScopedWarpRig rig;
			pl_gpu gpu = rig.gpu;
			pl_renderer renderer = rig.renderer;
			{
				const int w = 11 * 32;
				const int h = 16;
				CustomHookChain::Chain sigma(RealLoader(gpu));
				sigma.Configure({ Rule("temporal_sigma_delta", "Temporal sigma-delta.glsl") });
				CustomHookChain::TemplateValues values;
				values.outputWidth = w;
				values.outputHeight = h;
				sigma.Ensure(values);

				// Texture-input PL_HOOK_PRE_OUTPUT hook so OutputFinishSegment::Repair actively triggers (TD-17).
				CalibrationLutStage::Hook lut;
				ScopedCalLutRelease lutGuard(lut, gpu);
				const std::vector<float> lutData = AffineLut(17);
				pl_custom_lut customLut{};
				customLut.signature = 0x5349;
				customLut.size[0] = customLut.size[1] = customLut.size[2] = 17;
				customLut.data = lutData.data();
				lut.SetLut(&customLut);

				// Real R8_UNORM occlusion mask texture (left half 0 = occluded, right half 255 = seen) + all-255 control.
				pl_fmt r8 = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 8, 8, PL_FMT_CAP_SAMPLEABLE);
				Assert::IsNotNull(r8, L"R8_UNORM sampleable format required for occlusion mask");
				const int maskW = (w + 15) / 16;
				const int maskH = (h + 15) / 16;
				std::vector<uint8_t> splitMaskData(static_cast<size_t>(maskW) * maskH, 255u);
				for (int my = 0; my < maskH; ++my)
					for (int mx = 0; mx < maskW / 2; ++mx)
						splitMaskData[static_cast<size_t>(my) * maskW + mx] = 0u;
				std::vector<uint8_t> allSeenMaskData(static_cast<size_t>(maskW) * maskH, 255u);
				pl_tex_params mp{};
				mp.w = maskW;
				mp.h = maskH;
				mp.format = r8;
				mp.sampleable = true;
				mp.initial_data = splitMaskData.data();
				ScopedPlTex maskTex(gpu, pl_tex_create(gpu, &mp));
				Assert::IsNotNull(maskTex.get(), L"Could not upload split occlusion mask texture");
				mp.initial_data = allSeenMaskData.data();
				ScopedPlTex allSeenMaskTex(gpu, pl_tex_create(gpu, &mp));
				Assert::IsNotNull(allSeenMaskTex.get(), L"Could not upload all-seen occlusion mask texture");

				OutputEncodingRepair::Hook repair;
				OcclusionMask::Hook mask;
				const pl_rect2df frameRect{ 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
				mask.SetFrame(maskTex.get(), frameRect, frameRect);
				OutputSegments::OutputFinishSegment s3(repair, mask);
				PipelineSlots::Registry registry;

				std::vector<const pl_hook*> separateHooks;
				separateHooks.push_back(lut.Get());
				sigma.Collect(false, separateHooks);
				Assert::AreEqual<size_t>(2, separateHooks.size(), L"Temporal sigma-delta.glsl must load alongside PRE_OUTPUT lut");
				const pl_hook* sigmaHook = separateHooks[1];

				pl_color_repr targetRepr{};
				targetRepr.sys = PL_COLOR_SYSTEM_RGB;
				targetRepr.levels = PL_COLOR_LEVELS_LIMITED;
				targetRepr.bits.sample_depth = 10;
				targetRepr.bits.color_depth = 10;

				SigmaDeltaDomain::Domain domain{};
				domain.supported = true;
				domain.full = false;
				domain.sample = 10;
				domain.color = 10;

				s3.BeginFrame();
				const OutputSegments::DitherPrep prep = s3.PrepareDither(separateHooks, domain, true, registry);
				Assert::IsTrue(prep.found && !prep.domainDropped && !prep.slotOff, L"sigma-delta prepared");
				const size_t ditherIdx = s3.MarkMask(separateHooks, true, false, 1.0);
				Assert::IsTrue(ditherIdx < separateHooks.size(), L"sigma-delta located before mask insert");
				s3.InsertMask(separateHooks, ditherIdx);
				s3.KeepDitherLast(separateHooks, false);
#if PL_API_VER < 377
				Assert::IsTrue(s3.Repair(separateHooks, nullptr, PL_LUT_UNKNOWN, targetRepr),
					L"TD-17: S3 Repair must insert OutputEncodingRepair for texture-input PRE_OUTPUT lut");
				Assert::AreEqual<size_t>(4, separateHooks.size(), L"S3 separate list must hold repair, lut, mask, and sigma-delta");
				Assert::IsTrue(s3.Member(repair.Get()) && s3.Member(mask.Get()) && s3.Member(sigmaHook),
					L"repair, mask, and sigma-delta are all S3 members");
#else
				Assert::IsFalse(s3.Repair(separateHooks, nullptr, PL_LUT_UNKNOWN, targetRepr),
					L"TD-17: PL_API_VER >= 377 must not insert OutputEncodingRepair for texture-input PRE_OUTPUT lut");
				Assert::AreEqual<size_t>(3, separateHooks.size(), L"S3 separate list must hold lut, mask, and sigma-delta");
				Assert::IsTrue(!s3.Member(repair.Get()) && s3.Member(mask.Get()) && s3.Member(sigmaHook),
					L"mask and sigma-delta are S3 members while repair is uninserted at PL_API_VER >= 377");
#endif
				Assert::IsTrue(separateHooks.back() == sigmaHook, L"dither must remain last at OUTPUT");
				Assert::AreEqual(std::string("encoding_repair"), std::string(s3.StageName(repair.Get())));
				Assert::AreEqual(std::string("occlusion_mask"), std::string(s3.StageName(mask.Get())));
				Assert::AreEqual(std::string("sigma_delta"), std::string(s3.StageName(sigmaHook)));

				const std::vector<int> codes = { 4, 16, 40, 64, 100, 300, 600, 900, 940, 980, 1019 };
				const ExtendedRangeGpuProbe::Planes planes = ExtendedRangeGpuProbe::Greys(codes, 32, 16);
				ExtendedRangeGpuProbe::Case c;
				c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				c.outputFloat32 = true;
				c.extraHooks = separateHooks;
				const ExtendedRangeGpuProbe::Result separate = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
				Assert::IsTrue(mask.Applied() > 0u, L"TD-17: OcclusionMask::Hook must execute on separate S3 render");
				Assert::AreEqual(0ull, mask.Failed(), L"OcclusionMask::Hook must not fail");

				HookSegment::Runner runner(gpu);
				ScopedRunnerRelease runnerGuard(runner);
				runner.SetSampleEvery(1);
				std::vector<const pl_hook*> merged;
				runner.Fuse(separateHooks, merged, [&](const pl_hook* h) { return s3.Member(h); });
				Assert::AreEqual<size_t>(2, merged.size(), L"S3 OUTPUT hooks must fuse into 1 hook alongside PRE_OUTPUT lut");
				Assert::AreEqual<size_t>(1, runner.MergedCount(), L"S3 OUTPUT hooks must fuse into one merged hook");
				c.extraHooks = merged;
				const unsigned long long appliedBeforeMerged = mask.Applied();
				const ExtendedRangeGpuProbe::Result one = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
				Assert::IsTrue(mask.Applied() > appliedBeforeMerged, L"TD-17: OcclusionMask::Hook must execute inside merged S3 hook");
				Assert::IsTrue(separate.ok && one.ok, ToWide(separate.error + " / " + one.error).c_str());
				Assert::IsTrue(runner.TakeFailures().empty(), L"an S3 inner stage failed in the merged hook");
				const pl_render_errors errors = pl_renderer_get_errors(renderer);
				Assert::IsTrue(runner.DisabledRuns(&errors).empty(), L"libplacebo disabled the merged S3 hook");
				const ExtendedRangeGpuProbe::Difference d = ExtendedRangeGpuProbe::Compare(separate, one);
				const std::vector<int> a = ExtendedRangeGpuProbe::Columns(separate, int(codes.size()), 1.0);
				const std::vector<int> b = ExtendedRangeGpuProbe::Columns(one, int(codes.size()), 1.0);
				const std::string text = "S3 separate " + ExtendedRangeGpuProbe::Join(a) + " | merged " +
					ExtendedRangeGpuProbe::Join(b) + " | max " + std::to_string(d.max) + " mean " + std::to_string(d.mean);
				Logger::WriteMessage((text + "\n").c_str());
				Assert::IsTrue(d.max <= 2, ToWide("S3 merged vs separate within 2 codes (dither tolerance): " + text).c_str());
				Assert::IsTrue(std::abs(a.front() - b.front()) <= 1, ToWide("S3 BTB column preserved: " + text).c_str());
				Assert::IsTrue(std::abs(a.back() - b.back()) <= 1, ToWide("S3 WTW column preserved: " + text).c_str());

				// TD-17 negative control: compare left-half occluded (0) vs all-seen (255) mask over 4 refreshes
				// on the same fractional LUT ramp to verify occlusion mask actively suppresses dither carry.
				std::vector<ExtendedRangeGpuProbe::Result> occludedFrames, allSeenFrames;
				mask.SetFrame(maskTex.get(), frameRect, frameRect);
				for (int f = 0; f < 4; ++f)
				{
					const ExtendedRangeGpuProbe::Result r = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
					Assert::IsTrue(r.ok, ToWide(r.error).c_str());
					occludedFrames.push_back(r);
				}
				mask.SetFrame(allSeenMaskTex.get(), frameRect, frameRect);
				for (int f = 0; f < 4; ++f)
				{
					const ExtendedRangeGpuProbe::Result r = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
					Assert::IsTrue(r.ok, ToWide(r.error).c_str());
					allSeenFrames.push_back(r);
				}
				int leftHalfDiff = 0;
				for (size_t f = 1; f < occludedFrames.size(); ++f)
				{
					for (int y = 0; y < h; ++y)
						for (int x = 0; x < (maskW / 2) * 16; ++x)
						{
							const size_t idx = static_cast<size_t>(y) * w + x;
							const int gOcc = static_cast<int>((occludedFrames[f].pixels[idx] >> 10) & 1023u);
							const int gSeen = static_cast<int>((allSeenFrames[f].pixels[idx] >> 10) & 1023u);
							if (gOcc != gSeen) ++leftHalfDiff;
						}
				}
				Assert::IsTrue(leftHalfDiff > 0,
					L"TD-17 negative control: occluded left half (mask=0) must differ in dither carry from all-255 mask");
			}
			rig.AssertCleanLog(true);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OutputMergerDeviceLossAndRecreationAbandonsDeadGpuOnNullOrNewGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OutputMergerDeviceLossAndRecreationAbandonsDeadGpuOnNullOrNewGpu)
		{
			struct ScopedLog { pl_log l = nullptr; ~ScopedLog() { if (l) pl_log_destroy(&l); } };
			struct ScopedD3d { pl_d3d11 d = nullptr; ~ScopedD3d() { if (d) pl_d3d11_destroy(&d); } };
			struct ScopedRenderer { pl_renderer r = nullptr; ~ScopedRenderer() { if (r) pl_renderer_destroy(&r); } };

			pl_log_params logParams{};
			logParams.log_level = PL_LOG_NONE;
			ScopedLog logGuard{ pl_log_create(PL_API_VER, &logParams) };
			Assert::IsNotNull(logGuard.l);

			std::string device;
			const pl_d3d11_params deviceParams = ExtendedRangeGpuProbe::TestDeviceParams(&device);
			const std::vector<int> codes = { 64, 256, 512, 768, 940 };
			const ExtendedRangeGpuProbe::Planes planes = ExtendedRangeGpuProbe::Greys(codes, 16, 16);

			// Synthetic PL_HOOK_SIG_COLOR hook pair so HookSegment::Runner populates pooled pl_tex + pl_timer.
			auto makeColorHook = [](uint64_t sig, const char* expr) -> pl_hook {
				pl_hook h{};
				h.stages = PL_HOOK_PRE_OUTPUT;
				h.input = PL_HOOK_SIG_COLOR;
				h.signature = sig;
				h.priv = const_cast<char*>(expr);
				h.hook = [](void* priv, const pl_hook_params* params) -> pl_hook_res {
					pl_hook_res r{};
					r.output = PL_HOOK_SIG_COLOR;
					r.sh = params->sh;
					r.repr = params->repr;
					r.color = params->color;
					r.components = params->components;
					int outW = 0, outH = 0;
					RectOutputSize(params->rect, outW, outH);
					if (!AppendColorBody(params->sh, static_cast<const char*>(priv), outW, outH))
					{
						r.failed = true;
						r.output = PL_HOOK_SIG_NONE;
					}
					return r;
				};
				return h;
			};

			pl_hook hA = makeColorHook(0xA101, "color.rgb = color.rgb * 0.98 + vec3(0.01);");
			pl_hook hB = makeColorHook(0xA102, "color.rgb = color.rgb * 0.99 + vec3(0.005);");

			// Step 1: Create device A, render merged frame with both OutputSegments::Merger and HookSegment::Runner.
			ScopedD3d d3dA{ pl_d3d11_create(logGuard.l, &deviceParams) };
			Assert::IsNotNull(d3dA.d, L"Could not create WARP device A");
			pl_gpu gpuA = d3dA.d->gpu;

			struct ScopedMeasurementCleanup
			{
				LedDrive::MeasurementHook* m = nullptr;
				pl_d3d11* d = nullptr;
				~ScopedMeasurementCleanup()
				{
					if (!m)
						return;
					if (d && *d)
						m->Release();
					else
						m->ForgetGpuHandles();
				}
			};
			struct ScopedLutCleanup
			{
				CalibrationLutStage::Hook* l = nullptr;
				pl_d3d11* d = nullptr;
				~ScopedLutCleanup()
				{
					if (l)
						l->Release((d && *d) ? (*d)->gpu : nullptr);
				}
			};

			CustomHookChain::Chain toneA(RealLoader(gpuA)), dvA(RealLoader(gpuA)), compA(RealLoader(gpuA));
			LedDrive::MeasurementHook measureA;
			ScopedMeasurementCleanup measureAGuard{ &measureA, &d3dA.d };
			CalibrationLutStage::Hook lutA;
			ScopedLutCleanup lutAGuard{ &lutA, &d3dA.d };
			const std::vector<float> lutData = AffineLut(17);
			pl_custom_lut customLut{};
			customLut.signature = 0x5351;
			customLut.size[0] = customLut.size[1] = customLut.size[2] = 17;
			customLut.data = lutData.data();
			lutA.SetLut(&customLut);

			OutputSegments::OutputColourSegment s2A(toneA, dvA, measureA, compA, lutA);
			OutputEncodingRepair::Hook repairA;
			OcclusionMask::Hook maskA;
			OutputSegments::OutputFinishSegment s3A(repairA, maskA);
			OutputSegments::Merger mergerA(gpuA, s2A, s3A);
			HookSegment::Runner runnerDead(gpuA);
			runnerDead.SetSampleEvery(1);

			{
				ScopedRenderer rendA{ pl_renderer_create(logGuard.l, gpuA) };
				Assert::IsNotNull(rendA.r);
				std::vector<const pl_hook*> merged;
				runnerDead.Fuse({ &hA, &hB }, merged, [](const pl_hook*) { return true; });
				Assert::AreEqual<size_t>(1, merged.size());

				ExtendedRangeGpuProbe::Case c;
				c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				c.outputFloat32 = true;
				c.extraHooks = merged;
				const ExtendedRangeGpuProbe::Result r1 = ExtendedRangeGpuProbe::Render(gpuA, rendA.r, planes, c);
				Assert::IsTrue(r1.ok, ToWide(r1.error).c_str());

				// Also populate mergerA's internal runner via a merged render on gpuA.
				PipelineSlots::Registry regA;
				FallbackStatus::Registry fbA;
				mergerA.Configure(regA, true, 1, fbA);
				std::vector<const pl_hook*> s2Hooks;
				OutputSegments::ColourFrame cf{};
				cf.ledBlock = true;
				cf.ledMeasure = true;
				cf.calibrationLut = true;
				std::vector<const pl_hook*> emptyUser;
				cf.userPreOutput = &emptyUser;
				s2A.Collect(cf, regA, s2Hooks, [](size_t, Id) {});
				std::vector<const pl_hook*> m2Hooks;
				mergerA.Runner().SetSampleEvery(1);
				mergerA.Runner().Fuse(s2Hooks, m2Hooks, [&](const pl_hook* h) { return s2A.Member(h); });
				c.extraHooks = m2Hooks;
				const ExtendedRangeGpuProbe::Result r2 = ExtendedRangeGpuProbe::Render(gpuA, rendA.r, planes, c);
				Assert::IsTrue(r2.ok, ToWide(r2.error).c_str());
				lutA.Release(gpuA);
			}

			// Step 2: Create device B BEFORE destroying d3dA so Windows LFH cannot reuse gpuA's address for gpuB.
			ScopedD3d d3dB{ pl_d3d11_create(logGuard.l, &deviceParams) };
			Assert::IsNotNull(d3dB.d, L"Could not create WARP device B");
			pl_gpu gpuB = d3dB.d->gpu;
			Assert::IsTrue(gpuB != gpuA, L"live device B must have a distinct pl_gpu pointer from device A");

			// Dead-device teardown for MeasurementHook before d3dA dies (prevents ~MeasurementHook UAF on freed gpuA),
			// while mergerA and runnerDead retain stale gpuA handles across pl_d3d11_destroy(&d3dA.d).
			measureA.ForgetGpuHandles();
			pl_d3d11_destroy(&d3dA.d);

			mergerA.Release(gpuB);
			runnerDead.Release(nullptr);
			Assert::IsNull(mergerA.Gpu(), L"mergerA.Release(gpuB) must abandon stale gpuA and clear gpu");
			Assert::IsNull(runnerDead.Gpu(), L"runnerDead.Release(nullptr) must abandon stale gpuA and clear gpu");

			// Step 3: Populate a second Merger on gpuB, destroy d3dB, and test Merger::Release(nullptr) dead-device path.
			CustomHookChain::Chain toneB(RealLoader(gpuB)), dvB(RealLoader(gpuB)), compB(RealLoader(gpuB));
			LedDrive::MeasurementHook measureB;
			ScopedMeasurementCleanup measureBGuard{ &measureB, &d3dB.d };
			CalibrationLutStage::Hook lutB;
			ScopedLutCleanup lutBGuard{ &lutB, &d3dB.d };
			lutB.SetLut(&customLut);
			OutputSegments::OutputColourSegment s2B(toneB, dvB, measureB, compB, lutB);
			OutputEncodingRepair::Hook repairB;
			OcclusionMask::Hook maskB;
			OutputSegments::OutputFinishSegment s3B(repairB, maskB);
			OutputSegments::Merger mergerDead(gpuB, s2B, s3B);
			{
				ScopedRenderer rendB{ pl_renderer_create(logGuard.l, gpuB) };
				Assert::IsNotNull(rendB.r);
				PipelineSlots::Registry regB;
				FallbackStatus::Registry fbB;
				mergerDead.Configure(regB, true, 1, fbB);
				std::vector<const pl_hook*> s2HooksB;
				OutputSegments::ColourFrame cfB{};
				cfB.ledBlock = true;
				cfB.ledMeasure = true;
				cfB.calibrationLut = true;
				std::vector<const pl_hook*> emptyUserB;
				cfB.userPreOutput = &emptyUserB;
				s2B.Collect(cfB, regB, s2HooksB, [](size_t, Id) {});
				std::vector<const pl_hook*> m2HooksB;
				mergerDead.Runner().SetSampleEvery(1);
				mergerDead.Runner().Fuse(s2HooksB, m2HooksB, [&](const pl_hook* h) { return s2B.Member(h); });
				ExtendedRangeGpuProbe::Case cB;
				cB.outputPrimaries = PL_COLOR_PRIM_BT_709;
				cB.outputFloat32 = true;
				cB.extraHooks = m2HooksB;
				const ExtendedRangeGpuProbe::Result rB = ExtendedRangeGpuProbe::Render(gpuB, rendB.r, planes, cB);
				Assert::IsTrue(rB.ok, ToWide(rB.error).c_str());
				lutB.Release(gpuB);
				measureB.Release();
			}
			pl_d3d11_destroy(&d3dB.d);
			mergerDead.Release(nullptr);
			Assert::IsNull(mergerDead.Gpu(), L"GAP-03: Merger::Release(nullptr) must abandon dead GPU without UAF");

			// Step 4: Verify clean rendering on freshly recreated device C.
			ScopedD3d d3dC{ pl_d3d11_create(logGuard.l, &deviceParams) };
			Assert::IsNotNull(d3dC.d, L"Could not create WARP device C");
			ScopedRenderer rendC{ pl_renderer_create(logGuard.l, d3dC.d->gpu) };
			Assert::IsNotNull(rendC.r);
			ExtendedRangeGpuProbe::Case cC;
			cC.outputPrimaries = PL_COLOR_PRIM_BT_709;
			cC.outputFloat32 = true;
			const ExtendedRangeGpuProbe::Result rC = ExtendedRangeGpuProbe::Render(d3dC.d->gpu, rendC.r, planes, cC);
			Assert::IsTrue(rC.ok, ToWide(rC.error).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(HookSegmentRunnerMidRunFailureRollsBackMetadataSplitsFrame2AndTrimsOnResize)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HookSegmentRunnerMidRunFailureRollsBackMetadataSplitsFrame2AndTrimsOnResize)
		{
			struct ScopedLog { pl_log l = nullptr; ~ScopedLog() { if (l) pl_log_destroy(&l); } };
			struct ScopedD3d { pl_d3d11 d = nullptr; ~ScopedD3d() { if (d) pl_d3d11_destroy(&d); } };
			struct ScopedRenderer { pl_renderer r = nullptr; ~ScopedRenderer() { if (r) pl_renderer_destroy(&r); } };

			pl_log_params logParams{};
			logParams.log_level = PL_LOG_WARN;
			ScopedLog logGuard{ pl_log_create(PL_API_VER, &logParams) };
			Assert::IsNotNull(logGuard.l);

			std::string device;
			const pl_d3d11_params deviceParams = ExtendedRangeGpuProbe::TestDeviceParams(&device);
			ScopedD3d d3d{ pl_d3d11_create(logGuard.l, &deviceParams) };
			Assert::IsNotNull(d3d.d);
			pl_gpu gpu = d3d.d->gpu;
			ScopedRenderer renderer{ pl_renderer_create(logGuard.l, gpu) };
			Assert::IsNotNull(renderer.r);

			HookSegment::Runner runner(gpu);
			ScopedRunnerRelease runnerGuard(runner);

			// Part 1: [HookA (affine valid), HookB (fails on frame 1 with bogus repr), HookC (affine valid)].
			struct HookBState
			{
				bool failNow = true;
				bool returnNoneNoop = false;
			} stateB;

			struct HookCState
			{
				bool sawValidMetadata = false;
			} stateC;

			pl_hook hookA{};
			hookA.stages = PL_HOOK_PRE_OUTPUT;
			hookA.input = PL_HOOK_SIG_COLOR;
			hookA.signature = 0xB201;
			hookA.hook = [](void*, const pl_hook_params* params) -> pl_hook_res {
				pl_hook_res r{};
				r.output = PL_HOOK_SIG_COLOR;
				r.sh = params->sh;
				r.repr = params->repr;
				r.color = params->color;
				r.components = params->components;
				r.rect = params->rect;
				int outW = 0, outH = 0;
				RectOutputSize(params->rect, outW, outH);
				if (!AppendColorBody(params->sh, "color.rgb = color.rgb * 0.90 + vec3(0.05);\n", outW, outH))
				{
					r.failed = true;
					r.output = PL_HOOK_SIG_NONE;
				}
				return r;
			};

			pl_hook hookB{};
			hookB.stages = PL_HOOK_PRE_OUTPUT;
			hookB.input = PL_HOOK_SIG_COLOR;
			hookB.signature = 0xB202;
			hookB.priv = &stateB;
			hookB.hook = [](void* priv, const pl_hook_params* params) -> pl_hook_res {
				auto* st = static_cast<HookBState*>(priv);
				pl_hook_res r{};
				if (st->failNow)
				{
					r.failed = true;
					r.output = PL_HOOK_SIG_NONE;
					// Deliberately corrupt repr/color on the failed return to verify Runner does not commit them.
					r.repr.sys = PL_COLOR_SYSTEM_UNKNOWN;
					r.repr.levels = PL_COLOR_LEVELS_UNKNOWN;
					r.color.transfer = PL_COLOR_TRC_UNKNOWN;
					return r;
				}
				if (st->returnNoneNoop)
				{
					r.output = PL_HOOK_SIG_NONE;
					return r;
				}
				r.output = PL_HOOK_SIG_COLOR;
				r.sh = params->sh;
				r.repr = params->repr;
				r.color = params->color;
				r.components = params->components;
				r.rect = params->rect;
				int outW = 0, outH = 0;
				RectOutputSize(params->rect, outW, outH);
				if (!AppendColorBody(params->sh, "color.rgb = color.rgb * 0.95 + vec3(0.02);\n", outW, outH))
				{
					r.failed = true;
					r.output = PL_HOOK_SIG_NONE;
				}
				return r;
			};

			pl_hook hookC{};
			hookC.stages = PL_HOOK_PRE_OUTPUT;
			hookC.input = PL_HOOK_SIG_COLOR;
			hookC.signature = 0xB203;
			hookC.priv = &stateC;
			hookC.hook = [](void* priv, const pl_hook_params* params) -> pl_hook_res {
				auto* st = static_cast<HookCState*>(priv);
				st->sawValidMetadata = (params->repr.sys != PL_COLOR_SYSTEM_UNKNOWN)
					&& (params->color.transfer != PL_COLOR_TRC_UNKNOWN);
				pl_hook_res r{};
				r.output = PL_HOOK_SIG_COLOR;
				r.sh = params->sh;
				r.repr = params->repr;
				r.color = params->color;
				r.components = params->components;
				r.rect = params->rect;
				int outW = 0, outH = 0;
				RectOutputSize(params->rect, outW, outH);
				if (!AppendColorBody(params->sh, "color.rgb = color.rgb * 0.92 + vec3(0.03);\n", outW, outH))
				{
					r.failed = true;
					r.output = PL_HOOK_SIG_NONE;
				}
				return r;
			};

			const std::vector<int> codes = { 64, 180, 320, 480, 620, 760, 860, 940 };
			const ExtendedRangeGpuProbe::Planes planes128 = ExtendedRangeGpuProbe::Greys(codes, 16, 72);
			ExtendedRangeGpuProbe::Case c;
			c.outputPrimaries = PL_COLOR_PRIM_BT_709;
			c.outputFloat32 = true;
			OutputEncodingRepair::Hook repair;
			{
				pl_color_repr target{};
				target.sys = PL_COLOR_SYSTEM_RGB;
				target.levels = PL_COLOR_LEVELS_LIMITED;
				target.bits.sample_depth = 10;
				target.bits.color_depth = 10;
				repair.SetTarget(target);
			}
			auto renderWithHooks = [&](const ExtendedRangeGpuProbe::Planes& pl, const std::vector<const pl_hook*>& hooks) {
				c.extraHooks = hooks;
				c.firstHook = OutputEncodingRepair::Needed(c.extraHooks) ? repair.Get() : nullptr;
				return ExtendedRangeGpuProbe::Render(gpu, renderer.r, pl, c);
			};

			// Reference unfused [HookA, HookC]
			const ExtendedRangeGpuProbe::Result refAC = renderWithHooks(planes128, { &hookA, &hookC });
			Assert::IsTrue(refAC.ok, ToWide(refAC.error).c_str());

			// Frame 1: fused [HookA, HookB(fails), HookC] -> HookC sees uncorrupted metadata, HookB marked failed.
			std::vector<const pl_hook*> merged1;
			runner.Fuse({ &hookA, &hookB, &hookC }, merged1, [](const pl_hook*) { return true; });
			Assert::AreEqual<size_t>(1, merged1.size(), L"Frame 1 must fuse [A, B, C] into 1 hook");
			stateC.sawValidMetadata = false;
			const ExtendedRangeGpuProbe::Result frame1 = renderWithHooks(planes128, merged1);
			Assert::IsTrue(frame1.ok, ToWide(frame1.error).c_str());
			Assert::IsTrue(stateC.sawValidMetadata, L"GAP-24: HookB failure must not corrupt HookC repr/color metadata");
			Assert::IsTrue(runner.Failed(&hookB), L"GAP-24: HookB must be recorded as failed");
			Assert::AreEqual<size_t>(1, runner.TakeFailures().size(), L"GAP-24: exactly 1 inner failure reported");
			Assert::IsTrue(ExtendedRangeGpuProbe::Compare(frame1, refAC).max <= 1,
				L"Frame 1 without failed HookB must match [HookA, HookC] within <= 1 code");

			// Frame 2: Fuse splits around failed HookB ([HookA, HookB, HookC] separate); matches [HookA, HookC] when HookB is no-op.
			stateB.failNow = false;
			stateB.returnNoneNoop = true;
			std::vector<const pl_hook*> merged2;
			runner.Fuse({ &hookA, &hookB, &hookC }, merged2, [](const pl_hook*) { return true; });
			Assert::AreEqual<size_t>(3, merged2.size(), L"GAP-24: Frame 2 must split around failed HookB");
			Assert::AreEqual<size_t>(0, runner.MergedCount(), L"singleton runs around HookB must not merge");
			const ExtendedRangeGpuProbe::Result frame2 = renderWithHooks(planes128, merged2);
			Assert::IsTrue(frame2.ok, ToWide(frame2.error).c_str());
			Assert::IsTrue(ExtendedRangeGpuProbe::Compare(frame2, refAC).max <= 1,
				L"GAP-24: Frame 2 split run must match [HookA, HookC] within <= 1 code");

			// ClearFailed() re-fuses when HookB recovers.
			stateB.returnNoneNoop = false;
			runner.ClearFailed();
			Assert::IsFalse(runner.Failed(&hookB));
			std::vector<const pl_hook*> merged3;
			runner.Fuse({ &hookA, &hookB, &hookC }, merged3, [](const pl_hook*) { return true; });
			Assert::AreEqual<size_t>(1, merged3.size(), L"GAP-24: ClearFailed() must re-fuse [A, B, C]");
			const ExtendedRangeGpuProbe::Result frame3 = renderWithHooks(planes128, merged3);
			Assert::IsTrue(frame3.ok, ToWide(frame3.error).c_str());
			Assert::IsTrue(runner.TakeFailures().empty());

			// Part 2: 2-hook PL_HOOK_SIG_TEX -> PL_HOOK_SIG_COLOR fused pass at 128x72 then 64x36 exercises pool->Trim().
			pl_hook texHook{};
			texHook.stages = PL_HOOK_PRE_OUTPUT;
			texHook.input = PL_HOOK_SIG_TEX;
			texHook.signature = 0xB204;
			texHook.hook = [](void*, const pl_hook_params* params) -> pl_hook_res {
				pl_hook_res r{};
				pl_tex dst = params->get_tex(params->priv, params->tex->params.w, params->tex->params.h);
				if (!dst) { r.failed = true; return r; }
				pl_shader sh = pl_dispatch_begin(params->dispatch);
				pl_sample_src src{};
				src.tex = params->tex;
				if (!pl_shader_sample_direct(sh, &src))
				{
					pl_dispatch_abort(params->dispatch, &sh);
					r.failed = true;
					return r;
				}
				if (!AppendColorBody(sh, "color.rgb = color.rgb * 0.96 + vec3(0.02);\n"))
				{
					pl_dispatch_abort(params->dispatch, &sh);
					r.failed = true;
					return r;
				}
				pl_dispatch_params dp{};
				dp.shader = &sh;
				dp.target = dst;
				if (!pl_dispatch_finish(params->dispatch, &dp)) { r.failed = true; return r; }
				r.output = PL_HOOK_SIG_TEX;
				r.tex = dst;
				r.repr = params->repr;
				r.color = params->color;
				r.components = params->components;
				r.rect = params->rect;
				return r;
			};

			HookSegment::Runner resizeRunner(gpu);
			ScopedRunnerRelease resizeGuard(resizeRunner);

			const ExtendedRangeGpuProbe::Planes planes64 = ExtendedRangeGpuProbe::Greys(codes, 8, 36);
			for (const ExtendedRangeGpuProbe::Planes* pl : { &planes128, &planes64 })
			{
				const ExtendedRangeGpuProbe::Result ref = renderWithHooks(*pl, { &texHook, &hookC });
				std::vector<const pl_hook*> fusedPair;
				resizeRunner.Fuse({ &texHook, &hookC }, fusedPair, [](const pl_hook*) { return true; });
				Assert::AreEqual<size_t>(1, fusedPair.size());
				const ExtendedRangeGpuProbe::Result got = renderWithHooks(*pl, fusedPair);
				Assert::IsTrue(ref.ok && got.ok, ToWide(ref.error + " / " + got.error).c_str());
				Assert::IsTrue(resizeRunner.TakeFailures().empty(), L"2-hook TEX->COLOR fused pass must have zero failures");
				const pl_render_errors errs = pl_renderer_get_errors(renderer.r);
				Assert::IsTrue(resizeRunner.DisabledRuns(&errs).empty(), L"2-hook TEX->COLOR fused pass must not be disabled");
				Assert::IsTrue(ExtendedRangeGpuProbe::Compare(ref, got).max <= 1,
					L"GAP-24: 128x72 -> 64x36 resize with pool->Trim() must match unfused within <= 1 code");
			}

			// Direct regression check for HookSegment::Runner::RunFused non-resizable stage output size stamping:
			// a fused terminal PL_HOOK_SIG_COLOR hook leaving output_w/output_h == 0 must be stamped to
			// current->params.{w,h} by RunFused so libplacebo neither disables the merged hook nor drops it.
			pl_hook zeroSizeColorHook{};
			zeroSizeColorHook.stages = PL_HOOK_PRE_OUTPUT;
			zeroSizeColorHook.input = PL_HOOK_SIG_COLOR;
			zeroSizeColorHook.signature = 0xB205;
			zeroSizeColorHook.hook = [](void*, const pl_hook_params* params) -> pl_hook_res {
				pl_hook_res r{};
				r.output = PL_HOOK_SIG_COLOR;
				r.sh = params->sh;
				r.repr = params->repr;
				r.color = params->color;
				r.components = params->components;
				r.rect = params->rect;
				if (!AppendColorBody(params->sh, "color.rgb = color.rgb * 0.92 + vec3(0.03);\n", 0, 0))
				{
					r.failed = true;
					r.output = PL_HOOK_SIG_NONE;
				}
				return r;
			};
			HookSegment::Runner zeroSizeRunner(gpu);
			ScopedRunnerRelease zeroSizeGuard(zeroSizeRunner);
			std::vector<const pl_hook*> fusedZeroSize;
			zeroSizeRunner.Fuse({ &texHook, &zeroSizeColorHook }, fusedZeroSize, [](const pl_hook*) { return true; });
			Assert::AreEqual<size_t>(1, fusedZeroSize.size());
			const ExtendedRangeGpuProbe::Result refZeroSize = renderWithHooks(planes128, { &texHook, &hookC });
			const ExtendedRangeGpuProbe::Result gotZeroSize = renderWithHooks(planes128, fusedZeroSize);
			Assert::IsTrue(refZeroSize.ok && gotZeroSize.ok, ToWide(refZeroSize.error + " / " + gotZeroSize.error).c_str());
			Assert::IsTrue(zeroSizeRunner.TakeFailures().empty(), L"fused zero-size terminal color hook must have zero failures");
			const pl_render_errors zeroSizeErrs = pl_renderer_get_errors(renderer.r);
			Assert::IsTrue(zeroSizeRunner.DisabledRuns(&zeroSizeErrs).empty(),
				L"fused zero-size terminal color hook must not be disabled on non-resizable PRE_OUTPUT stage");
			Assert::IsTrue(ExtendedRangeGpuProbe::Compare(refZeroSize, gotZeroSize).max <= 1,
				L"fused zero-size terminal color hook must match sized reference within <= 1 code");
		}
	};

	// S4-L3: CalibrationLutStage::Hook runs cleanly on D3D11 WARP (TestDeviceParams) and belongs in
	// Category=GpuWarp, so WARP verification runs always execute CalibrationLutStage::Hook::Apply. The lane comes from
	// the method's own Category attribute: tools/test-categories.json has no OutputSegmentsGpu* entry (its entry kinds
	// are class, method and methodPrefix; the classPrefix kind this comment once cited no longer exists - S05 N9).
	TEST_CLASS(CalibrationLutStageWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(OutputSegmentsGpuCalibrationLutCarriesBtbWtwThroughItsEdgeSlope)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OutputSegmentsGpuCalibrationLutCarriesBtbWtwThroughItsEdgeSlope)
		{
			ScopedWarpRig rig(false);
			pl_gpu gpu = rig.gpu;
			pl_renderer renderer = rig.renderer;
			{
				CalibrationLutStage::Hook lut;
				ScopedCalLutRelease lutGuard(lut, gpu);
				const std::vector<float> lutData = AffineLut(17);
				pl_custom_lut customLut{};
				customLut.signature = 0x5348;
				customLut.size[0] = customLut.size[1] = customLut.size[2] = 17;
				customLut.data = lutData.data();
				lut.SetLut(&customLut);
				const std::vector<int> codes = { 4, 16, 40, 64, 300, 600, 940, 980, 1019 };
				const ExtendedRangeGpuProbe::Planes planes = ExtendedRangeGpuProbe::Greys(codes, 32, 16);
				ExtendedRangeGpuProbe::Case c;
				c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				const ExtendedRangeGpuProbe::Result base = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
				c.extraHooks = { lut.Get() };
				OutputEncodingRepair::Hook repair;
				pl_color_repr target{};
				target.sys = PL_COLOR_SYSTEM_RGB;
				target.levels = PL_COLOR_LEVELS_LIMITED;
				target.bits.sample_depth = 10; target.bits.color_depth = 10;
				repair.SetTarget(target);
				if (OutputEncodingRepair::Needed(c.extraHooks)) c.firstHook = repair.Get();
				const ExtendedRangeGpuProbe::Result mapped = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
				Assert::IsTrue(base.ok && mapped.ok, ToWide(base.error + " / " + mapped.error).c_str());
				Assert::IsTrue(lut.SlopeApplied() > 0 && lut.SlopeFallbacks() == 0 && !lut.SlopeFallbackActive(),
					L"the edge slope was not used");
				const std::vector<int> a = ExtendedRangeGpuProbe::Columns(base, int(codes.size()), 1.0);
				const std::vector<int> b = ExtendedRangeGpuProbe::Columns(mapped, int(codes.size()), 1.0);
				std::vector<int> expected;
				for (int code : a)
					expected.push_back(static_cast<int>(std::lround(64.0 + 876.0 * (0.02 + 0.95 * (code - 64) / 876.0))));
				const std::string text = "base " + ExtendedRangeGpuProbe::Join(a) + " | LUT " + ExtendedRangeGpuProbe::Join(b) +
					" | expected " + ExtendedRangeGpuProbe::Join(expected);
				Logger::WriteMessage(text.c_str());
				Assert::IsTrue(a.front() < 64 && a.back() > 940, ToWide("BTB/WTW not carried to the hook: " + text).c_str());
				for (size_t i = 0; i < b.size(); ++i)
					Assert::IsTrue(std::abs(b[i] - expected[i]) <= 1, ToWide("column " + std::to_string(i) + ": " + text).c_str());
			}
			rig.AssertCleanLog(true);
		}
	};
}
