// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/SkeletonAcquire.h>

#include <cmath>
#include <memory>

namespace GrainSplit
{
	// Converts source analysis codes (native depth bits) to 8-bit codes: 255 / (2^depth - 1).
	// Single canonical definition shared by LevelGpu (P10gFacts.h) and LevelCpu (P10gCpu.h).
	// POD2-H1 / GLV-06 fix: 12-bit sources use 255/4095 (not 10-bit 255/1023), 8-bit sources use 255/255 = 1.0,
	// 16-bit sources use 255/65535; std::ldexp avoids integer bit-shift UB while out-of-range depths fall back to 10-bit.
	inline double CodeToEightBitOf(int sourceBits)
	{
		const int bits = (sourceBits >= 1 && sourceBits <= 16) ? sourceBits : 10;
		return 255.0 / (std::ldexp(1.0, bits) - 1.0);
	}

	namespace LevelGpu
	{
		using GrainSplit::CodeToEightBitOf;

		// Metadata carried on kP10gGrainLevel GPU AcquireResult via textureSet tag + keepAlive (same idiom as P3FieldFill.h).
		struct P10gFacts
		{
			int sourceBits = 10;
			int blockPx = 16;
			int originPx[2] = { 0, 0 };   // B2: block lattice origin in plane pixels (0,0 = plane-anchored; crop = rect origin)
			double codeToEightBit = 255.0 / 1023.0;
			std::shared_ptr<void> textureKeepAlive;
		};

		inline const void* P10gFactsTag()
		{
			static const char tag = 0;
			return &tag;
		}

		inline const P10gFacts* FactsOf(const VpSkeleton::AcquireResult& r)
		{
			return r.Ok() && r.gpu.textureSet == P10gFactsTag()
				? static_cast<const P10gFacts*>(r.gpu.keepAlive.get())
				: nullptr;
		}
	}
}
