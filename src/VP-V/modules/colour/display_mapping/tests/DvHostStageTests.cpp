/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// WP-14 (2026-10-25): the DV glue moved out of the renderer host (DvHostStage.h,
// DvGpuUnpackSession.h). CPU only, no GPU device: the fallback entries each hook point engages
// and releases, the ingress status tail, the tunnel deband skips, the Dolby-style curve switch
// and its fallback, the trims' states (idle, calibration LUT, shader missing) and the carry of
// "shader missing" into the next frame's curve decision, the GPU unpack session's log/fallback
// rules. The GPU sides (trim shader parity, the unpack itself) stay with the DV GPU checks.
//
// PKG-INA1 (DV metadata-loss visibility; spec vp-handover/p3-audit/ina1-spec.md section 7), class
// DvBlackPictureRowTests at the end of this file. Assumed signatures and texts (spec 6.2):
//   void DvHostStage::OnTunnelState(bool tunnelActive, const VpvDolbyVisionMetadata* dm, bool container12Bit = false);
//   row "Dolby Vision metadata" engaged iff tunnelActive && (!dm || dm->requiresBlackFrame), constant reasons in order:
//     !dm             "no converted Dolby Vision picture: black"
//     container12Bit  "a 12-bit RGB container cannot carry the Dolby Vision tunnel: black"
//     !dm->valid      "metadata lost: black until fresh metadata"
//     otherwise       "no valid tunnel header: black until a trusted picture"
//   while that row is engaged "DV metadata" is released; otherwise the held/static "DV metadata" logic is unchanged.
// Only the 2-argument call is written directly; the 3-argument call goes through an expression-SFINAE probe, so the
// file compiles on c9a7edae8 and that test fails there with "3-argument OnTunnelState missing".
#include "pch.h"
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include "CppUnitTest.h"

#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/modules/input/signal/DvGpuUnpackSession.h>
#include <VP-V/segments/OutputSegments.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutStage.h>
#include <VP-V/modules/drive/led_measure/LedMeasurementHook.h>
#include <VP-V/core/lib/DisplayProfile.h>
#include <VP-V/core/lib/MappingPolicy.h>
#include <VP-V/core/lib/SceneDescriptor.h>
#include <VP-V/modules/input/signal/DvTunnelMetadataExtension.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionTunnelFormatter.h>
#include <VP-V/tests/support/DolbyVisionTunnelSender.h>
#include <DebugLog.h>

// Declared in DvDisplayProfileAdapter.cpp (compiled into VideoProcessor-Lib).
DisplayProfile BuildRendererDisplayProfile(double targetNits, double renderBlackNits,
	enum pl_color_transfer transfer, enum pl_color_primaries primaries,
	const std::string& displayBitDepth);
DisplayProfile EvaluateSceneDisplayProfileShadow(const SceneDescriptor& frameScene,
	const pl_hdr_metadata& imageHdr, double targetNits, double renderBlackNits,
	enum pl_color_transfer transfer, enum pl_color_primaries primaries,
	const std::string& displayBitDepth,
	uint32_t& matchLoggedSources, uint32_t& mismatchLoggedSources);

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace DvHost
	{
		// The fallback registry as the host sees it: id -> reason while engaged.
		struct Registry
		{
			std::map<std::string, std::string> engaged;
			std::vector<std::string> released;
			DvHostStage::Engage Engage() { return [this](const char* id, const std::string& r) { engaged[id] = r; }; }
			DvHostStage::Release Release() { return [this](const char* id) { engaged.erase(id); released.push_back(id); }; }
			bool Has(const char* id) const { return engaged.count(id) != 0; }
		};

		// A loader whose shader files never load (no GPU, no shaders folder in the test).
		inline CustomHookChain::Loader NoShaders()
		{
			return {
				[](const std::string&, std::string&, std::string& reason) { reason = "not found (test)"; return false; },
				[](const std::string&) -> const pl_hook* { return nullptr; },
				[](const pl_hook*& hook) { hook = nullptr; } };
		}

		inline VpvDolbyVisionMetadata TrimmedDm()
		{
			VpvDolbyVisionMetadata dm;
			dm.valid = true;
			dm.sourceMinPq = 62;
			dm.sourceMaxPq = 3696;
			dm.hasSceneMetadata = true;
			dm.sceneMinPq = 62;
			dm.sceneAvgPq = 1500;
			dm.sceneMaxPq = 3000;
			VpvDolbyVisionMetadata::Trim t;
			t.level = 2;
			t.targetMaxPq = 2081;   // ~100 nits
			t.slope = 2400;
			t.offset = 2048;
			t.power = 2048;
			t.chromaWeight = 2048;
			t.saturationGain = 2048;
			dm.trims[dm.trimCount++] = t;
			return dm;
		}

		inline pl_frame Picture(bool dolbyVision)
		{
			pl_frame f{};
			f.repr = pl_color_repr_unknown;
			f.repr.sys = dolbyVision ? PL_COLOR_SYSTEM_DOLBYVISION : PL_COLOR_SYSTEM_BT_2020_NC;
			f.color = pl_color_space_hdr10;
			return f;
		}

		inline pl_frame Target(enum pl_color_transfer trc, float peakNits)
		{
			pl_frame f{};
			f.color.primaries = PL_COLOR_PRIM_BT_2020;
			f.color.transfer = trc;
			f.color.hdr.max_luma = peakNits;
			return f;
		}

		// A loader whose files always "load" as one dummy hook (no GPU): counts the emitted hooks.
		inline const pl_hook* DummyHook()
		{
			// A known stage (CustomHookChain drops a hook with no //!HOOK stage).
			static const pl_hook hook = []() { pl_hook h{}; h.stages = PL_HOOK_PRE_OUTPUT; return h; }();
			return &hook;
		}
		inline CustomHookChain::Loader DummyShaders()
		{
			return {
				[](const std::string&, std::string& source, std::string&) { source = "//!HOOK MAIN\n"; return true; },
				[](const std::string&) -> const pl_hook* { return DummyHook(); },
				[](const pl_hook*& hook) { hook = nullptr; } };
		}

		// The value of a named shader parameter, or nullptr when the list does not carry it.
		inline const double* Param(const DvHostStage::ParameterList& list, const char* name)
		{
			for (const auto& entry : list)
				if (std::strcmp(entry.first, name) == 0)
					return &entry.second;
			return nullptr;
		}
		inline double ParamOr(const DvHostStage::ParameterList& list, const char* name, double missing)
		{
			const double* v = Param(list, name);
			return v ? *v : missing;
		}

		// One render frame as the host runs it (group D): DvHostStage phase 1, the S2 output
		// segment collecting (the ONE emitter of the trims hook), DvHostStage phase 2.
		struct Run
		{
			std::string mode = "libplacebo";
			bool trims = true;
			std::string curve = "bt2390";
			std::string folder;
			bool colourRuns = true;
			int trimsSlot = -1;                          // -1: the dm_trims slot follows colourRuns; 0 / 1: forced off / on (GEM-004)
			DvHostStage::ParameterList lastParams;       // the trims parameters phase 1 handed to the segment this frame
			bool lastTrimsWanted = false;
			VideoState state;
			size_t trimsHooks = 0;                       // the segment's count this frame
			std::vector<PipelineSlots::Id> tags;         // the slots the segment tagged this frame

			void Frame(DvHostStage& stage, const pl_frame& image, const pl_frame& target,
				const VpvDolbyVisionMetadata* dm, pl_color_map_params& params, std::vector<const pl_hook*>& hooks)
			{
				CustomHookChain::TemplateValues templates;
				OutputSegments::ColourFrame colourFrame;
				std::vector<const pl_hook*> user;
				colourFrame.userPreOutput = &user;
				const bool trimsRuns = trimsSlot < 0 ? colourRuns : trimsSlot != 0;
				stage.PrepareToneAndTrims({ mode, trims, curve, folder, colourRuns, image, target, dm, 2.4, state, nullptr, 1, trimsRuns },
					params, templates, colourFrame.dvTrims, colourFrame.dv);
				lastParams = colourFrame.dv;
				lastTrimsWanted = colourFrame.dvTrims;
				CustomHookChain::Chain tone(NoShaders()), comp(NoShaders());
				LedDrive::MeasurementHook measure;
				CalibrationLutStage::Hook lut;
				OutputSegments::OutputColourSegment s2(tone, stage.TrimsHook(), measure, comp, lut);
				PipelineSlots::Registry registry;
				registry.SetEnabled(PipelineSlots::Id::ColourDmTrims, trimsRuns);
				registry.SetEnabled(PipelineSlots::Id::ColourDmCurve, colourRuns);
				tags.clear();
				const OutputSegments::ColourCounts counts = s2.Collect(colourFrame, registry, hooks,
					[this, &hooks](size_t start, PipelineSlots::Id slot) { for (size_t i = start; i < hooks.size(); ++i) tags.push_back(slot); });
				trimsHooks = counts.dvTrims;
				stage.FinishTrims(counts.dvTrims);
			}
		};
	}

	TEST_CLASS(DvHostStageTests)
	{
	public:
		TEST_METHOD(MetadataHoldEngagesAndOutsideATunnelEverythingIsReleased)
		{
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
			VpvDolbyVisionMetadata dm = TrimmedDm();
			dm.reusedPreviousDm = true;
			dm.dmHoldPhase = static_cast<uint8_t>(DvMetadataHold::Phase::Held);
			stage.OnTunnelState(true, &dm);
			Assert::IsTrue(reg.Has("DV metadata"));
			Assert::AreEqual(std::string("packet rejected: the previous picture's DM held"), reg.engaged["DV metadata"]);
			stage.OnTunnelState(true, nullptr);   // no payload: released
			Assert::IsFalse(reg.Has("DV metadata"));
			reg.released.clear();
			stage.OnTunnelState(false, &dm);       // outside a tunnel: the tunnel's entries released
			Assert::IsFalse(reg.Has("DV metadata"));
			for (const char* id : { "Dolby Vision metadata", "Dolby Vision source range", "Dolby Vision scene metadata", "Dolby Vision trims" })
				Assert::IsTrue(std::find(reg.released.begin(), reg.released.end(), id) != reg.released.end());
		}

		TEST_METHOD(DebandSkipsOnlyOnTunnelPicturesAndShowInTheIngressLine)
		{
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
			VpvDolbyVisionMetadata dm;
			Assert::AreEqual(std::string("; DV trims: off; DV tone mapping: libplacebo"), stage.IngressSuffix(dm));
			std::string debandState;
			Assert::IsFalse(stage.SkipVpDeband(false, true, debandState));
			Assert::IsTrue(debandState.empty());
			Assert::IsFalse(reg.Has("VP deband"));
			Assert::IsFalse(stage.SkipVpDeband(true, false, debandState));   // VP deband off, or repair.deband off
			Assert::IsTrue(debandState.empty() && !reg.Has("VP deband"), L"slot / deband off: no entry, no state");
			Assert::IsTrue(stage.SkipVpDeband(true, true, debandState));
			Assert::IsTrue(reg.Has("VP deband"));
			Assert::IsFalse(debandState.empty());
			Assert::IsFalse(stage.SkipPlaneDeband(true, true, false));   // no deband requested
			Assert::IsFalse(stage.SkipPlaneDeband(true, false, true));
			Assert::IsFalse(stage.SkipPlaneDeband(false, true, true), L"dv_tunnel_fixes off (Original pathway): Bill's deband kept");
			Assert::AreEqual(std::string("; DV trims: off; DV tone mapping: libplacebo; VP deband off on the tunnel (12-bit IPT; no deband after decode yet)"),
				stage.IngressSuffix(dm), L"fixes off: no plane-deband note");
			Assert::IsTrue(stage.SkipPlaneDeband(true, true, true));
			const std::string tail = stage.IngressSuffix(dm);
			Assert::IsTrue(tail.find("libplacebo and VP deband off on the tunnel") != std::string::npos);
			Assert::IsFalse(stage.SkipVpDeband(false, true, debandState));
			Assert::IsFalse(reg.Has("VP deband"));
		}

		TEST_METHOD(NonDolbyVisionPictureLeavesTheCurveAndIdlesTheTrims)
		{
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
			Run run;
			run.mode = "dolby_style";
			pl_color_map_params params = pl_color_map_default_params;
			params.tone_mapping_function = &pl_tone_map_spline;
			std::vector<const pl_hook*> hooks;
			const VpvDolbyVisionMetadata dm = TrimmedDm();
			run.Frame(stage, Picture(false), Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsTrue(params.tone_mapping_function == &pl_tone_map_spline, L"no DV picture: the configured curve");
			Assert::IsTrue(hooks.empty());
			Assert::IsFalse(reg.Has("DV tone mapping"));
			Assert::IsFalse(reg.Has("Dolby Vision trims"));
			Assert::AreEqual(std::string("DV trims: none"), stage.TrimsStatus());
		}

		TEST_METHOD(DolbyStyleRunsOnADolbyVisionPictureAndFallsBackVisiblyWithALut)
		{
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
			Run run;
			run.mode = "dolby_style";
			run.trims = false;
			run.curve = "spline";   // SW-COLOUR SCO-C-4: the configured curve's name matches the configured function below
			pl_color_map_params params = pl_color_map_default_params;
			params.tone_mapping_function = &pl_tone_map_spline;
			std::vector<const pl_hook*> hooks;
			const VpvDolbyVisionMetadata dm = TrimmedDm();
			const pl_frame image = Picture(true);
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsTrue(params.tone_mapping_function == &DvDolbyStyle::Function(), L"the Dolby-style curve");
			Assert::IsFalse(reg.Has("DV tone mapping"));
			// A calibration LUT: the configured curve (spline) stays in force, listed (SCO-C-4, owner OQ-2 YES; was bt2390).
			pl_frame lutTarget = Target(PL_COLOR_TRC_PQ, 100.0f);
			static const int dummy = 0;
			lutTarget.lut = reinterpret_cast<const pl_custom_lut*>(&dummy);
			hooks.clear();
			run.Frame(stage, image, lutTarget, &dm, params, hooks);
			Assert::IsTrue(params.tone_mapping_function == &pl_tone_map_spline, L"SCO-C-4: the configured curve on the fallback");
			Assert::IsTrue(reg.Has("DV tone mapping"));
			Assert::AreEqual(std::string("a calibration LUT is active: spline"), reg.engaged["DV tone mapping"]);
			// libplacebo mode again: the configured curve comes back, the entry goes.
			run.mode = "libplacebo";
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsTrue(params.tone_mapping_function == &pl_tone_map_spline);
			Assert::IsFalse(reg.Has("DV tone mapping"));
		}

		// SW-COLOUR SCO-C-4 + S05 N11 (owner OQ-2 YES 2026-12-05; Gemini G4; "Original = Bill's"). Contract
		// (sw-colour-spec.md): when dolby_style is requested but CannotRun gives a reason, pl_tone_map_bt2390 is NOT
		// installed: the configured libplacebo curve stays in force; the status reads
		// "DV tone mapping: <curve>[ + trims] (Dolby-style could not run: <reason>)" and the "DV tone mapping" entry reads
		// "<reason>: <curve>[ + trims]" (DvDolbyStyle::FallbackName(trimsOn, curve)).
		// Two different configured curves X (spline, mobius), trims off and on, two reasons (a calibration LUT; an HLG
		// output): the function in force on the fallback is X's own. Fails at e25669215: the function is
		// &pl_tone_map_bt2390 and the texts name "bt2390" for every X.
		// Negative controls: each X differs from bt2390 (else the pin could not discriminate); the same stage without the
		// reason runs the Dolby-style function (so the fallback state is distinguishable from "not asked"); libplacebo
		// mode afterwards keeps X with nothing listed.
		TEST_METHOD(DolbyStyleFallbackKeepsTheConfiguredCurveForTwoCurves)
		{
			using namespace DvHost;
			struct Curve
			{
				const char* name;
				const pl_tone_map_function* function;
			};
			const Curve curves[] = { { "spline", &pl_tone_map_spline }, { "mobius", &pl_tone_map_mobius } };
			static const int dummy = 0;
			for (const Curve& x : curves)
			{
				Assert::IsTrue(x.function != &pl_tone_map_bt2390, L"negative control: X is not the old fixed substitute");
				for (const bool trims : { false, true })
					for (const bool lutReason : { true, false })
					{
						const std::string label = std::string(x.name) + (trims ? " + trims" : "") + (lutReason ? ", LUT" : ", HLG");
						const std::wstring wlabel(label.begin(), label.end());
						Registry reg;
						DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
						Run run;
						run.mode = "dolby_style";
						run.trims = trims;
						run.curve = x.name;
						pl_color_map_params params = pl_color_map_default_params;
						params.tone_mapping_function = x.function;
						std::vector<const pl_hook*> hooks;
						const VpvDolbyVisionMetadata dm = TrimmedDm();
						const pl_frame image = Picture(true);

						// The fallback frame (first frame: the trims shader has not failed yet, so the reason is ours).
						pl_frame target = Target(lutReason ? PL_COLOR_TRC_PQ : PL_COLOR_TRC_HLG, 100.0f);
						if (lutReason)
							target.lut = reinterpret_cast<const pl_custom_lut*>(&dummy);
						const std::string reason = lutReason ? "a calibration LUT is active" : "unsupported output transfer";
						const std::string shown = std::string(x.name) + (trims ? " + trims" : "");
						run.Frame(stage, image, target, &dm, params, hooks);
						Assert::IsTrue(params.tone_mapping_function == x.function,
							(L"SCO-C-4: the configured curve is in force on the fallback: " + wlabel).c_str());
						Assert::IsTrue(reg.Has("DV tone mapping"), (L"the fallback stays listed: " + wlabel).c_str());
						Assert::AreEqual(reason + ": " + shown, reg.engaged["DV tone mapping"], wlabel.c_str());
						Assert::AreEqual("DV tone mapping: " + shown + " (Dolby-style could not run: " + reason + ")",
							stage.ToneStatus(), wlabel.c_str());

						// Negative control: libplacebo mode keeps X, nothing listed.
						run.mode = "libplacebo";
						hooks.clear();
						run.Frame(stage, image, target, &dm, params, hooks);
						Assert::IsTrue(params.tone_mapping_function == x.function, wlabel.c_str());
						Assert::IsFalse(reg.Has("DV tone mapping"), wlabel.c_str());
					}

				// Negative control: without a reason (trims off: no shader needed; PQ output, no LUT) the Dolby-style
				// function runs, so a fallback frame is distinguishable from the curve running.
				Registry reg;
				DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
				Run run;
				run.mode = "dolby_style";
				run.trims = false;
				run.curve = x.name;
				pl_color_map_params params = pl_color_map_default_params;
				params.tone_mapping_function = x.function;
				std::vector<const pl_hook*> hooks;
				const VpvDolbyVisionMetadata dm = TrimmedDm();
				run.Frame(stage, Picture(true), Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
				Assert::IsTrue(params.tone_mapping_function == &DvDolbyStyle::Function());
				Assert::IsFalse(reg.Has("DV tone mapping"));
			}
		}

		// C4 chkfix (N3 fallback coverage, ADR-0001 no silent fallbacks): the Dolby-style curve running without the L1
		// scene values (mid-range fallback) is listed under its own entry while it lasts, not only logged; released when
		// the values arrive, when the curve does not run (a LUT fallback, libplacebo mode) and with the slot off.
		TEST_METHOD(DolbyStyleWithoutSceneValuesIsListedNotOnlyLogged)
		{
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
			Run run;
			run.mode = "dolby_style";
			run.trims = false;
			pl_color_map_params params = pl_color_map_default_params;
			std::vector<const pl_hook*> hooks;
			const VpvDolbyVisionMetadata dm = TrimmedDm();
			pl_frame image = Picture(true);
			image.color.hdr.max_pq_y = 0.0f;
			image.color.hdr.avg_pq_y = 0.0f;
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsTrue(params.tone_mapping_function == &DvDolbyStyle::Function(), L"the Dolby-style curve runs");
			Assert::IsTrue(reg.Has("DV tone mapping scene values"), L"no L1 values: listed");
			Assert::AreEqual(std::string("L1 missing: the Dolby-style curve uses mid-range scene values"), reg.engaged["DV tone mapping scene values"]);
			Assert::IsTrue(stage.ToneStatus().find("L1 missing -> mid-range fallback") != std::string::npos, L"and in the status");
			// One value zero is still missing.
			image.color.hdr.max_pq_y = 3000.0f / 4095.0f;
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsTrue(reg.Has("DV tone mapping scene values"), L"avg_pq_y 0: still listed");
			// Both values: released.
			image.color.hdr.avg_pq_y = 1500.0f / 4095.0f;
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsFalse(reg.Has("DV tone mapping scene values"), L"L1 values present: released");
			// Missing again, then a LUT stops the curve: released (the LUT fallback is listed instead).
			image.color.hdr.max_pq_y = image.color.hdr.avg_pq_y = 0.0f;
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsTrue(reg.Has("DV tone mapping scene values"));
			pl_frame lutTarget = Target(PL_COLOR_TRC_PQ, 100.0f);
			static const int dummy = 0;
			lutTarget.lut = reinterpret_cast<const pl_custom_lut*>(&dummy);
			run.Frame(stage, image, lutTarget, &dm, params, hooks);
			Assert::IsFalse(reg.Has("DV tone mapping scene values"), L"the curve does not run: not listed");
			Assert::IsTrue(reg.Has("DV tone mapping"));
			// libplacebo mode and the slot off: never listed.
			run.mode = "libplacebo";
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsFalse(reg.Has("DV tone mapping scene values"), L"libplacebo mode: not listed");
			run.mode = "dolby_style";
			run.colourRuns = false;
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsTrue(reg.engaged.empty(), L"slot off: nothing listed");
		}

		TEST_METHOD(TrimsListTheirFallbacksAndAMissingShaderStopsTheDolbyStyleCurve)
		{
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
			Run run;
			// SW-COLOUR SCO-C-4 / S05 N11: a configured curve other than bt2390, so the fallback pins below discriminate.
			run.curve = "mobius";
			pl_color_map_params params = pl_color_map_default_params;
			params.tone_mapping_function = &pl_tone_map_mobius;
			std::vector<const pl_hook*> hooks;
			const VpvDolbyVisionMetadata dm = TrimmedDm();
			const pl_frame image = Picture(true);
			// A calibration LUT: the trims cannot act - listed with the reason.
			pl_frame lutTarget = Target(PL_COLOR_TRC_PQ, 100.0f);
			static const int dummy = 0;
			lutTarget.lut = reinterpret_cast<const pl_custom_lut*>(&dummy);
			run.Frame(stage, image, lutTarget, &dm, params, hooks);
			Assert::IsTrue(reg.Has("Dolby Vision trims"));
			Assert::AreEqual(std::string("off with a calibration LUT (it would act after the LUT)"), reg.engaged["Dolby Vision trims"]);
			// PQ output, no LUT: the L2 trim applies, but the shader does not load here.
			hooks.clear();
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsTrue(hooks.empty());
			Assert::IsTrue(reg.Has("Dolby Vision trims"));
			Assert::AreEqual(0, reg.engaged["Dolby Vision trims"].compare(0, 11, "NOT applied"));
			Assert::AreEqual(std::string("DV trims: L2"), stage.TrimsStatus());
			const DvDolbyStyle::ReferenceConditions& rc = stage.ReferenceConditions();
			Assert::IsFalse(rc.dolbyStyleCurve);
			Assert::AreEqual(std::string("mobius"), rc.curve);
			// The next frame asks for the Dolby-style curve: the missing trims shader stops it, visibly; the configured
			// curve stays in force (SCO-C-4; was bt2390 + trims).
			run.mode = "dolby_style";
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsTrue(reg.Has("DV tone mapping"));
			Assert::AreEqual(std::string("shaders/DV trims.glsl did not load: mobius + trims"), reg.engaged["DV tone mapping"]);
			Assert::IsTrue(params.tone_mapping_function == &pl_tone_map_mobius, L"SCO-C-4: the configured curve on the fallback");
			// Trims off: the trims entry is released and the status says off.
			run.trims = false;
			run.mode = "libplacebo";
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsFalse(reg.Has("Dolby Vision trims"));
			Assert::AreEqual(std::string("DV trims: off"), stage.TrimsStatus());
		}

		// Audit M-3 (2026-10-25): the reference conditions follow every DV picture with DM, with the
		// trims off too (the CAM16 stage needs the curve and the mastering display either way).
		TEST_METHOD(ReferenceConditionsFollowDolbyVisionPicturesWithTrimsOff)
		{
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
			Assert::IsFalse(stage.ReferenceConditions().valid);
			Run run;
			run.trims = false;
			pl_color_map_params params = pl_color_map_default_params;
			std::vector<const pl_hook*> hooks;
			const VpvDolbyVisionMetadata dm = TrimmedDm();
			run.Frame(stage, Picture(true), Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			const DvDolbyStyle::ReferenceConditions& rc = stage.ReferenceConditions();
			Assert::IsTrue(rc.valid);
			Assert::IsFalse(rc.trimApplied);
			Assert::AreEqual(std::string("bt2390"), rc.curve);
			Assert::IsTrue(rc.masteringPeakNits > 1000.0, L"the DM's source range (L0) when there is no L6");
			// A non-DV picture clears the record: CAM16 must not keep the last DV title's L6/L9/L11
			// (bug hunt 37 S10).
			run.Frame(stage, Picture(false), Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsFalse(stage.ReferenceConditions().valid);
		}

		// Owner rule (2026-10-25): colour.sdr_tone_shape switched off (pipeline_slots_off, Original
		// pathway) = byte-identical to no slot: no hook, the configured curve, nothing listed - with
		// dolby_style and dv_trims requested on a DV picture. On again: both act again.
		TEST_METHOD(SlotOffIsOffNotAFallback)
		{
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
			Run run;
			run.mode = "dolby_style";
			run.trims = true;
			run.colourRuns = false;
			pl_color_map_params params = pl_color_map_default_params;
			params.tone_mapping_function = &pl_tone_map_spline;
			std::vector<const pl_hook*> hooks;
			const VpvDolbyVisionMetadata dm = TrimmedDm();
			const pl_frame image = Picture(true);
			for (int k = 0; k < 3; ++k)
				run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsTrue(params.tone_mapping_function == &pl_tone_map_spline, L"slot off: the configured curve");
			Assert::IsTrue(hooks.empty(), L"slot off: no hook");
			Assert::IsTrue(reg.engaged.empty(), L"slot off: nothing under Fallbacks engaged");
			Assert::AreEqual(std::string("DV tone mapping: libplacebo (bt2390)"), stage.ToneStatus());
			run.colourRuns = true;
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsTrue(reg.Has("Dolby Vision trims"), L"slot on: the trims act (here: shader missing, listed)");
			run.colourRuns = false;
			hooks.clear();
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsTrue(reg.engaged.empty() && hooks.empty(), L"off again: released");
			Assert::IsTrue(params.tone_mapping_function == &pl_tone_map_spline);
		}

		// Group D (2026-10-25): the S2 output segment is the ONE emitter of the DV trims hook. Per frame
		// exactly one trims hook, tagged to colour.sdr_tone_shape, recorded once as a segment member
		// (what output_segments_merged fuses at draw time - the fused render itself is GPU-only,
		// OutputSegmentsGpuTests); none with the slot off; DvHostStage itself pushes nothing.
		TEST_METHOD(TrimsHookExactlyOncePerFrameAndNoneWithTheSlotOff)
		{
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
			Run run;
			pl_color_map_params params = pl_color_map_default_params;
			const VpvDolbyVisionMetadata dm = TrimmedDm();
			const pl_frame image = Picture(true);
			for (int frame = 0; frame < 4; ++frame)
			{
				std::vector<const pl_hook*> hooks;
				run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
				Assert::AreEqual<size_t>(1, run.trimsHooks, L"one trims hook from the segment");
				Assert::AreEqual<ptrdiff_t>(1, std::count(hooks.begin(), hooks.end(), DummyHook()), L"exactly once in the frame");
				Assert::IsTrue(run.tags.size() == 1 && run.tags[0] == PipelineSlots::Id::ColourDmTrims, L"tagged to its slot");
				Assert::IsFalse(reg.Has("Dolby Vision trims"), L"active: no fallback");
				Assert::AreEqual(std::string("DV trims: L2"), stage.TrimsStatus());
			}
			// Phase 1 alone never emits: the hook list stays empty without the segment.
			{
				OutputSegments::ColourFrame colourFrame;
				CustomHookChain::TemplateValues templates;
				stage.PrepareToneAndTrims({ run.mode, true, run.curve, run.folder, true, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, 2.4,
					run.state, nullptr, 9 }, params, templates, colourFrame.dvTrims, colourFrame.dv);
				Assert::IsTrue(colourFrame.dvTrims && !colourFrame.dv.empty(), L"the parameters go to the segment");
				stage.FinishTrims(1);
			}
			run.colourRuns = false;
			for (int frame = 0; frame < 2; ++frame)
			{
				std::vector<const pl_hook*> hooks;
				run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
				Assert::AreEqual<size_t>(0, run.trimsHooks, L"slot off: no trims hook");
				Assert::IsTrue(hooks.empty() && run.tags.empty());
				Assert::IsTrue(reg.engaged.empty(), L"slot off: nothing listed");
			}
		}

		// GEM-004 part 2 ([C]:97(b), AMEND: the dm_trims slot, not the colour slot): dv_trims on, a DV picture with DM, a
		// calibration LUT, the colour slot ON but the colour.dm_trims slot OFF: the trims are OFF (F-12), not a fallback.
		// Before the fix the trims engaged "Dolby Vision trims" (off with a calibration LUT) whatever the trims slot said.
		TEST_METHOD(TrimsSlotOffWithALutIsOffNotAFallback)
		{
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
			Run run;
			run.trims = true;
			run.colourRuns = true;
			run.trimsSlot = 0;   // colour.dm_trims off
			pl_color_map_params params = pl_color_map_default_params;
			std::vector<const pl_hook*> hooks;
			const VpvDolbyVisionMetadata dm = TrimmedDm();
			const pl_frame image = Picture(true);
			pl_frame lutTarget = Target(PL_COLOR_TRC_PQ, 100.0f);
			static const int dummy = 0;
			lutTarget.lut = reinterpret_cast<const pl_custom_lut*>(&dummy);
			for (int k = 0; k < 3; ++k)
				run.Frame(stage, image, lutTarget, &dm, params, hooks);
			Assert::IsFalse(reg.Has("Dolby Vision trims"), L"trims slot off + LUT: off, not listed as a fallback");
			Assert::AreEqual(std::string("DV trims: off"), stage.TrimsStatus());
			Assert::IsTrue(hooks.empty());
			// The same without a LUT: still off, no shader-missing entry either.
			hooks.clear();
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsFalse(reg.Has("Dolby Vision trims"), L"trims slot off, no LUT: nothing listed");
			Assert::AreEqual(std::string("DV trims: off"), stage.TrimsStatus());
			Assert::IsFalse(run.lastTrimsWanted, L"no trims parameters for the segment");
			// Control: the slot back on, the same LUT: the fallback is listed with its reason.
			run.trimsSlot = 1;
			run.Frame(stage, image, lutTarget, &dm, params, hooks);
			Assert::IsTrue(reg.Has("Dolby Vision trims"));
			Assert::AreEqual(std::string("off with a calibration LUT (it would act after the LUT)"), reg.engaged["Dolby Vision trims"]);
			// And off again: released.
			run.trimsSlot = 0;
			run.Frame(stage, image, lutTarget, &dm, params, hooks);
			Assert::IsFalse(reg.Has("Dolby Vision trims"));
		}

		// GEM-009 ([C]:131): a new device loads the trims shader afresh - ReleaseHooks clears the missing-shader flag, so the
		// Dolby-style curve is not held back by the previous device's failure. Before the fix the flag survived the release
		// and the next frame still fell back to bt2390 + trims.
		TEST_METHOD(ReleaseHooksClearsTheMissingShaderFlag)
		{
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
			Run run;
			run.mode = "dolby_style";
			run.curve = "spline";   // SW-COLOUR SCO-C-4: the configured curve's name matches the configured function below
			pl_color_map_params params = pl_color_map_default_params;
			params.tone_mapping_function = &pl_tone_map_spline;
			std::vector<const pl_hook*> hooks;
			const VpvDolbyVisionMetadata dm = TrimmedDm();
			const pl_frame image = Picture(true);
			// Frame 1: the trims shader does not load (the flag is set after the frame); frame 2: the curve is held back.
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsTrue(reg.Has("DV tone mapping"), L"precondition: the missing shader stops the Dolby-style curve");
			// SCO-C-4 (owner OQ-2 YES): held back = the configured curve (spline) in force, not bt2390.
			Assert::IsTrue(params.tone_mapping_function == &pl_tone_map_spline);
			// The device is released: the flag is cleared, so the next frame runs the Dolby-style curve again.
			stage.ReleaseHooks();
			run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
			Assert::IsFalse(reg.Has("DV tone mapping"), L"after ReleaseHooks the curve is not held back by the old failure");
			Assert::IsTrue(params.tone_mapping_function == &DvDolbyStyle::Function());
		}

		// S2-M1: when shaders/DV trims.glsl fails to load (NoShaders()), DvHostStage must report TrimsWillRun() == false
		// and neutral TrimsSaturationGain() == 1.0 to CAM16 (both right after PrepareToneAndTrims - where CoreSegments.inl
		// feeds AppearanceStage - and after FinishTrims, on frame 1 AND frame 2), while keeping the visible "NOT applied..."
		// fallback engaged (Rule 4). The same-input negative control (DummyShaders()) proves the trim genuinely carries
		// PeakSaturationGain == 1.25 (> 1.2) when loaded, and subsequent non-DV / trims-off frames reset both cleanly.
		TEST_METHOD(MissingTrimsShaderReportsNoTrimAppliedAndNeutralSaturationGain)
		{
			using namespace DvHost;
			VpvDolbyVisionMetadata dm = TrimmedDm();
			dm.trims[0].slope = 2400;
			dm.trims[0].saturationGain = 3072;   // 3072/4096 + 0.5 = 1.25 (> 1.2; non-neutral L2 saturation gain)
			const DvTrimSelection::Selection expectedSel = DvTrimSelection::Select(dm, 100.0);
			Assert::IsTrue(expectedSel.apply, L"test setup: L2 trim must select and apply at 100 nits");
			const double expectedGain = DvTrimSelection::PeakSaturationGain(expectedSel.params);
			Assert::AreEqual(1.25, expectedGain, 1e-12, L"test setup: L2 saturationGain=3072 decodes to 1.25");
			Assert::IsTrue(expectedGain > 1.2, L"test setup: non-neutral saturation gain clearly above 1.0");

			const pl_frame dvImage = Picture(true);
			const pl_frame nonDvImage = Picture(false);
			const pl_frame pqTarget = Target(PL_COLOR_TRC_PQ, 100.0f);
			const std::string mode = "libplacebo";
			const std::string curve = "bt2390";
			const std::string folder;

			// Mirrors CoreSegments.inl's two-phase sequence: CAM16 reads TrimsWillRun() and TrimsSaturationGain()
			// immediately after PrepareToneAndTrims (before s2.Collect / FinishTrims), then we re-verify after FinishTrims.
			auto runFrame = [&](DvHostStage& stage, const pl_frame& image, bool trimsOn, uint64_t frameCounter,
				bool expectWillRun, double expectGain, size_t expectHooks, const wchar_t* label)
			{
				pl_color_map_params params = pl_color_map_default_params;
				CustomHookChain::TemplateValues templates;
				OutputSegments::ColourFrame colourFrame;
				std::vector<const pl_hook*> user;
				colourFrame.userPreOutput = &user;
				VideoState state;
				stage.PrepareToneAndTrims({ mode, trimsOn, curve, folder, true, image, pqTarget, &dm, 2.4, state, nullptr, frameCounter, true },
					params, templates, colourFrame.dvTrims, colourFrame.dv);

				const std::wstring prefix = std::wstring(label) + L": ";
				if (expectWillRun)
					Assert::IsTrue(stage.TrimsWillRun(), (prefix + L"TrimsWillRun true after PrepareToneAndTrims").c_str());
				else
					Assert::IsFalse(stage.TrimsWillRun(), (prefix + L"TrimsWillRun false after PrepareToneAndTrims").c_str());

				if (expectGain == 1.0)
					Assert::AreEqual(1.0, stage.TrimsSaturationGain(), 0.0, (prefix + L"neutral TrimsSaturationGain after PrepareToneAndTrims").c_str());
				else
				{
					Assert::IsTrue(stage.TrimsSaturationGain() > 1.2, (prefix + L"TrimsSaturationGain > 1.2 after PrepareToneAndTrims").c_str());
					Assert::AreEqual(expectGain, stage.TrimsSaturationGain(), 1e-12, (prefix + L"PeakSaturationGain after PrepareToneAndTrims").c_str());
				}

				CustomHookChain::Chain tone(NoShaders()), comp(NoShaders());
				LedDrive::MeasurementHook measure;
				CalibrationLutStage::Hook lut;
				OutputSegments::OutputColourSegment s2(tone, stage.TrimsHook(), measure, comp, lut);
				PipelineSlots::Registry registry;
				registry.SetEnabled(PipelineSlots::Id::ColourDmTrims, true);
				registry.SetEnabled(PipelineSlots::Id::ColourDmCurve, true);
				std::vector<const pl_hook*> hooks;
				const OutputSegments::ColourCounts counts = s2.Collect(colourFrame, registry, hooks,
					[](size_t, PipelineSlots::Id) {});
				Assert::AreEqual<size_t>(expectHooks, counts.dvTrims, (prefix + L"collected trims hook count").c_str());
				stage.FinishTrims(counts.dvTrims);

				if (expectWillRun)
					Assert::IsTrue(stage.TrimsWillRun(), (prefix + L"TrimsWillRun true after FinishTrims").c_str());
				else
					Assert::IsFalse(stage.TrimsWillRun(), (prefix + L"TrimsWillRun false after FinishTrims").c_str());

				if (expectGain == 1.0)
					Assert::AreEqual(1.0, stage.TrimsSaturationGain(), 0.0, (prefix + L"neutral TrimsSaturationGain after FinishTrims").c_str());
				else
					Assert::AreEqual(expectGain, stage.TrimsSaturationGain(), 1e-12, (prefix + L"PeakSaturationGain after FinishTrims").c_str());
			};

			// Missing shader case (NoShaders()): frame 1 AND frame 2 report no trim applied and neutral 1.0 gain,
			// while preserving the visible "NOT applied..." fallback entry (Rule 4).
			{
				Registry reg;
				DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
				Assert::IsFalse(stage.TrimsWillRun(), L"fresh stage: TrimsWillRun starts false");
				Assert::AreEqual(1.0, stage.TrimsSaturationGain(), 0.0, L"fresh stage: TrimsSaturationGain starts neutral 1.0");

				runFrame(stage, dvImage, true, 1, false, 1.0, 0, L"NoShaders frame 1");
				Assert::IsFalse(stage.ReferenceConditions().trimApplied,
					L"missing trims shader must not mark ReferenceConditions::trimApplied true");
				Assert::IsTrue(reg.Has("Dolby Vision trims"), L"NoShaders frame 1: visible fallback engaged");
				Assert::AreEqual(0, reg.engaged["Dolby Vision trims"].compare(0, 11, "NOT applied"),
					L"NoShaders frame 1: fallback states NOT applied");

				runFrame(stage, dvImage, true, 2, false, 1.0, 0, L"NoShaders frame 2");
				Assert::IsFalse(stage.ReferenceConditions().trimApplied,
					L"missing trims shader must not mark ReferenceConditions::trimApplied true");
				Assert::IsTrue(reg.Has("Dolby Vision trims"), L"NoShaders frame 2: visible fallback stays engaged");
				Assert::AreEqual(0, reg.engaged["Dolby Vision trims"].compare(0, 11, "NOT applied"),
					L"NoShaders frame 2: fallback still states NOT applied");
			}

			// Mandatory in-test negative control (exact same DV metadata & frame with DummyShaders()):
			// when the shader loads, TrimsWillRun() is true and TrimsSaturationGain() reports PeakSaturationGain (> 1.2).
			// Subsequent non-DV and trims=false frames on the same stage must reset both to false / 1.0 (no stale leak).
			{
				Registry reg;
				DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
				runFrame(stage, dvImage, true, 1, true, expectedGain, 1, L"DummyShaders active DV frame 1");
				Assert::IsTrue(stage.ReferenceConditions().trimApplied,
					L"loaded trims shader marks ReferenceConditions::trimApplied true");
				Assert::IsFalse(reg.Has("Dolby Vision trims"), L"DummyShaders active DV: no fallback engaged");

				runFrame(stage, nonDvImage, true, 2, false, 1.0, 0, L"DummyShaders non-DV frame");
				Assert::IsFalse(reg.Has("Dolby Vision trims"), L"DummyShaders non-DV: no fallback");

				runFrame(stage, dvImage, true, 3, true, expectedGain, 1, L"DummyShaders active DV frame 3");
				runFrame(stage, dvImage, false, 4, false, 1.0, 0, L"DummyShaders trims=false frame");
				Assert::IsFalse(reg.Has("Dolby Vision trims"), L"DummyShaders trims=false: no fallback");
			}
		}

		// GEM-008: the trims shader gets the OUTPUT transfer's kind (0 power, 1 BT.1886, 2 sRGB) and its parameter (the
		// BT.1886 black offset b from ExtendedRange::DescribeTransfer with piecewise = true) next to dv_gamma. A power-law
		// output keeps kind 0. Before the fix neither parameter existed (BT.1886 and sRGB were a pure power law).
		TEST_METHOD(TrimsCarryTheOutputTransferKind)
		{
			using namespace DvHost;
			const VpvDolbyVisionMetadata dm = TrimmedDm();
			const pl_frame image = Picture(true);
			pl_color_map_params params = pl_color_map_default_params;
			struct Case { enum pl_color_transfer trc; ExtendedRange::TransferKind kind; const wchar_t* name; };
			const Case cases[] = {
				{ PL_COLOR_TRC_BT_1886, ExtendedRange::TransferKind::Bt1886, L"BT.1886" },
				{ PL_COLOR_TRC_SRGB, ExtendedRange::TransferKind::Srgb, L"sRGB" },
				{ PL_COLOR_TRC_GAMMA24, ExtendedRange::TransferKind::Power, L"gamma 2.4" },
				{ PL_COLOR_TRC_PQ, ExtendedRange::TransferKind::Power, L"PQ" },
			};
			for (const Case& c : cases)
			{
				Registry reg;
				DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
				Run run;
				pl_frame target = Target(c.trc, 100.0f);
				target.color.hdr.min_luma = 0.05f;   // a non-zero black: the BT.1886 offset b is then non-zero
				std::vector<const pl_hook*> hooks;
				run.Frame(stage, image, target, &dm, params, hooks);
				const std::wstring name = c.name;
				Assert::IsTrue(run.lastTrimsWanted, (name + L": the trims act").c_str());
				const double* kind = Param(run.lastParams, "dv_trc_kind");
				const double* param = Param(run.lastParams, "dv_trc_param");
				Assert::IsNotNull(kind, (name + L": dv_trc_kind is pushed").c_str());
				Assert::IsNotNull(param, (name + L": dv_trc_param is pushed").c_str());
				Assert::AreEqual(static_cast<double>(static_cast<int>(c.kind)), *kind, 0.0, (name + L": the transfer kind").c_str());
				if (c.kind == ExtendedRange::TransferKind::Bt1886)
				{
					pl_color_space display = target.color;
					pl_color_space_infer(&display);
					ExtendedRange::Transfer expected{};
					Assert::IsTrue(ExtendedRange::DescribeTransfer(display, true, expected));
					Assert::AreEqual(static_cast<double>(expected.param), *param, 0.0, L"BT.1886 b from the inferred display");
					Assert::IsTrue(*param > 0.0, L"a non-zero black gives a non-zero b");
				}
				else
					Assert::AreEqual(0.0, *param, 0.0, (name + L": no parameter").c_str());
				if (c.trc == PL_COLOR_TRC_GAMMA24)
					Assert::AreEqual(2.4, ParamOr(run.lastParams, "dv_gamma", -1.0), 0.0, L"dv_gamma stays the power-law gamma");
			}
		}

		// GEM-012 (AMEND): the per-pixel constants the shader used to recompute for every pixel are host parameters, from the
		// CPU reference's own maths: dv_peak_pq = PQ(display peak) and dv_near_black_nits = NitsFromPq(64 / 4095) (the CPU
		// reference's near-black threshold, NOT a truncated literal). Before the fix neither parameter was pushed.
		TEST_METHOD(TrimsParametersCarryThePeakPqAndNearBlackNits)
		{
			using namespace DvHost;
			const VpvDolbyVisionMetadata dm = TrimmedDm();
			const pl_frame image = Picture(true);
			pl_color_map_params params = pl_color_map_default_params;
			for (const float peak : { 100.0f, 120.0f })
			{
				Registry reg;
				DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
				Run run;
				std::vector<const pl_hook*> hooks;
				run.Frame(stage, image, Target(PL_COLOR_TRC_PQ, peak), &dm, params, hooks);
				Assert::IsTrue(run.lastTrimsWanted, L"the trims act");
				const double* peakPq = Param(run.lastParams, "dv_peak_pq");
				const double* nearBlack = Param(run.lastParams, "dv_near_black_nits");
				Assert::IsNotNull(peakPq, L"dv_peak_pq is pushed");
				Assert::IsNotNull(nearBlack, L"dv_near_black_nits is pushed");
				Assert::AreEqual(DvMath::PqFromNits(peak), *peakPq, 0.0, L"the PQ code of the display peak");
				Assert::AreEqual(static_cast<double>(peak), ParamOr(run.lastParams, "dv_peak_nits", -1.0), 0.0, L"dv_peak_nits is the display peak");
				Assert::AreEqual(DvMath::NitsFromPq(64.0 / 4095.0), *nearBlack, 0.0, L"the CPU reference's near-black threshold, exactly");
				Assert::AreEqual(DvMath::NitsFromPq(DolbyVisionTrims::kNearBlackPq), *nearBlack, 0.0);
			}
		}

		// GEM-016 ([C]:171): kr / kg / kb and the ICtCp matrices are cached keyed by display.primaries (and the ICtCp switch).
		// A primaries switch must be followed, and a frame after the switch must carry exactly what a stage that never saw the
		// old primaries computes: the cache never serves a stale value.
		TEST_METHOD(CachedPrimariesFollowAPrimariesSwitch)
		{
			using namespace DvHost;
			const VpvDolbyVisionMetadata dm = TrimmedDm();
			const pl_frame image = Picture(true);
			pl_color_map_params params = pl_color_map_default_params;
			pl_frame bt2020 = Target(PL_COLOR_TRC_PQ, 100.0f), bt709 = bt2020;
			bt709.color.primaries = PL_COLOR_PRIM_BT_709;
			auto frame = [&](DvHostStage& stage, const char* mode, const pl_frame& target)
			{
				Run run;
				run.mode = mode;
				std::vector<const pl_hook*> hooks;
				run.Frame(stage, image, target, &dm, params, hooks);
				Assert::IsTrue(run.lastTrimsWanted, L"the trims act");
				return run.lastParams;
			};
			auto same = [](const DvHostStage::ParameterList& a, const DvHostStage::ParameterList& b)
			{
				if (a.size() != b.size()) return false;
				for (size_t i = 0; i < a.size(); ++i)
					if (std::strcmp(a[i].first, b[i].first) != 0 || a[i].second != b[i].second) return false;
				return true;
			};
			for (const char* mode : { "libplacebo", "dolby_style" })
			{
				Registry regFresh, regCached;
				DvHostStage fresh(DummyShaders(), regFresh.Engage(), regFresh.Release());
				const DvHostStage::ParameterList want709 = frame(fresh, mode, bt709);
				DvHostStage cached(DummyShaders(), regCached.Engage(), regCached.Release());
				const DvHostStage::ParameterList first2020 = frame(cached, mode, bt2020);
				Assert::IsFalse(same(first2020, want709), L"the two primaries give different parameters");
				const double* krA = Param(first2020, "dv_kr");
				const double* krB = Param(want709, "dv_kr");
				Assert::IsTrue(krA && krB && *krA != *krB, L"dv_kr differs between BT.2020 and BT.709");
				// The reference value for BT.709, from the same maths the stage uses.
				{
					const pl_raw_primaries* prim = pl_raw_primaries_get(PL_COLOR_PRIM_BT_709);
					const double red[2] = { prim->red.x, prim->red.y }, green[2] = { prim->green.x, prim->green.y };
					const double blue[2] = { prim->blue.x, prim->blue.y }, white[2] = { prim->white.x, prim->white.y };
					double kr = 0, kg = 0, kb = 0;
					DolbyVisionTrims::LuminanceWeights(red, green, blue, white, kr, kg, kb);
					Assert::AreEqual(kr, *krB, 1e-15, L"dv_kr is the BT.709 luminance weight");
					Assert::AreEqual(kb, ParamOr(want709, "dv_kb", -1.0), 1e-15, L"dv_kb is the BT.709 luminance weight");
				}
				const DvHostStage::ParameterList after = frame(cached, mode, bt709);
				Assert::IsTrue(same(after, want709), L"after the switch: identical to a stage that never saw BT.2020");
				const DvHostStage::ParameterList back = frame(cached, mode, bt2020);
				Assert::IsTrue(same(back, first2020), L"switching back restores the BT.2020 values");
				const DvHostStage::ParameterList steady = frame(cached, mode, bt2020);
				Assert::IsTrue(same(steady, first2020), L"a steady frame (cache hit) repeats the values");
			}
			// The ICtCp switch is part of the key: the same primaries, the Dolby-style curve on, then off.
			Registry reg;
			DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
			const DvHostStage::ParameterList plain = frame(stage, "libplacebo", bt709);
			const DvHostStage::ParameterList ictcp = frame(stage, "dolby_style", bt709);
			const DvHostStage::ParameterList plainAgain = frame(stage, "libplacebo", bt709);
			Assert::AreEqual(0.0, ParamOr(plain, "dv_space", -1.0), 0.0);
			Assert::AreEqual(1.0, ParamOr(ictcp, "dv_space", -1.0), 0.0);
			Assert::IsNotNull(Param(ictcp, "dv_lms00"), L"the ICtCp matrices are present with the Dolby-style curve");
			Assert::IsNull(Param(plainAgain, "dv_lms00"), L"and gone when it stops");
			Assert::IsTrue(same(plain, plainAgain), L"the libplacebo-mode parameters come back unchanged");
		}

		// GEM-016 (the speed-up method: the timing test lands BEFORE the fix commit's measurement): the QPC median of 2,000
		// PrepareToneAndTrims calls on a DV picture with the trims acting. The median is logged for the gate to quote before and
		// after; every call must still produce the trims parameters (a faster no-op would not pass).
		// P7-10 (05-#16): QPC timing loop isolated to dedicated Bench lane (RequireOrSkip Kind::Bench).
		BEGIN_TEST_METHOD_ATTRIBUTE(DvHostStageCpuTiming)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvHostStageCpuTiming)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "DvHostStageCpuTiming",
				HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1"))
				return;
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
			const VpvDolbyVisionMetadata dm = TrimmedDm();
			const pl_frame image = Picture(true);
			const pl_frame target = Target(PL_COLOR_TRC_PQ, 100.0f);
			pl_color_map_params params = pl_color_map_default_params;
			const std::string mode = "dolby_style", curve = "bt2390", folder;
			VideoState state;
			DvHostStage::ParameterList list;
			CustomHookChain::TemplateValues templates;
			LARGE_INTEGER freq{};
			QueryPerformanceFrequency(&freq);
			std::vector<double> micros;
			micros.reserve(2000);
			for (int k = 0; k < 2000; ++k)
			{
				bool wanted = false;
				LARGE_INTEGER t0{}, t1{};
				QueryPerformanceCounter(&t0);
				stage.PrepareToneAndTrims({ mode, true, curve, folder, true, image, target, &dm, 2.4, state, nullptr, static_cast<uint64_t>(k + 1), true },
					params, templates, wanted, list);
				QueryPerformanceCounter(&t1);
				micros.push_back(static_cast<double>(t1.QuadPart - t0.QuadPart) * 1e6 / static_cast<double>(freq.QuadPart));
				Assert::IsTrue(wanted, L"the trims act on every call");
				Assert::IsNotNull(Param(list, "dv_peak_nits"), L"and carry their parameters");
				Assert::IsTrue(list.size() > 10, L"the full parameter list");
				stage.FinishTrims(1);
			}
			std::sort(micros.begin(), micros.end());
			char line[160];
			std::snprintf(line, sizeof line, "DvHostStageCpuTiming: PrepareToneAndTrims median %.3f us over %zu calls (min %.3f us)",
				micros[micros.size() / 2], micros.size(), micros.front());
			Logger::WriteMessage((std::string(line) + "\n").c_str());
		}

		TEST_METHOD(HardwareUnpackSessionLogsOnceAndSwitchesToScalarOnce)
		{
			DvGpuUnpackSession session;
			std::atomic<bool> failed{ false };
			int engaged = 0;
			std::string reason;
			const auto engage = [&](const char* id, const std::string& r) { ++engaged; reason = std::string(id) + ": " + r; };
			GpuDolbyVisionTunnelUnpack& unpack = session.Unpacker(nullptr, nullptr);   // no GPU: every unpack fails
			Assert::IsTrue(&unpack == &session.Unpacker(nullptr, nullptr), L"one unpack object per device");
			pl_tex planes[2] = {};
			const uint32_t pixels[4] = {};
			const bool unpacked = unpack.Unpack(VideoFrameEncoding::R210, pixels, 8, 2, 2, false, planes);
			Assert::IsFalse(unpacked);
			Assert::IsTrue(session.Finish(true, 2, 2, false, true, failed, engage), L"a success passes through");
			Assert::IsFalse(session.Finish(unpacked, 2, 2, false, false, failed, engage), L"a de-judder frame: skipped");
			Assert::IsFalse(failed.load());
			Assert::AreEqual(0, engaged);
			Assert::IsFalse(session.Finish(unpacked, 2, 2, false, true, failed, engage));
			Assert::IsTrue(failed.load());
			Assert::AreEqual(1, engaged);
			Assert::AreEqual(std::string("Dolby Vision GPU unpack: CPU unpack for the session: ") + unpack.Error(), reason);
			Assert::IsFalse(session.Finish(unpacked, 2, 2, false, true, failed, engage));
			Assert::AreEqual(1, engaged, L"engaged once per session");
			session.Reset();
			Assert::IsTrue(session.Unpacker(nullptr, nullptr).Error().empty(), L"a new unpack object after the reset");
		}

		// H2 (W23-DV-H1): TrimAuthoredTargetNits() returns the trim's authored target peak (~100 nits for L2 pq=2081)
		// rather than the 48-nit cinema display peak (TrimsTargetNits() == 48.0), so AppearanceStage::ReferenceWhite
		// uses the authored 100-nit mastering reference instead of mis-treating the trim as 48-nit reference white.
		TEST_METHOD(TrimAuthoredTargetNitsPreservesMasteringTrimTargetOnCinemaDisplay)
		{
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
			const VpvDolbyVisionMetadata dm = TrimmedDm();   // L2 targetMaxPq = 2081 (~100 nits)
			const DvTrimSelection::Selection sel48 = DvTrimSelection::Select(dm, 48.0);
			Assert::IsTrue(sel48.apply);
			Assert::AreEqual(DvMath::NitsFromPq(2081.0 / 4095.0), sel48.targetMaxNits, 1e-9);
			Assert::IsTrue(sel48.targetMaxNits > 99.0 && sel48.targetMaxNits < 101.0);

			Run run;
			pl_color_map_params params = pl_color_map_default_params;
			std::vector<const pl_hook*> hooks;
			run.Frame(stage, Picture(true), Target(PL_COLOR_TRC_PQ, 48.0f), &dm, params, hooks);

			Assert::IsTrue(stage.TrimsWillRun());
			Assert::AreEqual(48.0, stage.TrimsTargetNits(), 1e-6, L"TrimsTargetNits reports the 48-nit cinema display peak");
			Assert::AreEqual(sel48.targetMaxNits, stage.TrimAuthoredTargetNits(), 1e-9,
				L"W23-DV-H1: TrimAuthoredTargetNits must report the trim's ~100-nit authored target, not 48 nits");

			// Feed AppearanceStage::ReferenceWhite with TrimAuthoredTargetNits vs the wrong TrimsTargetNits negative control:
			AppearanceStage::Inputs apIn;
			apIn.sourceSdr = false;
			apIn.sdrTargetNits = 203.0;
			apIn.trimApplied = stage.TrimsWillRun();
			apIn.trimTargetNits = stage.TrimAuthoredTargetNits();
			Assert::AreEqual(sel48.targetMaxNits, AppearanceStage::ReferenceWhite(apIn), 1e-9,
				L"CAM16 ReferenceWhite must follow the ~100-nit authored trim target");

			AppearanceStage::Inputs wrongIn = apIn;
			wrongIn.trimTargetNits = stage.TrimsTargetNits();
			Assert::AreEqual(48.0, AppearanceStage::ReferenceWhite(wrongIn), 1e-9,
				L"negative control: feeding TrimsTargetNits() wrongly collapses CAM16 ReferenceWhite to 48 nits");

			// Missing trims shader or non-DV frame resets TrimAuthoredTargetNits to 0.0.
			DvHostStage noShaderStage(NoShaders(), reg.Engage(), reg.Release());
			run.Frame(noShaderStage, Picture(true), Target(PL_COLOR_TRC_PQ, 48.0f), &dm, params, hooks);
			Assert::AreEqual(0.0, noShaderStage.TrimAuthoredTargetNits(), 0.0,
				L"missing trims shader must report TrimAuthoredTargetNits == 0.0");
			run.Frame(stage, Picture(false), Target(PL_COLOR_TRC_PQ, 48.0f), &dm, params, hooks);
			Assert::AreEqual(0.0, stage.TrimAuthoredTargetNits(), 0.0,
				L"non-DV picture must reset TrimAuthoredTargetNits to 0.0");
		}

		// H2 (W23-REG-H2): SyncProjectionEpoch(epoch) clears m_toneSwitch and m_mapSwitch override latches
		// when ConfigureRenderParams re-applies live user settings (even if the new user value equals the
		// previous DV override), whereas leaving epoch unchanged (negative control) clobbers the user change.
		TEST_METHOD(SyncProjectionEpochAdoptsLiveUserToneMappingReapplyWithoutStaleClobber)
		{
			using namespace DvHost;
			VpvDolbyVisionMetadata dm = TrimmedDm();
			pl_frame dvImage = Picture(true);
			dvImage.color.hdr.min_luma = 0.005f;
			dvImage.color.hdr.max_luma = 4000.0f;
			dvImage.color.hdr.max_pq_y = static_cast<float>(DvMath::PqFromNits(4000.0));
			dvImage.color.hdr.avg_pq_y = static_cast<float>(DvMath::PqFromNits(150.0));
			const pl_frame target = Target(PL_COLOR_TRC_PQ, 300.0f);

			SourceIdentity::ClassicalQuality cleanCq;
			cleanCq.reading = true;
			cleanCq.bitrateQuality = 0.99;   // clean source -> DmCurve sets contrast_recovery = 0.0f
			const SourceIdentity::QualityView cleanView = SourceIdentity::View(nullptr, cleanCq, false, 0);

			auto runWithEpoch = [&](bool bumpEpochOnLiveReapply, pl_color_map_params& outParams, int& outAppliedDvLut)
			{
				Registry reg;
				DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
				pl_color_map_params params = pl_color_map_default_params;
				params.tone_mapping_function = &pl_tone_map_spline;
				params.lut_size = 128;   // below DmCurve::Candidates() ladder (256..4096) so appliedDvLut != 128 always
				params.contrast_recovery = 0.45f;

				stage.SyncProjectionEpoch(1);
				CustomHookChain::TemplateValues templates;
				bool trimsWanted = false;
				DvHostStage::ParameterList trimsParams;
				VideoState state;
				const std::string dolbyMode = "dolby_style", libplaceboMode = "libplacebo", curve = "mobius", folder;
				stage.PrepareToneAndTrims({ dolbyMode, true, curve, folder, true, dvImage, target, &dm, 2.4, state, nullptr, 1, true, &cleanView },
					params, templates, trimsWanted, trimsParams);
				stage.FinishTrims(1);
				Assert::IsTrue(params.tone_mapping_function == &DvDolbyStyle::Function());
				Assert::AreEqual(0.0f, params.contrast_recovery, 1e-6f, L"Dolby-style clean source overrides recovery to 0.0f");
				const int appliedDvLut = params.lut_size;
				Assert::IsTrue(appliedDvLut >= 256, L"DmCurve::ChooseLutSize must select a candidate >= 256 (!= initial 128)");
				outAppliedDvLut = appliedDvLut;

				// Live user settings re-apply: user chooses mobius, lut_size == appliedDvLut, contrast_recovery == 0.0f
				// (deliberately matching m_appliedLut / m_appliedRecovery to expose stale-latch clobbering) and switches
				// dv_tone_mapping to "libplacebo".
				params = pl_color_map_default_params;
				params.tone_mapping_function = &pl_tone_map_mobius;
				params.lut_size = appliedDvLut;
				params.contrast_recovery = 0.0f;
				stage.SyncProjectionEpoch(bumpEpochOnLiveReapply ? 2 : 1);

				stage.PrepareToneAndTrims({ libplaceboMode, true, curve, folder, true, dvImage, target, &dm, 2.4, state, nullptr, 2, true, &cleanView },
					params, templates, trimsWanted, trimsParams);
				stage.FinishTrims(1);
				outParams = params;
			};

			// Mandatory in-test negative control: un-bumped epoch (1 -> 1) clobbers user's new 0.0f / appliedDvLut back to old 0.45f / 128!
			pl_color_map_params unbumpedParams = pl_color_map_default_params;
			int unbumpedAppliedLut = 0;
			runWithEpoch(false, unbumpedParams, unbumpedAppliedLut);
			Assert::AreEqual(0.45f, unbumpedParams.contrast_recovery, 1e-6f,
				L"negative control: un-bumped epoch clobbers new user contrast_recovery=0.0f back to stale 0.45f");
			Assert::AreEqual(128, unbumpedParams.lut_size,
				L"negative control: un-bumped epoch clobbers new user lut_size back to stale 128");

			// Protected path: bumped epoch (1 -> 2) preserves user's new mobius curve, appliedDvLut, and contrast_recovery=0.0f.
			pl_color_map_params bumpedParams = pl_color_map_default_params;
			int bumpedAppliedLut = 0;
			runWithEpoch(true, bumpedParams, bumpedAppliedLut);
			Assert::AreNotEqual(128, bumpedAppliedLut);
			Assert::IsTrue(bumpedParams.tone_mapping_function == &pl_tone_map_mobius);
			Assert::AreEqual(0.0f, bumpedParams.contrast_recovery, 1e-6f,
				L"W23-REG-H2: SyncProjectionEpoch bump must preserve user's new contrast_recovery=0.0f");
			Assert::AreEqual(bumpedAppliedLut, bumpedParams.lut_size,
				L"W23-REG-H2: SyncProjectionEpoch bump must preserve user's new lut_size == appliedDvLut");
		}

		// H2: DvHostStage::PrepareDmPreDeband and FinishDmPreDeband surface missing-shader and missing-input
		// fallbacks under "DV deband" (Rule 4) and release cleanly when active, off, or on Original pathway.
		TEST_METHOD(DmPreDebandHostWrapperEngagesAndReleasesFallbackCatalogEntry)
		{
			using namespace DvHost;
			CustomHookChain::TemplateValues templates;
			templates.outputWidth = 1920;
			templates.outputHeight = 1080;

			DmPreDeband::Inputs activeIn;
			activeIn.mode = "auto";
			activeIn.dolbyVisionPicture = true;
			activeIn.slotRuns = true;
			activeIn.originalPathway = false;
			activeIn.tapAvailable = true;
			activeIn.qualityAvailable = true;
			activeIn.effectiveBits = 8.0;
			activeIn.bitrateQuality = 0.35;

			// 1. Missing shader (NoShaders -> collected == 0 while decision.active == true): engages "DV deband".
			{
				Registry reg;
				DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
				const DmPreDeband::Decision& d = stage.PrepareDmPreDeband(activeIn, templates);
				Assert::IsTrue(d.active);
				std::vector<const pl_hook*> hooks;
				stage.DmPreDebandHook().Collect(false, hooks);
				Assert::AreEqual<size_t>(0, hooks.size());
				stage.FinishDmPreDeband(hooks.size());
				Assert::IsTrue(reg.Has("DV deband"), L"missing vp_dm_pre_deband.glsl must engage 'DV deband'");
				Assert::AreEqual(std::string("shaders\\vp_dm_pre_deband.glsl did not load"), reg.engaged["DV deband"]);
				Assert::AreEqual(std::string("DV deband: off (shaders\\vp_dm_pre_deband.glsl did not load)"), stage.DmPreDebandStatus());
			}

			// 2. Loaded shader (DummyShaders -> collected == 1): releases "DV deband", then missing tap engages it,
			//    and Original pathway / mode="off" releases it without engaging any fallback.
			{
				Registry reg;
				DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());

				DmPreDeband::Inputs noTap = activeIn;
				noTap.tapAvailable = false;
				stage.PrepareDmPreDeband(noTap, templates);
				stage.FinishDmPreDeband(0);
				Assert::IsTrue(reg.Has("DV deband"), L"absent tap must engage 'DV deband'");

				const DmPreDeband::Decision& dOk = stage.PrepareDmPreDeband(activeIn, templates);
				Assert::IsTrue(dOk.active);
				std::vector<const pl_hook*> hooks;
				stage.DmPreDebandHook().Collect(false, hooks);
				Assert::AreEqual<size_t>(1, hooks.size(), L"DummyShaders must collect 1 dm_pre hook");
				stage.FinishDmPreDeband(hooks.size());
				Assert::IsFalse(reg.Has("DV deband"), L"healthy collected dm_pre hook must release 'DV deband'");
				Assert::AreEqual(dOk.status, stage.DmPreDebandStatus());

				// Re-engage via absent P14 quality, then prove Original pathway releases cleanly:
				DmPreDeband::Inputs noP14 = activeIn;
				noP14.qualityAvailable = false;
				stage.PrepareDmPreDeband(noP14, templates);
				stage.FinishDmPreDeband(0);
				Assert::IsTrue(reg.Has("DV deband"));

				DmPreDeband::Inputs origIn = noP14;
				origIn.originalPathway = true;
				const DmPreDeband::Decision& dOrig = stage.PrepareDmPreDeband(origIn, templates);
				Assert::IsFalse(dOrig.active);
				Assert::IsFalse(dOrig.fallbackEngaged);
				stage.FinishDmPreDeband(0);
				Assert::IsFalse(reg.Has("DV deband"), L"Original pathway must release 'DV deband'");
			}
		}

		// M5: Full DvHostStage frame lifecycle transition from active VP DV + appearance (with engaged fallbacks
		// and overridden pl_color_map_params) into Original pathway (Original == Bill): zero hooks emitted,
		// colorMapParams byte-restored to Bill's configured baseline, and all DV/appearance fallbacks released.
		TEST_METHOD(OriginalPathwayRestoresExactBillParamsAndReleasesAllDvAndAppearanceFallbacks)
		{
			using namespace DvHost;
			Registry reg;
			DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
			CustomHookChain::TemplateValues templates;
			templates.outputWidth = 1920;
			templates.outputHeight = 1080;

			pl_color_map_params billBaseline = pl_color_map_default_params;
			billBaseline.tone_mapping_function = &pl_tone_map_spline;
			billBaseline.lut_size = 256;
			billBaseline.contrast_recovery = 0.40f;
			pl_color_map_params params = billBaseline;

			VpvDolbyVisionMetadata dm = TrimmedDm();
			dm.reusedPreviousDm = true;
			dm.dmHoldPhase = static_cast<uint8_t>(DvMetadataHold::Phase::Held);
			pl_frame dvImage = Picture(true);
			dvImage.color.hdr.min_luma = 0.005f;
			dvImage.color.hdr.max_luma = 4000.0f;
			dvImage.color.hdr.max_pq_y = 0.0f;   // missing L1 -> engages "DV tone mapping scene values"
			dvImage.color.hdr.avg_pq_y = 0.0f;
			const pl_frame target = Target(PL_COLOR_TRC_PQ, 300.0f);

			SourceIdentity::ClassicalQuality cq;
			cq.reading = true;
			cq.bitrateQuality = 0.25;
			const SourceIdentity::QualityView classicalFallbackView = SourceIdentity::View(nullptr, cq, /*consensusOn=*/true, 0);

			// Frame 1 (active VP pathway with fallbacks across tunnel, container, cal-LUT, dm_pre, dm_curve, trims, appearance):
			stage.OnTunnelState(true, &dm);
			(void)stage.SyncContainer(true, "R12B", "auto");
			stage.SyncCalibrationLut("auto", "vp", true);

			DmPreDeband::Inputs preIn;
			preIn.mode = "auto";
			preIn.dolbyVisionPicture = true;
			preIn.slotRuns = true;
			preIn.originalPathway = false;
			preIn.tapAvailable = false;   // engages "DV deband"
			preIn.qualityAvailable = true;
			stage.PrepareDmPreDeband(preIn, templates);
			stage.FinishDmPreDeband(0);

			OutputSegments::ColourFrame vpFrame;
			std::vector<const pl_hook*> userHooks;
			vpFrame.userPreOutput = &userHooks;
			VideoState state;
			const std::string dolbyMode = "dolby_style", origMode = "original", curve = "spline", folder;
			stage.PrepareToneAndTrims({ dolbyMode, true, curve, folder, true, dvImage, target, &dm, 2.4, state, nullptr, 1, true, &classicalFallbackView },
				params, templates, vpFrame.dvTrims, vpFrame.dv);

			AppearanceStage::Inputs apIn;
			apIn.on = true;
			apIn.screenWhiteNits = 48.0;
			apIn.l11ReferenceMode = true;   // engages "appearance: L11 reference mode"
			const AppearanceStage::Decision& apDec = stage.PrepareAppearance(apIn, templates, 1);
			vpFrame.appearance = apDec.active;
			vpFrame.appearanceParams = apDec.parameters;
			vpFrame.appearanceChain = &stage.AppearanceHook();

			CustomHookChain::Chain tone(NoShaders()), comp(NoShaders());
			LedDrive::MeasurementHook measure;
			CalibrationLutStage::Hook lut;
			OutputSegments::OutputColourSegment s2(tone, stage.TrimsHook(), measure, comp, lut);
			PipelineSlots::Registry slots;
			std::vector<const pl_hook*> vpHooks;
			const OutputSegments::ColourCounts vpCounts = s2.Collect(vpFrame, slots, vpHooks, [](size_t, PipelineSlots::Id) {});
			stage.FinishTrims(vpCounts.dvTrims);
			stage.FinishAppearance(vpCounts.appearance);

			// Precondition (in-test contrast): VP frame emitted trims + appearance hooks, overrode colorMapParams,
			// and engaged fallbacks across DV and appearance.
			Assert::AreEqual<size_t>(2, vpHooks.size(), L"active VP frame must emit trims + appearance hooks");
			Assert::IsTrue(params.tone_mapping_function == &DvDolbyStyle::Function());
			Assert::IsTrue(reg.Has("DV metadata"));
			Assert::IsTrue(reg.Has("DV display mapping: container"));
			Assert::IsTrue(reg.Has("calibration LUT: display mapping"));
			Assert::IsTrue(reg.Has("DV deband"));
			Assert::IsTrue(reg.Has("DV tone mapping scene values"));
			Assert::IsTrue(reg.Has("DV contrast recovery"));
			Assert::IsTrue(reg.Has("appearance: L11 reference mode"));

			// Frame 2: Switch to Original pathway (pipelineSlots.ApplyOriginalPathway() + Original settings).
			slots.ApplyOriginalPathway();
			Assert::IsFalse(slots.Runs(PipelineSlots::Id::ColourDmPre));
			Assert::IsFalse(slots.Runs(PipelineSlots::Id::ColourDmCurve));
			Assert::IsFalse(slots.Runs(PipelineSlots::Id::ColourDmTrims));
			Assert::IsFalse(slots.Runs(PipelineSlots::Id::ColourAppearance));

			// Original pathway clears tunnel/container/LUT/dm_pre/tone/trims/appearance overrides & fallbacks:
			stage.OnTunnelState(false, nullptr);
			Assert::IsFalse(stage.SyncContainer(true, "R12B", origMode), L"Original dv_display_mapping must return false");
			stage.SyncCalibrationLut("auto", "libplacebo", true);

			DmPreDeband::Inputs origPre = preIn;
			origPre.originalPathway = true;
			origPre.slotRuns = slots.Runs(PipelineSlots::Id::ColourDmPre);
			stage.PrepareDmPreDeband(origPre, templates);
			stage.FinishDmPreDeband(0);

			OutputSegments::ColourFrame origFrame;
			origFrame.userPreOutput = &userHooks;
			stage.PrepareToneAndTrims({ origMode, false, curve, folder,
				slots.Runs(PipelineSlots::Id::ColourDmCurve), dvImage, target, &dm, 2.4, state, nullptr, 2,
				slots.Runs(PipelineSlots::Id::ColourDmTrims), &classicalFallbackView },
				params, templates, origFrame.dvTrims, origFrame.dv);

			AppearanceStage::Inputs origAp = apIn;
			origAp.on = false;
			const AppearanceStage::Decision& origApDec = stage.PrepareAppearance(origAp, templates, 1);
			Assert::IsFalse(origApDec.active);
			origFrame.appearance = origApDec.active;
			origFrame.appearanceChain = &stage.AppearanceHook();

			std::vector<const pl_hook*> origHooks;
			const OutputSegments::ColourCounts origCounts = s2.Collect(origFrame, slots, origHooks, [](size_t, PipelineSlots::Id) {});
			stage.FinishTrims(origCounts.dvTrims);
			stage.FinishAppearance(origCounts.appearance);

			Assert::IsTrue(origHooks.empty(), L"Original pathway must emit zero VP colour/DV/appearance hooks");
			Assert::IsTrue(params.tone_mapping_function == billBaseline.tone_mapping_function,
				L"Original pathway must restore Bill's configured tone_mapping_function");
			Assert::AreEqual(billBaseline.lut_size, params.lut_size,
				L"Original pathway must restore Bill's configured lut_size");
			Assert::AreEqual(billBaseline.contrast_recovery, params.contrast_recovery, 1e-6f,
				L"Original pathway must restore Bill's configured contrast_recovery");
			Assert::IsTrue(reg.engaged.empty(),
				L"Original pathway must release every DV and appearance fallback");
		}

		// P7-07: DvDisplayProfileAdapter direct unit coverage (BuildRendererDisplayProfile +
		// EvaluateSceneDisplayProfileShadow with mismatch negative control).
		TEST_METHOD(DvDisplayProfileAdapterMapsTransfersGamutsAndDetectsShadowMismatch)
		{
			const DisplayProfile sdr = BuildRendererDisplayProfile(
				120.0, 0.005, PL_COLOR_TRC_BT_1886, PL_COLOR_PRIM_BT_709, "8");
			Assert::AreEqual(120.0f, sdr.peakNits, 1e-4f);
			Assert::IsTrue(sdr.eotf == DisplayEotf::Bt1886);
			Assert::IsTrue(sdr.gamut == DisplayGamut::Bt709);
			Assert::AreEqual(8, sdr.linkBitDepth);
			Assert::IsFalse(sdr.doesOwnDynamicMapping);

			const DisplayProfile hdr = BuildRendererDisplayProfile(
				1000.0, 0.0005, PL_COLOR_TRC_PQ, PL_COLOR_PRIM_BT_2020, "10");
			Assert::AreEqual(1000.0f, hdr.peakNits, 1e-4f);
			Assert::IsTrue(hdr.eotf == DisplayEotf::Pq);
			Assert::IsTrue(hdr.gamut == DisplayGamut::Bt2020);
			Assert::AreEqual(10, hdr.linkBitDepth);

			const DisplayProfile p3 = BuildRendererDisplayProfile(
				250.0, 0.01, PL_COLOR_TRC_GAMMA22, PL_COLOR_PRIM_DISPLAY_P3, "auto");
			Assert::IsTrue(p3.eotf == DisplayEotf::Gamma22);
			Assert::IsTrue(p3.gamut == DisplayGamut::DisplayP3);
			Assert::AreEqual(0, p3.linkBitDepth);

			// Positive case: EvaluateSceneDisplayProfileShadow with matching mapped HDR metadata sets match bit.
			SceneDescriptor scene;
			scene.source = SceneMetadataSource::Hdr10Static;
			scene.valid = true;
			scene.mastering.min = SceneLuminance::FromNits(0.005f);
			scene.mastering.peak = SceneLuminance::FromNits(1000.0f);
			scene.maxCll = SceneLuminance::FromNits(600.0f);
			scene.maxFall = SceneLuminance::FromNits(180.0f);

			const pl_hdr_metadata expected = MappingPolicies::ToLibplaceboHdrMetadata(
				scene, sdr, MappingPolicies::Default());
			uint32_t matchMask = 0, mismatchMask = 0;
			const DisplayProfile shadowProfile = EvaluateSceneDisplayProfileShadow(
				scene, expected, 120.0, 0.005, PL_COLOR_TRC_BT_1886, PL_COLOR_PRIM_BT_709, "8",
				matchMask, mismatchMask);
			const uint32_t sourceBit = 1u << static_cast<unsigned>(scene.source);
			Assert::AreEqual(sourceBit, matchMask, L"matching metadata must set matchLoggedSources bit");
			Assert::AreEqual(0u, mismatchMask, L"matching metadata must leave mismatchLoggedSources clear");
			Assert::AreEqual(sdr.peakNits, shadowProfile.peakNits, 1e-4f);

			// Negative control: perturbing imageHdr.max_luma must visibly set mismatchLoggedSources bit.
			pl_hdr_metadata perturbed = expected;
			perturbed.max_luma = expected.max_luma + 50.0f;
			uint32_t negMatch = 0, negMismatch = 0;
			EvaluateSceneDisplayProfileShadow(
				scene, perturbed, 120.0, 0.005, PL_COLOR_TRC_BT_1886, PL_COLOR_PRIM_BT_709, "8",
				negMatch, negMismatch);
			Assert::AreEqual(0u, negMatch, L"perturbed metadata must not record a match");
			Assert::AreEqual(sourceBit, negMismatch, L"perturbed metadata must visibly record mismatchLoggedSources");
		}

		// Interconnect HIGH-1: DvHostStage::OnDvResyncRelatch(..., &colorMapParams) must restore the saved
		// configured pl_color_map_params baseline in reverse override order BEFORE clearing override latches,
		// so a mid-stream DV resync never poisons m_configured* with DV-mutated fields across non-DV or DV
		// continuations (with cold-start safety, SyncProjectionEpoch coexistence, and same-input negative controls).
		TEST_METHOD(OnDvResyncRelatchRestoresConfiguredColorMapBaselineAcrossNonDvAndDvContinuations)
		{
			using namespace DvHost;
			using Trim = VpvDolbyVisionMetadata::Trim;
			auto makeL8 = [](int16_t msWeight) -> Trim {
				Trim t;
				t.level = 8;
				t.targetDisplayIndex = 1;
				t.slope = 2048;
				t.offset = 2048;
				t.power = 2048;
				t.chromaWeight = 2048;
				t.saturationGain = 2048;
				t.msWeight = msWeight;
				return t;
			};

			VpvDolbyVisionMetadata dm;
			dm.valid = true;
			dm.sourceMinPq = 62;
			dm.sourceMaxPq = 3696;
			dm.hasSceneMetadata = true;
			dm.sceneMinPq = 62;
			dm.sceneAvgPq = 1500;
			dm.sceneMaxPq = 3000;

			DvFidelity::FrameExtension extMsZero;
			extMsZero.l8Trims[extMsZero.l8TrimCount++] = makeL8(0);
			DvFidelity::FrameExtension extMsNeutral;
			extMsNeutral.l8Trims[extMsNeutral.l8TrimCount++] = makeL8(2048);

			SourceIdentity::ClassicalQuality noisyCq;
			noisyCq.reading = true;
			noisyCq.bitrateQuality = 0.20;
			const SourceIdentity::QualityView noisyView = SourceIdentity::View(nullptr, noisyCq, false, 0);
			Assert::IsTrue(SourceIdentity::ContrastRecoveryActive(noisyView), L"fixture: noisy view requests contrast recovery");
			Assert::AreEqual(0.45, DmCurve::RecoveryFromNeed(noisyView, 0.45, 2048).value, 1e-6,
				L"fixture: neutral ms_weight preserves configured 0.45 contrast recovery");

			pl_frame dvImage = Picture(true);
			dvImage.color.hdr.min_luma = 0.005f;
			dvImage.color.hdr.max_luma = 4000.0f;
			dvImage.color.hdr.max_pq_y = static_cast<float>(DvMath::PqFromNits(4000.0));
			dvImage.color.hdr.avg_pq_y = static_cast<float>(DvMath::PqFromNits(100.0));

			pl_frame hdr10Image = Picture(false);
			hdr10Image.color.hdr.min_luma = 0.005f;
			hdr10Image.color.hdr.max_luma = 1000.0f;

			pl_frame target = Target(PL_COLOR_TRC_PQ, 100.0f);
			target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;

			pl_color_map_params baseline = pl_color_map_default_params;
			baseline.tone_mapping_function = &pl_tone_map_spline;
			baseline.lut_size = 128;
			baseline.contrast_recovery = 0.45f;
			baseline.metadata = PL_HDR_METADATA_HDR10;
#if defined(VP_LIBPLACEBO_BETA)
			baseline.dynamic_target = true;
			baseline.film_strength = 0.38f;
#endif

			const DvFidelity::Switches allOn = DvFidelity::AllSwitchesOn();
			const std::string dolbyMode = "dolby_style", curve = "spline", folder;
			CustomHookChain::TemplateValues templates;
			VideoState state;

			auto runDvFrame = [&](DvHostStage& stage, pl_color_map_params& cmp,
				const DvFidelity::FrameExtension* ext, uint64_t seq)
			{
				pl_frame img = dvImage;
				DvHostFidelity::FrameInputs in;
				in.dm = &dm;
				in.ext = ext;
				in.switches = allOn;
				in.dolbyStyleWanted = true;
				in.isFreshFrame = true;
				in.sourceSequence = seq;
				stage.PrepareDvFidelityFrame(img, in);
				bool trimsWanted = false;
				DvHostStage::ParameterList trimsParams;
				stage.PrepareToneAndTrims(
					{ dolbyMode, false, curve, folder, true, img, target, &dm, 2.4, state, nullptr, seq, true, &noisyView, ext },
					cmp, templates, trimsWanted, trimsParams);
				stage.FinishTrims(0);
			};

			auto runNonDvFrame = [&](DvHostStage& stage, pl_color_map_params& cmp, uint64_t seq)
			{
				pl_frame img = hdr10Image;
				DvHostFidelity::FrameInputs in;
				in.dm = nullptr;
				in.ext = nullptr;
				in.switches = DvFidelity::Switches();
				in.dolbyStyleWanted = false;
				in.isFreshFrame = true;
				in.sourceSequence = seq;
				stage.PrepareDvFidelityFrame(img, in);
				bool trimsWanted = false;
				DvHostStage::ParameterList trimsParams;
				stage.PrepareToneAndTrims(
					{ dolbyMode, false, curve, folder, true, img, target, nullptr, 2.4, state, nullptr, seq, true, &noisyView, nullptr },
					cmp, templates, trimsWanted, trimsParams);
				stage.FinishTrims(0);
			};

			auto assertBaseline = [&](const pl_color_map_params& cmp, const wchar_t* ctx)
			{
				const std::wstring prefix = std::wstring(ctx) + L": ";
				Assert::IsTrue(cmp.tone_mapping_function == baseline.tone_mapping_function,
					(prefix + L"tone_mapping_function restored to spline").c_str());
				Assert::AreEqual(baseline.lut_size, cmp.lut_size,
					(prefix + L"lut_size restored to 128").c_str());
				Assert::AreEqual(baseline.contrast_recovery, cmp.contrast_recovery, 1e-6f,
					(prefix + L"contrast_recovery restored to 0.45f").c_str());
				Assert::IsTrue(cmp.metadata == baseline.metadata,
					(prefix + L"metadata restored to HDR10").c_str());
#if defined(VP_LIBPLACEBO_BETA)
				Assert::IsTrue(cmp.dynamic_target,
					(prefix + L"dynamic_target restored to true").c_str());
				Assert::AreEqual(baseline.film_strength, cmp.film_strength, 1e-6f,
					(prefix + L"film_strength restored to 0.38f").c_str());
#endif
			};

			auto assertMutatedByDvZero = [&](const pl_color_map_params& cmp, const wchar_t* ctx)
			{
				const std::wstring prefix = std::wstring(ctx) + L": ";
				Assert::IsTrue(cmp.tone_mapping_function == &DvDolbyStyle::Function(),
					(prefix + L"tone_mapping_function mutated to DvDolbyStyle").c_str());
				Assert::IsTrue(cmp.lut_size >= 256,
					(prefix + L"lut_size mutated to >= 256").c_str());
				Assert::AreEqual(0.0f, cmp.contrast_recovery, 1e-6f,
					(prefix + L"contrast_recovery mutated to 0.0f by ms_weight=0").c_str());
				Assert::IsTrue(cmp.metadata == PL_HDR_METADATA_CIE_Y,
					(prefix + L"metadata mutated to CIE_Y").c_str());
#if defined(VP_LIBPLACEBO_BETA)
				Assert::IsFalse(cmp.dynamic_target,
					(prefix + L"dynamic_target mutated to false").c_str());
				Assert::AreEqual(0.0f, cmp.film_strength, 1e-6f,
					(prefix + L"film_strength mutated to 0.0f when contrast_recovery==0").c_str());
#endif
			};

			// (a) Cold-start safety: calling OnDvResyncRelatch before any DV frame must not clobber baseline.
			{
				Registry reg;
				DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
				pl_color_map_params params = baseline;
				stage.OnDvResyncRelatch(nullptr, &params);
				Assert::AreEqual(0, std::memcmp(&baseline, &params, sizeof(params)),
					L"cold-start OnDvResyncRelatch must leave un-overridden colorMapParams byte-identical");
			}

			// (b) DV -> OnDvResyncRelatch(nullptr, &params) -> Non-DV HDR10 restores & keeps exact baseline,
			//     whereas the same-input negative control (nullptr) leaves non-DV permanently poisoned.
			{
				Registry regFixed, regBroken;
				DvHostStage fixedStage(NoShaders(), regFixed.Engage(), regFixed.Release());
				DvHostStage brokenStage(NoShaders(), regBroken.Engage(), regBroken.Release());
				pl_color_map_params fixedParams = baseline;
				pl_color_map_params brokenParams = baseline;

				runDvFrame(fixedStage, fixedParams, &extMsZero, 1);
				runDvFrame(brokenStage, brokenParams, &extMsZero, 1);
				assertMutatedByDvZero(fixedParams, L"precondition fixed frame 1");
				assertMutatedByDvZero(brokenParams, L"precondition broken frame 1");

				// Protected path: relatch restores baseline immediately, is idempotent, and stays clean on non-DV.
				fixedStage.OnDvResyncRelatch(nullptr, &fixedParams);
				assertBaseline(fixedParams, L"immediately after OnDvResyncRelatch(..., &params)");
				fixedStage.OnDvResyncRelatch(nullptr, &fixedParams);
				assertBaseline(fixedParams, L"idempotent second OnDvResyncRelatch(..., &params)");
				runNonDvFrame(fixedStage, fixedParams, 2);
				assertBaseline(fixedParams, L"subsequent non-DV HDR10 frame after resync");

				// Mandatory same-input negative control: resetting switches with nullptr leaves colorMapParams mutated
				// and poisons the subsequent non-DV HDR10 frame permanently.
				brokenStage.OnDvResyncRelatch(nullptr, nullptr);
				assertMutatedByDvZero(brokenParams, L"negative control: nullptr relatch leaves colorMapParams mutated");
				runNonDvFrame(brokenStage, brokenParams, 2);
				assertMutatedByDvZero(brokenParams, L"negative control: subsequent non-DV frame stays poisoned");
			}

			// (c) DV (ms_weight=0) -> OnDvResyncRelatch -> DV (ms_weight=2048) preserves ConfiguredRecovery & Beta
			//     configuredFilmStrength (and restores cleanly on a later non-DV frame); negative control stays poisoned at 0.
			{
				Registry regFixed, regBroken;
				DvHostStage fixedStage(NoShaders(), regFixed.Engage(), regFixed.Release());
				DvHostStage brokenStage(NoShaders(), regBroken.Engage(), regBroken.Release());
				pl_color_map_params fixedParams = baseline;
				pl_color_map_params brokenParams = baseline;

				runDvFrame(fixedStage, fixedParams, &extMsZero, 1);
				runDvFrame(brokenStage, brokenParams, &extMsZero, 1);
				assertMutatedByDvZero(fixedParams, L"DV continuation precondition");

				fixedStage.OnDvResyncRelatch(nullptr, &fixedParams);
				runDvFrame(fixedStage, fixedParams, &extMsNeutral, 2);
				Assert::IsTrue(fixedParams.tone_mapping_function == &DvDolbyStyle::Function());
				Assert::AreEqual(0.45f, fixedParams.contrast_recovery, 1e-6f,
					L"DV frame after resync must preserve original ConfiguredRecovery() == 0.45f");
				Assert::IsTrue(fixedParams.metadata == PL_HDR_METADATA_CIE_Y);
#if defined(VP_LIBPLACEBO_BETA)
				Assert::IsFalse(fixedParams.dynamic_target);
				Assert::AreEqual(0.38f, fixedParams.film_strength, 1e-6f,
					L"DV frame after resync must preserve original configuredFilmStrength == 0.38f");
#endif
				runNonDvFrame(fixedStage, fixedParams, 3);
				assertBaseline(fixedParams, L"non-DV frame after DV -> resync -> DV");

				// Same-input negative control: nullptr relatch latches poisoned 0.0f recovery / film_strength as new baseline.
				brokenStage.OnDvResyncRelatch(nullptr, nullptr);
				runDvFrame(brokenStage, brokenParams, &extMsNeutral, 2);
				Assert::AreEqual(0.0f, brokenParams.contrast_recovery, 1e-6f,
					L"negative control: nullptr relatch poisons ConfiguredRecovery() to 0.0f");
#if defined(VP_LIBPLACEBO_BETA)
				Assert::AreEqual(0.0f, brokenParams.film_strength, 1e-6f,
					L"negative control: nullptr relatch poisons configuredFilmStrength to 0.0f");
#endif
			}

			// (d) Coexistence with SyncProjectionEpoch: when ConfigureRenderParams replaces colorMapParams and bumps
			//     epoch right before a kSettingsOutput resync on the same frame, OnDvResyncRelatch must not clobber
			//     the newly applied user profile back to the pre-rebuild baseline.
			{
				Registry reg;
				DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
				pl_color_map_params params = baseline;
				stage.SyncProjectionEpoch(1);
				runDvFrame(stage, params, &extMsZero, 1);
				const int appliedDvLut = params.lut_size;
				assertMutatedByDvZero(params, L"epoch coexistence precondition");

				// Simulate live ConfigureRenderParams applying a new user profile matching old applied DV values:
				params = pl_color_map_default_params;
				params.tone_mapping_function = &pl_tone_map_mobius;
				params.lut_size = appliedDvLut;
				params.contrast_recovery = 0.0f;
				params.metadata = PL_HDR_METADATA_CIE_Y;
#if defined(VP_LIBPLACEBO_BETA)
				params.dynamic_target = false;
				params.film_strength = 0.0f;
#endif
				stage.SyncProjectionEpoch(2);
				stage.OnDvResyncRelatch(nullptr, &params);
				Assert::IsTrue(params.tone_mapping_function == &pl_tone_map_mobius,
					L"SyncProjectionEpoch + OnDvResyncRelatch must preserve fresh user tone_mapping_function");
				Assert::AreEqual(appliedDvLut, params.lut_size,
					L"SyncProjectionEpoch + OnDvResyncRelatch must preserve fresh user lut_size");
				Assert::AreEqual(0.0f, params.contrast_recovery, 1e-6f,
					L"SyncProjectionEpoch + OnDvResyncRelatch must preserve fresh user contrast_recovery");
				Assert::IsTrue(params.metadata == PL_HDR_METADATA_CIE_Y,
					L"SyncProjectionEpoch + OnDvResyncRelatch must preserve fresh user metadata");
#if defined(VP_LIBPLACEBO_BETA)
				Assert::IsFalse(params.dynamic_target,
					L"SyncProjectionEpoch + OnDvResyncRelatch must preserve fresh user dynamic_target");
				Assert::AreEqual(0.0f, params.film_strength, 1e-6f,
					L"SyncProjectionEpoch + OnDvResyncRelatch must preserve fresh user film_strength");
#endif
			}
		}

		// Interconnect HIGH-1 unit contract: ToneSwitch::Reset, MapSwitch::Reset, and DvHostFidelity::ResetColorMapSwitch
		// restore active overrides matching m_applied* when given non-null params, skip externally updated fields,
		// remain no-ops when not overridden, and leave params untouched when given nullptr (negative control).
		TEST_METHOD(ColorMapSwitchResetRestoresOnlyUnchangedOverridesAndRespectsExternalUpdates)
		{
			pl_color_map_params baseline = pl_color_map_default_params;
			baseline.tone_mapping_function = &pl_tone_map_spline;
			baseline.lut_size = 128;
			baseline.contrast_recovery = 0.45f;
			baseline.metadata = PL_HDR_METADATA_HDR10;
#if defined(VP_LIBPLACEBO_BETA)
			baseline.dynamic_target = true;
			baseline.film_strength = 0.38f;
#endif

			// 1. Cold-start Reset(&params) is a strict no-op.
			{
				pl_color_map_params cold = baseline;
				DvDolbyStyle::ToneSwitch toneSw;
				DmCurve::MapSwitch mapSw;
				DvHostFidelity::ColorMapSwitchState fidSw;
				DvHostFidelity::ResetColorMapSwitch(fidSw, &cold);
				mapSw.Reset(&cold);
				toneSw.Reset(&cold);
				Assert::AreEqual(0, std::memcmp(&baseline, &cold, sizeof(cold)),
					L"cold-start Reset(&params) must not touch un-overridden colorMapParams");
			}

			// 2. Active override -> partial external update -> Reset(&params) preserves external edit and restores unchanged override.
			{
				pl_color_map_params cmp = baseline;
				DvDolbyStyle::ToneSwitch toneSw;
				DmCurve::MapSwitch mapSw;
				DvHostFidelity::ColorMapSwitchState fidSw;

				toneSw.Apply(cmp, &DvDolbyStyle::Function());
				mapSw.Apply(cmp, true, 1024, true, 0.0);
				DvHostFidelity::ApplyColorMapSwitch(fidSw, cmp, true, true);

				// Copy active state for same-input nullptr negative control:
				pl_color_map_params negCmp = cmp;
				DvDolbyStyle::ToneSwitch negTone = toneSw;
				DmCurve::MapSwitch negMap = mapSw;
				DvHostFidelity::ColorMapSwitchState negFid = fidSw;
				DvHostFidelity::ResetColorMapSwitch(negFid, nullptr);
				negMap.Reset(nullptr);
				negTone.Reset(nullptr);
				Assert::IsTrue(negCmp.tone_mapping_function == &DvDolbyStyle::Function(),
					L"negative control: Reset(nullptr) leaves tone_mapping_function overridden");
				Assert::AreEqual(1024, negCmp.lut_size,
					L"negative control: Reset(nullptr) leaves lut_size overridden");
				Assert::AreEqual(0.0f, negCmp.contrast_recovery, 1e-6f,
					L"negative control: Reset(nullptr) leaves contrast_recovery overridden");
				Assert::IsTrue(negCmp.metadata == PL_HDR_METADATA_CIE_Y,
					L"negative control: Reset(nullptr) leaves metadata overridden");
#if defined(VP_LIBPLACEBO_BETA)
				Assert::IsFalse(negCmp.dynamic_target,
					L"negative control: Reset(nullptr) leaves dynamic_target overridden");
				Assert::AreEqual(0.0f, negCmp.film_strength, 1e-6f,
					L"negative control: Reset(nullptr) leaves film_strength overridden");
#endif

				// External edit on lut_size only (512 != applied 1024); all other overridden fields remain applied.
				cmp.lut_size = 512;
				DvHostFidelity::ResetColorMapSwitch(fidSw, &cmp);
				mapSw.Reset(&cmp);
				toneSw.Reset(&cmp);

				Assert::IsTrue(cmp.tone_mapping_function == &pl_tone_map_spline, L"tone_mapping_function restored");
				Assert::AreEqual(512, cmp.lut_size, L"externally modified lut_size must not be clobbered");
				Assert::AreEqual(0.45f, cmp.contrast_recovery, 1e-6f, L"unmodified overridden contrast_recovery restored");
				Assert::IsTrue(cmp.metadata == PL_HDR_METADATA_HDR10, L"metadata restored");
				Assert::IsFalse(fidSw.metaOverridden || fidSw.dolbyOverridden || fidSw.filmStrengthZeroWithRecovery,
					L"fidelity override latches cleared");
#if defined(VP_LIBPLACEBO_BETA)
				Assert::IsTrue(cmp.dynamic_target, L"dynamic_target restored");
				Assert::AreEqual(0.38f, cmp.film_strength, 1e-6f, L"film_strength restored");
#endif
			}
		}
	};

	// PKG-INA1: the "Dolby Vision metadata" row for a confirmed tunnel picture presented black (assumed signatures at the
	// top of this file). Every engaged-row assertion fails on c9a7edae8, where OnTunnelState never engages that id.
	namespace DvBlack
	{
		constexpr const char* kBlackRow = "Dolby Vision metadata";
		constexpr const char* kHeldRow = "DV metadata";
		constexpr const char* kNoPayload = "no converted Dolby Vision picture: black";
		constexpr const char* kTwelveBit = "a 12-bit RGB container cannot carry the Dolby Vision tunnel: black";
		constexpr const char* kLost = "metadata lost: black until fresh metadata";
		constexpr const char* kNoHeader = "no valid tunnel header: black until a trusted picture";
		constexpr const char* kHeldReason = "packet rejected: the previous picture's DM held";
		constexpr const char* kStaticReason = "packets rejected beyond the hold: static metadata (no scene L1, no trims)";

		// The rows as FallbackStatus::Registry keeps them, with every call recorded. `changes` counts what the
		// production Registry reports as a heading change (Engage with a new or changed reason, Release of a present
		// row), i.e. the log lines the renderer writes.
		struct Rows
		{
			std::map<std::string, std::string> engaged;
			std::vector<std::pair<std::string, std::string>> engageCalls;
			std::vector<std::string> releaseCalls;
			int changes = 0;

			DvHostStage::Engage Engage()
			{
				return [this](const char* id, const std::string& reason) {
					engageCalls.emplace_back(id, reason);
					const auto it = engaged.find(id);
					if (it == engaged.end() || it->second != reason)
						++changes;
					engaged[id] = reason;
				};
			}
			DvHostStage::Release Release()
			{
				return [this](const char* id) {
					releaseCalls.push_back(id);
					changes += engaged.erase(id) != 0 ? 1 : 0;
				};
			}
			bool Has(const char* id) const { return engaged.count(id) != 0; }
			std::string Reason(const char* id) const
			{
				const auto it = engaged.find(id);
				return it == engaged.end() ? std::string("<not engaged>") : it->second;
			}
			bool ReleaseCalled(const char* id) const
			{
				return std::find(releaseCalls.begin(), releaseCalls.end(), std::string(id)) != releaseCalls.end();
			}
			void ClearCalls()
			{
				engageCalls.clear();
				releaseCalls.clear();
				changes = 0;
			}
		};

		inline std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		// The formatter's DM after the loss limit or the expired hold: cleared, black (requiresBlackFrame).
		inline VpvDolbyVisionMetadata LostDm(uint32_t rejected = 1)
		{
			VpvDolbyVisionMetadata dm;
			dm.valid = false;
			dm.requiresBlackFrame = true;
			dm.dmRejectedPictures = rejected;
			return dm;
		}

		// A rejected DM held (Held or Static) for a picture whose own header is valid: shown, not black.
		inline VpvDolbyVisionMetadata HeldDm(DvMetadataHold::Phase phase, uint32_t rejected = 1)
		{
			VpvDolbyVisionMetadata dm = DvHost::TrimmedDm();
			dm.reusedPreviousDm = true;
			dm.dmHoldPhase = static_cast<uint8_t>(phase);
			dm.dmRejectedPictures = rejected;
			return dm;
		}

		// The same retained DM on a picture without a CRC-valid header: black.
		inline VpvDolbyVisionMetadata HeaderLostDm(DvMetadataHold::Phase phase, uint32_t rejected = 1)
		{
			VpvDolbyVisionMetadata dm = HeldDm(phase, rejected);
			dm.requiresBlackFrame = true;
			return dm;
		}

		// T1.7 probe: calls the 3-argument OnTunnelState when it exists (returns true), else returns false.
		template <class Stage>
		auto TunnelState3(Stage& stage, const VpvDolbyVisionMetadata* dm, bool container12Bit, int)
			-> decltype(stage.OnTunnelState(true, dm, container12Bit), bool())
		{
			stage.OnTunnelState(true, dm, container12Bit);
			return true;
		}
		template <class Stage>
		bool TunnelState3(Stage&, const VpvDolbyVisionMetadata*, bool, long) { return false; }

		// T2: the production formatter with the renderer's DvTunnelMetadataExtension at a sender rate. The loss limit is
		// read from the formatter's own OnVideoState log line ("loss limit=N pictures"); the hold from the extension.
		static std::string g_chainLog;
		inline void __cdecl CollectChainLog(const char* message)
		{
			g_chainLog += message;
			g_chainLog += "\n";
		}

		struct Chain
		{
			std::shared_ptr<DvTunnelMetadataExtension> extension = std::make_shared<DvTunnelMetadataExtension>();
			VpvDolbyVisionTunnelFormatter formatter;
			uint32_t lossLimit = 0;

			explicit Chain(Tests::DvSender::SenderPicture& picture)
			{
				formatter.SetMetadataExtension(extension);
				formatter.SetBugHuntFixes(true);
				g_chainLog.clear();
				DebugLog::SetExternalSink(CollectChainLog);
				formatter.OnVideoState(picture.state);
				DebugLog::SetExternalSink(nullptr);
				const size_t at = g_chainLog.find("loss limit=");
				Assert::IsTrue(at != std::string::npos, (L"the formatter logged its loss limit\n" + W(g_chainLog)).c_str());
				char* end = nullptr;
				const unsigned long parsed = std::strtoul(g_chainLog.c_str() + at + std::strlen("loss limit="), &end, 10);
				Assert::IsTrue(end && std::strncmp(end, " pictures", 9) == 0 && parsed > 0, L"loss limit parsed");
				lossLimit = static_cast<uint32_t>(parsed);
			}

			// One picture through AnalyzeFrame (the formatter's decision without the unpack); black = the formatter
			// writes zeros for it (FrameResult::BLACK).
			VpvDolbyVisionMetadata Picture(Tests::DvSender::SenderPicture& picture, uint64_t counter, bool& black)
			{
				const auto result = formatter.AnalyzeFrame(VideoFrame(picture.input.data(), counter, 0, nullptr));
				Assert::IsTrue(result != VpvDolbyVisionTunnelFormatter::FrameResult::REJECTED, L"the picture is analysed");
				black = result == VpvDolbyVisionTunnelFormatter::FrameResult::BLACK;
				return formatter.GetVpvDolbyVisionMetadata();
			}
		};
	}

	TEST_CLASS(DvBlackPictureRowTests)
	{
	public:
		// T1.1: a cleared DM on a confirmed tunnel picture is black; the row says so, and no held DM is claimed.
		TEST_METHOD(BlackForLostDmIsListedUnderDolbyVisionMetadata)
		{
			using namespace DvBlack;
			Rows rows;
			DvHostStage stage(DvHost::NoShaders(), rows.Engage(), rows.Release());
			const VpvDolbyVisionMetadata dm = LostDm();
			stage.OnTunnelState(true, &dm);
			Assert::IsTrue(rows.Has(kBlackRow), L"the black picture is listed");
			Assert::AreEqual(std::string(kLost), rows.Reason(kBlackRow));
			Assert::IsFalse(rows.Has(kHeldRow), L"no held DM is shown on a black picture");
			Assert::AreEqual<size_t>(1, rows.engaged.size(), L"exactly one row");
		}

		// T1.1 (spec 6.2): a tunnel frame with no converted payload is presented black by Bill's rule: listed.
		TEST_METHOD(TunnelFrameWithoutAConvertedPictureIsListed)
		{
			using namespace DvBlack;
			Rows rows;
			DvHostStage stage(DvHost::NoShaders(), rows.Engage(), rows.Release());
			stage.OnTunnelState(true, nullptr);
			Assert::IsTrue(rows.Has(kBlackRow), L"no payload in a tunnel: black, listed");
			Assert::AreEqual(std::string(kNoPayload), rows.Reason(kBlackRow));
			Assert::IsFalse(rows.Has(kHeldRow));
			// Negative control on the same stage: outside a tunnel the same call lists nothing.
			stage.OnTunnelState(false, nullptr);
			Assert::IsTrue(rows.engaged.empty(), L"outside a tunnel: nothing listed");
			Assert::IsTrue(rows.ReleaseCalled(kBlackRow), L"the row is released by the stage");
		}

		// T1.2: the held row of a shown picture is replaced, not left stale, when the DM is cleared and the picture is black.
		TEST_METHOD(StaleHeldRowIsReplacedWhenTheDmIsCleared)
		{
			using namespace DvBlack;
			Rows rows;
			DvHostStage stage(DvHost::NoShaders(), rows.Engage(), rows.Release());
			const VpvDolbyVisionMetadata held = HeldDm(DvMetadataHold::Phase::Held);
			stage.OnTunnelState(true, &held);
			Assert::AreEqual(std::string(kHeldReason), rows.Reason(kHeldRow), L"held: the existing row and reason");
			Assert::IsFalse(rows.Has(kBlackRow), L"negative control: a shown held picture is not black");
			const VpvDolbyVisionMetadata cleared = LostDm(7);
			stage.OnTunnelState(true, &cleared);
			Assert::IsFalse(rows.Has(kHeldRow), L"the held reason is no longer true: released");
			Assert::AreEqual(std::string(kLost), rows.Reason(kBlackRow));
		}

		// T1.3: header lost, DM still retained (Held, then Static): black, with the header reason, never the held one.
		TEST_METHOD(HeaderLostWithTheDmHeldIsListedWithTheHeaderReason)
		{
			using namespace DvBlack;
			for (const DvMetadataHold::Phase phase : { DvMetadataHold::Phase::Held, DvMetadataHold::Phase::Static })
			{
				Rows rows;
				DvHostStage stage(DvHost::NoShaders(), rows.Engage(), rows.Release());
				const VpvDolbyVisionMetadata dm = HeaderLostDm(phase, 3);
				Assert::IsTrue(dm.valid && dm.reusedPreviousDm, L"setup: the retained DM is valid");
				stage.OnTunnelState(true, &dm);
				const std::wstring name = W(DvMetadataHold::PhaseName(phase));
				Assert::AreEqual(std::string(kNoHeader), rows.Reason(kBlackRow), name.c_str());
				Assert::IsFalse(rows.Has(kHeldRow), (name + L": no held/static claim on a black picture").c_str());
			}
		}

		// T1.4: a picture with its own DM after a black episode releases both rows.
		TEST_METHOD(RecoveryReleasesBothRows)
		{
			using namespace DvBlack;
			Rows rows;
			DvHostStage stage(DvHost::NoShaders(), rows.Engage(), rows.Release());
			const VpvDolbyVisionMetadata header = HeaderLostDm(DvMetadataHold::Phase::Static);
			stage.OnTunnelState(true, &header);
			Assert::IsTrue(rows.Has(kBlackRow), L"precondition: black listed");
			const VpvDolbyVisionMetadata lost = LostDm();
			stage.OnTunnelState(true, &lost);
			Assert::IsTrue(rows.Has(kBlackRow), L"precondition: still listed");
			rows.ClearCalls();
			const VpvDolbyVisionMetadata own = DvHost::TrimmedDm();
			Assert::IsTrue(own.valid && !own.reusedPreviousDm && !own.requiresBlackFrame, L"setup: an own-DM picture");
			stage.OnTunnelState(true, &own);
			Assert::IsTrue(rows.engaged.empty(), L"recovered: nothing listed");
			Assert::IsTrue(rows.ReleaseCalled(kBlackRow), L"the black row released by the stage");
			Assert::IsTrue(rows.ReleaseCalled(kHeldRow), L"the held row released by the stage");
			Assert::AreEqual(1, rows.changes, L"one heading change: the black row's release");
		}

		// T1.5: the reason is constant while the state lasts (a growing count would log every frame, spec 5(d)).
		// Read as the production Registry's contract: one heading change per black episode, every engage call the same
		// reason (the stage may call engage every frame; the Registry ignores an unchanged reason).
		TEST_METHOD(RepeatedBlackPicturesKeepOneConstantReason)
		{
			using namespace DvBlack;
			for (int leg = 0; leg < 2; ++leg)
			{
				Rows rows;
				DvHostStage stage(DvHost::NoShaders(), rows.Engage(), rows.Release());
				const VpvDolbyVisionMetadata own = DvHost::TrimmedDm();
				stage.OnTunnelState(true, &own);
				rows.ClearCalls();
				for (uint32_t rejected = 1; rejected <= 3; ++rejected)
				{
					const VpvDolbyVisionMetadata dm = leg == 0 ? LostDm(rejected) : HeaderLostDm(DvMetadataHold::Phase::Static, rejected);
					stage.OnTunnelState(true, &dm);
				}
				const std::string want = leg == 0 ? kLost : kNoHeader;
				std::set<std::string> reasons;
				for (const auto& call : rows.engageCalls)
					if (call.first == kBlackRow)
						reasons.insert(call.second);
				Assert::AreEqual<size_t>(1, reasons.size(), L"one reason for the whole episode");
				Assert::AreEqual(want, *reasons.begin());
				Assert::AreEqual(1, rows.changes, L"engaged once: one heading line for three black pictures");
				// Negative control on the same stage: the counter does count a real change (the release).
				stage.OnTunnelState(true, &own);
				Assert::AreEqual(2, rows.changes, L"recovery is a second heading change");
			}
		}

		// T1.6: negative controls. All pass on c9a7edae8 too; each proves the stage ran (a release call is recorded).
		TEST_METHOD(BlackRowNegativeControls)
		{
			using namespace DvBlack;
			{
				Rows rows;
				DvHostStage stage(DvHost::NoShaders(), rows.Engage(), rows.Release());
				const VpvDolbyVisionMetadata dm = LostDm();
				stage.OnTunnelState(false, &dm);
				Assert::IsTrue(rows.engaged.empty(), L"outside a tunnel: nothing listed");
				Assert::IsTrue(rows.ReleaseCalled(kBlackRow), L"outside a tunnel the row is released");
			}
			{
				// Pre-lock acquisition (Q4): no DM yet and not black by the formatter's rule: not listed.
				Rows rows;
				DvHostStage stage(DvHost::NoShaders(), rows.Engage(), rows.Release());
				VpvDolbyVisionMetadata dm;
				dm.valid = false;
				dm.requiresBlackFrame = false;
				stage.OnTunnelState(true, &dm);
				Assert::IsTrue(rows.engaged.empty(), L"pre-lock: nothing listed");
				Assert::IsTrue(rows.ReleaseCalled(kHeldRow), L"the stage ran its DV metadata decision");
			}
			{
				// A held / static DM on a picture with a valid header: only "DV metadata", its reason byte for byte.
				const std::pair<DvMetadataHold::Phase, const char*> cases[] = {
					{ DvMetadataHold::Phase::Held, kHeldReason }, { DvMetadataHold::Phase::Static, kStaticReason } };
				for (const auto& c : cases)
				{
					Rows rows;
					DvHostStage stage(DvHost::NoShaders(), rows.Engage(), rows.Release());
					const VpvDolbyVisionMetadata dm = HeldDm(c.first, 2);
					stage.OnTunnelState(true, &dm);
					Assert::AreEqual<size_t>(1, rows.engaged.size(), W(DvMetadataHold::PhaseName(c.first)).c_str());
					Assert::AreEqual(std::string(c.second), rows.Reason(kHeldRow));
					Assert::IsFalse(rows.Has(kBlackRow), L"a shown picture is not listed as black");
				}
			}
			{
				// An own-DM picture with a valid header: nothing listed.
				Rows rows;
				DvHostStage stage(DvHost::NoShaders(), rows.Engage(), rows.Release());
				const VpvDolbyVisionMetadata dm = DvHost::TrimmedDm();
				stage.OnTunnelState(true, &dm);
				Assert::IsTrue(rows.engaged.empty(), L"own DM: nothing listed");
				Assert::IsTrue(rows.ReleaseCalled(kHeldRow), L"the stage ran its DV metadata decision");
			}
		}

		// T1.7 (new API): a 12-bit RGB container (R12B/R12L misdetection, IN-A-08) black picture has its own reason,
		// ahead of the lost-DM reason; the flag alone never lists a picture that is not black.
		TEST_METHOD(TwelveBitContainerBlackHasItsOwnReason)
		{
			using namespace DvBlack;
			Rows rows;
			DvHostStage stage(DvHost::NoShaders(), rows.Engage(), rows.Release());
			const VpvDolbyVisionMetadata black = LostDm();
			Assert::IsTrue(TunnelState3(stage, &black, true, 0), L"3-argument OnTunnelState missing");
			Assert::AreEqual(std::string(kTwelveBit), rows.Reason(kBlackRow));
			Assert::IsFalse(rows.Has(kHeldRow));
			// Same stage, flag off: the lost reason (the 12-bit reason follows the flag, not the DM).
			Assert::IsTrue(TunnelState3(stage, &black, false, 0));
			Assert::AreEqual(std::string(kLost), rows.Reason(kBlackRow));
			// Same stage, flag on with a trusted picture: nothing listed.
			const VpvDolbyVisionMetadata own = DvHost::TrimmedDm();
			Assert::IsTrue(TunnelState3(stage, &own, true, 0));
			Assert::IsTrue(rows.engaged.empty(), L"not black: the container flag alone lists nothing");
		}

		// T2: the production chain on CPU. The real VpvDolbyVisionTunnelFormatter with the renderer's
		// DvTunnelMetadataExtension decides each picture; its GetVpvDolbyVisionMetadata() goes to OnTunnelState as the
		// renderer passes it. The hold comes from the extension's Tracker and the loss limit from the formatter's log,
		// at each sender rate: no frame count is written here.
		TEST_METHOD(FormatterChainListsTheBlackPictureForAnUnsupportedBody)
		{
			using namespace DvBlack;
			namespace S = Tests::DvSender;
			const unsigned rates[][2] = { { 24000, 1001 }, { 50, 1 } };
			for (const auto& rate : rates)
			{
				const std::wstring at = L" at " + std::to_wstring(rate[0]) + L"/" + std::to_wstring(rate[1]);
				S::SenderPicture good(false, 130, 128, VideoFrameEncoding::R210, rate[0], rate[1]);
				good.Embed(S::Packetize(S::DmBody()));
				S::SenderPicture bad = good;
				std::vector<uint8_t> body = S::DmBody(1024);
				S::AppendExtension(body, 11, S::L11Payload(1, 0, true), 40);   // declares 40 bytes, carries 4: malformed
				bad.Embed(S::Packetize(body));
				S::SenderPicture fresh = good;
				fresh.Embed(S::Packetize(S::DmBody(2048)));
				Chain chain(good);
				Rows rows;
				DvHostStage stage(DvHost::NoShaders(), rows.Engage(), rows.Release());
				uint64_t counter = 1;
				bool black = true;
				VpvDolbyVisionMetadata dm = chain.Picture(good, counter++, black);
				Assert::IsTrue(dm.valid && !dm.requiresBlackFrame && !black, (L"DV lock" + at).c_str());
				stage.OnTunnelState(true, &dm);
				Assert::IsTrue(rows.engaged.empty(), (L"negative control: a trusted picture lists nothing" + at).c_str());
				const uint32_t hold = chain.extension->Hold().HoldPictures();
				Assert::IsTrue(hold >= 1 && hold < chain.lossLimit, (L"hold inside the loss limit" + at).c_str());
				for (uint32_t i = 1; i <= hold; ++i)
				{
					dm = chain.Picture(bad, counter++, black);
					Assert::IsTrue(dm.valid && dm.reusedPreviousDm && !dm.requiresBlackFrame && !black, (L"held, shown" + at).c_str());
					stage.OnTunnelState(true, &dm);
					Assert::AreEqual(std::string(kHeldReason), rows.Reason(kHeldRow), (L"held row" + at).c_str());
					Assert::IsFalse(rows.Has(kBlackRow), (L"negative control: a held picture is not black" + at).c_str());
				}
				for (int i = 0; i < 3; ++i)
				{
					dm = chain.Picture(bad, counter++, black);
					Assert::IsTrue(!dm.valid && dm.requiresBlackFrame && black, (L"cleared past the hold: black" + at).c_str());
					stage.OnTunnelState(true, &dm);
					Assert::AreEqual(std::string(kLost), rows.Reason(kBlackRow), (L"black listed" + at).c_str());
					Assert::IsFalse(rows.Has(kHeldRow), (L"the stale held row released" + at).c_str());
				}
				dm = chain.Picture(fresh, counter++, black);
				Assert::IsTrue(dm.valid && !dm.requiresBlackFrame && !black, (L"fresh DM" + at).c_str());
				Assert::AreEqual(2048U, static_cast<unsigned>(dm.sceneMaxPq), (L"the fresh DM itself" + at).c_str());
				stage.OnTunnelState(true, &dm);
				Assert::IsTrue(rows.engaged.empty(), (L"recovered: both rows released" + at).c_str());
			}
		}

		// T2, header-less leg: pictures without a CRC-valid header are black from the first one; the row is listed with
		// the header reason while the formatter retains the DM and with the lost reason from its loss limit on.
		TEST_METHOD(FormatterChainListsHeaderlessBlackFromTheFirstPicture)
		{
			using namespace DvBlack;
			namespace S = Tests::DvSender;
			const unsigned rates[][2] = { { 24000, 1001 }, { 50, 1 } };
			for (const auto& rate : rates)
			{
				const std::wstring at = L" at " + std::to_wstring(rate[0]) + L"/" + std::to_wstring(rate[1]);
				S::SenderPicture good(false, 130, 128, VideoFrameEncoding::R210, rate[0], rate[1]);
				good.Embed(S::Packetize(S::DmBody()));
				S::SenderPicture headerless = good;
				headerless.CorruptAllCopies(0);
				S::SenderPicture fresh = good;
				fresh.Embed(S::Packetize(S::DmBody(2048)));
				Chain chain(good);
				Assert::IsTrue(chain.lossLimit > 1, (L"a loss limit of more than one picture" + at).c_str());
				Rows rows;
				DvHostStage stage(DvHost::NoShaders(), rows.Engage(), rows.Release());
				uint64_t counter = 1;
				bool black = true;
				VpvDolbyVisionMetadata dm = chain.Picture(good, counter++, black);
				Assert::IsTrue(dm.valid && !dm.requiresBlackFrame && !black, (L"DV lock" + at).c_str());
				stage.OnTunnelState(true, &dm);
				Assert::IsTrue(rows.engaged.empty(), (L"negative control: a trusted picture lists nothing" + at).c_str());
				for (uint32_t i = 1; i <= chain.lossLimit + 2; ++i)
				{
					const std::wstring n = L" picture " + std::to_wstring(i) + at;
					dm = chain.Picture(headerless, counter++, black);
					// Presented black from the first picture: Bill's RenderLocked black branch reads requiresBlackFrame
					// (LibplaceboVideoRenderer.cpp:13252); with the DM still valid that flag means this picture has no
					// CRC-valid header (VpvDolbyVisionTunnelFormatter.h:108).
					Assert::IsTrue(dm.requiresBlackFrame, (L"header-less: black" + n).c_str());
					Assert::AreEqual(i < chain.lossLimit, static_cast<bool>(dm.valid), (L"DM retained until the loss limit" + n).c_str());
					// The formatter zeroes (FrameResult::BLACK) immediately on header-less locked frames
					// (aligned with requiresBlackFrame on both CPU FormatVideoFrame and GPU AnalyzeFrame),
					// while retaining DM valid until the loss limit.
					Assert::IsTrue(black, (L"formatter zeroes immediately on header-less locked frames" + n).c_str());
					stage.OnTunnelState(true, &dm);
					Assert::AreEqual(std::string(dm.valid ? kNoHeader : kLost), rows.Reason(kBlackRow), (L"black listed" + n).c_str());
					Assert::IsFalse(rows.Has(kHeldRow), (L"no held/static claim on a black picture" + n).c_str());
				}
				dm = chain.Picture(fresh, counter++, black);
				Assert::IsTrue(dm.valid && !dm.requiresBlackFrame && !black, (L"fresh DM" + at).c_str());
				stage.OnTunnelState(true, &dm);
				Assert::IsTrue(rows.engaged.empty(), (L"recovered: both rows released" + at).c_str());
			}
		}
	};

	TEST_CLASS(DvHostStageWave1HardeningTests)
	{
	public:
		// T2-03 / T1-07a / T1-07b / T2-06:
		// - m_lutKey aligns sMax/sAvg with effective pl_hdr_metadata_type (HDR10 ignores max_pq_y/avg_pq_y and tracks max_cll).
		// - Turning colour.dm_trims slot off (trimsStageRuns=false) clears m_trimsShaderMissing, unblocks dolby_style, omits
		//   "+ trims" from FallbackName/StatusText, and PrepareToneAndTrims resets m_trimsEvaluated / m_trimsTargetNits every frame.
		// - PrepareDmPreDeband clears DmPreHook() when turned off / slot off / OriginalPathway.
		// - AppendTrimsFrameParams sanitizes non-finite or non-positive gamma/kind/param/peak.
		TEST_METHOD(LutKeyFollowsEffectiveMetadataModeAndTrimsSlotOffUnblocksDolbyStyleAndClearsHooks)
		{
			using namespace DvHost;
			const VpvDolbyVisionMetadata dm = TrimmedDm();

			// 1. T2-03: under PL_HDR_METADATA_HDR10 (dv_l1_cie_y off), m_lastToneCurve.sMax (emitted via dv_tm_smax) follows
			//    max_cll instead of unused max_pq_y, whereas PL_HDR_METADATA_ANY uses complete CIE_Y.
			{
				Registry reg;
				DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
				Run run;
				run.mode = "dolby_style";
				run.trims = true;
				pl_color_map_params cmp = pl_color_map_default_params;
				cmp.metadata = PL_HDR_METADATA_HDR10;
				std::vector<const pl_hook*> hooks;

				pl_frame img = Picture(true);
				img.color.hdr.max_luma = 4000.0f;
				img.color.hdr.max_cll = 1200.0f;
				img.color.hdr.max_pq_y = static_cast<float>(DvMath::PqFromNits(3000.0));
				img.color.hdr.avg_pq_y = static_cast<float>(DvMath::PqFromNits(150.0));
				DvHostFidelity::FrameInputs fin{};
				fin.dm = &dm;
				fin.switches.toneChroma = true; // emits m_lastToneCurve.ToToneCurveParams() into dv_tm_smax
				fin.dolbyStyleWanted = true;
				stage.PrepareDvFidelityFrame(img, fin);
				run.Frame(stage, img, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, cmp, hooks);
				Assert::AreEqual(DvMath::PqFromNits(1200.0), ParamOr(run.lastParams, "dv_tm_smax", -1.0), 1e-6,
					L"T2-03: PL_HDR_METADATA_HDR10 must size LUT curve from max_cll, not unused max_pq_y");

				// Changing max_cll invalidates m_lutKey and updates dv_tm_smax.
				img.color.hdr.max_cll = 2200.0f;
				run.Frame(stage, img, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, cmp, hooks);
				Assert::AreEqual(DvMath::PqFromNits(2200.0), ParamOr(run.lastParams, "dv_tm_smax", -1.0), 1e-6);

				// Negative control: under PL_HDR_METADATA_ANY, the exact same frame uses complete CIE_Y (3000 nits).
				cmp.metadata = PL_HDR_METADATA_ANY;
				run.Frame(stage, img, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, cmp, hooks);
				Assert::AreEqual(static_cast<double>(img.color.hdr.max_pq_y), ParamOr(run.lastParams, "dv_tm_smax", -1.0), 1e-6);
			}

			// 2. T1-07a: trimsStageRuns=false clears m_trimsShaderMissing, unblocks dolby_style, and resets TakeTrimsSelection.
			{
				Registry reg;
				DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
				Run run;
				run.mode = "dolby_style";
				run.trims = true;
				run.trimsSlot = 1;
				run.curve = "spline";
				pl_color_map_params cmp = pl_color_map_default_params;
				cmp.tone_mapping_function = &pl_tone_map_spline;
				std::vector<const pl_hook*> hooks;
				const pl_frame img = Picture(true);
				const pl_frame tgt = Target(PL_COLOR_TRC_PQ, 100.0f);

				// Frame 1 latches m_trimsShaderMissing; frame 2 blocks dolby_style while trimsSlot == 1.
				run.Frame(stage, img, tgt, &dm, cmp, hooks);
				run.Frame(stage, img, tgt, &dm, cmp, hooks);
				Assert::IsTrue(reg.Has("DV tone mapping"), L"negative control: missing shader with trimsSlot=1 blocks dolby_style");
				Assert::IsNotNull(stage.TakeTrimsSelection(), L"frame 2 evaluated trims selection");

				// Evaluate again without consuming TakeTrimsSelection, then turn trimsSlot = 0:
				// m_trimsEvaluated and m_trimsTargetNits MUST reset, m_trimsShaderMissing clears, and dolby_style runs!
				run.Frame(stage, img, tgt, &dm, cmp, hooks);
				run.trimsSlot = 0;
				run.Frame(stage, img, tgt, &dm, cmp, hooks);
				Assert::IsFalse(reg.Has("DV tone mapping"), L"T1-07a: dm_trims slot off must unblock dolby_style");
				Assert::IsTrue(cmp.tone_mapping_function == &DvDolbyStyle::Function());
				Assert::IsNull(stage.TakeTrimsSelection(), L"T1-07a: stale TakeTrimsSelection must not leak into slot-off frame");
				Assert::AreEqual(0.0, stage.TrimsTargetNits(), 0.0, L"T1-07a: TrimsTargetNits resets to 0 when trims do not evaluate");

				// Under calibration LUT fallback with trims=true but trimsSlot=0, FallbackName omits "+ trims".
				pl_frame lutTarget = tgt;
				static const int dummyLut = 0;
				lutTarget.lut = reinterpret_cast<const pl_custom_lut*>(&dummyLut);
				run.Frame(stage, img, lutTarget, &dm, cmp, hooks);
				Assert::AreEqual(std::string("a calibration LUT is active: spline"), reg.engaged["DV tone mapping"]);
			}

			// 3. T1-07b & T2-06: PrepareDmPreDeband clears DmPreHook on off/slotOff/originalPathway, and AppendTrimsFrameParams sanitizes.
			{
				Registry reg;
				DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
				CustomHookChain::TemplateValues tv;
				DmPreDeband::Inputs in{};
				in.mode = "auto";
				in.slotRuns = true;
				in.originalPathway = false;
				in.dolbyVisionPicture = true;
				in.tapAvailable = true;
				in.qualityAvailable = true;
				in.effectiveBits = 8.0;
				in.bitrateQuality = 0.35;
				Assert::IsTrue(stage.PrepareDmPreDeband(in, tv).active);
				Assert::IsTrue(stage.DmPreDebandHook().SubmittedCount(false) > 0, L"active DV deband loads hook");

				in.mode = "off";
				Assert::IsFalse(stage.PrepareDmPreDeband(in, tv).active);
				Assert::AreEqual<size_t>(0, stage.DmPreDebandHook().SubmittedCount(false), L"T1-07b: mode=off clears DmPreHook");

				const double nan = std::numeric_limits<double>::quiet_NaN();
				DvTrimSelection::ExtParams ext;
				DvHostFidelity::PrimariesCache cache;
				DvHostFidelity::RefreshPrimariesCache(cache, PL_COLOR_PRIM_BT_2020, false);
				DvHostFidelity::TrimsFrameParams tfp{};
				tfp.extParams = &ext;
				tfp.primaries = &cache;
				tfp.outputGamma = -1.0;
				tfp.trcKind = 99;
				tfp.trcParam = nan;
				tfp.peakNits = nan;
				DvHostStage::ParameterList out;
				DvHostFidelity::AppendTrimsFrameParams(tfp, out);
				Assert::AreEqual(2.4, ParamOr(out, "dv_gamma", -1.0), 0.0);
				Assert::AreEqual(0.0, ParamOr(out, "dv_trc_kind", -1.0), 0.0);
				Assert::AreEqual(0.0, ParamOr(out, "dv_trc_param", -1.0), 0.0);
				Assert::AreEqual(100.0, ParamOr(out, "dv_peak_nits", -1.0), 0.0);
				Assert::IsTrue(std::isfinite(ParamOr(out, "dv_peak_pq", nan)));
			}
		}

		// T3-03 / T3-04: Hdr10PlusCurve::MapLut target_luma-only OOTF + BTB sign preservation, and DvHostStage SDR source
		// gating, absent-sceneAvg preservation, and active DTM fallback continuity on invalid HDR10+ packets.
		TEST_METHOD(Hdr10PlusMapLutOotfTargetLumaBtbAndHostStageSdrAndInvalidFallbackGuards)
		{
			using namespace DvHost;

			// 1. T3-03: MapLut honours target_luma > 0 with num_anchors == 0 && knee == (0, 0), and preserves BTB negative sign.
			{
				pl_tone_map_params tm{};
				tm.input_scaling = PL_HDR_PQ;
				tm.output_scaling = PL_HDR_NITS;
				tm.input_min = 0.0f;
				tm.input_max = static_cast<float>(DvMath::PqFromNits(4000.0));
				tm.output_min = 0.0f;
				tm.output_max = 400.0f;
				tm.hdr.scene_max[0] = tm.hdr.scene_max[1] = tm.hdr.scene_max[2] = 4000.0f;
				tm.hdr.ootf.target_luma = 400.0f; // D == T = 400 with degree-1 linear OOTF (num_anchors=0, knee=0,0)
				tm.lut_size = 3;

				float lutWithTarget[3] = { -0.05f, static_cast<float>(DvMath::PqFromNits(1000.0)), tm.input_max };
				Hdr10PlusCurve::Function().map(lutWithTarget, &tm);
				Assert::IsTrue(lutWithTarget[0] < 0.0f, L"T3-03: negative BTB PQ input must map to negative nits (not clamped to 0)");
				Assert::AreEqual(100.0, static_cast<double>(lutWithTarget[1]), 1e-2,
					L"T3-03: degree-1 linear OOTF at D==T=400 maps 1000/4000 (0.25) to 100 nits");

				// Negative control: without target_luma (target_luma == 0), derived fallback OOTF uses kneeY=0.5 (lifting 1000 nits > 200 nits).
				tm.hdr.ootf.target_luma = 0.0f;
				float lutFallback[3] = { -0.05f, static_cast<float>(DvMath::PqFromNits(1000.0)), tm.input_max };
				Hdr10PlusCurve::Function().map(lutFallback, &tm);
				Assert::IsTrue(lutFallback[1] > 200.0f, L"negative control: ignoring target_luma falls back to derived kneeY=0.5 curve");
			}

			// 2. T3-04: SDR source gating, absent sceneAvg preservation, and invalid-HDR10+ active DTM fallback continuity.
			{
				Registry reg;
				DvHostStage stage(NoShaders(), reg.Engage(), reg.Release());
				CustomHookChain::TemplateValues tv;
				bool tw = false;
				DvHostStage::ParameterList tp;
				VideoState vstate;
				const std::string mode = "libplacebo", curve = "bt2390", folder;
				const pl_frame target = Target(PL_COLOR_TRC_PQ, 200.0f);

				SceneDescriptor validPlus{};
				validPlus.source = SceneMetadataSource::Hdr10Plus;
				validPlus.valid = true;
				validPlus.mastering.min = SceneLuminance::FromNits(0.005f);
				validPlus.mastering.peak = SceneLuminance::FromNits(4000.0f);
				validPlus.sceneMax = SceneLuminance::FromNits(2000.0f);
				validPlus.sceneAvg.present = false; // absent sceneAvg!

				// SDR source frame must NOT run HDR10+ even when hdr10PlusEnabled == true and validPlus is passed.
				pl_frame sdrImage{};
				sdrImage.repr.sys = PL_COLOR_SYSTEM_BT_709;
				sdrImage.color.primaries = PL_COLOR_PRIM_BT_709;
				sdrImage.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_color_map_params cmp = pl_color_map_default_params;
				cmp.tone_mapping_function = &pl_tone_map_bt2390;
				stage.PrepareToneAndTrims({ mode, false, curve, folder, true, sdrImage, target, nullptr, 2.4,
					vstate, nullptr, 1, true, nullptr, nullptr, &validPlus, true, true }, cmp, tv, tw, tp);
				Assert::IsFalse(stage.Hdr10PlusToneRunning(), L"T3-04: SDR source must never activate HDR10+ tone mapping");
				Assert::IsTrue(cmp.tone_mapping_function == &pl_tone_map_bt2390);
				Assert::AreEqual(std::string("HDR10+: off"), stage.Hdr10PlusStatus());

				// Seed DTM fallback average (180 nits), then send HDR frame with validPlus (sceneAvg.present == false):
				// trackedAvgNits must stay 180.0 (not clobbered to 0.0!).
				stage.PrepareHdr10PlusDtmFallback(true, false, 1600.0, 180.0, 24.0, false, true);
				Assert::AreEqual(180.0, stage.Hdr10PlusFallbackState().trackedAvgNits, 1e-9);
				const pl_frame hdrImage = Picture(false);
				stage.PrepareToneAndTrims({ mode, false, curve, folder, true, hdrImage, target, nullptr, 2.4,
					vstate, nullptr, 2, true, nullptr, nullptr, &validPlus, true, true }, cmp, tv, tw, tp);
				Assert::IsTrue(stage.Hdr10PlusToneRunning());
				Assert::AreEqual(180.0, stage.Hdr10PlusFallbackState().trackedAvgNits, 1e-9,
					L"T3-04: absent sceneAvg on valid HDR10+ frame must not overwrite trackedAvgNits with 0.0");

				// Now simulate an invalid HDR10+ dynamic packet while DTM fallback steps active:
				// Hdr10PlusCurve::Function() must STAY active on the measured fallback scene!
				stage.PrepareHdr10PlusDtmFallback(true, false, 1500.0, 170.0, 24.0, false, true);
				SceneDescriptor invalidPlus = validPlus;
				invalidPlus.valid = false;
				stage.PrepareToneAndTrims({ mode, false, curve, folder, true, hdrImage, target, nullptr, 2.4,
					vstate, nullptr, 3, true, nullptr, nullptr, &invalidPlus, true, true }, cmp, tv, tw, tp);
				Assert::IsTrue(stage.Hdr10PlusToneRunning(),
					L"T3-04: invalid HDR10+ packet during active DTM fallback must keep Hdr10PlusCurve running on measured scene");
				Assert::IsTrue(cmp.tone_mapping_function == &Hdr10PlusCurve::Function());
				Assert::IsTrue(reg.Has("HDR10+ metadata"), L"invalid HDR10+ metadata diagnostic must still be engaged");
			}
		}

		TEST_METHOD(ChromaWeightOnlyTrimSkipsDeadPassWithoutActiveToneCurveAndRunsWithToneChroma)
		{
			using namespace DvHost;
			VpvDolbyVisionMetadata dm = TrimmedDm();
			dm.trims[0].slope = 2048;          // neutral 1.0
			dm.trims[0].offset = 2048;         // neutral 0.0
			dm.trims[0].power = 2048;          // neutral 1.0
			dm.trims[0].saturationGain = 2048; // neutral 1.0
			dm.trims[0].chromaWeight = 3072;   // +0.25 non-zero chromaWeight only

			// 1. [V1-D2] Without dv_trims_tone_chroma (or under libplacebo mode), shader returns color untouched;
			//    host must NOT report TrimsWillRun / TrimAuthoredTargetNits or collect a dead pass.
			{
				Registry reg;
				DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
				Run run;
				run.mode = "dolby_style";
				pl_color_map_params params = pl_color_map_default_params;
				std::vector<const pl_hook*> hooks;
				pl_frame img = Picture(true);
				img.color.hdr.max_pq_y = 3000.0f / 4095.0f;
				img.color.hdr.avg_pq_y = 1500.0f / 4095.0f;
				run.Frame(stage, img, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
				Assert::IsFalse(run.lastTrimsWanted, L"chromaWeight-only without toneChroma must not request dead trims pass");
				Assert::IsFalse(stage.TrimsWillRun(), L"TrimsWillRun must match shader no-op");
				Assert::AreEqual(0.0, stage.TrimAuthoredTargetNits(), 0.0, L"CAM16 Lw_ref must not override when trims no-op");
				Assert::AreEqual(size_t{ 0 }, run.trimsHooks);
			}

			// 2. Same-input negative control: enabling dv_trims_tone_chroma on compressing dolby_style activates dv_tm_active
			//    so chromaWeight genuinely acts and host runs the trims pass.
			{
				Registry reg;
				DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
				pl_frame img = Picture(true);
				img.color.hdr.max_pq_y = 3000.0f / 4095.0f;
				img.color.hdr.avg_pq_y = 1500.0f / 4095.0f;
				DvHostFidelity::FrameInputs fin;
				fin.dm = &dm;
				fin.switches.toneChroma = true;
				fin.dolbyStyleWanted = true;
				fin.isFreshFrame = true;
				stage.PrepareDvFidelityFrame(img, fin);
				Run run;
				run.mode = "dolby_style";
				pl_color_map_params params = pl_color_map_default_params;
				std::vector<const pl_hook*> hooks;
				run.Frame(stage, img, Target(PL_COLOR_TRC_PQ, 100.0f), &dm, params, hooks);
				Assert::IsTrue(run.lastTrimsWanted, L"negative control: active toneChroma must submit chromaWeight trim");
				Assert::IsTrue(stage.TrimsWillRun());
				Assert::IsTrue(stage.TrimAuthoredTargetNits() > 90.0);
				Assert::AreEqual(size_t{ 1 }, run.trimsHooks);
			}

			// 3. [V1-D3] & [V1-D5] Zero-power 0^0 curve finiteness and sub-code DvDolbyStyle::Build identity guard.
			DolbyVisionTrims::Params zeroPow;
			zeroPow.power = 0.0;
			Assert::AreEqual(1.0, DolbyVisionTrims::Curve(0.0, zeroPow, 0.004), 1e-12, L"0^0 must evaluate to finite 1.0");
			Assert::IsTrue(DvDolbyStyle::Build(0.5, 0.50005, 0.5001, 0.0, 0.4).identity,
				L"sub-code (< 1/4095 PQ) source luminance span must return clean identity");
		}

		// CO-36: live DV dynamic metadata sequence mismatch detection triggers on reusedPreviousDm
		// even with all experimental switches off, while normal sequential DV frames stay clean.
		TEST_METHOD(Co36SequenceDetectorFlagsReusedMetadataOnFreshFrames)
		{
			using namespace DvHost;
			const VpvDolbyVisionMetadata freshDm = TrimmedDm();
			VpvDolbyVisionMetadata reusedDm = freshDm;
			reusedDm.reusedPreviousDm = true;
			const pl_frame dvImg = Picture(true);

			// Negative control: sequential fresh DV frames with own DM produce zero mismatch.
			{
				Registry reg;
				DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
				DvHostFidelity::FrameInputs f1{};
				f1.dm = &freshDm;
				f1.isFreshFrame = true;
				f1.sourceSequence = 10;
				stage.PrepareDvFidelityFrame(const_cast<pl_frame&>(dvImg), f1);
				DvHostFidelity::FrameInputs f2 = f1;
				f2.sourceSequence = 11;
				stage.PrepareDvFidelityFrame(const_cast<pl_frame&>(dvImg), f2);
				Assert::IsTrue(stage.IngressSuffix(freshDm).find("metadata seq mismatch") == std::string::npos,
					L"sequential DV frames with fresh DM must report zero metadata sequence mismatch");
			}

			// Positive control: reused previous DM on frame 11 reports a visible -1 frame mismatch.
			{
				Registry reg;
				DvHostStage stage(DummyShaders(), reg.Engage(), reg.Release());
				DvHostFidelity::FrameInputs f1{};
				f1.dm = &freshDm;
				f1.isFreshFrame = true;
				f1.sourceSequence = 10;
				stage.PrepareDvFidelityFrame(const_cast<pl_frame&>(dvImg), f1);
				DvHostFidelity::FrameInputs f2 = f1;
				f2.dm = &reusedDm;
				f2.sourceSequence = 11;
				stage.PrepareDvFidelityFrame(const_cast<pl_frame&>(dvImg), f2);
				const std::string status = stage.IngressSuffix(reusedDm);
				Assert::IsTrue(status.find("metadata seq mismatch 1 (last delta -1)") != std::string::npos,
					L"CO-36: reused previous DM on fresh frame must surface visible -1 frame mismatch");
			}
		}
	};
}
