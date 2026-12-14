// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Who may reach VP-V's RPC sidecar (VpvRpcSidecarServer: ProjectorTest 0x0100, Calibration 0x0101).
// Owner decision 2026-12-05 (Q7): loopback only by default; LAN access only through the VP-V setting
// [vpv] rpc_sidecar_allow_lan (default off, read when the server starts). Bill's ConfigurationRpcServer
// is not affected. Header-only, winsock types only, so it can be tested without a server.

#include <cstdint>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

namespace VpvSidecarRpc
{
	constexpr const char* kAllowLanSection = "vpv";
	constexpr const char* kAllowLanKey = "rpc_sidecar_allow_lan";
	constexpr bool kAllowLanDefault = false;

	// The address the listener binds, host byte order: this PC only, or every interface when LAN is allowed.
	inline unsigned long BindAddressHostOrder(bool allowLan)
	{
		return allowLan ? static_cast<unsigned long>(INADDR_ANY) : static_cast<unsigned long>(INADDR_LOOPBACK);
	}

	// True for loopback (127.0.0.0/8), RFC 1918 private (10.0.0.0/8, 172.16.0.0/12,
	// 192.168.0.0/16), RFC 6598 CGNAT (100.64.0.0/10), and link-local (169.254.0.0/16) peers.
	inline bool IsPrivatePeer(const sockaddr_in& peer)
	{
		const uint32_t address = ntohl(peer.sin_addr.s_addr);
		const uint8_t first = static_cast<uint8_t>(address >> 24);
		const uint8_t second = static_cast<uint8_t>(address >> 16);
		return first == 127 || first == 10 ||
			(first == 100 && second >= 64 && second <= 127) ||
			(first == 172 && second >= 16 && second <= 31) ||
			(first == 192 && second == 168) ||
			(first == 169 && second == 254);
	}

	// True for 127.0.0.0/8; any other peer only when LAN access is allowed.
	inline bool AcceptPeer(const sockaddr_in& peer, bool allowLan)
	{
		const unsigned long address = ntohl(peer.sin_addr.s_addr);
		if ((address >> 24) == 127)
			return true;
		return allowLan;
	}
}
