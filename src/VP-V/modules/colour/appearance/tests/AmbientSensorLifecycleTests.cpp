// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/colour/appearance/AmbientSensor.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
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
	};
}
