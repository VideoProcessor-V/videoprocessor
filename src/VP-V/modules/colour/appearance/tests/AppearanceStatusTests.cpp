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
#endif
#include "../../../../tests/SettingsTestSupport.h"

#include <cstring>
#include <fstream>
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

			// The wiring: both per-render-cycle consumers and the fallback row use the per-frame appearance decision
			// (3c relocated the bodies out of LedIntentMethods.inl / IntentMotionMethods.inl into compiled .cpp + LvrHostAccess.inl).
			const std::string hostAccess = ReadUp("src/VP-V/host/LvrHostAccess.inl");
			Assert::IsTrue(Has(hostAccess, "Vpv::LedIntent::ConfigureAmbient(vpv.led.intent, activeSettings, dvStage.AppearanceDecision().active);"));
			Assert::IsTrue(Has(hostAccess, "Vpv::IntentMotion::Configure(vpv.motion.intent, activeSettings, contentIntent.get(), dvStage.AppearanceDecision().active);"));
			const std::string intent = ReadUp("src/VP-V/modules/drive/led_compensation/LedIntentMethods.cpp");
			Assert::IsTrue(Has(intent, "ambient.enabled = AppearanceStage::AmbientAdaptOn(s.ambientAdapt, s.ambientAdaptReplaced, appearanceActive);"));
			const std::string motion = ReadUp("src/VP-V/modules/motion/consumers/IntentMotionMethods.cpp");
			Assert::IsTrue(Has(motion, "switches.ambient = AppearanceStage::AmbientAdaptOn(s.ambientAdapt, s.ambientAdaptReplaced, appearanceActive);"));
			const std::string core = ReadUp("src/VP-V/segments/CoreSegments.inl");
			Assert::IsTrue(Has(core, "AppearanceStage::AmbientAdaptGivenBack(activeSettings.ambientAdaptReplaced, dvStage.AppearanceDecision().active)"),
				L"the AmbientAdaptReplaced fallback is synced per frame");
			Assert::IsTrue(Has(core, "SyncFallback(FallbackCatalog::AmbientAdaptReplaced(activeSettings.ambientAdaptReplaced &&"));
		}

		// CF1-G7b: the per-frame decision sits where it runs every frame. The AmbientAdaptReplaced fallback row is synced INSIDE the
		// per-frame CollectFrameHooks body (not only at the settings seam, which runs when settings change), and the two intent
		// consumers take ambient_adapt back inside their own per-render-cycle methods. Each needle is searched only within its
		// function body (a stray copy elsewhere does not satisfy it), and the sources are read line-ending-proof. A missing file FAILS.
		TEST_METHOD(AmbientAdaptReturnsWhenAppearanceStopsActing)
		{
			auto body = [](const std::string& text, const char* signature, const char* closeToken = "\n}\n")
			{
				const size_t begin = text.find(signature);
				Assert::IsTrue(begin != std::string::npos, (std::wstring(L"function found: ") + std::wstring(signature, signature + std::strlen(signature))).c_str());
				const size_t end = text.find(closeToken, begin);
				Assert::IsTrue(end != std::string::npos, L"function end found");
				return text.substr(begin, end - begin);
			};
			const std::string core = ReadUp("src/VP-V/segments/CoreSegments.inl");
			const std::string frame = body(core, "LibplaceboVideoRenderer::Impl::CollectFrameHooks(");
			Assert::IsTrue(Has(frame, "SyncFallback(FallbackCatalog::AmbientAdaptReplaced(activeSettings.ambientAdaptReplaced &&"),
				L"the AmbientAdaptReplaced row is synced per frame");
			Assert::IsTrue(Has(frame, "AppearanceStage::AmbientAdaptGivenBack(activeSettings.ambientAdaptReplaced, dvStage.AppearanceDecision().active)"),
				L"from this frame's appearance decision");
			const std::string seam = body(core, "LibplaceboVideoRenderer::Impl::UpdatePipelineSlots(");
			Assert::IsFalse(Has(seam, "AmbientAdaptGivenBack"), L"the settings seam only states the configured replacement");
			const std::string hostAccess = ReadUp("src/VP-V/host/LvrHostAccess.inl");
			Assert::IsTrue(Has(body(hostAccess, "LibplaceboVideoRenderer::Impl::ConfigureIntentAmbient()", "\n"),
				"Vpv::LedIntent::ConfigureAmbient(vpv.led.intent, activeSettings, dvStage.AppearanceDecision().active);"));
			Assert::IsTrue(Has(body(hostAccess, "LibplaceboVideoRenderer::Impl::ConfigureIntentMotion()"),
				"Vpv::IntentMotion::Configure(vpv.motion.intent, activeSettings, contentIntent.get(), dvStage.AppearanceDecision().active);"));
			const std::string intent = ReadUp("src/VP-V/modules/drive/led_compensation/LedIntentMethods.cpp");
			Assert::IsTrue(Has(body(intent, "void ConfigureAmbient(", "\n\t\t}\n"),
				"ambient.enabled = AppearanceStage::AmbientAdaptOn(s.ambientAdapt, s.ambientAdaptReplaced, appearanceActive);"));
			const std::string motion = ReadUp("src/VP-V/modules/motion/consumers/IntentMotionMethods.cpp");
			Assert::IsTrue(Has(body(motion, "void Configure(", "\n\t\t}\n"),
				"switches.ambient = AppearanceStage::AmbientAdaptOn(s.ambientAdapt, s.ambientAdaptReplaced, appearanceActive);"));
		}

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
			const size_t begin = core.find("LibplaceboVideoRenderer::Impl::CollectFrameHooks(");
			Assert::IsTrue(begin != std::string::npos);
			const size_t end = core.find("\n}\n", begin);
			Assert::IsTrue(end != std::string::npos);
			const std::string frame = core.substr(begin, end - begin);
			Assert::IsTrue(Has(frame, "SyncFallback(FallbackCatalog::AmbientAdaptLedShadowCapSaved(AppearanceStage::LedShadowCapUsesSavedAmbient("),
				L"the row is synced per frame from LedShadowCapUsesSavedAmbient");
			Assert::IsTrue(Has(frame, "AppearanceStage::AmbientAdaptGivenBack(activeSettings.ambientAdaptReplaced, dvStage.AppearanceDecision().active),"));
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
