// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Who may reach VP-V's RPC sidecar (VpvRpcSidecarServer: ProjectorTest 0x0100, Calibration 0x0101).
// Owner decision 2026-12-05 (Q7): loopback only by default; LAN access only through the VP-V setting
// [vpv] rpc_sidecar_allow_lan (default off, read when the server starts). Bill's ConfigurationRpcServer
// is not affected. Header-only, winsock types only, so it can be tested without a server.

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

	// True for 127.0.0.0/8; any other peer only when LAN access is allowed.
	inline bool AcceptPeer(const sockaddr_in& peer, bool allowLan)
	{
		const unsigned long address = ntohl(peer.sin_addr.s_addr);
		if ((address >> 24) == 127)
			return true;
		return allowLan;
	}
}
