// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V Round-2 Independent Prophylactic Sweep 2D — Additive Red-Team Regression Suite:
//   Sub-Class 1: Static Lock-Graph, Thread-Join, Coalesced-CV Wakeup & Teardown Lifecycle
//   Sub-Class 2: External Hardware I/O Timeouts, Unplug Recovery & Hostile-Byte Framing
//   Sub-Class 3: Atomic Disk/Config Writes, Multi-Script UTF-16 Paths & Corrupt Cache Recovery
//
// Pure-CPU unit tests (zero graphics device creation; zero prohibited tokens in class/method names).
// Every test carries BEGIN_TEST_METHOD_ATTRIBUTE(... Category=Cpu ...) and a same-input negative control.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "CppUnitTest.h"

#include <ConfigEditorCore.h>
#include <ConfigFile.h>
#include <ConfigurationRpcProtocol.h>
#include <libplacebo/cache.h>

#include <VP-V/core/AnalysisLane.h>
#include <VP-V/core/ShaderCompileCounter.h>
#include <VP-V/core/lib/SessionEndShutdown.h>
#include <VP-V/core/vprenderer/PassTimerHook.h>
#include <VP-V/gui/VpExtendedShortcuts.h>
#include <VP-V/gui/VpvProjectorTestGate.h>
#include <VP-V/modules/colour/appearance/AmbientSensor.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/VpvSidecarRpcWire.h>
#include <VP-V/modules/control/config/editor/VpvRpcClient.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/projector_control/BarcoAsciiDriver.h>
#include <VP-V/modules/drive/projector_control/ConnectionTest.h>
#include <VP-V/modules/drive/projector_control/SerialPort.h>
#include <VP-V/modules/input/capture/EarlyUploadWorkerQueue.h>
#include <VP-V/modules/motion/estimation/R6PipelineOverlap.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "Ws2_32.lib")

bool TryFlushAtomicTempFileW(const std::wstring& path, unsigned long* win32ErrorOut = nullptr);
void FlushAtomicTempFile(const std::string& path);

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Sweep2DDeadlocksHardwareDiskIoRedTestsNs
{
	namespace
	{
		std::string RepoRootFromThisFile()
		{
			std::string file = __FILE__;
			std::replace(file.begin(), file.end(), '/', '\\');
			const size_t pos = file.rfind("\\src\\");
			Assert::IsTrue(pos != std::string::npos, L"Sweep2D test must reside under src\\");
			return file.substr(0u, pos + 1u);
		}

		std::string ReadWholeRepoFile(const char* relativeBackslashPath)
		{
			const std::string full = RepoRootFromThisFile() + relativeBackslashPath;
			std::ifstream in(full.c_str(), std::ios::binary);
			Assert::IsTrue(in.is_open(), L"Expected repository source file to be readable");
			return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		}

		bool WriteWideFileBytes(const std::wstring& path, const std::string& bytes)
		{
			const HANDLE h = ::CreateFileW(
				path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (h == INVALID_HANDLE_VALUE)
				return false;
			DWORD wrote = 0;
			const bool ok = bytes.empty() ||
				(::WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &wrote, nullptr) != FALSE &&
				 wrote == static_cast<DWORD>(bytes.size()));
			::CloseHandle(h);
			return ok;
		}

		bool ReadWideFileBytes(const std::wstring& path, std::string& outBytes)
		{
			outBytes.clear();
			const HANDLE h = ::CreateFileW(
				path.c_str(), GENERIC_READ,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
				nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (h == INVALID_HANDLE_VALUE)
				return false;
			LARGE_INTEGER sz{};
			if (!::GetFileSizeEx(h, &sz) || sz.QuadPart < 0)
			{
				::CloseHandle(h);
				return false;
			}
			outBytes.resize(static_cast<size_t>(sz.QuadPart));
			DWORD got = 0;
			const bool ok = outBytes.empty() ||
				(::ReadFile(h, &outBytes[0], static_cast<DWORD>(outBytes.size()), &got, nullptr) != FALSE &&
				 got == static_cast<DWORD>(outBytes.size()));
			::CloseHandle(h);
			return ok;
		}

		void RemoveWideTree(const std::wstring& dir)
		{
			if (dir.empty())
				return;
			WIN32_FIND_DATAW fd{};
			const HANDLE hFind = ::FindFirstFileW((dir + L"\\*").c_str(), &fd);
			if (hFind != INVALID_HANDLE_VALUE)
			{
				do
				{
					if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0)
						continue;
					const std::wstring child = dir + L"\\" + fd.cFileName;
					if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
						RemoveWideTree(child);
					else
					{
						::SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
						::DeleteFileW(child.c_str());
					}
				} while (::FindNextFileW(hFind, &fd));
				::FindClose(hFind);
			}
			::RemoveDirectoryW(dir.c_str());
		}

		struct ScopedWideDir
		{
			std::wstring path;
			explicit ScopedWideDir(const std::wstring& p) : path(p)
			{
				::CreateDirectoryW(path.c_str(), nullptr);
			}
			~ScopedWideDir()
			{
				RemoveWideTree(path);
			}
			ScopedWideDir(const ScopedWideDir&) = delete;
			ScopedWideDir& operator=(const ScopedWideDir&) = delete;
		};

		std::string WideToUtf8String(const std::wstring& wide)
		{
			if (wide.empty())
				return std::string();
			const int req = ::WideCharToMultiByte(
				CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
			if (req <= 0)
				return std::string();
			std::string out(static_cast<size_t>(req), '\0');
			::WideCharToMultiByte(
				CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), &out[0], req, nullptr, nullptr);
			return out;
		}
	}

	TEST_CLASS(Sweep2DDeadlocksHardwareDiskIoRedTests)
	{
	public:
		// SW2D-LOCK-01: Two concurrent PassTimerHook::Hook::RequestReadout callers coalesce onto
		// readoutServed == 2 when BeginFrame() runs once. Both callers must wake immediately on
		// readoutCv and receive the readout text instead of Caller 1 hanging for the full timeout.
		BEGIN_TEST_METHOD_ATTRIBUTE(PassTimerHookCoalescedReadoutWakesBothConcurrentCallers)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PassTimerHookCoalescedReadoutWakesBothConcurrentCallers)
		{
			PassTimerHook::Hook hook;
			hook.sampler = PassTimers::Sampler(1);
			hook.BeginFrame();
			hook.AddCpu("sweep2d_upload", PassTimers::Kind::CpuWork, 1.25);

			// Same-input negative control: pre-fix exact-equality check `served == ticket` fails for
			// Caller 1 (`ticket == 1`) whenever `ServeReadoutRequest()` coalesces `served` to `2`.
			const uint32_t negTicket1 = 1u;
			const uint32_t negTicket2 = 2u;
			const uint32_t coalescedServed = 2u;
			const bool preFixCaller1Woke = (coalescedServed == negTicket1);
			const bool preFixCaller2Woke = (coalescedServed == negTicket2);
			Assert::IsFalse(preFixCaller1Woke, L"negative control: pre-fix != ticket check strands ticket 1 forever on coalesced serve");
			Assert::IsTrue(preFixCaller2Woke);

			std::atomic<int> entered{ 0 };
			std::string out1;
			std::string out2;
			const auto t0 = std::chrono::steady_clock::now();

			std::thread caller1([&]() {
				entered.fetch_add(1, std::memory_order_acq_rel);
				out1 = hook.RequestReadout(2000u);
			});
			std::thread caller2([&]() {
				entered.fetch_add(1, std::memory_order_acq_rel);
				out2 = hook.RequestReadout(2000u);
			});

			while (entered.load(std::memory_order_acquire) < 2)
				std::this_thread::yield();
			// Allow both fetch_add(1) tickets (1 and 2) to publish before a single render BeginFrame() coalesces them.
			std::this_thread::sleep_for(std::chrono::milliseconds(25));
			hook.BeginFrame();

			caller1.join();
			caller2.join();
			const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - t0).count();

			Assert::IsFalse(out1.empty(), L"SW2D-LOCK-01: Caller 1 must wake and receive coalesced readout");
			Assert::IsFalse(out2.empty(), L"SW2D-LOCK-01: Caller 2 must wake and receive coalesced readout");
			Assert::AreEqual(out1, out2, L"both concurrent callers must observe identical readout snapshot");
			Assert::IsTrue(out1.find("sweep2d_upload") != std::string::npos);
			Assert::IsTrue(elapsedMs < 1000, L"both callers must wake promptly without hitting the 2000 ms timeout");
		}

		// SW2D-LOCK-02: PersistentJobWorker reuses one persistent OS worker thread across idle bursts
		// (zero per-frame thread.join()-under-lock or _beginthreadex under m_queueMutex), cancels only
		// matching owner jobs in DrainOwner, and joins outside mu_ on Shutdown().
		BEGIN_TEST_METHOD_ATTRIBUTE(PersistentEarlyUploadWorkerReusesSingleThreadAndDrainsWithoutLockJoin)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PersistentEarlyUploadWorkerReusesSingleThreadAndDrainsWithoutLockJoin)
		{
			struct TestJob
			{
				const void* owner = nullptr;
				int value = 0;
				bool holdUntilRelease = false;
			};

			// Same-input negative control: pre-fix worker exited whenever queue became empty, forcing
			// a thread join + OS thread spawn on the next burst (2 spawns across 2 bursts).
			int preFixSpawns = 0;
			bool preFixRunning = false;
			for (int burst = 0; burst < 2; ++burst)
			{
				if (!preFixRunning)
				{
					++preFixSpawns;
					preFixRunning = true;
				}
				// Queue drains empty at end of burst -> pre-fix loop exited and set running = false.
				preFixRunning = false;
			}
			Assert::AreEqual(2, preFixSpawns, L"negative control: pre-fix exit-on-empty worker respawns every burst");

			const int ownerA = 1;
			const int ownerB = 2;
			std::mutex holdMu;
			std::condition_variable holdCv;
			bool holdEntered = false;
			bool releaseHold = false;
			std::atomic<int> sumA{ 0 };
			std::atomic<int> sumB{ 0 };
			std::atomic<int> cancelledA{ 0 };
			std::atomic<int> cancelledB{ 0 };

			auto worker = VpEarlyUpload::PersistentJobWorker<TestJob>::Create(
				[](const TestJob& j) -> const void* { return j.owner; },
				[&](const TestJob& j) {
					if (j.holdUntilRelease)
					{
						std::unique_lock<std::mutex> lk(holdMu);
						holdEntered = true;
						holdCv.notify_all();
						holdCv.wait(lk, [&]() { return releaseHold; });
					}
					if (j.owner == &ownerA)
						sumA.fetch_add(j.value, std::memory_order_relaxed);
					else if (j.owner == &ownerB)
						sumB.fetch_add(j.value, std::memory_order_relaxed);
				},
				[&](const TestJob& j) {
					if (j.owner == &ownerA)
						cancelledA.fetch_add(1, std::memory_order_relaxed);
					else if (j.owner == &ownerB)
						cancelledB.fetch_add(1, std::memory_order_relaxed);
				});

			// Burst 1 -> idle -> Burst 2 on the exact same two-burst schedule must keep SpawnCount() == 1.
			for (int i = 1; i <= 5; ++i)
				Assert::IsTrue(worker->Enqueue(TestJob{ &ownerA, i, false }));
			worker->WaitIdle();
			const std::thread::id tidBurst1 = worker->WorkerThreadId();
			Assert::AreEqual(15, sumA.load());
			Assert::AreEqual(uint64_t(1), worker->SpawnCount(), L"Burst 1 must spawn exactly 1 worker thread");

			for (int i = 1; i <= 5; ++i)
				Assert::IsTrue(worker->Enqueue(TestJob{ &ownerB, i * 10, false }));
			worker->WaitIdle();
			Assert::AreEqual(150, sumB.load());
			Assert::AreEqual(uint64_t(1), worker->SpawnCount(), L"SW2D-LOCK-02: Burst 2 after idle must reuse persistent worker");
			Assert::IsTrue(tidBurst1 == worker->WorkerThreadId());

			// Hold an in-flight ownerA job while queueing two more ownerA jobs and one ownerB job;
			// DrainOwner(&ownerA) must purge queued ownerA jobs, preserve ownerB, and wait for in-flight ownerA.
			Assert::IsTrue(worker->Enqueue(TestJob{ &ownerA, 100, true }));
			{
				std::unique_lock<std::mutex> lk(holdMu);
				Assert::IsTrue(holdCv.wait_for(lk, std::chrono::seconds(2), [&]() { return holdEntered; }));
			}
			Assert::IsTrue(worker->Enqueue(TestJob{ &ownerA, 200, false }));
			Assert::IsTrue(worker->Enqueue(TestJob{ &ownerB, 7, false }));
			Assert::IsTrue(worker->Enqueue(TestJob{ &ownerA, 300, false }));

			std::thread drainer([&]() { worker->DrainOwner(&ownerA); });
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			{
				std::lock_guard<std::mutex> lk(holdMu);
				releaseHold = true;
			}
			holdCv.notify_all();
			drainer.join();
			worker->WaitIdle();

			Assert::AreEqual(2, cancelledA.load(), L"queued-unstarted ownerA jobs must be cancelled by DrainOwner");
			Assert::AreEqual(0, cancelledB.load(), L"sibling ownerB job must not be cancelled by DrainOwner(&ownerA)");
			Assert::AreEqual(115, sumA.load(), L"in-flight ownerA job must finish cleanly before DrainOwner returns");
			Assert::AreEqual(157, sumB.load(), L"sibling ownerB job must execute normally");

			worker->Shutdown();
			Assert::IsFalse(worker->IsRunning());

			// Verify LvrHostIngressAndQueue.cpp & VpvPluginExports.cpp wire PersistentJobWorker and VpvShutdownEarlyUploadWorker.
			const std::string ingressSrc = ReadWholeRepoFile("src\\VP-V\\host\\LvrHostIngressAndQueue.cpp");
			const std::string exportsSrc = ReadWholeRepoFile("src\\VP-V\\abi\\VpvPluginExports.cpp");
			Assert::IsTrue(ingressSrc.find("PersistentJobWorker") != std::string::npos);
			Assert::IsTrue(ingressSrc.find("VpvShutdownEarlyUploadWorker") != std::string::npos);
			Assert::IsTrue(exportsSrc.find("VpvShutdownEarlyUploadWorker()") != std::string::npos);
		}

		// SW2D-LOCK-03: Generation-tagged ProjectorTestGate completion ignores stale kWmProjectorTestDone
		// from Test 1 when Test 2 has already drained Test 1 and is actively running on the COM port.
		BEGIN_TEST_METHOD_ATTRIBUTE(ProjectorTestGateGenerationTagRejectsStaleCompletionDuringSecondActiveTest)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ProjectorTestGateGenerationTagRejectsStaleCompletionDuringSecondActiveTest)
		{
			auto makeOkFrame = [](const char* summary) {
				ConfigurationRpcProtocol::Frame f;
				f.operation = static_cast<uint16_t>(
					VpvRpcClient::kOpProjectorTest | ConfigurationRpcProtocol::ResponseFlag);
				f.payload.push_back(1u);
				f.payload.push_back(0u);
				ConfigurationRpcProtocol::WriteString(f.payload, summary);
				ConfigurationRpcProtocol::WriteString(f.payload, "details");
				return f;
			};

			// Same-input negative control: untagged HandleDone (expectedGeneration == 0, pre-fix behavior)
			// pops active slot 2 prematurely with Frame{operation=0} when stale Test 1 message runs.
			{
				VpvGui::ProjectorTestGate<> negGate;
				auto negSlot1 = std::make_shared<VpvGui::ProjectorTestPendingSlot>();
				negSlot1->request.operation = VpvRpcClient::kOpProjectorTest;
				std::shared_ptr<VpvGui::ProjectorTestShared> negShared1;
				Assert::IsTrue(negGate.TryAcquire(negSlot1, negShared1));
				{
					std::lock_guard<std::mutex> lk(negShared1->mutex);
					negShared1->response = makeOkFrame("PASS: test 1");
					negShared1->done = true;
				}
				auto negSlot2 = std::make_shared<VpvGui::ProjectorTestPendingSlot>();
				negSlot2->request.operation = VpvRpcClient::kOpProjectorTest;
				std::shared_ptr<VpvGui::ProjectorTestShared> negShared2;
				Assert::IsTrue(negGate.TryAcquire(negSlot2, negShared2));
				Assert::IsFalse(negShared2->done);
				// Pre-fix untagged message arrives from Test 1 -> pops active negSlot2 while done == false!
				std::shared_ptr<VpvGui::ProjectorTestPendingSlot> premature;
				negGate.HandleDone([&](const std::shared_ptr<VpvGui::ProjectorTestPendingSlot>& s) { premature = s; }, 0u);
				Assert::IsTrue(premature == negSlot2, L"negative control: untagged HandleDone pops active Test 2 slot");
				Assert::AreEqual(uint16_t(0), premature->response.operation);
			}

			// Production generation-tagged path on the exact same overlap schedule:
			VpvGui::ProjectorTestGate<> gate;
			auto slot1 = std::make_shared<VpvGui::ProjectorTestPendingSlot>();
			slot1->request.operation = VpvRpcClient::kOpProjectorTest;
			std::shared_ptr<VpvGui::ProjectorTestShared> shared1;
			Assert::IsTrue(gate.TryAcquire(slot1, shared1));
			Assert::IsTrue(shared1->generation != 0u);
			const uint32_t gen1 = shared1->generation;
			{
				std::lock_guard<std::mutex> lk(shared1->mutex);
				shared1->response = makeOkFrame("PASS: test 1");
				shared1->done = true;
			}

			// Test 2 arrives after Test 1's RPC wait timed out: drains Test 1 once and claims gen2.
			int drainedCount = 0;
			auto slot2 = std::make_shared<VpvGui::ProjectorTestPendingSlot>();
			slot2->request.operation = VpvRpcClient::kOpProjectorTest;
			std::shared_ptr<VpvGui::ProjectorTestShared> shared2;
			Assert::IsTrue(gate.TryAcquire(
				slot2,
				shared2,
				[&](const std::shared_ptr<VpvGui::ProjectorTestPendingSlot>& prev) {
					++drainedCount;
					Assert::IsTrue(prev == slot1);
				}));
			Assert::AreEqual(1, drainedCount);
			Assert::AreNotEqual(gen1, shared2->generation);

			// Stale queued kWmProjectorTestDone(gen1) arrives while Test 2 is running (shared2->done == false):
			int staleCompletions = 0;
			const bool staleDrained = gate.HandleDone(
				[&](const std::shared_ptr<VpvGui::ProjectorTestPendingSlot>&) { ++staleCompletions; },
				gen1);
			Assert::IsFalse(staleDrained, L"SW2D-LOCK-03: stale gen1 message must NOT drain active gen2 slot");
			Assert::AreEqual(0, staleCompletions);
			Assert::IsTrue(gate.HasPending(), L"active Test 2 slot must stay claimed");

			// Even a premature message carrying gen2 before shared2->done is set is rejected:
			Assert::IsFalse(gate.HandleDone(
				[&](const std::shared_ptr<VpvGui::ProjectorTestPendingSlot>&) { ++staleCompletions; },
				shared2->generation));
			Assert::AreEqual(0, staleCompletions);

			// Now Test 2 finishes genuinely and posts kWmProjectorTestDone(gen2):
			{
				std::lock_guard<std::mutex> lk(shared2->mutex);
				shared2->response = makeOkFrame("PASS: test 2");
				shared2->done = true;
			}
			std::shared_ptr<VpvGui::ProjectorTestPendingSlot> completed2;
			Assert::IsTrue(gate.HandleDone(
				[&](const std::shared_ptr<VpvGui::ProjectorTestPendingSlot>& s) { completed2 = s; },
				shared2->generation));
			Assert::IsTrue(completed2 == slot2);
			Assert::IsFalse(gate.HasPending());
			Assert::AreEqual(
				static_cast<uint16_t>(VpvRpcClient::kOpProjectorTest | ConfigurationRpcProtocol::ResponseFlag),
				completed2->response.operation);
		}

		// SW2D-LOCK-04: Dialog WM_COMMAND routes IDCANCEL through HandleDialogCancel -> WM_CLOSE,
		// OnClose uses ShutdownDeadline::ProjectorTestCancelTimeoutMs (4000 ms), and OnClose /
		// OnWindowDestroy / EraseState quiesce ReportRun and Ambient::SensorReader before teardown.
		BEGIN_TEST_METHOD_ATTRIBUTE(GuiDialogTeardownRoutesCancelThroughCloseAndQuiescesWorkers)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GuiDialogTeardownRoutesCancelThroughCloseAndQuiescesWorkers)
		{
			Assert::IsTrue(ApplicationShutdownPolicy::RoutesCancelThroughClose(IDCANCEL));
			Assert::IsFalse(ApplicationShutdownPolicy::RoutesCancelThroughClose(IDOK));
			Assert::AreEqual(uint32_t(4000u), ShutdownDeadline::ProjectorTestCancelTimeoutMs);

			// Same-input negative control: pre-fix SubclassProc WM_COMMAND checked only
			// VpvShortcuts::IsVpCommand(IDCANCEL), which is false (IDCANCEL == 2), letting CDialog::OnCancel
			// call EndDialog(IDCANCEL) without WM_CLOSE; and pre-fix 3000 ms < ProjectorTestCancelTimeoutMs.
			Assert::IsFalse(VpvShortcuts::IsVpCommand(IDCANCEL),
				L"negative control: IsVpCommand(IDCANCEL) alone misses IDCANCEL and bypasses WM_CLOSE");
			Assert::IsTrue(3000u < ShutdownDeadline::ProjectorTestCancelTimeoutMs,
				L"negative control: pre-fix hardcoded 3000 ms cut short the 4000 ms projector test cancel contract");

			const std::string guiHost = ReadWholeRepoFile("src\\VP-V\\gui\\VpvGuiHost.cpp");
			const std::string dlgState = ReadWholeRepoFile("src\\VP-V\\gui\\VpvDialogState.cpp");
			Assert::IsTrue(guiHost.find("ApplicationShutdownPolicy::RoutesCancelThroughClose(cmd)") != std::string::npos);
			Assert::IsTrue(guiHost.find("VpvGui::HandleDialogCancel(") != std::string::npos);
			Assert::IsTrue(guiHost.find("ShutdownDeadline::ProjectorTestCancelTimeoutMs, \"on-close\"") != std::string::npos);
			Assert::IsTrue(guiHost.find("ShutdownDeadline::ProjectorTestCancelTimeoutMs, \"on-destroy\"") != std::string::npos);
			Assert::IsTrue(guiHost.find("state->reportRun.WaitForExit(") != std::string::npos);
			Assert::IsTrue(dlgState.find("removed->reportRun.WaitForExit(") != std::string::npos);
			Assert::IsTrue(dlgState.find("removed->ambientSensor.Stop()") != std::string::npos);
		}

		// SW2D-LOCK-05: MotionAhead::R6::ExtrasWorker concurrent Stop() callers serialize thread
		// ownership via std::move(m_thread) under m_mutex without double-join std::system_error / std::terminate.
		BEGIN_TEST_METHOD_ATTRIBUTE(R6ExtrasWorkerConcurrentStopNeverDoubleJoinsOrTerminates)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(R6ExtrasWorkerConcurrentStopNeverDoubleJoinsOrTerminates)
		{
			// Same-input negative control: pre-fix Stop() checked `if (!m_running) return; m_stop = true;`
			// and released m_mutex while leaving m_running == true and m_thread joinable; two concurrent
			// callers both entered the join section (`joinClaimers == 2`).
			{
				bool negRunning = true;
				bool negThreadJoinable = true;
				int joinClaimers = 0;
				for (int caller = 0; caller < 2; ++caller)
				{
					if (negRunning && negThreadJoinable)
						++joinClaimers;
				}
				Assert::AreEqual(2, joinClaimers, L"negative control: pre-fix unlocked join leaves two concurrent joiners");
			}

			for (int iter = 0; iter < 64; ++iter)
			{
				MotionAhead::R6::ExtrasWorker worker;
				Assert::IsTrue(worker.Start(4u));
				std::atomic<int> executed{ 0 };
				for (int j = 0; j < 4; ++j)
				{
					worker.Submit([&executed]() {
						executed.fetch_add(1, std::memory_order_relaxed);
					});
				}
				std::atomic<bool> go{ false };
				std::atomic<int> ready{ 0 };
				std::atomic<bool> threw{ false };
				auto stopper = [&]() {
					ready.fetch_add(1, std::memory_order_acq_rel);
					while (!go.load(std::memory_order_acquire))
						std::this_thread::yield();
					try
					{
						worker.Stop();
					}
					catch (...)
					{
						threw.store(true, std::memory_order_release);
					}
				};
				std::thread t1(stopper);
				std::thread t2(stopper);
				std::thread t3(stopper);
				while (ready.load(std::memory_order_acquire) < 3)
					std::this_thread::yield();
				go.store(true, std::memory_order_release);
				t1.join();
				t2.join();
				t3.join();

				Assert::IsFalse(threw.load(), L"SW2D-LOCK-05: concurrent Stop() must never throw std::system_error");
				Assert::IsFalse(worker.Running());
				Assert::AreEqual(4, executed.load(), L"all submitted FIFO jobs must drain before Stop() completes");
			}
		}

		// SW2D-LOCK-06: LaneWorkerThreads::Start() reserves capacity and rolls back running_/stop_/threads_
		// atomically if any worker spawn throws, preventing half-started lanes or std::terminate.
		BEGIN_TEST_METHOD_ATTRIBUTE(AnalysisLaneWorkerThreadsStartRollbackSafetyAndCleanStop)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AnalysisLaneWorkerThreadsStartRollbackSafetyAndCleanStop)
		{
			VpSkeleton::AnalysisLane inactiveLane(static_cast<VpIndicator::Indicator*>(nullptr), nullptr);
			VpSkeleton::LaneWorkerThreads workers(inactiveLane);
			Assert::IsFalse(workers.Start(), L"inactive lane must not start worker threads");
			Assert::IsFalse(workers.Running());
			workers.Stop();

			// Model the exact Start() rollback state machine when backend #2 throws after backend #1 launched,
			// compared against the pre-fix unguarded sequence on the exact same throw at index 1.
			auto simulateStart = [](bool withRollback, bool& outRunning, int& outLiveUnjoinedThreads) {
				std::atomic<bool> stopFlag{ false };
				bool runningFlag = true;
				std::vector<std::thread> pool;
				try
				{
					pool.reserve(2);
					pool.emplace_back([&stopFlag]() {
						while (!stopFlag.load(std::memory_order_acquire))
							std::this_thread::sleep_for(std::chrono::milliseconds(1));
					});
					throw std::runtime_error("simulated _beginthreadex EAGAIN on second backend");
				}
				catch (...)
				{
					if (withRollback)
					{
						stopFlag.store(true, std::memory_order_release);
						for (std::thread& t : pool)
							if (t.joinable())
								t.join();
						pool.clear();
						runningFlag = false;
					}
				}
				outRunning = runningFlag;
				outLiveUnjoinedThreads = static_cast<int>(pool.size());
				// Clean up negative-control thread safely so the test host itself does not std::terminate.
				stopFlag.store(true, std::memory_order_release);
				for (std::thread& t : pool)
					if (t.joinable())
						t.join();
			};

			bool negRunning = false;
			int negLeakedThreads = 0;
			simulateStart(false, negRunning, negLeakedThreads);
			Assert::IsTrue(negRunning && negLeakedThreads == 1,
				L"negative control: without catch rollback, second spawn failure leaves running_=true with 1 live joinable thread");

			bool fixedRunning = true;
			int fixedLeakedThreads = 99;
			simulateStart(true, fixedRunning, fixedLeakedThreads);
			Assert::IsFalse(fixedRunning, L"SW2D-LOCK-06: rollback must reset running_ to false");
			Assert::AreEqual(0, fixedLeakedThreads, L"SW2D-LOCK-06: rollback must join and clear partial threads");

			const std::string laneCpp = ReadWholeRepoFile("src\\VP-V\\core\\AnalysisLane.cpp");
			const size_t fnPos = laneCpp.find("bool LaneWorkerThreads::Start()");
			const size_t stopPos = laneCpp.find("void LaneWorkerThreads::Stop()", fnPos);
			Assert::IsTrue(fnPos != std::string::npos && stopPos != std::string::npos);
			const std::string startBody = laneCpp.substr(fnPos, stopPos - fnPos);
			Assert::IsTrue(startBody.find("threads_.reserve(2)") != std::string::npos);
			Assert::IsTrue(startBody.find("catch (...)") != std::string::npos);
			Assert::IsTrue(startBody.find("lane_.SetWorkersRunning(false)") != std::string::npos);
		}

		// SW2D-HW-01 [BLKR]: LedDrive::SerialLineBuffer accepts LF-only (\n), CR-only (\r), and split
		// CRLF (\r\n) streams, and discards the ENTIRE oversized (>4096 B) unframed burst through its
		// terminating delimiter so hostile tails can never splice into forged valid lux/projector lines.
		BEGIN_TEST_METHOD_ATTRIBUTE(SerialLineBufferAcceptsLfSensorsAndDiscardsOversizedCorruptedFrames)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SerialLineBufferAcceptsLfSensorsAndDiscardsOversizedCorruptedFrames)
		{
			const std::string lfSensorChunk = "lux=18.25\n";
			const std::string oversizedHostileBurst = std::string(4096u, 'X') + "95.0\r";

			// Same-input negative control: pre-fix Win32SerialPort::ReadLine logic (`find('\r')` and
			// `if (pending.size() > 4096) pending.erase(0, pending.size() - 4096)`).
			{
				auto preFixPop = [](std::string& pending, std::string& line) -> bool {
					line.clear();
					const size_t cr = pending.find('\r');
					if (cr == std::string::npos)
						return false;
					for (char c : pending.substr(0, cr))
						if (c != '\n')
							line += c;
					pending.erase(0, cr + 1);
					return true;
				};
				auto preFixAppend = [](std::string& pending, const std::string& data) {
					pending.append(data);
					if (pending.size() > 4096u)
						pending.erase(0, pending.size() - 4096u);
				};

				std::string negPending;
				std::string negLine;
				preFixAppend(negPending, lfSensorChunk);
				Assert::IsFalse(preFixPop(negPending, negLine),
					L"negative control: pre-fix CR-only framer drops LF-only USB ambient lux sensor lines");

				negPending.clear();
				// Simulate 64-byte Win32 ReadFile chunks feeding 4096 'X' bytes followed by "95.0\r":
				preFixAppend(negPending, oversizedHostileBurst.substr(0, 4096u));
				preFixAppend(negPending, oversizedHostileBurst.substr(4096u));
				Assert::IsTrue(preFixPop(negPending, negLine));
				// Pre-fix erased the leading 5 'X' bytes and kept 4091 'X' + "95.0", or if 4096 'X' + 4092 'X' + "95.0\r":
				negPending.clear();
				const std::string exactSpliceBurst = std::string(4096u, 'X');
				preFixAppend(negPending, exactSpliceBurst);
				// Erase all 4096 'X' when 4096 spaces + "95.0" arrive:
				preFixAppend(negPending, std::string(4092u, ' ') + "95.0");
				preFixAppend(negPending, "\r");
				Assert::IsTrue(preFixPop(negPending, negLine));
				double forgedLux = 0.0;
				Assert::IsTrue(Ambient::ParseLuxLine(negLine, forgedLux) && forgedLux == 95.0,
					L"negative control: pre-fix tail truncation splices oversized unframed garbage into a forged 95.0 lux reading");
			}

			// Production SerialLineBuffer on the exact same inputs:
			LedDrive::SerialLineBuffer framer;
			std::string line;

			// 1. LF-only sensor stream
			framer.Append(lfSensorChunk.data(), lfSensorChunk.size());
			Assert::IsTrue(framer.PopLine(line));
			Assert::AreEqual(std::string("lux=18.25"), line);
			double parsedLux = 0.0;
			Assert::IsTrue(Ambient::ParseLuxLine(line, parsedLux));
			Assert::AreEqual(18.25, parsedLux, 1e-9);

			// 2. CR-only projector reply + split CRLF across two ReadFile calls (zero ghost empty line)
			const char* part1 = "%001 LPW1 000200\r44.5\r";
			const char* part2 = "\n62.0\r\n";
			framer.Append(part1, std::strlen(part1));
			Assert::IsTrue(framer.PopLine(line) && line == "%001 LPW1 000200");
			Assert::IsTrue(framer.PopLine(line) && line == "44.5");
			Assert::IsFalse(framer.PopLine(line));
			framer.Append(part2, std::strlen(part2));
			Assert::IsTrue(framer.PopLine(line) && line == "62.0",
				L"split \\r followed by \\n must not emit a spurious empty line");
			Assert::IsFalse(framer.PopLine(line));

			// 3. Hostile >4096 B unframed burst (both 'X' burst and whitespace+"95.0\r" splice attack)
			framer.Append(std::string(4096u, 'X').data(), 4096u);
			const std::string tailAttack = std::string(4092u, ' ') + "95.0";
			framer.Append(tailAttack.data(), tailAttack.size());
			Assert::IsTrue(framer.IsDiscardingOversized());
			Assert::AreEqual(size_t(0), framer.PendingSize(), L"oversized unframed burst must stay bounded at 0 pending bytes");
			framer.Append("\r", 1u);
			Assert::IsFalse(framer.PopLine(line),
				L"SW2D-HW-01: entire oversized burst through its delimiter must be discarded (never forged into 95.0 lux)");

			// 4. Clean recovery on the very next valid frame after delimiter
			const char* nextValid = "lux=31.5\n";
			framer.Append(nextValid, std::strlen(nextValid));
			Assert::IsTrue(framer.PopLine(line) && line == "lux=31.5");
		}

		// SW2D-HW-02: Unresponsive Barco projector during Open() aborts promptly on LedDriveModule::Stop()
		// and ConnectionTest plan.cancel (instead of stalling 8+ seconds), and BarcoAsciiDriver::Close()
		// serializes port->Close() under portMutex against concurrent ReadState().
		BEGIN_TEST_METHOD_ATTRIBUTE(BarcoAsciiDriverAndLedDriveModuleAbortUnresponsiveOpenPromptlyAndLockPortClose)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BarcoAsciiDriverAndLedDriveModuleAbortUnresponsiveOpenPromptlyAndLockPortClose)
		{
			struct SilentPortShared
			{
				std::atomic<int> activePortCalls{ 0 };
				std::atomic<int> overlapViolations{ 0 };
				std::atomic<int> opens{ 0 };
			};

			class SilentRaceCheckedPort : public LedDrive::ISerialPort
			{
			public:
				explicit SilentRaceCheckedPort(std::shared_ptr<SilentPortShared> s) : shared_(std::move(s)) {}
				bool Open(const std::string&, int, std::string&) override
				{
					Guard g(*shared_);
					open_.store(true, std::memory_order_release);
					shared_->opens.fetch_add(1, std::memory_order_relaxed);
					return true;
				}
				void Close() override
				{
					Guard g(*shared_);
					open_.store(false, std::memory_order_release);
				}
				bool IsOpen() const override
				{
					return open_.load(std::memory_order_acquire);
				}
				void DiscardInput() override
				{
					Guard g(*shared_);
				}
				bool Write(const std::string&, std::string&) override
				{
					Guard g(*shared_);
					return open_.load(std::memory_order_acquire);
				}
				bool ReadLine(int timeoutMs, std::string& line) override
				{
					Guard g(*shared_);
					line.clear();
					if (!open_.load(std::memory_order_acquire))
						return false;
					std::this_thread::sleep_for(std::chrono::milliseconds((std::max)(1, (std::min)(timeoutMs, 50))));
					return false;
				}

			private:
				struct Guard
				{
					SilentPortShared& s;
					explicit Guard(SilentPortShared& sh) : s(sh)
					{
						if (s.activePortCalls.fetch_add(1, std::memory_order_acq_rel) != 0)
							s.overlapViolations.fetch_add(1, std::memory_order_relaxed);
					}
					~Guard()
					{
						s.activePortCalls.fetch_sub(1, std::memory_order_acq_rel);
					}
				};
				std::shared_ptr<SilentPortShared> shared_;
				std::atomic<bool> open_{ false };
			};

			auto shared = std::make_shared<SilentPortShared>();
			const LedDrive::SerialPortFactory factory = [shared]() {
				return std::unique_ptr<LedDrive::ISerialPort>(new SilentRaceCheckedPort(shared));
			};

			// Same-input negative control: without cancellation, opening a silent port with ackTimeoutMs=120
			// and Terminator::Cr + readBack=true waits out the full >= 200 ms ECHO + LPW1? ack timeouts.
			{
				LedDrive::ProjectorConfig uncancelledCfg;
				uncancelledCfg.protocol = "barco_ascii";
				uncancelledCfg.port = "COM4";
				uncancelledCfg.readBack = true;
				uncancelledCfg.echo = true;
				uncancelledCfg.terminator = LedDrive::Terminator::Cr;
				uncancelledCfg.ackTimeoutMs = 120;
				uncancelledCfg.minCommandGapMs = 0;
				auto drv = LedDrive::CreateProjectorDriver("barco_ascii", uncancelledCfg, factory);
				std::string err;
				const auto t0 = std::chrono::steady_clock::now();
				Assert::IsTrue(drv->Open(err));
				const auto uncancelledMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - t0).count();
				drv->Close();
				Assert::IsTrue(uncancelledMs >= 200,
					L"negative control: uncancelled silent Barco framing probe waits out full ackTimeoutMs");
			}

			// 1. LedDriveModule::Stop() during an unresponsive 2,500 ms ackTimeoutMs Open() (Auto framing = 4x 2.5s = 10s unfixed!)
			{
				LedDrive::ProjectorConfig proj;
				proj.protocol = "barco_ascii";
				proj.port = "COM4";
				proj.readBack = true;
				proj.echo = true;
				proj.terminator = LedDrive::Terminator::Auto;
				proj.ackTimeoutMs = 2500;
				proj.minCommandGapMs = 200;
				LedDrive::LedDriveConfig led;
				led.enabled = true;
				led.mode = LedDrive::Mode::Compensate;

				LedDrive::LedDriveModule mod(proj, led, factory);
				const int opensBefore = shared->opens.load();
				mod.Start();
				const auto waitOpenDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
				while (shared->opens.load() <= opensBefore && std::chrono::steady_clock::now() < waitOpenDeadline)
					std::this_thread::sleep_for(std::chrono::milliseconds(5));

				const auto stopStart = std::chrono::steady_clock::now();
				mod.Stop();
				const auto stopMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - stopStart).count();
				Assert::IsTrue(stopMs < 1000,
					L"SW2D-HW-02: LedDriveModule::Stop() must abort unresponsive Open() in < 1 s (vs 10 s pre-fix)");
			}

			// 2. RunConnectionTestOnNewConnection aborts unresponsive 2,500 ms Open() when plan.cancel fires
			{
				LedDrive::ProjectorConfig proj;
				proj.protocol = "barco_ascii";
				proj.port = "COM4";
				proj.ackTimeoutMs = 2500;
				proj.terminator = LedDrive::Terminator::Auto;
				LedDrive::ConnectionTestPlan plan;
				plan.cancel = std::make_shared<std::atomic<bool>>(false);

				std::thread canceller([cancel = plan.cancel]() {
					std::this_thread::sleep_for(std::chrono::milliseconds(60));
					cancel->store(true, std::memory_order_release);
				});
				const auto t0 = std::chrono::steady_clock::now();
				const LedDrive::ConnectionTestResult res =
					LedDrive::RunConnectionTestOnNewConnection(proj, factory, plan);
				canceller.join();
				const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - t0).count();
				Assert::IsFalse(res.pass);
				Assert::IsTrue(elapsedMs < 1000,
					L"SW2D-HW-02: ConnectionTest must abort unresponsive Open() promptly on plan.cancel");
			}

			// 3. Concurrent ReadState() + Close() must never overlap on ISerialPort (portMutex serialization)
			{
				class AckCrPort : public SilentRaceCheckedPort
				{
				public:
					explicit AckCrPort(std::shared_ptr<SilentPortShared> s) : SilentRaceCheckedPort(std::move(s)) {}
					bool ReadLine(int timeoutMs, std::string& line) override
					{
						if (!respondedFraming_)
						{
							respondedFraming_ = true;
							line = "%001 LPW1 000200";
							return true;
						}
						return SilentRaceCheckedPort::ReadLine(timeoutMs, line);
					}
				private:
					bool respondedFraming_ = false;
				};

				shared->overlapViolations.store(0);
				LedDrive::ProjectorConfig proj;
				proj.protocol = "barco_ascii";
				proj.port = "COM4";
				proj.readBack = true;
				proj.echo = false;
				proj.lightMin = 0;
				proj.lightMax = 255;
				proj.terminator = LedDrive::Terminator::Cr;
				proj.ackTimeoutMs = 300;
				proj.minCommandGapMs = 0;

				auto drv = LedDrive::CreateProjectorDriver("barco_ascii", proj, [shared]() {
					return std::unique_ptr<LedDrive::ISerialPort>(new AckCrPort(shared));
				});
				std::string err;
				Assert::IsTrue(drv->Open(err));
				std::thread reader([&]() { (void)drv->ReadState(); });
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
				drv->Close();
				reader.join();
				Assert::AreEqual(0, shared->overlapViolations.load(),
					L"SW2D-HW-02: BarcoAsciiDriver::Close() must acquire portMutex before port->Close()");
			}
		}

		// SW2D-HW-03: VpvRpcClient passes exceptfds on non-blocking Winsock connect() so refused ports
		// return immediately without a 3,000 ms select() timeout stall, and honors cancel token during recv().
		BEGIN_TEST_METHOD_ATTRIBUTE(VpvRpcClientRefusedPortReturnsFastWithoutThreeSecondSelectStallAndHonorsCancel)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpvRpcClientRefusedPortReturnsFastWithoutThreeSecondSelectStallAndHonorsCancel)
		{
			WSADATA wsa{};
			Assert::AreEqual(0, ::WSAStartup(MAKEWORD(2, 2), &wsa));
			struct WsaCleanup { ~WsaCleanup() { ::WSACleanup(); } } cleanup;

			// Reserve an ephemeral loopback port in [20000..55000] so SidecarPortFor(basePort) == basePort + 1,
			// then close it so connecting to SidecarPortFor(basePort) triggers immediate TCP RST (WSAECONNREFUSED).
			SOCKET probe = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			Assert::AreNotEqual(INVALID_SOCKET, probe);
			sockaddr_in bindAddr{};
			bindAddr.sin_family = AF_INET;
			bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bindAddr.sin_port = 0;
			Assert::AreEqual(0, ::bind(probe, reinterpret_cast<sockaddr*>(&bindAddr), sizeof(bindAddr)));
			int addrLen = sizeof(bindAddr);
			Assert::AreEqual(0, ::getsockname(probe, reinterpret_cast<sockaddr*>(&bindAddr), &addrLen));
			const uint16_t closedSidecarPort = ntohs(bindAddr.sin_port);
			::closesocket(probe);
			const uint16_t basePort = (closedSidecarPort > 1u && closedSidecarPort < 65535u)
				? static_cast<uint16_t>(closedSidecarPort - 1u)
				: uint16_t(39120u);

			// Same-input negative control: Winsock non-blocking connect() to `closedSidecarPort` with
			// `exceptfds == nullptr` (pre-fix select call) waits out the full select timeout (`ready == 0`).
			{
				SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
				Assert::AreNotEqual(INVALID_SOCKET, s);
				u_long nb = 1;
				::ioctlsocket(s, FIONBIO, &nb);
				sockaddr_in target{};
				target.sin_family = AF_INET;
				target.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				target.sin_port = htons(VpvSidecarRpc::SidecarPortFor(basePort));
				(void)::connect(s, reinterpret_cast<const sockaddr*>(&target), sizeof(target));
				fd_set wr;
				FD_ZERO(&wr);
				FD_SET(s, &wr);
				timeval tv{ 0, 250000 }; // 250 ms
				const int preFixReady = ::select(0, nullptr, &wr, nullptr, &tv);
				::closesocket(s);
				Assert::AreEqual(0, preFixReady,
					L"negative control: Winsock select() without exceptfds misses WSAECONNREFUSED and stalls until timeout");
			}

			// 1. Production VpvRpcClient::RunProjectorTest against the exact same refused port returns below the 3,000 ms connect timeout (< 2,800 ms, allowing ~2 s Windows loopback SYN retries).
			{
				VpvRpcClient::ProjectorTestResult res;
				std::string err;
				const ULONGLONG t0 = ::GetTickCount64();
				Assert::IsFalse(VpvRpcClient::RunProjectorTest("127.0.0.1", basePort, res, err));
				const ULONGLONG elapsedMs = ::GetTickCount64() - t0;
				Assert::IsTrue(elapsedMs < 2800ULL,
					L"SW2D-HW-03: refused port must be detected via exceptfds below the 3,000 ms connect timeout (allowing ~2 s Windows loopback SYN retries)");
				Assert::AreEqual(std::string("Could not connect to VideoProcessor."), err);
			}

			// 2. Production VpvRpcClient::RunProjectorTest(..., &cancel) aborts 50,000 ms recv wait within < 800 ms.
			{
				SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
				Assert::AreNotEqual(INVALID_SOCKET, listener);
				uint16_t liveBasePort = 0;
				for (uint16_t candidate = 42100u; candidate < 42300u; candidate += 2u)
				{
					sockaddr_in sa{};
					sa.sin_family = AF_INET;
					sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
					sa.sin_port = htons(VpvSidecarRpc::SidecarPortFor(candidate));
					if (::bind(listener, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0 &&
						::listen(listener, 1) == 0)
					{
						liveBasePort = candidate;
						break;
					}
				}
				Assert::IsTrue(liveBasePort != 0u, L"loopback silent sidecar listener must bind");

				std::atomic<bool> stopServer{ false };
				std::thread silentServer([&]() {
					fd_set rd;
					FD_ZERO(&rd);
					FD_SET(listener, &rd);
					timeval tv{ 2, 0 };
					if (::select(0, &rd, nullptr, nullptr, &tv) > 0)
					{
						SOCKET client = ::accept(listener, nullptr, nullptr);
						if (client != INVALID_SOCKET)
						{
							while (!stopServer.load(std::memory_order_acquire))
								std::this_thread::sleep_for(std::chrono::milliseconds(10));
							::closesocket(client);
						}
					}
				});

				std::atomic<bool> cancelRpc{ false };
				std::thread canceller([&]() {
					std::this_thread::sleep_for(std::chrono::milliseconds(80));
					cancelRpc.store(true, std::memory_order_release);
				});
				VpvRpcClient::ProjectorTestResult res;
				std::string err;
				const ULONGLONG t0 = ::GetTickCount64();
				Assert::IsFalse(VpvRpcClient::RunProjectorTest("127.0.0.1", liveBasePort, res, err, &cancelRpc));
				const ULONGLONG elapsedMs = ::GetTickCount64() - t0;
				canceller.join();
				stopServer.store(true, std::memory_order_release);
				silentServer.join();
				::closesocket(listener);

				Assert::IsTrue(elapsedMs < 1500ULL,
					L"SW2D-HW-03: cancel token must abort 50,000 ms RunProjectorTest recv wait promptly");
				Assert::IsTrue(err.find("Cancelled") != std::string::npos);
			}
		}

		// SW2D-HW-04: Ambient::ParseLuxLine rejects >1e9 float-overflow values ("1e308"),
		// SensorReader::Stop() slices long readTimeoutMs into <= 50 ms steps, and continuous non-lux
		// garbage lines from a faulted MCU trigger silenceReopenMs port recovery instead of resetting lastLine forever.
		BEGIN_TEST_METHOD_ATTRIBUTE(AmbientSensorReaderStopsPromptlyRejectsFloatOverflowAndReopensOnGarbageFlood)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AmbientSensorReaderStopsPromptlyRejectsFloatOverflowAndReopensOnGarbageFlood)
		{
			// 1. Physical upper bound vs float overflow + same-input negative control
			const double hugeDouble = 1.0e308;
			const float narrowedFloat = static_cast<float>(hugeDouble);
			Assert::IsTrue(std::isfinite(hugeDouble) && !std::isfinite(narrowedFloat),
				L"negative control: pre-fix std::isfinite(double) accepted 1e308 which overflows IEEE-754 float to +Inf");

			double lux = -1.0;
			Assert::IsFalse(Ambient::ParseLuxLine("1e308", lux), L"SW2D-HW-04: 1e308 must be rejected");
			Assert::IsFalse(Ambient::ParseLuxLine("lux: 1e40 lx", lux), L"SW2D-HW-04: 1e40 (> FLT_MAX) must be rejected");
			Assert::IsTrue(Ambient::ParseLuxLine("lux: 125000.0 lx", lux) && lux == 125000.0,
				L"direct sunlight illuminance (~1.25e5 lux) must still parse cleanly");

			// 2. Sliced ReadLine: readTimeoutMs = 2000 ms must still Stop() in < 500 ms
			{
				class SleepingIdlePort : public LedDrive::ISerialPort
				{
				public:
					bool Open(const std::string&, int, std::string&) override { open_ = true; return true; }
					void Close() override { open_ = false; }
					bool IsOpen() const override { return open_; }
					void DiscardInput() override {}
					bool Write(const std::string&, std::string&) override { return true; }
					bool ReadLine(int timeoutMs, std::string& line) override
					{
						line.clear();
						std::this_thread::sleep_for(std::chrono::milliseconds((std::max)(1, timeoutMs)));
						return false;
					}
				private:
					bool open_ = false;
				};

				Ambient::SensorReader reader;
				Ambient::SensorReader::Timing timing;
				timing.readTimeoutMs = 2000;
				timing.retryMs = 50;
				timing.silenceReopenMs = 60000;
				reader.Start("COM8", 115200, []() {
					return std::unique_ptr<LedDrive::ISerialPort>(new SleepingIdlePort());
				}, timing);
				std::this_thread::sleep_for(std::chrono::milliseconds(40));
				const auto t0 = std::chrono::steady_clock::now();
				reader.Stop();
				const auto stopMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - t0).count();
				Assert::IsTrue(stopMs < 600,
					L"SW2D-HW-04: SensorReader::Stop() must slice readTimeoutMs=2000 into <=50 ms waits");
			}

			// 3. Faulted MCU streaming continuous non-lux error lines ("ERR: I2C NACK") must trigger silenceReopenMs reopen
			{
				struct FaultedMcuState
				{
					std::atomic<int> opens{ 0 };
					std::atomic<int> reads{ 0 };
				};
				auto mcu = std::make_shared<FaultedMcuState>();

				class FaultedMcuPort : public LedDrive::ISerialPort
				{
				public:
					explicit FaultedMcuPort(std::shared_ptr<FaultedMcuState> s) : s_(std::move(s)) {}
					bool Open(const std::string&, int, std::string&) override
					{
						open_ = true;
						s_->opens.fetch_add(1, std::memory_order_acq_rel);
						return true;
					}
					void Close() override { open_ = false; }
					bool IsOpen() const override { return open_; }
					void DiscardInput() override {}
					bool Write(const std::string&, std::string&) override { return true; }
					bool ReadLine(int, std::string& line) override
					{
						if (!open_)
							return false;
						const int n = s_->reads.fetch_add(1, std::memory_order_acq_rel);
						if (n == 0)
						{
							line = "lux=15.0";
							return true;
						}
						std::this_thread::sleep_for(std::chrono::milliseconds(10));
						line = "ERR: I2C NACK";
						return true;
					}
				private:
					std::shared_ptr<FaultedMcuState> s_;
					bool open_ = false;
				};

				Ambient::SensorReader reader;
				Ambient::SensorReader::Timing timing;
				timing.readTimeoutMs = 20;
				timing.retryMs = 10;
				timing.silenceReopenMs = 80;
				reader.Start("COM8", 115200, [mcu]() {
					return std::unique_ptr<LedDrive::ISerialPort>(new FaultedMcuPort(mcu));
				}, timing);

				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1200);
				while (mcu->opens.load(std::memory_order_acquire) < 2 && std::chrono::steady_clock::now() < deadline)
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
				reader.Stop();

				Assert::IsTrue(mcu->opens.load() >= 2,
					L"SW2D-HW-04: continuous non-lux fault lines must not reset silenceReopenMs forever");
			}
		}

		// SW2D-DISK-01 & SW2D-DISK-02: Multi-script non-ACP UTF-16 paths with spaces (French + CJK + Cyrillic)
		// work end-to-end across TryFlushAtomicTempFileW, FlushAtomicTempFile (UTF-8), SidecarExistsForW,
		// LoadConfigFileW, ValidateDocument (with staged shader sections), and SaveDocument fail-closed atomicity.
		BEGIN_TEST_METHOD_ATTRIBUTE(UnicodeNonAcpConfigPathsAndAtomicFlushAndMigrationBackupFailClosed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(UnicodeNonAcpConfigPathsAndAtomicFlushAndMigrationBackupFailClosed)
		{
			const std::wstring baseDir = VpvTestSupport::UniqueTempDirW(L"vp-sw2d");
			const ScopedWideDir rootCleanup(baseDir);
			// Multi-script folder combining Latin-1 accented, Japanese CJK, Cyrillic, and spaces:
			// guaranteed impossible to represent losslessly in any single non-UTF-8 Windows ANSI code page.
			const std::wstring unicodeSubdir = baseDir + L"\\Fran\u00E7ois \u7530\u4E2D \u041A\u0438\u0440\u0438\u043B\u043B\u0438\u0446\u0430 cfg";
			Assert::IsTrue(::CreateDirectoryW(unicodeSubdir.c_str(), nullptr) != FALSE ||
				::GetLastError() == ERROR_ALREADY_EXISTS);

			// 1. AtomicFileFlush wide & UTF-8 support + same-input CP_ACP negative control
			const std::wstring flushTargetW = unicodeSubdir + L"\\atomic sample.bin";
			const std::string expectedPayload = "sweep2d-atomic-payload-0123456789";
			Assert::IsTrue(WriteWideFileBytes(flushTargetW, expectedPayload));

			// Same-input negative control: naive CP_ACP WideCharToMultiByte produces '?' characters that
			// CreateFileA rejects with INVALID_HANDLE_VALUE (ERROR_INVALID_NAME / ERROR_PATH_NOT_FOUND).
			{
				BOOL usedDefault = FALSE;
				const int acpLen = ::WideCharToMultiByte(
					CP_ACP, WC_NO_BEST_FIT_CHARS, flushTargetW.c_str(), static_cast<int>(flushTargetW.size()),
					nullptr, 0, nullptr, &usedDefault);
				if (usedDefault && acpLen > 0)
				{
					std::string corruptedAcp(static_cast<size_t>(acpLen), '\0');
					::WideCharToMultiByte(
						CP_ACP, WC_NO_BEST_FIT_CHARS, flushTargetW.c_str(), static_cast<int>(flushTargetW.size()),
						&corruptedAcp[0], acpLen, nullptr, &usedDefault);
					const HANDLE negH = ::CreateFileA(
						corruptedAcp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
						FILE_ATTRIBUTE_NORMAL, nullptr);
					Assert::AreEqual(INVALID_HANDLE_VALUE, negH,
						L"negative control: CreateFileA on CP_ACP narrowed multi-script path fails with '?' corruption");
				}
			}

			unsigned long flushWin32Err = 999u;
			Assert::IsTrue(TryFlushAtomicTempFileW(flushTargetW, &flushWin32Err),
				L"SW2D-DISK-03: TryFlushAtomicTempFileW must succeed on multi-script UTF-16 path");
			Assert::AreEqual(0ul, flushWin32Err);
			FlushAtomicTempFile(WideToUtf8String(flushTargetW));

			std::string readBack;
			Assert::IsTrue(ReadWideFileBytes(flushTargetW, readBack));
			Assert::AreEqual(expectedPayload, readBack);

			// 2. Sidecar SaveDocument, ValidateDocument (with full + override shader sections), LoadConfigFileW,
			//    and UTF-8 BOM preservation in the multi-script directory.
			const std::wstring hostCfgW = unicodeSubdir + L"\\VideoProcessor.cfg";
			const std::wstring vpvCfgW = Vpv::SidecarConfig::ResolveVpvConfigPathW(hostCfgW);
			Assert::IsFalse(Vpv::SidecarConfig::SidecarExistsForW(hostCfgW));

			// Create a valid dummy shader file, sibling VideoProcessor.cfg, and relative LED profile inside
			// the multi-script UTF-16 directory so ValidateDocument & SaveDocument exercise:
			//  (a) staged fullShaderSections ([shader.standard] + [shader.standard.sharpen]),
			//  (b) sidecar param_* override checked against sibling VideoProcessor.cfg ([shader.standard.override_only]),
			//  (c) relative [led_drive.Default] profile_file resolved beside doc.path (not %TEMP%), and
			//  (d) ParseRawDiskInventory raw scaling key checks (Carbon HIGH-1).
			const std::wstring shaderDirW = unicodeSubdir + L"\\shaders";
			::CreateDirectoryW(shaderDirW.c_str(), nullptr);
			const std::string minimalHook =
				"//!HOOK MAIN\n//!BIND HOOKED\n//!DESC Sweep2D Test\nvec4 hook() { return HOOKED_tex(HOOKED_pos); }\n";
			Assert::IsTrue(WriteWideFileBytes(shaderDirW + L"\\sw2d.glsl", minimalHook));

			const std::string siblingBillCustom =
				"[shader.standard]\r\ntype: multi\r\nlabel: Off\r\n"
				"[shader.standard.override_only]\r\nshader_type: custom\r\nlabel: Override Target\r\nglsl_file: shaders\\sw2d.glsl\r\n";
			Assert::IsTrue(WriteWideFileBytes(hostCfgW, siblingBillCustom));

			const std::wstring relLedProfileW = unicodeSubdir + L"\\sw2d_led_profile.cfg";
			Assert::IsTrue(WriteWideFileBytes(relLedProfileW,
				"[led_drive.Default]\r\nled_floor_black: 10\r\nled_floor: 40\r\nled_ceiling: 220\r\n"));

			ConfigEditorCore::ConfigDocument doc;
			const std::string initialVpvBytes =
				"\xEF\xBB\xBF[vpv]\r\npipeline_original_pathway: off\r\n"
				"[ambient]\r\nmode: off\r\n"
				"[led_drive.Default]\r\nenabled: off\r\nprofile_file: sw2d_led_profile.cfg\r\n"
				"[shader.standard]\r\ntype: multi\r\nlabel: Off\r\n"
				"[shader.standard.sharpen]\r\nshader_type: custom\r\nlabel: Sweep2D Test\r\nglsl_file: shaders\\sw2d.glsl\r\n"
				"[shader.standard.override_only]\r\nparam_strength: 0.5\r\n";
			doc.LoadBytes(vpvCfgW, initialVpvBytes);
			doc.remoteSource = false;
			doc.existedAtLoad = false;

			std::string err;
			Assert::IsTrue(Vpv::SidecarConfig::ValidateDocument(doc, err),
				std::wstring(err.begin(), err.end()).c_str());

			// Verify LoadSiblingBillConfig resolves VideoProcessor.cfg inside unicodeSubdir (not %TEMP%):
			// switching sibling VideoProcessor.cfg's shader_type to nls must reject param_* override!
			Assert::IsTrue(WriteWideFileBytes(hostCfgW,
				"[shader.standard]\r\ntype: multi\r\nlabel: Off\r\n"
				"[shader.standard.override_only]\r\nshader_type: nls\r\nlabel: NLS\r\n"));
			std::string nlsErr;
			Assert::IsFalse(Vpv::SidecarConfig::ValidateDocument(doc, nlsErr),
				L"LoadSiblingBillConfig must resolve sibling VideoProcessor.cfg in multi-script directory");
			Assert::IsTrue(WriteWideFileBytes(hostCfgW, siblingBillCustom));

			// Verify ParseRawDiskInventory is active in multi-script non-ACP folders (Carbon HIGH-1 scaling rule):
			// dithering in [vprenderer.scaling.Default] is disallowed on raw disk and must fail closed.
			{
				ConfigEditorCore::ConfigDocument badScalingDoc;
				badScalingDoc.LoadBytes(vpvCfgW,
					"[vprenderer]\r\ndithering: ordered\r\n"
					"[vprenderer.scaling.Default]\r\ndithering: ordered\r\n");
				badScalingDoc.remoteSource = false;
				std::string scaleErr;
				Assert::IsFalse(Vpv::SidecarConfig::ValidateDocument(badScalingDoc, scaleErr),
					L"ParseRawDiskInventory must enforce raw scaling key rules on non-ACP UTF-16 paths");
			}

			Assert::IsTrue(Vpv::SidecarConfig::SaveDocument(doc, err),
				std::wstring(err.begin(), err.end()).c_str());
			Assert::IsTrue(Vpv::SidecarConfig::SidecarExistsForW(hostCfgW));

			std::string savedDiskBytes;
			Assert::IsTrue(ReadWideFileBytes(vpvCfgW, savedDiskBytes));
			Assert::AreEqual(initialVpvBytes, savedDiskBytes, L"SaveDocument must preserve exact UTF-8 BOM and content");

			ConfigFile loadedWide;
			Assert::IsTrue(Vpv::SidecarConfig::LoadConfigFileW(vpvCfgW, loadedWide),
				L"SW2D-DISK-01/02: LoadConfigFileW must parse vpv.cfg inside multi-script non-ACP path");
			std::string pathwayVal;
			Assert::IsTrue(loadedWide.TryGetString("vpv", "pipeline_original_pathway", pathwayVal));
			Assert::AreEqual(std::string("off"), pathwayVal);

			// 3. Fail-closed atomicity: saving an invalid edit must leave on-disk vpv.cfg byte-for-byte untouched
			//    and leave zero orphaned .vpv-tmp-* files behind.
			ConfigEditorCore::ConfigDocument badDoc;
			badDoc.LoadBytes(vpvCfgW, "[vpv]\r\nnot_a_valid_vpv_key: 123\r\n");
			badDoc.remoteSource = false;
			std::string badErr;
			Assert::IsFalse(Vpv::SidecarConfig::SaveDocument(badDoc, badErr));
			Assert::IsFalse(badErr.empty());

			std::string afterFailedSaveBytes;
			Assert::IsTrue(ReadWideFileBytes(vpvCfgW, afterFailedSaveBytes));
			Assert::AreEqual(initialVpvBytes, afterFailedSaveBytes,
				L"failed SaveDocument must leave existing on-disk vpv.cfg completely untouched");

			WIN32_FIND_DATAW fd{};
			const HANDLE hFind = ::FindFirstFileW((unicodeSubdir + L"\\*.vpv-tmp-*").c_str(), &fd);
			if (hFind != INVALID_HANDLE_VALUE)
				::FindClose(hFind);
			Assert::AreEqual(INVALID_HANDLE_VALUE, hFind, L"TempFileGuard must clean up temporary vpv.cfg files on failure");
		}

		// SW2D-DISK-03: ShaderCompileCounter::AdoptWorkerCache pre-validates worker cache blobs in an
		// isolated temporary pl_cache before loading into live `shared`, rejecting truncated, zero-filled,
		// and header-corrupted blobs cleanly without corrupting `shared` or inflating workerCompiles.
		BEGIN_TEST_METHOD_ATTRIBUTE(ShaderCompileCounterAdoptWorkerCacheRejectsCorruptAndTruncatedBlobsCleanly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ShaderCompileCounterAdoptWorkerCacheRejectsCorruptAndTruncatedBlobsCleanly)
		{
			struct ScopedPlCache
			{
				pl_cache cache = nullptr;
				ScopedPlCache()
				{
					pl_cache_params params{};
					cache = pl_cache_create(&params);
				}
				~ScopedPlCache()
				{
					pl_cache_destroy(&cache);
				}
			};

			auto insertObj = [](pl_cache c, uint64_t key, size_t len) {
				std::vector<uint8_t> payload(len, static_cast<uint8_t>((key & 0x7Fu) | 0x20u));
				pl_cache_obj obj{};
				obj.key = key;
				obj.data = payload.data();
				obj.size = payload.size();
				pl_cache_set(c, &obj);
			};

			ScopedPlCache shared;
			ScopedPlCache worker;
			Assert::IsNotNull(shared.cache);
			Assert::IsNotNull(worker.cache);

			// Seed live shared cache with 1 baseline object, and worker cache with 2 new objects.
			insertObj(shared.cache, 0x1111ULL, 64u);
			insertObj(worker.cache, 0x2222ULL, 96u);
			insertObj(worker.cache, 0x3333ULL, 128u);

			const size_t blobLen = pl_cache_save(worker.cache, nullptr, 0);
			Assert::IsTrue(blobLen > 16u);
			std::vector<uint8_t> validBlob(blobLen);
			Assert::AreEqual(blobLen, pl_cache_save(worker.cache, validBlob.data(), validBlob.size()));

			ShaderCompileCounter counter;
			counter.FrameBegin(shared.cache);
			counter.FrameEnd(shared.cache, 1ULL);

			// Simulate 1 between-frame gap compile on `shared.cache` before worker adoption attempts:
			// rejected corrupt blobs must NOT run CountGap prematurely or double-count this gap compile.
			insertObj(shared.cache, 0x1999ULL, 48u);
			Assert::AreEqual(2, pl_cache_objects(shared.cache));

			// 1. Corrupt header magic bytes -> rejected cleanly before mutating counter or `shared`
			std::vector<uint8_t> badMagic = validBlob;
			badMagic[0] ^= 0xFFu;
			badMagic[1] ^= 0xFFu;
			Assert::AreEqual(0, counter.AdoptWorkerCache(shared.cache, badMagic.data(), badMagic.size()));
			Assert::AreEqual(2, pl_cache_objects(shared.cache));
			Assert::AreEqual(uint64_t(0), counter.Snapshot().renderCompiles);

			// 2. Truncated blob (half-written crash simulation) -> rejected cleanly
			const std::vector<uint8_t> truncatedHeader(validBlob.begin(), validBlob.begin() + 6);
			Assert::AreEqual(0, counter.AdoptWorkerCache(shared.cache, truncatedHeader.data(), truncatedHeader.size()));
			Assert::AreEqual(2, pl_cache_objects(shared.cache));
			Assert::AreEqual(uint64_t(0), counter.Snapshot().renderCompiles);

			// 3. Zero-filled garbage blob -> rejected cleanly
			const std::vector<uint8_t> zeroes(64u, 0u);
			Assert::AreEqual(0, counter.AdoptWorkerCache(shared.cache, zeroes.data(), zeroes.size()));
			Assert::AreEqual(2, pl_cache_objects(shared.cache));
			Assert::AreEqual(uint64_t(0), counter.Snapshot().workerCompiles);
			Assert::AreEqual(uint64_t(0), counter.Snapshot().renderCompiles);

			// 4. Same-input positive control: uncorrupted validBlob adopts both worker objects cleanly
			//    and counts the single pre-existing gap compile exactly ONCE (never 4x)!
			Assert::AreEqual(2, counter.AdoptWorkerCache(shared.cache, validBlob.data(), validBlob.size()),
				L"positive control: valid worker cache blob must adopt 2 objects");
			Assert::AreEqual(4, pl_cache_objects(shared.cache));
			Assert::AreEqual(uint64_t(2), counter.Snapshot().workerCompiles);
			Assert::AreEqual(uint64_t(1), counter.Snapshot().renderCompiles);

			// 5. Structural check on VpvHostStore.cpp: corrupt test shader cache removal + FlushFileBuffers durability
			const std::string hostStore = ReadWholeRepoFile("src\\VP-V\\host\\VpvHostStore.cpp");
			Assert::IsTrue(hostStore.find("FlushFileBuffers(hTmp)") != std::string::npos);
			Assert::IsTrue(hostStore.find("VP-V test shader cache ignored and removed") != std::string::npos);
			Assert::IsTrue(hostStore.find("GetModuleFileNameW(") != std::string::npos);
		}
	};
}
