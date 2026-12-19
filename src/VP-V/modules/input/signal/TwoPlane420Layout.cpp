// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <P210FrameLayout.h>
#include <VideoState.h>
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>

#include <limits>

uint32_t TwoPlane420RowBytesPolicy(VideoFrameEncoding encoding, unsigned int width, unsigned int height)
{
	if (width == 0u || height == 0u)
		return 0u;
	if (encoding == VideoFrameEncoding::P010)
	{
		P210FrameLayout layout;
		if (GetP010FrameLayout(width, height, layout))
			return static_cast<uint32_t>(layout.rowBytes);
		if ((width & 1u) == 0u && (height & 1u) == 0u)
			return 0u;
	}
	const uint64_t evenWidth = (static_cast<uint64_t>(width) + 1ull) & ~1ull;
	const uint64_t bytesPerSample = (encoding == Vpv::FileEncoding::kNv12) ? 1ull : 2ull;
	const uint64_t rowBytes = evenWidth * bytesPerSample;
	return rowBytes <= static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)())
		? static_cast<uint32_t>(rowBytes)
		: 0u;
}

uint32_t TwoPlane420FrameBytesPolicy(VideoFrameEncoding encoding, unsigned int width, unsigned int height, uint32_t rowBytes)
{
	if (width == 0u || height == 0u || rowBytes == 0u)
		return 0u;
	if (encoding == VideoFrameEncoding::P010)
	{
		P210FrameLayout layout;
		if (GetP010FrameLayout(width, height, layout))
			return static_cast<uint32_t>(layout.frameBytes);
		if ((width & 1u) == 0u && (height & 1u) == 0u)
			return 0u;
	}
	const uint64_t totalRows = static_cast<uint64_t>(height) + (static_cast<uint64_t>(height) + 1ull) / 2ull;
	if (totalRows > static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)()) / static_cast<uint64_t>(rowBytes))
		return 0u;
	return static_cast<uint32_t>(static_cast<uint64_t>(rowBytes) * totalRows);
}
