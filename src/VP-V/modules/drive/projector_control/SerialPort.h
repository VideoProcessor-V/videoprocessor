// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>
#include <string>

// Byte transport for the LED drive module's projector protocols (and, later,
// the Stage 9 light sensor). Synchronous with timeouts; each driver owns the
// thread that uses its port. Tests substitute a fake implementation.
namespace LedDrive
{
	class ISerialPort
	{
	public:
		virtual ~ISerialPort() = default;
		// port: "COM1".."COM256"; 8 data bits, no parity, one stop bit, no flow
		// control.
		virtual bool Open(const std::string& port, int baud, std::string& error) = 0;
		virtual void Close() = 0;
		virtual bool IsOpen() const = 0;
		// Discards anything received but not yet read.
		virtual void DiscardInput() = 0;
		virtual bool Write(const std::string& bytes, std::string& error) = 0;
		// Reads up to and excluding '\r'; '\n' is dropped. False on timeout,
		// with line empty: a partial line is kept for the next call (audit
		// 2026-10-16). A failed read closes the port (IsOpen() false).
		virtual bool ReadLine(int timeoutMs, std::string& line) = 0;
	};

	// Bounded CR / LF / CRLF serial line framer shared by Win32SerialPort and
	// NamedPipeLoopbackPort:
	//  - Accepts '\r', '\n', and split '\r\n' across short reads without emitting
	//    spurious empty lines between '\r' and '\n'.
	//  - Caps buffered unterminated bytes at kMaxPendingBytes (4096) and discards
	//    the ENTIRE oversized unframed burst through its next line delimiter so a
	//    hostile/noisy tail can never be spliced into a forged valid reply/lux line.
	class SerialLineBuffer
	{
	public:
		static constexpr size_t kMaxPendingBytes = 4096u;

		void Reset() noexcept
		{
			pending_.clear();
			skipNextLf_ = false;
			discardingOversized_ = false;
		}

		void Append(const char* data, size_t count)
		{
			if (!data || count == 0)
				return;
			size_t i = 0;
			if (skipNextLf_)
			{
				skipNextLf_ = false;
				if (data[0] == '\n')
				{
					++i;
					if (i >= count)
						return;
				}
			}
			if (discardingOversized_ && pending_.empty())
			{
				while (i < count && data[i] != '\r' && data[i] != '\n')
					++i;
				if (i >= count)
					return;
				const char term = data[i++];
				discardingOversized_ = false;
				if (term == '\r')
				{
					if (i < count && data[i] == '\n')
						++i;
					else if (i >= count)
						skipNextLf_ = true;
				}
				if (i >= count)
					return;
			}
			pending_.append(data + i, count - i);
			EnforceCapIfNoDelimiter();
		}

		bool PopLine(std::string& line)
		{
			line.clear();
			for (;;)
			{
				if (skipNextLf_ && !pending_.empty())
				{
					skipNextLf_ = false;
					if (pending_[0] == '\n')
						pending_.erase(0, 1);
				}
				const size_t delim = pending_.find_first_of("\r\n");
				if (delim == std::string::npos)
				{
					EnforceCapIfNoDelimiter();
					return false;
				}
				const char term = pending_[delim];
				size_t consume = delim + 1u;
				if (term == '\r')
				{
					if (consume < pending_.size() && pending_[consume] == '\n')
						++consume;
					else if (consume == pending_.size())
						skipNextLf_ = true;
				}
				if (discardingOversized_ || delim > kMaxPendingBytes)
				{
					pending_.erase(0, consume);
					discardingOversized_ = false;
					continue;
				}
				line.assign(pending_, 0, delim);
				pending_.erase(0, consume);
				return true;
			}
		}

		size_t PendingSize() const noexcept { return pending_.size(); }
		bool IsDiscardingOversized() const noexcept { return discardingOversized_; }

	private:
		void EnforceCapIfNoDelimiter()
		{
			if (pending_.size() > kMaxPendingBytes &&
				pending_.find_first_of("\r\n") == std::string::npos)
			{
				pending_.clear();
				discardingOversized_ = true;
			}
		}

		std::string pending_;
		bool skipNextLf_ = false;
		bool discardingOversized_ = false;
	};

	// Win32 implementation: CreateFile on \\.\COMn, SetCommState,
	// SetCommTimeouts.
	class Win32SerialPort : public ISerialPort
	{
	public:
		Win32SerialPort();
		~Win32SerialPort() override;
		bool Open(const std::string& port, int baud, std::string& error) override;
		void Close() override;
		bool IsOpen() const override;
		void DiscardInput() override;
		bool Write(const std::string& bytes, std::string& error) override;
		bool ReadLine(int timeoutMs, std::string& line) override;

	private:
		void* handle;
		SerialLineBuffer lineBuffer;
	};

	std::unique_ptr<ISerialPort> CreateWin32SerialPort();
}
