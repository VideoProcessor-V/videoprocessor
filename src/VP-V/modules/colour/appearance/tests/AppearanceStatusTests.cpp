// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/modules/colour/appearance/AppearanceStage.h>
#include <VP-V/modules/colour/appearance/AppearanceStatus.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/config_pages/VpvOrganisation.h>
#if defined(_WIN64)
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/segments/OutputSegments.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/modules/drive/led_compensation/LedIntentMethods.h>
#include <VP-V/modules/motion/consumers/IntentMotionMethods.h>
#endif
#include <algorithm>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// CF-1 CAM-4: the appearance keys, the OFF state shown, every degraded state listed. CF-C AMBIENT: ambient_adapt is retired,
// so its exclusion tests went with it (the source-text read helper ReadUp served only the removed LED shadow cap sync test).
namespace Tests
{
	namespace
	{
		bool Has(const std::string& text, const char* needle) { return text.find(needle) != std::string::npos; }
	}

	TEST_CLASS(AppearanceStatusTests)
	{
	public:
		TEST_METHOD(OffIsShownAndOnSaysWhatItReplaces)
		{
			// CF-C AMBIENT: ConfigLine(on, screenWhiteMeasured); ambient_adapt is retired, so the line has no replacement clause for it.
			Assert::AreEqual(std::string("appearance: off"), AppearanceStatus::ConfigLine(false, false));
			Assert::AreEqual(std::string("appearance: off"), AppearanceStatus::ConfigLine(false, true));
			const std::string on = AppearanceStatus::ConfigLine(true, true);
			Assert::IsTrue(Has(on, "replaces the gamma boost and saturation"));
			Assert::IsFalse(Has(on, "not measured"));
			Assert::IsTrue(Has(AppearanceStatus::ConfigLine(true, false), "screen white not measured"));
		}

		TEST_METHOD(EveryDegradedStateIsACatalogRowWithAPlainSentence)
		{
			const FallbackCatalog::Decision rows[] = {
				FallbackCatalog::AppearanceShader(true),
				FallbackCatalog::RoomLightSensor(true, false, false),
				FallbackCatalog::RoomLightSensor(false, true, false),
				FallbackCatalog::RoomLightSensor(false, false, true),
				FallbackCatalog::AppearanceL11Reference(true) };
			for (const FallbackCatalog::Decision& d : rows)
			{
				Assert::IsTrue(d.engaged);
				Assert::IsFalse(d.reason.empty());
				Assert::IsTrue(std::string(FallbackPlainText::Sentence(d.id)).size() > 0, L"a plain sentence for the id");
			}
			// The checker (check_fallback_coverage) wants every catalog id named as a quoted id in a test.
			Assert::AreEqual(std::string("Colour appearance"), rows[0].id);
			Assert::AreEqual(std::string("room light sensor"), rows[1].id);
			Assert::AreEqual(std::string("appearance: L11 reference mode"), rows[4].id);
			Assert::IsFalse(FallbackCatalog::AppearanceShader(false).engaged);
			Assert::IsFalse(FallbackCatalog::RoomLightSensor(false, false, false).engaged);
			Assert::IsFalse(FallbackCatalog::AppearanceL11Reference(false).engaged);
			// CF-C AMBIENT: ambient_adapt is retired, so nothing is "replaced by appearance" any more; its catalog row is gone.
			const std::vector<std::string> ids = FallbackCatalog::AllIds();
			Assert::IsTrue(std::find(ids.begin(), ids.end(), std::string("ambient_adapt: replaced by appearance")) == ids.end(),
				L"the retired ambient_adapt replacement row is still in FallbackCatalog::AllIds");
			Assert::IsTrue(std::find(ids.begin(), ids.end(), std::string("Colour appearance")) != ids.end(),
				L"negative control: a live appearance row is listed in FallbackCatalog::AllIds");
		}

		TEST_METHOD(SensorStatesAreSetOnTheAutoRoomOnly)
		{
			RoomLight::Params p;
			RoomLight::Record r;
			RoomLight::Smoother s;
			r.holding = true;
			p.room = RoomLight::Room::Auto;
			RoomLight::Resolved held = RoomLight::Resolve(p, r, s, false, 0.0);
			Assert::IsTrue(held.sensorHeld);
			Assert::IsFalse(held.sensorMissing);
			r.holding = false;
			r.decaying = true;
			Assert::IsTrue(RoomLight::Resolve(p, r, s, false, 1.0).sensorDecaying);
			r = RoomLight::Record();
			Assert::IsTrue(RoomLight::Resolve(p, r, s, false, 2.0).sensorMissing);
			p.room = RoomLight::Room::Cinema;   // a preset room has no sensor to lose
			const RoomLight::Resolved preset = RoomLight::Resolve(p, r, s, false, 3.0);
			Assert::IsFalse(preset.sensorHeld || preset.sensorDecaying || preset.sensorMissing);
		}

		TEST_METHOD(L11ReferenceModeIsFlagged)
		{
			RoomLight::Smoother s;
			AppearanceStage::Inputs in;
			in.on = true;
			in.l11ReferenceMode = true;
			Assert::IsTrue(AppearanceStage::Decide(in, s).l11Ignored);
			in.honourL11 = false;
			Assert::IsFalse(AppearanceStage::Decide(in, s).l11Ignored);
		}

		// CF-C AMBIENT re-alignment: the two CF1-G7b / P7-14 tests of the ambient_adapt give-back (AmbientAdaptGivenBack,
		// AmbientAdaptOn, FallbackCatalog::AmbientAdaptReplaced) were removed with the retired key. What they also proved about
		// appearance itself stays: a configured appearance acts at strength 1, and a calibration LUT before it stops it acting.
		TEST_METHOD(AppearanceStopsActingWhenACalibrationLutIsBefore)
		{
			RoomLight::Smoother smoother;
			AppearanceStage::Inputs activeIn;
			activeIn.on = true;
			activeIn.strength = 1.0;
			const AppearanceStage::Decision activeDec = AppearanceStage::Decide(activeIn, smoother);
			Assert::IsTrue(activeDec.active, L"configured appearance with strength=1 acts");

			// Transition: calibration LUT before appearance forces appearance inactive on that frame.
			AppearanceStage::Inputs blockedIn = activeIn;
			blockedIn.calibrationLutBefore = true;
			const AppearanceStage::Decision blockedDec = AppearanceStage::Decide(blockedIn, smoother);
			Assert::IsFalse(blockedDec.active, L"calibration LUT before appearance stops appearance from acting");
		}

#if defined(_WIN64)
		// P6-APPEARANCE-TESTS (S05 N3 a), re-aligned by CF-C AMBIENT: the per-frame wiring through COMPILED production code.
		// Each frame runs: settings through VpvRendererSettings::PostLoad, the decision through DvHostStage::PrepareAppearance
		// (the host's stage object; CPU, no GPU), then the two compiled consumers (LedIntentMethods.cpp, IntentMotionMethods.cpp).
		// ambient_adapt is retired (owner 2026-11-12, 2026-12-05 10:18), so there is nothing left to give back when appearance
		// stops acting: on every frame (acts / idle / acts) the intent interpreter's ambient switch stays off (its Active() is
		// the ambient switch alone with every other intent switch off) and the one sensor filter stays fed for the appearance
		// stage. The removed asserts pinned the give-back (the LED intent's ambient filter enabled with the owner's strength and
		// reflect on the idle frame, the interpreter's ambient switch on): that behaviour was removed with the key.
		// Not reached (no production seam; reported): the three-line ImplState forwarders themselves live in VpvHostImpl.cpp's
		// renderer TU, which this test DLL does not link.
		TEST_METHOD(AppearanceDecisionDrivesTheCompiledIntentConsumersPerFrame)
		{
			static pl_hook stubHook{};
			stubHook.stages = PL_HOOK_PRE_OUTPUT;
			const CustomHookChain::Loader loader{
				[](const std::string&, std::string& source, std::string&) { source = "//!HOOK PREOUTPUT\n"; return true; },
				[](const std::string&) -> const pl_hook* { return &stubHook; },
				[](const pl_hook*& hook) { hook = nullptr; } };
			struct Consumers
			{
				Vpv::LedIntentState led;
				Vpv::MotionIntentState motion;
			};
			// One render-thread frame in the host's order: decide (CoreSegments.inl), then the consumers.
			auto runFrame = [](DvHostStage& stage, const VpvRenderer::Fields& s, Consumers& c, bool lutBefore, uint64_t cuts)
			{
				AppearanceStage::Inputs in;
				in.on = s.appearance && !s.pipelineOriginalPathway;
				in.strength = s.appearanceStrength;
				in.screenWhiteNits = s.appearanceScreenWhiteNits;
				in.calibrationLutBefore = lutBefore;
				CustomHookChain::TemplateValues tv;
				tv.outputWidth = tv.outputHeight = 16;
				(void)stage.PrepareAppearance(in, tv, cuts, nullptr);
				Vpv::LedIntent::ConfigureAmbient(c.led, s);
				Vpv::IntentMotion::Configure(c.motion, s, nullptr);
				return stage.AppearanceDecision().active;
			};
			auto makeStage = [&loader]()
			{
				return std::make_unique<DvHostStage>(loader, [](const char*, const std::string&) {}, [](const char*) {});
			};
			// Appearance configured, every intent switch off (so the interpreter's Active() is the ambient switch alone).
			VpvRenderer::Fields s;
			s.appearance = true;
			s.appearanceStrength = 0.6;
			s.pipelineOriginalPathway = false;
			(void)VpvRendererSettings::PostLoad(s, false);

			const std::unique_ptr<DvHostStage> stage = makeStage();
			Consumers c;
			Assert::IsTrue(runFrame(*stage, s, c, false, 1), L"frame 1: appearance acts");
			Assert::IsFalse(c.motion.intentInterpreter->Active(), L"frame 1: the interpreter's ambient switch stays off");
			Assert::IsTrue(c.led.roomLightFeed, L"frame 1: the sensor filter is fed for the appearance stage");
			Assert::IsFalse(runFrame(*stage, s, c, true, 2), L"frame 2: appearance idle (calibration LUT before it)");
			Assert::IsFalse(c.motion.intentInterpreter->Active(), L"frame 2: an idle appearance gives no ambient switch back");
			Assert::IsTrue(c.led.roomLightFeed, L"frame 2: the sensor filter stays fed");
			Assert::IsTrue(runFrame(*stage, s, c, false, 3), L"frame 3: appearance acts again");
			Assert::IsFalse(c.motion.intentInterpreter->Active(), L"frame 3: the interpreter's ambient switch stays off");
			Assert::IsTrue(c.led.roomLightFeed, L"frame 3: the sensor filter stays fed");
			stage->ReleaseHooks();

			// Negative controls through the same production path: (a) another intent switch does wake the interpreter (its
			// Active() is observable here); (b) with appearance off and no led_protect nothing needs room light, so the filter is
			// not fed.
			VpvRenderer::Fields content = s;
			content.intentContent = true;
			VpvRenderer::Fields off = s;
			off.appearance = false;
			for (const bool lutBefore : { false, true })
			{
				const std::unique_ptr<DvHostStage> contentStage = makeStage();
				Consumers cc;
				(void)runFrame(*contentStage, content, cc, lutBefore, 1);
				Assert::IsTrue(cc.motion.intentInterpreter->Active(), L"negative control (a): intent_content wakes the interpreter");
				contentStage->ReleaseHooks();
				const std::unique_ptr<DvHostStage> offStage = makeStage();
				Consumers oc;
				Assert::IsFalse(runFrame(*offStage, off, oc, lutBefore, 1), L"premise: appearance off never acts");
				Assert::IsFalse(oc.led.roomLightFeed, L"negative control (b): nothing needs room light, the filter is not fed");
				Assert::IsFalse(oc.motion.intentInterpreter->Active(), L"negative control (b): the interpreter stays idle");
				offStage->ReleaseHooks();
			}
		}
#endif

		// CF-C AMBIENT re-alignment: LedShadowCapUsesSavedAmbientOnlyInItsExactCase and AmbientAdaptLedShadowCapSavedIsListedWhileItLasts
		// were removed with their symbols (the LED shadow cap no longer reads ambient_adapt; its ambient term is the room_light
		// record, RoomLightLedCapTests).

		// CF-C AMBIENT: led_protect with no usable room_light record is LISTED, never silent: the "room-light: LED shadow cap" row
		// engages with its reason and has its Ctrl+I / notice sentence; with a reading it is released (negative control).
		TEST_METHOD(LedShadowCapWithoutRoomLightIsListed)
		{
			const FallbackCatalog::Decision on = FallbackCatalog::LedShadowCapNoRoomLight(true);
			Assert::IsTrue(on.engaged, L"no room light reading: the row engages");
			Assert::AreEqual(std::string("room-light: LED shadow cap"), on.id);
			Assert::AreEqual(std::string("LED shadow cap: no room light reading, no ambient raise"), on.reason);
			Assert::AreEqual(std::string("The LED shadow limit has no room light reading, so it makes no ambient raise"),
				std::string(FallbackPlainText::Sentence(on.id)), L"the plain sentence for the id");
			const FallbackCatalog::Decision off = FallbackCatalog::LedShadowCapNoRoomLight(false);
			Assert::IsFalse(off.engaged, L"negative control: a reading releases the row");
			Assert::AreEqual(std::string("room-light: LED shadow cap"), off.id);
			Assert::IsTrue(off.reason.empty(), L"negative control: a released row has no reason");
		}

		TEST_METHOD(SettingsPlumbingIsInPlace)
		{
			// 1. Default VpvRenderer::Fields contract: appearance is default-OFF, honour_l11 on, room cinema.
			const VpvRenderer::Fields defaults;
			Assert::IsFalse(defaults.appearance, L"appearance must default to false");
			Assert::IsTrue(defaults.appearanceHonourL11, L"appearanceHonourL11 must default to true");
			Assert::AreEqual(std::string("cinema"), defaults.appearanceRoom);

			// 2. Vpv::Organisation() card contract (behavioral data inspection, not source-text grep):
			//    appearance_room is a Toggle/Combo control (b1402348a), never a free-form Text box.
			//    CF-C AMBIENT: the colour.room card (the ambient_adapt toggle and its ReplacedBy-appearance lock) went with the
			//    retired key; its asserts are removed.
			const Vpv::Card* appCard = nullptr;
			for (const Vpv::Card& card : Vpv::Organisation())
			{
				if (std::strcmp(card.unit, "colour") == 0 && std::strcmp(card.id, "appearance") == 0)
					appCard = &card;
			}
			Assert::IsNotNull(appCard, L"colour.appearance card must exist in Vpv::Organisation()");

			auto findItemKind = [](const Vpv::Card& card, const char* id, Vpv::ItemKind& outKind) -> bool
			{
				for (const Vpv::CardItem& item : card.items)
				{
					if (std::strcmp(item.id, id) == 0)
					{
						outKind = item.kind;
						return true;
					}
				}
				return false;
			};
			Vpv::ItemKind kind = Vpv::ItemKind::Hide;
			Assert::IsTrue(findItemKind(*appCard, "appearance", kind) && kind == Vpv::ItemKind::Toggle);
			Assert::IsTrue(findItemKind(*appCard, "appearance_room", kind) && kind == Vpv::ItemKind::Toggle,
				L"appearance_room must be ItemKind::Toggle (combo)");
			Assert::IsFalse(kind == Vpv::ItemKind::Text,
				L"negative control: appearance_room must not regress to ItemKind::Text");
			Assert::IsTrue(findItemKind(*appCard, "appearance_strength", kind) && kind == Vpv::ItemKind::Number);
			Assert::IsTrue(findItemKind(*appCard, "appearance_screen_white_nits", kind) && kind == Vpv::ItemKind::Number);
			Assert::IsTrue(findItemKind(*appCard, "@appearance_status", kind) && kind == Vpv::ItemKind::Note);
			// CF-C AMBIENT: section 3 (PostLoad marking ambientAdaptReplaced, BuildPipelineSlotsPlan's "ambient_adapt: replaced
			// by appearance" row, the per-frame AmbientAdaptGivenBack release and their strength-0 / Original negative controls)
			// tested the retired replacement and is removed. No Config card may still offer ambient_adapt:
			for (const Vpv::Card& card : Vpv::Organisation())
				for (const Vpv::CardItem& item : card.items)
					Assert::IsFalse(item.id != nullptr &&
						(std::strcmp(item.id, "ambient_adapt") == 0 || std::strcmp(item.id, "ambient_adapt_strength") == 0),
						L"a Config card still offers the retired ambient_adapt / ambient_adapt_strength");
		}
	};
}
