// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// D5-QK step K1 (design-check-P13-MOVE s3, refs/118 Phase B as amended by the queue-keyed design): the P13 UNPACK
// kernel. It is unpack ONLY: it reads one raw early-upload frame (an rgba8 texture, rowBytes / 4 texels per row, one
// texture row per frame row; two-plane formats include their interleaved CbCr rows when chroma is unpacked) and writes
// ONE luma plane (R16 unorm, MSB-aligned) or ONE demand-gated chroma plane (RG16 unorm, MSB-aligned), so that P13 is a
// real shared plane that every reader (the P10 / P10c grain-split taps, P11, the S-3a look-ahead spare work, TD v2)
// gets from the one computation. It never extends (the P10 reflect law is P10's own, a reader of this plane) and never
// fuses downstream filters.
//
// Law (nothing re-implemented; each line is the existing CPU decode, pinned by SourceUnpackGpuTests):
//   Planar16      P010 / P210 luma & UV planes: code = word16 >> 6, out = code << 6                         (10 bit)
//   V210          10-bit 4:2:2 six-pixel / four-word group: Y and (Cb, Cr) fields, out = code << 6           (10 bit)
//   Uyvy8         UYVY / HDYC 8-bit 4:2:2 [U Y0 V Y1], out = byte << 8                                       (8 bit)
//   DvTunnel      DV tunnel 12-bit intensity: DolbyVisionTunnelUnpackReference (shared DvTunnelGlsl::kHeader),
//                 tap12 = DvTunnelTapLaw::TapCode, out = tap12 << 4 (12 bit); full range via 4096-entry table.
//                 Chroma unpack is explicitly refused (Cause::DvChromaUnsupported: reshaped IPT, never YCbCr).
//   Planar8       NV12 8-bit 4:2:0 two-plane luma & interleaved UV, out = byte << 8                          (8 bit)
//   Planar16P016  P016 16-bit 4:2:0 two-plane unpacked to 12-bit lane ceiling: (word16 >> 4) << 4            (12 bit)
//   Rgb10R210     r210 [00 R10 G10 B10] BE: Q20 studio limited (64..960 -> Y 64..940, C 64..960) or full ->
//                 limited (AnalysisDomain::MapFullRgb), out = code10 << 6                                    (10 bit)
//   Rgb10         R10b / R10l [R10 G10 B10 00] BE/LE: Q20 studio limited (64..940) or full -> limited, << 6  (10 bit)
//   Rgb12         R12B / R12L SMPTE 268M C.4 36-bit/px (9 words / 8 px BE/LE): 12-bit studio-limited YCbCr,
//                 out = code12 << 4                                                                          (12 bit)
//   Rgb8          ARGB / BGRA 8-bit 4:4:4: Expand8To10 + MapFullRgb (or limited << 2 + Q20), out = code10 << 6
//                 (sourceBits = 8 canonical quantization depth; PlaneColorDepth = 10 encoded sample depth).
//
// Every refusal is a Cause (CauseName for the status line, the notice and the dump); the caller shows it, never only
// logs it (principles 5). The kernel owns no queue, no ring and no memo: the P13 owner fill (SourcePlanes.h) decides
// which seq and plane is demanded and where the owned plane lives.
//
// Threading: one SourceUnpackGpu per pl_gpu, used on the thread that owns that pl_gpu (the render thread).

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include <VideoFrameEncoding.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace SourceUnpack
{
	// Bump on ANY incompatible change of an existing decode law or output format.
	constexpr uint32_t kUnitVersion = 1;

	enum class Packing : uint32_t
	{
		Planar16 = 0,       // P010 / P210: 16-bit little-endian two-plane Y + interleaved UV (10-bit MSB)
		V210 = 1,           // 10-bit 4:2:2, six luma pixels (three CbCr pairs) per 16 bytes
		Uyvy8 = 2,          // UYVY / HDYC, 8-bit 4:2:2 [U Y0 V Y1]
		DvTunnel = 3,       // r210 / R10b / R10l carrying the HDMI Dolby Vision tunnel (4 B per pixel)
		Planar8 = 4,        // NV12: 8-bit 4:2:0 two-plane Y + interleaved UV
		Planar16P016 = 5,   // P016: 16-bit 4:2:0 two-plane Y + interleaved UV (12-bit MSB lane ceiling)
		Rgb10R210 = 6,      // r210: 10-bit 4:4:4 RGB [00 R10 G10 B10] big-endian (nominal 64..960 limited)
		Rgb10 = 7,          // R10b / R10l: 10-bit 4:4:4 RGB [R10 G10 B10 00] big / little endian (nominal 64..940)
		Rgb12 = 8,          // R12B / R12L: 12-bit 4:4:4 RGB SMPTE 268M C.4 (36 B / 8 px, nominal 0..4095 full)
		Rgb8 = 9            // ARGB_8BIT / BGRA_8BIT: 8-bit 4:4:4 RGB(A) (nominal 0..255 full -> 10-bit studio << 6)
	};

	enum class ColorMatrix : uint8_t
	{
		Bt709 = 0,
		Bt2020 = 1,
		Bt601 = 2
	};

	constexpr bool IsRgbPacking(Packing packing)
	{
		return packing == Packing::Rgb10R210 || packing == Packing::Rgb10 ||
			packing == Packing::Rgb12 || packing == Packing::Rgb8;
	}

	constexpr bool IsTwoPlanePacking(Packing packing)
	{
		return packing == Packing::Planar16 || packing == Packing::Planar8 ||
			packing == Packing::Planar16P016;
	}

	// The significant source quantization bits of a packing (the P13 plane's canonical `sourceBits`, G8).
	constexpr int SourceBits(Packing packing)
	{
		return (packing == Packing::Uyvy8 || packing == Packing::Planar8 || packing == Packing::Rgb8) ? 8 :
			((packing == Packing::DvTunnel || packing == Packing::Planar16P016 || packing == Packing::Rgb12) ? 12 : 10);
	}

	// The encoded sample bit depth stored in the R16 / RG16 unorm plane (`repr.bits.color_depth`, `bit_shift = 16 - depth`).
	// Rgb8 expands 8 -> 10 bits via Expand8To10 before studio YCbCr matrixing (matching AnalysisLumaRowDecoder & GpuRgbUnpack).
	constexpr int PlaneColorDepth(Packing packing)
	{
		return packing == Packing::Rgb8 ? 10 : SourceBits(packing);
	}

	// Why a plane did NOT come from the kernel (None: it did).
	enum class Cause : uint32_t
	{
		None = 0,
		NoGpu,               // no pl_gpu / dispatch
		BadGeometry,         // size, stride or width the packing cannot take
		DvContainer,         // a tunnel container outside DolbyVisionTunnelUnpackReference::SupportsContainer
		DvAlignment,         // RGB8 alignment is neither 1 (high) nor 2 (low)
		FullRangeYuv,        // W23-NEON-L2: fullRange is DvTunnel / RGB only (YUV full range stays on the CPU path)
		NoFormat,            // no rgba8 / storable r16 or rg16 format on this device
		RawUploadFailed,     // the host-bytes path could not create or upload the raw texture
		UploadedSizeDiffers, // the early-upload texture is narrower or shorter than the plane requires
		OutputCreateFailed,  // the R16 / RG16 target plane could not be created or does not match shape/format
		RangeTableFailed,    // the DV full-range table could not be created or uploaded
		ShaderRejected,      // libplacebo refused the shader
		DispatchFailed,      // the compute dispatch failed
		DvChromaUnsupported, // DV tunnel chroma carries reshaped ICtCp/IPT + DM metadata, never YCbCr
		Count
	};
	// A short ASCII name ("geometry", "dv container", "dispatch", ...).
	const char* CauseName(Cause cause);

	struct Request
	{
		Packing packing = Packing::Planar16;
		int width = 0;
		int height = 0;
		size_t rowBytes = 0;                                        // the raw row stride (a multiple of 4)
		VideoFrameEncoding container = VideoFrameEncoding::UNKNOWN; // DvTunnel only: R210 / R10b / R10l
		int rgbBitAlignment = 1;                                    // DvTunnel only: 1 = high eight bits, 2 = low
		bool fullRange = false;                                     // DvTunnel and RGB packings (YUV full range refused)
		int chromaSubsampleY = 1;                                   // vertical chroma subsampling (4:2:0 = 2, 4:2:2 / 4:4:4 = 1)
		ColorMatrix matrix = ColorMatrix::Bt709;                    // RGB packings: ITU-R BT.709 / BT.2020 / BT.601
		bool containerBigEndian = true;                             // Rgb10 (R10b=true,R10l=false), Rgb12 (R12B=true,R12L=false), Rgb8 (ARGB=true,BGRA=false)
	};

	// Horizontal chroma subsampling factor of a packing's geometry; 1 for 4:4:4 RGB and DV tunnel containers, 2 for 4:2:x YUV.
	constexpr int ChromaSubsampleX(Packing packing)
	{
		return (packing == Packing::DvTunnel || IsRgbPacking(packing)) ? 1 : 2;
	}

	// Coded chroma plane dimensions for a validated request (W/2 x H/2 for 4:2:0, W/2 x H for 4:2:2, W x H for 4:4:4 RGB).
	int ChromaWidth(const Request& request);
	int ChromaHeight(const Request& request);

	// Minimum raw texture height (in rowBytes-pitched rows) required to read luma only (`includeChromaPlane = false`)
	// or luma + two-plane interleaved UV (`includeChromaPlane = true`).
	int RequiredRawRows(const Request& request, bool includeChromaPlane);

	// The bytes one row of `width` pixels needs (rowBytes >= this; the raw texture row is rowBytes / 4 texels).
	size_t MinRowBytes(Packing packing, int width);

	// The cause a luma or chroma request would be refused with before any GPU work (None when accepted).
	Cause Validate(const Request& request);
	Cause ValidateChroma(const Request& request);

	// G5 / R2 owner-fill luma unpack: writes the luma plane directly into a caller-owned R16 unorm storable texture (`dstOut`)
	// using the caller's sanctioned `pl_gpu` and `pl_dispatch` (zero private dispatch or output texture creation).
	bool UnpackToTarget(pl_gpu gpu, pl_dispatch dispatch, const Request& request, const void* data, pl_tex uploaded,
		pl_tex dstOut, Cause* outCause = nullptr, std::string* outError = nullptr, pl_timer timer = nullptr);

	// Demand-gated P13 chroma-ahead owner-fill unpack: writes packed semi-planar (Cb, Cr) directly into a caller-owned
	// RG16 (`R16G16_UNORM`) storable texture (`dstChromaOut`, `ChromaWidth x ChromaHeight`, MSB-aligned studio-limited codes).
	bool UnpackChromaToTarget(pl_gpu gpu, pl_dispatch dispatch, const Request& request, const void* data, pl_tex uploaded,
		pl_tex dstChromaOut, Cause* outCause = nullptr, std::string* outError = nullptr, pl_timer timer = nullptr);

	// IN-A-05: the DV full-range table (4096 entries) is created once per pl_gpu and shared by UnpackToTarget and
	// SourceUnpackGpu. RangeTableCreations is the process-wide, monotonic count of creations (a cache hit adds none).
	uint64_t RangeTableCreations();
	// The gpu's owner calls this before it destroys the pl_gpu (the cache is keyed by the pointer); the next DV
	// full-range unpack on that gpu creates the table again.
	void ReleaseRangeTableCache(pl_gpu gpu);
	// Tests: drops the cached table of `gpu` so the next call creates exactly once.
	void ResetRangeTableCacheForTest(pl_gpu gpu);

	class SourceUnpackGpu
	{
	public:
		SourceUnpackGpu(pl_log log, pl_gpu gpu);
		~SourceUnpackGpu();
		SourceUnpackGpu(const SourceUnpackGpu&) = delete;
		SourceUnpackGpu& operator=(const SourceUnpackGpu&) = delete;

		// Writes the luma plane of the raw frame into `out` (created or recreated: R16 unorm, width x height, sampleable
		// and storable). `uploaded` is the raw frame already on the GPU (an EarlyUpload slot, rgba8, rowBytes / 4 texels
		// wide, at least `height` rows); when null, `data` (rowBytes per row) is uploaded here. False with LastCause().
		bool Unpack(const Request& request, const void* data, pl_tex uploaded, pl_tex* out);

		Cause LastCause() const { return cause; }
		const std::string& LastError() const { return error; }
		// Tests: a host-readable plane, and a GPU timer on the unpack pass (the C' timing).
		void SetHostReadableForTest(bool on) { hostReadable = on; }
		void SetTimerForTest(pl_timer t) { timer = t; }

	private:
		bool Fail(Cause c, const char* message);
		bool EnsureRangeTable();

		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		pl_tex raw = nullptr;
		pl_tex rangeTable = nullptr;   // NOT owned: the per-gpu cache's 4096 x 1 R16 (entry c = FullLumaToLimited12(c) << 4)
		bool hostReadable = false;
		pl_timer timer = nullptr;
		Cause cause = Cause::None;
		std::string error;
	};
}
