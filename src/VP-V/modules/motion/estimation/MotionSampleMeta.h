// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Pure C++14 motion-sample metadata contract shared across motion estimation and consumers
// (Temporal Detail, SigmaDelta, diagnostics). Strictly zero GPU / libplacebo / Windows headers.

#include <cstdint>

namespace VpMotion
{
	enum class MotionSourceKind : uint8_t
	{
		None = 0,
		P3Matcher = 1,
		P2NvofResampled = 2,
		CpuFallback = 3
	};

	enum class MotionStreamId : uint8_t
	{
		Shared = 0,
		Camera = 1
	};

	struct MotionSampleMeta
	{
		MotionSourceKind source = MotionSourceKind::None;
		MotionStreamId stream = MotionStreamId::Shared;
		uint64_t seq = 0;
		uint64_t pairFrom = 0;
		uint64_t pairTo = 0;
		uint64_t fieldEra = 0;
		int gridW = 0;
		int gridH = 0;
		double blockSizeX = 0.0;
		double blockSizeY = 0.0;
		double scaleToSourcePxX = 1.0;
		double scaleToSourcePxY = 1.0;
		bool hasOppositeField = false;
		bool hasFbError = false;
		bool hasFrameTrust = false;
		const char* reason = "";
	};
}
