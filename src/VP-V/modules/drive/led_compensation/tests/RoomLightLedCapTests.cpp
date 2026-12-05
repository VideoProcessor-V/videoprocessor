// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/colour/appearance/RoomLight.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/drive/led_compensation/LedIntentMethods.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// CF-C AMBIENT (owner 2026-11-12 + 2026-12-05 10:18; p3-audit\cf-c-spec.md "Job AMBIENT"): the LED shadow cap's ambient
// term is read from the room_light record (product 33), no longer from ambient_adapt's applied black. Pure CPU.
namespace VideoProcessorTest
{
	namespace
	{
		// A valid, tracking room_light record at `lux`.
		RoomLight::Record Tracking(double lux)
		{
			RoomLight::Record r;
			r.smoothedLux = lux;
			r.valid = true;
			r.seq = 1;
			return r;
		}
	}

	TEST_CLASS(RoomLightLedCapTests)
	{
	public:
		// The LED shadow cap's ambient term (contract: ledProtect && valid && !lost ? max(0, VeilNits) : 0, sent only when it
		// exceeds the display black). Every expected value is derived from RoomLight::VeilNits with the [ambient] defaults.
		// Fails on base: LedIntent::RoomLightAmbientBlackNits does not exist (the cap read ambient_adapt's applied black).
		BEGIN_TEST_METHOD_ATTRIBUTE(RoomLightAmbientBlackNitsFollowsTheRecordOnlyForLedProtect)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RoomLightAmbientBlackNitsFollowsTheRecordOnlyForLedProtect)
		{
			const VpvRenderer::Fields defaults;
			const double reflect = defaults.ambientScreenReflect;
			const double maxBlack = defaults.ambientMaxBlackNits;
			// A lit room: 40 lux at the default reflect is a veil well above a 0.05-nit display black (premise checked).
			const RoomLight::Record lit = Tracking(40.0);
			const double veil = RoomLight::VeilNits(lit.smoothedLux, reflect, maxBlack);
			const double displayBlack = 0.05;
			Assert::IsTrue(veil > displayBlack, L"premise: the lit room's veil is above the display black");

			Assert::AreEqual(veil, Vpv::LedIntent::RoomLightAmbientBlackNits(lit, reflect, maxBlack, displayBlack, true), 0.0,
				L"led_protect, a valid record, veil above the display black: the term is the veil");
			Assert::AreEqual(0.0, Vpv::LedIntent::RoomLightAmbientBlackNits(lit, reflect, maxBlack, displayBlack, false), 0.0,
				L"negative control: led_protect off sends no ambient term");

			// The record states: a held (sensor briefly gone) reading is still a reading; lost and invalid are none.
			RoomLight::Record held = lit;
			held.holding = true;
			Assert::AreEqual(veil, Vpv::LedIntent::RoomLightAmbientBlackNits(held, reflect, maxBlack, displayBlack, true), 0.0,
				L"a held record (valid, not lost) still gives the veil");
			RoomLight::Record lost = lit;
			lost.lost = true;
			Assert::AreEqual(0.0, Vpv::LedIntent::RoomLightAmbientBlackNits(lost, reflect, maxBlack, displayBlack, true), 0.0,
				L"a lost record gives no ambient term");
			RoomLight::Record invalid = lit;
			invalid.valid = false;
			Assert::AreEqual(0.0, Vpv::LedIntent::RoomLightAmbientBlackNits(invalid, reflect, maxBlack, displayBlack, true), 0.0,
				L"an invalid record gives no ambient term");
			Assert::AreEqual(0.0, Vpv::LedIntent::RoomLightAmbientBlackNits(RoomLight::Record(), reflect, maxBlack, displayBlack, true),
				0.0, L"nothing published yet gives no ambient term");

			// Only above the display black: a veil at or below it raises nothing.
			Assert::AreEqual(0.0, Vpv::LedIntent::RoomLightAmbientBlackNits(lit, reflect, maxBlack, veil * 2.0, true), 0.0,
				L"a veil below the display black gives 0");
			Assert::AreEqual(0.0, Vpv::LedIntent::RoomLightAmbientBlackNits(lit, reflect, maxBlack, veil, true), 0.0,
				L"a veil equal to the display black gives 0 (it must exceed it)");

			// The cap (ambient_max_black_nits) is VeilNits' own: a very bright room returns the capped veil.
			const RoomLight::Record bright = Tracking(1.0e6);
			const double capped = RoomLight::VeilNits(bright.smoothedLux, reflect, maxBlack);
			Assert::AreEqual(maxBlack, capped, 0.0, L"premise: the bright room's veil is at the cap");
			Assert::AreEqual(capped, Vpv::LedIntent::RoomLightAmbientBlackNits(bright, reflect, maxBlack, displayBlack, true), 0.0,
				L"a bright room's term is the capped veil");
		}
	};
}
