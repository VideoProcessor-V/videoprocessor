// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct VpvPreparedAnalysisOwnerCandidate
{
	bool originalPathway = true;
	bool havePublished = false;
	std::string sourceRange;
	uint8_t drawNominalRange = 0; // FileFrameTiming::kNominalRangeUnknown
	uint64_t currentGen = 0;
	uint64_t currentFormatKey = 0;
};

// Pure-CPU owner-candidate resolution shared by PrepareFrameAnalysis and unit tests:
//   1. Direct matchedIdx from VpvAnalysisCacheRegistry::Lookup (if in bounds).
//   2. Sole active host when candidates.size() == 1.
//   3. Unique disambiguation across multiple hosts by:
//      (currentGen, currentFormatKey) -> currentGen -> currentFormatKey.
// Returns nullptr when ambiguous or no candidate matches.
template <typename CandidateT>
inline const CandidateT* VpvResolvePreparedAnalysisOwner(
	const std::vector<CandidateT>& candidates,
	size_t matchedIdx,
	uint64_t generation,
	uint64_t stateFormatKey)
{
	if (matchedIdx < candidates.size())
		return &candidates[matchedIdx];
	if (candidates.size() == 1)
		return &candidates[0];
	auto findUnique = [&](auto&& pred) -> const CandidateT*
	{
		const CandidateT* hit = nullptr;
		size_t count = 0;
		for (const CandidateT& c : candidates)
		{
			if (pred(c))
			{
				hit = &c;
				if (++count > 1)
					return nullptr;
			}
		}
		return count == 1 ? hit : nullptr;
	};
	const CandidateT* matched = nullptr;
	if (generation != 0 && stateFormatKey != 0)
		matched = findUnique([&](const CandidateT& c) { return c.currentGen == generation && c.currentFormatKey == stateFormatKey; });
	if (!matched && generation != 0)
		matched = findUnique([&](const CandidateT& c) { return c.currentGen == generation; });
	if (!matched && stateFormatKey != 0)
		matched = findUnique([&](const CandidateT& c) { return c.currentFormatKey == stateFormatKey; });
	return matched;
}
