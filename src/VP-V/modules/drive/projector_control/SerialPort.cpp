// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/drive/projector_control/SerialPort.h>

#ifndef VP_CONFIGFILE_STANDALONE
#include <DebugLog.h>
#endif
#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

namespace LedDrive
{
	Win32SerialPort::Win32SerialPort() : handle(INVALID_HANDLE_VALUE)
	{
	}

	Win32SerialPort::~Win32SerialPort()
	{
		Close();
	}

	bool Win32SerialPort::Open(const std::string& port, int baud, std::string& error)
	{
		Close();
		const std::string path = "\\\\.\\" + port;
		HANDLE opened = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
			nullptr, OPEN_EXISTING, 0, nullptr);
		if (opened == INVALID_HANDLE_VALUE)
		{
			error = "cannot open " + port + " (Windows error " +
				std::to_string(GetLastError()) + ")";
			return false;
		}
		DCB dcb{};
		dcb.DCBlength = sizeof(dcb);
		if (!GetCommState(opened, &dcb))
		{
			error = "cannot read " + port + " settings";
			CloseHandle(opened);
			return false;
		}
		dcb.BaudRate = static_cast<DWORD>(baud);
		dcb.ByteSize = 8;
		dcb.Parity = NOPARITY;
		dcb.StopBits = ONESTOPBIT;
		dcb.fBinary = TRUE;
		dcb.fParity = FALSE;
		dcb.fOutxCtsFlow = FALSE;
		dcb.fOutxDsrFlow = FALSE;
		dcb.fDsrSensitivity = FALSE;
		dcb.fOutX = FALSE;
		dcb.fInX = FALSE;
		dcb.fDtrControl = DTR_CONTROL_ENABLE;
		dcb.fRtsControl = RTS_CONTROL_ENABLE;
		// audit 2026-10-16: a line error must not abort every later read
		// (ReadFile failing now closes the port).
		dcb.fAbortOnError = FALSE;
		COMMTIMEOUTS timeouts{};
		// Reads return as soon as a byte is available or after the per-call
		// total; ReadLine sets the total for each call.
		timeouts.ReadIntervalTimeout = MAXDWORD;
		timeouts.ReadTotalTimeoutMultiplier = MAXDWORD;
		timeouts.ReadTotalTimeoutConstant = 50;
		timeouts.WriteTotalTimeoutConstant = 500;
		if (!SetCommState(opened, &dcb) || !SetCommTimeouts(opened, &timeouts))
		{
			error = "cannot configure " + port + " (" + std::to_string(baud) + " 8N1)";
			CloseHandle(opened);
			return false;
		}
		PurgeComm(opened, PURGE_RXCLEAR | PURGE_TXCLEAR);
		handle = opened;
		pending.clear();
		return true;
	}

	void Win32SerialPort::Close()
	{
		if (handle != INVALID_HANDLE_VALUE)
			CloseHandle(static_cast<HANDLE>(handle));
		handle = INVALID_HANDLE_VALUE;
		pending.clear();
	}

	bool Win32SerialPort::IsOpen() const
	{
		return handle != INVALID_HANDLE_VALUE;
	}

	void Win32SerialPort::DiscardInput()
	{
		pending.clear();
		if (IsOpen())
			PurgeComm(static_cast<HANDLE>(handle), PURGE_RXCLEAR);
	}

	bool Win32SerialPort::Write(const std::string& bytes, std::string& error)
	{
		if (!IsOpen())
		{
			error = "port is not open";
			return false;
		}
		DWORD written = 0;
		const BOOL ok = WriteFile(static_cast<HANDLE>(handle), bytes.data(),
			static_cast<DWORD>(bytes.size()), &written, nullptr);
		if (!ok || written != bytes.size())
		{
			const DWORD err = GetLastError();
			PurgeComm(static_cast<HANDLE>(handle), PURGE_TXABORT | PURGE_TXCLEAR);
			if (!ok && (err == ERROR_ACCESS_DENIED || err == ERROR_GEN_FAILURE ||
				err == ERROR_BAD_COMMAND || err == ERROR_DEVICE_NOT_CONNECTED))
			{
				Close();
			}
			error = "write failed (Windows error " + std::to_string(err) + ")";
			return false;
		}
		return true;
	}

	bool Win32SerialPort::ReadLine(int timeoutMs, std::string& line)
	{
		line.clear();
		if (!IsOpen()) return false;
		const auto deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(timeoutMs);
		for (;;)
		{
			const size_t cr = pending.find('\r');
			if (cr != std::string::npos)
			{
				for (char c : pending.substr(0, cr))
					if (c != '\n') line += c;
				pending.erase(0, cr + 1);
				return true;
			}
			const auto now = std::chrono::steady_clock::now();
			if (now >= deadline) break;
			COMMTIMEOUTS timeouts{};
			timeouts.ReadIntervalTimeout = MAXDWORD;
			timeouts.ReadTotalTimeoutMultiplier = MAXDWORD;
			timeouts.ReadTotalTimeoutConstant = static_cast<DWORD>(std::max<long long>(1,
				std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()));
			timeouts.WriteTotalTimeoutConstant = 500;
			SetCommTimeouts(static_cast<HANDLE>(handle), &timeouts);
			char buffer[64];
			DWORD read = 0;
			if (!ReadFile(static_cast<HANDLE>(handle), buffer, sizeof(buffer), &read, nullptr))
			{
				// audit 2026-10-16: a failed read (device unplugged) closes the
				// port, so its owner reopens it with its back-off instead of
				// calling straight back into a failing read (100% CPU).
				Close();
				return false;
			}
			if (read == 0)
			{
				// audit 2026-10-16: some USB serial drivers return at once with
				// nothing after an unplug; a failing ClearCommError tells.
				DWORD errors = 0;
				COMSTAT status{};
				if (!ClearCommError(static_cast<HANDLE>(handle), &errors, &status))
				{
					Close();
					return false;
				}
			}
			pending.append(buffer, read);
			// Kept partial lines are bounded: noise without a CR never grows it.
			if (pending.size() > 4096) pending.erase(0, pending.size() - 4096);
		}
		// audit 2026-10-16: a timeout keeps the partial line in `pending` for
		// the next call (a reply split across the driver's short reads was
		// lost); only a complete line is returned.
		return false;
	}

	namespace
	{
		void LogLoopbackNote(const std::string& message)
		{
#ifndef VP_CONFIGFILE_STANDALONE
			DebugLog::Log("%s", message.c_str());
#else
			OutputDebugStringA((message + "\n").c_str());
#endif
		}

		// L1/L3: Test-only env-switch reader & strict validator for VP_TEST_LED_LOOPBACK_PIPE.
		// Mirrors VpDiagnostics' env-gated test-switch contract (kept local here because
		// projector_control forbids renderer/DXGI/libplacebo dependencies; see README.md).
		// Allows ONLY \\.\pipe\vp-test-<suffix> where <suffix> is non-empty [A-Za-z0-9_-]+
		// so Win32 path normalization (e.g. \..\COM9) can never redirect to a real device.
		bool IsValidLoopbackPipeName(const char* value, size_t len)
		{
			static constexpr const char kLoopbackPrefix[] = "\\\\.\\pipe\\vp-test-";
			static constexpr size_t kPrefixLen = sizeof(kLoopbackPrefix) - 1;
			if (!value || len <= kPrefixLen || len >= 256)
				return false;
			if (std::strncmp(value, kLoopbackPrefix, kPrefixLen) != 0)
				return false;
			for (size_t i = kPrefixLen; i < len; ++i)
			{
				const unsigned char ch = static_cast<unsigned char>(value[i]);
				const bool ok = (ch >= 'A' && ch <= 'Z') ||
					(ch >= 'a' && ch <= 'z') ||
					(ch >= '0' && ch <= '9') ||
					ch == '_' || ch == '-';
				if (!ok)
					return false;
			}
			return true;
		}

		bool ReadLoopbackPipeFromEnvironment(std::string& outPipePath)
		{
			outPipePath.clear();
			char pipeBuf[256] = {};
			const DWORD len = GetEnvironmentVariableA("VP_TEST_LED_LOOPBACK_PIPE", pipeBuf,
				static_cast<DWORD>(sizeof(pipeBuf)));
			if (len == 0)
				return false;
			if (len >= sizeof(pipeBuf) || !IsValidLoopbackPipeName(pipeBuf, static_cast<size_t>(len)))
			{
				LogLoopbackNote("LedDrive: ignoring invalid VP_TEST_LED_LOOPBACK_PIPE value (must match \\\\.\\pipe\\vp-test-[A-Za-z0-9_-]+)");
				return false;
			}
			outPipePath.assign(pipeBuf, static_cast<size_t>(len));
			return true;
		}

		// Test-only Win32 named-pipe loopback byte transport (opt-in strictly via
		// VP_TEST_LED_LOOPBACK_PIPE=\\.\pipe\vp-test-[A-Za-z0-9_-]+). Allows end-to-end renderer
		// plugin tests to drive real BarcoAsciiDriver + LedDriveModule + LED compensation.glsl
		// across the DLL boundary without physical RS-232 hardware. Production runs leave
		// the env var unset and always construct Win32SerialPort unchanged.
		class NamedPipeLoopbackPort : public ISerialPort
		{
		public:
			explicit NamedPipeLoopbackPort(std::string pipePathIn)
				: pipePath(std::move(pipePathIn)), handle(INVALID_HANDLE_VALUE)
			{
			}

			~NamedPipeLoopbackPort() override
			{
				Close();
			}

			bool Open(const std::string&, int, std::string& error) override
			{
				Close();
				HANDLE opened = INVALID_HANDLE_VALUE;
				DWORD lastErr = 0;
				for (int attempt = 0; attempt < 10; ++attempt)
				{
					// L2: SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION prevents pipe server impersonation.
					opened = CreateFileA(pipePath.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
						nullptr, OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
					if (opened != INVALID_HANDLE_VALUE)
						break;
					lastErr = GetLastError();
					if (lastErr == ERROR_PIPE_BUSY)
					{
						WaitNamedPipeA(pipePath.c_str(), 100);
						continue;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
				}
				if (opened == INVALID_HANDLE_VALUE)
				{
					error = "cannot open loopback pipe " + pipePath + " (Windows error " +
						std::to_string(lastErr) + ")";
					return false;
				}
				DWORD mode = PIPE_READMODE_BYTE | PIPE_WAIT;
				SetNamedPipeHandleState(opened, &mode, nullptr, nullptr);
				handle = opened;
				pending.clear();
				if (!loggedTransport)
				{
					// L3 (Rule 4): Always make active test loopback transport visible in logs.
					LogLoopbackNote("LedDrive: transport loopback " + pipePath);
					loggedTransport = true;
				}
				return true;
			}

			void Close() override
			{
				if (handle != INVALID_HANDLE_VALUE)
					CloseHandle(static_cast<HANDLE>(handle));
				handle = INVALID_HANDLE_VALUE;
				pending.clear();
			}

			bool IsOpen() const override
			{
				return handle != INVALID_HANDLE_VALUE;
			}

			void DiscardInput() override
			{
				pending.clear();
				if (!IsOpen())
					return;
				for (;;)
				{
					DWORD avail = 0;
					if (!PeekNamedPipe(static_cast<HANDLE>(handle), nullptr, 0, nullptr, &avail, nullptr) || avail == 0)
						break;
					char scratch[256];
					DWORD toRead = (std::min)(avail, static_cast<DWORD>(sizeof(scratch)));
					DWORD got = 0;
					if (!ReadFile(static_cast<HANDLE>(handle), scratch, toRead, &got, nullptr) || got == 0)
						break;
				}
			}

			bool Write(const std::string& bytes, std::string& error) override
			{
				if (!IsOpen())
				{
					error = "port is not open";
					return false;
				}
				size_t offset = 0;
				while (offset < bytes.size())
				{
					DWORD written = 0;
					if (!WriteFile(static_cast<HANDLE>(handle), bytes.data() + offset,
						static_cast<DWORD>(bytes.size() - offset), &written, nullptr) || written == 0)
					{
						error = "loopback write failed (Windows error " + std::to_string(GetLastError()) + ")";
						Close();
						return false;
					}
					offset += written;
				}
				return true;
			}

			bool ReadLine(int timeoutMs, std::string& line) override
			{
				line.clear();
				if (!IsOpen())
					return false;
				const auto deadline = std::chrono::steady_clock::now() +
					std::chrono::milliseconds((std::max)(0, timeoutMs));
				for (;;)
				{
					const size_t cr = pending.find('\r');
					if (cr != std::string::npos)
					{
						for (char c : pending.substr(0, cr))
							if (c != '\n') line += c;
						pending.erase(0, cr + 1);
						return true;
					}
					DWORD avail = 0;
					if (!PeekNamedPipe(static_cast<HANDLE>(handle), nullptr, 0, nullptr, &avail, nullptr))
					{
						Close();
						return false;
					}
					if (avail > 0)
					{
						char buffer[256];
						const DWORD toRead = (std::min)(avail, static_cast<DWORD>(sizeof(buffer)));
						DWORD read = 0;
						if (!ReadFile(static_cast<HANDLE>(handle), buffer, toRead, &read, nullptr))
						{
							Close();
							return false;
						}
						if (read > 0)
						{
							pending.append(buffer, read);
							if (pending.size() > 4096)
								pending.erase(0, pending.size() - 4096);
							continue;
						}
					}
					if (std::chrono::steady_clock::now() >= deadline)
						break;
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				return false;
			}

		private:
			std::string pipePath;
			void* handle;
			std::string pending;
			bool loggedTransport = false;
		};
	}

	std::unique_ptr<ISerialPort> CreateWin32SerialPort()
	{
		std::string pipePath;
		if (ReadLoopbackPipeFromEnvironment(pipePath))
			return std::make_unique<NamedPipeLoopbackPort>(std::move(pipePath));
		return std::make_unique<Win32SerialPort>();
	}
}
