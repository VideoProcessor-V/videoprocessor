// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/lib/IntentInterpreterObserver.h>
#include <VP-V/core/lib/RetiredChoiceNotice.h>
#include <VP-V/modules/colour/appearance/RoomLight.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/drive/led_compensation/LedIntentMethods.h>
#include <VP-V/modules/motion/consumers/IntentMotionMethods.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <cstring>
#include <fstream>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// CF-C AMBIENT (owner 2026-11-12 + 2026-12-05 10:18; p3-audit\cf-c-spec.md "Job AMBIENT"): ambient_adapt is retired. A
// saved `ambient_adapt = on` loads, runs with no black lift (the render target black is the owner's sdr_black_nits
// exactly) and raises ONE visible notice through RetiredChoice; the one sensor filter is fed whenever appearance OR
// led_protect needs room_light. The LED cap's ambient term itself is RoomLightLedCapTests.cpp (kept apart so these tests
// still build and fail on the base, where that symbol does not exist). Pure CPU (the compiled LED / motion intent
// consumers, no GPU).
namespace VideoProcessorTest
{
	namespace
	{
		// Parses one named profile (the parser alone: Config never opened the file) and runs PostLoad, as the renderer does.
		VpvRenderer::Fields ParseCinema(const std::string& body)
		{
			VpvTestSupport::ScopedTempFile file(VpvTestSupport::UniqueTempPath("vpv_cfc_ambient", ".cfg"));
			{
				std::ofstream out(file.path, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open(), L"CF-C AMBIENT: failed to write the fixture");
				out << "[vprenderer.Cinema]\n" << body;
			}
			ConfigFile config;
			Assert::IsTrue(config.Load(file.path, ConfigFile::ReadPolicy::Fresh), L"CF-C AMBIENT: the fixture loads");
			VpvRenderer::Fields fields;
			VpvRendererSettings::ReadProfile(config, "vprenderer.cinema", "Cinema", false, fields);
			(void)VpvRendererSettings::PostLoad(fields, false);
			return fields;
		}
	}

	TEST_CLASS(AmbientRetiredTests)
	{
	public:
		// The one sensor filter is fed (roomLightFeed) whenever appearance OR led_protect needs room_light, never on the
		// Original pathway. Fails on base: roomLightFeed was appearance only, so led_protect alone left the cap unfed.
		BEGIN_TEST_METHOD_ATTRIBUTE(RoomLightFeedRunsForAppearanceOrLedProtect)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RoomLightFeedRunsForAppearanceOrLedProtect)
		{
			auto feedFor = [](bool appearance, BlackIntentMode black, bool original)
			{
				VpvRenderer::Fields s;
				s.appearance = appearance;
				s.intentBlack = black;
				s.pipelineOriginalPathway = original;
				Vpv::LedIntentState led;
				Vpv::LedIntent::ConfigureAmbient(led, s);
				return led.roomLightFeed;
			};
			Assert::IsTrue(feedFor(false, BlackIntentMode::LedProtect, false), L"led_protect alone feeds the room_light filter");
			Assert::IsTrue(feedFor(true, BlackIntentMode::Off, false), L"appearance alone still feeds it");
			Assert::IsTrue(feedFor(true, BlackIntentMode::LedProtect, false), L"both feed it");
			Assert::IsFalse(feedFor(false, BlackIntentMode::Report, false), L"negative control: report needs no room light");
			Assert::IsFalse(feedFor(false, BlackIntentMode::Off, false), L"negative control: nothing needs room light");
			Assert::IsFalse(feedFor(false, BlackIntentMode::LedProtect, true), L"Original pathway: never fed (led_protect)");
			Assert::IsFalse(feedFor(true, BlackIntentMode::Off, true), L"Original pathway: never fed (appearance)");
		}

		// A profile that still holds ambient_adapt = on (parsed without Config ever opening it) loads, reads exactly as the
		// defaults, renders to the owner's black with no lift even at a displayed cut in a lit room, and raises exactly ONE
		// visible notice naming ambient_adapt (RetiredChoice -> FallbackCatalog "retired setting value"); re-parsing adds
		// none. Negative control: ambient_adapt = off raises no notice.
		// Fails on base: the parser reads ambient_adapt into a live switch (fingerprint differs), the LED intent lifts the
		// target black at the cut, and RetiredChoice has no ambient_adapt row (no notice).
		BEGIN_TEST_METHOD_ATTRIBUTE(SavedAmbientAdaptOnRunsWithoutLiftAndRaisesOneNotice)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SavedAmbientAdaptOnRunsWithoutLiftAndRaisesOneNotice)
		{
			RetiredChoice::ResetSessionForTests();
			Assert::IsTrue(RetiredChoice::SessionCount() == 0, L"the session starts with no notice");
			const RetiredChoice::Migration* migration = RetiredChoice::Find("ambient_adapt", "on");
			Assert::IsNotNull(migration, L"ambient_adapt = on is a retired choice");
			Assert::AreEqual(std::string("off"), std::string(migration->newValue), L"ambient_adapt = on runs as off");
			Assert::IsNull(RetiredChoice::Find("ambient_adapt", "off"), L"negative control: off is not a retired choice");

			// Negative control: off loads quietly.
			(void)ParseCinema("ambient_adapt: off\n");
			Assert::IsTrue(RetiredChoice::SessionCount() == 0, L"negative control: ambient_adapt = off raised a notice");

			// The retired keys do nothing: the effective settings equal the defaults'. The settings fingerprint without the live
			// terms is used (includeLive false): the live terms carry the profile's raw key=value text, which names any key.
			const std::string defaults = VpvRendererSettings::Fingerprint(ParseCinema(""), false);
			const std::string retired = VpvRendererSettings::Fingerprint(ParseCinema("ambient_adapt: on\nambient_adapt_strength: 0.5\n"), false);
			Assert::AreEqual(defaults, retired, L"a saved ambient_adapt = on (and its strength) must read as the defaults");
			Assert::AreNotEqual(defaults, VpvRendererSettings::Fingerprint(ParseCinema("ambient_screen_reflect: 0.03\n"), false),
				L"negative control: a kept [ambient] key away from its default still changes the fingerprint");

			RetiredChoice::ResetSessionForTests();
			VpvRenderer::Fields fields = ParseCinema("ambient_adapt: on\nambient_adapt_strength: 1\n");
			Assert::IsTrue(RetiredChoice::SessionCount() == 1, L"exactly one notice for ambient_adapt = on");
			const std::string text = RetiredChoice::SessionText();
			Assert::IsTrue(text.find("ambient_adapt") != std::string::npos, L"the notice names ambient_adapt");
			const FallbackCatalog::Decision shown = FallbackCatalog::RetiredSettingValues(text);
			Assert::IsTrue(shown.engaged && shown.reason.find("ambient_adapt") != std::string::npos,
				L"the notice is the visible \"retired setting value\" entry naming ambient_adapt");
			(void)ParseCinema("ambient_adapt: on\n");
			Assert::IsTrue(RetiredChoice::SessionCount() == 1 && RetiredChoice::SessionText() == text,
				L"re-parsing the same profile raised a second notice");

			// It runs with no lift. The rig is able to lift: the shot observer runs (intent_content keeps it awake, an idle
			// observer would display no cut), the room is lit (a veil far above the owner's black) and the frame is a
			// displayed cut, where a lift would be taken at once.
			fields.intentContent = true;
			const double ownerBlackNits = 0.05;
			const double roomLux = 100.0;
			Vpv::LedIntentState led;
			Vpv::MotionIntentState motion;
			Vpv::IntentMotion::Configure(motion, fields, nullptr);
			Vpv::LedIntent::ConfigureAmbient(led, fields);
			led.ambientFilter.AddReading(roomLux, 0.0);
			Assert::IsTrue(led.ambientFilter.Valid() && led.ambientFilter.SmoothedLux() > 0.0, L"premise: the sensor filter tracks the room");
			Assert::IsTrue(RoomLight::VeilNits(led.ambientFilter.SmoothedLux(), fields.ambientScreenReflect, fields.ambientMaxBlackNits) >
				ownerBlackNits, L"premise: the room veil is above the owner's black");
			motion.intentInterpreter->ObserveGrid(1, ContentIntent::LumaGrid(), IntentInterpreter::FrameContext());
			const double black = Vpv::LedIntent::TargetBlackNits(led, motion, ownerBlackNits, 1);
			Assert::AreEqual(uint64_t(1), motion.intentInterpreter->DisplayedCuts(), L"premise: the frame is a displayed cut");
			Assert::IsTrue(std::memcmp(&black, &ownerBlackNits, sizeof(double)) == 0,
				(L"the render target black must be the owner's black bit for bit; got " + std::to_wstring(black)).c_str());
			RetiredChoice::ResetSessionForTests();
		}
	};
}
