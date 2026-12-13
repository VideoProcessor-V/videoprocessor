// Uses the test project's precompiled header (CustomHookChain.h needs MFC's CString via the
// madVR shader loader).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/colour/extended_range/ExtendedRangeStage.h>
#include <VP-V/modules/control/renderer/VpvHostAccess.h>
#include <VP-V/modules/motion/consumers/DejudderCacheStage.h>
#include <VP-V/modules/motion/consumers/OcclusionMaskHook.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/modules/output/dither/DitherSlot.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>
#include <VP-V/modules/output/dither/SigmaDeltaVectors.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleStage.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/segments/OutputSegments.h>

#include <libplacebo/colorspace.h>

#include <stdexcept>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// WP-13 (integration batch 1): the dither/output glue moved out of the renderer host into VP-V
// stages. The move is behaviour-free: each test compares a stage against today's host code (a
// copy of the statements it replaced) or pins the host-visible results (hook order, the shared
// state, the logs' once-only latches). GPU byte identity: docs/design/m2-output-callsites.md.
namespace VideoProcessorTest
{
	namespace
	{
		pl_color_space Space(enum pl_color_primaries primaries, enum pl_color_transfer transfer)
		{
			pl_color_space c{};
			c.primaries = primaries;
			c.transfer = transfer;
			return c;
		}

		pl_rect2df Rect(float x0, float y0, float x1, float y1) { return pl_rect2df{ x0, y0, x1, y1 }; }

		std::vector<uint64_t> Signatures(const std::vector<const pl_hook*>& hooks)
		{
			std::vector<uint64_t> out;
			for (const pl_hook* h : hooks) out.push_back(h ? h->signature : 0);
			return out;
		}

		// Today's host code (LibplaceboVideoRenderer.cpp at 29c3843d, RenderLocked's Stage 10
		// block, without the logs), on its own Hooks object.
		bool TodaysExtendedRange(const ExtendedRangeStage::Frame& f, bool hookFailed, ExtendedRange::Hooks& hooks,
			pl_color_space& sourceColor, const pl_color_space& targetColor, std::vector<const pl_hook*>& list,
			ExtendedRange::Reason& reason)
		{
			ExtendedRange::Settings extendedSettings;
			extendedSettings.piecewiseTransfers = extendedSettings.wideSourcePrimaries =
				extendedSettings.calibrationLut = extendedSettings.hdrPassthrough = f.moreCases;
			extendedSettings.hdrDynamicToneMapping = f.hdrDynamicToneMapping;
			ExtendedRange::Decision extended = ExtendedRange::Decide(f.preserve, extendedSettings,
				sourceColor, targetColor, f.targetLut, f.targetLutType);
			if (extended.Active() && hookFailed)
				extended = ExtendedRange::Decision{ ExtendedRange::Reason::HookFailed };
			if (f.temporalActive)
				extended = ExtendedRange::ForTemporal(extended, f.temporalMixing);
			const bool relabelled = extended.Active();
			ExtendedRange::Prepare(extended, hooks, sourceColor, targetColor, list, f.singlePlaneRgb);
			reason = extended.reason;
			return relabelled;
		}
	}

	TEST_CLASS(OutputGlueStagesTests)
	{
	public:
		// ---- colour.extended_range ------------------------------------------------------------

		TEST_METHOD(ExtendedRangeStageIsTodaysDecisionRelabelAndHookList)
		{
			const pl_color_space sources[] = {
				Space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24), Space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_BT_1886),
				Space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_SRGB), Space(PL_COLOR_PRIM_BT_601_625, PL_COLOR_TRC_GAMMA22),
				Space(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ) };
			const pl_color_space targets[] = {
				Space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22), Space(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_GAMMA24),
				Space(PL_COLOR_PRIM_DISPLAY_P3, PL_COLOR_TRC_GAMMA22), Space(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ) };
			int cases = 0, active = 0;
			for (const pl_color_space& source : sources)
				for (const pl_color_space& target : targets)
					for (int bits = 0; bits < 32; ++bits)
					{
						ExtendedRangeStage::Frame f;
						f.preserve = (bits & 1) != 0;
						f.moreCases = (bits & 2) != 0;
						f.temporalActive = (bits & 4) != 0;
						f.temporalMixing = (bits & 8) != 0;
						f.singlePlaneRgb = (bits & 16) != 0;
						ExtendedRangeStage::Stage stage;
						ExtendedRange::Hooks todaysHooks;
						pl_color_space a = source, b = source;
						std::vector<const pl_hook*> listA, listB;
						ExtendedRange::Reason reason{};
						const bool relabelA = stage.Prepare(f, a, target, listA);
						const bool relabelB = TodaysExtendedRange(f, false, todaysHooks, b, target, listB, reason);
						Assert::AreEqual(relabelB, relabelA);
						Assert::IsTrue(pl_color_space_equal(&a, &b));
						Assert::IsTrue(Signatures(listA) == Signatures(listB));
						Assert::IsTrue(stage.LastDecision().reason == reason);
						Assert::AreEqual(stage.LastDecision().Active() && f.temporalMixing, stage.MixClipsBtb());
						++cases;
						active += relabelA ? 1 : 0;
					}
			Assert::AreEqual(5 * 4 * 32, cases);
			Assert::IsTrue(active > 0);   // the comparison covered active decisions, not only refusals
		}

		TEST_METHOD(ExtendedRangeHookFailureLatchesOffAndIsAFallback)
		{
			ExtendedRangeStage::Stage stage;
			ExtendedRangeStage::Frame f;
			f.preserve = f.moreCases = true;
			const pl_color_space target = Space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
			pl_color_space source = Space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			std::vector<const pl_hook*> hooks;
			Assert::IsTrue(stage.Prepare(f, source, target, hooks));
			Assert::IsFalse(stage.Fallback(true).engaged);
			const uint64_t unrelated[] = { 0x1234ull };
			stage.NoteDisabledHooks(unrelated, 1);
			Assert::IsFalse(stage.HookFailed());
			const uint64_t carry[] = { stage.CarryHooks().Carry()->signature };
			stage.NoteDisabledHooks(carry, 1);
			Assert::IsTrue(stage.HookFailed());
			source = Space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			hooks.clear();
			Assert::IsFalse(stage.Prepare(f, source, target, hooks));   // off until restart
			Assert::IsTrue(hooks.empty());
			const FallbackCatalog::Decision d = stage.Fallback(true);
			Assert::IsTrue(d.engaged);
			Assert::AreEqual(std::string("BTB/WTW"), d.id);
			Assert::IsFalse(stage.Fallback(false).engaged);   // preserve off: a choice, not a downgrade
		}

		TEST_METHOD(ExtendedRangeFrameMixIsVisible)
		{
			ExtendedRangeStage::Stage stage;
			ExtendedRangeStage::Frame f;
			f.preserve = f.moreCases = true;
			f.temporalActive = f.temporalMixing = true;
			const pl_color_space target = Space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
			pl_color_space source = Space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			std::vector<const pl_hook*> hooks;
			stage.Prepare(f, source, target, hooks);
			if (stage.LastDecision().Active())
				Assert::IsTrue(stage.MixClipsBtb());
			Assert::IsTrue(stage.Fallback(true).engaged);   // either the mix clips BTB or the late restore cannot follow
		}

		// ---- scaling.output -------------------------------------------------------------------

		struct AdaptiveFixture
		{
			AdaptiveDownscale::Module module;
			AdaptiveDownscaleStage::Stage stage{ module };
			AdaptiveDownscale::Settings settings;
			double weight = 7.0;
			bool grainWanted = true;
			bool noSsim = false;
			int published = 0, motionAsks = 0, nlsAsks = 0, bitrateAsks = 0;
			bool ssim = false;
			bool reading = false;
			bool supplyGrainLevel = true;
			double quality = 1.0;
			AdaptiveDownscaleStage::Host host;
			AdaptiveFixture()
			{
				host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
				host.bitrate = [this](double& q) { ++bitrateAsks; q = quality; return reading; };
				host.nlsMapping = [this]() { ++nlsAsks; return NlsMaskMapping::Mapping(); };
				host.ssimInChain = [this]() { return ssim; };
				host.motion = [this]() { ++motionAsks; return AdaptiveDownscaleStage::MotionSource(); };
				host.publishStatus = [this]() { ++published; };
				host.acquire = [this](VpSkeleton::ProductId id, uint64_t, const VpSkeleton::VariantKey&) {
					VpSkeleton::AcquireResult r;
					if (supplyGrainLevel && id == VpSkeleton::kP10gGrainLevel)
					{
						static int dummyGrainTex = 0;
						r.status = VpSkeleton::AcquireStatus::Reused;
						r.gpu.resource = &dummyGrainTex;
					}
					return r;
				};
			}
			AdaptiveDownscaleStage::Frame Frame(float sourceH, float targetH)
			{
				AdaptiveDownscaleStage::Frame f;
				f.adaptive = &settings;
				f.sourceSequence = 5;
				f.nominalSourceRateHz = 24.0;
				f.sourceCrop = Rect(0, 0, sourceH * 16 / 9, sourceH);
				f.targetCrop = Rect(0, 0, targetH * 16 / 9, targetH);
				return f;
			}
			void Run(const AdaptiveDownscaleStage::Frame& f, std::vector<const pl_hook*>& hooks)
			{
				stage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
			}
		};

		TEST_METHOD(AdaptiveStageOffAddsNothing)
		{
			AdaptiveFixture x;
			std::vector<const pl_hook*> hooks;
			x.Run(x.Frame(2160, 1080), hooks);   // adaptive_downscale and adaptive_upscale off
			Assert::IsTrue(hooks.empty());
			Assert::IsFalse(x.grainWanted);
			Assert::AreEqual(1.0, x.weight);
			Assert::AreEqual(0, x.published);
			Assert::AreEqual(0, x.motionAsks);
			Assert::IsFalse(x.stage.UpscaleThisFrame());
		}

		TEST_METHOD(AdaptiveDownscaleNeedsSsimThenMeasuresFirstAndBlendsLast)
		{
			AdaptiveFixture x;
			const pl_hook other{};
			std::vector<const pl_hook*> hooks{ &other };
			AdaptiveDownscaleStage::Frame f = x.Frame(2160, 1080);
			f.adaptiveDownscale = true;
			x.Run(f, hooks);
			Assert::AreEqual(size_t(1), hooks.size());   // no SSimDownscaler: not used
			Assert::IsTrue(x.noSsim);
			Assert::IsFalse(x.grainWanted);
			Assert::AreEqual(1, x.published);
			x.ssim = true;
			x.Run(f, hooks);
			Assert::AreEqual(size_t(3), hooks.size());
			Assert::IsTrue(hooks.front() == x.module.Measure());
			Assert::IsTrue(hooks.back() == x.module.Blend());
			Assert::IsFalse(x.noSsim);
			Assert::AreEqual(1, x.motionAsks);
			Assert::AreEqual(1, x.published);   // the status at most once a second
		}

		TEST_METHOD(AdaptiveOutputScalingFallbackIsVisible)
		{
			// Findings 2026-10-25 #1: SSimDownscaler missing while adaptive downscale is on engages
			// "output scaling"; with the shader present (and no GPU failure) it is released; off is a choice.
			AdaptiveFixture x;
			std::vector<const pl_hook*> hooks;
			AdaptiveDownscaleStage::Frame f = x.Frame(2160, 1080);
			x.Run(f, hooks);
			Assert::IsFalse(x.stage.Fallback().engaged);
			f.adaptiveDownscale = true;
			x.Run(f, hooks);
			const FallbackCatalog::Decision d = x.stage.Fallback();
			Assert::IsTrue(d.engaged);
			Assert::AreEqual(std::string("output scaling"), d.id);
			Assert::IsTrue(d.reason.find("SSimDownscaler") != std::string::npos);
			x.ssim = true;
			x.Run(f, hooks);
			Assert::IsFalse(x.stage.Fallback().engaged);
			// G9 same-input negative control: absent shared kP10gGrainLevel must visibly engage "output scaling".
			x.supplyGrainLevel = false;
			x.Run(f, hooks);
			const FallbackCatalog::Decision dNoGrain = x.stage.Fallback();
			Assert::IsTrue(dNoGrain.engaged);
			// SW-FALLBACK item 3 (CB-A-6): a per-frame missing input has its own id (was "output scaling").
			Assert::AreEqual(std::string("output scaling: missing input"), dNoGrain.id);
			Assert::IsTrue(dNoGrain.reason.find("no grain level") != std::string::npos);
		}

		TEST_METHOD(AdaptiveDeviceFailureIsHeldThenReleased)
		{
			// Audit M-2: a one-off GPU failure stays listed for kFailureHoldMs, then is released.
			AdaptiveFixture x;
			std::vector<const pl_hook*> hooks;
			AdaptiveDownscaleStage::Frame f = x.Frame(2160, 1080);
			f.adaptiveDownscale = true;
			x.ssim = true;
			x.Run(f, hooks);
			Assert::IsFalse(x.stage.Fallback().engaged);
			x.stage.NoteFailures(1, 100000);
			Assert::IsTrue(x.stage.Fallback().engaged);
			// SW-FALLBACK item 3 (CB-A-6): the held GPU failure is listed under its own id (was "output scaling").
			Assert::AreEqual(std::string("output scaling: GPU failure"), x.stage.Fallback().id);
			x.stage.NoteFailures(0, 100000 + AdaptiveDownscaleStage::Stage::kFailureHoldMs - 1);
			Assert::IsTrue(x.stage.Fallback().engaged);
			x.stage.NoteFailures(0, 100000 + AdaptiveDownscaleStage::Stage::kFailureHoldMs);
			Assert::IsFalse(x.stage.Fallback().engaged);
		}

		// SW-FALLBACK item 3 (CB-A-6; swc-fallback-spec.md CONTRACT): the upscale form's one decision per frame
		// (UpscaleScalingFallback, pure) keeps a GPU failure apart from the per-frame missing inputs, so each gets its own
		// one-time notice. Missing inputs: no vectors (the stage's discontinuity verdict or the module's own floor), no cut
		// verdict, no grain level. RED on e25669215: every branch returns "output scaling".
		// CPU only: tests pure UpscaleScalingFallback decision logic; no GPU device is created.
		BEGIN_TEST_METHOD_ATTRIBUTE(UpscaleScalingFallbackSeparatesGpuFailureFromMissingInput)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(UpscaleScalingFallbackSeparatesGpuFailureFromMissingInput)
		{
			AdaptiveDownscaleStage::UpscaleFallbackInputs gpu;
			gpu.requested = true;
			gpu.failureHeld = true;
			gpu.scalerError = "ScalerPass failed";
			const FallbackCatalog::Decision gpuDecision = AdaptiveDownscaleStage::UpscaleScalingFallback(gpu);
			Assert::IsTrue(gpuDecision.engaged);
			Assert::AreEqual(std::string("output scaling: GPU failure"), gpuDecision.id);

			AdaptiveDownscaleStage::UpscaleFallbackInputs vectors;
			vectors.requested = true;
			vectors.motionAdaptiveOn = true;
			vectors.stageMotionCause = "motion vectors off";
			Assert::AreEqual(std::string("output scaling: missing input"), AdaptiveDownscaleStage::UpscaleScalingFallback(vectors).id,
				L"no vectors (stage verdict)");
			AdaptiveDownscaleStage::UpscaleFallbackInputs moduleFloor;
			moduleFloor.requested = true;
			moduleFloor.motionAdaptiveOn = true;
			moduleFloor.moduleFloorUsed = true;
			moduleFloor.moduleFloorCause = "no factor map";
			Assert::AreEqual(std::string("output scaling: missing input"), AdaptiveDownscaleStage::UpscaleScalingFallback(moduleFloor).id,
				L"no vectors (module floor)");
			AdaptiveDownscaleStage::UpscaleFallbackInputs cut;
			cut.requested = true;
			cut.cutAvailable = false;
			cut.cutCause = "no scene group";
			Assert::AreEqual(std::string("output scaling: missing input"), AdaptiveDownscaleStage::UpscaleScalingFallback(cut).id,
				L"no cut verdict");
			AdaptiveDownscaleStage::UpscaleFallbackInputs grain;
			grain.requested = true;
			grain.grainCause = "kP10gGrainLevel not published";
			Assert::AreEqual(std::string("output scaling: missing input"), AdaptiveDownscaleStage::UpscaleScalingFallback(grain).id,
				L"no grain level");

			// The GPU failure takes precedence over a missing input on the same frame (the documented order).
			AdaptiveDownscaleStage::UpscaleFallbackInputs both = cut;
			both.failureHeld = true;
			Assert::AreEqual(std::string("output scaling: GPU failure"), AdaptiveDownscaleStage::UpscaleScalingFallback(both).id);

			// Negative controls: nothing missing releases; not requested releases even with a failure held.
			AdaptiveDownscaleStage::UpscaleFallbackInputs clean;
			clean.requested = true;
			Assert::IsFalse(AdaptiveDownscaleStage::UpscaleScalingFallback(clean).engaged);
			AdaptiveDownscaleStage::UpscaleFallbackInputs off = gpu;
			off.requested = false;
			Assert::IsFalse(AdaptiveDownscaleStage::UpscaleScalingFallback(off).engaged);
			// (The ExternalView route control was dropped at the e1b1def2d merge: the tip removed that branch and its field.
			// "The rest keep output scaling" is pinned in FallbackCatalogTests by the SSimDownscaler case.)

			// The visible consequence: a missing-input notice first, then a GPU failure, gives a second notice.
			FallbackStatus::Registry registry;
			FallbackStatus::Notices notices;
			FallbackCatalog::Sync(registry, AdaptiveDownscaleStage::UpscaleScalingFallback(cut));
			Assert::AreEqual(size_t(1), notices.Take(registry.Heading()).size());
			FallbackCatalog::Sync(registry, gpuDecision);
			Assert::AreEqual(size_t(1), notices.Take(registry.Heading()).size(), L"the GPU failure is announced");
		}

		TEST_METHOD(AdaptiveUpscaleTakesTheUpscaleFormAndItsLight)
		{
			AdaptiveFixture x;
			std::vector<const pl_hook*> hooks;
			AdaptiveDownscaleStage::Frame f = x.Frame(1080, 2160);
			f.adaptiveUpscale = true;
			x.Run(f, hooks);
			Assert::IsTrue(x.stage.UpscaleThisFrame());
			Assert::AreEqual(size_t(2), hooks.size());
			Assert::IsTrue(hooks.front() == x.module.Measure());
			Assert::IsTrue(hooks.back() == x.module.Blend());   // no SSimSuperRes: appended
			pl_sigmoid_params sigmoid = pl_sigmoid_default_params;
			pl_render_params p = pl_render_default_params;
			p.sigmoid_params = &sigmoid;
			x.stage.ApplyLight(p, { false, false, f.sourceCrop, f.targetCrop });
			Assert::IsTrue(p.sigmoid_params == nullptr);         // linear: no sigmoid
			Assert::IsFalse(p.disable_linear_scaling);
			p = pl_render_default_params;
			x.stage.ApplyLight(p, { false, true, f.sourceCrop, f.targetCrop });
			Assert::IsTrue(p.disable_linear_scaling);            // gamma
		}

		TEST_METHOD(AdaptiveLowBitrateWeightIsTodays)
		{
			AdaptiveFixture x;
			std::vector<const pl_hook*> hooks;
			AdaptiveDownscaleStage::Frame f = x.Frame(2160, 1080);
			f.adaptiveDownscale = true;
			f.lowBitrateOn = true;
			f.ssimBitrateFloor = 0.4;
			x.reading = true;
			x.quality = 0.9;
			x.ssim = true;
			x.Run(f, hooks);
			Assert::AreEqual(AdaptiveDownscale::BitrateScale(0.4, 0.4), x.weight);   // "on" caps the quality at 0.4
			Assert::AreEqual(2, x.bitrateAsks);   // today's two monitor reads: the weight and the grain guard
			f.lowBitrateOn = false;
			f.lowBitrateOff = true;
			x.Run(f, hooks);
			Assert::AreEqual(1.0, x.weight);
		}

		TEST_METHOD(DownscaleLightGammaOnlyOnADownscalingFrame)
		{
			AdaptiveFixture x;
			pl_render_params p = pl_render_default_params;
			x.stage.ApplyLight(p, { true, false, Rect(0, 0, 3840, 2160), Rect(0, 0, 1920, 1080) });
			Assert::IsTrue(p.disable_linear_scaling);
			p = pl_render_default_params;
			x.stage.ApplyLight(p, { true, false, Rect(0, 0, 1920, 1080), Rect(0, 0, 3840, 2160) });
			Assert::IsFalse(p.disable_linear_scaling);
			Assert::IsTrue(p.sigmoid_params == pl_render_default_params.sigmoid_params);
		}

		TEST_METHOD(DownscaleLightUsesTheRebasedSampledSize)   // GEM-W1B V3 MUST-1
		{
			AdaptiveFixture x;
			// 4K -> 1440p with a 0.5 re-base samples 1080 rows: an upscale, so linear light stays.
			pl_render_params p = pl_render_default_params;
			x.stage.ApplyLight(p, { true, false, Rect(0, 0, 3840, 2160), Rect(0, 0, 2560, 1440), true, 0.5, 0.5 });
			Assert::IsFalse(p.disable_linear_scaling);
			// Factor 1: the same frame is a downscale: gamma.
			p = pl_render_default_params;
			x.stage.ApplyLight(p, { true, false, Rect(0, 0, 3840, 2160), Rect(0, 0, 2560, 1440), true, 1.0, 1.0 });
			Assert::IsTrue(p.disable_linear_scaling);
		}

		// ---- motion.consumers: the de-judder rendered-picture cache ----------------------------

		TEST_METHOD(DejudderCacheArmsOnlyWhenExtrasMayFollow)
		{
			DejudderRendered::Cache cache;
			DejudderRendered::Geometry geometry;
			bool valid = true;
			DejudderCacheStage::Stage stage(cache, geometry, valid);
			int nlsAsks = 0;
			const auto nls = [&]() { ++nlsAsks; return NlsMaskMapping::Mapping(); };
			std::vector<const pl_hook*> hooks;
			DejudderCacheStage::Frame f;
			f.sourceSequence = 9;
			f.sourceCrop = Rect(0, 0, 1920, 1080);
			f.targetCrop = Rect(0, 0, 3840, 2160);
			f.framebufferW = 3840;
			f.framebufferH = 2160;
			stage.Register(f, nls, hooks);   // not eligible
			Assert::IsFalse(valid);
			Assert::IsTrue(hooks.empty());
			f.extrasMayFollow = true;
			const SubtitleBoxRect holds[] = { { 100, 900, 600, 980 }, {}, { 100, 800, 600, 880 }, {} };
			f.subtitleHolds = holds;
			f.numSubtitleHolds = 4;
			stage.Register(f, nls, hooks);
			Assert::IsTrue(valid);
			Assert::AreEqual(size_t(1), hooks.size());
			Assert::IsTrue(hooks[0] == cache.Hook());
			Assert::AreEqual(0, nlsAsks);
			Assert::AreEqual(2, geometry.numHolds);   // the two valid rectangles, 2 px margin
			Assert::AreEqual(98.0f, geometry.holds[0].x0);
			Assert::AreEqual(982.0f, geometry.holds[0].y1);
			const DejudderRendered::Rects rounded = DejudderRendered::Rounded(f.sourceCrop, f.targetCrop, 3840, 2160);
			Assert::AreEqual(rounded.target.x1, geometry.targetCrop.x1);
			// Interpolating: the geometry, no cache.
			hooks.clear();
			f.interpolating = true;
			stage.Register(f, nls, hooks);
			Assert::IsTrue(valid);
			Assert::IsTrue(hooks.empty());
			// An NLS shader whose map is not known: the source path (no geometry, no cache).
			f.interpolating = false;
			f.nlsSubmitted = true;
			stage.Register(f, nls, hooks);
			Assert::AreEqual(1, nlsAsks);
			Assert::IsFalse(valid);
			Assert::IsTrue(hooks.empty());
		}

		// ---- slot switches (pipeline_slots_off, Original pathway): off = byte-identical --------

		TEST_METHOD(ExtendedRangeSlotOffIsPreserveOff)
		{
			// Slot off decides, relabels and places hooks exactly as preserve_extended_range off.
			const pl_color_space target = Space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
			for (int moreCases = 0; moreCases < 2; ++moreCases)
			{
				ExtendedRangeStage::Frame off;
				off.preserve = true;
				off.moreCases = moreCases != 0;
				off.slotRuns = false;
				ExtendedRangeStage::Frame preserveOff = off;
				preserveOff.preserve = false;
				preserveOff.slotRuns = true;
				ExtendedRangeStage::Stage a, b;
				pl_color_space ca = Space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24), cb = ca;
				std::vector<const pl_hook*> la, lb;
				Assert::AreEqual(b.Prepare(preserveOff, cb, target, lb), a.Prepare(off, ca, target, la));
				Assert::IsTrue(pl_color_space_equal(&ca, &cb));
				Assert::IsTrue(Signatures(la) == Signatures(lb));
				Assert::IsTrue(la.empty());
				Assert::IsTrue(a.LastDecision().reason == ExtendedRange::Reason::Off);
				Assert::IsFalse(a.Fallback(true).engaged);   // a choice, not a downgrade
				// On again: active.
				off.slotRuns = true;
				ca = Space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
				la.clear();
				Assert::IsTrue(a.Prepare(off, ca, target, la));
				Assert::IsFalse(la.empty());
			}
		}

		TEST_METHOD(OutputScalingSlotOffIsAdaptiveOff)
		{
			// Slot off = adaptive_downscale and adaptive_upscale off (no hooks, no grain-map request,
			// no fallback) and libplacebo's linear light.
			for (int up = 0; up < 2; ++up)
			{
				AdaptiveFixture x;
				x.ssim = true;
				std::vector<const pl_hook*> hooks;
				AdaptiveDownscaleStage::Frame f = up ? x.Frame(1080, 2160) : x.Frame(2160, 1080);
				f.adaptiveDownscale = f.adaptiveUpscale = true;
				f.slotRuns = false;
				x.Run(f, hooks);
				Assert::IsTrue(hooks.empty());
				Assert::IsFalse(x.grainWanted);
				Assert::IsFalse(x.stage.UpscaleThisFrame());
				Assert::IsFalse(x.stage.Fallback().engaged);
				pl_render_params p = pl_render_default_params;
				x.stage.ApplyLight(p, { true, true, f.sourceCrop, f.targetCrop, false });
				Assert::IsFalse(p.disable_linear_scaling);
				Assert::IsTrue(p.sigmoid_params == pl_render_default_params.sigmoid_params);
				f.slotRuns = true;   // on again: the module's hooks
				x.Run(f, hooks);
				Assert::IsFalse(hooks.empty());
			}
		}

		TEST_METHOD(GrainMapNeverAsksForVectorsThatDoNotRun)
		{
			// feat/m2-motion: with motion.estimation or motion.vector_delivery off the grain map must not
			// start an estimate (Frame::vectorsRun = MotionVectorsRun()). Default: today's request.
			AdaptiveFixture x;
			x.ssim = true;
			std::vector<const pl_hook*> hooks;
			AdaptiveDownscaleStage::Frame f = x.Frame(2160, 1080);
			f.adaptiveDownscale = true;
			f.vectorsRun = false;
			x.grainWanted = true;
			x.Run(f, hooks);
			Assert::IsFalse(x.grainWanted);
			Assert::AreEqual(size_t(2), hooks.size());   // the blend itself still runs
		}

		TEST_METHOD(DitherSlotOffRemovesOnlyTheQuantiser)
		{
			const pl_hook a{}, quantiser{}, b{};
			std::vector<const pl_hook*> hooks{ &a, &quantiser, &b };
			const size_t removed = DitherSlot::RemoveQuantisers(hooks, [&](const pl_hook* h) { return h == &quantiser; });
			Assert::AreEqual(size_t(1), removed);
			Assert::AreEqual(size_t(2), hooks.size());
			Assert::IsTrue(hooks[0] == &a && hooks[1] == &b);   // the rest keep their order
		}

		TEST_METHOD(SlotOffStopsTheSlotsOtherPasses)
		{
			// Modularity sweep 2026-10-25: with output.dither off no vector producer runs for it and
			// libplacebo keeps its dither (also with temporal_dither: off); with scaling.output off
			// libplacebo's FBOs keep their default format.
			Assert::IsTrue(DitherSlot::VectorsWanted(true, true));
			Assert::IsFalse(DitherSlot::VectorsWanted(false, true));
			Assert::IsFalse(DitherSlot::VectorsWanted(true, false));
			Assert::IsTrue(DitherSlot::ClearsLibplaceboDither(true, false, true));
			Assert::IsTrue(DitherSlot::ClearsLibplaceboDither(false, true, true));    // temporal_dither off, slot on
			Assert::IsFalse(DitherSlot::ClearsLibplaceboDither(false, true, false));  // slot off: upstream dithers
			Assert::IsFalse(DitherSlot::ClearsLibplaceboDither(false, false, true));
			Assert::IsTrue(PicturePrecision::FboFloat32(-1));   // auto = on, whatever the scaling.output slot does
			Assert::IsFalse(PicturePrecision::FboFloat32(0));
		}

		TEST_METHOD(OriginalPathwayTurnsTheExtendedRangeSlotOff)
		{
			// colour.extended_range is a VP addition: the Original pathway switches it off; dither and
			// output scaling are mixed slots and stay in their upstream form (their VP keys are reset
			// by the Original pathway overrides).
			PipelineSlots::Registry r;
			Assert::IsTrue(r.Runs(PipelineSlots::Id::ColourExtendedRange));
			r.ApplyOriginalPathway();
			Assert::IsFalse(r.Runs(PipelineSlots::Id::ColourExtendedRange));
			Assert::IsTrue(r.Runs(PipelineSlots::Id::OutputDither));
			Assert::IsTrue(r.Runs(PipelineSlots::Id::ScalingOutput));
		}

		// ---- output.dither: the sigma-delta's vectors -----------------------------------------

		TEST_METHOD(NextVectorGuardTouchesOnlySigmaDeltaHooks)
		{
			const pl_hook plain{};
			const pl_hook* hooks[] = { &plain, nullptr };
			SigmaDeltaVectors::NextVectorGuard guard;
			Assert::IsFalse(guard.Apply(hooks, 2, nullptr));   // no hook takes vector_source
			guard.Release();
#ifndef PL_VP_MPV_USER_SHADER_SET_TEXTURE
			Assert::IsFalse(SigmaDeltaVectors::Supported());   // libplacebo 7.360: the sigma-delta searches itself
			Assert::IsFalse(SetSigmaDeltaVectors(&plain, nullptr));
#endif
		}

		// W5-1b Y#4 / P-05: Impl-owned nextVectorGuard + Vpv::S3FrameGuard lifetime across NLS retry and release order
		// strictly before PresentDejudderExtras (plus RAII release on early return / exception).
		TEST_METHOD(S3FrameGuardSurvivesNlsRetryAndReleasesStrictlyBeforeExtras)
		{
			struct FakeHostImpl
			{
				struct S3FrameState
				{
					SigmaDeltaVectors::NextVectorGuard nextVectorGuard;
				} s3Frame;
				OutputEncodingRepair::Hook repairHook;
				OcclusionMask::Hook maskHook;
				OutputSegments::OutputFinishSegment outputFinish{ repairHook, maskHook };
			};

			auto beginCollectHooks = [](FakeHostImpl& h, bool& live, int& releases) -> Vpv::S3FrameGuard<FakeHostImpl>
			{
				h.s3Frame.nextVectorGuard.Release();
				live = true;
				h.s3Frame.nextVectorGuard.AttachRelease([&live, &releases] {
					live = false;
					++releases;
				});
				h.outputFinish.BeginFrameDraws([&h] { h.s3Frame.nextVectorGuard.Release(); });
				return Vpv::S3FrameGuard<FakeHostImpl>(&h);
			};

			// 1. P-05 NLS retry lifetime: CollectFrameHooks returns S3FrameGuard by value; nextVectorGuard lives on FakeHostImpl
			//    (NOT a stack local of beginCollectHooks!), survives Draw 1, fires cleanly on Draw 2 (NLS retry), and s3Guard.Release() is idempotent.
			{
				FakeHostImpl host;
				bool vectorLive = false;
				int vectorReleases = 0;
				Vpv::S3FrameGuard<FakeHostImpl> s3Guard = beginCollectHooks(host, vectorLive, vectorReleases);
				Assert::IsTrue(vectorLive, L"nextVectorGuard must remain armed after CollectFrameHooks returns");

				pl_render_params params{};
				bool maskParamSet = true;
				Assert::IsFalse(host.outputFinish.OnDraw(params, maskParamSet), L"1st draw is normal render, not retry");
				Assert::IsTrue(vectorLive && maskParamSet && vectorReleases == 0, L"1st draw keeps nextVectorGuard armed");

				Assert::IsTrue(host.outputFinish.OnDraw(params, maskParamSet), L"2nd draw in same frame is NLS retry");
				Assert::IsFalse(vectorLive, L"NLS retry 2nd draw must release Impl-owned nextVectorGuard without UAF");
				Assert::IsFalse(maskParamSet, L"NLS retry clears maskParamSet");
				Assert::AreEqual(1, vectorReleases);
				Assert::AreEqual<unsigned long long>(1, host.outputFinish.NlsRetryReleases());

				s3Guard.Release();
				Assert::AreEqual(1, vectorReleases, L"Explicit s3Guard.Release() after NLS retry release is idempotent");
				Assert::IsFalse(host.outputFinish.OnDraw(params, maskParamSet), L"EndFrameDraws cleared the draw callback");
			}

			// 2. Normal 1-draw ordering proof + same-input negative control:
			//    Calling s3Guard.Release() at AfterRender releases nextVectorGuard strictly BEFORE PresentDejudderExtras runs,
			//    whereas omitting s3Guard.Release() (negative control) leaves nextVectorGuard bound during PresentDejudderExtras!
			{
				FakeHostImpl hostReleased;
				bool liveAtExtrasReleased = true, vectorLive = false;
				int releases = 0;
				std::vector<std::string> order;
				{
					Vpv::S3FrameGuard<FakeHostImpl> s3Guard = beginCollectHooks(hostReleased, vectorLive, releases);
					hostReleased.s3Frame.nextVectorGuard.AttachRelease([&order] { order.push_back("release"); });
					pl_render_params params{};
					bool maskParamSet = false;
					Assert::IsFalse(hostReleased.outputFinish.OnDraw(params, maskParamSet));
					s3Guard.Release();   // AfterRender (strictly before PresentDejudderExtras)
					liveAtExtrasReleased = vectorLive;
					order.push_back("extras");
				}
				Assert::IsFalse(liveAtExtrasReleased, L"s3Guard.Release() must release nextVectorGuard before PresentDejudderExtras");
				Assert::AreEqual<size_t>(2, order.size());
				Assert::AreEqual(std::string("release"), order[0]);
				Assert::AreEqual(std::string("extras"), order[1]);

				// Negative control on identical 1-draw frame without explicit Release() before PresentDejudderExtras:
				FakeHostImpl hostUnreleased;
				bool liveAtExtrasUnreleased = false, negLive = false;
				int negReleases = 0;
				std::vector<std::string> negOrder;
				{
					Vpv::S3FrameGuard<FakeHostImpl> s3Guard = beginCollectHooks(hostUnreleased, negLive, negReleases);
					hostUnreleased.s3Frame.nextVectorGuard.AttachRelease([&negOrder] { negOrder.push_back("release"); });
					pl_render_params params{};
					bool maskParamSet = false;
					Assert::IsFalse(hostUnreleased.outputFinish.OnDraw(params, maskParamSet));
					liveAtExtrasUnreleased = negLive;   // PresentDejudderExtras runs before scope exit!
					negOrder.push_back("extras");
				}
				Assert::IsTrue(liveAtExtrasUnreleased, L"Negative control: without pre-extras Release(), guard stays live into extras");
				Assert::AreEqual(std::string("extras"), negOrder[0]);
				Assert::AreEqual(std::string("release"), negOrder[1]);
			}

			// 3. Early-exit / exception RAII guarantee: ~S3FrameGuard() noexcept releases guard and drops draw callback.
			{
				FakeHostImpl hostEarly;
				bool vectorLive = false;
				int vectorReleases = 0;
				bool caught = false;
				try
				{
					Vpv::S3FrameGuard<FakeHostImpl> s3Guard = beginCollectHooks(hostEarly, vectorLive, vectorReleases);
					Assert::IsTrue(vectorLive);
					throw std::runtime_error("simulated early exit");
				}
				catch (const std::runtime_error&)
				{
					caught = true;
				}
				Assert::IsTrue(caught);
				Assert::IsFalse(vectorLive, L"~S3FrameGuard() must release nextVectorGuard on exception unwinding");
				Assert::AreEqual(1, vectorReleases);
				pl_render_params params{};
				bool maskParamSet = true;
				Assert::IsFalse(hostEarly.outputFinish.OnDraw(params, maskParamSet), L"~S3FrameGuard() must call EndFrameDraws()");
			}
		}

		// TEST-06 / P2-04: BuildPipelineSlotsPlan handles 1-char problems, single trailing semicolon
		// ("bad_key;"), and combined problems + pipelineSlotsOff without truncating or underflowing.
		TEST_METHOD(BuildPipelineSlotsPlanHandlesShortAndSemicolonDelimitedProblems)
		{
			auto findSettingsFallback = [](const OutputSegments::PipelineSlotsPlan& plan) -> const FallbackCatalog::Decision* {
				for (const FallbackCatalog::Decision& d : plan.fallbacks)
					if (d.id == "pipeline settings")
						return &d;
				return nullptr;
			};

			// Negative control: clean settings produce a released (not engaged) "pipeline settings" fallback entry.
			{
				VpvRenderer::Fields clean{};
				const OutputSegments::PipelineSlotsPlan plan = OutputSegments::BuildPipelineSlotsPlan(clean);
				const FallbackCatalog::Decision* d = findSettingsFallback(plan);
				Assert::IsNotNull(d);
				Assert::IsFalse(d->engaged);
			}

			// 1-character problem string must not underflow size() - 2.
			{
				VpvRenderer::Fields f{};
				f.pipelineSettingsProblems = "x";
				const OutputSegments::PipelineSlotsPlan plan = OutputSegments::BuildPipelineSlotsPlan(f);
				const FallbackCatalog::Decision* d = findSettingsFallback(plan);
				Assert::IsNotNull(d);
				Assert::IsTrue(d->engaged);
				Assert::AreEqual(std::string("ignored: x"), d->reason);
			}

			// Single trailing ';' without space must strip ';' only, never truncating "bad_key" to "bad_ke".
			{
				VpvRenderer::Fields f{};
				f.pipelineSettingsProblems = "bad_key;";
				const OutputSegments::PipelineSlotsPlan plan = OutputSegments::BuildPipelineSlotsPlan(f);
				const FallbackCatalog::Decision* d = findSettingsFallback(plan);
				Assert::IsNotNull(d);
				Assert::IsTrue(d->engaged);
				Assert::AreEqual(std::string("ignored: bad_key"), d->reason);
			}

			// "bad_key;" combined with an unknown slot in pipelineSlotsOff joins cleanly with "; ".
			{
				VpvRenderer::Fields f{};
				f.pipelineSettingsProblems = "bad_key;";
				f.pipelineSlotsOff = "no_such_slot";
				const OutputSegments::PipelineSlotsPlan plan = OutputSegments::BuildPipelineSlotsPlan(f);
				const FallbackCatalog::Decision* d = findSettingsFallback(plan);
				Assert::IsNotNull(d);
				Assert::AreEqual(
					std::string("ignored: bad_key; pipeline_slots_off: unknown slot 'no_such_slot'"),
					d->reason);
			}
		}
	};
}
