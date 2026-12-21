// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <string>

// Pure-CPU enum vocabulary and string parse/format helpers shared by InterpolationPolicy.h
// and VpvRendererFields.h without pulling in DejudderPolicy.h / Windows.h. Pure C++14.
namespace InterpolationPolicy
{
	enum class Mode { Off, Auto, Always };
	enum class Fallback { Hold, Blend };            // where vectors are untrusted
	enum class SourceClass { Legacy, Measured };    // the film / video classification

	inline Mode ParseMode(const std::string& v)
	{
		return v == "auto" ? Mode::Auto : v == "always" ? Mode::Always : Mode::Off;
	}
	inline const char* Name(Mode m)
	{
		return m == Mode::Auto ? "auto" : m == Mode::Always ? "always" : "off";
	}
	inline Fallback ParseFallback(const std::string& v) { return v == "blend" ? Fallback::Blend : Fallback::Hold; }
	inline const char* Name(Fallback f) { return f == Fallback::Blend ? "blend" : "hold"; }

	// Film grain (owner 2026-10-17: grain is never averaged away; docs/audit/grain-audit-2026-10-17.md):
	// preserve = only the low band of the warped pair is blended by phase, the high band comes from
	// the nearer frame (Catmull-Rom), energy-matched per 16x16 block; blend = the pre-2026-10-17
	// bidirectional blend of the whole signal (byte for byte).
	enum class Grain { Preserve, Blend };
	inline Grain ParseGrain(const std::string& v) { return v == "blend" ? Grain::Blend : Grain::Preserve; }
	inline const char* Name(Grain g) { return g == Grain::Blend ? "blend" : "preserve"; }
	inline SourceClass ParseSourceClass(const std::string& v)
	{
		return v == "measured" ? SourceClass::Measured : SourceClass::Legacy;
	}
	inline const char* Name(SourceClass c) { return c == SourceClass::Measured ? "measured" : "legacy"; }
}
