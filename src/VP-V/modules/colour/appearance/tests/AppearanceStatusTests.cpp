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
#include "../../../../tests/SettingsTestSupport.h"

#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// CF-1 CAM-4: the appearance keys, the OFF state shown, every degraded state listed, ambient_adapt's exclusion. Pure CPU;
// the settings code is read as text (it is not linked into this project), as the other config tests do.
namespace Tests
{
	namespace
	{
		// CF1-FIN MUST 3 / 4: read from the repository root (this file's own path), never the working directory; an
		// unreadable file FAILS the test.
		std::string ReadUp(const std::string& rel)
		{
			const std::string text = SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot() + rel);
			Assert::IsFalse(text.empty(), std::wstring(rel.begin(), rel.end()).append(L" is readable from the repository root").c_str());
			// Line-ending-proof: the working copy may be CRLF (autocrlf) and the read is binary.
			std::string normal;
			normal.reserve(text.size());
			for (const char c : text)
				if (c != '\r')
					normal.push_back(c);
			return normal;
		}
		bool Has(const std::string& text, const char* needle) { return text.find(needle) != std::string::npos; }
	}

	TEST_CLASS(AppearanceStatusTests)
	{
	public:
		TEST_METHOD(OffIsShownAndOnSaysWhatItReplaces)
		{
			Assert::AreEqual(std::string("appearance: off"), AppearanceStatus::ConfigLine(false, false, false));
			Assert::AreEqual(std::string("appearance: off"), AppearanceStatus::ConfigLine(false, true, true));
			const std::string on = AppearanceStatus::ConfigLine(true, true, false);
			Assert::IsTrue(Has(on, "replaces the gamma boost and saturation"));
			Assert::IsFalse(Has(on, "not measured"));
			Assert::IsTrue(Has(AppearanceStatus::ConfigLine(true, false, false), "screen white not measured"));
			Assert::IsTrue(Has(AppearanceStatus::ConfigLine(true, true, true), "ambient_adapt"));
		}

		TEST_METHOD(EveryDegradedStateIsACatalogRowWithAPlainSentence)
		{
			const FallbackCatalog::Decision rows[] = {
				FallbackCatalog::AppearanceShader(true),
				FallbackCatalog::RoomLightSensor(true, false, false),
				FallbackCatalog::RoomLightSensor(false, true, false),
				FallbackCatalog::RoomLightSensor(false, false, true),
				FallbackCatalog::AppearanceL11Reference(true),
				FallbackCatalog::AmbientAdaptReplaced(true) };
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
			Assert::AreEqual(std::string("ambient_adapt: replaced by appearance"), rows[5].id);
			Assert::IsFalse(FallbackCatalog::AppearanceShader(false).engaged);
			Assert::IsFalse(FallbackCatalog::RoomLightSensor(false, false, false).engaged);
			Assert::IsFalse(FallbackCatalog::AppearanceL11Reference(false).engaged);
			Assert::IsFalse(FallbackCatalog::AmbientAdaptReplaced(false).engaged);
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

		// CF1-G7b: ambient_adapt is replaced only while appearance really ACTS (the rule the saturation step uses per frame).
		// PostLoad forces the stored ambient_adapt off for a configured appearance; a frame where the pass is not active (strength
		// 0, a calibration LUT before it, a lost shader) gives it back and does not list it as replaced. Before the fix the
		// replacement was decided at settings time, so such a frame lost ambient_adapt AND listed it as replaced.
		TEST_METHOD(AmbientAdaptIsReplacedOnlyWhileAppearanceActs)
		{
			// Configured appearance (replaced: the stored ambient_adapt was forced off), the pass acts: replaced and listed.
			Assert::IsFalse(AppearanceStage::AmbientAdaptGivenBack(true, true));
			Assert::IsFalse(AppearanceStage::AmbientAdaptOn(false, true, true), L"appearance acts: ambient_adapt stays off");
			Assert::IsTrue(FallbackCatalog::AmbientAdaptReplaced(true && !AppearanceStage::AmbientAdaptGivenBack(true, true)).engaged,
				L"and the replacement is listed");
			// Configured, but the pass does not act this frame: given back, not listed.
			Assert::IsTrue(AppearanceStage::AmbientAdaptGivenBack(true, false));
			Assert::IsTrue(AppearanceStage::AmbientAdaptOn(false, true, false), L"appearance idle: ambient_adapt runs again");
			Assert::IsFalse(FallbackCatalog::AmbientAdaptReplaced(true && !AppearanceStage::AmbientAdaptGivenBack(true, false)).engaged,
				L"and is not listed as replaced");
			// Nothing was replaced (appearance off, strength 0, Original pathway): the user's own ambient_adapt decides, and an
			// idle appearance never turns it on.
			for (const bool active : { false, true })
			{
				Assert::IsFalse(AppearanceStage::AmbientAdaptGivenBack(false, active));
				Assert::IsFalse(AppearanceStage::AmbientAdaptOn(false, false, active), L"not replaced and not asked for: off");
				Assert::IsTrue(AppearanceStage::AmbientAdaptOn(true, false, active), L"the user's ambient_adapt is untouched");
			}

			// P7-14 (05-#20 / B8 L-5): behavioral verification of per-frame AmbientAdaptGivenBack &
			// FallbackCatalog::AmbientAdaptReplaced transitions (replaces raw source-file text greps).
			const auto engagedWhenActive = FallbackCatalog::AmbientAdaptReplaced(true && !AppearanceStage::AmbientAdaptGivenBack(true, true));
			Assert::IsTrue(engagedWhenActive.engaged, L"active appearance engages ambient_adapt replaced fallback");
			const auto releasedWhenInactive = FallbackCatalog::AmbientAdaptReplaced(true && !AppearanceStage::AmbientAdaptGivenBack(true, false));
			Assert::IsFalse(releasedWhenInactive.engaged, L"inactive appearance releases ambient_adapt replaced fallback");
		}

		// P7-14 (05-#20 / B8 L-5): behavioral frame-to-frame transition proving ambient_adapt returns
		// when appearance stops acting (e.g. strength == 0, calibration LUT before, or shader lost),
		// and re-engages replacement as soon as appearance acts again (replaces raw source-text greps).
		TEST_METHOD(AmbientAdaptReturnsWhenAppearanceStopsActing)
		{
			RoomLight::Smoother smoother;
			AppearanceStage::Inputs activeIn;
			activeIn.on = true;
			activeIn.strength = 1.0;
			const AppearanceStage::Decision activeDec = AppearanceStage::Decide(activeIn, smoother);
			Assert::IsTrue(activeDec.active, L"configured appearance with strength=1 acts");
			Assert::IsFalse(AppearanceStage::AmbientAdaptOn(false, true, activeDec.active),
				L"ambient_adapt stays off while appearance acts");
			Assert::IsTrue(FallbackCatalog::AmbientAdaptReplaced(
				!AppearanceStage::AmbientAdaptGivenBack(true, activeDec.active)).engaged,
				L"fallback row engaged while appearance replaces ambient_adapt");

			// Negative control / transition: calibration LUT before appearance forces appearance inactive ->
			// ambient_adapt is given back on that frame and the replacement fallback releases.
			AppearanceStage::Inputs blockedIn = activeIn;
			blockedIn.calibrationLutBefore = true;
			const AppearanceStage::Decision blockedDec = AppearanceStage::Decide(blockedIn, smoother);
			Assert::IsFalse(blockedDec.active, L"calibration LUT before appearance stops appearance from acting");
			Assert::IsTrue(AppearanceStage::AmbientAdaptGivenBack(true, blockedDec.active),
				L"ambient_adapt must be given back when appearance stops acting");
			Assert::IsTrue(AppearanceStage::AmbientAdaptOn(false, true, blockedDec.active),
				L"effective ambient_adapt must turn back on when given back");
			Assert::IsFalse(FallbackCatalog::AmbientAdaptReplaced(
				!AppearanceStage::AmbientAdaptGivenBack(true, blockedDec.active)).engaged,
				L"ambient_adapt replaced fallback must release when appearance stops acting");
		}

#if defined(_WIN64)
		// P6-APPEARANCE-TESTS (S05 N3 a): the per-frame wiring through COMPILED production code, restoring what 67bc9277f
		// replaced with helper identities (its removed asserts pinned, as source text, LvrHostAccess.inl ConfigureIntentAmbient /
		// ConfigureIntentMotion handing dvStage.AppearanceDecision().active to Vpv::LedIntent::ConfigureAmbient and
		// Vpv::IntentMotion::Configure). Here each frame runs: settings through VpvRendererSettings::PostLoad, the decision
		// through DvHostStage::PrepareAppearance (the host's stage object; CPU, no GPU), and that stage's AppearanceDecision()
		// into the two compiled consumers (LedIntentMethods.cpp, IntentMotionMethods.cpp). The asserts read the consumers'
		// own state: the ambient filter settings the LED intent renders to, and the intent interpreter's switches.
		// Not reached (no production seam; reported): the three-line ImplState forwarders themselves and the CollectFrameHooks
		// SyncFallback expression live in VpvHostImpl.cpp's renderer TU, which this test DLL does not link.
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
			// One render-thread frame in the host's order: decide (CoreSegments.inl), then the forwarders' calls.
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
				Vpv::LedIntent::ConfigureAmbient(c.led, s, stage.AppearanceDecision().active);
				Vpv::IntentMotion::Configure(c.motion, s, nullptr, stage.AppearanceDecision().active);
				return stage.AppearanceDecision().active;
			};
			auto makeStage = [&loader]()
			{
				return std::make_unique<DvHostStage>(loader, [](const char*, const std::string&) {}, [](const char*) {});
			};
			// The owner's settings: ambient_adapt on, appearance configured on top (every other intent switch off, so the
			// interpreter's Active() is the ambient switch alone).
			VpvRenderer::Fields s;
			s.appearance = true;
			s.appearanceStrength = 0.6;
			s.ambientAdapt = true;
			s.ambientAdaptStrength = 0.75;
			s.ambientScreenReflect = 0.02;
			s.pipelineOriginalPathway = false;
			(void)VpvRendererSettings::PostLoad(s, false);
			Assert::IsTrue(s.ambientAdaptReplaced && !s.ambientAdapt, L"premise: PostLoad replaced the stored ambient_adapt");

			const std::unique_ptr<DvHostStage> stage = makeStage();
			Consumers c;
			// Frame 1: appearance acts -> both consumers keep ambient_adapt off.
			Assert::IsTrue(runFrame(*stage, s, c, false, 1), L"frame 1: appearance acts");
			Assert::IsFalse(c.led.ambientSettings.enabled, L"frame 1: the LED intent's ambient filter stays off");
			Assert::IsFalse(c.motion.intentInterpreter->Active(), L"frame 1: the interpreter's ambient switch stays off");
			Assert::IsTrue(c.led.roomLightFeed, L"frame 1: the sensor filter is still fed for the appearance stage");
			// Frame 2: a calibration LUT before the pass -> appearance idle -> ambient_adapt given back to both consumers, with
			// the owner's own ambient values (not defaults).
			Assert::IsFalse(runFrame(*stage, s, c, true, 2), L"frame 2: appearance idle (calibration LUT before it)");
			Assert::IsTrue(c.led.ambientSettings.enabled, L"frame 2: the LED intent's ambient filter is given back");
			Assert::AreEqual(s.ambientAdaptStrength, c.led.ambientSettings.strength, 0.0, L"frame 2: the owner's strength");
			Assert::AreEqual(s.ambientScreenReflect, c.led.ambientSettings.screenReflectNitsPerLux, 0.0, L"frame 2: the owner's reflect");
			Assert::IsTrue(c.motion.intentInterpreter->Active(), L"frame 2: the interpreter's ambient switch is given back");
			// Frame 3: appearance acts again -> taken back (a consumer that latched the give-back fails here).
			Assert::IsTrue(runFrame(*stage, s, c, false, 3), L"frame 3: appearance acts again");
			Assert::IsFalse(c.led.ambientSettings.enabled, L"frame 3: the LED intent's ambient filter is off again");
			Assert::IsFalse(c.motion.intentInterpreter->Active(), L"frame 3: the interpreter's ambient switch is off again");
			stage->ReleaseHooks();

			// Negative controls through the same production path (each would fail a consumer that ignores the decision or
			// the settings): (a) strength 0 is never a replacement, so the owner's ambient_adapt runs on every frame;
			// (b) the owner never asked for ambient_adapt, so an idle appearance must not turn it on.
			VpvRenderer::Fields zero = s;
			zero.ambientAdapt = true;
			zero.ambientAdaptReplaced = false;
			zero.appearanceStrength = 0.0;
			(void)VpvRendererSettings::PostLoad(zero, false);
			Assert::IsFalse(zero.ambientAdaptReplaced, L"premise: strength 0 replaces nothing");
			VpvRenderer::Fields never = s;
			never.ambientAdapt = false;
			never.ambientAdaptReplaced = false;
			(void)VpvRendererSettings::PostLoad(never, false);
			Assert::IsFalse(never.ambientAdaptReplaced || never.ambientAdapt, L"premise: nothing to replace, nothing asked");
			for (const bool lutBefore : { false, true })
			{
				const std::unique_ptr<DvHostStage> zeroStage = makeStage();
				Consumers zc;
				Assert::IsFalse(runFrame(*zeroStage, zero, zc, lutBefore, 1), L"strength 0: appearance never acts");
				Assert::IsTrue(zc.led.ambientSettings.enabled, L"negative control (a): the owner's ambient_adapt runs");
				Assert::IsTrue(zc.motion.intentInterpreter->Active(), L"negative control (a): interpreter ambient on");
				zeroStage->ReleaseHooks();
				const std::unique_ptr<DvHostStage> neverStage = makeStage();
				Consumers nc;
				Assert::AreEqual(!lutBefore, runFrame(*neverStage, never, nc, lutBefore, 1), L"premise: acts unless the LUT is before");
				Assert::IsFalse(nc.led.ambientSettings.enabled, L"negative control (b): an idle appearance never turns ambient on");
				Assert::IsFalse(nc.motion.intentInterpreter->Active(), L"negative control (b): interpreter ambient stays off");
				neverStage->ReleaseHooks();
			}
		}
#endif

		// CF1-G7b residual (gate G1 MUST-5): the host's LED intent evaluation is gated on the SAVED ambient_adapt (or intent_black,
		// intent_display, or a non-zero LED limit already sent). LedShadowCapUsesSavedAmbient is true ONLY while ambient_adapt is given
		// back and none of those runs it; each exception turns it off.
		TEST_METHOD(LedShadowCapUsesSavedAmbientOnlyInItsExactCase)
		{
			using AppearanceStage::LedShadowCapUsesSavedAmbient;
			Assert::IsTrue(LedShadowCapUsesSavedAmbient(true, false, false, false, 0.0, 0.0), L"the exact case: given back, nothing else runs the evaluation");
			Assert::IsFalse(LedShadowCapUsesSavedAmbient(false, false, false, false, 0.0, 0.0), L"ambient_adapt is not given back this frame");
			Assert::IsFalse(LedShadowCapUsesSavedAmbient(true, true, false, false, 0.0, 0.0), L"the saved ambient_adapt is on: the evaluation runs");
			Assert::IsFalse(LedShadowCapUsesSavedAmbient(true, false, true, false, 0.0, 0.0), L"intent_black is on: the evaluation runs");
			Assert::IsFalse(LedShadowCapUsesSavedAmbient(true, false, false, true, 0.0, 0.0), L"intent_display is on: the evaluation runs");
			Assert::IsFalse(LedShadowCapUsesSavedAmbient(true, false, false, false, 0.05, 0.0), L"a non-zero shadow limit was already sent");
			Assert::IsFalse(LedShadowCapUsesSavedAmbient(true, false, false, false, 0.0, 0.01), L"a non-zero ambient black was already sent");
			// Every input combination: true for exactly one of the 2^4 boolean cases with zero limits, and never with a limit sent.
			int trueCases = 0;
			for (int bits = 0; bits < 16; ++bits)
			{
				const bool result = LedShadowCapUsesSavedAmbient((bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0, (bits & 8) != 0, 0.0, 0.0);
				trueCases += result ? 1 : 0;
				Assert::IsFalse(LedShadowCapUsesSavedAmbient((bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0, (bits & 8) != 0, 0.2, 0.3));
			}
			Assert::AreEqual(1, trueCases, L"exactly one boolean combination is the stale case");
			// It is the negation of the host's gate for its given-back frames: with appearance acting it is never true.
			Assert::IsFalse(LedShadowCapUsesSavedAmbient(AppearanceStage::AmbientAdaptGivenBack(true, true), false, false, false, 0.0, 0.0),
				L"appearance acting: ambient_adapt is not given back");
			Assert::IsTrue(LedShadowCapUsesSavedAmbient(AppearanceStage::AmbientAdaptGivenBack(true, false), false, false, false, 0.0, 0.0),
				L"appearance idle with the replacement configured: given back");
		}

		// CF1-G7b residual (gate G1 MUST-5): the stale LED shadow cap is LISTED, never silent: the catalog row is engaged with its id and
		// reason while it lasts and released otherwise, it has a plain sentence for Ctrl+I / the notice, and the host syncs it per frame
		// (read as text inside CollectFrameHooks; a missing file FAILS).
		TEST_METHOD(AmbientAdaptLedShadowCapSavedIsListedWhileItLasts)
		{
			const FallbackCatalog::Decision on = FallbackCatalog::AmbientAdaptLedShadowCapSaved(true);
			Assert::IsTrue(on.engaged);
			Assert::AreEqual(std::string("room-light: LED shadow cap"), on.id);
			Assert::AreEqual(std::string("room-light: LED shadow cap uses saved ambient_adapt (off) while ambient_adapt is given back"), on.reason);
			Assert::IsTrue(std::string(FallbackPlainText::Sentence(on.id)).size() > 0, L"a plain sentence for the id");
			const FallbackCatalog::Decision off = FallbackCatalog::AmbientAdaptLedShadowCapSaved(false);
			Assert::IsFalse(off.engaged);
			Assert::AreEqual(std::string("room-light: LED shadow cap"), off.id);
			Assert::IsTrue(off.reason.empty());
			// The per-frame sync: inside the CollectFrameHooks body, fed by the exact-case function and this frame's appearance decision.
			const std::string core = ReadUp("src/VP-V/segments/CoreSegments.inl");
			const size_t begin = core.find("VpvHostAccess::CollectFrameHooks(");
			Assert::IsTrue(begin != std::string::npos);
			const size_t end = core.find("\n}", begin);
			Assert::IsTrue(end != std::string::npos);
			const std::string frame = core.substr(begin, end - begin);
			std::string compact;
			compact.reserve(frame.size());
			for (char ch : frame)
				if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') compact.push_back(ch);
			Assert::IsTrue(Has(compact, "h.SyncFallback(FallbackCatalog::AmbientAdaptLedShadowCapSaved(AppearanceStage::LedShadowCapUsesSavedAmbient("),
				L"the row is synced per frame from LedShadowCapUsesSavedAmbient");
			Assert::IsTrue(Has(compact, "AppearanceStage::AmbientAdaptGivenBack(h.vpvSettings.ambientAdaptReplaced,h.dvStage.AppearanceDecision().active),"),
				L"AmbientAdaptGivenBack receives ambientAdaptReplaced and AppearanceDecision().active");
		}

		TEST_METHOD(SettingsPlumbingIsInPlace)
		{
			// 1. Default VpvRenderer::Fields contract: appearance is default-OFF, honour_l11 on, room cinema.
			const VpvRenderer::Fields defaults;
			Assert::IsFalse(defaults.appearance, L"appearance must default to false");
			Assert::IsTrue(defaults.appearanceHonourL11, L"appearanceHonourL11 must default to true");
			Assert::AreEqual(std::string("cinema"), defaults.appearanceRoom);
			Assert::IsFalse(defaults.ambientAdaptReplaced, L"ambientAdaptReplaced must default to false");

			// 2. Vpv::Organisation() card & lock contract (behavioral data inspection, not source-text grep):
			//    appearance_room is a Toggle/Combo control (b1402348a), never a free-form Text box.
			const Vpv::Card* appCard = nullptr;
			const Vpv::Card* roomCard = nullptr;
			for (const Vpv::Card& card : Vpv::Organisation())
			{
				if (std::strcmp(card.unit, "colour") == 0 && std::strcmp(card.id, "appearance") == 0)
					appCard = &card;
				if (std::strcmp(card.unit, "colour") == 0 && std::strcmp(card.id, "room") == 0)
					roomCard = &card;
			}
			Assert::IsNotNull(appCard, L"colour.appearance card must exist in Vpv::Organisation()");
			Assert::IsNotNull(roomCard, L"colour.room card must exist in Vpv::Organisation()");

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
			Assert::IsTrue(roomCard->lock.kind == Vpv::LockKind::ReplacedBy &&
				std::strcmp(roomCard->lock.masterKey, "appearance") == 0,
				L"ambient_adapt card must carry ReplacedBy lock keyed by appearance");

#if defined(_WIN64)
			// 3. Behavioral PostLoad + BuildPipelineSlotsPlan + per-frame AmbientAdaptGivenBack checks:
			{
				VpvRenderer::Fields active;
				active.appearance = true;
				active.appearanceStrength = 0.6;
				active.ambientAdapt = true;
				active.pipelineOriginalPathway = false;
				(void)VpvRendererSettings::PostLoad(active, false);
				Assert::IsTrue(active.ambientAdaptReplaced, L"active appearance must mark ambientAdaptReplaced");
				Assert::IsFalse(active.ambientAdapt, L"PostLoad forces stored ambientAdapt off while replaced");

				const OutputSegments::PipelineSlotsPlan plan = OutputSegments::BuildPipelineSlotsPlan(active);
				bool sawAmbientReplaced = false;
				for (const FallbackCatalog::Decision& fb : plan.fallbacks)
				{
					if (fb.id == "ambient_adapt: replaced by appearance")
						sawAmbientReplaced = fb.engaged;
				}
				Assert::IsTrue(sawAmbientReplaced, L"BuildPipelineSlotsPlan must emit engaged ambient_adapt replacement");

				// Per-frame give-back when appearance does not act on a frame (e.g. LUT before):
				const bool givenBack = AppearanceStage::AmbientAdaptGivenBack(active.ambientAdaptReplaced, false);
				Assert::IsTrue(givenBack);
				Assert::IsFalse(FallbackCatalog::AmbientAdaptReplaced(active.ambientAdaptReplaced && !givenBack).engaged,
					L"per-frame sync releases ambient_adapt replacement when appearance is idle");
			}

			// Mandatory in-test negative controls: strength == 0.0 or Original pathway must NOT replace ambient_adapt.
			for (const bool origPathway : { false, true })
			{
				VpvRenderer::Fields inactive;
				inactive.appearance = true;
				inactive.appearanceStrength = origPathway ? 0.6 : 0.0;
				inactive.ambientAdapt = true;
				inactive.pipelineOriginalPathway = origPathway;
				(void)VpvRendererSettings::PostLoad(inactive, false);
				Assert::IsFalse(inactive.ambientAdaptReplaced,
					L"negative control: strength=0 or Original pathway must not mark ambientAdaptReplaced");
				if (!origPathway)
					Assert::IsTrue(inactive.ambientAdapt, L"negative control: strength=0 preserves user ambientAdapt=true");
			}
#endif
		}
	};
}
