// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <P210FrameLayout.h>
#include <VideoState.h>
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>

uint32_t TwoPlane420RowBytesPolicy(VideoFrameEncoding encoding, unsigned int width, unsigned int height)
{
	if (encoding == VideoFrameEncoding::P010)
	{
		P210FrameLayout layout;
		if (GetP010FrameLayout(width, height, layout))
			return static_cast<uint32_t>(layout.rowBytes);
		return ((width + 1) & ~1u) * 2;
	}
	if (encoding == Vpv::FileEncoding::kNv12)
		return ((width + 1) & ~1u);
	return ((width + 1) & ~1u) * 2;
}

uint32_t TwoPlane420FrameBytesPolicy(VideoFrameEncoding encoding, unsigned int width, unsigned int height, uint32_t rowBytes)
{
	if (encoding == VideoFrameEncoding::P010)
	{
		P210FrameLayout layout;
		if (GetP010FrameLayout(width, height, layout))
			return static_cast<uint32_t>(layout.frameBytes);
	}
	return rowBytes * (height + (height + 1) / 2);
}
