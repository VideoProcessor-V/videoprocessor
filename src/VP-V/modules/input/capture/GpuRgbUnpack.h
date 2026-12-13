// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include <VideoFrameEncoding.h>
#include <video_frame_formatter/IVideoFrameFormatter.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

// Roadmap item 2 (owner 2026-10-15): native ingest of DeckLink's packed RGB
// formats that VP otherwise converts on the CPU to 10-bit 4:2:0 P010
// (CDeckLinkRGBToP010VideoFrameFormatter):
//   R12B, R12L  12-bit RGB 4:4:4, full range (SMPTE 268M C4: two pixels in
//               nine bytes; R12B byte-swaps every 32-bit word)
//   R210        10-bit RGB 4:4:4 in a big-endian word, levels 64-960
//   R10b, R10l  10-bit RGB 4:4:4, [R10 G10 B10 00] big / little endian,
//               levels 64-940 (no D3D11 texture format matches their bit
//               order: libplacebo's native upload cannot take them)
//   ARGB, BGRA  8-bit RGB 4:4:4, full range ([A R G B] / [B G R A] bytes):
//               the same picture as libplacebo's native upload, through
//               this path so the de-judder gets its frames and luma
// The raw bytes are uploaded as they are and one compute pass writes:
//   rgb   rgba16 unorm, the picture at full precision for the main render:
//         R12 as the 12-bit value << 4 (full range); R210 mapped from its
//         64-960 span to standard 16-bit limited levels (4096 + (v - 64) x
//         438/7, rounded; below-black and above-white codes kept); R10b/R10l
//         as the 10-bit value << 6 (limited)
//   luma  r16 unorm, the de-judder matcher's luma: exactly the Y plane the CPU
//         formatter writes (its integer coefficients and rounding; 10-bit
//         code << 6; R12 full range, R210 limited), so the matcher sees the
//         same values as on the converted path.
class GpuRgbUnpack
{
public:
	// The user's source_range override as the unpack sees it.
	enum class RangeOverride : uint8_t { Auto, Full, Limited };
	// The rgb texture as libplacebo must read it: levels, color depth and shift (sample depth is always 16).
	struct TextureRepr
	{
		bool full;
		int colorDepth;
		int bitShift;
	};
	// "full" / "limited" / "auto" (or empty); any other text is Auto and sets *recognised to false so the caller can report it.
	static RangeOverride ParseRangeOverride(const std::string& sourceRange, bool* recognised = nullptr)
	{
		if (recognised)
			*recognised = sourceRange.empty() || sourceRange == "auto" || sourceRange == "full" || sourceRange == "limited";
		if (sourceRange == "full")
			return RangeOverride::Full;
		return sourceRange == "limited" ? RangeOverride::Limited : RangeOverride::Auto;
	}
	GpuRgbUnpack(pl_log log, pl_gpu gpu);
	~GpuRgbUnpack();
	GpuRgbUnpack(const GpuRgbUnpack&) = delete;
	GpuRgbUnpack& operator=(const GpuRgbUnpack&) = delete;

	static bool Supports(VideoFrameEncoding encoding);
	// The rgb texture's encoding for libplacebo: full range 12-bit in the high
	// bits (R12), or 16-bit limited (R210).
	static bool Is8Bit(VideoFrameEncoding encoding)
	{
		return encoding == VideoFrameEncoding::ARGB_8BIT || encoding == VideoFrameEncoding::BGRA_8BIT;
	}
	static bool FullRange(VideoFrameEncoding encoding)
	{
		return encoding == VideoFrameEncoding::R12B || encoding == VideoFrameEncoding::R12L || Is8Bit(encoding);
	}
	// The rgb texture's libplacebo bit encoding: color depth and shift.
	static int ColorDepth(VideoFrameEncoding encoding)
	{
		if (Is8Bit(encoding))
			return 8;
		if (FullRange(encoding))
			return 12;
		return encoding == VideoFrameEncoding::R210 ? 16 : 10;
	}
	static int BitShift(VideoFrameEncoding encoding)
	{
		if (Is8Bit(encoding))
			return 8;
		if (FullRange(encoding))
			return 4;
		return encoding == VideoFrameEncoding::R210 ? 0 : 6;
	}
	// One place for what the kernel wrote. r210 under Full stores the raw codes (v << 6, depth 10 / shift 6);
	// every other case is the format's own texel law, with the override flipping levels only.
	static TextureRepr Repr(VideoFrameEncoding encoding, RangeOverride range)
	{
		if (encoding == VideoFrameEncoding::R210 && range == RangeOverride::Full)
			return { true, 10, 6 };
		const bool full = range == RangeOverride::Auto ? FullRange(encoding) : range == RangeOverride::Full;
		return { full, ColorDepth(encoding), BitShift(encoding) };
	}
	static VideoFrameFormatterOutputContract Contract(VideoFrameEncoding encoding)
	{
		VideoFrameFormatterOutputContract contract{};
		contract.sampleRange = FullRange(encoding)
			? VideoFrameSampleRange::FULL
			: VideoFrameSampleRange::LIMITED;
		contract.colorDepth = static_cast<uint8_t>(ColorDepth(encoding));
		contract.bitShift = static_cast<uint8_t>(BitShift(encoding));
		return contract;
	}

	// data: the raw frame, rowBytes per row, width x height pixels (even
	// width; R12 widths a multiple of 8). bt2020 picks the luma matrix.
	// rgb and luma are created or recreated here.
	// lumaOnly: the matcher's luma alone (rgb untouched; the de-judder's next
	// and ahead frames, which need no picture).
	bool Unpack(VideoFrameEncoding encoding, bool bt2020, const void* data, size_t rowBytes, int width, int height,
		pl_tex& rgb, pl_tex& luma, bool lumaOnly = false, pl_tex uploaded = nullptr,
		RangeOverride range = RangeOverride::Auto, bool bt601 = false);
	bool FinishSession(bool unpacked, VideoFrameEncoding encoding, int width, int height,
		bool& logged, std::atomic<bool>& failed, const std::function<void(const char*, const std::string&)>& engageFallback) const;
	// uploaded: the raw frame already on the GPU (EarlyUpload, rgba8, rowBytes / 4
	// texels wide); then data is not read.
	const std::string& Error() const { return error; }
	void SetHostReadableForTest(bool on) { hostReadable = on; }
	void SetTimerForTest(pl_timer t) { timer = t; }
	// S-2a: R12 matcher luma as Q6 fractions on the 10-bit axis (AnalysisAxis10.h). Default off = the CPU formatter's
	// ten-bit law bit for bit (CaptureUnpackHookTests); turning it on from the renderer is a Bill-file call site
	// (rule 33, reported), so only the unit/tests use it now.
	// Plain bool: set and read on the render thread only, like the other setters here.
	void SetWideLuma(bool on) { wideLuma = on; }
	// M4-03: opt-in source_range-aware matcher luma (honours RangeOverride::Full / Limited across R210, R10b/R10l,
	// R12B/R12L, and ARGB/BGRA on the live VP-V pathway; default false preserves INA2 fixed-formatter test parity).
	void SetRangeAwareLuma(bool on) { rangeAwareLuma = on; }
	bool RangeAwareLuma() const { return rangeAwareLuma; }

private:
	bool hostReadable = false;
	bool wideLuma = false;
	bool rangeAwareLuma = false;
	bool forceFail = false;
	pl_timer timer = nullptr;
	pl_gpu gpu = nullptr;
	pl_dispatch dispatch = nullptr;
	pl_tex raw = nullptr;
	std::string error;
};
