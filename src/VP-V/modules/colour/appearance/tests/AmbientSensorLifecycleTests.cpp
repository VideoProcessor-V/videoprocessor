// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/colour/appearance/AmbientConfig.h>
#include <VP-V/modules/colour/appearance/AmbientSensor.h>
#include <VP-V/modules/colour/appearance/AmbientState.h>
#include <ConfigFile.h>
#include <ConfigSchema.h>

#include <atomic>
#include <chrono>
#include <clocale>
#ifdef _MSC_VER
#include <locale.h>
#endif
#include <cmath>
#include <condition_variable>
#include <exception>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// SW-COLOUR SCO-C-7 (lows-repair-colour-plan.md section 4; sw-colour-spec.md): Ambient::SensorReader::Start() calls
// Stop() before it takes the lock, and Stop() reads/joins `worker` without any lock. Two concurrent Starts (the RPC
// thread and the GUI) can both see no worker, then both assign `worker`: the second move-assignment onto a joinable
// std::thread calls std::terminate (the whole player goes down). A concurrent Stop can also join the same thread twice
// (std::system_error). Contract: a lifecycle mutex serialises Start() and Stop() as wholes (Start's internal Stop
// included); `mutex` keeps guarding the data; no deadlock with Run(). Pure CPU (a fake serial port, no device).
//
// Keeping the test host alive at e25669215: std::terminate is caught per thread. The MSVC CRT keeps one terminate
// handler per thread (set_terminate: "each new thread needs to install its own"), so every stress thread installs
// ParkOnTerminate, which records the failure, wakes the driver and parks that thread forever instead of aborting the
// process. The driver then fails the test and deliberately leaks the reader and the parked threads (they hold the
// reader's mutex; destroying it would deadlock): the failure is reported, not a crashed test host.
namespace AmbientSensorLifecycleTest
{
	namespace
	{
		// What the stress threads observed in one iteration.
		struct Outcome
		{
			std::mutex mutex;
			std::condition_variable wake;
			int finished = 0;            // under mutex
			bool terminated = false;     // under mutex: std::terminate was called on a stress thread
			std::string threw;           // under mutex: the first exception a lifecycle call threw
		};

		thread_local Outcome* tlsOutcome = nullptr;

		void ParkOnTerminate()
		{
			if (Outcome* o = tlsOutcome)
			{
				{
					std::lock_guard<std::mutex> guard(o->mutex);
					o->terminated = true;
				}
				o->wake.notify_all();
			}
			for (;;)
				std::this_thread::sleep_for(std::chrono::hours(1));
		}

		// Counts the ports open at once, so a lost worker (a thread nobody can stop any more) is visible.
		struct PortCensus
		{
			std::atomic<int> open{ 0 };
			std::atomic<int> opened{ 0 };
			std::mutex openedMutex;
			std::condition_variable openedCv;
		};

		// Opens at once and reads nothing (ReadLine returns at once): the reader's loop checks `stopping` on every
		// pass, so a Stop() completes within one pass and a lifecycle call never waits on a timeout.
		class IdlePort : public LedDrive::ISerialPort
		{
		public:
			explicit IdlePort(std::shared_ptr<PortCensus> c) : census(std::move(c)) {}
			~IdlePort() override { Close(); }
			bool Open(const std::string&, int, std::string&) override
			{
				if (!isOpen)
				{
					isOpen = true;
					census->open.fetch_add(1);
					{
						std::lock_guard<std::mutex> guard(census->openedMutex);
						census->opened.fetch_add(1);
					}
					census->openedCv.notify_all();
				}
				return true;
			}
			void Close() override
			{
				if (isOpen)
				{
					isOpen = false;
					census->open.fetch_sub(1);
				}
			}
			bool IsOpen() const override { return isOpen; }
			void DiscardInput() override {}
			bool Write(const std::string&, std::string&) override { return true; }
			bool ReadLine(int, std::string& line) override
			{
				line.clear();
				std::this_thread::yield();
				return false;
			}

		private:
			std::shared_ptr<PortCensus> census;
			bool isOpen = false;   // the reader's worker thread is the only user of a port
		};

		// Exception-safe and thread-safe RAII guard for temporary LC_NUMERIC mutations.
		struct ScopedNumericLocale
		{
#ifdef _MSC_VER
			int prevThreadLoc = -1;
#endif
			std::string savedLoc;

			ScopedNumericLocale()
			{
#ifdef _MSC_VER
				prevThreadLoc = _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
#endif
				const char* prev = std::setlocale(LC_NUMERIC, nullptr);
				savedLoc = prev ? prev : "C";
			}

			~ScopedNumericLocale()
			{
				std::setlocale(LC_NUMERIC, savedLoc.c_str());
#ifdef _MSC_VER
				if (prevThreadLoc != -1)
					_configthreadlocale(prevThreadLoc);
#endif
			}

			ScopedNumericLocale(const ScopedNumericLocale&) = delete;
			ScopedNumericLocale& operator=(const ScopedNumericLocale&) = delete;
		};
	}

	TEST_CLASS(AmbientSensorLifecycleTests)
	{
	public:
		// Two threads Start() and one thread Stop() the same reader at once, released together by a start flag;
		// 1000 iterations, a fresh reader each. After every iteration a final Stop() must leave no worker running and
		// no port open (no lost worker).
		//
		// Bars (derived):
		// - Iterations: 1000 (the spec's count). At the base the race window is the whole of Start() between its own
		//   Stop() and the assignment, opened every iteration by the shared start flag.
		// - Per-iteration deadline 5 s: one iteration is at most three lifecycle calls; each is a thread creation and/or
		//   a join of a worker that exits within one loop pass (IdlePort::ReadLine returns at once, no timeout or retry
		//   wait is reached: Open succeeds and silenceReopenMs is never reached). That is well under 50 ms even with
		//   the 15.6 ms Windows scheduler quantum on all three calls, so only a deadlock (e.g. a lifecycle mutex taken
		//   by Run(), or Start re-taking it through its internal Stop) or a parked thread can reach 5 s (100x margin).
		// Fails at e25669215: std::terminate (two Starts assign a joinable `worker`) or std::system_error (two Stops
		// join one thread), reported here as a test failure.
		// Negative control (in the test): the same driver with the three calls made from ONE thread in sequence must
		// pass every iteration at the base too, so a failure in the concurrent run is the race, not the fake port or
		// the driver.
		TEST_METHOD(ConcurrentStartStartStopNeverTerminatesOrLosesAWorker)
		{
			auto census = std::make_shared<PortCensus>();
			const Ambient::SensorReader::PortFactory factory = [census]
			{
				return std::unique_ptr<LedDrive::ISerialPort>(new IdlePort(census));
			};
			Ambient::SensorReader::Timing timing;
			timing.readTimeoutMs = 1;
			timing.retryMs = 1;
			timing.silenceReopenMs = 600000;
			constexpr int kIterations = 1000;
			constexpr auto kDeadline = std::chrono::seconds(5);

			// Negative control: sequential Start / Start / Stop from one thread.
			for (int i = 0; i < kIterations; ++i)
			{
				Ambient::SensorReader reader;
				reader.Start("COM9", 115200, factory, timing);
				if (i == 0)
				{
					// Wait deterministically for the first worker to open the port before stopping it so the
					// sequential control exercises an active open worker instead of racing OS thread scheduling.
					std::unique_lock<std::mutex> lock(census->openedMutex);
					census->openedCv.wait_for(lock, kDeadline, [&census] { return census->opened.load() > 0; });
				}
				reader.Start("COM9", 115200, factory, timing);
				reader.Stop();
				Assert::IsFalse(reader.Running(), L"sequential control: stopped");
			}
			Assert::AreEqual(0, census->open.load(), L"sequential control: every port closed");
			Assert::IsTrue(census->opened.load() > 0, L"sequential control: the workers ran (ports were opened)");

			for (int i = 0; i < kIterations; ++i)
			{
				// Leaked on purpose when a stress thread is parked (see the file comment).
				Ambient::SensorReader* reader = new Ambient::SensorReader();
				auto outcome = std::make_shared<Outcome>();
				auto go = std::make_shared<std::atomic<bool>>(false);
				auto call = [reader, outcome, go, factory, timing](bool start)
				{
					tlsOutcome = outcome.get();
					std::set_terminate(&ParkOnTerminate);
					while (!go->load(std::memory_order_acquire))
						std::this_thread::yield();
					std::string what;
					try
					{
						if (start)
							reader->Start("COM9", 115200, factory, timing);
						else
							reader->Stop();
					}
					catch (const std::exception& e)
					{
						what = std::string(start ? "Start threw: " : "Stop threw: ") + e.what();
					}
					{
						std::lock_guard<std::mutex> guard(outcome->mutex);
						++outcome->finished;
						if (!what.empty() && outcome->threw.empty())
							outcome->threw = what;
					}
					outcome->wake.notify_all();
				};
				std::thread a(call, true);
				std::thread b(call, true);
				std::thread c(call, false);
				go->store(true, std::memory_order_release);

				bool finished = false, terminated = false;
				std::string threw;
				{
					std::unique_lock<std::mutex> lock(outcome->mutex);
					finished = outcome->wake.wait_for(lock, kDeadline, [&outcome] {
						return outcome->finished == 3 || outcome->terminated;
					});
					finished = finished && outcome->finished == 3;
					terminated = outcome->terminated;
					threw = outcome->threw;
				}
				if (!finished || terminated || !threw.empty())
				{
					a.detach();
					b.detach();
					c.detach();
					const std::string why = terminated ? "std::terminate on a stress thread (a joinable worker was overwritten)" :
						!threw.empty() ? threw : "no completion within 5 s (deadlock)";
					const std::string message = "SCO-C-7: concurrent Start/Start/Stop failed at iteration " + std::to_string(i) +
						": " + why;
					Assert::Fail(std::wstring(message.begin(), message.end()).c_str());
				}
				a.join();
				b.join();
				c.join();
				reader->Stop();
				Assert::IsFalse(reader->Running(), L"stopped after the concurrent calls");
				delete reader;
				Assert::AreEqual(0, census->open.load(),
					(L"SCO-C-7: a worker was lost (a port still open) at iteration " + std::to_wstring(i)).c_str());
			}
		}

		// T1-P2-1 / T1-P2-2 / T4-P1-3: ParseLuxLine locale-independent decimal parsing, Ambient::State::AddReading
		// rejection of NaN/Inf/negative without resetting DetectorLost() + luxDark == 0.0 return to Dark, and
		// Ambient::Read / SchemaRules rejection of trailing garbage ("115200abc") and overflow.
		TEST_METHOD(ParseLuxLineStateAddReadingAndConfigIntegerHardening)
		{
			// 1. ParseLuxLine valid decimal lines, hex/NaN/negative rejection, and comma-locale invariance:
			double lux = -1.0;
			Assert::IsTrue(Ambient::ParseLuxLine("12.3", lux));
			Assert::AreEqual(12.3, lux, 1e-9);
			Assert::IsTrue(Ambient::ParseLuxLine("lux: 45.6 lx", lux));
			Assert::AreEqual(45.6, lux, 1e-9);
			Assert::IsTrue(Ambient::ParseLuxLine("LUX = .75 lux", lux));
			Assert::AreEqual(0.75, lux, 1e-9);
			Assert::IsFalse(Ambient::ParseLuxLine("-5.0", lux));
			Assert::IsFalse(Ambient::ParseLuxLine("0x1A", lux));
			Assert::IsFalse(Ambient::ParseLuxLine("lux: 0x1A", lux));
			Assert::IsFalse(Ambient::ParseLuxLine("NaN", lux));
			Assert::IsFalse(Ambient::ParseLuxLine("12,3", lux));

			{
				const ScopedNumericLocale localeGuard;
				if (std::setlocale(LC_NUMERIC, "fr_FR.UTF-8") || std::setlocale(LC_NUMERIC, "de_DE.UTF-8") || std::setlocale(LC_NUMERIC, "French_France.1252"))
				{
					double locLux = 0.0;
					Assert::IsTrue(Ambient::ParseLuxLine("lux: 12.34 lx", locLux), L"dot decimal must parse identically under comma LC_NUMERIC");
					Assert::AreEqual(12.34, locLux, 1e-9);
					Assert::IsFalse(Ambient::ParseLuxLine("12,34", locLux), L"comma decimal must still be rejected");
				}
			}

			// 2. Ambient::State::AddReading: invalid readings must not reset lastReading / DetectorLost; luxDark == 0 returns to Dark:
			Ambient::Settings st;
			st.mode = Ambient::Mode::Sensor;
			st.luxDark = 0.0;
			st.luxLit = 10.0;
			st.holdSeconds = 0.0;
			st.lostSeconds = 5.0;
			Ambient::State state;
			state.Configure(st);
			Assert::IsTrue(state.DetectorLost(0.0));
			Assert::IsFalse(state.AddReading(std::numeric_limits<double>::quiet_NaN(), 1.0));
			Assert::IsFalse(state.AddReading(std::numeric_limits<double>::infinity(), 1.0));
			Assert::IsFalse(state.AddReading(-1.0, 1.0));
			Assert::IsTrue(state.DetectorLost(1.5), L"rejected readings must not mark detector alive");

			state.AddReading(25.0, 2.0);
			Ambient::Room cur = Ambient::Room::Dark;
			Assert::IsTrue(state.Current(2.5, cur) && cur == Ambient::Room::Lit);
			Assert::IsFalse(state.AddReading(std::numeric_limits<double>::quiet_NaN(), 6.0));
			Assert::IsFalse(state.AddReading(-0.5, 6.5));
			Assert::IsTrue(state.DetectorLost(8.0), L"NaN/negative readings at t=6..6.5 must not extend lastReading=2.0 past lostSeconds=5");

			state.ResetSensor();
			state.AddReading(25.0, 10.0);
			Assert::IsTrue(state.Current(10.1, cur) && cur == Ambient::Room::Lit);
			Assert::IsTrue(state.AddReading(0.0, 11.0), L"0.0 lux must reach Room::Dark when luxDark == 0.0");
			Assert::IsTrue(state.Current(11.1, cur) && cur == Ambient::Room::Dark);

			// 3. Ambient::Read & SchemaRules reject trailing garbage ("115200abc") and integer overflow:
			struct ScopedTempCfg
			{
				std::string path;
				ScopedTempCfg()
				{
					char dir[MAX_PATH] = {};
					GetTempPathA(ARRAYSIZE(dir), dir);
					char tmp[MAX_PATH] = {};
					GetTempFileNameA(dir, "amb", 0, tmp);
					path = tmp;
				}
				~ScopedTempCfg()
				{
					if (!path.empty())
						DeleteFileA(path.c_str());
				}
			} tempCfg;
			{
				std::ofstream out(tempCfg.path, std::ios::trunc);
				Assert::IsTrue(out.is_open(), L"temp ambient cfg opened");
				out << "[ambient]\nmode = sensor\nport = COM4\nbaud = 115200abc\n";
			}
			ConfigFile badBaudCfg;
			Assert::IsTrue(badBaudCfg.Load(tempCfg.path, ConfigFile::ReadPolicy::Fresh));
			Ambient::Settings parsedSettings;
			std::string readErr;
			Assert::IsFalse(Ambient::Read(badBaudCfg, parsedSettings, readErr), L"115200abc baud must be rejected");
			Assert::IsTrue(readErr.find("ambient.baud") != std::string::npos);

			bool sawPortRule = false;
			for (const auto& rule : Ambient::SchemaRules())
			{
				if (rule.key == "port" && static_cast<bool>(rule.validator))
				{
					sawPortRule = true;
					Assert::IsTrue(rule.validator("COM1"));
					Assert::IsTrue(rule.validator("COM256"));
					Assert::IsFalse(rule.validator("COM0"));
					Assert::IsFalse(rule.validator("COM257"));
					Assert::IsFalse(rule.validator("COM99999999999999999999"));
				}
			}
			Assert::IsTrue(sawPortRule, L"Ambient::SchemaRules must include a port validator");
		}
	};
}
