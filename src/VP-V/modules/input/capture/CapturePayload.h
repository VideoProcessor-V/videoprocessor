// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// M2 P10 (doc 59 R18): what input.capture keeps in the converted payload's `extension` slot. The slot is
// input.capture's: no other module writes it (a module that needs payload data of its own gets an interface, not
// this slot). Set on the conversion thread BEFORE the payload is published and never reassigned after.
//
// R18 (r2/p10): ALL of the capture-specific payload data lives here, so the host's ConvertedPayload keeps Bill's
// members (pixels, contract, dolby, conversionCpuMs, completedQpc) plus VP's captureEncoding and this one slot:
//   - the raw capture frame held for the render's GPU unpack (rawFrame, rawRowBytes, rawBytes, rawEncoding);
//   - the early upload (early: legacy, always null; earlyHandoff: the hand-off the conversion thread uploads into
//     after the publish; earlyHeight: the frame height that upload needs);
//   - the Dolby Vision tunnel route (dvTunnelRaw, dvTunnelHighAligned).
// A payload without a slot (the CPU formatter's, the libplacebo native-upload marker) is "not raw": every reader
// below answers as the former default members did (Raw() false, encoding UNKNOWN, no DV tunnel, Bytes = pixels).
//
// The raw luma this slot carries (the raw frame's luma samples, decoded by the GPU unpack) is the DECODE POINT that
// C9 (doc 93: one luma-decode point in source_analysis) shares: a later consumer of the picture's luma reads it from
// this payload's unpack, it does not decode the capture frame a second time. Design note only; no C9 code here.
// C++14.

#include <VideoFrameEncoding.h>
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>
#include <VP-V/modules/input/signal/DvFidelityMetadata.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

class VideoFrame;
class EarlyUploadHandoff;

namespace Vpv
{
	namespace Capture
	{
		struct PayloadExtension
		{
			// capture_path gpu / native_rgb_ingest / dv_tunnel_gpu_unpack: the raw capture frame itself (kept alive
			// here, its buffer released with it), unpacked on the GPU. Null: not a raw payload.
			std::shared_ptr<VideoFrame> rawFrame;
			size_t rawRowBytes = 0;
			size_t rawBytes = 0;
			VideoFrameEncoding rawEncoding = VideoFrameEncoding::UNKNOWN;
			// Capture encoding recorded on every VP-V-converted payload (including non-raw DV SDR fallback).
			VideoFrameEncoding captureEncoding = VideoFrameEncoding::UNKNOWN;
			// capture_upload: early (legacy, always null now): the conversion thread never sets it (it publishes
			// earlyHandoff and uploads after the publish); the render still reads it first, so a slot placed here
			// before publication would be used as before.
			std::shared_ptr<void> early;
			// capture_upload: early - the hand-off of the slot the conversion thread uploads AFTER it has published
			// the payload. The render reads it without a lock; the hand-off's own mutex guards its state. Null: the
			// render uploads.
			std::shared_ptr<EarlyUploadHandoff> earlyHandoff;
			int earlyHeight = 0;   // the frame height the early upload reads (AfterPublish)
			int earlyUploadRows = 0;   // total raw rows uploaded early (H+H/2 for 4:2:0 two-plane, 2*H for P210, H otherwise)
			int rawChromaLocation = 0; // pl_chroma_location when explicitly known from stream metadata (0 = PL_CHROMA_UNKNOWN)
			// dv_tunnel_gpu_unpack: the raw frame is a Dolby Vision tunnel picture (the payload's `dolby` holds its
			// checked DM); the render unpacks it with GpuDolbyVisionTunnelUnpack, RGB8 in the high (true) or low
			// eight bits of the r210 channels.
			bool dvTunnelRaw = false;
			bool dvTunnelHighAligned = false;
			bool dvAcceptR10Containers = false;
			// H-02 / G5: sample range of the raw capture / DV tunnel frame (true = VideoFrameSampleRange::FULL),
			// propagated into SourceRing::Entry so queued P13 GPU unpack honors Cause::FullRangeYuv and DV_FULL_BODY.
			bool rawFullRange = false;
			bool rawBt2020 = false;
			bool rawBt601 = false;
			// Native planar P010/P210 early-upload-only payload extension (rawFrame remains null so
			// IsRaw/RawOf stay false and Bill's native planar upload path stays unchanged).
			bool nativePlanarEarly = false;
			// Tier 1 DV fidelity metadata extension (scene_refresh_flag, L9 custom primaries, separate L8 trims, L3 offsets).
			bool hasDvFidelity = false;
			DvFidelity::FrameExtension dvFidelity;
			// Extended VP-V DV metadata (L2/L8 trims, L5/L6/L9/L10/L11, DM hold) carried off Bill's IVideoFrameFormatter.h.
			bool hasDvMetadata = false;
			VpvDolbyVisionMetadata dvMetadata;
		};

		inline int EncodeSourceRangeOverride(const std::string& sourceRange) noexcept
		{
			return sourceRange == "full" ? 2 : sourceRange == "limited" ? 1 : 0;
		}
		inline bool ResolveRawFullRange(bool contractFull, int rangeOverride) noexcept
		{
			return rangeOverride == 2 ? true : rangeOverride == 1 ? false : contractFull;
		}

		struct NativePlanarBitLayout
		{
			uint8_t colorDepth = 0;
			uint8_t bitShift = 0;
			bool valid = false;
		};

		// Pure mapping from VideoFrameEncoding to (colorDepth, bitShift) for native planar early-upload shells.
		// Returns valid = false for any unsupported/unknown encoding so callers explicitly log and skip rather
		// than emitting silent zeros.
		inline NativePlanarBitLayout DeriveNativePlanarBitLayout(VideoFrameEncoding encoding) noexcept
		{
			switch (encoding)
			{
			case VideoFrameEncoding::P010:
			case VideoFrameEncoding::P210:
				return { 10u, 6u, true };
			default:
				if (encoding == Vpv::FileEncoding::kNv12)
					return { 8u, 0u, true };
				if (encoding == Vpv::FileEncoding::kP016)
					return { 16u, 0u, true };
				return { 0u, 0u, false };
			}
		}

		// Derives rawFullRange and contract metadata (sampleRange, colorDepth, bitShift) BEFORE queue handoff.
		// fileNominalRange uses FileFrameTiming::kNominalRange* (0 = Unknown, 1 = Full, 2 = Limited).
		// Returns false (leaving outContract untouched) if encoding is unsupported.
		template <typename ContractT, typename SampleRangeT>
		inline bool ApplyNativePlanarEarlyContract(
			VideoFrameEncoding encoding,
			int fileNominalRange,
			int rangeOverride,
			SampleRangeT fullValue,
			SampleRangeT limitedValue,
			bool& outRawFullRange,
			ContractT& outContract) noexcept
		{
			const NativePlanarBitLayout layout = DeriveNativePlanarBitLayout(encoding);
			if (!layout.valid)
				return false;
			const bool defaultFullRange = (fileNominalRange == 1);
			outRawFullRange = ResolveRawFullRange(defaultFullRange, rangeOverride);
			outContract.sampleRange = outRawFullRange ? fullValue : limitedValue;
			outContract.colorDepth = layout.colorDepth;
			outContract.bitShift = layout.bitShift;
			return true;
		}
		inline int EarlyUploadRowsFor(VideoFrameEncoding encoding, int height) noexcept
		{
			if (height <= 0)
				return 0;
			if (encoding == VideoFrameEncoding::P010 ||
				encoding == Vpv::FileEncoding::kNv12 ||
				encoding == Vpv::FileEncoding::kP016)
			{
				return height + ((height + 1) / 2);
			}
			if (encoding == VideoFrameEncoding::P210)
				return height * 2;
			return height;
		}
		inline int EarlyUploadRowsBounded(
			VideoFrameEncoding encoding, int height, size_t rowBytes, size_t frameBytes) noexcept
		{
			if (height <= 0)
				return 0;
			const int wanted = EarlyUploadRowsFor(encoding, height);
			if (wanted > height && rowBytes > 0 &&
				frameBytes >= rowBytes * static_cast<size_t>(wanted))
			{
				return wanted;
			}
			return height;
		}
		struct EarlyPoolFullLatchResult
		{
			bool emit = false;
			uint64_t publishedCount = 0;
		};
		inline EarlyPoolFullLatchResult UpdateEarlyPoolFullLatch(
			uint64_t noSlot,
			uint64_t nowMs,
			uint64_t windowMs,
			uint64_t& lastSeen,
			uint64_t& lastIncMs,
			uint64_t& shown,
			uint64_t& shownAtMs) noexcept
		{
			EarlyPoolFullLatchResult result;
			if (noSlot < lastSeen)
			{
				// Pool restarted externally: reset baseline and immediately emit clear or new fault.
				const uint64_t wasShown = shown;
				lastSeen = noSlot;
				if (noSlot > 0u)
				{
					lastIncMs = nowMs;
					shown = noSlot;
					shownAtMs = nowMs;
					result.emit = true;
					result.publishedCount = noSlot;
				}
				else
				{
					lastIncMs = 0u;
					shown = 0u;
					if (wasShown != 0u)
					{
						shownAtMs = nowMs;
						result.emit = true;
						result.publishedCount = 0u;
					}
				}
				return result;
			}
			if (noSlot > lastSeen)
			{
				lastSeen = noSlot;
				lastIncMs = nowMs;
				if (shown == 0u || (nowMs - shownAtMs) >= windowMs)
				{
					shown = noSlot;
					shownAtMs = nowMs;
					result.emit = true;
					result.publishedCount = noSlot;
				}
			}
			else if (shown != 0u && lastIncMs != 0u && (nowMs - lastIncMs) >= windowMs)
			{
				shown = 0u;
				shownAtMs = nowMs;
				result.emit = true;
				result.publishedCount = 0u;
			}
			return result;
		}

		// The slot's content (null: none).
		inline const PayloadExtension* ExtensionOf(const std::shared_ptr<void>& slot)
		{
			return static_cast<const PayloadExtension*>(slot.get());
		}

		// The same, for a payload (any type with an `extension` slot and `pixels`).
		template <typename Payload>
		inline const PayloadExtension* CaptureOf(const Payload& p)
		{
			return ExtensionOf(p.extension);
		}

		// The slot's content when the payload holds a raw capture frame (the former Raw()), else null.
		template <typename Payload>
		inline const PayloadExtension* RawOf(const Payload& p)
		{
			const PayloadExtension* e = ExtensionOf(p.extension);
			return e && e->rawFrame ? e : nullptr;
		}

		template <typename Payload>
		inline bool IsRaw(const Payload& p) { return RawOf(p) != nullptr; }

		// True when the payload carries an early-upload handoff for a native planar P010/P210 frame
		// (rawFrame is null, pixels are empty, Bill's native planar upload still owns render upload).
		template <typename Payload>
		inline bool IsNativePlanarEarly(const Payload& p)
		{
			const PayloadExtension* e = ExtensionOf(p.extension);
			return e && e->nativePlanarEarly;
		}

		// The former Bytes(): the raw frame's size for a raw payload, else the formatted pixels'.
		template <typename Payload>
		inline size_t BytesOf(const Payload& p)
		{
			const PayloadExtension* e = RawOf(p);
			return e ? e->rawBytes : p.pixels.size();
		}

		// The raw frame's capture encoding (UNKNOWN: not raw).
		template <typename Payload>
		inline VideoFrameEncoding RawEncodingOf(const Payload& p)
		{
			const PayloadExtension* e = ExtensionOf(p.extension);
			return e ? e->rawEncoding : VideoFrameEncoding::UNKNOWN;
		}

		// The payload's capture encoding (set on raw and DV CPU / SDR-fallback payloads).
		template <typename Payload>
		inline VideoFrameEncoding CaptureEncodingOf(const Payload& p)
		{
			const PayloadExtension* e = ExtensionOf(p.extension);
			if (!e)
				return VideoFrameEncoding::UNKNOWN;
			return e->captureEncoding != VideoFrameEncoding::UNKNOWN
				? e->captureEncoding
				: e->rawEncoding;
		}

		// Dolby Vision tunnel route (false: not the tunnel's raw route).
		template <typename Payload>
		inline bool DvTunnelRawOf(const Payload& p)
		{
			const PayloadExtension* e = ExtensionOf(p.extension);
			return e && e->dvTunnelRaw;
		}

		// The tunnel's RGB8 placement (false: not the tunnel's raw route; true: high eight bits of the r210 channels).
		template <typename Payload>
		inline bool DvTunnelHighAlignedOf(const Payload& p)
		{
			const PayloadExtension* e = ExtensionOf(p.extension);
			return e && e->dvTunnelRaw && e->dvTunnelHighAligned;
		}

		// The raw frame (null: not raw).
		template <typename Payload>
		inline VideoFrame* RawFrameOf(const Payload& p)
		{
			const PayloadExtension* e = ExtensionOf(p.extension);
			return e ? e->rawFrame.get() : nullptr;
		}

		// The legacy early slot or the early hand-off is present (the render's upload is "early" for this payload).
		template <typename Payload>
		inline bool HasEarlyUpload(const Payload& p)
		{
			const PayloadExtension* e = ExtensionOf(p.extension);
			return e && (e->early || e->earlyHandoff);
		}

		// The AfterPublish gate: the slot's content when it carries an early upload to run (a hand-off and the raw
		// frame it reads), else null (no slot, or a payload published without the early upload): nothing is uploaded.
		inline const PayloadExtension* EarlyUploadDue(const std::shared_ptr<void>& slot)
		{
			const PayloadExtension* e = ExtensionOf(slot);
			return e && e->earlyHandoff && e->rawFrame ? e : nullptr;
		}

		inline int EarlyUploadRowsOf(const PayloadExtension& e) noexcept
		{
			return e.earlyUploadRows > 0 ? e.earlyUploadRows : e.earlyHeight;
		}

		// Returns the payload's full VpvDolbyVisionMetadata when populated by VP-V's DV formatter,
		// else promotes Bill's base DolbyVisionTunnelFrameMetadata cleanly.
		template <typename Payload>
		inline VpvDolbyVisionMetadata DvMetadataOf(const Payload& p)
		{
			const PayloadExtension* e = ExtensionOf(p.extension);
			if (e && e->hasDvMetadata)
				return e->dvMetadata;
			return VpvDolbyVisionMetadata::FromBill(p.dolby);
		}
	}
}
