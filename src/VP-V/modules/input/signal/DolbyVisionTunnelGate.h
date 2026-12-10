#pragma once
/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// When VP routes a capture through the Dolby Vision tunnel formatter (moved
// out of VideoProcessorDlg unchanged, 2026-10-17, so the DV loopback harness
// and the HDR-mode tests apply the GUI's own rule): the tunnel switch (or a
// profile that forces it) is on, the renderer is libplacebo, the capture state
// is valid, the container is r210 (or Bill's byte-preserving ARGB/BGRA RGB8) and the capture reports SDR (DeckLink
// reports the tunnel's RGB wrapper as SDR / Rec.709).
//
// The gate cannot look at the wire bit depth: an 8-bit tunnel padded to 10
// bits on the link arrives "high8" and is a valid tunnel. So a 10-bit RGB
// 4:4:4 signal (LLDV converted to RGB by an HDFury) and 8-bit RGB LLDV enter
// the tunnel formatter too. DV input fixes 2026-10-18 ([general]
// dv_tunnel_handoff, default on): the GUI's hand-off probe
// (DolbyVisionTunnelHandoff.h) watches the captured pictures while the gate
// is open; a signal proven not to be a tunnel (no CRC-valid header and no
// tunnel-like content for about a second, plus 10-bit content or BT.2020
// colorimetry) is handed off: the gate closes for it (the normal r210 path
// shows it) and the tunnel no longer owns it, so newlldv can infer PQ. A
// CRC-valid header seen later takes the signal back.
//
// The tunnel is only ever 8-bit RGB 4:4:4 on the link, so a YCbCr capture
// (V210 / UYVY / HDYC: Apple TV LLDV is usually YCbCr 4:2:2 12-bit) can never
// be a tunnel. Under the same switch, a profile whose DV mode is DV Tunneling
// no longer owns a YCbCr signal either (it used to own every signal, so
// newlldv never inferred PQ for LLDV / HDR10 without InfoFrame whenever such
// a profile matched); the gate itself never opened for YCbCr.
#include <EOTF.h>
#include <VideoFrameEncoding.h>

struct DolbyVisionTunnelGateInput
{
	bool tunnelSwitch = false;        // [general] dolby_vision_tunnel / profile override
	bool profileForcesTunnel = false; // profile override == 1
	bool libplaceboRenderer = false;
	bool captureStateValid = false;
	VideoFrameEncoding encoding = VideoFrameEncoding::UNKNOWN;
	EOTF eotf = EOTF::UNKNOWN;
	// DV input fixes 2026-10-18: the hand-off probe proved this signal is not
	// a tunnel (only set while dv_tunnel_handoff is on).
	bool handedOff = false;
	// [general] dv_tunnel_handoff: YCbCr is never claimed (see above).
	bool declineYCbCr = true;
	// Bill's raw RGB8 layouts (ARGB / BGRA) are a tunnel container only while the capture proves it
	// delivers the bytes unconverted (VideoState::rgbTunnelBytesPreserved); r210 is judged by its
	// CRC alone, as before.
	bool bytesPreserved = true;
	// DIV-DV-08 (dv_tunnel_fixes): when true, DeckLink R10b / R10l 10-bit RGB containers may also enter the tunnel gate.
	bool acceptR10Containers = false;
};

// The containers the gate takes: r210, Bill's byte-preserving RGB8 layouts (merge with
// v1.4.02-beta, W4 #4), and DeckLink R10b / R10l when acceptR10Containers (dv_tunnel_fixes) is enabled.
inline bool DolbyVisionTunnelGateContainer(const DolbyVisionTunnelGateInput& in)
{
	return in.encoding == VideoFrameEncoding::R210 ||
		(in.acceptR10Containers && (in.encoding == VideoFrameEncoding::R10b || in.encoding == VideoFrameEncoding::R10l)) ||
		((in.encoding == VideoFrameEncoding::ARGB_8BIT || in.encoding == VideoFrameEncoding::BGRA_8BIT) &&
			in.bytesPreserved);
}

// A capture the HDMI tunnel can never arrive in (YCbCr 4:2:2 or 12-bit 36-bit/px RGB: W23-DV-H2).
inline bool DolbyVisionTunnelImpossibleEncoding(VideoFrameEncoding e) { return e == VideoFrameEncoding::V210 || e == VideoFrameEncoding::UYVY || e == VideoFrameEncoding::HDYC || e == VideoFrameEncoding::R12B || e == VideoFrameEncoding::R12L; }

// The tunnel formatter would take this capture if it were not handed off:
// the condition under which the hand-off probe watches the pictures.
inline bool DolbyVisionTunnelGateWouldOpen(const DolbyVisionTunnelGateInput& in)
{
	return in.tunnelSwitch && in.libplaceboRenderer && in.captureStateValid &&
		DolbyVisionTunnelGateContainer(in) && in.eotf == EOTF::SDR;
}

// The capture goes through CRGBDolbyVisionTunnelFormatter (VideoState::
// dolbyVisionTunnel).
inline bool DolbyVisionTunnelGateOpen(const DolbyVisionTunnelGateInput& in)
{
	return !in.handedOff && DolbyVisionTunnelGateWouldOpen(in);
}

// The tunnel owns the signal for the newlldv inference (HdrInferenceSignal::
// dolbyVisionTunnel): the same predicate, or a profile that forces the tunnel;
// never a signal the hand-off probe proved is not a tunnel.
inline bool DolbyVisionTunnelOwnsSignal(const DolbyVisionTunnelGateInput& in)
{
	if (in.declineYCbCr && DolbyVisionTunnelImpossibleEncoding(in.encoding))
		return false;
	return !in.handedOff && (in.profileForcesTunnel || (in.tunnelSwitch && in.libplaceboRenderer &&
		DolbyVisionTunnelGateContainer(in) && in.eotf == EOTF::SDR));
}
