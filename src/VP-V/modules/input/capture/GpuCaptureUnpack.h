// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include <VideoFrameEncoding.h>
#include <video_frame_formatter/IVideoFrameFormatter.h>

#include <atomic>
#include <functional>
#include <string>

// Owner 2026-10-13 (docs/VP-gpu-capture-low-latency-plan.md): the capture
// path's GPU unpack. With `capture_path: gpu` the conversion thread hands
// the raw DeckLink frame on instead of converting it on the CPU; this
// uploads its bytes as they are and a compute pass writes the same two
// planes the CPU formatters produce (P210: 16-bit luma, interleaved 16-bit
// CbCr at every row, the value in the high bits), exactly:
//   V210        CV210toP210VideoFrameFormatter  (10-bit codes << 6)
//   UYVY, HDYC  CUYVYtoP210VideoFrameFormatter  (8-bit values << 8)
// The planes are storable and linear (the de-judder warps them).
class GpuCaptureUnpack
{
public:
	GpuCaptureUnpack(pl_log log, pl_gpu gpu);
	~GpuCaptureUnpack();
	GpuCaptureUnpack(const GpuCaptureUnpack&) = delete;
	GpuCaptureUnpack& operator=(const GpuCaptureUnpack&) = delete;

	static bool Supports(VideoFrameEncoding encoding);
	static bool SupportsTwoPlane(VideoFrameEncoding encoding);
	// IN-A-06: process-wide count of VP_TEST_CAPTURE_UNPACK_FAIL reads (one per constructed object, none per Unpack).
	static uint64_t ForceFailEnvReads();
	// The contract of the planes: as the CPU formatter's.
	static VideoFrameFormatterOutputContract Contract(VideoFrameEncoding encoding);

	// data: the raw frame, rowBytes per row (DeckLink's stride), width x
	// height pixels (even width). planes[0] = luma (width x height),
	// planes[1] = CbCr ((width + 1) / 2 x height); created or recreated here.
	// uploaded: the raw frame already on the GPU (EarlyUpload, rgba8, rowBytes / 4
	// texels wide); then data is not read.
	bool Unpack(VideoFrameEncoding encoding, const void* data, size_t rowBytes, int width, int height, pl_tex (&planes)[2],
		pl_tex uploaded = nullptr);
	bool FinishSession(bool unpacked, VideoFrameEncoding encoding, int width, int height, bool sessionFallback,
		bool& logged, std::atomic<bool>& failed, const std::function<void(const char*, const std::string&)>& engageFallback) const;
	const std::string& Error() const { return error; }
	// Tests: host-readable planes, and a GPU timer on the unpack pass.
	void SetHostReadableForTest(bool on) { hostReadable = on; }
	void SetTimerForTest(pl_timer t) { timer = t; }

private:
	bool forceFail = false;   // VP_TEST_CAPTURE_UNPACK_FAIL, read in the constructor
	bool hostReadable = false;
	pl_timer timer = nullptr;
	pl_gpu gpu = nullptr;
	pl_dispatch dispatch = nullptr;
	pl_tex raw = nullptr;
	std::string error;
};
