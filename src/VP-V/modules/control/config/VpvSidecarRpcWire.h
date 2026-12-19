// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Dedicated VP-V sidecar RPC wire framing for ProjectorTest (0x0100) and
// Calibration (0x0101), keeping Bill's ConfigurationRpcProtocol.h and
// ConfigurationRpcServer.cpp 100% untouched (0 Bill lines).
//
// Listens on TCP port (billRpcPort + 1) alongside Bill's configuration RPC
// server so both local and remote VideoProcessorConfig sessions reach VP-V
// sidecar operations without modifying Bill's protocol allowlist.

#include <ConfigurationRpcProtocol.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace VpvSidecarRpc
{
	static constexpr char kMagic[4] = { 'V', 'P', 'V', 'R' };
	static constexpr uint16_t kVersion = 1u;
	static constexpr size_t kHeaderBytes = 12u;
	static constexpr uint32_t kMaxPayloadBytes = 4u * 1024u * 1024u;

	static constexpr uint16_t kOpProjectorTest = 0x0100u;
	static constexpr uint16_t kOpCalibration = 0x0101u;

	inline uint16_t SidecarPortFor(uint16_t billRpcPort) noexcept
	{
		return billRpcPort < 65535u ? static_cast<uint16_t>(billRpcPort + 1u) : static_cast<uint16_t>(billRpcPort - 1u);
	}

	inline bool IsKnownOperation(uint16_t operation) noexcept
	{
		const uint16_t base = static_cast<uint16_t>(
			operation & ~(ConfigurationRpcProtocol::ResponseFlag | ConfigurationRpcProtocol::ErrorFlag));
		return base == kOpProjectorTest || base == kOpCalibration;
	}

	inline std::vector<uint8_t> EncodeFrame(const ConfigurationRpcProtocol::Frame& frame)
	{
		if (frame.payload.size() > kMaxPayloadBytes)
			return {};
		const uint32_t payloadBytes = static_cast<uint32_t>(frame.payload.size());
		std::vector<uint8_t> wire(kHeaderBytes + frame.payload.size());
		std::memcpy(wire.data(), kMagic, 4u);
		wire[4] = static_cast<uint8_t>(kVersion & 0xFFu);
		wire[5] = static_cast<uint8_t>((kVersion >> 8u) & 0xFFu);
		wire[6] = static_cast<uint8_t>(frame.operation & 0xFFu);
		wire[7] = static_cast<uint8_t>((frame.operation >> 8u) & 0xFFu);
		wire[8] = static_cast<uint8_t>(payloadBytes & 0xFFu);
		wire[9] = static_cast<uint8_t>((payloadBytes >> 8u) & 0xFFu);
		wire[10] = static_cast<uint8_t>((payloadBytes >> 16u) & 0xFFu);
		wire[11] = static_cast<uint8_t>((payloadBytes >> 24u) & 0xFFu);
		if (!frame.payload.empty())
			std::memcpy(wire.data() + kHeaderBytes, frame.payload.data(), frame.payload.size());
		return wire;
	}

	inline bool ParseHeader(
		const uint8_t* bytes,
		size_t length,
		uint16_t& operation,
		uint32_t& payloadBytes) noexcept
	{
		if (!bytes || length < kHeaderBytes)
			return false;
		if (std::memcmp(bytes, kMagic, 4u) != 0)
			return false;
		const uint16_t version = static_cast<uint16_t>(bytes[4]) |
			(static_cast<uint16_t>(bytes[5]) << 8u);
		if (version != kVersion)
			return false;
		operation = static_cast<uint16_t>(bytes[6]) |
			(static_cast<uint16_t>(bytes[7]) << 8u);
		payloadBytes = static_cast<uint32_t>(bytes[8]) |
			(static_cast<uint32_t>(bytes[9]) << 8u) |
			(static_cast<uint32_t>(bytes[10]) << 16u) |
			(static_cast<uint32_t>(bytes[11]) << 24u);
		return IsKnownOperation(operation) && payloadBytes <= kMaxPayloadBytes;
	}
}
