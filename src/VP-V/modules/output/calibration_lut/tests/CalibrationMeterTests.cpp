// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include "CalibrationTestSupport.h"

#include <VP-V/modules/output/calibration_lut/calibration/ArgyllInstall.h>
#include <VP-V/modules/output/calibration_lut/calibration/Meter.h>
#include <VP-V/modules/output/calibration_lut/calibration/MeterCatalog.h>
#include <VP-V/modules/output/calibration_lut/calibration/Spotread.h>
#include <VP-V/modules/output/calibration_lut/calibration/Terminal.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <VP-V/tests/support/VpvTestText.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Calibration;
using namespace CalibrationTest;

// Automatic calibration: the meter under the real Windows pseudo-console,
// driven exactly as VP drives spotread, with the fake spotread executable
// (src/VideoProcessor-FakeSpotread) playing the recorded transcripts in
// data/spotread: readings, a sensor-calibration prompt, a failed reading, no
// instrument, a hung instrument (timeout and the process ended), an unexpected
// exit, plus `spotread -?` for discovery. CPU only, no meter.
//
// CalibrationHardwareTests::RealMeterReadsThroughSpotread (VP_TEST_METER=1) is
// the same path on a real meter and ArgyllCMS install.
namespace
{
	std::string g_folder;

	std::string Env(const char* name)
	{
		char* value = nullptr;
		size_t size = 0;
		std::string out;
		if (_dupenv_s(&value, &size, name) == 0 && value) out = value;
		std::free(value);
		return out;
	}

	std::string ReadText(const std::string& path)
	{
		std::ifstream file(path, std::ios::binary);
		std::stringstream s;
		s << file.rdbuf();
		return s.str();
	}

	// A scratch folder holding the fake as spotread.exe, under a name with a
	// space (VP must quote the path).
	std::string FakeFolder()
	{
		if (!g_folder.empty()) return g_folder;
		char base[MAX_PATH];
		GetTempPathA(MAX_PATH, base);
		const std::string folder = std::string(base) + "vp spotread fake " + std::to_string(GetCurrentProcessId());
		CreateDirectoryA(folder.c_str(), nullptr);
		CreateDirectoryA((folder + "\\bin").c_str(), nullptr);
		const std::string fake = FakeSpotreadPath();
		Assert::IsTrue(GetFileAttributesA(fake.c_str()) != INVALID_FILE_ATTRIBUTES,
			L"x64\\Release\\test-tools\\fake_spotread.exe is missing: build VideoProcessor-FakeSpotread");
		Assert::IsTrue(CopyFileA(fake.c_str(), (folder + "\\bin\\spotread.exe").c_str(), FALSE) != FALSE);
		g_folder = folder;
		return folder;
	}

	using VpvTestSupport::Wide;   // W6 fix B2: the one VP-V copy (tests/support/VpvTestText.h)

	struct FakeRun
	{
		std::string log;
		std::unique_ptr<SpotreadMeter> meter;

		FakeRun(const std::string& script, double readTimeout = 10.0, const SpotreadOptions& arguments = SpotreadOptions())
		{
			const std::string folder = FakeFolder();
			log = folder + "\\" + script + ".log";
			DeleteFileA(log.c_str());
			SetEnvironmentVariableA("FAKE_SPOTREAD_SCRIPT", TranscriptPath(script).c_str());
			SetEnvironmentVariableA("FAKE_SPOTREAD_LOG", log.c_str());
			SpotreadMeterOptions o;
			o.spotread = Wide(folder + "\\bin\\spotread.exe");
			o.arguments = arguments;
			o.readTimeoutSeconds = readTimeout;
			o.openTimeoutSeconds = 15.0;
			o.closeTimeoutSeconds = 2.0;
			meter.reset(new SpotreadMeter(o, [] { return CreateConPtyTerminal(); }));
		}
		~FakeRun()
		{
			if (meter) Logger::WriteMessage(("transcript:\n" + meter->Transcript() + "\nlog:\n" + Log() + "\n").c_str());
			meter.reset();
			SetEnvironmentVariableA("FAKE_SPOTREAD_SCRIPT", nullptr);
			SetEnvironmentVariableA("FAKE_SPOTREAD_LOG", nullptr);
		}
		std::string Log() const { return ReadText(log); }
	};

	std::wstring Message(const MeterResult& r)
	{
		return Wide(std::string(ToString(r.status)) + ": " + r.message);
	}

	// Deterministic in-process ITerminal that emits one scripted chunk per
	// Read() after its configured virtual delay, advancing *clock without
	// wall-clock sleeps.
	class SteppedTerminal final : public ITerminal
	{
	public:
		struct Step
		{
			double delaySeconds;
			std::string chunk;
			bool requireKey;
		};

		SteppedTerminal(std::vector<Step> stepsIn, double* clockIn)
			: steps(std::move(stepsIn)), clock(clockIn)
		{
		}

		bool Start(const std::wstring& program, const std::wstring&, const std::wstring&, std::string& error) override
		{
			if (program.empty()) { error = "no program"; return false; }
			return true;
		}

		bool Write(const std::string& bytes) override
		{
			if (exited) return false;
			for (char c : bytes)
			{
				if (c == 'q' || c == 'Q' || c == 27)
				{
					exited = true;
					exitCode = 0;
				}
				else
					++pendingKeys;
			}
			return true;
		}

		bool Read(std::string& output, int timeoutMs) override
		{
			const double dt = timeoutMs > 0 ? timeoutMs / 1000.0 : 0.0;
			if (exited || cursor >= steps.size())
			{
				if (clock) *clock += dt;
				return false;
			}
			Step& step = steps[cursor];
			if (step.requireKey)
			{
				if (pendingKeys == 0)
				{
					if (clock) *clock += dt;
					return false;
				}
				--pendingKeys;
				step.requireKey = false;
			}
			if (step.delaySeconds > dt + 1e-12)
			{
				step.delaySeconds -= dt;
				if (clock) *clock += dt;
				return false;
			}
			if (clock && step.delaySeconds > 0.0) *clock += step.delaySeconds;
			step.delaySeconds = 0.0;
			output += step.chunk;
			++cursor;
			return true;
		}

		bool Exited(unsigned long& code) override
		{
			code = exitCode;
			return exited;
		}

		void Terminate() override
		{
			exited = true;
			exitCode = 1;
		}

	private:
		std::vector<Step> steps;
		size_t cursor = 0;
		double* clock = nullptr;
		int pendingKeys = 0;
		bool exited = false;
		unsigned long exitCode = 0;
	};
}

namespace VideoProcessorTest
{
	TEST_CLASS(CalibrationMeterTests)
	{
	public:
		TEST_CLASS_INITIALIZE(RequireConPty)
		{
			Assert::IsTrue(ConPtyAvailable(), L"this Windows has no pseudo-console");
		}

		TEST_METHOD(FakeSpotreadReadsThroughThePseudoConsole)
		{
			SpotreadOptions args;
			args.displayType = "l";
			FakeRun run("i1d3_session.txt", 10.0, args);
			MeterResult r = run.meter->Open();
			Assert::IsTrue(r.status == MeterStatus::Ok, Message(r).c_str());
			r = run.meter->Read();
			Assert::IsTrue(r.status == MeterStatus::Ok, Message(r).c_str());
			Assert::AreEqual(95.047, r.xyz[0], 1e-6);
			Assert::AreEqual(100.0, r.xyz[1], 1e-6);
			Assert::AreEqual(108.883, r.xyz[2], 1e-6);
			r = run.meter->Read();
			Assert::AreEqual(21.26, r.xyz[1], 1e-6);
			r = run.meter->Read();
			Assert::AreEqual(0.013, r.xyz[1], 1e-9);
			run.meter->Close();
			const std::string log = run.Log();
			Logger::WriteMessage(("fake log:\n" + log).c_str());
			Assert::IsTrue(log.find("args: -e -x -y l") != std::string::npos);
			// Three spaces (readings) then q, through the console's key input.
			size_t keys = 0, pos = 0;
			while ((pos = log.find("key: 32", pos)) != std::string::npos) { ++keys; ++pos; }
			Assert::AreEqual(size_t(3), keys);
			Assert::IsTrue(log.find("key: 113") != std::string::npos);
		}

		TEST_METHOD(FakeSpotreadCalibrationPrompt)
		{
			FakeRun run("i1pro_calibration.txt");
			MeterResult r = run.meter->Open();
			Assert::IsTrue(r.status == MeterStatus::NeedsUserAction, Message(r).c_str());
			Assert::IsTrue(r.message.find("white calibration reference") != std::string::npos);
			r = run.meter->Continue();
			Assert::IsTrue(r.status == MeterStatus::Ok, Message(r).c_str());
			r = run.meter->Read();
			Assert::IsTrue(r.status == MeterStatus::Ok, Message(r).c_str());
			Assert::AreEqual(50.0, r.xyz[1], 1e-6);
		}

		TEST_METHOD(FakeSpotreadFailedReading)
		{
			FakeRun run("read_failure.txt");
			Assert::IsTrue(run.meter->Open().status == MeterStatus::Ok);
			MeterResult r = run.meter->Read();
			Assert::IsTrue(r.status == MeterStatus::ReadFailed, Message(r).c_str());
			Assert::IsTrue(r.error == SpotreadErrorKind::TooDark);
			r = run.meter->Read();
			Assert::IsTrue(r.status == MeterStatus::Ok, Message(r).c_str());
			Assert::AreEqual(0.047, r.xyz[1], 1e-9);
		}

		TEST_METHOD(FakeSpotreadNoInstrument)
		{
			FakeRun run("no_instrument.txt");
			const MeterResult r = run.meter->Open();
			Assert::IsTrue(r.status == MeterStatus::Fatal, Message(r).c_str());
			Assert::IsTrue(r.error == SpotreadErrorKind::NoInstrument, Message(r).c_str());
			Assert::IsFalse(run.meter->IsOpen());
		}

		TEST_METHOD(FakeSpotreadHangTimesOutAndIsEnded)
		{
			FakeRun run("hang.txt", 3.0);
			Assert::IsTrue(run.meter->Open().status == MeterStatus::Ok);
			const auto start = std::chrono::steady_clock::now();
			const MeterResult r = run.meter->Read();
			const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
			Assert::IsTrue(r.status == MeterStatus::Timeout, Message(r).c_str());
			Assert::IsTrue(seconds >= 2.9 && seconds < 12.0, std::to_wstring(seconds).c_str());
			Assert::IsFalse(run.meter->IsOpen());
			// The meter can be opened again (the hung process was ended, not left holding the console).
			FakeRun again("i1d3_session.txt");
			Assert::IsTrue(again.meter->Open().status == MeterStatus::Ok);
			Assert::IsTrue(again.meter->Read().status == MeterStatus::Ok);
		}

		TEST_METHOD(FakeSpotreadUnexpectedExit)
		{
			FakeRun run("crash.txt");
			Assert::IsTrue(run.meter->Open().status == MeterStatus::Ok);
			const MeterResult r = run.meter->Read();
			Assert::IsTrue(r.status == MeterStatus::Fatal, Message(r).c_str());
			Assert::IsTrue(r.message.find("exit code 3") != std::string::npos, Message(r).c_str());
		}

		TEST_METHOD(ProbeRunsUsageAndExplainsAMissingInstall)
		{
			const std::string folder = FakeFolder();
			const ArgyllProbe probe = ProbeArgyll(Wide(folder));
			Logger::WriteMessage((probe.Summary() + "\n").c_str());
			Assert::IsTrue(probe.found);
			Assert::IsTrue(probe.ran, Wide(probe.error).c_str());
			Assert::IsTrue(probe.usage.recognised);
			Assert::AreEqual(std::string("3.5.0"), probe.usage.version);
			Assert::AreEqual(size_t(1), probe.usage.instruments.size());
			Assert::AreEqual(std::string("i1d3"), std::string(MatchInstrument(probe.usage.instruments[0].name)->id));
			Assert::IsTrue(probe.Summary().find("Meter 1: X-Rite i1 DisplayPro") != std::string::npos);
			const ArgyllProbe missing = ProbeArgyll(L"Z:\\Nowhere\\Argyll");
			Assert::IsFalse(missing.found);
			Assert::IsTrue(missing.Summary().find("ArgyllCMS was not found") == 0);
			Assert::IsTrue(missing.Summary().find("Z:\\Nowhere\\Argyll") != std::string::npos);
		}

		TEST_METHOD(RunCapturedEndsAHungProgram)
		{
			const std::string folder = FakeFolder();
			SetEnvironmentVariableA("FAKE_SPOTREAD_SCRIPT", TranscriptPath("hang_now.txt").c_str());
			std::string output, error;
			unsigned long code = 0;
			const std::wstring exe = Wide(folder + "\\bin\\spotread.exe");
			const auto start = std::chrono::steady_clock::now();
			const bool ok = RunCaptured(exe, L"\"" + exe + L"\" -e", 1500, output, code, error);
			const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
			SetEnvironmentVariableA("FAKE_SPOTREAD_SCRIPT", nullptr);
			Assert::IsFalse(ok);
			Assert::IsTrue(error.find("did not finish") != std::string::npos, Wide(error).c_str());
			Assert::IsTrue(seconds >= 1.4 && seconds < 6.0, std::to_wstring(seconds).c_str());
		}

		// CT-H2: optional USB meter and serial projector tests must have their own prerequisite kinds
		// (SKIP-NO-METER / VP_TEST_REQUIRE_METER, SKIP-NO-PROJECTOR / VP_TEST_REQUIRE_PROJECTOR)
		// isolated from VP_TEST_REQUIRE_HARDWARE=1 (which arms the GPU/host hardware gate).
		TEST_METHOD(PeripheralPrerequisiteKindsIsolateMeterAndProjectorFromHardwareGate)
		{
			using HP = HardwarePrerequisites::Kind;
			Assert::AreEqual(std::string("SKIP-NO-METER"), std::string(HardwarePrerequisites::KindMarker(HP::Meter)));
			Assert::AreEqual(std::string("VP_TEST_REQUIRE_METER"), std::string(HardwarePrerequisites::KindEnvName(HP::Meter)));
			Assert::AreEqual(std::string("SKIP-NO-PROJECTOR"), std::string(HardwarePrerequisites::KindMarker(HP::Projector)));
			Assert::AreEqual(std::string("VP_TEST_REQUIRE_PROJECTOR"), std::string(HardwarePrerequisites::KindEnvName(HP::Projector)));

			struct EnvGuard
			{
				const char* name;
				bool had = false;
				std::string saved;
				explicit EnvGuard(const char* n) : name(n)
				{
					char* v = nullptr;
					size_t sz = 0;
					if (_dupenv_s(&v, &sz, name) == 0 && v) { had = true; saved = v; }
					std::free(v);
					_putenv_s(name, "");
				}
				~EnvGuard() { _putenv_s(name, had ? saved.c_str() : ""); }
				void Set(const char* v) { _putenv_s(name, v); }
			};

			EnvGuard all("VP_TEST_REQUIRE_ALL");
			EnvGuard hw("VP_TEST_REQUIRE_HARDWARE");
			EnvGuard gpu("VP_TEST_REQUIRE_GPU");
			EnvGuard meter("VP_TEST_REQUIRE_METER");
			EnvGuard proj("VP_TEST_REQUIRE_PROJECTOR");

			// With GPU/host hardware gate armed, Kind::Hardware fails (negative control proving the gate is active),
			// while optional peripherals (Kind::Meter, Kind::Projector) remain non-fatal.
			hw.Set("1");
			gpu.Set("1");
			Assert::IsTrue(HardwarePrerequisites::Required(HP::Hardware),
				L"negative control: VP_TEST_REQUIRE_HARDWARE=1 arms Kind::Hardware");
			Assert::IsTrue(HardwarePrerequisites::Required(HP::Gpu),
				L"negative control: VP_TEST_REQUIRE_GPU=1 arms Kind::Gpu");
			Assert::IsFalse(HardwarePrerequisites::Required(HP::Meter),
				L"Kind::Meter must not fail under VP_TEST_REQUIRE_HARDWARE=1 / VP_TEST_REQUIRE_GPU=1");
			Assert::IsFalse(HardwarePrerequisites::Required(HP::Projector),
				L"Kind::Projector must not fail under VP_TEST_REQUIRE_HARDWARE=1 / VP_TEST_REQUIRE_GPU=1");

			// Dedicated peripheral env vars arm only their own kind.
			hw.Set("");
			gpu.Set("");
			meter.Set("1");
			Assert::IsTrue(HardwarePrerequisites::Required(HP::Meter));
			Assert::IsFalse(HardwarePrerequisites::Required(HP::Projector));
			meter.Set("");
			proj.Set("1");
			Assert::IsFalse(HardwarePrerequisites::Required(HP::Meter));
			Assert::IsTrue(HardwarePrerequisites::Required(HP::Projector));

			// VP_TEST_REQUIRE_ALL=1 arms every kind including Meter and Projector.
			proj.Set("");
			all.Set("1");
			Assert::IsTrue(HardwarePrerequisites::Required(HP::Meter));
			Assert::IsTrue(HardwarePrerequisites::Required(HP::Projector));
		}

		// W6 fix B2 (S2, tests-tools M4): the HDR PQ calibration leg's prerequisite (Kind::PqOutput, SKIP-NO-PQ-OUTPUT) is armed by
		// VP_TEST_REQUIRE_HARDWARE=1, which the chain gate sets, so an SDR-only output fails the leg there (listed as the known failure
		// S5-HIGH-01) instead of passing silently. The peripheral variables do not arm it, and it does not arm the peripherals.
		TEST_METHOD(PqOutputPrerequisiteFailsUnderTheHardwareGate)
		{
			using HP = HardwarePrerequisites::Kind;
			Assert::AreEqual(std::string("SKIP-NO-PQ-OUTPUT"), std::string(HardwarePrerequisites::KindMarker(HP::PqOutput)));
			Assert::AreEqual(std::string("VP_TEST_REQUIRE_HARDWARE"), std::string(HardwarePrerequisites::KindEnvName(HP::PqOutput)));

			struct EnvGuard
			{
				const char* name;
				bool had = false;
				std::string saved;
				explicit EnvGuard(const char* n) : name(n)
				{
					char* v = nullptr;
					size_t sz = 0;
					if (_dupenv_s(&v, &sz, name) == 0 && v) { had = true; saved = v; }
					std::free(v);
					_putenv_s(name, "");
				}
				~EnvGuard() { _putenv_s(name, had ? saved.c_str() : ""); }
				void Set(const char* v) { _putenv_s(name, v); }
			};

			EnvGuard all("VP_TEST_REQUIRE_ALL");
			EnvGuard hw("VP_TEST_REQUIRE_HARDWARE");
			EnvGuard gpu("VP_TEST_REQUIRE_GPU");
			EnvGuard meter("VP_TEST_REQUIRE_METER");
			EnvGuard proj("VP_TEST_REQUIRE_PROJECTOR");

			Assert::IsFalse(HardwarePrerequisites::Required(HP::PqOutput), L"an ordinary run only logs SKIP-NO-PQ-OUTPUT");
			Assert::IsTrue(HardwarePrerequisites::RequireOrSkip(HP::PqOutput, "PqOutputPrerequisiteFailsUnderTheHardwareGate", true, "met"),
				L"a PQ output runs the leg");
			Assert::IsFalse(HardwarePrerequisites::RequireOrSkip(HP::PqOutput, "PqOutputPrerequisiteFailsUnderTheHardwareGate", false,
				"CPU proof: not PQ"), L"an SDR output skips the leg on an ordinary run");
			hw.Set("1");
			Assert::IsTrue(HardwarePrerequisites::Required(HP::PqOutput), L"the chain gate's VP_TEST_REQUIRE_HARDWARE=1 arms Kind::PqOutput");
			Assert::IsFalse(HardwarePrerequisites::Required(HP::Meter), L"and still not the optional meter");
			hw.Set("");
			gpu.Set("1");
			meter.Set("1");
			proj.Set("1");
			Assert::IsFalse(HardwarePrerequisites::Required(HP::PqOutput), L"VP_TEST_REQUIRE_GPU / METER / PROJECTOR do not arm it");
			gpu.Set("");
			meter.Set("");
			proj.Set("");
			all.Set("1");
			Assert::IsTrue(HardwarePrerequisites::Required(HP::PqOutput), L"VP_TEST_REQUIRE_ALL=1 arms it");
		}

		// GEM-196: SpotreadMeter::Read() while in State::WaitingPrompt must loop
		// iteratively over NeedsCalibration / CalibrationComplete under one shared
		// readTimeoutSeconds deadline (never recursing and resetting the deadline),
		// and must save lastCalibrationText on WaitingPrompt -> CalibrationPrompt.
		TEST_METHOD(WaitingPromptNeedsCalibrationLoopIsIterativeAndRespectsSingleDeadline)
		{
			const std::string readyPrompt =
				"Place instrument on spot to be measured,\r\n"
				"Hit ESC or Q to exit, any other key to take a reading: ";
			const std::string needsCal = "Instrument needs a calibration\r\n";
			const std::string calDone = "Calibration complete\r\n";

			// 1) Single shared deadline enforcement: each individual event takes 0.8 s
			// (< readTimeoutSeconds == 2.0 s), so recursive Read() that resets its
			// deadline on every event never times out and eventually succeeds at 3.5 s.
			// Under a single shared deadline (0.1 + 2.0 = 2.1 s), Read() must time out.
			{
				double now = 0.0;
				std::vector<SteppedTerminal::Step> steps = {
					{ 0.0, readyPrompt, false },
					{ 0.1, ResultBlock("50.0 50.0 50.0"), true },
					{ 0.8, needsCal, false },
					{ 0.8, calDone, false },
					{ 0.8, needsCal, false },
					{ 0.8, calDone, false },
					{ 0.1, readyPrompt, false },
					{ 0.1, ResultBlock("12.0 13.0 14.0"), true }
				};
				SpotreadMeterOptions o;
				o.spotread = L"C:\\Argyll\\bin\\spotread.exe";
				o.readTimeoutSeconds = 2.0;
				o.openTimeoutSeconds = 5.0;
				o.closeTimeoutSeconds = 1.0;
				SpotreadMeter meter(o,
					[&steps, &now]() { return std::unique_ptr<ITerminal>(new SteppedTerminal(steps, &now)); },
					[&now]() { return now; });

				MeterResult r = meter.Open();
				Assert::IsTrue(r.status == MeterStatus::Ok, Message(r).c_str());
				r = meter.Read();
				Assert::IsTrue(r.status == MeterStatus::Ok, Message(r).c_str());
				Assert::AreEqual(50.0, r.xyz[1], 1e-6);

				// Meter is now in State::WaitingPrompt at t = 0.1 s.
				const double beforeWait = now;
				r = meter.Read();
				Assert::IsTrue(r.status == MeterStatus::Timeout,
					(L"WaitingPrompt must share one readTimeoutSeconds deadline, got " + Message(r)).c_str());
				Assert::IsFalse(meter.IsOpen(), L"Timeout must close the meter");
				const double elapsed = now - beforeWait;
				Assert::IsTrue(elapsed >= o.readTimeoutSeconds - 1e-6 && elapsed <= o.readTimeoutSeconds + 0.5,
					(L"Timeout elapsed " + std::to_wstring(elapsed) + L" s (expected ~2.0 s)").c_str());
				meter.Close();
			}

			// 2) Iterative burst within one shared deadline: 60 NeedsCalibration +
			// 60 CalibrationComplete events (120 iterations, 1.2 s < 5.0 s) succeed
			// without recursion overflow or spurious timeout.
			{
				double now = 0.0;
				std::vector<SteppedTerminal::Step> steps;
				steps.push_back({ 0.0, readyPrompt, false });
				steps.push_back({ 0.05, ResultBlock("40.0 40.0 40.0"), true });
				for (int i = 0; i < 60; ++i)
				{
					steps.push_back({ 0.01, needsCal, false });
					steps.push_back({ 0.01, calDone, false });
				}
				steps.push_back({ 0.05, readyPrompt, false });
				steps.push_back({ 0.05, ResultBlock("21.0 22.0 23.0"), true });

				SpotreadMeterOptions o;
				o.spotread = L"C:\\Argyll\\bin\\spotread.exe";
				o.readTimeoutSeconds = 5.0;
				o.openTimeoutSeconds = 5.0;
				o.closeTimeoutSeconds = 1.0;
				SpotreadMeter meter(o,
					[&steps, &now]() { return std::unique_ptr<ITerminal>(new SteppedTerminal(steps, &now)); },
					[&now]() { return now; });

				Assert::IsTrue(meter.Open().status == MeterStatus::Ok);
				Assert::IsTrue(meter.Read().status == MeterStatus::Ok);
				const MeterResult r = meter.Read();
				Assert::IsTrue(r.status == MeterStatus::Ok, Message(r).c_str());
				Assert::AreEqual(21.0, r.xyz[0], 1e-6);
				Assert::AreEqual(22.0, r.xyz[1], 1e-6);
				Assert::AreEqual(23.0, r.xyz[2], 1e-6);
				meter.Close();
			}

			// 3) Negative control: CalibrationPrompt received while in WaitingPrompt
			// transitions to State::Calibration AND populates lastCalibrationText so a
			// subsequent Read() before Continue() still returns that exact message
			// (pre-fix left lastCalibrationText empty on WaitingPrompt -> CalibrationPrompt).
			{
				double now = 0.0;
				std::vector<SteppedTerminal::Step> steps = {
					{ 0.0, readyPrompt, false },
					{ 0.05, ResultBlock("60.0 60.0 60.0"), true },
					{ 0.05, needsCal, false },
					{ 0.05, "Place instrument on white calibration tile,\r\nHit any key to continue: ", false },
					{ 0.05, calDone, true },
					{ 0.05, readyPrompt, false },
					{ 0.05, ResultBlock("71.0 72.0 73.0"), true }
				};
				SpotreadMeterOptions o;
				o.spotread = L"C:\\Argyll\\bin\\spotread.exe";
				o.readTimeoutSeconds = 5.0;
				o.openTimeoutSeconds = 5.0;
				o.closeTimeoutSeconds = 1.0;
				SpotreadMeter meter(o,
					[&steps, &now]() { return std::unique_ptr<ITerminal>(new SteppedTerminal(steps, &now)); },
					[&now]() { return now; });

				Assert::IsTrue(meter.Open().status == MeterStatus::Ok);
				Assert::IsTrue(meter.Read().status == MeterStatus::Ok);

				const MeterResult firstPrompt = meter.Read();
				Assert::IsTrue(firstPrompt.status == MeterStatus::NeedsUserAction, Message(firstPrompt).c_str());
				Assert::IsTrue(firstPrompt.message.find("white calibration tile") != std::string::npos,
					Message(firstPrompt).c_str());

				const MeterResult repeatedPrompt = meter.Read();
				Assert::IsTrue(repeatedPrompt.status == MeterStatus::NeedsUserAction, Message(repeatedPrompt).c_str());
				Assert::IsFalse(repeatedPrompt.message.empty(),
					L"Subsequent Read() in State::Calibration must preserve lastCalibrationText");
				Assert::AreEqual(firstPrompt.message, repeatedPrompt.message,
					L"WaitingPrompt -> CalibrationPrompt must populate lastCalibrationText");

				const MeterResult cont = meter.Continue();
				Assert::IsTrue(cont.status == MeterStatus::Ok, Message(cont).c_str());
				const MeterResult afterCal = meter.Read();
				Assert::IsTrue(afterCal.status == MeterStatus::Ok, Message(afterCal).c_str());
				Assert::AreEqual(72.0, afterCal.xyz[1], 1e-6);
				meter.Close();
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ConsecutiveCalibrationPromptsAndEchoedNewlinesResetOnInputSent)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ConsecutiveCalibrationPromptsAndEchoedNewlinesResetOnInputSent)
		{
			{
				SpotreadParser parser;
				const std::vector<SpotreadEvent> first = parser.Feed(
					"Place dark cap over sensor,\r\nHit any key to continue: ");
				Assert::AreEqual(size_t(1), first.size());
				Assert::IsTrue(first[0].kind == SpotreadEventKind::CalibrationPrompt);
				Assert::IsTrue(first[0].text.find("dark cap") != std::string::npos);

				parser.OnInputSent();
				Assert::IsTrue(parser.Transcript().find("Hit any key to continue:") != std::string::npos);
				Assert::IsTrue(parser.Feed("\r\n").empty(),
					L"Echoed newline after OnInputSent must not re-fire the consumed prompt");

				const std::vector<SpotreadEvent> second = parser.Feed(
					"Now place sensor on white tile,\r\nHit any key to continue: ");
				Assert::AreEqual(size_t(1), second.size());
				Assert::IsTrue(second[0].kind == SpotreadEventKind::CalibrationPrompt);
				Assert::IsTrue(second[0].text.find("white tile") != std::string::npos);
				Assert::IsTrue(second[0].text.find("dark cap") == std::string::npos);
			}

			{
				double now = 0.0;
				std::vector<SteppedTerminal::Step> steps = {
					{ 0.0, "Place dark cap over sensor,\r\nHit any key to continue: ", false },
					{ 0.05, "\r\nNow place sensor on white tile,\r\nHit any key to continue: ", true },
					{ 0.05, "\r\nCalibration complete\r\nPlace instrument on spot to be measured,\r\nHit ESC or Q to exit, any other key to take a reading: ", true },
					{ 0.05, "\r\n" + ResultBlock("31.0 32.0 33.0"), true }
				};
				SpotreadMeterOptions o;
				o.spotread = L"C:\\Argyll\\bin\\spotread.exe";
				o.readTimeoutSeconds = 5.0;
				o.openTimeoutSeconds = 5.0;
				o.closeTimeoutSeconds = 1.0;
				SpotreadMeter meter(o,
					[&steps, &now]() { return std::unique_ptr<ITerminal>(new SteppedTerminal(steps, &now)); },
					[&now]() { return now; });

				const MeterResult step1 = meter.Open();
				Assert::IsTrue(step1.status == MeterStatus::NeedsUserAction, Message(step1).c_str());
				Assert::IsTrue(step1.message.find("dark cap") != std::string::npos);

				const MeterResult step2 = meter.Continue();
				Assert::IsTrue(step2.status == MeterStatus::NeedsUserAction, Message(step2).c_str());
				Assert::IsTrue(step2.message.find("white tile") != std::string::npos);
				Assert::IsTrue(step2.message.find("dark cap") == std::string::npos);

				const MeterResult ready = meter.Continue();
				Assert::IsTrue(ready.status == MeterStatus::Ok, Message(ready).c_str());

				const MeterResult rd = meter.Read();
				Assert::IsTrue(rd.status == MeterStatus::Ok, Message(rd).c_str());
				Assert::AreEqual(32.0, rd.xyz[1], 1e-6);
				meter.Close();
			}
		}

		TEST_METHOD(ReadClearsConsumedReadyPromptViaOnInputSent)
		{
			const std::string rp = "Place instrument on spot to be measured,\r\nHit ESC or Q to exit, any other key to take a reading: ";
			double now = 0.0;
			std::vector<SteppedTerminal::Step> st = {
				{ 0.0, rp, false }, { 0.02, "\r\n" + rp, true }, { 0.02, "\r\nDark tile,\r\nHit any key to continue: ", true }
			};
			SpotreadMeterOptions o;
			o.spotread = L"C:\\Argyll\\bin\\spotread.exe"; o.readTimeoutSeconds = o.openTimeoutSeconds = 2.0;
			SpotreadMeter meter(o, [&]() { return std::unique_ptr<ITerminal>(new SteppedTerminal(st, &now)); }, [&]() { return now; });
			Assert::IsTrue(meter.Open().status == MeterStatus::Ok);
			const MeterResult m = meter.Read(), c = meter.Read();
			Assert::IsTrue(m.status == MeterStatus::ReadFailed && m.error == SpotreadErrorKind::Misread);
			Assert::IsTrue(c.status == MeterStatus::NeedsUserAction && c.message.find("take a reading") == std::string::npos);
			meter.Close();
		}
	};

	// Gated: a real meter on a real ArgyllCMS install (VP_TEST_METER=1). Optional:
	// VP_TEST_ARGYLL (the Argyll folder; default: the usual search), VP_TEST_METER_PORT.
	// It needs no display: the meter reads whatever it faces (aim it at a lit
	// screen or a lamp). A spectro asking for its calibration is told to be
	// placed on its tile (VP_TEST_METER_CALIBRATED=1 continues after 10 s).
	// The transcript is saved to %TEMP%\vp-spotread-transcript.txt for
	// data/spotread (recorded_<meter>.txt).
	TEST_CLASS(CalibrationHardwareTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(RealMeterReadsThroughSpotread)
			TEST_METHOD_ATTRIBUTE(L"Category", L"MeterHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RealMeterReadsThroughSpotread)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Meter,
				"RealMeterReadsThroughSpotread", Env("VP_TEST_METER") == "1", "set VP_TEST_METER=1"))
				return;
			const ArgyllProbe probe = ProbeArgyll(Wide(Env("VP_TEST_ARGYLL")));
			Logger::WriteMessage((probe.Summary() + "\n").c_str());
			Assert::IsTrue(probe.found, Wide(probe.Summary()).c_str());
			Assert::IsTrue(probe.ran && probe.usage.recognised, Wide(probe.Summary()).c_str());
			Assert::IsFalse(probe.usage.instruments.empty(), L"no meter connected");
			SpotreadMeterOptions o;
			o.spotread = probe.spotread;
			o.arguments.port = std::atoi(Env("VP_TEST_METER_PORT").c_str());
			o.readTimeoutSeconds = 60.0;
			o.openTimeoutSeconds = 90.0;
			const std::string name = probe.usage.instruments[0].name;
			const MeterModel* model = MatchInstrument(name);
			o.instrumentName = name;
			SpotreadMeter meter(o, [] { return CreateConPtyTerminal(); });
			MeterResult r = meter.Open();
			if (r.status == MeterStatus::NeedsUserAction)
			{
				Logger::WriteMessage(("meter asks: " + r.message + "\n").c_str());
				Assert::IsTrue(Env("VP_TEST_METER_CALIBRATED") == "1",
					L"the meter needs its sensor calibration: place it, then rerun with VP_TEST_METER_CALIBRATED=1");
				Sleep(10000);
				r = meter.Continue();
			}
			Assert::IsTrue(r.status == MeterStatus::Ok, Message(r).c_str());
			int okReads = 0;
			for (int i = 0; i < 3; ++i)
			{
				r = meter.Read();
				Logger::WriteMessage(("reading " + std::to_string(i + 1) + ": " + std::string(ToString(r.status)) + " XYZ " +
					std::to_string(r.xyz[0]) + " " + std::to_string(r.xyz[1]) + " " + std::to_string(r.xyz[2]) + " in " +
					std::to_string(r.seconds) + " s " + r.message + "\n").c_str());
				Assert::IsTrue(r.status == MeterStatus::Ok || r.status == MeterStatus::ReadFailed, Message(r).c_str());
				if (r.status == MeterStatus::Ok)
				{
					++okReads;
					Assert::IsTrue(std::isfinite(r.xyz[0]) && std::isfinite(r.xyz[1]) && std::isfinite(r.xyz[2]));
					Assert::IsTrue(r.xyz[1] >= -0.01);
				}
			}
			Assert::IsTrue(okReads >= 1, L"at least one MeterStatus::Ok reading is required");
			meter.Close();
			char base[MAX_PATH];
			GetTempPathA(MAX_PATH, base);
			std::ofstream(std::string(base) + "vp-spotread-transcript.txt", std::ios::binary) << meter.Transcript();
			Logger::WriteMessage(("model: " + std::string(model ? model->id : "unknown") + "\n").c_str());
		}
	};
}
