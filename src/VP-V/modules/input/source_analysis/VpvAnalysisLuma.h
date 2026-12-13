// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <AnalysisLumaSource.h>

#ifndef NOMINMAX
#define VPV_ANALYSIS_LUMA_DEFINED_NOMINMAX 1
#define NOMINMAX
#endif
#include <AnalysisFrame.h>
#ifdef VPV_ANALYSIS_LUMA_DEFINED_NOMINMAX
#undef NOMINMAX
#undef VPV_ANALYSIS_LUMA_DEFINED_NOMINMAX
#endif

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// VP-V DIV-AN-01 (either/or): the limited (studio) analysis code domain; the explanation lives in
// VP-V/modules/input/source_analysis/AnalysisLumaDomain.h. VP-V default on, Original = Bill.
constexpr bool kAnalysisLumaSampleLimitedDomain = true;

namespace Vpv { namespace AnalysisLuma
{
	// dv_tunnel_gpu_unpack: the decoded DV planes live on the GPU; the same
	// 12-bit I / alternating C codes are unpacked here from the raw r210/R10b/R10l
	// words at each sampled pixel (rgbBitAlignment: 1 high, 2 low eight bits).
	constexpr AnalysisLumaFormat kPackedDolbyVision422 = static_cast<AnalysisLumaFormat>(6);
} }

struct VpvAnalysisLumaSource;

// Optional shared per-frame luma product (WP-23, offered upstream): the
// Sample(x, y).luma of every pixel of ONE frame, decoded once by whichever
// producer owns the frame and then read by every analyser. Readers never wait:
// until Publish() the plane is ignored and Sample() decodes as before, so every
// value, and every decision built on it, is identical with or without it.
struct AnalysisLumaPlane
{
	int width = 0;
	int height = 0;
	std::vector<uint16_t> codes; // row-major, `width` per row: Sample(x, y).luma

	// One producer fills `codes` after a successful TryClaim() and Bind(source),
	// then calls Publish(); nothing writes the plane after that.
	bool TryClaim()
	{
		bool expected = false;
		return claimed.compare_exchange_strong(expected, true, std::memory_order_acq_rel);
	}
	void Publish() { ready.store(true, std::memory_order_release); }
	bool Ready() const { return ready.load(std::memory_order_acquire); }
	// Records the view the codes are decoded from (pixels, layout and every
	// field Sample() depends on). A source describing anything else, even at
	// the same size, never reads this plane.
	void Bind(const VpvAnalysisLumaSource& source);
	bool Matches(const VpvAnalysisLumaSource& source) const;
	// For a producer that pools planes: back to unclaimed and unpublished. Only
	// when nothing else holds the plane.
	void Recycle()
	{
		ready.store(false, std::memory_order_relaxed);
		claimed.store(false, std::memory_order_release);
	}

private:
	std::atomic<bool> claimed{ false };
	std::atomic<bool> ready{ false };
	const uint8_t* boundData = nullptr;
	size_t boundRowBytes = 0;
	size_t boundChromaRowBytes = 0;
	int boundFormat = -1;
	int boundEncoding = -1;
	int boundColorspace = -1;
	int boundRange = -1;
	uint8_t boundAlignment = 0;
};

struct VpvAnalysisLumaSource : public AnalysisLumaSource
{
	// audit 2026-10-16 (VP-V only; Bill never sets it): YCbCr plane formats (P010, P210,
	// decoded DV 4:2:2, native 4:2:2) carry full-range codes; Sample() maps them to the
	// limited domain. VpvPrepareAnalysisFrame sets it only together with limitedDomain.
	bool fullRangeYuv = false;
	// VP-V DIV-AN-01 (see kAnalysisLumaSampleLimitedDomain): map full-range RGB to the
	// limited domain. False (default) = Bill's sampler exactly (Original pathway).
	bool limitedDomain = false;
	// WP-23: the optional shared luma plane (see AnalysisLumaPlane); copies of
	// the source share it.
	std::shared_ptr<AnalysisLumaPlane> sharedLuma;

	VpvAnalysisLumaSource() = default;
	VpvAnalysisLumaSource(const AnalysisLumaSource& base)
		: AnalysisLumaSource(base)
	{}
	VpvAnalysisLumaSource(
		const uint8_t* dataIn,
		size_t dataBytesIn,
		int widthIn,
		int heightIn,
		size_t rowBytesIn,
		size_t chromaRowBytesIn,
		AnalysisLumaFormat formatIn,
		VideoFrameEncoding encodingIn,
		ColorSpace colorspaceIn,
		uint64_t generationIn = 0,
		uint8_t rgbBitAlignmentIn = 0,
		std::shared_ptr<const void> backingOwnerIn = nullptr,
		AnalysisLumaRange rangeIn = AnalysisLumaRange::Unknown,
		bool fullRangeYuvIn = false,
		bool limitedDomainIn = false,
		std::shared_ptr<AnalysisLumaPlane> sharedLumaIn = nullptr)
		: AnalysisLumaSource{
			dataIn, dataBytesIn, widthIn, heightIn, rowBytesIn, chromaRowBytesIn,
			formatIn, encodingIn, colorspaceIn, generationIn, rgbBitAlignmentIn,
			std::move(backingOwnerIn), rangeIn }
		, fullRangeYuv(fullRangeYuvIn)
		, limitedDomain(limitedDomainIn)
		, sharedLuma(std::move(sharedLumaIn))
	{}

	bool IsValid() const;
	bool Sample(int x, int y, AnalysisLumaSample& result) const;
	bool SampleRow(int y, int x, int step, AnalysisLumaSample* samples, size_t count) const;
	bool MeasureLumaRowContent(int y, int x0, int x1, int step,
		uint16_t threshold, AnalysisLumaRowContent& result) const;
	bool RowWithinLimits(int y, uint16_t lumaMax, uint16_t chromaDeviation,
		bool& withinLimits, size_t& samplesChecked) const;

	// VP-V DIV-AN-01 domain queries (documented in AnalysisLumaDomain.h):
	bool FullRangeLevels() const;
	bool MapsToLimitedDomain() const;
	bool CodesFullRange() const;
	AnalysisLumaRange CodesRange() const;

	// WP-23: Sample(x, y).luma, read from the published shared plane when
	// there is one (same value, same failures).
	bool SampleLuma(int x, int y, uint16_t& luma) const;
	// WP-23: row y of the published shared plane (Sample().luma per pixel), or
	// null (no plane, not published yet, another size, outside the picture).
	const uint16_t* SharedLumaRow(int y) const;
	// Hunt 2 (look-ahead full-coverage peak): Sample(x, y).luma for `count`
	// pixels of row y from x0, decoded a row at a time (plane formats read
	// the row directly; others decode each pixel without re-validating the
	// frame). False when the span is outside the picture or the format
	// cannot be read; `out` is then unspecified.
	bool SampleLumaRow(int x0, int y, int count, uint16_t* out) const;
	// Row y of the luma plane for the 16-bit plane formats (P010, P210,
	// decoded DV 4:2:2: each lane's upper ten bits are the code), or null
	// (other formats, an unaligned row, outside the picture). PlaneLuma maps
	// such a code to Sample()'s luma (the full-range remap when flagged).
	const uint16_t* LumaPlaneRow(int y) const;
	uint16_t PlaneLuma(uint16_t code) const;

private:
	bool SampleUnchecked(int x, int y, AnalysisLumaSample& result) const;
};

const char* VpvAnalysisLumaFormatName(const AnalysisLumaSource& source);

struct VpvAnalysisFrameInput : public AnalysisFrameInput
{
	// dv_tunnel_gpu_unpack: the decoded planes are on the GPU only; sample the
	// raw r210/R10b/R10l words (native) with this RGB8 placement (1 high, 2 low
	// eight bits). Zero: the CPU formatter's planes (converted).
	uint8_t dolbyTunnelPackedAlignment = 0;
	// VP-V DIV-AN-01 (either/or): the prepared source samples in the limited
	// analysis code domain (VpvAnalysisLumaSource::limitedDomain, fullRangeYuv for
	// full-range DV planes). The renderer sets it from source_coding_fixes
	// (Original pathway: off); false = Bill's range-tagged delivered codes.
	bool vpLimitedDomain = false;
	// M4-03: user source_range override ("full" / "limited") propagated to NativeRgb analysis sampling.
	AnalysisLumaRange sourceRangeOverride = AnalysisLumaRange::Unknown;
	// Non-DV resolved source sample range override (VP-V source_range / fileNominalRange / capture payload;
	// UNKNOWN preserves NativeContract encoding defaults and keeps Original pathway unchanged).
	VideoFrameSampleRange sourceSampleRangeOverride = VideoFrameSampleRange::UNKNOWN;

	VpvAnalysisFrameInput() = default;
	VpvAnalysisFrameInput(const AnalysisFrameInput& base)
		: AnalysisFrameInput(base)
	{}
};

// Pure non-DV source sample range resolver shared by VpvHostAccess::ImplState::PrepareFrameAnalysis and unit tests.
// `queuedNominalRange` / `drawNominalRange` use FileFrameTiming::kNominalRange* (0 = Unknown, 1 = Full, 2 = Limited).
inline VideoFrameSampleRange VpvResolveNonDvSampleRangeOverride(
	bool isOriginalPathway,
	const std::string& sourceRangeSetting,
	uint8_t queuedNominalRange,
	uint8_t drawNominalRange,
	bool hasRawExt,
	bool rawDvTunnel,
	bool rawFullRange,
	bool convertedPixelsEmpty,
	VideoFrameSampleRange convertedContractRange)
{
	if (isOriginalPathway)
		return VideoFrameSampleRange::UNKNOWN;
	if (sourceRangeSetting == "full")
		return VideoFrameSampleRange::FULL;
	if (sourceRangeSetting == "limited")
		return VideoFrameSampleRange::LIMITED;
	const uint8_t nominal = (queuedNominalRange != 0u) ? queuedNominalRange : drawNominalRange;
	if (nominal == 1u)
		return VideoFrameSampleRange::FULL;
	if (nominal == 2u)
		return VideoFrameSampleRange::LIMITED;
	if (hasRawExt)
	{
		if (!rawDvTunnel)
			return rawFullRange ? VideoFrameSampleRange::FULL : VideoFrameSampleRange::LIMITED;
		return VideoFrameSampleRange::UNKNOWN;
	}
	if (convertedPixelsEmpty &&
		(convertedContractRange == VideoFrameSampleRange::FULL ||
		convertedContractRange == VideoFrameSampleRange::LIMITED))
	{
		return convertedContractRange;
	}
	return VideoFrameSampleRange::UNKNOWN;
}

struct VpvPreparedAnalysisFrame
{
	VpvAnalysisLumaSource source;
	std::shared_ptr<const void> sourceOwner;
	AnalysisFrameDomain domain = AnalysisFrameDomain::Unavailable;
	AnalysisSourceProfile profile = AnalysisSourceProfile::QueuedCapture;
	uint32_t transferKey = 0;
	VideoFrameSampleRange sampleRange = VideoFrameSampleRange::UNKNOWN;
	uint8_t colorDepth = 0;
	uint8_t bitShift = 0;
	uint8_t rgbBitAlignment = 0;
	bool dolbyFullRange = false;
	bool usesConverted = false;
	uint64_t domainKey = 0;

	VpvPreparedAnalysisFrame() = default;
	VpvPreparedAnalysisFrame(const PreparedAnalysisFrame& base)
		: source(base.source)
		, sourceOwner(base.sourceOwner)
		, domain(base.domain)
		, profile(base.profile)
		, transferKey(base.transferKey)
		, sampleRange(base.sampleRange)
		, colorDepth(base.colorDepth)
		, bitShift(base.bitShift)
		, rgbBitAlignment(base.rgbBitAlignment)
		, dolbyFullRange(base.dolbyFullRange)
		, usesConverted(base.usesConverted)
		, domainKey(base.domainKey)
	{}

	bool IsValid() const
	{
		return domain != AnalysisFrameDomain::Unavailable && sourceOwner &&
			source.IsValid() && domainKey != 0;
	}
};

bool PreparePackedDolbyVisionAnalysisFrame(
	const VpvAnalysisFrameInput& input,
	VpvAnalysisLumaSource& backing,
	VpvPreparedAnalysisFrame& result);

VpvPreparedAnalysisFrame VpvPrepareAnalysisFrame(
	const VpvAnalysisFrameInput& input,
	const char** failureReason = nullptr);

#include "AnalysisLumaDomain.h"
