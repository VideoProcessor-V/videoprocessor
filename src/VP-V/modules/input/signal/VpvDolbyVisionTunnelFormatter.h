// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <video_frame_formatter/IVideoFrameFormatter.h>
#include <VP-V/modules/input/signal/DolbyVisionMetadataExtension.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include <VP-V/core/lib/GeneralRate.h>
#include <VP-V/modules/input/signal/DvFidelityMetadata.h>
#include <VideoFrameEncoding.h>
#include <Windows.h>
#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

// VP-V Dolby Vision RGB tunnel reader / formatter (moved out of Bill's
// CRGBDolbyVisionTunnelFormatter under OQ1(a) so the Original pathway runs
// Bill's a591ad3b5 formatter untouched).
// Raw ARGB/BGRA or DeckLink r210 (and R10b/R10l behind AcceptR10Containers)
// carries the HDMI RGB8 tunnel. Each pixel contains one 12-bit I sample and
// one alternating 12-bit chroma sample.
class VpvDolbyVisionTunnelFormatter final : public IVideoFrameFormatter
{
public:
	// Explicit dispatch also permits the scalar and SIMD paths to be qualified.
	enum class ConversionMethod { AUTO, SCALAR, AVX2 };
	void SetConversionMethod(ConversionMethod method) { m_conversionMethod = method; }
	// dv_tunnel_fixes (bug hunt 2026-10-17, restore switch, default on): the
	// whole-raster SDR alignment probe, the grey SDR exit, the loss limit in
	// source pictures and L2 trims before L8. Off = the formatter before them.
	void SetBugHuntFixes(bool on) { m_bugHuntFixes = on; }
	// Optional DM extension (extra extension levels, a rejected-DM policy); null = none.
	void SetMetadataExtension(std::shared_ptr<IDolbyVisionMetadataExtension> extension) { m_metadataExtension = std::move(extension); }
	bool BugHuntFixes() const { return m_bugHuntFixes; }
	// DIV-DV-08 (either/or; default on like dv_tunnel_fixes; off = Bill's admission exactly):
	// also accept the DeckLink R10b/R10l containers, proven only by a CRC-valid packet.
	void SetAcceptR10Containers(bool on) { m_acceptR10Containers = on; }
	bool AcceptR10Containers() const { return m_acceptR10Containers; }
	VpvDolbyVisionTunnelFormatter();
	~VpvDolbyVisionTunnelFormatter() override;
	VpvDolbyVisionTunnelFormatter(const VpvDolbyVisionTunnelFormatter&) = delete;
	VpvDolbyVisionTunnelFormatter& operator=(const VpvDolbyVisionTunnelFormatter&) = delete;
	void OnVideoState(VideoStateComPtr& state) override;
	bool FormatVideoFrame(const VideoFrame& frame, BYTE* output) override;
	// dv_tunnel_gpu_unpack: everything FormatVideoFrame does except writing
	// the planes. The DM packet is found and CRC-checked reading only its own
	// pixels (plus a sparse whole-picture alignment probe while the placement
	// is unknown, Bug hunt 2026-10-17; and the last row of a picture it would
	// unpack, the truncated-frame check, DV input fixes 2026-10-18); the metadata and
	// contract are then current exactly as after FormatVideoFrame.
	//   REJECTED  FormatVideoFrame would return false
	//   BLACK     FormatVideoFrame would write zeros (no lock / no valid DM)
	//   PICTURE   FormatVideoFrame would unpack every pixel: the caller unpacks
	//             the raw frame itself (GpuDolbyVisionTunnelUnpack) with
	//             PlanesHighAligned()
	enum class FrameResult { REJECTED, BLACK, PICTURE };
	FrameResult AnalyzeFrame(const VideoFrame& frame);
	// The RGB8 placement inside the r210 words the planes use: true = the high
	// eight bits of each 10-bit channel, false = the low eight.
	bool PlanesHighAligned() const { return m_alignment == ByteAlignment::LEFT; }
	// The planes FormatVideoFrame writes for a picture AnalyzeFrame returned
	// PICTURE for, from that picture's raw frame and placement (the GPU
	// unpack's fallback for a frame already handed on raw), with the same row
	// workers. Not concurrent with FormatVideoFrame (callers hold one lock).
	bool UnpackPicture(const void* source, BYTE* output, bool highAligned);
	// Explicit-geometry unpack for already-queued dvTunnelRaw payloads so conversion-thread
	// DM resets or format transitions never break CPU fallback unpack on in-flight frames.
	bool UnpackPicture(const void* source, BYTE* output, VideoFrameEncoding rawEncoding,
		size_t rawRowBytes, uint32_t width, uint32_t height, bool highAligned,
		bool acceptR10Override = false);

	// DV input fixes 2026-10-18: the formatter's own rules on a raw raster,
	// without formatter state (the GUI's tunnel hand-off probe runs them on
	// the capture thread; DolbyVisionTunnelHandoff.h).
	struct RasterView
	{
		const void* data = nullptr;
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t stride = 0;
		VideoFrameEncoding encoding = VideoFrameEncoding::UNKNOWN;
	};
	// A CRC-valid first packet with a supported header (any copy or the 2-of-3
	// vote), in either RGB8 placement. highAligned: the placement found.
	static bool HasTunnelHeader(const RasterView& raster, bool* highAligned = nullptr);
	// What the 10-bit fields carry (the placement grid AnalyzeFrame uses):
	// RGB8 in the high or the low eight bits, 10-bit content (both ends of
	// the fields in use: never a tunnel stored untouched), or undecided
	// (dark / too few samples).
	enum class RgbContent { UNKNOWN, HIGH8, LOW8, TEN_BIT };
	static RgbContent ClassifyRgbContent(const RasterView& raster);
	// The tunnel-content cue the SDR exit uses (either placement).
	static bool LooksLikeTunnelContent(const RasterView& raster);
	// The truncated-frame check (last row all zero).
	static bool LastRowBlank(const RasterView& raster);
	uint64_t TruncatedFrames() const { return m_truncatedFrames; }
	// S1/S2: derived pre-lock hold limit in source pictures (from kPacketLossSeconds = ~1.001 s at active frame rate, floored at 2).
	uint64_t UnconfirmedTunnelHoldFrames() const { return m_unconfirmedHoldFrames; }
	LONG GetOutFrameSize() const override { return m_outputSize; }
	VideoFrameFormatterOutputContract GetOutputContract() const override
	{
		return { m_metadata.fullRange ? VideoFrameSampleRange::FULL :
			VideoFrameSampleRange::LIMITED, 12, 4 };
	}
	VpvDolbyVisionMetadata GetVpvDolbyVisionMetadata() const
	{
		auto metadata = m_metadata;
		metadata.allowSdrFallback = !m_tunnelConfirmed &&
			!m_currentPictureLooksLikeTunnel &&
			m_sdrRange != TunnelSdrRgbRange::Unknown;
		metadata.requiresBlackFrame = m_tunnelConfirmed &&
			(!m_currentPictureHasValidHeader || !metadata.valid);
		metadata.reusedPreviousDm = metadata.valid && !m_currentPictureDmAccepted;
		if (m_metadataExtension)
			m_metadataExtension->Decorate(metadata, m_currentPictureHasValidHeader);
		return metadata;
	}
	DolbyVisionTunnelFrameMetadata GetDolbyVisionTunnelMetadata() const override
	{
		return GetVpvDolbyVisionMetadata();
	}
	DvFidelity::FrameExtension GetDolbyVisionFidelityMetadata() const;

private:
	static constexpr uint32_t MAX_WORKERS = 2;
	enum class ByteAlignment { UNKNOWN, LEFT, RIGHT };
	// audit 2026-10-16: DeckLink 10-bit RGB containers that can carry the
	// RGB8 tunnel. R10b/R10l words are normalised to r210's [00 R G B]
	// layout (word >> 2) for packet parsing; the unpack kernels use the
	// equivalent constant shift (+2). Only CRC-valid packets prove that the
	// card stored the tunnel bytes untouched in these containers.
	enum class WordLayout { R210, R10_BIG_ENDIAN, R10_LITTLE_ENDIAN, RGB8_ARGB, RGB8_BGRA };
	uint32_t ReadTunnelWord(const uint8_t* source, size_t pixel) const; // PRECISION-OK WIRE-BYTES: raw packed DV tunnel byte buffer pointer
	bool ReadPacketCopies(const uint8_t* source, size_t index, bool leftAligned,
		uint8_t* packet);
	bool LooksLikeTunnel(const uint8_t* source) const;
	void BeginTitle();
	void LogTitleLevels(const char* reason);
	// Every row, split over the row workers at 1080p and above.
	static WordLayout WordLayoutForEncoding(VideoFrameEncoding encoding);
	void ConvertPicture(const uint8_t* source, uint16_t* output, bool leftAligned);
	void ConvertPicture(const uint8_t* source, uint16_t* output,
		uint32_t width, uint32_t height, uint32_t stride,
		VideoFrameEncoding encoding, WordLayout wordLayout, bool leftAligned);
	void ConvertRows(const uint8_t* source, uint16_t* output,
		uint32_t width, uint32_t height, uint32_t stride,
		VideoFrameEncoding encoding, WordLayout wordLayout,
		uint32_t firstRow, uint32_t rowCount, bool leftAligned) const;
	void ConvertRowsAVX2(const uint8_t* source, uint16_t* output,
		uint32_t width, uint32_t height, uint32_t stride,
		VideoFrameEncoding encoding, WordLayout wordLayout,
		uint32_t firstRow, uint32_t rowCount, bool leftAligned) const;
	static void CALLBACK ConversionWorkCallback(
		PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_WORK work);
	TunnelSdrRgbRange m_sdrRange = TunnelSdrRgbRange::Full;
	VideoFrameEncoding m_encoding = VideoFrameEncoding::UNKNOWN;
	uint32_t m_width = 0;
	uint32_t m_height = 0;
	uint32_t m_stride = 0;
	LONG m_outputSize = 0;
	ByteAlignment m_alignment = ByteAlignment::UNKNOWN;
	// test/dv-synthetic 2026-10-24: the placement proven (the header's CRC valid under one
	// placement only, or decided by the placement votes when flat header rows make it valid
	// under both). Until then every picture re-checks (dv_tunnel_fixes).
	bool m_placementProven = false;
	uint32_t m_ambiguousPlacementPictures = 0;
	uint32_t m_missingPacketFrames = 0;   // source pictures since the first loss
	bool m_missingPacketReported = false;
	// Bug hunt 2026-10-17: source counter of the first picture of the current
	// loss run (the loss limit counts source pictures, not analysed ones).
	bool m_hasPacketLoss = false;
	bool m_bugHuntFixes = true;   // dv_tunnel_fixes
	bool m_acceptR10Containers = true;    // DIV-DV-08
	uint64_t m_packetLossStartCounter = 0;
	bool m_tunnelConfirmed = false;
	bool m_currentPictureHasValidHeader = false;
	uint32_t m_diagnosticFrames = 0;
	uint32_t m_crcFailedCopies = 0;
	uint32_t m_recoveredPackets = 0;
	uint32_t m_rejectedFrames = 0;
	uint32_t m_noMetadataFrames = 0;
	size_t m_lastPacketCount = 0;
	size_t m_lastMetadataLength = 0;
	uint32_t m_metadataIdTransitions = 0;
	uint8_t m_lastCurrentId = 0;
	uint8_t m_lastAffectedId = 0;
	bool m_haveDiagnosticIds = false;
	std::array<bool, 256> m_seenExtensionLevels{};
	VpvDolbyVisionMetadata m_metadata;
	DvFidelity::FrameExtension m_fidelity;
	bool m_currentPictureSceneRefresh = false;
	bool m_currentPictureDmAccepted = true;   // this picture's own DM was accepted (else reused)
	bool m_currentPictureLooksLikeTunnel = false; // F82: tunnel-content cue on current picture before lock
	std::shared_ptr<IDolbyVisionMetadataExtension> m_metadataExtension;   // optional (DolbyVisionMetadataExtension.h)
	VpvDolbyVisionMetadata m_pendingMetadata;
	DvFidelity::FrameExtension m_pendingFidelity;
	bool m_hasPendingMetadata = false;
	uint8_t m_pendingAffectedId = 0;
	uint8_t m_pendingCurrentId = 0;
	uint64_t m_pendingAfterCounter = 0;
	uint8_t m_activeMetadataId = 0;
	bool m_hasActiveMetadataId = false;
	uint64_t m_endOfStreamAfterCounter = 0;
	bool m_hasEndOfStream = false;
	// audit 2026-10-16: robustness / coverage state (see .cpp).
	WordLayout m_wordLayout = WordLayout::R210;
	bool m_tunnelCapable = true;          // false for interlaced modes
	double m_frameRate = 24000.0 / 1001.0;
	uint32_t m_packetLossLimit = 24;      // ~1.001 s, derived from frame rate
	uint64_t m_sdrFallbackFrames = 48;    // ~2 s, derived from frame rate
	uint64_t m_unconfirmedHoldFrames = m_packetLossLimit; // S1/S2: max(2, m_packetLossLimit) before unconfirmed tunnel-like picture releases to SDR
	bool m_unconfirmedTunnelHold = false;
	uint64_t m_unconfirmedTunnelStartCounter = 0;
	uint64_t m_unconfirmedLastCounter = 0;
	bool m_hasUnconfirmedCounter = false;
	uint64_t m_unconfirmedTunnelPictures = 0;
	uint64_t m_unconfirmedNonTunnelPictures = 0;
	bool m_unconfirmedTunnelReleased = false;
	bool m_sdrSuspect = false;
	uint64_t m_sdrSuspectStartCounter = 0;
	uint64_t m_lastHeaderCounter = 0;
	bool m_hasLastHeaderCounter = false;
	uint32_t m_idAmbiguityResets = 0;
	uint32_t m_majorityRecoveries = 0;
	uint64_t m_truncatedFrames = 0;       // DV input fixes 2026-10-18
	std::array<uint16_t, 256> m_titleLevelCounts{};
	bool m_titleLevelsLogged = false;
	bool m_titleTrimLogged[2] = {};       // [0]=L2, [1]=L8
	bool m_titleIntentLogged = false;     // content intent 2026-10-17: L11/L5/L6 line
	bool m_hasAVX2 = false;
	ConversionMethod m_conversionMethod = ConversionMethod::AUTO;
	PTP_WORK m_conversionWork[MAX_WORKERS] = {};
	uint32_t m_workerCount = 0;
	const uint8_t* m_workerSource = nullptr;
	uint16_t* m_workerOutput = nullptr;
	uint32_t m_workerWidth = 0;
	uint32_t m_workerHeight = 0;
	uint32_t m_workerStride = 0;
	VideoFrameEncoding m_workerEncoding = VideoFrameEncoding::UNKNOWN;
	WordLayout m_workerWordLayout = WordLayout::R210;
	bool m_workerLeftAligned = false;
	uint32_t m_workerFirstRow[MAX_WORKERS] = {};
	uint32_t m_workerRowCount[MAX_WORKERS] = {};
	GeneralRate::FallbackNotice m_rateFallback;
};

// Renderer-side host session for VpvDolbyVisionTunnelFormatter (OQ1(a) move).
// Owns the VP-V formatter, installs DvTunnelMetadataExtension, tracks its
// VideoState and applies live dv_tunnel_fixes updates under formatterMutex so
// CaptureImpl.inl stays thin and Bill's CRGBDolbyVisionTunnelFormatter remains
// untouched for the Original pathway.
class VpvDvTunnelSession
{
public:
	VpvDvTunnelSession();
	~VpvDvTunnelSession();
	VpvDvTunnelSession(const VpvDvTunnelSession&) = delete;
	VpvDvTunnelSession& operator=(const VpvDvTunnelSession&) = delete;

	struct AnalyzeOutcome
	{
		VpvDolbyVisionTunnelFormatter::FrameResult result = VpvDolbyVisionTunnelFormatter::FrameResult::REJECTED;
		bool highAligned = false;
		bool acceptR10Containers = false;
		LONG byteCount = 0;
		VideoFrameFormatterOutputContract contract;
		VpvDolbyVisionMetadata dolby;
		DvFidelity::FrameExtension dolbyFidelity;   // R2-FIX-DVFID L2: filled only while FidelityWanted()
	};

	struct FormatOutcome
	{
		VideoFrameFormatterOutputContract contract;
		VpvDolbyVisionMetadata dolby;
		DvFidelity::FrameExtension dolbyFidelity;   // R2-FIX-DVFID L2: filled only while FidelityWanted()
	};

	void ApplySettings(bool dvTunnelFixes, std::mutex& formatterMutex);
	bool FixesWanted() const;
	void ApplyFidelity(bool anySwitchOn);
	bool FidelityWanted() const;   // R2-FIX-DVFID L2
	void ApplyResyncRelatch(bool active);
	bool ResyncRelatchWanted() const;
	void Reset(std::mutex& formatterMutex);
	AnalyzeOutcome AnalyzeFrame(std::mutex& formatterMutex, VideoStateComPtr& state, const VideoFrame& frame,
		bool* outHasFidelity = nullptr, uint64_t queueGeneration = 0);
	FormatOutcome FormatFrame(std::mutex& formatterMutex, VideoStateComPtr& state, const VideoFrame& frame,
		std::vector<BYTE>& pixels, bool* outHasFidelity = nullptr, uint64_t queueGeneration = 0);
	bool UnpackPicture(std::mutex& formatterMutex, const void* rawData, VideoFrameEncoding rawEncoding,
		size_t rawRowBytes, int width, int height, bool highAligned, std::vector<BYTE>& pixels,
		bool acceptR10Override = false);

private:
	struct State;
	std::unique_ptr<State> m_state;
};
