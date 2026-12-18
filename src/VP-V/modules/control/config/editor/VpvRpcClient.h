// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

namespace VpvRpcClient
{
	// VP-V RPC extension operations (disjoint from Bill's Operation 1..9; matches VpvGui::kRpcOp*).
	constexpr uint16_t kOpProjectorTest = 0x0100;
	constexpr uint16_t kOpCalibration = 0x0101;

	struct ProjectorTestResult
	{
		bool pass = false;
		bool refused = false;
		std::string summary;
		std::string details;
	};

	bool RunProjectorTest(
		const std::string& host,
		uint16_t port,
		ProjectorTestResult& result,
		std::string& error,
		const std::atomic<bool>* cancel = nullptr);

	bool Calibration(
		const std::string& host,
		uint16_t port,
		const std::string& command,
		const std::string& arguments,
		std::string& status,
		std::string& error);
}
