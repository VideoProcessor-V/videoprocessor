// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Lightweight TCP sidecar RPC server for VP-V operations (ProjectorTest 0x0100,
// Calibration 0x0101) listening on VpvSidecarRpc::SidecarPortFor(billRpcPort) so
// Bill's ConfigurationRpcProtocol.h and ConfigurationRpcServer.cpp stay at 0 edits.
//
// Like Bill's ConfigurationRpcServer, the socket worker never touches VP runtime
// or MFC UI state directly: it posts a numbered request message to the dialog HWND
// and waits for the UI thread to complete it.

#include <ConfigurationRpcProtocol.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

class VpvRpcSidecarServer
{
public:
	struct Pending
	{
		ConfigurationRpcProtocol::Frame request;
		ConfigurationRpcProtocol::Frame response;
		void* completion = nullptr;
		bool started = false;
		Pending();
		~Pending();
		Pending(const Pending&) = delete;
		Pending& operator=(const Pending&) = delete;
	};

	VpvRpcSidecarServer() = default;
	~VpvRpcSidecarServer();
	VpvRpcSidecarServer(const VpvRpcSidecarServer&) = delete;
	VpvRpcSidecarServer& operator=(const VpvRpcSidecarServer&) = delete;

	// allowLan false (the default, VpvRpcSidecarPolicy.h): listen on loopback only and close any non-loopback peer.
	bool Start(void* dialogWindow, unsigned int requestMessage,
		uint16_t tcpPort, std::string& error, bool allowLan = false);
	void Stop();
	uint16_t BoundTcpPort() const { return boundTcpPort_; }
	bool AllowLan() const { return allowLan_; }
	// Peers closed right after accept() because the policy refused them (counted for every refusal).
	uint32_t RefusedPeerCount() const { return refusedPeers_.load(); }
	std::shared_ptr<Pending> TakePending(uint64_t id);
	void Complete(const std::shared_ptr<Pending>& pending);

private:
	void Run();
	void HandleClient(uintptr_t clientSocket);
	ConfigurationRpcProtocol::Frame Dispatch(
		const ConfigurationRpcProtocol::Frame& request);

	std::atomic<bool> stopping_{ false };
	std::atomic<uintptr_t> listener_{ static_cast<uintptr_t>(-1) };
	std::thread worker_;
	void* dialogWindow_ = nullptr;
	unsigned int requestMessage_ = 0;
	std::mutex mutex_;
	uintptr_t activeClient_ = static_cast<uintptr_t>(-1);
	uint64_t nextId_ = 1;
	std::map<uint64_t, std::shared_ptr<Pending>> pending_;
	bool socketsStarted_ = false;
	uint16_t boundTcpPort_ = 0;
	bool allowLan_ = false;
	std::atomic<uint32_t> refusedPeers_{ 0 };
};
