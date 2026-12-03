// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V two-plane 4:2:0 file-source encodings (NV12, P016) carried cleanly outside
// Bill's untouched VideoFrameEncoding.{h,cpp} and VideoState.cpp (Bill already
// defines VideoFrameEncoding::P010). High enum values (>= 100) avoid colliding
// with any future upstream Bill enumerators.

#include <VideoFrameEncoding.h>

#include <cstdint>
#include <stdexcept>

uint32_t TwoPlane420RowBytesPolicy(VideoFrameEncoding encoding, unsigned int width, unsigned int height);
uint32_t TwoPlane420FrameBytesPolicy(VideoFrameEncoding encoding, unsigned int width, unsigned int height, uint32_t rowBytes);

namespace Vpv
{
	namespace FileEncoding
	{
		static constexpr VideoFrameEncoding kNv12 = static_cast<VideoFrameEncoding>(100);
		static constexpr VideoFrameEncoding kP016 = static_cast<VideoFrameEncoding>(101);

		inline bool IsTwoPlane420(VideoFrameEncoding encoding) noexcept
		{
			return encoding == VideoFrameEncoding::P010 ||
				encoding == kNv12 ||
				encoding == kP016;
		}

		template <class StateT>
		inline uint32_t BytesPerRow(const StateT& state)
		{
			if (state.videoFrameEncoding == kNv12 || state.videoFrameEncoding == kP016)
			{
				if (!state.displayMode)
					throw std::runtime_error("Two-plane 4:2:0 row bytes require a display mode");
				return TwoPlane420RowBytesPolicy(
					state.videoFrameEncoding,
					state.displayMode->FrameWidth(),
					state.displayMode->FrameHeight());
			}
			return state.BytesPerRow();
		}

		template <class StateT>
		inline uint32_t BytesPerFrame(const StateT& state)
		{
			if (state.videoFrameEncoding == kNv12 || state.videoFrameEncoding == kP016)
			{
				if (!state.displayMode)
					throw std::runtime_error("Two-plane 4:2:0 frame bytes require a display mode");
				const uint32_t rowBytes = TwoPlane420RowBytesPolicy(
					state.videoFrameEncoding,
					state.displayMode->FrameWidth(),
					state.displayMode->FrameHeight());
				return TwoPlane420FrameBytesPolicy(
					state.videoFrameEncoding,
					state.displayMode->FrameWidth(),
					state.displayMode->FrameHeight(),
					rowBytes);
			}
			return state.BytesPerFrame();
		}

		inline const TCHAR* ToString(VideoFrameEncoding encoding)
		{
			if (encoding == kNv12)
				return TEXT("YUV 4:2:0 8-bit (NV12)");
			if (encoding == kP016)
				return TEXT("YUV 4:2:0 16-bit (P016)");
			return ::ToString(encoding);
		}

		inline uint32_t FourCC(VideoFrameEncoding encoding)
		{
			if (encoding == kNv12)
				return static_cast<uint32_t>('N') |
					(static_cast<uint32_t>('V') << 8) |
					(static_cast<uint32_t>('1') << 16) |
					(static_cast<uint32_t>('2') << 24);
			if (encoding == kP016)
				return static_cast<uint32_t>('P') |
					(static_cast<uint32_t>('0') << 8) |
					(static_cast<uint32_t>('1') << 16) |
					(static_cast<uint32_t>('6') << 24);
			return ::VideoFrameEncodingFourCC(encoding);
		}

		inline uint32_t BitsPerPixel(VideoFrameEncoding encoding)
		{
			if (encoding == kNv12)
				return 12u;
			if (encoding == kP016)
				return 24u;
			if (encoding == VideoFrameEncoding::R10b || encoding == VideoFrameEncoding::R10l)
				return 30u;
			if (encoding == VideoFrameEncoding::R12L)
				return 36u;
			return ::VideoFrameEncodingBitsPerPixel(encoding);
		}
	}
}
