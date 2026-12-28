// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Beta test host only (WAIVER-MV-04): the host links the production MotionAheadProducer.cpp and P1EngineHalf.cpp,
// which need VpvAnalysisLumaSource::IsValid() (and, for formats the report never submits, Sample() / SampleLumaRow() /
// SharedLumaRow()). The production AnalysisLumaRowDecoder.cpp cannot be compiled here: it includes the Lib pch
// (MFC + DirectShow base classes), which this host does not have. The report submits ONLY P010 frames, so this stub
// implements the production IsValid() for the two-plane 16-bit formats (the same checks, verbatim) and refuses every
// other format and every sampler call (the producer then fails visibly instead of reading garbage). Not part of any
// runtime project.
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>

#include <limits>

bool VpvAnalysisLumaSource::IsValid() const
{
	if (!data || width < 1 || height < 1 || rowBytes == 0)
		return false;
	if (format != AnalysisLumaFormat::P010 && format != AnalysisLumaFormat::P210)
		return false;
	const size_t requiredBytes = rowBytes * static_cast<size_t>(height);
	if (requiredBytes / static_cast<size_t>(height) != rowBytes || requiredBytes > dataBytes)
		return false;
	if ((width & 1) != 0 || (format == AnalysisLumaFormat::P010 && (height & 1) != 0) ||
		rowBytes < static_cast<size_t>(width) * 2 || chromaRowBytes < static_cast<size_t>(width) * 2)
		return false;
	const size_t chromaHeight = format == AnalysisLumaFormat::P210 ? static_cast<size_t>(height) : static_cast<size_t>(height / 2);
	const size_t chromaBytes = chromaRowBytes * chromaHeight;
	return requiredBytes <= (std::numeric_limits<size_t>::max)() - chromaBytes && requiredBytes + chromaBytes <= dataBytes;
}

bool VpvAnalysisLumaSource::Sample(int, int, AnalysisLumaSample&) const { return false; }

bool VpvAnalysisLumaSource::SampleLumaRow(int, int, int, uint16_t*) const { return false; }

// No shared luma plane is ever published for the report's frames: production returns null in that case too.
const uint16_t* VpvAnalysisLumaSource::SharedLumaRow(int) const { return nullptr; }

// Part B4: matches production AnalysisLumaRowDecoder.cpp LumaPlaneRow for the two-plane 16-bit formats this host submits.
const uint16_t* VpvAnalysisLumaSource::LumaPlaneRow(int y) const
{
	if ((format != AnalysisLumaFormat::P010 && format != AnalysisLumaFormat::P210) ||
		y < 0 || y >= height || !IsValid())
		return nullptr;
	const uint8_t* row = data + static_cast<size_t>(y) * rowBytes;
	if ((reinterpret_cast<uintptr_t>(row) & 1u) != 0)
		return nullptr;
	return reinterpret_cast<const uint16_t*>(row);
}
