// The Beta suite as a native test DLL (VideoProcessor-BetaTestsHost): one test
// method runs the suite's entry, with its output written to VP_TEST_OUT (or
// beta-test-output.txt in the working directory). Environment switches
// (VP_TEST_GPU, VP_TEST_MATRIX, VP_TEST_TIMING, VP_TEST_SCENARIO, ...) pass
// through vstest to the test host. Smart App Control on the development laptop
// blocks new builds of the suite's program, not DLLs loaded by Microsoft's
// signed test host (owner 2026-10-13).
#include <CppUnitTest.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <io.h>
#include <iostream>
#include <string>

int RunBetaTestMain();

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	class ScopedStdioRedirect
	{
	public:
		explicit ScopedStdioRedirect(const std::string& path)
		{
			const int outFd = _fileno(stdout);
			const int errFd = _fileno(stderr);
			m_savedStdout = outFd >= 0 ? _dup(outFd) : -1;
			m_savedStderr = errFd >= 0 ? _dup(errFd) : -1;
			FILE* out = nullptr;
			// "w+": the suite's output is read back below through this stream (freopen_s opens the file
			// without sharing, so a second open of the path would fail).
			m_openStatus = static_cast<int>(freopen_s(&out, path.c_str(), "w+", stdout));
			if (m_openStatus == 0)
			{
				const int newOutFd = _fileno(stdout);
				const int curErrFd = _fileno(stderr);
				if (newOutFd >= 0 && curErrFd >= 0)
					_dup2(newOutFd, curErrFd);
				std::ios::sync_with_stdio(true);
			}
		}

		~ScopedStdioRedirect()
		{
			Restore();
		}

		ScopedStdioRedirect(const ScopedStdioRedirect&) = delete;
		ScopedStdioRedirect& operator=(const ScopedStdioRedirect&) = delete;

		int OpenStatus() const { return m_openStatus; }

		std::string FlushAndReadBack() const
		{
			std::cout.flush();
			std::cerr.flush();
			std::fflush(stdout);
			std::fflush(stderr);
			std::string output;
			if (m_openStatus == 0 && !m_restored && std::fseek(stdout, 0, SEEK_SET) == 0)
			{
				char buffer[4096];
				for (size_t got; (got = std::fread(buffer, 1, sizeof(buffer), stdout)) > 0;)
					output.append(buffer, got);
				std::fseek(stdout, 0, SEEK_END);
			}
			return output;
		}

		void Restore()
		{
			if (m_restored)
				return;
			m_restored = true;
			std::cout.flush();
			std::cerr.flush();
			std::fflush(stdout);
			std::fflush(stderr);
			if (m_openStatus == 0)
			{
				if (m_savedStdout >= 0)
				{
					const int curOutFd = _fileno(stdout);
					if (curOutFd >= 0)
						_dup2(m_savedStdout, curOutFd);
				}
				else
				{
					FILE* nulOut = nullptr;
					freopen_s(&nulOut, "NUL", "w", stdout);
				}
				if (m_savedStderr >= 0)
				{
					const int curErrFd = _fileno(stderr);
					if (curErrFd >= 0)
						_dup2(m_savedStderr, curErrFd);
				}
				else
				{
					FILE* nulErr = nullptr;
					freopen_s(&nulErr, "NUL", "w", stderr);
				}
			}
			if (m_savedStdout >= 0)
			{
				_close(m_savedStdout);
				m_savedStdout = -1;
			}
			if (m_savedStderr >= 0)
			{
				_close(m_savedStderr);
				m_savedStderr = -1;
			}
		}

	private:
		int m_savedStdout = -1;
		int m_savedStderr = -1;
		int m_openStatus = -1;
		bool m_restored = false;
	};
}

TEST_CLASS(BetaSuite)
{
public:
	BEGIN_TEST_METHOD_ATTRIBUTE(RunBetaSuite)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(RunBetaSuite)
	{
		char* value = nullptr;
		size_t length = 0;
		std::string path = "beta-test-output.txt";
		if (_dupenv_s(&value, &length, "VP_TEST_OUT") == 0 && value && *value)
			path = value;
		std::free(value);

		ScopedStdioRedirect redirect(path);
		Assert::AreEqual(0, redirect.OpenStatus(),
			L"cannot open the output file (VP_TEST_OUT)");

		int result = -1;
		bool threw = false;
		std::string caughtError;
		try
		{
			result = RunBetaTestMain();
		}
		catch (const std::exception& ex)
		{
			threw = true;
			caughtError = ex.what() ? ex.what() : "(std::exception with null what())";
		}
		catch (...)
		{
			threw = true;
			caughtError = "unknown non-std exception";
		}

		// Read back and restore stdout/stderr before any Logger/Assert call so beta-test-output.txt
		// stays on disk unlocked and TRX always captures diagnostic output even on exception.
		const std::string output = redirect.FlushAndReadBack();
		redirect.Restore();

		// The gate passes only when the suite reached its last stage: a run that stopped early (a
		// report mode, an early return) must not read as a pass. VP_TEST_REPORT_MODE=1 accepts a
		// report run (exit code 3, "MODE <name>: gate not run") without the whole chain.
		char* reportValue = nullptr;
		size_t reportLength = 0;
		const bool reportMode = _dupenv_s(&reportValue, &reportLength, "VP_TEST_REPORT_MODE") == 0 && reportValue &&
			std::string(reportValue) == "1";
		std::free(reportValue);

		// Evidence lines of the fork-only stages (BetaRan in BetaGpuTests.cpp): echoed so they reach the TRX.
		for (size_t pos = 0; pos < output.size();)
		{
			size_t end = output.find('\n', pos);
			if (end == std::string::npos) end = output.size();
			const std::string line = output.substr(pos, end - pos);
			if (line.rfind("BETA-RAN ", 0) == 0) Logger::WriteMessage((line + "\n").c_str());
			pos = end + 1;
		}

		if (threw)
		{
			if (!output.empty())
				Logger::WriteMessage(("Beta suite captured output before exception:\n" + output + "\n").c_str());
			const std::string msg = "Beta suite threw an unhandled exception: " + caughtError;
			Logger::WriteMessage((msg + "\n").c_str());
			Assert::Fail(std::wstring(msg.begin(), msg.end()).c_str());
		}

		const bool wholeChain = output.find("PASS Beta whole chain") != std::string::npos;
		Logger::WriteMessage(("Beta suite exit code " + std::to_string(result) + (wholeChain ? "; whole chain passed" :
			"; whole chain NOT reached") + (reportMode ? " (VP_TEST_REPORT_MODE=1)" : "") + "\n").c_str());
		if (result == 3)
		{
			Assert::IsTrue(reportMode, L"a Beta report mode ran (MODE <name>: gate not run in the output file): "
				L"the gate did not run; set VP_TEST_REPORT_MODE=1 for a report run");
			return;
		}
		if (result != 0 || (!wholeChain && !reportMode))
		{
			if (!output.empty())
				Logger::WriteMessage(("Beta suite captured output on failure:\n" + output + "\n").c_str());
		}
		Assert::AreEqual(0, result, L"the Beta suite failed: see the output file");
		Assert::IsTrue(wholeChain || reportMode,
			L"the Beta suite returned 0 without \"PASS Beta whole chain\": the gate did not complete (see the output file)");
	}
};
