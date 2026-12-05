// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// S3F-D1 (refs/119 #7; Owner Ruling #6, 2026-11-24: VP-V ONLY, Original untouched):
// 12-bit [0..4095] sparse scene-boundary detector for the VP-V pathway.
// Mirrors Bill's 10-bit SceneDetector (src/VideoProcessor-Lib/SceneDetector.{h,cpp})
// with exact 4x bit-depth-derived thresholds (10-bit 1024 -> 12-bit 4096) and true
// 12-bit luma reads (VpFrameAnalysis::LumaRowReader::RowQ6, DvTunnelTapLaw /
// FindSharedViewOf12 for PackedDolbyVision422, and 16-bit lane >> 4 for raw P010/P016).
//
// Declaration-only header (0 header_body_lines, C++14): all method bodies live in
// SceneDetector12.cpp so including this header adds +0 Bill TU lines.

#include <SceneDetector.h>

#include <array>
#include <cstddef>
#include <cstdint>

struct VpvAnalysisLumaSource;

namespace Vpv
{
	// Full 12-bit companion result. `result.averageLuma` is scaled to 10-bit [0..1023]
	// for downstream Bill consumers (UpdateNlsForFrame), while `averageLuma12` and
	// `immediateAverageLumaDifference12` expose exact 12-bit [0..4095] telemetry.
	struct SceneDetector12Result
	{
		SceneDetectorResult result;
		uint16_t averageLuma12 = 0;
		uint32_t immediateAverageLumaDifference12 = 0;
		bool nearBlack = false;
	};

	class SceneDetector12
	{
	public:
		// Derived bit-depth & threshold constants (Rule 1: exact 4x scaling from
		// Bill's 10-bit SceneDetector [0..1023] to 12-bit [0..4095]):
		//   scale factor:     4096 / 1024 = 4
		//   immediate diff:   32 * 4 = 128  (SceneDetector.cpp:117)
		//   settling diff:    24 * 4 =  96  (SceneDetector.cpp:125)
		//   settling avg:     64 * 4 = 256  (SceneDetector.cpp:126)
		//   broad spatial:    44 * 4 = 176  (SceneDetector.cpp:149)
		//   hard cut avg:     64 * 4 = 256  (SceneDetector.cpp:152)
		//   dark sample:     112 * 4 = 448  (SceneDetector.cpp:101)
		//   near-black avg:   96 * 4 = 384  (SceneDetector.cpp:112)
		//   histogram bin:    64 * 4 = 256  (4096 / 16 bins, SceneDetector.cpp:99)
		static constexpr size_t kColumns = 32;
		static constexpr size_t kRows = 18;
		static constexpr size_t kHistogramBins = 16;
		static constexpr uint32_t kLumaBits = 12;
		static constexpr uint32_t kLumaLevels = 1u << kLumaBits;
		static constexpr uint32_t kLumaMax = kLumaLevels - 1u;
		static constexpr uint32_t kBillLumaBits = 10;
		static constexpr uint32_t kScale10To12 = kLumaLevels / (1u << kBillLumaBits);
		static constexpr uint16_t kImmediateSampleDiffThreshold12 = static_cast<uint16_t>(32u * kScale10To12);
		static constexpr uint16_t kSettlingSampleDiffThreshold12 = static_cast<uint16_t>(24u * kScale10To12);
		static constexpr uint32_t kSettlingAverageLumaDiffMax12 = 64u * kScale10To12;
		static constexpr uint32_t kBroadSpatialAverageDiffMin12 = 44u * kScale10To12;
		static constexpr uint32_t kHardCutAverageDiffMin12 = 64u * kScale10To12;
		static constexpr uint16_t kDarkSampleMax12 = static_cast<uint16_t>(112u * kScale10To12);
		static constexpr uint32_t kNearBlackAverageMax12 = 96u * kScale10To12;
		static constexpr size_t kHistogramBinWidth12 = kLumaLevels / kHistogramBins;

		SceneDetector12();

		// Full 12-bit analysis; `host` (optional renderer key, nullptr for standalone callers)
		// enables zero-redecode lookup of the host's cached 12-bit DV tunnel plane via
		// VpFrameAnalysis::FindSharedViewOf12. Pass `vpvSource` when the caller holds a
		// VpvAnalysisLumaSource so VP-V fields (limitedDomain, fullRangeYuv, sharedLuma) are preserved.
		SceneDetector12Result Analyze12(const SceneDetectorInput& input, const void* host = nullptr,
			const VpvAnalysisLumaSource* vpvSource = nullptr);

		// Drop-in SceneDetectorResult entry point (returns Analyze12(input, host, vpvSource).result),
		// with result.averageLuma in 10-bit [0..1023] for UpdateNlsForFrame compatibility.
		SceneDetectorResult Analyze(const SceneDetectorInput& input, const void* host = nullptr,
			const VpvAnalysisLumaSource* vpvSource = nullptr);

		// Mirrors SceneDetector::Reset: clears frame history and pending cut state, sets
		// m_generation = generation, and preserves monotonic m_nextEventId.
		void Reset(uint64_t generation = 0);

		// Resets detector state when `indicatorMask` carries VpIndicator::Bit(VpIndicator::kFull),
		// mirroring LVR.cpp's R3 resync reset of Bill's SceneDetector.
		bool ApplyResyncMask(uint32_t indicatorMask, uint64_t generation);

		// Exact 12-bit telemetry from the most recent Analyze / Analyze12 call (0 after Reset / Disabled / Failed).
		uint16_t LastAverageLuma12() const;
		uint32_t LastImmediateAverageLumaDifference12() const;
		bool LastNearBlack() const;
		uint64_t Generation() const;
		// Per-instance count of Analyze / Analyze12 calls (never reset): P6-CUTLAW evidence that the VP-V pathway runs none.
		uint64_t AnalysisCount() const { return m_analysisCount; }

	private:
		uint8_t m_pendingHardCutFrames = 0;
		uint32_t m_pendingInitialAverageLumaDifference = 0;
		uint32_t m_pendingInitialChangedSampleCount = 0;
		uint32_t m_framesUntilNextEvent = 0;
		bool m_pendingHardCutValid = false;
		bool m_previousNearBlack = false;
		uint64_t m_generation = 0;
		uint64_t m_nextEventId = 0;
		uint64_t m_analysisCount = 0;
		uint16_t m_lastAverageLuma12 = 0;
		uint32_t m_lastImmediateAverageLumaDifference12 = 0;
		bool m_lastNearBlack = false;

		struct Signature
		{
			std::array<uint16_t, kColumns * kRows> luma;
			std::array<uint16_t, kHistogramBins> histogram;
			uint32_t averageLuma = 0;
			bool valid = false;
		};

		struct Difference
		{
			uint32_t averageLumaDifference = 0;
			uint32_t changedSampleCount = 0;
			uint32_t histogramDistance = 1000;
		};

		static Difference Compare(const Signature& a, const Signature& b, uint16_t threshold12);

		Signature m_previous;
		Signature m_pendingHardCut;
	};
}
