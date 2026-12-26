#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// WP-24 captured-repeat render reuse (2026-10-24 draft, feat/repeat-reuse). CPU only: the upstream
// comparison rules, VP's policy (switch, Original pathway, arming window, temporal stages, hook
// state incl. opaque hooks), the visible counters, and a simulated 24-in-30 / 30-in-60 cadence.

#include <VP-V/modules/output/presentation/RepeatReuseAdapter.h>
#include <VP-V/modules/output/presentation/TemporalShaders.h>
#include <VP-V/modules/output/presentation/RepeatReuseRegistryKey.h>

#include <cstring>
#include <string>
#include <vector>
#include <libplacebo/tone_mapping.h>
#include <libplacebo/shaders/colorspace.h>
#include <VP-V/modules/scaling/shared/HybridBlend.h>
#include <VP-V/modules/scaling/shared/KernelTable.h>
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/modules/scaling/route_4k/Route4k.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>
#include <VP-V/modules/scaling/rebase/KernelInverse.h>
#include <VP-V/modules/drive/led_measure/SourceStatsDisplay.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusCurve.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutHostPolicy.h>
#include <VP-V/modules/drive/led_measure/LedMeasurementHook.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/SceneRestart.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/texture_restore/CrossfadeMix.h>
#include <VP-V/modules/output/dither/SigmaDeltaDomain.h>
#include <VP-V/modules/output/presentation/PresentationHostHelpers.h>
#include <algorithm>
#include <cmath>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace RepeatRenderReuse;
using namespace VpRepeatReuse;

namespace
{
	int kHookA = 0, kHookB = 0, kLed = 0, kOpaque = 0, kSigma = 0;

	std::vector<HookInfo> Hooks(uint64_t ledCompensationValue, bool opaque = false)
	{
		std::vector<HookInfo> h = {
			{ &kHookA, true, HookKind::Parameters, ledCompensationValue },   // e.g. LED compensation gamma
			{ &kHookB, true, HookKind::Static, 0 },                          // e.g. calibration LUT
			{ &kLed, true, HookKind::PictureNeutral, 0 },                    // LED measurement
			{ &kSigma, false, HookKind::Parameters, 99 },                    // sigma-delta (OUTPUT: runs again anyway)
		};
		if (opaque)
			h.push_back({ &kOpaque, true, HookKind::Opaque, 0 });
		return h;
	}

	RepeatFrameKey Key(uint64_t sequence, bool repeat)
	{
		RepeatFrameKey k;
		k.sourceSequence = sequence;
		k.cadenceRepeat = repeat;
		k.frameGeneration = 3;
		k.settingsGeneration = 7;
		k.geometry = 11;
		k.colour = 13;
		k.overlays = 17;
		return k;
	}

	Policy OnPolicy()
	{
		Policy p;
		p.SetOptions({ true, false });
		return p;
	}
}

namespace VpvTests
{
	TEST_CLASS(RepeatReusePolicyTests)
	{
	public:
		TEST_METHOD(RepeatOfTheCachedFrameIsReused)
		{
			Policy p = OnPolicy();
			const RepeatFrameKey first = Policy::Complete(Key(5, false), VpTemporal{}, Hooks(1));
			p.NoteFullRender(first, true);
			const RepeatFrameKey repeat = Policy::Complete(Key(5, true), VpTemporal{}, Hooks(1));
			Assert::IsTrue(p.Decide(repeat, true, 1.0).reuse);
			Assert::AreEqual(uint64_t{ 1 }, p.GetStats().reused);
		}

		TEST_METHOD(EveryUpstreamChangeRefusesWithItsReason)
		{
			struct Case { void (*change)(RepeatFrameKey&); Refusal want; };
			const Case cases[] = {
				{ [](RepeatFrameKey& k) { k.cadenceRepeat = false; }, Refusal::NotRepeat },
				{ [](RepeatFrameKey& k) { k.sourceSequence = 6; }, Refusal::OtherSource },
				{ [](RepeatFrameKey& k) { k.frameGeneration = 4; }, Refusal::StreamChanged },
				{ [](RepeatFrameKey& k) { k.settingsGeneration = 8; }, Refusal::SettingsChanged },
				{ [](RepeatFrameKey& k) { k.geometry = 12; }, Refusal::GeometryChanged },      // crop / placement moved
				{ [](RepeatFrameKey& k) { k.colour = 14; }, Refusal::ColourChanged },          // metadata / LUT
				{ [](RepeatFrameKey& k) { k.overlays = 18; }, Refusal::OverlaysChanged },      // subtitle / OSD changed
				{ [](RepeatFrameKey& k) { k.hookState = 1; }, Refusal::HookStateChanged },
				{ [](RepeatFrameKey& k) { k.extension = 1; }, Refusal::ExtensionChanged },
				{ [](RepeatFrameKey& k) { k.temporalRenderState = true; }, Refusal::TemporalState },
			};
			for (const Case& c : cases)
			{
				RepeatFrameKey cached = Key(5, false), now = Key(5, true);
				c.change(now);
				const Decision d = RepeatReuseRules::Compare(cached, true, now);
				Assert::IsFalse(d.reuse);
				Assert::IsTrue(d.refusal == c.want, (std::wstring(L"case: ") + std::to_wstring(static_cast<int>(c.want))).c_str());
			}
			Assert::IsTrue(RepeatReuseRules::Compare(Key(5, false), false, Key(5, true)).refusal == Refusal::NoCache);
		}

		TEST_METHOD(PreOutputParameterChangeRefusesOutputHooksDoNot)
		{
			Policy p = OnPolicy();
			p.NoteFullRender(Policy::Complete(Key(5, false), VpTemporal{}, Hooks(1)), true);
			// LED compensation ramping on the repeat refresh: the cached picture is stale.
			Assert::IsTrue(p.Decide(Policy::Complete(Key(5, true), VpTemporal{}, Hooks(2)), true, 1.0).refusal ==
				Refusal::HookStateChanged);
			// An OUTPUT-stage parameter (the sigma-delta's static_refresh) changes every refresh anyway.
			std::vector<HookInfo> h = Hooks(1);
			h[3].value = 100;
			Assert::IsTrue(p.Decide(Policy::Complete(Key(5, true), VpTemporal{}, h), true, 1.0).reuse);
			// The LED measurement (picture-neutral) present on the first present only: no effect.
			std::vector<HookInfo> noLed = Hooks(1);
			noLed.erase(noLed.begin() + 2);
			Assert::IsTrue(p.Decide(Policy::Complete(Key(5, true), VpTemporal{}, noLed), true, 1.0).reuse);
		}

		TEST_METHOD(OpaqueHookNeverReuses)
		{
			Policy p = OnPolicy();
			p.NoteFullRender(Policy::Complete(Key(5, false), VpTemporal{}, Hooks(1, true)), true);
			Assert::IsTrue(p.Decide(Policy::Complete(Key(5, true), VpTemporal{}, Hooks(1, true)), true, 1.0).refusal ==
				Refusal::HookStateOpaque);
		}

		TEST_METHOD(VpTemporalStagesRefuse)
		{
			for (int i = 0; i < 9; ++i)
			{
				VpTemporal t;
				bool* flags[] = { &t.phasePicture, &t.dejudderExtras, &t.crossfade, &t.startupHoldBlack, &t.calibrationPattern,
					&t.deinterlacing, &t.frameMixing, &t.peakDetection, &t.ledMeasurePerRefresh };
				*flags[i] = true;
				Policy p = OnPolicy();
				p.NoteFullRender(Policy::Complete(Key(5, false), VpTemporal{}, Hooks(1)), true);
				Assert::IsTrue(p.Decide(Policy::Complete(Key(5, true), t, Hooks(1)), true, 1.0).refusal == Refusal::TemporalState);
			}
		}

		TEST_METHOD(OffAndOriginalPathwayNeverReuse)
		{
			for (const Options o : { Options{ false, false }, Options{ true, true } })
			{
				Policy p;
				p.SetOptions(o);
				p.NoteFullRender(Policy::Complete(Key(5, false), VpTemporal{}, Hooks(1)), true);
				Assert::IsTrue(p.Decide(Policy::Complete(Key(5, true), VpTemporal{}, Hooks(1)), true, 1.0).refusal == Refusal::Disabled);
				Assert::IsFalse(p.WantArm(Key(6, false), 1.0));
			}
		}

		// Audit H1: arm only what can be reused.
		TEST_METHOD(ArmsOnlyWhenTheQueueHoldsAReusableRepeat)
		{
			Policy p = OnPolicy();
			RepeatFrameKey k = Policy::Complete(Key(1, false), VpTemporal{}, Hooks(1));
			Assert::IsFalse(p.WantArm(k, 0.0));                 // the queue holds no repeat of it
			k.nextIsRepeat = true;
			Assert::IsTrue(p.WantArm(k, 0.0));
			RepeatFrameKey repeat = k;
			repeat.cadenceRepeat = true;
			Assert::IsFalse(p.WantArm(repeat, 0.0));            // never on a repeat
			RepeatFrameKey opaque = Policy::Complete(Key(1, false), VpTemporal{}, Hooks(1, true));
			opaque.nextIsRepeat = true;
			Assert::IsFalse(p.WantArm(opaque, 0.0));            // e.g. AdaptiveDownscale active: no copy
			VpTemporal t;
			t.peakDetection = true;
			RepeatFrameKey temporal = Policy::Complete(Key(1, false), t, Hooks(1));
			temporal.nextIsRepeat = true;
			Assert::IsFalse(p.WantArm(temporal, 0.0));
		}

		TEST_METHOD(PersistentRefusalsBackOffArming)
		{
			Policy p = OnPolicy();
			VpTemporal t;
			t.crossfade = true;
			for (unsigned i = 0; i < kPersistentRefusalsToStop; ++i)
			{
				p.NoteFullRender(Policy::Complete(Key(10 + i, false), VpTemporal{}, Hooks(1)), true);
				p.Decide(Policy::Complete(Key(10 + i, true), t, Hooks(1)), true, 5.0);
			}
			RepeatFrameKey next = Policy::Complete(Key(20, false), VpTemporal{}, Hooks(1));
			next.nextIsRepeat = true;
			Assert::IsFalse(p.WantArm(next, 5.0 + kArmBackoffSeconds / 2));
			Assert::IsTrue(p.WantArm(next, 5.0 + kArmBackoffSeconds + 0.01));
		}

		TEST_METHOD(RefusedRepeatDoesNotReplaceTheReference)
		{
			Policy p = OnPolicy();
			p.NoteFullRender(Policy::Complete(Key(5, false), VpTemporal{}, Hooks(1)), true);
			p.NoteFullRender(Policy::Complete(Key(5, true), VpTemporal{}, Hooks(2)), false);   // a refused repeat, rendered in full
			Assert::IsTrue(p.Decide(Policy::Complete(Key(5, true), VpTemporal{}, Hooks(1)), true, 1.0).reuse);
		}

		TEST_METHOD(DrawFailureIsCountedAndVisible)
		{
			Policy p = OnPolicy();
			p.NoteFullRender(Policy::Complete(Key(5, false), VpTemporal{}, Hooks(1)), true);
			Assert::IsTrue(p.Decide(Policy::Complete(Key(5, true), VpTemporal{}, Hooks(1)), true, 1.0).reuse);
			p.NoteDrawFailed();
			Assert::AreEqual(uint64_t{ 0 }, p.GetStats().reused);
			Assert::IsTrue(p.GetStats().Line().find("reuse draw failed") != std::string::npos);
		}

		TEST_METHOD(CadenceSimulationCountsRepeats)
		{
			// 24-in-30 (2:2:2:2:... with one repeat in 5 refreshes) and 30-in-60 (every second refresh a
			// repeat), derived from the pattern - no fixed rate lists in the policy itself.
			struct Pattern { int refreshes; int unique; };
			for (const Pattern pat : { Pattern{ 5, 4 }, Pattern{ 2, 1 } })
			{
				Policy p = OnPolicy();
				uint64_t sequence = 0, armedFor = 0;
				int armedCount = 0;
				int repeats = 0;
				double t = 0.0;
				for (int cycle = 0; cycle < 60; ++cycle)
					for (int r = 0; r < pat.refreshes; ++r)
					{
						t += 1.0 / 60.0;
						const bool repeat = r >= pat.unique;
						if (!repeat)
							++sequence;
						RepeatFrameKey k = Policy::Complete(Key(sequence, repeat), VpTemporal{}, Hooks(1));
						k.nextIsRepeat = !repeat && r + 1 < pat.refreshes && r + 1 >= pat.unique;   // the queue's view
						if (!repeat && p.WantArm(k, t))
						{
							armedFor = sequence;
							++armedCount;
						}
						const Decision d = p.Decide(k, armedFor == sequence, t);
						if (repeat)
						{
							++repeats;
							// The queue announced every repeat, so every one finds its cache.
							Assert::IsTrue(d.reuse);
						}
						else
							p.NoteFullRender(k, armedFor == sequence);
					}
				Assert::AreEqual(static_cast<uint64_t>(repeats), p.GetStats().repeats);
				Assert::AreEqual(p.GetStats().repeats, p.GetStats().reused);
				Assert::AreEqual(p.GetStats().repeats, static_cast<uint64_t>(armedCount));   // one copy per reused repeat, no waste
			}
		}

		TEST_METHOD(UpstreamDefaultNeverReuses)
		{
			NeverReuse upstream;
			std::vector<const pl_hook*> hooks;
			upstream.PrepareFirstPresent(Key(5, true), hooks);
			Assert::IsTrue(hooks.empty());   // never arms a capture
			pl_frame destination{};
			pl_render_params params = pl_render_default_params;
			Assert::IsFalse(upstream.TryDrawRepeat(Key(5, true), nullptr, destination, params));
			Assert::AreEqual(uint64_t{ 1 }, upstream.GetStats().repeats);
			Assert::AreEqual(uint64_t{ 0 }, upstream.GetStats().reused);
		}

		TEST_METHOD(KeyFromHashesImageOverlaysAndFlagsTemporalParams)
		{
			pl_frame image{}, target{};
			image.crop = { 0, 0, 3840, 2160 };
			target.crop = { 0, 0, 2560, 1600 };
			pl_render_params params = pl_render_default_params;
			params.peak_detect_params = nullptr;
			params.deband_params = nullptr;
			params.frame_mixer = nullptr;
			const RepeatFrameKey a = KeyFrom(5, true, false, 1, 1, image, target, params, 7);
			Assert::IsFalse(a.temporalRenderState);
			// A target overlay (drawn again every refresh) does not change the key.
			pl_overlay ov{};
			target.overlays = &ov;
			target.num_overlays = 1;
			Assert::AreEqual(a.overlays, KeyFrom(5, true, false, 1, 1, image, target, params, 7).overlays);
			// An image overlay (baked into the cached picture) does.
			image.overlays = &ov;
			image.num_overlays = 1;
			Assert::AreNotEqual(a.overlays, KeyFrom(5, true, false, 1, 1, image, target, params, 7).overlays);
			// The LUT by generation, not by pointer.
			Assert::AreNotEqual(a.colour, KeyFrom(5, true, false, 1, 1, pl_frame{ image }, target, params, 8).colour);
			// Temporal per-render state.
			pl_deband_params deband = pl_deband_default_params;
			deband.grain = 4.0f;
			params.deband_params = &deband;
			Assert::IsTrue(KeyFrom(5, true, false, 1, 1, image, target, params, 7).temporalRenderState);
			params.deband_params = nullptr;
			params.peak_detect_params = &pl_peak_detect_default_params;
			Assert::IsTrue(KeyFrom(5, true, false, 1, 1, image, target, params, 7).temporalRenderState);
		}

		// Audit M1: a hook with an OUTPUT pass and an earlier stage would lose its OUTPUT pass in the
		// OUTPUT-only reuse draw - it makes the key opaque (with its reason on the status line).
		TEST_METHOD(MultiStageHookWithOutputIsOpaque)
		{
			pl_hook multi{}, outputOnly{}, early{};
			multi.stages = static_cast<pl_hook_stage>(PL_HOOK_RGB | PL_HOOK_OUTPUT);
			outputOnly.stages = PL_HOOK_OUTPUT;
			early.stages = PL_HOOK_PRE_OUTPUT;
			const std::vector<KnownHook> known = { { &early, HookKind::Static, 0, "test static" } };
			const auto infos = ClassifyHooks({ &multi, &outputOnly, &early }, known, nullptr);
			Assert::IsTrue(infos[0].kind == HookKind::Opaque);
			Assert::IsTrue(infos[0].beforeOutput);
			Assert::IsTrue(infos[1].kind == HookKind::Opaque);   // unknown native, but OUTPUT-only: outside the key
			Assert::IsFalse(infos[1].beforeOutput);
			Assert::IsTrue(infos[2].kind == HookKind::Static);
			const RepeatFrameKey k = Policy::Complete(Key(5, true), VpTemporal{}, infos);
			Assert::IsTrue(k.hookStateOpaque);
			Assert::IsTrue(k.opaqueDetail.find("OUTPUT pass") != std::string::npos);
			// Without the multi-stage hook the key is known.
			Assert::IsFalse(Policy::Complete(Key(5, true), VpTemporal{}, ClassifyHooks({ &outputOnly, &early }, known, nullptr)).hookStateOpaque);
		}

		// Audit M2: mpv shaders with per-render state are never static.
		TEST_METHOD(TemporalShaderTextIsRecognised)
		{
			auto t = [](const char* text) { return ShaderTextIsTemporal(text, std::strlen(text)); };
			Assert::IsTrue(t(R"(//!HOOK MAIN
vec4 hook() { return HOOKED_tex(HOOKED_pos) + vec4(random); })"));
			Assert::IsTrue(t(R"(//!HOOK MAIN
vec4 hook() { float f = float(frame % 2); return vec4(f); })"));
			Assert::IsTrue(t(R"(//!BUFFER state
//!VAR float x
//!HOOK MAIN
vec4 hook() { return vec4(0); })"));
			Assert::IsFalse(t(R"(//!HOOK MAIN
// frame and random only in a comment
vec4 hook() { return HOOKED_tex(HOOKED_pos); })"));
			Assert::IsFalse(t(R"(//!HOOK MAIN
vec4 hook() { float framed = 1.0; return vec4(framed); })"));   // not the identifier
			Assert::IsFalse(t(R"(/* random */ //!HOOK MAIN
vec4 hook() { return vec4(1); })"));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TemporalRegistryMakesTheHookOpaqueAndMovesTheSetGeneration)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TemporalRegistryMakesTheHookOpaqueAndMovesTheSetGeneration)
		{
			static const char text[] = R"(//!HOOK MAIN
vec4 hook() { return vec4(random); })";
			pl_hook mpvLike{};
			mpvLike.stages = PL_HOOK_RGB;
			int fakeFn = 0;
			mpvLike.hook = reinterpret_cast<pl_hook_res (*)(void*, const pl_hook_params*)>(&fakeFn);
			auto& reg = TemporalShaderRegistry::Global();
			const uint64_t before = reg.Generation();
			reg.Note(&mpvLike, text, std::strlen(text));
			struct ScopedTemporalForget
			{
				TemporalShaderRegistry& r;
				const pl_hook* h;
				~ScopedTemporalForget() { if (h) r.Forget(h); }
			} forgetGuard{ reg, &mpvLike };
			Assert::IsTrue(reg.Generation() > before);
			const auto infos = ClassifyHooks({ &mpvLike }, {}, reinterpret_cast<const void*>(mpvLike.hook));
			Assert::IsTrue(infos[0].kind == HookKind::Opaque);
			reg.Forget(&mpvLike);
			forgetGuard.h = nullptr;
			const auto plain = ClassifyHooks({ &mpvLike }, {}, reinterpret_cast<const void*>(mpvLike.hook));
			Assert::IsTrue(plain[0].kind == HookKind::Parameters);
			// The set generation is part of the hook state (L4).
			Assert::AreNotEqual(Policy::Complete(Key(5, true), VpTemporal{}, infos).hookState,
				Policy::Complete(Key(5, true), VpTemporal{}, plain).hookState);
		}

		// Audit H2: VP state outside the hook list joins the key.
		TEST_METHOD(VpExtensionCoversRebaseLutSubtitlesAndFallbacks)
		{
			const VpExtension base;
			VpExtension e = base;
			e.rebaseFactor = 0.5;   // a re-base pause ended on a repeat
			Assert::AreNotEqual(base.Signature(), e.Signature());
			e = base; e.rebaseKernel = 2;
			Assert::AreNotEqual(base.Signature(), e.Signature());
			e = base; e.lutSignature = 9;   // LUT reloaded in place
			Assert::AreNotEqual(base.Signature(), e.Signature());
			e = base; e.subtitleSignature = 3;   // donor flipped / glyph mapping moved
			Assert::AreNotEqual(base.Signature(), e.Signature());
			e = base; e.fallbacksSignature = 4;   // a sticky shed engaged
			Assert::AreNotEqual(base.Signature(), e.Signature());
			RepeatFrameKey cached = Key(5, false), now = Key(5, true);
			cached.extension = base.Signature();
			now.extension = e.Signature();
			Assert::IsTrue(RepeatReuseRules::Compare(cached, true, now).refusal == Refusal::ExtensionChanged);
		}

		// Modularity review: a registry change (slot off, order, Original, B3) refuses the reuse even
		// without a settings apply; the presentation slot switch turns the reuse off.
		TEST_METHOD(RegistryChangeRefusesAndSlotSwitchDisables)
		{
			PipelineSlots::Registry registry;
			VpExtension before;
			before.registryFingerprint = RegistryFingerprint(registry);
			registry.SetEnabled(PipelineSlots::Id::RepairDeband, false);   // e.g. a GPU-failure path
			VpExtension after = before;
			after.registryFingerprint = RegistryFingerprint(registry);
			Assert::AreNotEqual(before.registryFingerprint, after.registryFingerprint);
			RepeatFrameKey cached = Key(5, false), now = Key(5, true);
			cached.extension = before.Signature();
			now.extension = after.Signature();
			Assert::IsTrue(RepeatReuseRules::Compare(cached, true, now).refusal == Refusal::ExtensionChanged);
			PipelineSlots::Registry b3off;
			b3off.SetEntranceOnce(!b3off.EntranceOnce());
			Assert::AreNotEqual(RegistryFingerprint(PipelineSlots::Registry{}), RegistryFingerprint(b3off));
			PipelineSlots::Registry original;
			original.ApplyOriginalPathway();
			Assert::AreNotEqual(RegistryFingerprint(PipelineSlots::Registry{}), RegistryFingerprint(original));
			Policy p;
			p.SetOptions({ true, false, false });   // output.presentation switched off
			Assert::IsFalse(p.Active());
		}

		TEST_METHOD(SignatureIsExactOnFloats)
		{
			const float a = 1.0f, b = 1.0000001f;
			Assert::AreNotEqual(Signature().Add(a).Value(), Signature().Add(b).Value());
			Assert::AreEqual(Signature().Add(a).Add(std::string("x")).Value(), Signature().Add(a).Add(std::string("x")).Value());
		}

		TEST_METHOD(KeyFromHashesRotationPlanePlacementLutColorMapAndDoviAndGenerationHookParams)
		{
			pl_frame image{}, target{};
			image.num_planes = 1;
			image.crop = { 0, 0, 1920, 1080 };
			target.crop = { 0, 0, 1920, 1080 };
			pl_color_map_params cm = pl_color_map_default_params;
			pl_render_params params = pl_render_default_params;
			params.peak_detect_params = nullptr;
			params.deband_params = nullptr;
			params.frame_mixer = nullptr;
			params.color_map_params = &cm;

			const RepeatFrameKey base = KeyFrom(5, true, false, 1, 1, image, target, params, 0);

			// Rotation & plane placement (flipped, shift_x) change geometry.
			pl_frame rot = image;
			rot.rotation = PL_ROTATION_90;
			Assert::AreNotEqual(base.geometry, KeyFrom(5, true, false, 1, 1, rot, target, params, 0).geometry);

			pl_frame flipped = image;
			flipped.planes[0].flipped = true;
			Assert::AreNotEqual(base.geometry, KeyFrom(5, true, false, 1, 1, flipped, target, params, 0).geometry);

			pl_frame shifted = image;
			shifted.planes[0].shift_x = 0.5f;
			Assert::AreNotEqual(base.geometry, KeyFrom(5, true, false, 1, 1, shifted, target, params, 0).geometry);

			// Color map params & DoVi metadata change colour.
			pl_color_map_params cm2 = cm;
			cm2.contrast_recovery = cm.contrast_recovery + 0.25f;
			pl_render_params p2 = params;
			p2.color_map_params = &cm2;
			Assert::AreNotEqual(base.colour, KeyFrom(5, true, false, 1, 1, image, target, p2, 0).colour);

			pl_dovi_metadata dovi1{}, dovi2{};
			dovi1.nonlinear_offset[0] = 0.1f;
			dovi2.nonlinear_offset[0] = 0.2f;
			pl_frame imgDovi1 = image, imgDovi2 = image;
			imgDovi1.repr.dovi = &dovi1;
			imgDovi2.repr.dovi = &dovi2;
			Assert::AreNotEqual(
				KeyFrom(5, true, false, 1, 1, imgDovi1, target, params, 0).colour,
				KeyFrom(5, true, false, 1, 1, imgDovi2, target, params, 0).colour);

			// HookKind::Generation hashes dynamic pl_hook_par values in addition to generation.
			pl_var_data v{};
			v.f = 1.0f;
			pl_hook_par par{};
			par.type = PL_VAR_FLOAT;
			par.data = &v;
			pl_hook genHook{};
			genHook.stages = PL_HOOK_PRE_OUTPUT;
			genHook.parameters = &par;
			genHook.num_parameters = 1;
			const std::vector<KnownHook> known = { { &genHook, HookKind::Generation, 42u, "gen" } };
			const uint64_t valA = ClassifyHooks({ &genHook }, known, nullptr)[0].value;
			v.f = 2.0f;
			const uint64_t valB = ClassifyHooks({ &genHook }, known, nullptr)[0].value;
			Assert::AreNotEqual(valA, valB);
		}
	};

	TEST_CLASS(GroupBAuditScalingColourRepairAndOutputTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(M103_SourceRebaseCropDomainClampingPreventsLetterboxBarRingingBleed)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M103_SourceRebaseCropDomainClampingPreventsLetterboxBarRingingBleed)
		{
			// TEST-03: Call production SourceRebase + KernelInverse directly instead of a local lambda.
			Assert::AreEqual(1080, ::SourceRebase::ClassHeight("1080"));
			Assert::AreEqual(0.5, ::SourceRebase::Factor("1080", 2160), 1e-12);
			Assert::AreEqual(402, ::SourceRebase::Scaled(804, 0.5));

			const int idx = ::KernelInverse::Find("bicubic C0.5 (Catmull-Rom)");
			Assert::IsTrue(idx >= 0);
			const ::KernelInverse::Candidate& cand = ::KernelInverse::Candidates()[static_cast<size_t>(idx)];

			std::vector<float> clampedActive(64, 0.50f);
			std::vector<float> unclampedWithBar(64, 0.50f);
			for (int i = 0; i < 16; ++i)
				unclampedWithBar[static_cast<size_t>(i)] = 0.0f;

			std::vector<float> outClamped(32, 0.0f);
			std::vector<float> outUnclamped(32, 0.0f);
			::KernelInverse::InverseLine(cand, clampedActive.data(), 64, outClamped.data());
			::KernelInverse::InverseLine(cand, unclampedWithBar.data(), 64, outUnclamped.data());

			// Clamped active-domain input preserves flat 0.50 intensity; negative control with black-bar
			// taps across the boundary rings visibly above 0.50.
			Assert::AreEqual(0.50f, outClamped[8], 1e-4f);
			Assert::IsTrue(std::fabs(outUnclamped[8] - 0.50f) > 0.02f);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M104_HybridBlendPhysicsMotionNyquistDefocusAndAntiringLaws)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M104_HybridBlendPhysicsMotionNyquistDefocusAndAntiringLaws)
		{
			// 1. Half-integer sub-pixel phase shimmer collapses to 0 at v=0.5 px/frame vs 1.0 at rest (negative control).
			Assert::AreEqual(1.0f, ::HybridBlend::PhaseShimmerSurvival(0.0f), 1e-5f);
			Assert::AreEqual(0.0f, ::HybridBlend::PhaseShimmerSurvival(0.5f), 1e-5f);

			// 2. 180-degree shutter MTF envelope attenuates high-velocity motion vs stationary frame.
			Assert::AreEqual(1.0f, ::HybridBlend::ShutterMtfEnvelope(0.0f, 0.5f, 0.5f), 1e-5f);
			Assert::IsTrue(::HybridBlend::ShutterMtfEnvelope(2.5f, 0.5f, 0.5f) < 0.35f);

			// 3. Affine-invariant second-difference discontinuity is 0 on smooth affine zoom, high on occlusion shear.
			const float zoomDisc = ::HybridBlend::AffineInvariantDiscontinuity(
				2.0f, 0.0f, 1.0f, 0.0f, 1.0f, 3.0f, 0.0f, 1.0f, 2.0f, -1.0f, 1.0f, 2.0f, 1.0f, 1.0f);
			const float occlusionDisc = ::HybridBlend::AffineInvariantDiscontinuity(
				0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 6.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f);
			Assert::AreEqual(0.0f, zoomDisc, 1e-5f);
			Assert::IsTrue(occlusionDisc > 2.0f);

			// 4. Source Nyquist gate, optical defocus gate, and grain/quantization-aware antiring clamp.
			Assert::IsTrue(::HybridBlend::SourceNyquistGate(0.20f, 0.20f, 3) <
				::HybridBlend::SourceNyquistGate(0.95f, 0.95f, 3));
			Assert::AreEqual(1.0f, ::HybridBlend::OpticalDefocusGate(0.0f, 1.0f), 1e-5f);
			Assert::IsTrue(::HybridBlend::OpticalDefocusGate(0.9f, 1.0f) < 0.20f);

			const float clampedNoGrain = ::HybridBlend::PhysicsAntiringClamp(0.90f, 0.20f, 0.60f, 0.0f, 0.0f, 1.0f);
			const float clampedWithGrain = ::HybridBlend::PhysicsAntiringClamp(0.90f, 0.20f, 0.60f, 0.0016f, 1.0f / 255.0f, 1.0f);
			Assert::AreEqual(0.60f, clampedNoGrain, 1e-5f);
			Assert::IsTrue(clampedWithGrain > 0.60f && clampedWithGrain < 0.90f);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M105_M106_Route4kCflDownstreamAndAdaptiveDownscaleGenerationAndLargeRatioOverflow)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M105_M106_Route4kCflDownstreamAndAdaptiveDownscaleGenerationAndLargeRatioOverflow)
		{
			// M1-05: Route4k::Config defaults cflDownstream=false, and EntranceSegment::Segment::SetRoute4kCflDownstream
			// alters the production EntranceSegment cache epoch key (AddRoute4kKey) on an identical 2-plane frame.
			::Route4k::Config r4kCfg = {};
			Assert::IsFalse(r4kCfg.cflDownstream);

			struct StubEntranceHost final : ::EntranceSegment::Host
			{
				int stageRuns = 0;
				pl_gpu Gpu() const override { return nullptr; }
				pl_dispatch Dispatch() override { return nullptr; }
				void EngageFallback(const std::string&, const std::string&) override {}
				void ReleaseFallback(const std::string&) override {}
				bool FieldAhead(uint64_t, uint64_t, std::string&) override { return false; }
				Field FieldOf(uint64_t) const override { return {}; }
				NextUpload Next() const override { return {}; }
				void OnStagesRun() override { ++stageRuns; }
			};
			StubEntranceHost stubHost;
			::PipelineSlots::Registry slots;
			const bool entranceOnceOff = false;
			const double factorOne = 1.0;
			::EntranceSegment::Bindings bind{};
			bind.slots = &slots;
			bind.entranceOnceSetting = &entranceOnceOff;
			bind.rebaseFactor = &factorOne;
			bind.rebaseFactorX = &factorOne;
			::EntranceSegment::Segment seg(stubHost, bind);
			seg.PlanRoute4k("always_4k", "lanczos3", "hermite", 0.5, 1,
				1920, 1080, { 0.0f, 0.0f, 3840.0f, 2160.0f }, 3840, 2160, false,
				{ 0.0f, 0.0f, 1920.0f, 1080.0f }, nullptr, 0.0f, 0.5, nullptr, false);

			pl_frame twoPlane{};
			twoPlane.num_planes = 2;
			twoPlane.crop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
			::EntranceSegment::Request req{};
			req.sequence = 10u;
			req.source = &twoPlane;

			seg.SetRoute4kCflDownstream(false);
			seg.Run(req, twoPlane);
			Assert::AreEqual(1, stubHost.stageRuns);
			// Negative control: identical cflDownstream=false hits the entrance cache (0 extra stage runs).
			seg.Run(req, twoPlane);
			Assert::AreEqual(1, stubHost.stageRuns);
			// Flipping cflDownstream=true invalidates the production Route4k key (AddRoute4kKey) and re-runs stages.
			seg.SetRoute4kCflDownstream(true);
			seg.Run(req, twoPlane);
			Assert::AreEqual(2, stubHost.stageRuns);
			// Negative control: second run with cflDownstream=true hits the updated cache entry.
			seg.Run(req, twoPlane);
			Assert::AreEqual(2, stubHost.stageRuns);

			// M1-06: AdaptiveDownscale::Module::StateGeneration() increments on state changes, and production
			// ScalerKernels Lanczos-4 phase weights normalize to unity with radius 4.
			::AdaptiveDownscale::Module downscaler;
			const uint64_t gen0 = downscaler.StateGeneration();
			::AdaptiveDownscale::Settings s = {};
			s.antiring = 0.75f;
			downscaler.SetFrame(s, 1, 1.0f / 24.0f);
			const uint64_t gen1 = downscaler.StateGeneration();
			Assert::IsTrue(gen1 != gen0);

			::ScalerKernels::Spec l4Spec{};
			Assert::IsTrue(::ScalerKernels::ParseToken("lanczos4", l4Spec));
			Assert::AreEqual(4.0, ::ScalerKernels::Radius(l4Spec), 1e-12);
			const ::ScalerKernels::PhaseTaps l4Phase = ::ScalerKernels::Phase(l4Spec, 0.25);
			Assert::AreEqual<size_t>(11u, l4Phase.taps.size());
			double weightSum = 0.0;
			for (float w : l4Phase.taps)
				weightSum += static_cast<double>(w);
			Assert::AreEqual(1.0, weightSum, 1e-5);
			// Negative control: unknown kernel token must be rejected without mutating out.
			::ScalerKernels::Spec badSpec = l4Spec;
			Assert::IsFalse(::ScalerKernels::ParseToken("not_a_real_kernel", badSpec));
			Assert::AreEqual(4, badSpec.radius);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M201_Hdr10PlusSt2094CurveBuildsMonotonicBezierAndRejectsNonMonotonicAnchors)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M201_Hdr10PlusSt2094CurveBuildsMonotonicBezierAndRejectsNonMonotonicAnchors)
		{
			SceneHdr10PlusOotf valid = {};
			valid.present = true;
			valid.monotonic = true;
			valid.targetLuma = 400.0f;
			valid.kneeX = 0.50f;
			valid.kneeY = 0.45f;
			valid.numAnchors = 3;
			valid.anchors[0] = 0.30f;
			valid.anchors[1] = 0.62f;
			valid.anchors[2] = 0.86f;

			std::string reason;
			Assert::IsTrue(::Hdr10PlusCurve::ValidateOotf(valid, &reason));
			Assert::AreEqual("vp-st2094-40", ::Hdr10PlusCurve::Function().name);

			const ::Hdr10PlusCurve::Curve curve =
				::Hdr10PlusCurve::Build(0.005, 4000.0, &valid, 0.005, 1000.0);
			Assert::IsTrue(curve.metadataValid);
			const double n200 = curve.MapNits(200.0);
			const double n1000 = curve.MapNits(1000.0);
			const double n4000 = curve.MapNits(4000.0);
			Assert::IsTrue(n200 < n1000 && n1000 < n4000);
			Assert::IsTrue(n4000 <= 1000.0 + 1e-3);

			// Negative control: decreasing bezier anchor violates ST 2094-40 monotonicity.
			SceneHdr10PlusOotf invalid = valid;
			invalid.anchors[1] = 0.95;
			invalid.anchors[2] = 0.40;
			Assert::IsFalse(::Hdr10PlusCurve::ValidateOotf(invalid, &reason));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M202_M203_M205_CalibrationLutNormalizedDomainGuardPreTakeLutAutoAndReadbackUnpack)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M202_M203_M205_CalibrationLutNormalizedDomainGuardPreTakeLutAutoAndReadbackUnpack)
		{
			// M2-02: Non-normalized LUT domains (PL_LUT_LINEAR / PL_LUT_CONVERSION / custom shaper) must fall back cleanly.
			::CalibrationLutHost::StageFacts normFacts =
				::CalibrationLutHost::FrameStageFacts("auto", "vp", false, true);
			normFacts.normalizedLutDomain = true;
			Assert::IsTrue(::CalibrationLutHost::UseVpStage(normFacts, false));

			::CalibrationLutHost::StageFacts linearLutFacts = normFacts;
			linearLutFacts.normalizedLutDomain = false;
			Assert::IsFalse(::CalibrationLutHost::UseVpStage(linearLutFacts, false));

			// M2-03: Frame-0 DynamicDrive presence (dynamicDriveMeasures=true) keeps VP LUT stage before TakeLut runs.
			const bool wantsWithDrive = ::CalibrationLutHost::AutoStepWants(false, false, true);
			const bool wantsWithoutDrive = ::CalibrationLutHost::AutoStepWants(false, false, false);
			Assert::IsTrue(::CalibrationLutHost::AutoKeepsVpStage(true, wantsWithDrive));
			Assert::IsFalse(::CalibrationLutHost::AutoKeepsVpStage(true, wantsWithoutDrive));

			// M2-05: UnpackReadbackPixel decodes R8G8B8A8, B8G8R8A8, and R10G10B10A2 without channel cross-talk.
			const uint32_t rgba8Word = (255u) | (128u << 8) | (16u << 16) | (255u << 24);
			const uint32_t bgra8Word = (16u) | (128u << 8) | (255u << 16) | (255u << 24);
			const uint32_t rgb10Word = (1023u) | (512u << 10) | (64u << 20) | (3u << 30);

			uint16_t outRgba[3] = {};
			uint16_t outBgra[3] = {};
			uint16_t outRgb10[3] = {};
			::CalibrationLutHost::UnpackReadbackPixel(DXGI_FORMAT_R8G8B8A8_UNORM, rgba8Word, outRgba);
			::CalibrationLutHost::UnpackReadbackPixel(DXGI_FORMAT_B8G8R8A8_UNORM, bgra8Word, outBgra);
			::CalibrationLutHost::UnpackReadbackPixel(DXGI_FORMAT_R10G10B10A2_UNORM, rgb10Word, outRgb10);
			Assert::AreEqual<unsigned>(255u, outRgba[0]);
			Assert::AreEqual<unsigned>(outRgba[0], outBgra[0]);
			Assert::AreEqual<unsigned>(outRgba[1], outBgra[1]);
			Assert::AreEqual<unsigned>(outRgba[2], outBgra[2]);
			Assert::AreEqual<unsigned>(1023u, outRgb10[0]);
			Assert::AreEqual<unsigned>(512u, outRgb10[1]);
			Assert::AreEqual<unsigned>(64u, outRgb10[2]);

			// Negative control: misreading 8-bit RGBA word as R10G10B10A2 corrupts full-white R=1023 down to 255.
			uint16_t wrongRgb10[3] = {};
			::CalibrationLutHost::UnpackReadbackPixel(DXGI_FORMAT_R10G10B10A2_UNORM, rgba8Word, wrongRgb10);
			Assert::AreEqual<unsigned>(255u, wrongRgb10[0]);
			Assert::AreNotEqual<unsigned>(1023u, wrongRgb10[0]);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M204_LedMeasurementBoostKneeSmoothstepEliminatesNearBlackPowerLawExplosion)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M204_LedMeasurementBoostKneeSmoothstepEliminatesNearBlackPowerLawExplosion)
		{
			// TEST-03: Call production LedDrive::SourceStatsDisplay::MeasureDisplayFrame directly.
			::LedDrive::SourceStatsDisplay::MeasureParams kneed{};
			kneed.rect = { 0.0, 0.0, 1.0, 1.0 };
			kneed.boost = 1.6;
			kneed.boostKnee = 0.05;
			kneed.boostKneeWidth = 0.05;
			kneed.peakFullCoverage = false;

			auto measureUniform = [](double level, const ::LedDrive::SourceStatsDisplay::MeasureParams& mp) -> double {
				return ::LedDrive::SourceStatsDisplay::MeasureDisplayFrame(
					8, 8, [level](int, int, double& r, double& g, double& b) {
						r = g = b = level;
						return true;
					}, mp).apl;
			};

			const double deepBlack = measureUniform(0.01, kneed);
			const double midToe = measureUniform(0.075, kneed);
			const double bright = measureUniform(0.20, kneed);
			Assert::IsTrue(deepBlack < midToe && midToe < bright);

			// Negative control: disabling boostKnee collapses near-black power-law response below the kneed toe.
			::LedDrive::SourceStatsDisplay::MeasureParams unkneed = kneed;
			unkneed.boostKnee = 0.0;
			const double unkneedDeepBlack = measureUniform(0.01, unkneed);
			Assert::IsTrue(deepBlack - unkneedDeepBlack > 0.15);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M301_M302_M303_M304_M305_RepairPhysicsRailExclusionRampGateExtremaClampSubpixelMixAndFlashVeto)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M301_M302_M303_M304_M305_RepairPhysicsRailExclusionRampGateExtremaClampSubpixelMixAndFlashVeto)
		{
			// M3-01 / M3-02 (TEST-03): Call production VpDebander::Strength directly.
			// 8-bit content in a 10-bit signal reading ~8.8 effective bits snaps to 8-bit (6.0 codes = 1.5 * 4),
			// whereas snapLevels=false under-estimates (< 4.0 codes, negative control) and true 10-bit returns 0.
			const double snapped8In10 = ::VpDebander::Strength(8.8, 10, 1.0, false, true);
			const double unsnapped8In10 = ::VpDebander::Strength(8.8, 10, 1.0, false, false);
			const double true10Bit = ::VpDebander::Strength(9.7, 10, 1.0, false, true);
			Assert::AreEqual(6.0, snapped8In10, 1e-6);
			Assert::IsTrue(unsnapped8In10 < 4.0);
			Assert::AreEqual(0.0, true10Bit, 1e-6);

			// M3-03: TextureRestore::Params / DetailPulse::Params defaults + production EffectiveCap / FineBandCap clamping.
			::TextureRestore::Params trCfg = {};
			::DetailPulse::Params dpParams = {};
			Assert::IsFalse(trCfg.localExtremaClamp);
			Assert::IsFalse(dpParams.localExtremaClamp);
			Assert::AreEqual(::TextureRestore::kCapMin, ::TextureRestore::EffectiveCap(0.25), 1e-12);
			Assert::AreEqual(1.5, ::TextureRestore::EffectiveCap(1.5), 1e-12);
			Assert::AreEqual(::TextureRestore::kCapMax, ::TextureRestore::EffectiveCap(3.5), 1e-12);
			Assert::AreNotEqual(::TextureRestore::EffectiveCap(1.5), ::TextureRestore::EffectiveCap(2.0));
			Assert::AreEqual(::DetailPulse::kCapMin, ::DetailPulse::FineBandCap(0.25), 1e-12);
			Assert::AreEqual(1.05, ::DetailPulse::FineBandCap(1.05), 1e-12);
			Assert::AreEqual(1.0 + ::DetailPulse::kGrainGainBound, ::DetailPulse::FineBandCap(1.35), 1e-12);
			// Negative control: FineBandCap stays strictly tighter than mid-band ClampCap at default 1.35 cap.
			Assert::IsTrue(::DetailPulse::FineBandCap(1.35) < ::DetailPulse::ClampCap(1.35));

			// M3-04 (TEST-03): Call production CrossfadeMix::MixValue and MixInsertIndex directly.
			Assert::AreEqual(0.10, ::CrossfadeMix::MixValue(0.10, 0.50, 0.0), 1e-12);
			Assert::AreEqual(0.30, ::CrossfadeMix::MixValue(0.10, 0.50, 0.5), 1e-12);
			Assert::AreEqual(0.50, ::CrossfadeMix::MixValue(0.10, 0.50, 1.0), 1e-12);
			Assert::AreEqual(0.10, ::CrossfadeMix::MixValue(0.10, 0.50, -0.5), 1e-12);
			Assert::AreEqual(0.50, ::CrossfadeMix::MixValue(0.10, 0.50, 1.5), 1e-12);
			// Negative control: endpoints at w=0 vs w=0.5 must differ by 0.20.
			Assert::IsTrue(std::fabs(::CrossfadeMix::MixValue(0.10, 0.50, 0.5) - ::CrossfadeMix::MixValue(0.10, 0.50, 0.0)) > 0.19);
			pl_hook preHook{}, lateHook{}, outHook{};
			preHook.stages = PL_HOOK_RGB;
			lateHook.stages = PL_HOOK_PRE_OUTPUT;
			outHook.stages = PL_HOOK_OUTPUT;
			const pl_hook* chain[3] = { &preHook, &lateHook, &outHook };
			const std::vector<const pl_hook*> fromHooks = ::CrossfadeMix::FromPathHooks(chain, 3, &lateHook);
			Assert::AreEqual<size_t>(2, fromHooks.size());
			Assert::AreEqual<size_t>(2, ::CrossfadeMix::MixInsertIndex(fromHooks, &lateHook));

			// M3-05: VpDetailRestore::SceneRestartOf honours vectorVeto=true when motion vectors prove continuity across a flash cut.
			::VpDetailRestore::SceneReaderFn cutReader = [](uint64_t, FrameAnalysis::Scene& s) -> bool {
				s = {};
				s.confirmed = true;
				s.cut = true;
				s.cutStrength = 1.0f;
				return true;
			};
			::VpDetailRestore::VectorTrustReaderFn highTrust = [](uint64_t, double* trustOut) -> bool {
				if (trustOut != nullptr)
					*trustOut = 0.95;
				return true;
			};
			// RP-19 (AUDIT-3-8-A §5 granted): confirmed scene cut restarts even when vectorVeto=true (vectorVetoed stays false).
			const ::VpDetailRestore::SceneRestartAnswer vetoed =
				::VpDetailRestore::SceneRestartOf(42, cutReader, false, true, highTrust, nullptr);
			Assert::IsTrue(vetoed.restart);
			Assert::IsFalse(vetoed.vectorVetoed);

			// Negative control: without vectorVeto, the same flash cut dumps temporal history (restart == true).
			const ::VpDetailRestore::SceneRestartAnswer unvetoed =
				::VpDetailRestore::SceneRestartOf(42, cutReader, false, false, highTrust, nullptr);
			Assert::IsTrue(unvetoed.restart);
			Assert::IsFalse(unvetoed.vectorVetoed);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M404_M405_SigmaDeltaStudioWhiteSymmetryAndRepeatReuseGenerationAndLedClassification)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M404_M405_SigmaDeltaStudioWhiteSymmetryAndRepeatReuseGenerationAndLedClassification)
		{
			// M4-04: Studio-limited 8-bit [16..235] and 10-bit [64..940] white ceiling clamps legal studio white dither
			// strictly at code 235 (no WTW code-236 spill), while preserving genuine super-white x = 242.4 > white.
			const ::SigmaDeltaDomain::CodeLimits lim8 = ::SigmaDeltaDomain::Limits(8, false);
			const ::SigmaDeltaDomain::CodeLimits lim10 = ::SigmaDeltaDomain::Limits(10, false);
			Assert::AreEqual(16.0, lim8.black, 1e-6);
			Assert::AreEqual(235.0, lim8.white, 1e-6);
			Assert::AreEqual(64.0, lim10.black, 1e-6);
			Assert::AreEqual(940.0, lim10.white, 1e-6);

			double rWhite = 0.45;
			double dWhite = 0.25;
			const double qWhite = ::SigmaDeltaDomain::QuantiseStep(234.9, rWhite, dWhite, lim8, 0.45);
			Assert::AreEqual(235.0, qWhite, 1e-6);

			// WTW preservation control: super-white input above 235 is NOT clipped down to 235.
			double rWtw = 0.0;
			double dWtw = 0.0;
			const double qWtw = ::SigmaDeltaDomain::QuantiseStep(242.4, rWtw, dWtw, lim8, 0.0);
			Assert::IsTrue(qWtw >= 242.0);

			// M4-05: BuildRepeatReuseContext registers occlusionMaskHook, AdaptiveDownscale StateGeneration(),
			// and flags ledMeasurePerRefresh only when running per-refresh (ledPerSourceFrame == false)
			// while keeping occlusionMaskHook out of exclude[].
			pl_hook dummyOccHook = {};
			pl_hook dummyLedHook = {};
			std::vector<const pl_hook*> frameHooks = { &dummyOccHook, &dummyLedHook };
			::ExtendedRange::Hooks erHooks = {};
			::AdaptiveDownscale::Module ad;
			::PipelineSlots::Registry slots;
			pl_frame img = {};
			pl_frame tgt = {};

			::Vpv::PresentationHost::RepeatReuseHost hostPerRefresh{
				false, false, false, false, false, false,
				frameHooks, &dummyLedHook, nullptr, nullptr, nullptr, nullptr,
				erHooks, ad, 1.0, 1.0, -1, 0, std::string(), slots, nullptr,
				&dummyOccHook, {}, 0, false
			};
			const ::VpRepeatReuse::VpContext ctxPerRefresh =
				::Vpv::PresentationHost::BuildRepeatReuseContext(hostPerRefresh, img, tgt);

			::Vpv::PresentationHost::RepeatReuseHost hostPerSource = hostPerRefresh;
			hostPerSource.ledPerSourceFrame = true;
			const ::VpRepeatReuse::VpContext ctxPerSource =
				::Vpv::PresentationHost::BuildRepeatReuseContext(hostPerSource, img, tgt);

			Assert::IsTrue(ctxPerRefresh.knownCount >= 2);
			Assert::IsTrue(ctxPerRefresh.temporal.ledMeasurePerRefresh);
			Assert::IsFalse(ctxPerSource.temporal.ledMeasurePerRefresh);
			Assert::AreEqual(1, ctxPerSource.excludeCount);
			Assert::IsTrue(ctxPerSource.exclude[0] == &dummyLedHook);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M103b_SourceRebaseAndKernelInverseProductionClampedLineVsBarBleed)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M103b_SourceRebaseAndKernelInverseProductionClampedLineVsBarBleed)
		{
			Assert::AreEqual(1080, ::SourceRebase::ClassHeight("1080"));
			Assert::AreEqual(0.5, ::SourceRebase::Factor("1080", 2160), 1e-12);
			Assert::AreEqual(540, ::SourceRebase::Scaled(1080, 0.5));
			const int idx = ::KernelInverse::Find("bicubic C0.5 (Catmull-Rom)");
			Assert::IsTrue(idx >= 0);
			const ::KernelInverse::Candidate& cand = ::KernelInverse::Candidates()[static_cast<size_t>(idx)];
			// Clamped active-picture line (replicate border at y=cropTop) vs unclamped black-bar container line:
			std::vector<float> clamped4k(64, 0.50f);
			std::vector<float> unclamped4k(64, 0.50f);
			for (int i = 0; i < 16; ++i)
				unclamped4k[static_cast<size_t>(i)] = 0.0f;
			std::vector<float> outClamped(32, 0.0f), outUnclamped(32, 0.0f);
			::KernelInverse::InverseLine(cand, clamped4k.data(), 64, outClamped.data());
			::KernelInverse::InverseLine(cand, unclamped4k.data(), 64, outUnclamped.data());
			Assert::AreEqual(0.50f, outClamped[8], 1e-4f);
			// Negative control: feeding unclamped 0.0 black-bar taps across the 2x inverse boundary rings above 0.50.
			Assert::IsTrue(std::fabs(outUnclamped[8] - 0.50f) > 0.02f);

			// Production EntranceSegment::NormalisedActivePicture active-letterbox vs hasPicture=false negative control.
			const pl_rect2df fullCrop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
			const pl_rect2df activeNorm = ::EntranceSegment::NormalisedActivePicture(
				1920, 1080, true, 1920, 1080, 0, 138, 1920, 942, fullCrop);
			Assert::AreEqual(0.0f, activeNorm.x0, 1e-6f);
			Assert::AreEqual(138.0f / 1080.0f, activeNorm.y0, 1e-6f);
			Assert::AreEqual(1.0f, activeNorm.x1, 1e-6f);
			Assert::AreEqual(942.0f / 1080.0f, activeNorm.y1, 1e-6f);
			const pl_rect2df noPicNorm = ::EntranceSegment::NormalisedActivePicture(
				1920, 1080, false, 1920, 1080, 0, 138, 1920, 942, fullCrop);
			Assert::AreEqual(0.0f, noPicNorm.x0, 1e-6f);
			Assert::AreEqual(0.0f, noPicNorm.y0, 1e-6f);
			Assert::AreEqual(1.0f, noPicNorm.x1, 1e-6f);
			Assert::AreEqual(1.0f, noPicNorm.y1, 1e-6f);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M204b_SourceStatsDisplayProductionShadowToeMatchesLinearKneeSlope)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M204b_SourceStatsDisplayProductionShadowToeMatchesLinearKneeSlope)
		{
			::LedDrive::SourceStatsDisplay::MeasureParams kneed{};
			kneed.rect = { 0.0, 0.0, 1.0, 1.0 };
			kneed.boost = 1.6;
			kneed.boostKnee = 0.05;
			kneed.boostKneeWidth = 0.05;
			kneed.peakFullCoverage = false;

			auto evalUniformCode = [&](double level, const ::LedDrive::SourceStatsDisplay::MeasureParams& mp) -> double {
				const auto rec = ::LedDrive::SourceStatsDisplay::MeasureDisplayFrame(
					12, 12, [level](int, int, double& r, double& g, double& b) {
						r = g = b = level;
						return true;
					}, mp);
				return rec.apl;
			};

			const double c0 = evalUniformCode(0.0, kneed);
			const double cToe = evalUniformCode(0.02, kneed);
			const double cMid = evalUniformCode(0.075, kneed);
			const double cHi = evalUniformCode(0.15, kneed);
			const double expectedToe = ::LedDrive::SourceStatsDisplay::kLimitedBlack +
				::LedDrive::SourceStatsDisplay::kLimitedSpan * (0.02 * std::pow(0.05, 0.6));
			Assert::AreEqual(expectedToe, cToe, 0.05);
			Assert::IsTrue(c0 < cToe && cToe < cMid && cMid < cHi);

			// Negative control: disabling boostKnee collapses near-black pow(0.02, 1.6) below the C1 linear toe.
			::LedDrive::SourceStatsDisplay::MeasureParams unkneed = kneed;
			unkneed.boostKnee = 0.0;
			const double cUnkneed = evalUniformCode(0.02, unkneed);
			Assert::IsTrue(cToe - cUnkneed > 0.25);
		}
	};
}
