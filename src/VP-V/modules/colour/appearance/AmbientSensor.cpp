// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/colour/appearance/AmbientSensor.h>

#include "DebugLog.h"

#include <cctype>
#include <chrono>
#include <cmath>
#include <locale>
#include <sstream>
#if defined(_HAS_CXX17) && _HAS_CXX17
#include <charconv>
#endif

namespace Ambient
{
	namespace
	{
		std::string Trim(const std::string& value)
		{
			size_t begin = 0, end = value.size();
			while (begin < end && std::isspace(static_cast<unsigned char>(value[begin]))) ++begin;
			while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;
			return value.substr(begin, end - begin);
		}

		bool StartsWithNoCase(const std::string& value, const char* prefix, size_t& length)
		{
			length = 0;
			while (prefix[length])
			{
				if (length >= value.size() ||
					std::tolower(static_cast<unsigned char>(value[length])) != prefix[length])
					return false;
				++length;
			}
			return true;
		}

		bool IsAsciiDigit(char c)
		{
			return c >= '0' && c <= '9';
		}

		// Locale-independent, decimal-only unsigned floating-point prefix parser (rejects "0x...", "NaN", "Inf", signs, and comma decimals).
		bool ParseDecimalLuxPrefix(const std::string& line, double& valueOut, size_t& consumedOut)
		{
			size_t pos = 0;
			const size_t n = line.size();
			size_t digits = 0;
			while (pos < n && IsAsciiDigit(line[pos]))
			{
				++pos;
				++digits;
			}
			if (pos < n && line[pos] == '.')
			{
				++pos;
				while (pos < n && IsAsciiDigit(line[pos]))
				{
					++pos;
					++digits;
				}
			}
			if (digits == 0)
				return false;
			if (pos < n && (line[pos] == 'e' || line[pos] == 'E'))
			{
				size_t expPos = pos + 1;
				if (expPos < n && (line[expPos] == '+' || line[expPos] == '-'))
					++expPos;
				size_t expDigits = 0;
				while (expPos < n && IsAsciiDigit(line[expPos]))
				{
					++expPos;
					++expDigits;
				}
				if (expDigits == 0)
					return false;
				pos = expPos;
			}
			if (pos < n && (line[pos] == 'x' || line[pos] == 'X' || line[pos] == '.' || line[pos] == ','))
				return false;
			double value = 0.0;
#if defined(_HAS_CXX17) && _HAS_CXX17
			const char* const first = line.data();
			const char* const last = first + pos;
			const auto res = std::from_chars(first, last, value, std::chars_format::general);
			if (res.ec != std::errc{} || res.ptr != last)
				return false;
#else
			std::istringstream iss(line.substr(0, pos));
			iss.imbue(std::locale::classic());
			if (!(iss >> value) || !iss.eof())
				return false;
#endif
			// Upper physical illuminance bound (1e9 lux; direct sunlight is ~1.3e5 lux) prevents
			// IEEE-754 double values > FLT_MAX (e.g. "1e308") from overflowing float consumers to +Inf.
			constexpr double kMaxPhysicalLux = 1.0e9;
			if (!std::isfinite(value) || value < 0.0 || value > kMaxPhysicalLux)
				return false;
			valueOut = value;
			consumedOut = pos;
			return true;
		}
	}

	bool ParseLuxLine(const std::string& raw, double& lux)
	{
		std::string line = Trim(raw);
		size_t length = 0;
		if (StartsWithNoCase(line, "lux", length))
		{
			line = Trim(line.substr(length));
			if (line.empty() || (line[0] != '=' && line[0] != ':'))
				return false;
			line = Trim(line.substr(1));
		}
		if (line.empty() || !(IsAsciiDigit(line[0]) || line[0] == '.'))
			return false;
		double value = 0.0;
		size_t consumed = 0;
		if (!ParseDecimalLuxPrefix(line, value, consumed))
			return false;
		std::string rest = Trim(line.substr(consumed));
		if (!rest.empty())
		{
			std::string lower;
			for (char c : rest)
				lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			if (lower != "lux" && lower != "lx")
				return false;
		}
		lux = value;
		return true;
	}

	void SensorReader::Start(const std::string& port, int baud, PortFactory portFactory, Timing timingIn)
	{
		std::lock_guard<std::mutex> lifecycleGuard(lifecycle);
		StopWorker();
		{
			std::lock_guard<std::mutex> guard(mutex);
			portName = port;
			baudRate = baud;
			factory = std::move(portFactory);
			timing = timingIn;
			stopping = false;
			status = "starting";
		}
		running.store(true, std::memory_order_release);
		try
		{
			worker = std::thread(&SensorReader::Run, this);
		}
		catch (...)
		{
			running.store(false, std::memory_order_release);
			throw;
		}
	}

	void SensorReader::Stop()
	{
		std::lock_guard<std::mutex> lifecycleGuard(lifecycle);
		StopWorker();
	}

	void SensorReader::StopWorker()
	{
		{
			std::lock_guard<std::mutex> guard(mutex);
			stopping = true;
		}
		wake.notify_all();
		if (worker.joinable())
			worker.join();
		running.store(false, std::memory_order_release);
	}

	bool SensorReader::Newest(uint64_t& sequence, double& lux) const
	{
		std::lock_guard<std::mutex> guard(mutex);
		if (readingSequence == sequence)
			return false;
		sequence = readingSequence;
		lux = readingLux;
		return true;
	}

	std::string SensorReader::Port() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return portName;
	}

	int SensorReader::Baud() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return baudRate;
	}

	std::string SensorReader::Status() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return status;
	}

	void SensorReader::SetStatus(const std::string& value)
	{
		bool changed = false;
		{
			std::lock_guard<std::mutex> guard(mutex);
			changed = value != status;
			status = value;
		}
		if (changed)
			DebugLog::Log("Room light sensor: %s", value.c_str());
	}

	bool SensorReader::WaitStop(int ms)
	{
		std::unique_lock<std::mutex> guard(mutex);
		return wake.wait_for(guard, std::chrono::milliseconds(ms), [this] { return stopping; });
	}

	void SensorReader::Run()
	{
		std::string localPortName;
		int localBaudRate = 115200;
		PortFactory localFactory;
		Timing localTiming;
		{
			std::lock_guard<std::mutex> guard(mutex);
			if (stopping)
				return;
			localPortName = portName;
			localBaudRate = baudRate;
			localFactory = factory;
			localTiming = timing;
		}
		for (;;)
		{
			{
				std::lock_guard<std::mutex> guard(mutex);
				if (stopping)
					return;
			}
			std::unique_ptr<LedDrive::ISerialPort> port = localFactory ? localFactory() : nullptr;
			std::string error;
			if (!port || !port->Open(localPortName, localBaudRate, error))
			{
				SetStatus(localPortName + ": cannot open" + (error.empty() ? std::string() : " (" + error + ")"));
				if (WaitStop(localTiming.retryMs))
					return;
				continue;
			}
			SetStatus(localPortName + " open, waiting for readings");
			port->DiscardInput();
			auto lastLine = std::chrono::steady_clock::now();
			bool reading = false;
			for (;;)
			{
				{
					std::lock_guard<std::mutex> guard(mutex);
					if (stopping)
					{
						port->Close();
						return;
					}
				}
				// Slice ReadLine waits into <= 50 ms steps checking `stopping` so UI-thread Stop()
				// joins promptly instead of blocking for the full 1,000 ms readTimeoutMs.
				std::string line;
				bool complete = false;
				const int totalReadWaitMs = (std::max)(1, localTiming.readTimeoutMs);
				const auto readDeadline = std::chrono::steady_clock::now() +
					std::chrono::milliseconds(totalReadWaitMs);
				for (;;)
				{
					{
						std::lock_guard<std::mutex> guard(mutex);
						if (stopping)
						{
							port->Close();
							return;
						}
					}
					const auto sliceNow = std::chrono::steady_clock::now();
					const long long remMs = std::chrono::duration_cast<std::chrono::milliseconds>(
						readDeadline - sliceNow).count();
					const int sliceMs = static_cast<int>((std::max<long long>)(1, (std::min<long long>)(remMs, 50)));
					complete = port->ReadLine(sliceMs, line);
					if (complete || !port->IsOpen() || std::chrono::steady_clock::now() >= readDeadline)
						break;
				}
				const auto now = std::chrono::steady_clock::now();
				double lux = 0.0;
				if (complete && ParseLuxLine(line, lux))
				{
					lastLine = now;
					{
						std::lock_guard<std::mutex> guard(mutex);
						++readingSequence;
						readingLux = lux;
					}
					if (!reading)
						SetStatus(localPortName + " reading");
					reading = true;
				}
				if (!port->IsOpen() ||
					std::chrono::duration_cast<std::chrono::milliseconds>(now - lastLine).count() > localTiming.silenceReopenMs)
				{
					SetStatus(localPortName + ": no readings, reopening");
					port->Close();
					break;
				}
			}
			if (WaitStop(localTiming.retryMs))
				return;
		}
	}
}
