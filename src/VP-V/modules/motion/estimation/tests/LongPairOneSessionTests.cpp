// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CFA-4 (cf-a-spec.md section CFA-4; owner decision 2026-12-05, owner-decisions-2026-11-07.md:1176 "long pair on the ONE session";
// MO-34; estimation README "three job classes"): the I-to-I long pair is the THIRD job class of the look-ahead producer and runs on
// the producer's ONE optical-flow session (priority core pair > on-demand request > long pair, ProducerJobs.h). There is no second
// (hinted) session any more: NvOpticalFlow::Sessions counts Engine == 1 and Hinted == 0 while long pairs run.
//
// Contract (spec names + the CF-A integrator's ruling of 2026-12-05 on the implemented names):
//   * MotionAhead::Producer::Stats::longPairs / longPairsDeferred (once per long pair that waited while a core pair or a request
//     was chosen) / longPairsDeclined / longPairChainResets / longPairReopens; NvOpticalFlow::Sessions counts;
//   * VpLongPair::Service::SetNvofExecutor(std::shared_ptr<VpLongPair::INvofExecutor>) (null unbinds); the producer implements
//     INvofExecutor (longpair/LongPairNvof.h, RunNvofLongPair blocks the service thread until the worker ran or declined the pair);
//   * MotionAhead::Producer::TestEngine::longPair(const VpLongPair::NvofJob&, Field&, bool& hintBound, std::string& why): the CPU
//     seam's stand-in for the session run (NvofJob::hint = the hint resampled to the 4x4 grid, S10.5, null = no hint);
//   * the driver offers no restore of the temporal-hint chain: a long pair RESETS it, counted in longPairChainResets and
//     RequestStats::hintsLost, and the next core pair runs unhinted;
//   * VectorEngine::SubmitLongPairPlanes / TakeLongPair: the engine's route to the producer's service (Unavailable with no running
//     producer). The pl_tex IVectorEngine::SubmitLongPair stays Unavailable (no caller until TD wiring).
//
// Base behaviour (claude/p-nvof-split-tests @ 706a84cba with the P-NVOF-SPLIT production): the long pair runs on the service's OWN
// thread and its OWN HintedEngine session (counted SessionKind::Hinted), never on the producer's worker; IVectorEngine::SubmitLongPair
// answers Unavailable whatever producer is published; the producer has no long-pair counters. Each test below names the base
// behaviour that fails it and its negative control.
//
// Hardware tests (Category GpuHardware): run only with VP_TEST_GPU=hardware; skipped ONLY when nvofapi64.dll or the optical-flow
// engine is missing (NvOpticalFlow's own words "nvofapi64.dll" / "no optical flow engine"); every other error fails.
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/MotionValidity.h>
#include <VP-V/modules/motion/estimation/NvOpticalFlow.h>
#include <VP-V/modules/motion/estimation/OnDemandEstimate.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/longpair/LongPairNvof.h>
#include <VP-V/modules/motion/estimation/longpair/LongPairService.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <atlbase.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace LongPairOneSession
	{
		using Producer = MotionAhead::Producer;
		using NvOpticalFlow::Sessions;
		using NvOpticalFlow::SessionKind;

		// Long pairs appear in the trace as kLongMark + the pair's id (the first resampled hint cell's vx in whole half px: a constant
		// hint resamples to the same constant; 0 for an unhinted pair); look-ahead
		// (core) jobs as their sequence; on-demand requests as the negative of their `to`.
		constexpr long long kLongMark = 1000000;

		// A gate a seam callback waits on, so the test controls what the worker is doing.
		struct Gate
		{
			std::mutex m;
			std::condition_variable cv;
			bool open = false;
			bool entered = false;
			void Enter()
			{
				std::unique_lock<std::mutex> lock(m);
				entered = true;
				cv.notify_all();
				cv.wait_for(lock, std::chrono::seconds(10), [this] { return open; });
			}
			bool WaitUntilEntered()
			{
				std::unique_lock<std::mutex> lock(m);
				return cv.wait_for(lock, std::chrono::seconds(5), [this] { return entered; });
			}
			void Open()
			{
				std::lock_guard<std::mutex> lock(m);
				open = true;
				cv.notify_all();
			}
		};

		struct LongPairTestStopGuard
		{
			MotionAhead::Producer* producer = nullptr;
			VpLongPair::Service* svc = nullptr;
			Gate* gate = nullptr;
			~LongPairTestStopGuard()
			{
				if (gate) gate->Open();
				if (svc)
				{
					svc->SetNvofExecutor(nullptr);
					svc->SetEpochSource(nullptr);
				}
				if (producer) producer->Stop();
			}
			LongPairTestStopGuard(const LongPairTestStopGuard&) = delete;
			LongPairTestStopGuard& operator=(const LongPairTestStopGuard&) = delete;
		};

		struct SessionsResetGuard
		{
			SessionsResetGuard() { Sessions::ResetForTest(); }
			~SessionsResetGuard() { Sessions::ResetForTest(); }
			SessionsResetGuard(const SessionsResetGuard&) = delete;
			SessionsResetGuard& operator=(const SessionsResetGuard&) = delete;
		};

		struct VramUsersResetGuard
		{
			VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
			~VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
			VramUsersResetGuard(const VramUsersResetGuard&) = delete;
			VramUsersResetGuard& operator=(const VramUsersResetGuard&) = delete;
		};

		// Standard C++17 explicit-instantiation private-member probe to inspect Producer::longPairQueue under Producer::mutex
		// without modifying production headers or relying on fixed sleep_for race windows (T03-27).
		template <class Tag, typename Tag::type Member>
		struct ExposeProducerMember
		{
			friend typename Tag::type ProducerMemberOf(Tag) { return Member; }
		};
		struct ProducerMutexTag
		{
			using type = std::mutex Producer::*;
			friend type ProducerMemberOf(ProducerMutexTag);
		};
		template struct ExposeProducerMember<ProducerMutexTag, &Producer::mutex>;

		struct ProducerAnyWorkTag
		{
			using type = bool (Producer::*)() const;
			friend type ProducerMemberOf(ProducerAnyWorkTag);
		};
		template struct ExposeProducerMember<ProducerAnyWorkTag, &Producer::AnyWorkLocked>;

		inline bool ProducerHasQueuedWork(const Producer& p)
		{
			std::lock_guard<std::mutex> lk(const_cast<Producer&>(p).*ProducerMemberOf(ProducerMutexTag{}));
			return (p.*ProducerMemberOf(ProducerAnyWorkTag{}))();
		}

		// T03-27: Deterministic hand-off spy replacing blind kHandOffMs sleeps — waits until the service thread
		// enters RunNvofLongPair AND the producer's mutex-protected longPairQueue actually holds the enqueued work.
		class HandOffSpy final : public VpLongPair::INvofExecutor
		{
		public:
			explicit HandOffSpy(std::shared_ptr<Producer> inner) : inner_(std::move(inner)) {}
			bool RunNvofLongPair(const VpLongPair::NvofJob& job, VpLongPair::Field& out, std::string& why, bool& hintBound) override
			{
				{
					std::lock_guard<std::mutex> lk(mu_);
					++entered_;
				}
				cv_.notify_all();
				return inner_->RunNvofLongPair(job, out, why, hintBound);
			}
			bool WaitEntered(size_t count)
			{
				{
					std::unique_lock<std::mutex> lk(mu_);
					if (!cv_.wait_for(lk, std::chrono::seconds(5), [&] { return entered_ >= count; }))
						return false;
				}
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
				while (std::chrono::steady_clock::now() < deadline)
				{
					const Producer::Stats st = inner_->GetStats();
					if (ProducerHasQueuedWork(*inner_) || (st.longPairs + st.longPairsDeclined) >= count)
						return true;
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				return false;
			}
		private:
			std::shared_ptr<Producer> inner_;
			std::mutex mu_;
			std::condition_variable cv_;
			size_t entered_ = 0;
		};

		struct Trace
		{
			std::mutex m;
			std::vector<long long> order;
			std::map<uint64_t, bool> continuous;   // core pair `to` -> the hint decision the worker took for it
			void Push(long long v)
			{
				std::lock_guard<std::mutex> lock(m);
				order.push_back(v);
			}
			void Continuity(uint64_t to, bool c)
			{
				std::lock_guard<std::mutex> lock(m);
				continuous[to] = c;
			}
			std::vector<long long> Order()
			{
				std::lock_guard<std::mutex> lock(m);
				return order;
			}
			bool ContinuityOf(uint64_t to, bool& c)
			{
				std::lock_guard<std::mutex> lock(m);
				const auto it = continuous.find(to);
				if (it == continuous.end())
					return false;
				c = it->second;
				return true;
			}
		};

		void FillField(int w, int h, VpLongPair::Field& out)
		{
			out.gridW = VpLongPair::GridOf(w);
			out.gridH = VpLongPair::GridOf(h);
			const size_t cells = static_cast<size_t>(out.gridW) * out.gridH;
			out.forward.assign(cells * 2, 0);
			out.backward.assign(cells * 2, 0);
			out.forwardCost.assign(cells, 0);
			out.backwardCost.assign(cells, 0);
		}

		// The CPU seam: no device, no session. `jobGate` holds the worker inside core job `gateAt`; `longGate` holds it inside the
		// long pair with id 1.
		std::shared_ptr<Producer::TestEngine> Seam(Trace& trace, Gate* jobGate = nullptr, uint64_t gateAt = 0, Gate* longGate = nullptr)
		{
			auto seam = std::make_shared<Producer::TestEngine>();
			seam->job = [&trace, jobGate, gateAt](uint64_t sequence, uint64_t) {
				if (jobGate && sequence == gateAt)
					jobGate->Enter();
				trace.Push(static_cast<long long>(sequence));
				return true;
			};
			seam->request = [&trace](const VpMotion::OnDemand::PairRequest& rq, VpMotion::OnDemand::Mode, MotionAhead::Flow& flow) {
				trace.Push(-static_cast<long long>(rq.to));
				flow.halfW = static_cast<int>(rq.to);
				return true;
			};
			seam->onPairContinuous = [&trace](uint64_t sequence, bool continuous) { trace.Continuity(sequence, continuous); };
			seam->longPair = [&trace, longGate](const VpLongPair::NvofJob& job, VpLongPair::Field& out, bool& hintBound, std::string&) {
				const bool hinted = job.hint && !job.hint->empty();
				const int id = hinted ? static_cast<int>(VpLongPair::FromS105((*job.hint)[0])) : 0;
				if (longGate && id == 1)
					longGate->Enter();
				trace.Push(kLongMark + id);
				hintBound = hinted;
				FillField(job.w, job.h, out);
				return true;
			};
			return seam;
		}

		VpLongPair::HintField ConstHint(int w, int h, float vx, float vy)
		{
			VpLongPair::HintField hf;
			hf.cellPx = 8;
			hf.gridW = (w + 7) / 8;
			hf.gridH = (h + 7) / 8;
			hf.vx.assign(static_cast<size_t>(hf.gridW) * hf.gridH, vx);
			hf.vy.assign(hf.vx.size(), vy);
			return hf;
		}

		bool WaitTake(VpLongPair::Service& svc, uint64_t ticket, VpLongPair::Result& out, int ms = 10000)
		{
			for (int i = 0; i < ms / 5; ++i)
			{
				if (svc.TryTake(ticket, out))
					return true;
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			return false;
		}

		bool WaitOrder(Trace& trace, size_t n)
		{
			for (int i = 0; i < 1000; ++i)
			{
				if (trace.Order().size() >= n)
					return true;
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			return false;
		}

		// The service hands a submitted pair to the producer's queue on its own thread (or at once). The tests that need the pair to
		// WAIT in the producer's queue before the worker is released give that hand-off this long: a thread hand-off takes
		// microseconds, so 250 ms is more than two orders of magnitude of margin (never a pass/fail bar, only a precondition).
		constexpr int kHandOffMs = 250;

		std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		// ---- hardware helpers ------------------------------------------------------------------------------------------------
		bool HardwareRequested()
		{
			char mode[32] = {};
			size_t length = 0;
			return getenv_s(&length, mode, sizeof(mode), "VP_TEST_GPU") == 0 && std::string(mode) == "hardware";
		}

		bool EngineMissing(const std::string& error)
		{
			return error.find("nvofapi64.dll") != std::string::npos || error.find("no optical flow engine") != std::string::npos;
		}

		bool NvofDriverPresent()
		{
			HMODULE module = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			if (!module)
				return false;
			FreeLibrary(module);   // a probe only; the product loads its own reference
			return true;
		}

		// False = skipped (not a hardware run, or no driver library). With the library present, a missing NVIDIA adapter or a device
		// failure FAILS.
		bool NvidiaDeviceOrSkip(const char* test, CComPtr<ID3D11Device>& device)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, test, HardwareRequested(),
					"VP_TEST_GPU=hardware is not set"))
				return false;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, test, NvofDriverPresent(),
					"nvofapi64.dll not found (no NVIDIA driver with the optical flow engine)"))
				return false;
			CComPtr<IDXGIFactory1> factory;
			Assert::IsTrue(SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))), L"DXGI factory");
			CComPtr<IDXGIAdapter1> nvidia;
			for (UINT i = 0;; ++i)
			{
				CComPtr<IDXGIAdapter1> adapter;
				if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
					break;
				DXGI_ADAPTER_DESC1 desc{};
				adapter->GetDesc1(&desc);
				if (desc.VendorId == 0x10DE)
					nvidia = adapter;
			}
			Assert::IsTrue(nvidia != nullptr, L"nvofapi64.dll is present but no NVIDIA adapter was enumerated");
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nvidia, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
				nullptr, nullptr)), L"D3D11 device on the NVIDIA adapter");
			return true;
		}

		// A textured whole-frame pan (P010 source), DX / DY source px per frame: every core pair has real, unambiguous motion.
		class Pan
		{
		public:
			Pan(int w, int h, int dx, int dy, uint32_t seed) : W(w), H(h), DX(dx), DY(dy), BW(w + 96), BH(h + 96), base(static_cast<size_t>(BW) * BH)
			{
				for (uint8_t& v : base)
				{
					seed = seed * 1664525u + 1013904223u;
					v = static_cast<uint8_t>(seed >> 24);
				}
			}
			uint8_t LumaAt(int index, int x, int y) const
			{
				int sx = x - index * DX + 48, sy = y - index * DY + 48;
				sx = sx < 0 ? 0 : sx >= BW ? BW - 1 : sx;
				sy = sy < 0 ? 0 : sy >= BH ? BH - 1 : sy;
				return base[static_cast<size_t>(sy) * BW + sx];
			}
			AnalysisLumaSource Frame(int index) const
			{
				auto buffer = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(W) * H * 3 / 2, static_cast<uint16_t>(512 << 6));
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
						(*buffer)[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((64 + LumaAt(index, x, y) * 3) << 6);
				AnalysisLumaSource s;
				s.data = reinterpret_cast<const uint8_t*>(buffer->data());
				s.dataBytes = buffer->size() * 2;
				s.width = W;
				s.height = H;
				s.rowBytes = static_cast<size_t>(W) * 2;
				s.chromaRowBytes = static_cast<size_t>(W) * 2;
				s.format = AnalysisLumaFormat::P010;
				s.backingOwner = buffer;
				return s;
			}
			// An 8-bit plane at the engine size (w x h): every other source sample of frame `index` (content for a long pair; the
			// engine compares the two planes it is given, so any faithful sampling of the pan will do).
			std::vector<uint8_t> Half(int index, int w, int h) const
			{
				std::vector<uint8_t> out(static_cast<size_t>(w) * h);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
						out[static_cast<size_t>(y) * w + x] = LumaAt(index, 2 * x, 2 * y);
				return out;
			}
			const int W, H, DX, DY;

		private:
			const int BW, BH;
			std::vector<uint8_t> base;
		};

		MotionAhead::FlowPtr WaitFlow(Producer& p, uint64_t from, uint64_t to)
		{
			MotionAhead::FlowPtr f;
			for (int k = 0; k < 1000 && !f; ++k)
			{
				f = p.Take(from, to);
				if (!f && !p.Running())
					break;
				if (!f)
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			return f;
		}

		bool SameFlow(const MotionAhead::Flow& a, const MotionAhead::Flow& b)
		{
			return a.halfW == b.halfW && a.halfH == b.halfH && a.gridW == b.gridW && a.gridH == b.gridH && a.forward == b.forward &&
				a.backward == b.backward && a.forwardCost == b.forwardCost && a.backwardCost == b.backwardCost;
		}

		// The LongPairTests texture (LongPairTests.cpp T(), the same law): B(q) = A(q - m), content moves by m from A to B.
		double T(double x, double y)
		{
			return 128.0 + 60.0 * std::sin(0.37 * x) + 50.0 * std::cos(0.29 * y + 0.11 * x) + 20.0 * std::sin(0.071 * x * y * 0.1 + x);
		}
		uint8_t U8(double v) { return static_cast<uint8_t>(std::min(255.0, std::max(0.0, std::floor(v + 0.5)))); }
		void ShiftFrames(int w, int h, double mx, double my, std::vector<uint8_t>& a, std::vector<uint8_t>& b)
		{
			a.resize(static_cast<size_t>(w) * h);
			b.resize(a.size());
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					a[static_cast<size_t>(y) * w + x] = U8(T(x, y));
					b[static_cast<size_t>(y) * w + x] = U8(T(x - mx, y - my));
				}
		}
	}

	TEST_CLASS(LongPairOneSessionTests)
	{
		using Gate = LongPairOneSession::Gate;
		using Trace = LongPairOneSession::Trace;
		using Producer = MotionAhead::Producer;
		using Sessions = NvOpticalFlow::Sessions;
		using SessionKind = NvOpticalFlow::SessionKind;

	public:
		// The ordering rule on the producer's worker: a long pair submitted while core pairs wait runs AFTER them (core > long), on the
		// producer's worker (it appears in the worker's own trace), counted in Stats::longPairs, its wait counted in longPairsDeferred;
		// its result is the NVOF path (hinted: a hint was supplied) with no fallback engaged, and no Hinted session was opened.
		// Fails on the base: the service runs the pair on its OWN thread (never in the producer's trace) and, with no adapter, takes the
		// visible seeded search ("SetAdapter was not called"); Producer::Stats has no long-pair counters, no executor binding, no seam.
		// Negative control: ALongPairOnAnIdleWorkerRunsAtOnceAndIsNotDeferred (no core pair waits -> longPairsDeferred stays 0).
		TEST_METHOD(ALongPairRunsOnTheProducerWorkerAfterTheCorePairsOfTheTick)
		{
			LongPairOneSession::SessionsResetGuard sessionsGuard;
			Trace trace;
			Gate gate;
			MotionValidity::State validity;
			auto producer = std::make_shared<Producer>();
			auto spy = std::make_shared<LongPairOneSession::HandOffSpy>(producer);
			VpLongPair::Service svc;   // default config: useNvof = true (the NVOF path is the producer's session)
			LongPairOneSession::LongPairTestStopGuard stopGuard{ producer.get(), &svc, &gate };
			Assert::IsTrue(producer->StartForTest(LongPairOneSession::Seam(trace, &gate, 1)));
			svc.SetEpochSource(&validity);
			svc.SetNvofExecutor(spy);
			AnalysisLumaSource luma;
			producer->Submit(1, 1, luma);
			Assert::IsTrue(gate.WaitUntilEntered(), L"the worker is busy on core job 1");
			const int w = 48, h = 32;
			const std::vector<uint8_t> a(static_cast<size_t>(w) * h, 100), b(a.size(), 110);
			const VpLongPair::HintField hint = LongPairOneSession::ConstHint(w, h, 1.0f, 0.0f);
			const uint64_t ticket = svc.SubmitLongPair(a.data(), b.data(), w, h, &hint);
			Assert::IsTrue(ticket > 0, L"the long pair was accepted");
			Assert::IsTrue(spy->WaitEntered(1), L"the service thread must hand off the long pair to the producer");
			producer->Submit(2, 1, luma);
			producer->Submit(3, 1, luma);
			gate.Open();
			VpLongPair::Result r;
			Assert::IsTrue(LongPairOneSession::WaitTake(svc, ticket, r), L"the long pair finished");
			Assert::IsTrue(LongPairOneSession::WaitOrder(trace, 4));
			const std::vector<long long> order = trace.Order();
			Assert::AreEqual(size_t(4), order.size(), L"three core jobs and one long pair, all on the producer's worker");
			Assert::AreEqual(1ll, order[0]);
			Assert::AreEqual(2ll, order[1], L"core first: job 2 ran before the waiting long pair");
			Assert::AreEqual(3ll, order[2], L"core first: job 3 ran before the waiting long pair");
			Assert::AreEqual(LongPairOneSession::kLongMark + 1, order[3], L"the long pair ran once no core job waited");
			const Producer::Stats stats = producer->GetStats();
			Assert::AreEqual(1ull, stats.longPairs, L"one long pair served by the producer");
			Assert::AreEqual(1ull, stats.longPairsDeferred, L"its wait behind the core pairs is counted once (once per long pair)");
			Assert::AreEqual(0ull, stats.longPairsDeclined, L"not declined");
			Assert::IsTrue(r.ok && r.ticket == ticket, L"a field");
			Assert::IsTrue(r.path == VpLongPair::Path::NvofHinted, L"the NVOF path with its hint (the producer's session), not the seeded search");
			Assert::IsFalse(svc.CurrentDecision().engaged, L"no fallback engaged");
			Assert::AreEqual(0ull, svc.GetStats().seeded, L"the seeded search did not run");
			Assert::AreEqual(0, Sessions::Peak(SessionKind::Hinted, 0), L"no second (hinted) session");
			svc.SetNvofExecutor(nullptr);
			producer->Stop();
		}

		// R8 replacement of LongPairFixTests::ARemovedDeviceIsReleasedReportedAndLatched (deleted with the long pair's own session): the
		// engine failure now lives in the producer. Three failed core jobs in a row stop the producer (HandleEngineFailureLocked), which
		// declines every WAITING long pair with its reason (FailLongPairsLocked); the service then takes the visible seeded search with
		// that reason, and nothing hangs (the service's blocking RunNvofLongPair returns). Forced through the CPU test engine: core jobs
		// 1-3 fail while the long pair waits behind them (core > long pair).
		// Old behaviour that fails it: a producer stop that left the waiting long pair in its queue would block the service thread for
		// ever (WaitTake times out); a decline without a reason would leave why.reason empty; a silent drop would release the decision.
		// Negative control (same sequence, the core jobs succeed): the pair runs on the session (NvofHinted), nothing declined.
		TEST_METHOD(AProducerEngineFailureDeclinesTheWaitingLongPairVisibly)
		{
			const int w = 48, h = 32;
			const std::vector<uint8_t> a(static_cast<size_t>(w) * h, 100), b(a.size(), 110);
			const VpLongPair::HintField hint = LongPairOneSession::ConstHint(w, h, 1.0f, 0.0f);
			for (int fail = 1; fail >= 0; --fail)
			{
				Trace trace;
				Gate gate;
				MotionValidity::State validity;
				auto producer = std::make_shared<Producer>();
				auto spy = std::make_shared<LongPairOneSession::HandOffSpy>(producer);
				VpLongPair::Service svc;
				LongPairOneSession::LongPairTestStopGuard stopGuard{ producer.get(), &svc, &gate };
				std::shared_ptr<Producer::TestEngine> seam = LongPairOneSession::Seam(trace, &gate, 1);
				const auto pass = seam->job;
				seam->job = [pass, fail](uint64_t sequence, uint64_t generation) {
					const bool ran = pass(sequence, generation);
					return ran && !(fail && sequence <= 3);   // fail: core jobs 1-3 fail (the third in a row stops the producer)
				};
				Assert::IsTrue(producer->StartForTest(seam));
				svc.SetEpochSource(&validity);
				svc.SetNvofExecutor(spy);
				AnalysisLumaSource luma;
				producer->Submit(1, 1, luma);
				Assert::IsTrue(gate.WaitUntilEntered(), L"the worker is busy on core job 1");
				const uint64_t ticket = svc.SubmitLongPair(a.data(), b.data(), w, h, &hint);
				Assert::IsTrue(ticket > 0);
				Assert::IsTrue(spy->WaitEntered(1), L"the service thread must hand off the long pair to the producer");
				producer->Submit(2, 1, luma);
				producer->Submit(3, 1, luma);
				gate.Open();
				VpLongPair::Result r;
				Assert::IsTrue(LongPairOneSession::WaitTake(svc, ticket, r), L"the service is answered (it never hangs on a stopped producer)");
				const Producer::Stats stats = producer->GetStats();
				if (fail)
				{
					Assert::IsTrue(r.ok && r.path == VpLongPair::Path::SeededSearch, L"declined: the visible seeded search still gives a field");
					Assert::IsFalse(r.why.reason.empty(), L"the decline names its reason");
					Assert::IsTrue(r.why.reason.find("three failed jobs in a row") != std::string::npos,
						(L"the reason is the producer's stop: " + LongPairOneSession::Wide(r.why.reason)).c_str());
					Assert::IsTrue(svc.CurrentDecision().engaged, L"the fallback is visible");
					Assert::IsTrue(svc.StatusLine().find(r.why.reason) != std::string::npos, L"and the status line carries the reason");
					Assert::AreEqual(1ull, stats.longPairsDeclined, L"the waiting long pair was declined once");
					Assert::AreEqual(0ull, stats.longPairs, L"and never ran");
					const std::vector<long long> order = trace.Order();
					Assert::IsTrue(std::find(order.begin(), order.end(), LongPairOneSession::kLongMark + 1) == order.end(),
						L"the long pair never reached the session after the stop");
					// The latch the deleted test pinned: a long pair submitted AFTER the stop (the producer is recovering, not running) is
					// declined at once, visibly, with its own reason, and never runs.
					// Old behaviour that fails it: a stopped producer that queued it would hang the service (WaitTake times out) or run it.
					const VpLongPair::HintField later = LongPairOneSession::ConstHint(w, h, 2.0f, 0.0f);
					const uint64_t second = svc.SubmitLongPair(a.data(), b.data(), w, h, &later);
					Assert::IsTrue(second > 0);
					VpLongPair::Result r2;
					Assert::IsTrue(LongPairOneSession::WaitTake(svc, second, r2), L"the pair after the stop is answered (no hang)");
					Assert::IsTrue(r2.ok && r2.path == VpLongPair::Path::SeededSearch, L"declined after the stop: the visible seeded search");
					Assert::IsFalse(r2.why.reason.empty(), L"the decline after the stop names its reason");
					Assert::IsTrue(svc.CurrentDecision().engaged, L"still visible");
					Assert::IsTrue(svc.StatusLine().find(r2.why.reason) != std::string::npos, L"the status line carries that reason");
					Assert::AreEqual(2ull, producer->GetStats().longPairsDeclined, L"both long pairs declined");
					Assert::AreEqual(0ull, producer->GetStats().longPairs, L"neither ran");
					const std::vector<long long> after = trace.Order();
					Assert::IsTrue(std::find(after.begin(), after.end(), LongPairOneSession::kLongMark + 2) == after.end(),
						L"the pair after the stop never reached the session");
				}
				else
				{
					Assert::IsTrue(r.ok && r.path == VpLongPair::Path::NvofHinted, L"negative control: the pair runs on the session");
					Assert::IsFalse(svc.CurrentDecision().engaged);
					Assert::AreEqual(0ull, stats.longPairsDeclined);
					Assert::AreEqual(1ull, stats.longPairs);
				}
				svc.SetNvofExecutor(nullptr);
				producer->Stop();
			}
		}

		// Negative control of the deferral count: on an idle worker the long pair runs at once (it never waited behind a core pair).
		// Fails on the base for the reasons above (no counters / no binding); the deferral count must NOT count a pair that did not wait
		// (a counter that counted every long pair would fail here).
		TEST_METHOD(ALongPairOnAnIdleWorkerRunsAtOnceAndIsNotDeferred)
		{
			Trace trace;
			MotionValidity::State validity;
			auto producer = std::make_shared<Producer>();
			VpLongPair::Service svc;
			LongPairOneSession::LongPairTestStopGuard stopGuard{ producer.get(), &svc, nullptr };
			Assert::IsTrue(producer->StartForTest(LongPairOneSession::Seam(trace)));
			svc.SetEpochSource(&validity);
			svc.SetNvofExecutor(producer);
			const int w = 48, h = 32;
			const std::vector<uint8_t> a(static_cast<size_t>(w) * h, 100), b(a.size(), 110);
			const uint64_t ticket = svc.SubmitLongPair(a.data(), b.data(), w, h, nullptr);
			Assert::IsTrue(ticket > 0);
			VpLongPair::Result r;
			Assert::IsTrue(LongPairOneSession::WaitTake(svc, ticket, r));
			Assert::IsTrue(r.ok && r.path == VpLongPair::Path::NvofUnhinted, L"no hint: the same session, unhinted (not a fallback)");
			const std::vector<long long> order = trace.Order();
			Assert::AreEqual(size_t(1), order.size());
			Assert::AreEqual(LongPairOneSession::kLongMark, order[0], L"the unhinted long pair ran on the producer's worker");
			const Producer::Stats stats = producer->GetStats();
			Assert::AreEqual(1ull, stats.longPairs);
			Assert::AreEqual(0ull, stats.longPairsDeferred, L"nothing waited ahead of it: not deferred");
			svc.SetNvofExecutor(nullptr);
			producer->Stop();
		}

		// core > on-demand > long pair (ProducerJobs.h, register 115 #57): a long pair waiting with a core job and a request runs last.
		// Fails on the base: the long pair never enters the producer's queue (its own thread and session).
		// Negative control: the same queue without the long pair runs 1, 2, -11 (the request after the core job, the existing rule).
		TEST_METHOD(ALongPairWaitsBehindACorePairAndARequest)
		{
			Trace trace;
			Gate gate;
			MotionValidity::State validity;
			auto producer = std::make_shared<Producer>();
			auto spy = std::make_shared<LongPairOneSession::HandOffSpy>(producer);
			VpLongPair::Service svc;
			LongPairOneSession::LongPairTestStopGuard stopGuard{ producer.get(), &svc, &gate };
			Assert::IsTrue(producer->StartForTest(LongPairOneSession::Seam(trace, &gate, 1)));
			svc.SetEpochSource(&validity);
			svc.SetNvofExecutor(spy);
			AnalysisLumaSource luma;
			producer->Submit(1, 1, luma);
			Assert::IsTrue(gate.WaitUntilEntered());
			const int w = 48, h = 32;
			const std::vector<uint8_t> a(static_cast<size_t>(w) * h, 100), b(a.size(), 110);
			const VpLongPair::HintField hint = LongPairOneSession::ConstHint(w, h, 1.0f, 0.0f);
			const uint64_t ticket = svc.SubmitLongPair(a.data(), b.data(), w, h, &hint);   // submitted FIRST of the three waiting
			Assert::IsTrue(ticket > 0);
			Assert::IsTrue(spy->WaitEntered(1), L"the service thread must hand off the long pair to the producer");
			VpMotion::OnDemand::PairRequest rq;
			rq.from = 10;
			rq.to = 11;
			rq.generation = 1;
			rq.budgetMs = 5000.0;
			VpMotion::OnDemand::PairFuture f = producer->Request(rq);
			producer->Submit(2, 1, luma);
			gate.Open();
			Assert::IsTrue(f.WaitFor(5000.0), L"the request was answered");
			VpLongPair::Result r;
			Assert::IsTrue(LongPairOneSession::WaitTake(svc, ticket, r));
			Assert::IsTrue(LongPairOneSession::WaitOrder(trace, 4));
			const std::vector<long long> order = trace.Order();
			Assert::AreEqual(size_t(4), order.size());
			Assert::AreEqual(1ll, order[0]);
			Assert::AreEqual(2ll, order[1], L"the core job first");
			Assert::AreEqual(-11ll, order[2], L"then the request");
			Assert::AreEqual(LongPairOneSession::kLongMark + 1, order[3], L"the long pair last, although it was submitted first");
			Assert::AreEqual(1ull, producer->GetStats().longPairsDeferred, L"its wait is counted once");
			svc.SetNvofExecutor(nullptr);
			producer->Stop();
		}

		// "A long pair never delays a core pair's deadline" beyond the one long pair already running: a core job that arrives while a long
		// pair runs goes before the NEXT long pair. Fails on the base: the long pairs are never on the producer's worker.
		// Negative control: the first long pair (id 1) runs at once on the idle worker (it is not held behind anything).
		TEST_METHOD(ACorePairArrivingWhileALongPairRunsGoesBeforeTheNextLongPair)
		{
			Trace trace;
			Gate longGate;
			MotionValidity::State validity;
			auto producer = std::make_shared<Producer>();
			VpLongPair::Service svc;
			LongPairOneSession::LongPairTestStopGuard stopGuard{ producer.get(), &svc, &longGate };
			Assert::IsTrue(producer->StartForTest(LongPairOneSession::Seam(trace, nullptr, 0, &longGate)));
			svc.SetEpochSource(&validity);
			svc.SetNvofExecutor(producer);
			const int w = 48, h = 32;
			const std::vector<uint8_t> a(static_cast<size_t>(w) * h, 100), b(a.size(), 110);
			const VpLongPair::HintField first = LongPairOneSession::ConstHint(w, h, 1.0f, 0.0f);
			const VpLongPair::HintField second = LongPairOneSession::ConstHint(w, h, 2.0f, 0.0f);
			const uint64_t t1 = svc.SubmitLongPair(a.data(), b.data(), w, h, &first);
			Assert::IsTrue(t1 > 0);
			Assert::IsTrue(longGate.WaitUntilEntered(), L"long pair 1 runs on the idle worker");
			const uint64_t t2 = svc.SubmitLongPair(a.data(), b.data(), w, h, &second);
			Assert::IsTrue(t2 > 0);
			AnalysisLumaSource luma;
			producer->Submit(5, 1, luma);   // a core job arrives synchronously into the producer's queue while long pair 1 runs
			longGate.Open();
			VpLongPair::Result r;
			Assert::IsTrue(LongPairOneSession::WaitTake(svc, t1, r) && r.ok);
			Assert::IsTrue(LongPairOneSession::WaitTake(svc, t2, r) && r.ok);
			Assert::IsTrue(LongPairOneSession::WaitOrder(trace, 3));
			const std::vector<long long> order = trace.Order();
			Assert::AreEqual(size_t(3), order.size());
			Assert::AreEqual(LongPairOneSession::kLongMark + 1, order[0]);
			Assert::AreEqual(5ll, order[1], L"the core job that arrived goes before the next long pair");
			Assert::AreEqual(LongPairOneSession::kLongMark + 2, order[2]);
			Assert::AreEqual(2ull, producer->GetStats().longPairs);
			svc.SetNvofExecutor(nullptr);
			producer->Stop();
		}

		// Spec item 3 (integrator ruling: the driver offers no restore, so the chain is RESET): a long pair executed between two core
		// pairs breaks the core pairs' temporal-hint chain, the next core pair runs UNHINTED (never with the polluted engine state) and
		// the reset is COUNTED once in longPairChainResets and RequestStats::hintsLost. Never a silent loss.
		// Fails on the base: the long pair never runs on the producer (no executor / seam); with a blue that resets the chain without
		// counting it, or keeps (2,3) "continuous" after the long pair, the assertions fail.
		// Negative control (same producer rules, no long pair): pair (2,3) is hinted and nothing is counted.
		TEST_METHOD(TheCorePairHintChainSurvivesALongPairOrItsResetIsCounted)
		{
			const int w = 48, h = 32;
			const std::vector<uint8_t> a(static_cast<size_t>(w) * h, 100), b(a.size(), 110);
			for (int withLongPair = 0; withLongPair <= 1; ++withLongPair)
			{
				Trace trace;
				MotionValidity::State validity;
				auto producer = std::make_shared<Producer>();
				VpLongPair::Service svc;
				LongPairOneSession::LongPairTestStopGuard stopGuard{ producer.get(), &svc, nullptr };
				Assert::IsTrue(producer->StartForTest(LongPairOneSession::Seam(trace)));
				producer->SetTemporalHints(Producer::HintConsumer::Other, true);   // the everyday setting (default ON), explicit here
				svc.SetEpochSource(&validity);
				svc.SetNvofExecutor(producer);
				AnalysisLumaSource luma;
				producer->Submit(1, 1, luma);
				producer->Submit(2, 1, luma);
				producer->Submit(3, 1, luma);
				Assert::IsTrue(LongPairOneSession::WaitOrder(trace, 3), L"core pairs (1,2) and (2,3) ran");
				if (withLongPair)
				{
					const uint64_t t = svc.SubmitLongPair(a.data(), b.data(), w, h, nullptr);
					VpLongPair::Result r;
					Assert::IsTrue(t > 0 && LongPairOneSession::WaitTake(svc, t, r) && r.ok, L"the long pair ran between the core pairs");
				}
				producer->Submit(4, 1, luma);
				Assert::IsTrue(LongPairOneSession::WaitOrder(trace, withLongPair ? 5u : 4u), L"core pair (3,4) ran");
				bool c2 = false, c3 = false, c4 = false;
				Assert::IsTrue(trace.ContinuityOf(2, c2) && trace.ContinuityOf(3, c3) && trace.ContinuityOf(4, c4),
					L"the worker reported all three hint decisions");
				Assert::IsFalse(c2, L"first pair (1,2) on a fresh session runs unhinted");
				Assert::IsTrue(c3, L"(2,3) before the long pair was hinted (the chain was real)");
				const unsigned long long lost = producer->GetRequestStats().hintsLost;
				if (!withLongPair)
				{
					Assert::IsTrue(c4, L"negative control: (3,4) follows (2,3) on the chain and is hinted");
					Assert::AreEqual(0ull, lost, L"negative control: nothing lost");
				}
				else
				{
					Assert::AreEqual(1ull, producer->GetStats().longPairs);
					Assert::IsFalse(c4, L"after a long pair the next core pair (3,4) runs unhinted (the chain cannot be restored)");
					Assert::AreEqual(1ull, lost, L"the lost hint is counted once (RequestStats::hintsLost)");
					Assert::AreEqual(1ull, producer->GetStats().longPairChainResets, L"the reset is counted once (longPairChainResets)");
				}
				svc.SetNvofExecutor(nullptr);
				producer->Stop();
			}
		}

		// The engine's long-pair route goes to the service bound to its producer: VectorEngine::SubmitLongPairPlanes with a running producer
		// published answers bad arguments (null planes) Rejected, ticket 0 - the service is there. The pl_tex IVectorEngine::SubmitLongPair
		// stays Unavailable (no caller until TD wiring; integrator ruling).
		// Fails on the base: SubmitLongPairPlanes does not exist (the only route is the pl_tex default, Unavailable whatever is published).
		// Negative control: no producer published -> Unavailable, ticket 0.
		TEST_METHOD(VectorEngineSubmitLongPairPlanesRoutesToTheProducersService)
		{
			Trace trace;
			VpMotion::VectorEngine engine;
			engine.motionEngineStatus.state = VectorDemand::MotionEngineState::On;
			uint64_t ticket = 77;
			Assert::IsTrue(engine.SubmitLongPairPlanes(nullptr, nullptr, 48, 32, nullptr, ticket) == VpMotion::LongPairResult::Unavailable,
				L"negative control: no producer, no service");
			Assert::AreEqual<uint64_t>(0, ticket);
			auto producer = std::make_shared<Producer>();
			LongPairOneSession::LongPairTestStopGuard stopGuard{ producer.get(), nullptr, nullptr };
			Assert::IsTrue(producer->StartForTest(LongPairOneSession::Seam(trace)));
			engine.PublishProducer(producer);
			ticket = 77;
			Assert::IsTrue(engine.SubmitLongPairPlanes(nullptr, nullptr, 48, 32, nullptr, ticket) == VpMotion::LongPairResult::Rejected,
				L"the producer's service answers: null planes are bad arguments (Rejected), the service is there");
			Assert::AreEqual<uint64_t>(0, ticket, L"no ticket for a rejected pair");
			VpMotion::HintField tex;
			ticket = 77;
			Assert::IsTrue(engine.SubmitLongPair(nullptr, nullptr, &tex, 3, 9, ticket) == VpMotion::LongPairResult::Unavailable,
				L"the pl_tex reservation stays Unavailable (no caller until TD wiring)");
			engine.PublishProducer(nullptr);
			producer->Stop();
		}

		// Adapted from LongPairFixTests::WithoutSetAdapterTheNvofSessionRefusesVisibly (the service has no adapter or session of its own
		// any more): a service bound to no producer opens NO session and takes the visible seeded search, with a reason. A guard (it
		// passes on the base too: there the reason was "SetAdapter was not called"); the CFA-4 point is that it never opens a Hinted
		// session. Negative control: the decision is engaged only on this path (released on the NVOF paths, LongPairTests).
		TEST_METHOD(AnUnboundServiceOpensNoSessionAndTakesTheVisibleSeededSearch)
		{
			LongPairOneSession::SessionsResetGuard sessionsGuard;
			const int w = 48, h = 32;
			std::vector<uint8_t> a, b;
			LongPairOneSession::ShiftFrames(w, h, 2.0, 1.0, a, b);
			VpLongPair::Service svc;   // useNvof = true, no producer bound
			const VpLongPair::HintField hint = LongPairOneSession::ConstHint(w, h, 2.0f, 1.0f);
			const VpLongPair::Result r = svc.RunNow(a.data(), b.data(), w, h, &hint);
			Assert::IsTrue(r.ok && r.path == VpLongPair::Path::SeededSearch, L"the seeded search still gives a field");
			Assert::IsFalse(r.why.reason.empty(), L"the reason the NVOF path did not run is named");
			Assert::IsTrue(svc.CurrentDecision().engaged, L"visible, never silent");
			Assert::IsTrue(svc.StatusLine().find("seeded search") != std::string::npos);
			Assert::AreEqual(0, Sessions::Peak(SessionKind::Hinted, 0), L"no session of its own");
			Assert::AreEqual(0, Sessions::Peak(SessionKind::Engine, 0), L"and no Engine either");
		}

		// HARDWARE: core-pair P2 bit-identical with long pairs interleaved vs none (same clip, same seeds), and exactly one Engine
		// session (at most one Camera, zero Hinted) throughout.
		// Derived bar: a core pair is a deterministic engine execution of (its two frames, its temporal-hint state); with the same frames
		// and the same hint state it is byte-equal (RequestFlowsMatchTheLookAheadFlowsOnTheOneSession proves byte-equality across
		// producers). The only pairs allowed to differ are those that LOST their temporal hint to an interleaved long pair, and each such
		// pair is one fewer Stats::hintedPairs: differing pairs <= hintedPairs(none) - hintedPairs(interleaved). A blue that runs the
		// long pair and then lets the next core pair use the polluted engine hint state while still counting it hinted fails here.
		// Fails on the base: the long pair ran on a SECOND session (Peak(Hinted) == 1) and no producer counted it (longPairs).
		// Negative control: the run without long pairs has longPairs == 0 and the same Engine-only session count.
		BEGIN_TEST_METHOD_ATTRIBUTE(CorePairsAreBitIdenticalWithLongPairsInterleavedOnTheOneSession)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CorePairsAreBitIdenticalWithLongPairsInterleavedOnTheOneSession)
		{
			const char* test = "CorePairsAreBitIdenticalWithLongPairsInterleavedOnTheOneSession";
			CComPtr<ID3D11Device> device;
			if (!LongPairOneSession::NvidiaDeviceOrSkip(test, device))
				return;
			const uint64_t gpu = Sessions::AdapterKey(device);
			const LongPairOneSession::Pan pan(1280, 720, 6, 2, 4242u);
			const int frames = 10;
			struct Run
			{
				std::vector<MotionAhead::FlowPtr> pairs;
				Producer::Stats stats;
				int enginePeak = 0, hintedPeak = 0, cameraPeak = 0;
				unsigned long long violations = 0;
				int longPairs = 0;
			};
			// False = skipped (the optical-flow engine is missing); any other failure asserts.
			auto run = [&](bool interleave, Run& out) -> bool {
				LongPairOneSession::SessionsResetGuard sessionsGuard;
				LongPairOneSession::VramUsersResetGuard vramGuard;
				auto producer = std::make_shared<Producer>();
				MotionValidity::State validity;
				VpLongPair::Service svc;
				LongPairOneSession::LongPairTestStopGuard stopGuard{ producer.get(), &svc, nullptr };
				svc.SetEpochSource(&validity);
				svc.SetNvofExecutor(producer);
				if (!producer->Start(device, NvOpticalFlow::Preset::Medium))
				{
					const std::string err = producer->Error();
					if (EngineMissingOrFail(test, err))
						return false;
				}
				out.pairs.assign(static_cast<size_t>(frames) + 1, nullptr);
				producer->Submit(1, 1, pan.Frame(1));
				for (int s = 2; s <= frames; ++s)
				{
					producer->Submit(static_cast<uint64_t>(s), 1, pan.Frame(s));
					const MotionAhead::FlowPtr f = LongPairOneSession::WaitFlow(*producer, static_cast<uint64_t>(s - 1), static_cast<uint64_t>(s));
					if (!f)
					{
						const std::string err = producer->Error();
						producer->Stop();
						if (EngineMissingOrFail(test, "core pair " + std::to_string(s - 1) + "-" + std::to_string(s) + " not made: " + err))
							return false;
					}
					out.pairs[static_cast<size_t>(s - 1)] = f;
					Assert::AreEqual(1, Sessions::Open(SessionKind::Engine, gpu), L"one Engine session while core pairs run");
					if (!interleave)
						continue;
					// A long pair (frame 1 -> frame s, the pan's true shift as the hint, in half-luma px) between two core pairs.
					const std::vector<uint8_t> la = pan.Half(1, f->halfW, f->halfH), lb = pan.Half(s, f->halfW, f->halfH);
					const VpLongPair::HintField hint = LongPairOneSession::ConstHint(f->halfW, f->halfH,
						static_cast<float>(pan.DX * (s - 1)) / 2.0f, static_cast<float>(pan.DY * (s - 1)) / 2.0f);
					const uint64_t ticket = svc.SubmitLongPair(la.data(), lb.data(), f->halfW, f->halfH, &hint);
					Assert::IsTrue(ticket > 0, L"the long pair was accepted");
					VpLongPair::Result r;
					Assert::IsTrue(LongPairOneSession::WaitTake(svc, ticket, r), L"the long pair finished");
					Assert::IsTrue(r.ok && r.path == VpLongPair::Path::NvofHinted,
						(L"the long pair ran on the producer's session with its hint: " + LongPairOneSession::Wide(svc.StatusLine())).c_str());
					++out.longPairs;
					Assert::AreEqual(1, Sessions::Open(SessionKind::Engine, gpu), L"still one Engine session after a long pair");
					Assert::AreEqual(0, Sessions::Open(SessionKind::Hinted, gpu), L"no Hinted session for the long pair");
				}
				out.stats = producer->GetStats();
				Assert::AreEqual(0ull, out.stats.longPairsDeclined, L"no long pair was declined");
				Assert::IsTrue(out.stats.longPairReopens <= (interleave ? 1ull : 0ull), L"the session reopens with hints at most once");
				out.enginePeak = Sessions::Peak(SessionKind::Engine, gpu);
				out.hintedPeak = Sessions::Peak(SessionKind::Hinted, gpu);
				out.cameraPeak = Sessions::Peak(SessionKind::Camera, gpu);
				out.violations = Sessions::Violations();
				svc.SetNvofExecutor(nullptr);
				producer->Stop();
				return true;
			};
			Run none, interleaved;
			if (!run(false, none) || !run(true, interleaved))
				return;
			int differ = 0;
			for (int s = 1; s < frames; ++s)
			{
				const size_t i = static_cast<size_t>(s);
				Assert::IsTrue(none.pairs[i] != nullptr && interleaved.pairs[i] != nullptr, L"every core pair was made in both runs");
				if (!LongPairOneSession::SameFlow(*none.pairs[i], *interleaved.pairs[i]))
					++differ;
			}
			const long long lostHints = static_cast<long long>(none.stats.hintedPairs) - static_cast<long long>(interleaved.stats.hintedPairs);
			char line[300];
			sprintf_s(line, "CFA4_INTERLEAVE pairs=%d differ=%d hinted none=%llu interleaved=%llu longPairs=%llu deferred=%llu peaks E=%d H=%d C=%d\n",
				frames - 1, differ, none.stats.hintedPairs, interleaved.stats.hintedPairs, interleaved.stats.longPairs,
				interleaved.stats.longPairsDeferred, interleaved.enginePeak, interleaved.hintedPeak, interleaved.cameraPeak);
			Logger::WriteMessage(line);
			Assert::IsTrue(none.stats.hintedPairs > 0, L"negative control: the reference run's core pairs are hinted (the chain is real)");
			Assert::IsTrue(lostHints >= 0, L"interleaving never ADDS hinted pairs");
			Assert::IsTrue(differ <= lostHints, L"a core pair differs only when it lost its temporal hint to a long pair (counted)");
			Assert::AreEqual(0ull, none.stats.longPairs, L"negative control: no long pair, none counted");
			Assert::AreEqual(static_cast<unsigned long long>(interleaved.longPairs), interleaved.stats.longPairs,
				L"every long pair was served by the producer");
			for (const Run* r : { &none, &interleaved })
			{
				Assert::AreEqual(1, r->enginePeak, L"exactly one Engine session throughout");
				Assert::AreEqual(0, r->hintedPeak, L"no Hinted (second) session ever opened");
				Assert::IsTrue(r->cameraPeak <= 1, L"at most one Camera session");
				Assert::AreEqual(0ull, r->violations, L"no second session violation");
			}
		}

		// HARDWARE: the hinted long pair on the ONE session finds the LongPairTests shift (10, -7 half px, beyond the seeded search's +-6)
		// and the session count stays Engine 1 / Hinted 0.
		// Derived bar: B is A shifted by an integer (10, -7), so every interior cell has one exact match; the texture's dominant x term
		// (0.37 rad/px) repeats every 2 pi / 0.37 = 17 half px, so the nearest alias is >= 15 px from the truth and a +-1 half-px tolerance
		// separates truth from alias; 90 % of the interior cells is the CPU test's coverage bar for the same frames
		// (LongPairTests::SeededSearchFindsAShiftBeyondTheRangeOnlyWithTheHint). Interior = 4 cells (16 half px > |shift|) from each edge.
		// The unhinted pair on the same session is run and LOGGED, not asserted: "unhinted does not find it" is a property of the +-6
		// seeded search (asserted on the CPU), not of the NVIDIA engine, whose own search range is far wider (asserting it would test the
		// driver, not VP). Fails on the base: the hinted pair ran on a second (Hinted) session, Peak(Hinted) == 1, and the producer
		// counted no long pair. Negative control: the unhinted pair reports Path::NvofUnhinted (the hint really selects the path).
		BEGIN_TEST_METHOD_ATTRIBUTE(AHintedLongPairOnTheOneSessionFindsTheShiftBeyondTheSearchRange)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AHintedLongPairOnTheOneSessionFindsTheShiftBeyondTheSearchRange)
		{
			const char* test = "AHintedLongPairOnTheOneSessionFindsTheShiftBeyondTheSearchRange";
			CComPtr<ID3D11Device> device;
			if (!LongPairOneSession::NvidiaDeviceOrSkip(test, device))
				return;
			const uint64_t gpu = Sessions::AdapterKey(device);
			LongPairOneSession::SessionsResetGuard sessionsGuard;
			LongPairOneSession::VramUsersResetGuard vramGuard;
			const LongPairOneSession::Pan pan(1280, 720, 6, 2, 1717u);
			auto producer = std::make_shared<Producer>();
			MotionValidity::State validity;
			VpLongPair::Service svc;
			LongPairOneSession::LongPairTestStopGuard stopGuard{ producer.get(), &svc, nullptr };
			svc.SetEpochSource(&validity);
			svc.SetNvofExecutor(producer);
			if (!producer->Start(device, NvOpticalFlow::Preset::Slow) && EngineMissingOrFail(test, producer->Error()))
				return;
			producer->Submit(1, 1, pan.Frame(1));
			producer->Submit(2, 1, pan.Frame(2));
			const MotionAhead::FlowPtr f = LongPairOneSession::WaitFlow(*producer, 1, 2);
			if (!f)
			{
				const std::string err = producer->Error();
				producer->Stop();
				if (EngineMissingOrFail(test, "no core pair: " + err))
					return;
			}
			const int w = f->halfW, h = f->halfH;   // the session's size (a long pair is a pair of the same stream)
			// Non-periodic 3x3-smoothed broadband texture shifted by (+10, -7) half-px: periodic sinusoid T(x,y) aliases near
			// Nyquist on coarse NVOF pyramid levels, whereas broadband texture gives every interior cell a unique match.
			std::vector<uint8_t> a(static_cast<size_t>(w) * h), b(static_cast<size_t>(w) * h);
			{
				const int pad = 24, bw = w + 2 * pad, bh = h + 2 * pad;
				std::vector<uint8_t> raw(static_cast<size_t>(bw) * bh, 0u);
				uint32_t s = 0x51A7BEEFu;
				for (uint8_t& v : raw) { s = s * 1664525u + 1013904223u; v = static_cast<uint8_t>(32u + ((s >> 24) * 192u) / 256u); }
				auto sampleSmooth = [&](int x, int y) -> uint8_t {
					int sum = 0;
					for (int dy = -1; dy <= 1; ++dy)
						for (int dx = -1; dx <= 1; ++dx)
						{
							const int sx = (std::max)(0, (std::min)(bw - 1, x + dx));
							const int sy = (std::max)(0, (std::min)(bh - 1, y + dy));
							sum += raw[static_cast<size_t>(sy) * bw + sx];
						}
					return static_cast<uint8_t>(sum / 9);
				};
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						a[static_cast<size_t>(y) * w + x] = sampleSmooth(x + pad, y + pad);
						b[static_cast<size_t>(y) * w + x] = sampleSmooth(x + pad - 10, y + pad + 7);
					}
			}
			const VpLongPair::HintField hint = LongPairOneSession::ConstHint(w, h, 10.0f, -7.0f);
			const uint64_t hinted = svc.SubmitLongPair(a.data(), b.data(), w, h, &hint);
			VpLongPair::Result rh;
			Assert::IsTrue(hinted > 0 && LongPairOneSession::WaitTake(svc, hinted, rh), L"the hinted long pair finished");
			const uint64_t plain = svc.SubmitLongPair(a.data(), b.data(), w, h, nullptr);
			VpLongPair::Result ru;
			Assert::IsTrue(plain > 0 && LongPairOneSession::WaitTake(svc, plain, ru), L"the unhinted long pair finished");
			Assert::IsTrue(rh.ok && rh.path == VpLongPair::Path::NvofHinted,
				(L"hinted pair on the session: " + LongPairOneSession::Wide(svc.StatusLine())).c_str());
			Assert::IsTrue(ru.ok && ru.path == VpLongPair::Path::NvofUnhinted, L"negative control: the unhinted pair is NvofUnhinted");
			auto good = [](const VpLongPair::Field& field, int& n) {
				int g = 0;
				n = 0;
				for (int cy = 4; cy < field.gridH - 4; ++cy)
					for (int cx = 4; cx < field.gridW - 4; ++cx)
					{
						const size_t i = static_cast<size_t>(cy) * field.gridW + cx;
						++n;
						if (std::fabs(VpLongPair::FromS105(field.forward[i * 2]) - 10.0f) <= 1.0f &&
							std::fabs(VpLongPair::FromS105(field.forward[i * 2 + 1]) + 7.0f) <= 1.0f)
							++g;
					}
				return g;
			};
			const Producer::Stats stats = producer->GetStats();
			auto medianVec = [](const VpLongPair::Field& field, float& medX, float& medY) {
				std::vector<float> vx, vy;
				for (int cy = 4; cy < field.gridH - 4; ++cy)
					for (int cx = 4; cx < field.gridW - 4; ++cx)
					{
						const size_t i = static_cast<size_t>(cy) * field.gridW + cx;
						vx.push_back(VpLongPair::FromS105(field.forward[i * 2]));
						vy.push_back(VpLongPair::FromS105(field.forward[i * 2 + 1]));
					}
				if (vx.empty()) { medX = medY = 0.0f; return; }
				std::sort(vx.begin(), vx.end());
				std::sort(vy.begin(), vy.end());
				medX = vx[vx.size() / 2];
				medY = vy[vy.size() / 2];
			};
			int n = 0, nu = 0;
			const int gh = good(rh.field, n), gu = good(ru.field, nu);
			float medHx = 0.0f, medHy = 0.0f, medUx = 0.0f, medUy = 0.0f;
			medianVec(rh.field, medHx, medHy);
			medianVec(ru.field, medUx, medUy);
			char line[320];
			sprintf_s(line, "CFA4_LONGSHIFT_BROADBAND %dx%d interior=%d hinted_good=%d med=(%.2f,%.2f) unhinted_good=%d med=(%.2f,%.2f)\n",
				w, h, n, gh, medHx, medHy, gu, medUx, medUy);
			Logger::WriteMessage(line);
			Assert::IsTrue(n > 0, L"interior cells exist at the session size");
			Assert::IsTrue(gh >= n * 9 / 10, L"the hinted long pair recovers the (10, -7) shift");
			Assert::AreEqual(2ull, stats.longPairs, L"both long pairs were served by the producer");
			Assert::AreEqual(0ull, stats.longPairsDeclined, L"none declined (same size as the session)");
			Assert::AreEqual(1ull, stats.longPairReopens, L"the session reopened once with external hints for the first hinted long pair");
			Assert::AreEqual(1, Sessions::Peak(SessionKind::Engine, gpu), L"one Engine session");
			Assert::AreEqual(0, Sessions::Peak(SessionKind::Hinted, gpu), L"no Hinted session");
			Assert::AreEqual(0ull, Sessions::Violations());
			svc.SetNvofExecutor(nullptr);
			producer->Stop();
		}

	private:
		// True = skip (the optical-flow engine or its library is missing: the only allowed skip); otherwise the test FAILS here.
		static bool EngineMissingOrFail(const char* test, const std::string& error)
		{
			if (LongPairOneSession::EngineMissing(error))
				return !HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, test, false, "optical flow engine missing: " + error);
			Assert::Fail((L"optical-flow failure that is not a missing engine: " + LongPairOneSession::Wide(error)).c_str());
			return false;
		}

		// GAP-14 (Batch 3): Real VectorEngine detach paths — PlanProducer(Action::Stop -> DetachLongPairExecutor()),
		// ReleaseProducerFor(&hostTag), and ~VectorEngine() — drop longPairService_'s shared_ptr<Producer> reference
		// back to use_count() == 1 and cause subsequent SubmitLongPairPlanes calls to return Unavailable.
		TEST_METHOD(PlanProducerStopReleaseProducerForAndDestructorDetachLongPairExecutorRef)
		{
			LongPairOneSession::SessionsResetGuard sessionsGuard;
			const int w = 48, h = 32;
			const std::vector<uint8_t> a(static_cast<size_t>(w) * h, 90), b(a.size(), 100);
			const VpLongPair::HintField hint = LongPairOneSession::ConstHint(w, h, 1.0f, 0.0f);

			auto bindAndRunOne = [&](VpMotion::VectorEngine& engine, std::shared_ptr<Producer>& producer, Trace& trace) {
				Assert::IsTrue(producer->StartForTest(LongPairOneSession::Seam(trace)));
				engine.PublishProducer(producer);
				uint64_t ticket = 0;
				Assert::IsTrue(engine.SubmitLongPairPlanes(a.data(), b.data(), w, h, &hint, ticket) == VpMotion::LongPairResult::Accepted,
					L"SubmitLongPairPlanes binds producer into longPairService_");
				Assert::IsTrue(ticket > 0);
				VpLongPair::Result r;
				bool taken = false;
				for (int i = 0; i < 500 && !taken; ++i)
				{
					taken = engine.TakeLongPair(ticket, r);
					if (!taken) std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				Assert::IsTrue(taken && r.ok && r.path == VpLongPair::Path::NvofHinted);
				// Both engine.motionProducer AND longPairService_'s executor now retain producer (use_count >= 3 incl. local).
				Assert::IsTrue(producer.use_count() >= 3L, L"precondition: engine + longPairService_ both retain producer");
			};

			// 1. PlanProducer(Action::Stop) invokes DetachLongPairExecutor() + PublishProducer(nullptr), dropping use_count to 1.
			{
				Trace trace;
				auto producer = std::make_shared<Producer>();
				VpMotion::VectorEngine engine;
				struct StopGuard { Producer& p; ~StopGuard() { p.Stop(); } } guard{ *producer };
				bindAndRunOne(engine, producer, trace);

				const std::atomic<bool> lowLatency{ false };
				const std::atomic<size_t> queued{ 0u };
				VpMotion::VectorEngine::ProducerInputs offInputs;   // opticalFlow = false -> Action::Stop
				offInputs.lowLatency = &lowLatency;
				offInputs.queuedFutureFrames = &queued;
				offInputs.opticalFlow = false;
				engine.PlanProducer(offInputs);
				Assert::AreEqual(1L, producer.use_count(),
					L"PlanProducer(Action::Stop) must call DetachLongPairExecutor() so longPairService_ releases producer");
				uint64_t ticketAfter = 0;
				Assert::IsTrue(engine.SubmitLongPairPlanes(a.data(), b.data(), w, h, &hint, ticketAfter) == VpMotion::LongPairResult::Unavailable);
			}

			// 2. VectorEngine::ReleaseProducerFor(&hostTag) detaches longPairService_'s executor and drops use_count to 1.
			{
				int hostTag = 0;
				Trace trace;
				auto producer = std::make_shared<Producer>();
				VpMotion::VectorEngine engine(&hostTag);
				struct StopGuard { Producer& p; ~StopGuard() { p.Stop(); } } guard{ *producer };
				bindAndRunOne(engine, producer, trace);

				Assert::IsTrue(VpMotion::VectorEngine::ReleaseProducerFor(&hostTag));
				Assert::AreEqual(1L, producer.use_count(),
					L"ReleaseProducerFor must clear longPairService_'s NVOF executor reference");
				uint64_t ticketAfter = 0;
				Assert::IsTrue(engine.SubmitLongPairPlanes(a.data(), b.data(), w, h, &hint, ticketAfter) == VpMotion::LongPairResult::Unavailable);
			}

			// 3. ~VectorEngine() detaches longPairService_'s executor and epoch source cleanly, dropping use_count to 1.
			{
				Trace trace;
				auto producer = std::make_shared<Producer>();
				struct StopGuard { Producer& p; ~StopGuard() { p.Stop(); } } guard{ *producer };
				{
					VpMotion::VectorEngine engine;
					bindAndRunOne(engine, producer, trace);
				}
				Assert::AreEqual(1L, producer.use_count(),
					L"~VectorEngine() must detach longPairService_ executor so producer is not leaked");
				producer->Stop();
			}
		}
	};
}
