// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>
#include "SceneDetector12.h"

#include "AnalysisAxis10.h"
#include "VpFrameAnalysis.h"
#include <VP-V/core/Indicator.h>
#include <VP-V/modules/input/signal/DvTunnelTapLaw.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace Vpv
{
	// Out-of-class C++14 definitions for ODR-used static constexpr class constants.
	constexpr size_t SceneDetector12::kColumns;
	constexpr size_t SceneDetector12::kRows;
	constexpr size_t SceneDetector12::kHistogramBins;
	constexpr uint32_t SceneDetector12::kLumaBits;
	constexpr uint32_t SceneDetector12::kLumaLevels;
	constexpr uint32_t SceneDetector12::kLumaMax;
	constexpr uint32_t SceneDetector12::kBillLumaBits;
	constexpr uint32_t SceneDetector12::kScale10To12;
	constexpr uint16_t SceneDetector12::kImmediateSampleDiffThreshold12;
	constexpr uint16_t SceneDetector12::kSettlingSampleDiffThreshold12;
	constexpr uint32_t SceneDetector12::kSettlingAverageLumaDiffMax12;
	constexpr uint32_t SceneDetector12::kBroadSpatialAverageDiffMin12;
	constexpr uint32_t SceneDetector12::kHardCutAverageDiffMin12;
	constexpr uint16_t SceneDetector12::kDarkSampleMax12;
	constexpr uint32_t SceneDetector12::kNearBlackAverageMax12;
	constexpr size_t SceneDetector12::kHistogramBinWidth12;

	SceneDetector12::SceneDetector12()
		: m_previous{}
		, m_pendingHardCut{}
	{
	}

	SceneDetector12::Difference SceneDetector12::Compare(
		const Signature& a,
		const Signature& b,
		uint16_t threshold12)
	{
		Difference result;
		uint64_t totalDifference = 0;
		for (size_t i = 0; i < a.luma.size(); ++i)
		{
			const uint16_t difference = static_cast<uint16_t>(std::abs(
				static_cast<int>(a.luma[i]) - static_cast<int>(b.luma[i])));
			totalDifference += difference;
			if (difference >= threshold12)
				++result.changedSampleCount;
		}
		result.averageLumaDifference =
			static_cast<uint32_t>(totalDifference / a.luma.size());

		uint64_t intersection = 0;
		uint64_t total = 0;
		for (size_t i = 0; i < a.histogram.size(); ++i)
		{
			intersection += (std::min)(a.histogram[i], b.histogram[i]);
			total += b.histogram[i];
		}
		if (total > 0)
			result.histogramDistance = static_cast<uint32_t>(1000 - (intersection * 1000) / total);
		return result;
	}

	void SceneDetector12::Reset(uint64_t generation)
	{
		m_previous = {};
		m_pendingHardCut = {};
		m_pendingHardCutFrames = 0;
		m_pendingInitialAverageLumaDifference = 0;
		m_pendingInitialChangedSampleCount = 0;
		m_framesUntilNextEvent = 0;
		m_pendingHardCutValid = false;
		m_previousNearBlack = false;
		m_generation = generation;
		m_lastAverageLuma12 = 0;
		m_lastImmediateAverageLumaDifference12 = 0;
		m_lastNearBlack = false;
	}

	bool SceneDetector12::ApplyResyncMask(uint32_t indicatorMask, uint64_t generation)
	{
		if ((indicatorMask & VpIndicator::Bit(VpIndicator::kFull)) != 0)
		{
			Reset(generation);
			return true;
		}
		return false;
	}

	uint16_t SceneDetector12::LastAverageLuma12() const
	{
		return m_lastAverageLuma12;
	}

	uint32_t SceneDetector12::LastImmediateAverageLumaDifference12() const
	{
		return m_lastImmediateAverageLumaDifference12;
	}

	bool SceneDetector12::LastNearBlack() const
	{
		return m_lastNearBlack;
	}

	uint64_t SceneDetector12::Generation() const
	{
		return m_generation;
	}

	SceneDetectorResult SceneDetector12::Analyze(const SceneDetectorInput& input, const void* host,
		const VpvAnalysisLumaSource* vpvSource)
	{
		return Analyze12(input, host, vpvSource).result;
	}

	SceneDetector12Result SceneDetector12::Analyze12(const SceneDetectorInput& input, const void* host,
		const VpvAnalysisLumaSource* vpvSource)
	{
		++m_analysisCount;
		SceneDetector12Result out;
		SceneDetectorResult& result = out.result;
		result.sourceSequence = input.sourceSequence;
		result.generation = input.generation;
		if (!input.enabled)
		{
			m_lastAverageLuma12 = 0;
			m_lastImmediateAverageLumaDifference12 = 0;
			m_lastNearBlack = false;
			return out;
		}
		VpvAnalysisLumaSource convertedSource;
		const VpvAnalysisLumaSource* source = vpvSource;
		if (!source && input.analysisSource)
		{
			convertedSource = *input.analysisSource;
			source = &convertedSource;
		}
		if (source && (!source->IsValid() || source->width != static_cast<int>(input.width) ||
			source->height != static_cast<int>(input.height)))
		{
			result.status = SceneDetectorStatus::Failed;
			m_lastAverageLuma12 = 0;
			m_lastImmediateAverageLumaDifference12 = 0;
			m_lastNearBlack = false;
			return out;
		}
		if (!source && (!input.p010Luma || input.width == 0 || input.height == 0 ||
			input.strideBytes < input.width * sizeof(uint16_t)))
		{
			result.status = SceneDetectorStatus::Failed;
			m_lastAverageLuma12 = 0;
			m_lastImmediateAverageLumaDifference12 = 0;
			m_lastNearBlack = false;
			return out;
		}
		if (m_generation != input.generation)
			Reset(input.generation);

		const bool isPackedDv = source && source->format == Vpv::AnalysisLuma::kPackedDolbyVision422;
		VpSkeleton::SourceFrameView sharedView12;
		const bool hasShared12 = isPackedDv &&
			VpFrameAnalysis::FindSharedViewOf12(input.sourceSequence, *source, sharedView12, host) &&
			sharedView12.luma != nullptr &&
			sharedView12.msbShift == DvTunnelTapLaw::kLaneShift &&
			static_cast<int>(sharedView12.width) == source->width &&
			static_cast<int>(sharedView12.height) == source->height;

		// Constructed lazily only for non-packed-DV VpvAnalysisLumaSource frames.
		// Reads true 12-bit codes for DecodedDolbyVision422 (code12 << 4 on the Q6 axis)
		// and exact 4x-scaled codes (code10 << 6 on Q6 -> code10 << 2) for 10-bit formats.
		VpvAnalysisLumaSource dummySource;
		VpFrameAnalysis::LumaRowReader rowReader((source && !isPackedDv) ? *source : dummySource);

		Signature current{};
		uint64_t totalLuma = 0;
		size_t darkSampleCount = 0;
		for (size_t row = 0; row < kRows; ++row)
		{
			const size_t y = ((row * 2 + 1) * input.height) / (kRows * 2);
			const char* rawRow = source ? nullptr :
				(reinterpret_cast<const char*>(input.p010Luma) + y * input.strideBytes);
			for (size_t column = 0; column < kColumns; ++column)
			{
				const size_t x = ((column * 2 + 1) * input.width) / (kColumns * 2);
				uint16_t luma12 = 0;
				if (isPackedDv)
				{
					if (hasShared12)
					{
						luma12 = static_cast<uint16_t>(
							sharedView12.luma[y * sharedView12.strideSamples + x] & kLumaMax);
					}
					else if (!DvTunnelTapLaw::SourceTap12(*source, static_cast<int>(x), static_cast<int>(y), luma12))
					{
						result.status = SceneDetectorStatus::Failed;
						m_lastAverageLuma12 = 0;
						m_lastImmediateAverageLumaDifference12 = 0;
						m_lastNearBlack = false;
						return out;
					}
				}
				else if (source)
				{
					const uint16_t* q6 = rowReader.RowQ6(static_cast<int>(y), static_cast<int>(x), 1);
					if (!q6)
					{
						result.status = SceneDetectorStatus::Failed;
						m_lastAverageLuma12 = 0;
						m_lastImmediateAverageLumaDifference12 = 0;
						m_lastNearBlack = false;
						return out;
					}
					luma12 = static_cast<uint16_t>(Vpv::AnalysisDomain::Code12FromLane16(q6[0]));
				}
				else
				{
					uint16_t laneWord = 0;
					std::memcpy(&laneWord, rawRow + x * sizeof(uint16_t), sizeof(uint16_t));
					luma12 = static_cast<uint16_t>(Vpv::AnalysisDomain::Code12FromLane16(laneWord));
				}

				const size_t index = row * kColumns + column;
				current.luma[index] = luma12;
				current.histogram[(std::min)(static_cast<size_t>(luma12 / kHistogramBinWidth12), kHistogramBins - 1)]++;
				totalLuma += luma12;
				if (luma12 <= kDarkSampleMax12)
					++darkSampleCount;
			}
		}

		const size_t sampleCount = current.luma.size();
		result.sampleCount = static_cast<uint32_t>(sampleCount);
		current.averageLuma = static_cast<uint32_t>(totalLuma / sampleCount);
		current.valid = true;
		out.averageLuma12 = static_cast<uint16_t>((std::min)(kLumaMax, current.averageLuma));
		// Keep SceneDetectorResult::averageLuma in 10-bit [0..1023] (exact >> 2) for Bill's UpdateNlsForFrame.
		result.averageLuma = static_cast<uint16_t>(out.averageLuma12 / kScale10To12);
		result.status = m_previous.valid ? SceneDetectorStatus::Active : SceneDetectorStatus::Warming;
		const bool nearBlack = current.averageLuma <= kNearBlackAverageMax12 &&
			darkSampleCount >= sampleCount * 9 / 10;
		out.nearBlack = nearBlack;
		bool sceneEvent = false;

		if (m_previous.valid)
		{
			const Difference immediate = Compare(current, m_previous, kImmediateSampleDiffThreshold12);
			result.differenceEvaluated = true;
			result.immediateAverageLumaDifference = immediate.averageLumaDifference;
			out.immediateAverageLumaDifference12 = immediate.averageLumaDifference;
			result.changedSampleCount = immediate.changedSampleCount;
			result.histogramDistance = immediate.histogramDistance;
			result.hardCutCandidate = m_pendingHardCutValid;
			if (m_pendingHardCutValid)
			{
				const Difference settling = Compare(current, m_pendingHardCut, kSettlingSampleDiffThreshold12);
				const bool settled = settling.averageLumaDifference <= kSettlingAverageLumaDiffMax12 &&
					settling.changedSampleCount <= sampleCount * 50 / 100 &&
					settling.histogramDistance <= 140 &&
					static_cast<uint64_t>(settling.averageLumaDifference) * 100 <=
						static_cast<uint64_t>(m_pendingInitialAverageLumaDifference) * 80 &&
					static_cast<uint64_t>(settling.changedSampleCount) * 100 <=
						static_cast<uint64_t>(m_pendingInitialChangedSampleCount) * 85;
				if (settled)
				{
					sceneEvent = true;
					result.hardCutConfirmed = true;
					result.eventFramesBack = static_cast<uint8_t>(m_pendingHardCutFrames + 1);
					m_pendingHardCutValid = false;
					m_pendingHardCutFrames = 0;
				}
				else if (++m_pendingHardCutFrames >= 4)
				{
					m_pendingHardCutValid = false;
					m_pendingHardCutFrames = 0;
					m_pendingInitialAverageLumaDifference = 0;
					m_pendingInitialChangedSampleCount = 0;
				}
			}
			const bool broadSpatialChange = immediate.averageLumaDifference >= kBroadSpatialAverageDiffMin12 &&
				immediate.changedSampleCount >= sampleCount * 45 / 100;
			const bool hardSceneCut = broadSpatialChange &&
				(immediate.histogramDistance >= 55 || immediate.averageLumaDifference >= kHardCutAverageDiffMin12);
			result.hardCutCandidate = result.hardCutCandidate || hardSceneCut;
			if (hardSceneCut && !sceneEvent && !m_pendingHardCutValid)
			{
				m_pendingHardCut = current;
				m_pendingHardCutValid = true;
				m_pendingHardCutFrames = 0;
				m_pendingInitialAverageLumaDifference = immediate.averageLumaDifference;
				m_pendingInitialChangedSampleCount = immediate.changedSampleCount;
			}
		}

		result.nearBlackEntry = nearBlack && !m_previousNearBlack;
		if (result.nearBlackEntry)
		{
			sceneEvent = true;
			m_pendingHardCutValid = false;
			m_pendingHardCutFrames = 0;
			m_pendingInitialAverageLumaDifference = 0;
			m_pendingInitialChangedSampleCount = 0;
		}
		m_previousNearBlack = nearBlack;
		if (m_framesUntilNextEvent > 0)
			--m_framesUntilNextEvent;
		if (sceneEvent && m_framesUntilNextEvent > 0)
			sceneEvent = false;
		m_previous = current;

		if (sceneEvent)
		{
			const uint64_t duration = (std::max)(uint64_t{ 1 }, input.frameDuration);
			const uint64_t cooldown = (20000000ULL + duration - 1) / duration;
			m_framesUntilNextEvent = static_cast<uint32_t>((std::min)(cooldown, uint64_t{ 300 }));
			result.safeBoundary = true;
			result.eventId = ++m_nextEventId;
		}

		m_lastAverageLuma12 = out.averageLuma12;
		m_lastImmediateAverageLumaDifference12 = out.immediateAverageLumaDifference12;
		m_lastNearBlack = out.nearBlack;
		return out;
	}
}
