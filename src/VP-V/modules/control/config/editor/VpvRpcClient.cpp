// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <winsock2.h>
#include <ws2tcpip.h>

#include "VpvRpcClient.h"

#include <ConfigurationRpcProtocol.h>
#include <VP-V/modules/control/config/VpvSidecarRpcWire.h>

#include <algorithm>
#include <array>
#include <climits>
#include <vector>

namespace
{
	using namespace ConfigurationRpcProtocol;

	struct WinsockScope
	{
		bool ready = false;
		WinsockScope()
		{
			WSADATA data{};
			ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
		}
		~WinsockScope()
		{
			if (ready)
				WSACleanup();
		}
	};

	struct SocketGuard
	{
		SOCKET value = INVALID_SOCKET;
		~SocketGuard()
		{
			if (value != INVALID_SOCKET)
				closesocket(value);
		}
	};

	bool SendAll(SOCKET sock, const uint8_t* bytes, size_t size)
	{
		while (size != 0)
		{
			const int chunk = static_cast<int>((std::min)(size, static_cast<size_t>(INT_MAX)));
			const int sent = send(sock, reinterpret_cast<const char*>(bytes), chunk, 0);
			if (sent <= 0)
				return false;
			bytes += sent;
			size -= static_cast<size_t>(sent);
		}
		return true;
	}

	bool RecvAll(SOCKET sock, uint8_t* bytes, size_t size, int timeoutMs,
		const std::atomic<bool>* cancel, bool& timedOut, bool& cancelled)
	{
		timedOut = false;
		cancelled = false;
		const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>((std::max)(0, timeoutMs));
		while (size != 0)
		{
			if (cancel && cancel->load(std::memory_order_acquire))
			{
				cancelled = true;
				return false;
			}
			const ULONGLONG now = GetTickCount64();
			if (now >= deadline)
			{
				timedOut = true;
				return false;
			}
			const ULONGLONG remainingMs = deadline - now;
			const long sliceMs = static_cast<long>((std::min<ULONGLONG>)(remainingMs, cancel ? 100ULL : remainingMs));
			fd_set readable;
			FD_ZERO(&readable);
			FD_SET(sock, &readable);
			timeval tv{};
			tv.tv_sec = sliceMs / 1000L;
			tv.tv_usec = (sliceMs % 1000L) * 1000L;
			const int ready = select(0, &readable, nullptr, nullptr, &tv);
			if (ready == 0)
				continue;
			if (ready == SOCKET_ERROR)
				return false;
			const int chunk = static_cast<int>((std::min)(size, static_cast<size_t>(INT_MAX)));
			const int got = recv(sock, reinterpret_cast<char*>(bytes), chunk, 0);
			if (got <= 0)
			{
				if (got == SOCKET_ERROR && WSAGetLastError() == WSAETIMEDOUT)
					timedOut = true;
				return false;
			}
			bytes += got;
			size -= static_cast<size_t>(got);
		}
		return true;
	}

	bool ExchangeFrame(
		const std::string& host,
		uint16_t port,
		uint16_t operation,
		const std::vector<uint8_t>& payload,
		int timeoutMs,
		std::vector<uint8_t>& responsePayload,
		std::string& error,
		const std::atomic<bool>* cancel = nullptr)
	{
		responsePayload.clear();
		if (host.empty() || port == 0)
		{
			error = "A VP target address is required.";
			return false;
		}
		Frame request;
		request.operation = operation;
		Write16(request.payload, ConfigurationCompatibilityVersion);
		request.payload.insert(request.payload.end(), payload.begin(), payload.end());
		if (!VpvSidecarRpc::IsKnownOperation(request.operation) ||
			request.payload.size() > VpvSidecarRpc::kMaxPayloadBytes)
		{
			error = "VP-V RPC request exceeds the sidecar protocol limit.";
			return false;
		}
		const std::vector<uint8_t> wire = VpvSidecarRpc::EncodeFrame(request);

		WinsockScope winsock;
		if (!winsock.ready)
		{
			error = "Windows networking could not start.";
			return false;
		}
		addrinfo hints{};
		hints.ai_family = AF_INET;
		hints.ai_socktype = SOCK_STREAM;
		hints.ai_protocol = IPPROTO_TCP;
		addrinfo* addresses = nullptr;
		const uint16_t sidecarPort = VpvSidecarRpc::SidecarPortFor(port);
		const std::string service = std::to_string(sidecarPort);
		if (getaddrinfo(host.c_str(), service.c_str(), &hints, &addresses) != 0)
		{
			error = "Could not resolve the VP target address.";
			return false;
		}

		SocketGuard sock;
		bool connectCancelled = false;
		for (addrinfo* addr = addresses; addr; addr = addr->ai_next)
		{
			if (cancel && cancel->load(std::memory_order_acquire))
			{
				connectCancelled = true;
				break;
			}
			SocketGuard attempt;
			attempt.value = ::socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol);
			if (attempt.value == INVALID_SOCKET)
				continue;
			u_long nonblocking = 1;
			ioctlsocket(attempt.value, FIONBIO, &nonblocking);
			const int connected = connect(attempt.value, addr->ai_addr, static_cast<int>(addr->ai_addrlen));
			if (connected == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK)
				continue;
			// Winsock2 signals refused non-blocking connect() via exceptfds (NOT writefds);
			// poll both writable & excepts in bounded 100 ms slices so refused ports return
			// immediately instead of stalling 3,000 ms and UI close cancels within <= 100 ms.
			const ULONGLONG connectDeadline = GetTickCount64() + 3000ULL;
			int ready = 0;
			for (;;)
			{
				const ULONGLONG now = GetTickCount64();
				if (now >= connectDeadline)
					break;
				if (cancel && cancel->load(std::memory_order_acquire))
				{
					connectCancelled = true;
					break;
				}
				const ULONGLONG rem = connectDeadline - now;
				const long sliceMs = static_cast<long>((std::min<ULONGLONG>)(rem, 100ULL));
				fd_set writable;
				fd_set excepts;
				FD_ZERO(&writable);
				FD_ZERO(&excepts);
				FD_SET(attempt.value, &writable);
				FD_SET(attempt.value, &excepts);
				timeval tv{};
				tv.tv_sec = sliceMs / 1000L;
				tv.tv_usec = (sliceMs % 1000L) * 1000L;
				ready = select(0, nullptr, &writable, &excepts, &tv);
				if (ready != 0)
					break;
			}
			if (connectCancelled)
				break;
			if (ready <= 0)
				continue;
			int sockErr = 0;
			int optLen = sizeof(sockErr);
			if (getsockopt(attempt.value, SOL_SOCKET, SO_ERROR,
				reinterpret_cast<char*>(&sockErr), &optLen) == SOCKET_ERROR || sockErr != 0)
			{
				continue;
			}
			nonblocking = 0;
			ioctlsocket(attempt.value, FIONBIO, &nonblocking);
			sock.value = attempt.value;
			attempt.value = INVALID_SOCKET;
			break;
		}
		freeaddrinfo(addresses);
		if (connectCancelled)
		{
			error = "Cancelled waiting for VideoProcessor.";
			return false;
		}
		if (sock.value == INVALID_SOCKET)
		{
			error = "Could not connect to VideoProcessor.";
			return false;
		}
		setsockopt(sock.value, SOL_SOCKET, SO_RCVTIMEO,
			reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
		setsockopt(sock.value, SOL_SOCKET, SO_SNDTIMEO,
			reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

		if (!SendAll(sock.value, wire.data(), wire.size()))
		{
			error = "Failed to send request to VideoProcessor.";
			return false;
		}
		bool timedOut = false;
		bool cancelled = false;
		std::array<uint8_t, VpvSidecarRpc::kHeaderBytes> header{};
		if (!RecvAll(sock.value, header.data(), header.size(), timeoutMs, cancel, timedOut, cancelled))
		{
			error = cancelled
				? "Cancelled waiting for VideoProcessor to reply."
				: timedOut
					? "Timed out waiting for VideoProcessor to reply."
					: "VideoProcessor closed the connection before replying.";
			return false;
		}
		uint16_t respOp = 0;
		uint32_t respLen = 0;
		if (!VpvSidecarRpc::ParseHeader(header.data(), header.size(), respOp, respLen))
		{
			error = "Invalid RPC response header from VideoProcessor.";
			return false;
		}
		std::vector<uint8_t> respPayload(respLen);
		if (respLen != 0 && !RecvAll(sock.value, respPayload.data(), respLen, timeoutMs, cancel, timedOut, cancelled))
		{
			error = cancelled
				? "Cancelled waiting for VideoProcessor to reply."
				: timedOut
					? "Timed out waiting for VideoProcessor to reply."
					: "Incomplete RPC response payload from VideoProcessor.";
			return false;
		}
		if ((respOp & ErrorFlag) != 0)
		{
			size_t cursor = 0;
			std::string message;
			if (ReadString(respPayload, cursor, message) && !message.empty())
				error = message;
			else
				error = "VideoProcessor returned an RPC error.";
			return false;
		}
		if (respOp != static_cast<uint16_t>(operation | ResponseFlag))
		{
			error = "Unexpected RPC response operation from VideoProcessor.";
			return false;
		}
		responsePayload = std::move(respPayload);
		return true;
	}
}

namespace VpvRpcClient
{
	bool RunProjectorTest(
		const std::string& host,
		uint16_t port,
		ProjectorTestResult& result,
		std::string& error,
		const std::atomic<bool>* cancel)
	{
		result = {};
		std::vector<uint8_t> resp;
		if (!ExchangeFrame(host, port, kOpProjectorTest, {}, 50000, resp, error, cancel))
			return false;
		if (resp.size() < 2)
		{
			error = "Truncated projector test response.";
			return false;
		}
		result.pass = resp[0] != 0;
		result.refused = resp[1] != 0;
		size_t cursor = 2;
		if (!ConfigurationRpcProtocol::ReadString(resp, cursor, result.summary) ||
			!ConfigurationRpcProtocol::ReadString(resp, cursor, result.details))
		{
			error = "Malformed projector test response.";
			return false;
		}
		return true;
	}

	bool Calibration(
		const std::string& host,
		uint16_t port,
		const std::string& command,
		const std::string& arguments,
		std::string& status,
		std::string& error)
	{
		status.clear();
		std::vector<uint8_t> payload;
		if (!ConfigurationRpcProtocol::WriteString(payload, command) ||
			!ConfigurationRpcProtocol::WriteString(payload, arguments))
		{
			error = "Calibration request exceeded the RPC limit.";
			return false;
		}
		std::vector<uint8_t> resp;
		if (!ExchangeFrame(host, port, kOpCalibration, payload, 50000, resp, error))
			return false;
		size_t cursor = 0;
		if (!ConfigurationRpcProtocol::ReadString(resp, cursor, status))
		{
			error = "Malformed calibration response.";
			return false;
		}
		return true;
	}
}
