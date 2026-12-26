// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SW-DRIVE SCO-D-6 (owner OQ-3, 2026-12-05: YES): the pinned contract (sw-drive-spec, "Blue (production) rows and
// pinned contract"):
//   std::string LedDrive::BringToKnownState(IProjectorDriver&, int ledCeiling, bool resetDimMode = false,
//       bool alwaysSetContrast = false, int* preVpLight = nullptr)
//     stores the light the projector reported before VP changed it (ReadState().lightKnown ? light : -1);
//   struct LedDrive::RestoreChoice { int level; bool preVpKnown; std::string status; };
//   RestoreChoice LedDrive::ChooseRestoreLevel(int preVpLight, int ledCeiling):
//     preVpLight >= 0 -> { preVpLight, true, "" }
//     else            -> { ledCeiling, false, "restored to led_ceiling (pre-VP level unknown)" }.
// RED at the base: neither the fifth BringToKnownState parameter nor ChooseRestoreLevel / RestoreChoice exist (the
// file does not compile there; the train's red phase excludes it and records that as its red result).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/drive/projector_control/ProjectorDriver.h>

#include <functional>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		// A projector driver whose state follows what it is sent, like the projector: ReadState reports the LED
		// level last set (the initial level before any), so a read taken after VP's own LPW1 would report
		// led_ceiling, not the level before VP. Every call is recorded in order.
		class RecordingDriver final : public LedDrive::IProjectorDriver
		{
		public:
			RecordingDriver(bool lightKnownIn, int lightIn) : lightKnown(lightKnownIn), light(lightIn) {}

			const char* Protocol() const override { return "test"; }
			bool Open(std::string&) override { return true; }
			LedDrive::LightRange QueryLightRange() override
			{
				calls.push_back("QueryLightRange");
				return LedDrive::LightRange();
			}
			LedDrive::ProjectorState ReadState() override
			{
				calls.push_back("ReadState");
				LedDrive::ProjectorState state;
				state.lightKnown = lightKnown;
				state.light = lightKnown ? light : 0;
				state.contrastKnown = true;
				state.contrast = 50;
				return state;
			}
			void SetLight(int level) override
			{
				calls.push_back("SetLight " + std::to_string(level));
				light = level;
			}
			bool SetLightNow(int level, int) override
			{
				calls.push_back("SetLightNow " + std::to_string(level));
				light = level;
				return true;
			}
			bool SetContrast(int value) override
			{
				calls.push_back("SetContrast " + std::to_string(value));
				return true;
			}
			bool SendNow(const std::string& mnemonic, int value, int) override
			{
				calls.push_back("SendNow " + mnemonic + " " + std::to_string(value));
				return true;
			}
			void Close() override {}
			LedDrive::DriverStatus Status() const override { return LedDrive::DriverStatus(); }

			std::vector<std::string> calls;

		private:
			bool lightKnown;
			int light;
		};

		size_t IndexOf(const std::vector<std::string>& calls, const std::string& call)
		{
			for (size_t i = 0; i < calls.size(); ++i)
				if (calls[i] == call)
					return i;
			return calls.size();
		}

		struct ChoiceRow
		{
			int preVp;
			int ceiling;
			int level;
			bool known;
			const char* status;
		};

		// The contract's table, by its two branches (preVpLight >= 0 / < 0), at both ends of each: a level of 0 is a
		// real level (>= 0), a level above led_ceiling is still the projector's own (restored as it was), and any
		// negative value is "unknown".
		const ChoiceRow kRows[] = {
			{ 120, 255, 120, true, "" },
			{ 0, 255, 0, true, "" },
			{ 255, 200, 255, true, "" },
			{ 60, 180, 60, true, "" },
			{ -1, 255, 255, false, "restored to led_ceiling (earlier light level before VP is unknown with read-back off)" },
			{ -1, 180, 180, false, "restored to led_ceiling (earlier light level before VP is unknown with read-back off)" },
			{ -42, 200, 200, false, "restored to led_ceiling (earlier light level before VP is unknown with read-back off)" },
		};

		// The rows a chooser gets wrong (0 = it is the contract).
		int RowsWrong(const std::function<LedDrive::RestoreChoice(int, int)>& choose)
		{
			int wrong = 0;
			for (const ChoiceRow& row : kRows)
			{
				const LedDrive::RestoreChoice choice = choose(row.preVp, row.ceiling);
				const bool right = choice.level == row.level && choice.preVpKnown == row.known && choice.status == row.status;
				wrong += right ? 0 : 1;
			}
			return wrong;
		}
	}

	TEST_CLASS(LedRestoreLevelContractTests)
	{
	public:
		// Negative control (rule 14): the base's behaviour as a chooser (always led_ceiling, no status) gets the
		// known rows wrong, and so does a chooser that keeps the level but drops the status, so the table can fail.
		TEST_METHOD(ChooseRestoreLevelFollowsTheContractTable)
		{
			Assert::AreEqual(0, RowsWrong([](int preVp, int ceiling) { return LedDrive::ChooseRestoreLevel(preVp, ceiling); }),
				L"ChooseRestoreLevel must match the pinned table");
			const int alwaysCeiling = RowsWrong([](int, int ceiling)
				{
					LedDrive::RestoreChoice choice;
					choice.level = ceiling;
					choice.preVpKnown = false;
					choice.status = "";
					return choice;
				});
			Assert::IsTrue(alwaysCeiling >= 4, L"negative control: the base's always-led_ceiling restore fails every known row");
			const int silent = RowsWrong([](int preVp, int ceiling)
				{
					LedDrive::RestoreChoice choice;
					choice.level = preVp >= 0 ? preVp : ceiling;
					choice.preVpKnown = preVp >= 0;
					choice.status = "";
					return choice;
				});
			Assert::AreEqual(3, silent, L"negative control: an unknown level without the status line fails the 3 unknown rows");
		}

		// BringToKnownState reports the level the projector had BEFORE VP set led_ceiling. The recording driver's
		// state follows its LPW1, so a read after the takeover's SetLightNow(255) would give 255, not 137.
		TEST_METHOD(BringToKnownStateReportsTheLightBeforeTheTakeover)
		{
			RecordingDriver known(true, 137);
			int preVp = -999;   // a sentinel no branch of the contract writes
			LedDrive::BringToKnownState(known, 255, false, false, &preVp);
			Assert::AreEqual(137, preVp, L"the projector's own level before VP");
			const size_t read = IndexOf(known.calls, "ReadState");
			const size_t set = IndexOf(known.calls, "SetLightNow 255");
			Assert::IsTrue(read < known.calls.size() && set < known.calls.size(), L"the takeover reads, then sets led_ceiling");
			Assert::IsTrue(read < set, L"the level is read before VP changes it");
			// Negative control: this driver does report VP's level once set, so a read-after-set mutant would get 255.
			Assert::AreEqual(255, known.ReadState().light, L"negative control: after the takeover the driver reports 255");

			RecordingDriver unknown(false, 137);
			preVp = -999;
			LedDrive::BringToKnownState(unknown, 255, false, false, &preVp);
			Assert::AreEqual(-1, preVp, L"no read-back: the level before VP is unknown (-1)");

			// The default (nullptr) keeps the existing callers' behaviour: the same commands, nothing stored.
			RecordingDriver plain(true, 137);
			LedDrive::BringToKnownState(plain, 255);
			Assert::IsTrue(IndexOf(plain.calls, "SetLightNow 255") < plain.calls.size(), L"default call still sets led_ceiling");
		}

		// RA2-L4: idle restores while VP-V still drives must clamp known pre-VP light above led_ceiling
		// with a visible status note, while exit restores (ChooseRestoreLevel) stay unbounded.
		TEST_METHOD(ChooseIdleRestoreLevelClampsAboveCeilingWhileExitRestoreStaysUnbounded)
		{
			const std::string kClampStatus = "idle restore clamped to led_ceiling (pre-VP level above ceiling)";
			const std::string kUnknownStatus = "restored to led_ceiling (pre-VP level unknown)";

			struct IdleRow
			{
				int preVp;
				int ceiling;
				int expectedLevel;
				bool expectedKnown;
				const char* expectedStatus;
			};

			const IdleRow rows[] = {
				{ 100, 80, 80, true, kClampStatus.c_str() },
				{ 255, 80, 80, true, kClampStatus.c_str() },
				{ 81, 80, 80, true, kClampStatus.c_str() },
				{ 80, 80, 80, true, "" },
				{ 60, 80, 60, true, "" },
				{ 0, 80, 0, true, "" },
				{ -1, 80, 80, false, kUnknownStatus.c_str() },
				{ -42, 80, 80, false, kUnknownStatus.c_str() },
			};

			for (const IdleRow& row : rows)
			{
				const LedDrive::RestoreChoice choice = LedDrive::ChooseIdleRestoreLevel(row.preVp, row.ceiling);
				Assert::AreEqual(row.expectedLevel, choice.level, L"ChooseIdleRestoreLevel returned wrong level");
				Assert::AreEqual(row.expectedKnown, choice.preVpKnown, L"ChooseIdleRestoreLevel returned wrong preVpKnown");
				Assert::AreEqual(std::string(row.expectedStatus), choice.status, L"ChooseIdleRestoreLevel returned wrong status");
				Assert::IsTrue(choice.level <= row.ceiling, L"idle restore level must never exceed led_ceiling");
			}

			// Negative control on the exact same (100, 80) input: exit restore stays unbounded and silent,
			// proving ChooseIdleRestoreLevel actively enforces a distinct ceiling clamp contract.
			const LedDrive::RestoreChoice exitChoice = LedDrive::ChooseRestoreLevel(100, 80);
			Assert::AreEqual(100, exitChoice.level, L"negative control: ChooseRestoreLevel(100, 80) must stay unbounded at 100");
			Assert::IsTrue(exitChoice.preVpKnown, L"negative control: exit restore knows pre-VP level 100");
			Assert::IsTrue(exitChoice.status.empty(), L"negative control: exit restore has empty status for known level 100");
			const LedDrive::RestoreChoice idleChoice = LedDrive::ChooseIdleRestoreLevel(100, 80);
			Assert::AreNotEqual(exitChoice.level, idleChoice.level, L"idle clamp must diverge from unbounded exit restore");
			Assert::AreNotEqual(exitChoice.status, idleChoice.status, L"idle clamp must surface visible status");
		}
	};
}
