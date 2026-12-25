// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Automatic calibration (docs/calibration/AUTO-CALIBRATION.md): the
// [calibration] section. A plain application section, not a profile. Every
// key has a control on the Config app's Calibration page (the schema-driven
// coverage test, ConfigEditorWindowTests, lists these rules).
//
// Nothing here is a frame rate, refresh rate or resolution: the patch window
// is a share of the screen area, settle times are display physics (seconds),
// and the meter's refresh mode is measured by the meter unless set.

#include <string>
#include <vector>

class ConfigFile;
namespace ConfigSchema
{
	struct KeyRule;
}

namespace Calibration
{
	constexpr const char* CONFIG_SECTION = "calibration";

	enum class DisplayKind
	{
		Projector,
		Lcd,
		Oled,
		Other,
	};

	enum class RefreshMode
	{
		Auto,        // the meter measures the display's refresh itself
		Refresh,     // -Y r
		NonRefresh,  // -Y n
	};

	enum class PlanChoice
	{
		Quick,
		Cube5,
		Standard,
		Cube13,
		Thorough,
	};

	enum class TargetTransferChoice
	{
		Bt1886,
		Gamma,
	};

	struct CalibrationSettings
	{
		std::string argyllPath;            // "" = search (PATH, the usual install folders)
		std::string meterModel = "auto";   // MeterCatalog id; auto = from spotread's instrument list; simulated = a dry run
		int meterPort = 0;                 // spotread -c; 0 = the first instrument found
		std::string displayType;           // spotread -y; "" = the model's default
		std::string spectralCorrection;    // .ccss / .ccmx path; "" = none
		RefreshMode refreshMode = RefreshMode::Auto;
		DisplayKind displayKind = DisplayKind::Projector;
		std::string displayName;           // run folder name; "" = from the output monitor
		PlanChoice plan = PlanChoice::Standard;
		double patchWindowPercent = 0.0;   // share of the screen area; 0 = from the display kind
		double backgroundPercent = 0.0;    // the surround of a windowed patch (signal %)
		int settleMs = 0;                  // 0 = from the display kind (plus the measured latency)
		int nearBlackMaxReads = 4;
		double repeatTolerancePercent = 1.0;
		int readTimeoutSeconds = 60;
		int warmupMinutes = 30;
		int driftInterval = 50;
		TargetTransferChoice targetTransfer = TargetTransferChoice::Bt1886;
		double targetGamma = 2.4;
		double targetWhitePercent = 100.0;
		int lutSize = 33;
		bool verifyAfter = true;

		// Phase 2 (docs/agent-reports/calibration-phase2.md).
		// Real-meter transcripts saved in the test-data script format.
		bool recordTranscripts = false;
		std::string transcriptFolder;      // "" = <vp>\luts\calibration\transcripts
		// Dynamic Drive (LED) characterisation run.
		int ledFluxStep = 5;               // LPW1 step of the flux sweep (both directions)
		int ledDwellMs = 3000;             // after each LPW1 change, before the readings
		int ledReadsPerLevel = 2;          // white readings per LPW1 level
		int ledCntrSweepMax = 74;          // the highest CNTR of the sweep (clamped to the profile)
		int ledCntrDwellMs = 1500;         // after each CNTR change
		std::string ledSensorPort;         // fast light sensor for latency / settle ("" = not measured)
		int ledSensorBaud = 115200;
		int ledStepRepeats = 3;            // step responses per direction
		// HDR (PQ) verify run.
		double hdrVerifySourcePeak = 1000.0;  // the BT.2390 model's source peak when VP's curve is unknown
		std::string hdrVerifyToneCurve = "vp"; // vp (VP's own, else bt2390), bt2390, none
	};

	inline const char* ToString(DisplayKind kind)
	{
		switch (kind)
		{
		case DisplayKind::Projector: return "projector";
		case DisplayKind::Lcd: return "lcd";
		case DisplayKind::Oled: return "oled";
		default: return "other";
		}
	}

	inline const char* ToString(PlanChoice plan)
	{
		switch (plan)
		{
		case PlanChoice::Quick: return "quick";
		case PlanChoice::Cube5: return "cube5";
		case PlanChoice::Cube13: return "cube13";
		case PlanChoice::Thorough: return "thorough";
		default: return "standard";
		}
	}

	// The window a display kind needs when patch_window_percent is 0: a
	// projector shows full field (no ABL, the meter faces the screen); an LCD
	// with local dimming and an OLED with ABL need a window so the patch
	// light does not depend on the patch area.
	inline double DefaultWindowPercent(DisplayKind kind)
	{
		switch (kind)
		{
		case DisplayKind::Projector: return 100.0;
		case DisplayKind::Lcd: return 18.0;
		case DisplayKind::Oled: return 10.0;
		default: return 18.0;
		}
	}

	inline double EffectiveWindowPercent(const CalibrationSettings& s)
	{
		return s.patchWindowPercent > 0.0 ? s.patchWindowPercent : DefaultWindowPercent(s.displayKind);
	}

	const std::vector<ConfigSchema::KeyRule>& ConfigRules();
	bool OwnsSection(const std::string& section);
	bool ValidateConfig(const ConfigFile& config, std::string& error);
	// Runtime validation per Owner rule (2026-12-24): unknown keys emit a warning and continue.
	bool ValidateConfigForRuntime(const ConfigFile& config, std::vector<std::string>& warnings, std::string& error);
	// Defaults for absent keys. Values are validated by ConfigRules first (an
	// invalid file never reaches here); an unparsable value keeps its default.
	CalibrationSettings ReadSettings(const ConfigFile& config);
}
