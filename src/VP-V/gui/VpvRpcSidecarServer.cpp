// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>

#include <winsock2.h>
#include <ws2tcpip.h>

#include <DebugLog.h>
#include <VP-V/gui/VpvRpcSidecarPolicy.h>
#include <VP-V/gui/VpvRpcSidecarServer.h>
#include <VP-V/modules/control/config/VpvSidecarRpcWire.h>

#include <algorithm>
#include <array>
#include <set>
#include <limits>
#include <system_error>
#include <vector>

#pragma comment(lib, "Ws2_32.lib")

namespace
{
using namespace ConfigurationRpcProtocol;

constexpr DWORD kUiWaitMilliseconds = 15000;
constexpr DWORD kStartedUiWaitMilliseconds = 30000;
constexpr int kSocketWaitMilliseconds = 5000;

Frame MakeErrorResponse(uint16_t requestOperation, const std::string& message)
{
	Frame result;
	result.operation = static_cast<uint16_t>(requestOperation |
		ResponseFlag | ErrorFlag);
	WriteString(result.payload, message);
	return result;
}

bool PrivatePeer(const sockaddr_in& peer)
{
	return VpvSidecarRpc::IsPrivatePeer(peer);
}

bool ReceiveExact(SOCKET sock, uint8_t* data, size_t length)
{
	const ULONGLONG started = GetTickCount64();
	while (length != 0)
	{
		if (GetTickCount64() - started >= static_cast<ULONGLONG>(kSocketWaitMilliseconds))
			return false;
		const int chunk = static_cast<int>((std::min<size_t>)(length,
			static_cast<size_t>((std::numeric_limits<int>::max)())));
		const int received = recv(sock, reinterpret_cast<char*>(data), chunk, 0);
		if (received <= 0)
			return false;
		data += received;
		length -= static_cast<size_t>(received);
	}
	return true;
}

bool SendExact(SOCKET sock, const uint8_t* data, size_t length)
{
	const ULONGLONG deadline = ::GetTickCount64() +
		static_cast<ULONGLONG>(kSocketWaitMilliseconds);
	while (length != 0)
	{
		if (::GetTickCount64() >= deadline)
			return false;
		const int chunk = static_cast<int>((std::min<size_t>)(length,
			static_cast<size_t>((std::numeric_limits<int>::max)())));
		const int sent = send(sock, reinterpret_cast<const char*>(data), chunk, 0);
		if (sent <= 0)
			return false;
		data += sent;
		length -= static_cast<size_t>(sent);
	}
	return true;
}
} // namespace

VpvRpcSidecarServer::Pending::Pending()
{
	completion = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

VpvRpcSidecarServer::Pending::~Pending()
{
	if (completion)
		::CloseHandle(static_cast<HANDLE>(completion));
}

VpvRpcSidecarServer::~VpvRpcSidecarServer()
{
	Stop();
}

bool VpvRpcSidecarServer::Start(void* dialogWindow, unsigned int requestMessage,
	uint16_t tcpPort, std::string& error, bool allowLan)
{
	if (worker_.joinable() || socketsStarted_ || !dialogWindow ||
		!::IsWindow(static_cast<HWND>(dialogWindow)) || !requestMessage)
	{
		error = "Invalid VP-V sidecar RPC server state.";
		return false;
	}
	WSADATA data{};
	if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
	{
		error = "Winsock initialization failed.";
		return false;
	}
	socketsStarted_ = true;

	const SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (listener == INVALID_SOCKET)
	{
		error = "Could not create the VP-V sidecar RPC socket.";
		Stop();
		return false;
	}
	BOOL exclusive = TRUE;
	if (setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
		reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == SOCKET_ERROR)
	{
		error = "Could not reserve the VP-V sidecar RPC port.";
		closesocket(listener);
		Stop();
		return false;
	}
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(VpvSidecarRpc::BindAddressHostOrder(allowLan));
	address.sin_port = htons(tcpPort);
	if (bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR ||
		listen(listener, 8) == SOCKET_ERROR)
	{
		error = "Could not bind VP-V sidecar RPC TCP port " + std::to_string(tcpPort) + ".";
		closesocket(listener);
		Stop();
		return false;
	}
	sockaddr_in bound{};
	int boundSize = sizeof(bound);
	if (getsockname(listener, reinterpret_cast<sockaddr*>(&bound), &boundSize) == SOCKET_ERROR)
	{
		error = "Could not inspect the VP-V sidecar RPC port.";
		closesocket(listener);
		Stop();
		return false;
	}

	boundTcpPort_ = ntohs(bound.sin_port);
	allowLan_ = allowLan;
	refusedPeers_.store(0);
	dialogWindow_ = dialogWindow;
	requestMessage_ = requestMessage;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		activeClient_ = static_cast<uintptr_t>(-1);
	}
	stopping_.store(false);
	listener_.store(static_cast<uintptr_t>(listener));
	try
	{
		worker_ = std::thread(&VpvRpcSidecarServer::Run, this);
	}
	catch (const std::system_error&)
	{
		error = "Could not start VP-V sidecar RPC worker thread.";
		Stop();
		return false;
	}
	return true;
}

void VpvRpcSidecarServer::Stop()
{
	stopping_.store(true);
	uintptr_t clientToClose = static_cast<uintptr_t>(-1);
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (activeClient_ != static_cast<uintptr_t>(-1))
		{
			clientToClose = activeClient_;
		}
		for (auto& entry : pending_)
		{
			if (entry.second && entry.second->completion)
				::SetEvent(static_cast<HANDLE>(entry.second->completion));
		}
	}
	if (clientToClose != static_cast<uintptr_t>(-1))
	{
		// Only shutdown() here so Winsock never recycles the numeric SOCKET handle
		// while worker_ is still inside HandleClient(); Run() owns closesocket().
		shutdown(static_cast<SOCKET>(clientToClose), SD_BOTH);
	}
	if (worker_.joinable())
		worker_.join();
	else
	{
		const uintptr_t listener = listener_.exchange(static_cast<uintptr_t>(-1));
		if (listener != static_cast<uintptr_t>(-1))
			closesocket(static_cast<SOCKET>(listener));
	}
	{
		std::lock_guard<std::mutex> lock(mutex_);
		pending_.clear();
	}
	if (socketsStarted_)
	{
		WSACleanup();
		socketsStarted_ = false;
	}
	boundTcpPort_ = 0;
}

std::shared_ptr<VpvRpcSidecarServer::Pending> VpvRpcSidecarServer::TakePending(uint64_t id)
{
	std::lock_guard<std::mutex> lock(mutex_);
	const auto found = pending_.find(id);
	if (found == pending_.end() || stopping_.load())
		return {};
	found->second->started = true;
	return found->second;
}

void VpvRpcSidecarServer::Complete(const std::shared_ptr<Pending>& pending)
{
	if (pending && pending->completion)
		::SetEvent(static_cast<HANDLE>(pending->completion));
}

ConfigurationRpcProtocol::Frame VpvRpcSidecarServer::Dispatch(const Frame& request)
{
	const auto pending = std::make_shared<Pending>();
	if (!pending->completion)
		return MakeErrorResponse(request.operation,
			"Could not allocate a VP-V sidecar RPC completion event.");
	pending->request = request;
	uint64_t id = 0;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (stopping_.load())
			return MakeErrorResponse(request.operation, "VideoProcessor is stopping.");
		id = nextId_++;
		pending_.emplace(id, pending);
	}
	if (!::PostMessageW(static_cast<HWND>(dialogWindow_), requestMessage_,
		static_cast<WPARAM>(id), 0))
	{
		std::lock_guard<std::mutex> lock(mutex_);
		pending_.erase(id);
		return MakeErrorResponse(request.operation,
			"The VideoProcessor VP-V sidecar owner is unavailable.");
	}
	DWORD waited = ::WaitForSingleObject(
		static_cast<HANDLE>(pending->completion), kUiWaitMilliseconds);
	if (waited == WAIT_TIMEOUT)
	{
		bool started = false;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			started = pending->started;
			if (!started)
				pending_.erase(id);
		}
		if (started)
		{
			waited = ::WaitForSingleObject(
				static_cast<HANDLE>(pending->completion), kStartedUiWaitMilliseconds);
		}
	}
	{
		std::lock_guard<std::mutex> lock(mutex_);
		pending_.erase(id);
	}
	if (waited != WAIT_OBJECT_0 || stopping_.load())
		return MakeErrorResponse(request.operation,
			"VP-V sidecar request timed out; refresh the target before retrying.");
	return pending->response;
}

void VpvRpcSidecarServer::HandleClient(uintptr_t rawSocket)
{
	const SOCKET client = static_cast<SOCKET>(rawSocket);
	const int timeout = kSocketWaitMilliseconds;
	setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
		reinterpret_cast<const char*>(&timeout), sizeof(timeout));
	setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
		reinterpret_cast<const char*>(&timeout), sizeof(timeout));

	std::array<uint8_t, VpvSidecarRpc::kHeaderBytes> header{};
	if (!ReceiveExact(client, header.data(), header.size()))
		return;
	uint16_t operation = 0;
	uint32_t payloadBytes = 0;
	if (!VpvSidecarRpc::ParseHeader(header.data(), header.size(), operation, payloadBytes) ||
		(operation & (ResponseFlag | ErrorFlag)) != 0)
	{
		return;
	}
	Frame request;
	request.operation = operation;
	request.payload.resize(payloadBytes);
	if (stopping_.load())
		return;
	if (payloadBytes != 0 && !ReceiveExact(client, request.payload.data(), payloadBytes))
		return;

	const Frame response = Dispatch(request);
	if (stopping_.load())
		return;
	const std::vector<uint8_t> encoded = VpvSidecarRpc::EncodeFrame(response);
	if (encoded.empty())
		return;
	SendExact(client, encoded.data(), encoded.size());
}

void VpvRpcSidecarServer::Run()
{
	std::set<std::string> loggedRefusals;   // one log line per refused peer address
	while (!stopping_.load())
	{
		const uintptr_t current = listener_.load();
		if (current == static_cast<uintptr_t>(-1))
			break;
		fd_set ready;
		FD_ZERO(&ready);
		FD_SET(static_cast<SOCKET>(current), &ready);
		timeval timeout{};
		timeout.tv_usec = 200000;
		const int selected = select(0, &ready, nullptr, nullptr, &timeout);
		if (selected <= 0)
			continue;
		sockaddr_in peer{};
		int peerSize = sizeof(peer);
		const SOCKET client = accept(static_cast<SOCKET>(current),
			reinterpret_cast<sockaddr*>(&peer), &peerSize);
		if (client == INVALID_SOCKET)
			continue;
		if (!VpvSidecarRpc::AcceptPeer(peer, allowLan_))
		{
			refusedPeers_.fetch_add(1);
			char text[INET_ADDRSTRLEN] = {};
			if (!inet_ntop(AF_INET, &peer.sin_addr, text, sizeof(text)))
				text[0] = 0;
			if (loggedRefusals.insert(text).second)
				DebugLog::Log("VP-V RPC sidecar refused LAN peer %s (rpc_sidecar_allow_lan is off)", text);
			closesocket(client);
		}
		else if (PrivatePeer(peer))
		{
			bool shouldHandle = false;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				if (!stopping_.load())
				{
					activeClient_ = static_cast<uintptr_t>(client);
					shouldHandle = true;
				}
			}
			if (shouldHandle)
			{
				HandleClient(static_cast<uintptr_t>(client));
				bool closeHere = false;
				{
					std::lock_guard<std::mutex> lock(mutex_);
					if (activeClient_ == static_cast<uintptr_t>(client))
					{
						activeClient_ = static_cast<uintptr_t>(-1);
						closeHere = true;
					}
				}
				if (closeHere)
					closesocket(client);
			}
			else
			{
				closesocket(client);
			}
		}
		else
		{
			refusedPeers_.fetch_add(1);
			char text[INET_ADDRSTRLEN] = {};
			if (!inet_ntop(AF_INET, &peer.sin_addr, text, sizeof(text)))
				text[0] = 0;
			if (loggedRefusals.insert(text).second)
				DebugLog::Log("VP-V RPC sidecar refused non-private peer %s", text);
			closesocket(client);
		}
	}
	const uintptr_t listener = listener_.exchange(static_cast<uintptr_t>(-1));
	if (listener != static_cast<uintptr_t>(-1))
		closesocket(static_cast<SOCKET>(listener));
}
