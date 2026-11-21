// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// CE lane A: the camera-late status wording, ONE pure function that every consumer status line calls (no silent fallbacks: a
// consumer that wanted the camera but ran today's output says so). Camera-type-free. Late = false gives an empty string, so a
// line without the camera reads exactly as it did before the camera existed. C++14.

#include <cstdint>
#include <string>

namespace VpRepair
{
	enum class CameraLateLine : uint8_t
	{
		DebandSuffix,    // appended inside the "VP deband: ..." line
		TextureSuffix,   // appended inside the "Texture restore: ..." line
		GrainLine        // its own line: "grain: camera late (...)"
	};

	// `frames` is used by GrainLine only (the late-frame count shown in the line).
	inline std::string CameraLateStatusText(CameraLateLine line, bool late, int64_t frames = 0)
	{
		if (!late)
			return std::string();
		switch (line)
		{
		case CameraLateLine::DebandSuffix: return "; camera late, today's vectors";
		case CameraLateLine::TextureSuffix: return ", camera late (today's vectors)";
		case CameraLateLine::GrainLine: return "grain: camera late (uncompensated map, " + std::to_string(frames) + " frames)";
		}
		return std::string();
	}
}
