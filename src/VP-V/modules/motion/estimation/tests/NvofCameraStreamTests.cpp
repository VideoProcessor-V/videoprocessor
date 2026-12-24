// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Owner decision P-NVOF-SPLIT 2026-12-05 (supersedes the OD-15 interim ruling, MOA-5 / S02 N-14 "one shared stream, the camera
// setting governs all consumers"): the camera fit's pairs come from their OWN unhinted optical-flow session (SessionKind::Camera);
// everything else (de-judder, interpolation, statistics) keeps the HINTED shared stream, even while the camera is on. A second
// session that cannot open is visible (FallbackCatalog::NvofCameraSession, the camera fit gated), never silent.
// Red proofs (spec p-nvof-split-spec.md, section Red):
//   A  camera pairs are requested unhinted (CPU: NvofOneEngineGuardTests.cpp; hardware: here);
//   B  shared (de-judder) pairs stay hinted while the camera is on (CPU: NvofOneEngineGuardTests.cpp; hardware: here);
//   C  a failure to open the second session (forced, or refused by the VRAM governor) is visible (CPU + hardware: here);
//   camera-seed-only (bridge seed and ahead pair from the camera stream only): CameraLiveWiringTests.cpp;
//   D  session counting (CPU: NvofOneEngineGuardTests.cpp; hardware: exactly one Engine, at most one Camera, per-pair ms logged: here).
// Hardware tests (VP_TEST_GPU=hardware, VP_TEST_ADAPTER=NVIDIA): skipped ONLY when nvofapi64.dll or the optical-flow engine is
// missing (NvOpticalFlow's own words: "nvofapi64.dll not found" / "no optical flow engine"); any other error fails.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/NvOpticalFlow.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <dxgi1_2.h>
#include <libplacebo/d3d11.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/EstimateState.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	namespace NvofCameraStream
	{
		using Producer = MotionAhead::Producer;
		using CameraState = MotionAhead::Producer::CameraSessionState;

		struct SessionsResetGuard
		{
			SessionsResetGuard() { NvOpticalFlow::Sessions::ResetForTest(); }
			~SessionsResetGuard() { NvOpticalFlow::Sessions::ResetForTest(); }
			SessionsResetGuard(const SessionsResetGuard&) = delete;
			SessionsResetGuard& operator=(const SessionsResetGuard&) = delete;
		};

		template <class Tag, typename Tag::type Member>
		struct ExposeCamStreamMember
		{
			friend typename Tag::type CamStreamMemberOf(Tag) { return Member; }
		};
		struct CamCloseTag
		{
			using type = void (Producer::*)(bool);
			friend type CamStreamMemberOf(CamCloseTag);
		};
		struct CamCpuFlagTag
		{
			using type = std::atomic<bool> Producer::*;
			friend type CamStreamMemberOf(CamCpuFlagTag);
		};
		struct CamEnsureTag
		{
			using type = bool (Producer::*)(int, int);
			friend type CamStreamMemberOf(CamEnsureTag);
		};
		template struct ExposeCamStreamMember<CamCloseTag, &Producer::CloseCameraSession>;
		template struct ExposeCamStreamMember<CamCpuFlagTag, &Producer::cpuOnlyForTest>;
		template struct ExposeCamStreamMember<CamEnsureTag, &Producer::EnsureCameraSession>;
		inline void InvokeCloseCameraSessionForTest(Producer& p, bool cpuOnlyMode)
		{
			(p.*CamStreamMemberOf(CamCpuFlagTag{})).store(cpuOnlyMode, std::memory_order_release);
			(p.*CamStreamMemberOf(CamCloseTag{}))(false);
		}
		inline bool InvokeEnsureCameraSessionForTest(Producer& p, int halfW, int halfH)
		{
			return (p.*CamStreamMemberOf(CamEnsureTag{}))(halfW, halfH);
		}

		struct VramUsersResetGuard
		{
			VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
			~VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
			VramUsersResetGuard(const VramUsersResetGuard&) = delete;
			VramUsersResetGuard& operator=(const VramUsersResetGuard&) = delete;
		};

		// The two causes the spec allows a hardware test to skip on (NvOpticalFlow.cpp Engine::Open's words); everything else fails.
		inline bool EngineMissing(const std::string& error)
		{
			return error.find("nvofapi64.dll") != std::string::npos || error.find("no optical flow engine") != std::string::npos;
		}

		inline bool NvofDriverPresent()
		{
			HMODULE module = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			if (!module)
				return false;
			FreeLibrary(module);   // the product keeps its own reference (NvOpticalFlow.cpp); this one was only a probe
			return true;
		}

		inline std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		inline const char* StateName(CameraState s)
		{
			return s == CameraState::Open ? "Open" : s == CameraState::Failed ? "Failed" : s == CameraState::Opening ? "Opening" : s == CameraState::Shed ? "Shed" : "NotWanted";
		}

		// R7 (owner rulings R4): a missing-hardware exit FAILS CLOSED on a machine that must have the hardware: VP_TEST_REQUIRE_HARDWARE=1
		// (the owner's local gates), VP_TEST_REQUIRE_GPU=1 or VP_TEST_REQUIRE_ALL=1. HardwarePrerequisites::RequireOrSkip(Kind::Gpu) is
		// armed only by VP_TEST_REQUIRE_GPU / _ALL, so the rule is applied here (as NvofProducerFailure::SkipOrFail does).
		inline bool EnvOne(const char* name)
		{
			char value[8] = {};
			const DWORD n = GetEnvironmentVariableA(name, value, static_cast<DWORD>(sizeof(value)));
			return n == 1 && value[0] == '1';
		}
		inline bool HardwareRequired()
		{
			return EnvOne("VP_TEST_REQUIRE_HARDWARE") || EnvOne("VP_TEST_REQUIRE_GPU") || EnvOne("VP_TEST_REQUIRE_ALL");
		}
		// Every missing-hardware exit of this file: a failure when the hardware is required, else the SKIP-NO-GPU marker. The caller
		// returns after it (a failure throws).
		inline void SkipMissing(const char* test, const std::string& reason)
		{
			if (HardwareRequired())
				Assert::Fail(Wide(std::string(test) + ": " + reason + " (VP_TEST_REQUIRE_HARDWARE / _GPU / _ALL: missing hardware fails)").c_str());
			HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, test, false, reason);
		}

		// False = skipped (no driver library). With the library present, a missing NVIDIA adapter or a device failure FAILS.
		inline bool NvidiaDeviceOrSkip(const char* test, CComPtr<IDXGIAdapter1>& nvidia, CComPtr<ID3D11Device>& device)
		{
			if (!NvofDriverPresent())
			{
				SkipMissing(test, "nvofapi64.dll not found (no NVIDIA driver with the optical flow engine)");
				return false;
			}
			CComPtr<IDXGIFactory1> factory;
			Assert::IsTrue(SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))), L"DXGI factory");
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

		// A textured whole-frame pan (P010), dx / dy source px per frame: every pair has real, unambiguous motion for the engine.
		class Pan
		{
		public:
			Pan(int w, int h, int dx, int dy, uint32_t seed) : W(w), H(h), DX(dx), DY(dy), BW(w + 64), BH(h + 64), base(static_cast<size_t>(BW) * BH)
			{
				for (uint8_t& v : base)
				{
					seed = seed * 1664525u + 1013904223u;
					v = static_cast<uint8_t>(seed >> 24);
				}
			}
			uint8_t LumaAt(int index, int x, int y) const
			{
				int sx = x - index * DX + 32, sy = y - index * DY + 32;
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
			const int W, H, DX, DY;

		private:
			const int BW, BH;
			std::vector<uint8_t> base;
		};

		template<class Pred>
		bool WaitUntil(Pred pred, int ms)
		{
			for (int k = 0; k < ms / 5; ++k)
			{
				if (pred())
					return true;
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			return pred();
		}

		inline MotionAhead::FlowPtr WaitPair(Producer& p, uint64_t from, uint64_t to)
		{
			MotionAhead::FlowPtr f;
			for (int k = 0; k < 600 && !f; ++k)
			{
				f = p.Take(from, to);
				if (!f && !p.Running())
					break;
				if (!f)
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			return f;
		}

		// One standalone producer over `pairs` continuous pairs (frames submitted one at a time, each pair taken before the next frame,
		// so every pair after the first follows the engine's last pair: a continuous chain on both streams).
		struct StreamRun
		{
			bool engineMissing = false;
			std::string error;
			Producer::Stats stats;
			CameraState session = CameraState::NotWanted;
			std::string sessionError;
			int mostEngine = 0, mostCamera = 0;   // sampled after every pair
			int engineAfterStop = -1, cameraAfterStop = -1;
			double wallMsPerPair = 0.0;           // submit of the pair's second frame -> the pair taken
			int gridW = 0, gridH = 0;
		};

		inline StreamRun RunStream(ID3D11Device* device, uint64_t gpu, const Pan& pan, bool cameraConsumes, bool cameraHints, int pairs)
		{
			using NvOpticalFlow::Sessions;
			using NvOpticalFlow::SessionKind;
			StreamRun r;
			Producer p;
			p.SetTemporalHints(Producer::HintConsumer::Camera, cameraHints);   // explicit: independent of VP_NVOF_TEMPORAL_HINTS
			p.SetTemporalHints(Producer::HintConsumer::Other, true);           // the everyday default
			p.SetCameraConsumes(cameraConsumes);
			Assert::IsTrue(p.Start(device, NvOpticalFlow::Preset::Slow), L"producer started");
			p.Submit(1, 1, pan.Frame(0));
			double wallMs = 0.0;
			for (int i = 1; i <= pairs; ++i)
			{
				const auto t0 = std::chrono::steady_clock::now();
				p.Submit(static_cast<uint64_t>(i) + 1, 1, pan.Frame(i));
				const MotionAhead::FlowPtr flow = WaitPair(p, static_cast<uint64_t>(i), static_cast<uint64_t>(i) + 1);
				if (!flow)
				{
					r.error = p.Error();
					r.engineMissing = i == 1 && EngineMissing(r.error);
					p.Stop();
					if (!r.engineMissing)
						Assert::Fail(Wide("pair " + std::to_string(i) + " was not produced: " + r.error).c_str());
					return r;
				}
				wallMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
				r.gridW = flow->gridW;
				r.gridH = flow->gridH;
				r.mostEngine = (std::max)(r.mostEngine, Sessions::Open(SessionKind::Engine, gpu));
				r.mostCamera = (std::max)(r.mostCamera, Sessions::Open(SessionKind::Camera, gpu));
			}
			r.wallMsPerPair = wallMs / pairs;
			// The camera run is serial after the shared submit (spec 2): let the last pair's camera run land before reading the counts.
			const unsigned long long wantCamera = cameraConsumes ? static_cast<unsigned long long>(pairs - 1) : 0ull;
			WaitUntil([&] { return p.GetStats().pairs >= static_cast<unsigned long long>(pairs) && p.GetStats().cameraPairs >= wantCamera; }, 3000);
			r.stats = p.GetStats();
			r.session = p.CameraSession();
			r.sessionError = p.CameraSessionError();
			p.Stop();
			r.engineAfterStop = Sessions::Open(SessionKind::Engine, gpu);
			r.cameraAfterStop = Sessions::Open(SessionKind::Camera, gpu);
			return r;
		}

		// MO-22: the SHARED stream's published pairs of one run (forward / backward flow and costs per pair, in pair order). Frames are
		// submitted one at a time and each pair taken before the next frame, so the hint chain is the same in every run.
		struct SharedPairs
		{
			bool engineMissing = false;
			std::string error;
			std::vector<std::vector<int16_t>> forward, backward;
			std::vector<std::vector<uint8_t>> forwardCost, backwardCost;
		};

		inline SharedPairs RunSharedPairs(ID3D11Device* device, const Pan& pan, bool cameraConsumes, bool everydayHints, int pairs)
		{
			SharedPairs r;
			Producer p;
			p.SetTemporalHints(Producer::HintConsumer::Camera, false);
			p.SetTemporalHints(Producer::HintConsumer::Other, everydayHints);
			p.SetCameraConsumes(cameraConsumes);
			Assert::IsTrue(p.Start(device, NvOpticalFlow::Preset::Slow), L"producer started");
			p.Submit(1, 1, pan.Frame(0));
			for (int i = 1; i <= pairs; ++i)
			{
				p.Submit(static_cast<uint64_t>(i) + 1, 1, pan.Frame(i));
				const MotionAhead::FlowPtr flow = WaitPair(p, static_cast<uint64_t>(i), static_cast<uint64_t>(i) + 1);
				if (!flow)
				{
					r.error = p.Error();
					r.engineMissing = i == 1 && EngineMissing(r.error);
					p.Stop();
					if (!r.engineMissing)
						Assert::Fail(Wide("pair " + std::to_string(i) + " was not produced: " + r.error).c_str());
					return r;
				}
				r.forward.push_back(flow->forward);
				r.backward.push_back(flow->backward);
				r.forwardCost.push_back(flow->forwardCost);
				r.backwardCost.push_back(flow->backwardCost);
			}
			p.Stop();
			return r;
		}

		// The distance between two runs' shared pairs: the number of differing elements over every pair's four fields (flow
		// components and cost bytes), and whether any field differs in size (a layout change is never within tolerance).
		struct RunDistance
		{
			uint64_t differing = 0, compared = 0;
			bool layout = false;
		};

		template<class T>
		inline void CountDiff(const std::vector<std::vector<T>>& a, const std::vector<std::vector<T>>& b, RunDistance& d)
		{
			if (a.size() != b.size())
			{
				d.layout = true;
				return;
			}
			for (size_t i = 0; i < a.size(); ++i)
			{
				if (a[i].size() != b[i].size())
				{
					d.layout = true;
					continue;
				}
				for (size_t k = 0; k < a[i].size(); ++k)
					d.differing += a[i][k] != b[i][k] ? 1u : 0u;
				d.compared += a[i].size();
			}
		}

		inline RunDistance Distance(const SharedPairs& a, const SharedPairs& b)
		{
			RunDistance d;
			CountDiff(a.forward, b.forward, d);
			CountDiff(a.backward, b.backward, d);
			CountDiff(a.forwardCost, b.forwardCost, d);
			CountDiff(a.backwardCost, b.backwardCost, d);
			return d;
		}

		struct RecordingHost : VpMotion::IVectorEngineHost
		{
			std::vector<FallbackCatalog::Decision> decisions;
			void SyncFallback(const FallbackCatalog::Decision& d) override { decisions.push_back(d); }
			void PublishStatus(bool) override {}
			bool DitherVectorsSupported() const override { return false; }
			void NoteSourceMonitorMotion(double, uint64_t) override {}
			bool IntentActive() const override { return false; }
			void NoteIntentVectors(const IntentInterpreter::VectorSample&) override {}
			const FallbackCatalog::Decision* Last(const std::string& id) const
			{
				for (auto it = decisions.rbegin(); it != decisions.rend(); ++it)
					if (it->id == id)
						return &*it;
				return nullptr;
			}
			bool EverEngaged(const std::string& id) const
			{
				for (const FallbackCatalog::Decision& d : decisions)
					if (d.id == id && d.engaged)
						return true;
				return false;
			}
		};

		// The camera-session seams the C tests drive (spec 4 and 5; the integrator's round 2 names).
		enum class Seam { None, OpenFails, VramShort };

		inline void ApplySeam(Producer& p, Seam seam)
		{
			if (seam == Seam::OpenFails)
				p.FailCameraSessionOpenForTest(true);   // the next open fails with "forced by test"
			if (seam == Seam::VramShort)
				p.ForceCameraVramShortForTest(true);    // the governor refuses the camera rings: "video memory (VRAM)"
		}

		// What one camera-wanted run through VectorEngine observed. "At failure" = the first UpdateVectorEngine that saw
		// CameraSession() == Failed before AND after the call (so the engine's gate and entry were decided on the failed state).
		struct EnginePhase
		{
			bool skipped = false;
			bool failureSeen = false;
			bool gatedAtFailure = false, entryAtFailure = false;
			std::string errorAtFailure, entryReasonAtFailure;
			unsigned long long pairsAtFailure = 0, hintedAtFailure = 0;
			unsigned long long sharedHintedAfterFailure = 0;   // shared pairs run with the temporal hints after the failure was seen
			unsigned long long sharedHintedTotal = 0;
			Producer::Stats endStats;
			CameraState endState = CameraState::NotWanted;
			std::string endError;
			bool endGated = true, entryEverEngaged = false;
			const FallbackCatalog::Decision* lastHints = nullptr;   // into host.decisions (not resized after the run)
			RecordingHost host;
		};
		using CpuPhase = EnginePhase;
		using HardwarePhase = EnginePhase;

		inline std::string CameraEntryId() { return FallbackCatalog::NvofCameraSession(true, false, "x").id; }
		inline std::string HintsEntryId() { return FallbackCatalog::NvofTemporalHints(false, true, false, true).id; }

		inline void CameraWantedInputs(VpMotion::VectorEngine& engine, VectorDemand::Input& in, VpMotion::VectorEngine::UpdateFacts& facts)
		{
			in.enabled = true;
			in.slotsRun = true;
			in.queueAheadCapacity = 4;
			facts.vectorDemandSetting = true;
			facts.opticalFlow = true;
			engine.SetCameraFitWanted(true);
		}

		// One UpdateVectorEngine with the failure observation around it; `hinted` = the shared hinted count so far.
		inline void UpdateAndObserve(VpMotion::VectorEngine& engine, Producer& producer, const VectorDemand::Input& in,
			const VpMotion::VectorEngine::UpdateFacts& facts, EnginePhase& ph, unsigned long long pairs, unsigned long long hinted)
		{
			const CameraState before = producer.CameraSession();
			engine.UpdateVectorEngine(in, facts, ph.host);
			const CameraState after = producer.CameraSession();
			if (ph.failureSeen || before != CameraState::Failed || after != CameraState::Failed)
				return;
			ph.failureSeen = true;
			ph.gatedAtFailure = engine.motionCameraGated;
			ph.errorAtFailure = producer.CameraSessionError();
			const FallbackCatalog::Decision* d = ph.host.Last(CameraEntryId());
			ph.entryAtFailure = d && d->engaged;
			ph.entryReasonAtFailure = d ? d->reason : std::string();
			ph.pairsAtFailure = pairs;
			ph.hintedAtFailure = hinted;
		}

		inline void EndPhase(VpMotion::VectorEngine& engine, Producer& producer, EnginePhase& ph)
		{
			ph.endStats = producer.GetStats();
			ph.endState = producer.CameraSession();
			ph.endError = producer.CameraSessionError();
			ph.endGated = engine.motionCameraGated;
			ph.entryEverEngaged = ph.host.EverEngaged(CameraEntryId());
			ph.lastHints = ph.host.Last(HintsEntryId());
		}

		// CPU: a StartForTest producer (its camera session simulated) published into a real VectorEngine. TestEngine::onPairContinuous
		// reports the SHARED stream's hints decision for every pair (MotionAheadProducer.cpp ProcessJobForTest).
		inline void RunCpuPhase(Seam seam, EnginePhase& ph)
		{
			auto producer = std::make_shared<Producer>();
			auto hinted = std::make_shared<std::atomic<unsigned long long>>(0);
			auto pairs = std::make_shared<std::atomic<unsigned long long>>(0);
			auto engineSeam = std::make_shared<Producer::TestEngine>();
			engineSeam->job = [](uint64_t, uint64_t) { return true; };
			engineSeam->onPairContinuous = [hinted, pairs](uint64_t, bool continuous) {
				pairs->fetch_add(1);
				if (continuous)
					hinted->fetch_add(1);
			};
			Assert::IsTrue(producer->StartForTest(engineSeam), L"test producer started");
			producer->SetTemporalHints(Producer::HintConsumer::Camera, false);   // independent of the environment opt-in
			producer->SetTemporalHints(Producer::HintConsumer::Other, true);
			ApplySeam(*producer, seam);
			VpMotion::VectorEngine engine;
			engine.PublishProducer(producer);
			VectorDemand::Input in;
			VpMotion::VectorEngine::UpdateFacts facts;
			CameraWantedInputs(engine, in, facts);
			constexpr uint64_t kFrames = 24;
			for (uint64_t seq = 1; seq <= kFrames; ++seq)
			{
				UpdateAndObserve(engine, *producer, in, facts, ph, pairs->load(), hinted->load());
				producer->Submit(seq, 1, AnalysisLumaSource());
				WaitUntil([&] { return producer->CameraSession() != CameraState::Opening; }, 500);
				WaitUntil([&] { return pairs->load() + 1 >= seq; }, 500);   // the job ran (the first frame has no pair)
			}
			UpdateAndObserve(engine, *producer, in, facts, ph, pairs->load(), hinted->load());
			EndPhase(engine, *producer, ph);
			ph.sharedHintedTotal = hinted->load();
			ph.sharedHintedAfterFailure = ph.failureSeen ? hinted->load() - ph.hintedAtFailure : 0;
			producer->Stop();
			engine.PublishProducer(nullptr);
		}

		// Hardware: the real producer through VectorEngine::PlanProducer (as WarmEngineThroughThePlan... does), 2 s of 24p frames.
		inline void RunHardwarePhase(pl_gpu plgpu, const Pan& pan, Seam seam, EnginePhase& ph)
		{
			VpMotion::VectorEngine engine;
			std::atomic<bool> lowLatency{ false };
			std::atomic<size_t> queued{ 8 };
			VpMotion::VectorEngine::ProducerInputs pin;
			pin.lowLatency = &lowLatency;
			pin.queuedFutureFrames = &queued;
			pin.opticalFlow = true;
			pin.motionAheadFrames = 4;
			pin.generalRateFixes = true;
			pin.sourceHz = 24.0;
			pin.gpu = plgpu;
			pin.dejudderPresent = true;
			pin.dejudderCanEngage = true;
			pin.dejudderEstimating = true;
			VectorDemand::Input in;
			VpMotion::VectorEngine::UpdateFacts facts;
			CameraWantedInputs(engine, in, facts);
			const Producer* first = nullptr;
			std::shared_ptr<Producer> producer;
			uint64_t submitted = 0;
			constexpr uint64_t kFrames = 48;   // 2 s of 24p: the failure is seen early, the rest shows the shared pairs going on
			for (uint64_t n = 1; n <= kFrames; ++n)
			{
				engine.PlanProducer(pin);
				producer = engine.LoopProducer();
				if (!producer)
				{
					ph.skipped = EngineMissing(engine.motionProducerStartError);
					if (!ph.skipped)
						Assert::Fail(Wide("the producer did not start: " + engine.motionProducerStartError).c_str());
					return;
				}
				if (!first)
				{
					first = producer.get();
					producer->SetTemporalHints(Producer::HintConsumer::Camera, false);   // independent of the environment opt-in
					ApplySeam(*producer, seam);   // before the first UpdateVectorEngine sets the camera consuming
				}
				Assert::IsTrue(producer.get() == first, L"the producer was not restarted (a restart would lose the test seam)");
				const Producer::Stats now = producer->GetStats();
				UpdateAndObserve(engine, *producer, in, facts, ph, now.pairs, now.hintedPairs);
				const int depth = engine.motionAheadDepth.load(std::memory_order_acquire);
				while (depth > 0 && submitted < n + static_cast<uint64_t>(depth))
				{
					++submitted;
					producer->Submit(submitted, engine.motionValidity.StreamGeneration(), pan.Frame(static_cast<int>(submitted)));
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(42));   // one 24p period
			}
			if (producer->GetStats().pairs == 0 && EngineMissing(producer->Error()))
			{
				ph.skipped = true;
				return;
			}
			EndPhase(engine, *producer, ph);
			ph.sharedHintedTotal = ph.endStats.hintedPairs;
			ph.sharedHintedAfterFailure = ph.failureSeen ? ph.endStats.hintedPairs - ph.hintedAtFailure : 0;
		}

		// The visible-failure contract (spec 4 + 6), identical for the forced open failure and the VRAM refusal.
		inline void AssertVisibleFailure(const EnginePhase& ph, const char* errorWords)
		{
			Assert::IsTrue(ph.failureSeen, L"CameraSession() == Failed was never reported across an UpdateVectorEngine");
			Assert::IsTrue(ph.errorAtFailure.find(errorWords) != std::string::npos,
				Wide("CameraSessionError() names the cause: " + ph.errorAtFailure).c_str());
			Assert::IsTrue(ph.gatedAtFailure, L"the camera fit is gated while its session failed");
			Assert::IsTrue(ph.entryAtFailure, L"the NvofCameraSession entry is engaged (never silent)");
			Assert::IsTrue(ph.entryReasonAtFailure.find(ph.errorAtFailure) != std::string::npos,
				Wide("the entry names the error: " + ph.entryReasonAtFailure).c_str());
			Assert::IsTrue(ph.sharedHintedAfterFailure > 0, L"the shared pairs go on, hinted, after the camera session failed");
		}

		inline float HalfToFloat(uint16_t h)
		{
			const int sign = (h >> 15) & 1, exponent = (h >> 10) & 31, mantissa = h & 1023;
			const float value = exponent == 0 ? std::ldexp(static_cast<float>(mantissa), -24) :
				exponent == 31 ? (mantissa ? NAN : INFINITY) : std::ldexp(static_cast<float>(mantissa | 1024), exponent - 25);
			return sign ? -value : value;
		}

		// A 4-component float texture (16 or 32 bits) as rgba floats, row-major. A texture that is not host-readable is first blitted
		// into a host-readable copy of the same format (the engine's textures need not be readable); neither possible = the test fails
		// and says so (a reading problem, never a skip).
		inline std::vector<float> DownloadRgbaFloat(pl_gpu gpu, pl_tex tex)
		{
			Assert::IsNotNull(tex);
			const pl_fmt fmt = tex->params.format;
			Assert::IsTrue(fmt && fmt->type == PL_FMT_FLOAT && fmt->num_components == 4 &&
				(fmt->component_depth[0] == 16 || fmt->component_depth[0] == 32), L"the seed layout is rgba float (16 or 32 bits)");
			pl_tex readable = tex;
			pl_tex copy = nullptr;
			if (!tex->params.host_readable)
			{
				Assert::IsTrue(tex->params.blit_src && (fmt->caps & PL_FMT_CAP_BLITTABLE) && (fmt->caps & PL_FMT_CAP_HOST_READABLE),
					L"the seed texture is neither host-readable nor blittable into a readable copy");
				pl_tex_params p{};
				p.w = tex->params.w;
				p.h = tex->params.h;
				p.format = fmt;
				p.blit_dst = true;
				p.host_readable = true;
				copy = pl_tex_create(gpu, &p);
				Assert::IsNotNull(copy, L"a readable copy of the seed texture");
				pl_tex_blit_params b{};
				b.src = tex;
				b.dst = copy;
				pl_tex_blit(gpu, &b);
				readable = copy;
			}
			const size_t texels = static_cast<size_t>(tex->params.w) * tex->params.h;
			std::vector<uint8_t> bytes(texels * fmt->texel_size);
			pl_tex_transfer_params download{};
			download.tex = readable;
			download.ptr = bytes.data();
			const bool ok = pl_tex_download(gpu, &download);
			if (copy)
				pl_tex_destroy(gpu, &copy);
			Assert::IsTrue(ok, L"seed texture download");
			std::vector<float> out(texels * 4);
			for (size_t i = 0; i < out.size(); ++i)
			{
				if (fmt->component_depth[0] == 16)
				{
					uint16_t h = 0;
					std::memcpy(&h, bytes.data() + i * 2, 2);
					out[i] = HalfToFloat(h);
				}
				else
					std::memcpy(&out[i], bytes.data() + i * 4, 4);
			}
			return out;
		}

		inline void AssertOpenControl(const EnginePhase& ph)
		{
			Assert::IsTrue(ph.endState == CameraState::Open, Wide("negative control: camera session Open (" + ph.endError + ")").c_str());
			Assert::IsFalse(ph.endGated, L"negative control: the camera fit is not gated");
			Assert::IsFalse(ph.entryEverEngaged, L"negative control: no NvofCameraSession entry");
			Assert::IsTrue(ph.sharedHintedTotal > 0, L"negative control: the shared pairs are hinted");
		}
	}

	TEST_CLASS(NvofCameraStreamTests)
	{
	public:
		// MO-22 item 2 (blue b3829c4c0): the "nvof temporal hints" entry states the camera stream's cost as "; camera stream: X.X
		// ms/pair" right after the camera-fit state words and before " (settings: ...", ONLY while the camera fit is active, its
		// session is available and it has pairs (cameraMsPerPair > 0; 0.0 = no pairs). The number is formatted from the value passed
		// with one decimal: 5.44 -> "5.4" and 5.46 -> "5.5" (round to nearest at one decimal; neither value is a tie, so the result
		// does not depend on the tie rule). Every other character of the text is the same with and without the number.
		// Fails on the base: the base text had no camera stream cost at all (and no cameraUnavailable / cameraMsPerPair arguments).
		// Negative controls: 0.0, the camera fit inactive and the camera session unavailable each leave the text without it.
		TEST_METHOD(TheCameraStreamCostIsShownOnlyWhileTheCameraRunsPairs)
		{
			const std::string plain = FallbackCatalog::NvofTemporalHintsText(true, true, false, true, false, 0.0);
			const std::string costed = FallbackCatalog::NvofTemporalHintsText(true, true, false, true, false, 5.44);
			const std::string segment = "; camera stream: 5.4 ms/pair";
			const size_t at = costed.find(segment);
			Assert::IsTrue(at != std::string::npos, NvofCameraStream::Wide(costed).c_str());
			Assert::AreEqual(std::string(" (settings: "), costed.substr(at + segment.size(), 12), L"the cost sits right before the settings");
			Assert::AreEqual(plain, costed.substr(0, at) + costed.substr(at + segment.size()), L"the rest of the text is unchanged");
			Assert::IsTrue(plain.find("camera stream:") == std::string::npos, L"0.0 = no pairs: no cost");
			Assert::IsTrue(FallbackCatalog::NvofTemporalHintsText(true, true, false, true, false, 5.46).find("; camera stream: 5.5 ms/pair") !=
				std::string::npos, L"formatted from the value passed (5.46 -> 5.5)");
			const FallbackCatalog::Decision entry = FallbackCatalog::NvofTemporalHints(true, true, false, true, false, 5.44);
			Assert::IsTrue(entry.engaged && entry.reason.find(segment) != std::string::npos, L"the Ctrl+I entry carries it");
			Assert::IsTrue(FallbackCatalog::NvofTemporalHintsText(false, true, false, true, false, 5.44).find("camera stream:") ==
				std::string::npos, L"camera fit inactive: no cost");
			Assert::IsTrue(FallbackCatalog::NvofTemporalHintsText(true, true, false, true, true, 5.44).find("camera stream:") ==
				std::string::npos, L"camera session unavailable: no cost");
		}

		// Red C (CPU, catalog): FallbackCatalog::NvofCameraSession(wanted, open, error) is engaged exactly while the camera fit wants its
		// own session and it is not open, names the error (built from it, never a fixed string), and has a plain-text one-time notice
		// sentence (FallbackPlainText, the catalog's rule for every id). Absent (released, same id) when not wanted or Open.
		// Fails on the base: there was no camera session and no entry, so a camera fit without its own session was never shown.
		// Negative control: wanted + Open, and not wanted, are released.
		TEST_METHOD(CameraSessionEntryIsShownOnlyWhileWantedAndNotOpen)
		{
			const FallbackCatalog::Decision failed = FallbackCatalog::NvofCameraSession(true, false, "forced by test");
			Assert::IsTrue(failed.engaged, L"wanted and not open: engaged");
			Assert::IsFalse(failed.id.empty());
			Assert::IsTrue(failed.reason.find("forced by test") != std::string::npos, L"names the error");
			Assert::IsFalse(std::string(FallbackPlainText::Sentence(failed.id)).empty(), L"the one-time notice has a plain sentence");
			// The catalog id is pinned as a literal (tools/check_fallback_coverage.py: every catalog id is referenced by a test).
			Assert::AreEqual(std::string("nvof camera session"), failed.id, L"the entry's stable catalog id");
			Assert::IsFalse(std::string(FallbackPlainText::Sentence("nvof camera session")).empty(), L"the id has its plain-text notice sentence");
			const FallbackCatalog::Decision vram = FallbackCatalog::NvofCameraSession(true, false, "video memory: the governor refused 12 MB");
			Assert::IsTrue(vram.engaged && vram.reason.find("the governor refused 12 MB") != std::string::npos);
			Assert::IsTrue(vram.reason != failed.reason, L"the text is built from the error");
			const FallbackCatalog::Decision open = FallbackCatalog::NvofCameraSession(true, true, "");
			Assert::IsFalse(open.engaged, L"wanted and open: no entry");
			Assert::AreEqual(failed.id, open.id, L"the same entry, so it releases");
			Assert::IsFalse(FallbackCatalog::NvofCameraSession(false, false, "stale error").engaged, L"not wanted: no entry");
			Assert::IsFalse(FallbackCatalog::NvofCameraSession(false, true, "").engaged, L"not wanted: no entry");
		}

		// Red C (CPU, producer state; negative control of the forced failure): a producer whose camera fit is not consuming has no camera
		// session to want, so it is NotWanted with no error, and the test seam alone (no open attempted) changes nothing; no pair run
		// means no camera pair.
		// Fails on the base only through the missing seam (there was no camera session state at all).
		TEST_METHOD(CameraSessionIsNotWantedWhileTheCameraIsIdle)
		{
			MotionAhead::Producer producer;
			Assert::IsTrue(producer.CameraSession() == MotionAhead::Producer::CameraSessionState::NotWanted, L"fresh producer: not wanted");
			Assert::IsTrue(producer.CameraSessionError().empty());
			producer.FailCameraSessionOpenForTest(true);
			producer.SetCameraConsumes(false);
			Assert::IsTrue(producer.CameraSession() == MotionAhead::Producer::CameraSessionState::NotWanted,
				L"camera idle: the forced failure has no open to fail");
			Assert::IsTrue(producer.CameraSessionError().empty());
			Assert::AreEqual(0ull, producer.GetStats().cameraPairs);
			producer.FailCameraSessionOpenForTest(false);
		}

		// Red A + B (hardware). Camera consuming with the camera setting off (the default), N continuous pairs:
		//   A: the camera engine ran (cameraPairs >= N-1) and NONE of its runs was hinted (cameraHintedPairs == 0);
		//   B: the shared (de-judder) stream ran hinted at the same time (hintedPairs > 0).
		// Bars (spec): N-1 = every pair but possibly the first (the camera session opens on the first frame size it sees); 0 hinted is
		// the requirement itself; > 0 shared hinted because N-1 of the shared pairs follow the engine's last pair (continuous chain).
		// Fails on the base: no camera stream (cameraPairs 0), and with the camera consuming the base ran the SHARED stream unhinted
		// (hintedPairs == 0: the camera setting governed every pair).
		// Negative control (same frames): the camera setting on -> cameraHintedPairs > 0 (the counter can count), shared still hinted.
		BEGIN_TEST_METHOD_ATTRIBUTE(CameraStreamUnhintedWhileSharedStreamHintedOnHardware)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraStreamUnhintedWhileSharedStreamHintedOnHardware)
		{
			using namespace NvofCameraStream;
			const char* test = "CameraStreamUnhintedWhileSharedStreamHintedOnHardware";
			CComPtr<IDXGIAdapter1> nvidia;
			CComPtr<ID3D11Device> device;
			if (!NvidiaDeviceOrSkip(test, nvidia, device))
				return;
			const uint64_t gpu = NvOpticalFlow::Sessions::AdapterKey(device);
			SessionsResetGuard sessionsGuard;
			VramUsersResetGuard vramGuard;
			const Pan pan(1280, 720, 6, 2, 4242u);
			constexpr int N = 12;

			const StreamRun run = RunStream(device, gpu, pan, true, false, N);
			if (run.engineMissing)
			{
				SkipMissing(test, "optical flow engine missing: " + run.error);
				return;
			}
			Assert::IsTrue(run.session == CameraState::Open,
				Wide(std::string("the camera session opened (state ") + StateName(run.session) + ", error: " + run.sessionError + ")").c_str());
			Assert::IsTrue(run.stats.cameraPairs >= static_cast<unsigned long long>(N - 1),
				Wide("A: camera engine runs " + std::to_string(run.stats.cameraPairs) + " < N-1").c_str());
			Assert::AreEqual(0ull, run.stats.cameraHintedPairs, L"A: no camera pair was requested hinted");
			Assert::IsTrue(run.stats.hintedPairs > 0, L"B: the shared (de-judder) stream stayed hinted while the camera consumed");

			const StreamRun control = RunStream(device, gpu, pan, true, true, N);
			Assert::IsTrue(control.session == CameraState::Open, Wide("control: camera session " + control.sessionError).c_str());
			Assert::IsTrue(control.stats.cameraHintedPairs > 0, L"negative control: the camera opt-in hints the camera stream");
			Assert::IsTrue(control.stats.hintedPairs > 0, L"negative control: the shared stream is hinted either way");
			Logger::WriteMessage(("camera off-hints run: shared hinted " + std::to_string(run.stats.hintedPairs) + "/" +
				std::to_string(run.stats.pairs) + ", camera " + std::to_string(run.stats.cameraPairs) + " (hinted " +
				std::to_string(run.stats.cameraHintedPairs) + "); opt-in run: camera hinted " + std::to_string(control.stats.cameraHintedPairs) +
				"/" + std::to_string(control.stats.cameraPairs) + "\n").c_str());
		}

		// MO-22 (conformance register; owner decision P-NVOF-SPLIT 2026-12-05): the camera session is SEPARATE, so wanting the camera
		// fit leaves the shared stream bit-identical. The same synthetic 24p pan (16 continuous pairs) runs through the real producer
		// with the camera fit consuming and without; the shared stream's published pairs (forward / backward flow and costs) must be
		// byte-identical pair by pair.
		// NVOF run-to-run determinism is MEASURED first, not assumed: three camera-off runs; the noise floor is the largest distance
		// between any two of them (0 = deterministic, then the comparison is exact). The camera run must be within that floor of EVERY
		// camera-off run (the floor is the derived tolerance: a separate session may not move the shared stream more than the engine
		// moves itself between identical runs).
		// Fails on the base: with the camera consuming the base ran the shared stream UNHINTED (the camera setting governed every pair),
		// so its pairs differ from the hinted camera-off runs (the R1 slow-pan bias +0.036 -> +0.464 px).
		// Negative control: the same frames with the everyday hints off (SetTemporalHints(Other, false)) must be FURTHER from the
		// camera-off runs than the noise floor: proof that the comparison sees a hints change at all.
		BEGIN_TEST_METHOD_ATTRIBUTE(TheSharedStreamIsBitIdenticalWithAndWithoutTheCameraOnHardware)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TheSharedStreamIsBitIdenticalWithAndWithoutTheCameraOnHardware)
		{
			using namespace NvofCameraStream;
			const char* test = "TheSharedStreamIsBitIdenticalWithAndWithoutTheCameraOnHardware";
			CComPtr<IDXGIAdapter1> nvidia;
			CComPtr<ID3D11Device> device;
			if (!NvidiaDeviceOrSkip(test, nvidia, device))
				return;
			SessionsResetGuard sessionsGuard;
			VramUsersResetGuard vramGuard;
			const Pan pan(1280, 720, 6, 2, 1212u);
			constexpr int N = 16;

			SharedPairs off[3];
			for (SharedPairs& run : off)
			{
				run = RunSharedPairs(device, pan, false, true, N);
				if (run.engineMissing)
				{
					SkipMissing(test, "optical flow engine missing: " + run.error);
					return;
				}
			}
			uint64_t noise = 0;
			for (int a = 0; a < 3; ++a)
				for (int b = a + 1; b < 3; ++b)
				{
					const RunDistance d = Distance(off[a], off[b]);
					Assert::IsFalse(d.layout, L"identical camera-off runs publish the same pair layout");
					noise = (std::max)(noise, d.differing);
				}
			char line[256];
			std::snprintf(line, sizeof(line), "NVOF run-to-run: %s (largest distance between three camera-off runs: %llu elements)\n",
				noise == 0 ? "deterministic, exact comparison" : "NOT deterministic, the measured floor is the tolerance",
				static_cast<unsigned long long>(noise));
			Logger::WriteMessage(line);

			const SharedPairs camera = RunSharedPairs(device, pan, true, true, N);
			Assert::IsFalse(camera.engineMissing, L"the engine ran in the camera-off runs, so it must run here");
			for (int a = 0; a < 3; ++a)
			{
				const RunDistance d = Distance(camera, off[a]);
				Assert::IsFalse(d.layout, L"the camera run publishes the same shared pair layout");
				Assert::IsTrue(d.differing <= noise, Wide("the camera run moved the shared stream: " + std::to_string(d.differing) +
					" of " + std::to_string(d.compared) + " elements differ from camera-off run " + std::to_string(a) + " (floor " +
					std::to_string(noise) + ")").c_str());
			}

			const SharedPairs unhinted = RunSharedPairs(device, pan, false, false, N);
			Assert::IsFalse(unhinted.engineMissing);
			for (int a = 0; a < 3; ++a)
			{
				const RunDistance d = Distance(unhinted, off[a]);
				Assert::IsTrue(d.layout || d.differing > noise, Wide("negative control: hints off must be seen (" + std::to_string(d.differing) +
					" differing elements, floor " + std::to_string(noise) + ")").c_str());
			}
		}

		// Red D (hardware): with the camera consuming, exactly one Engine and at most one Camera session are open on the GPU after every
		// pair, the guard counts no violation, and both close with the producer; with the camera off (the default) no camera session
		// opens and no camera run happens (no extra work). The cost of the camera stream is logged for the record: per-pair shared engine
		// ms (Stats::pairMsSum / pairs) and wall ms per pair, camera on vs camera off, on the same frames.
		// Fails on the base: the base opened no camera session (Peak(Camera) == 0, cameraPairs 0); opening the camera stream as a second
		// SessionKind::Engine would have been counted as a violation.
		// Negative control: the camera-off run (mostCamera == 0, cameraPairs == 0).
		BEGIN_TEST_METHOD_ATTRIBUTE(OneEngineAndAtMostOneCameraSessionAndTheCameraCostIsLogged)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OneEngineAndAtMostOneCameraSessionAndTheCameraCostIsLogged)
		{
			using namespace NvofCameraStream;
			using NvOpticalFlow::Sessions;
			using NvOpticalFlow::SessionKind;
			const char* test = "OneEngineAndAtMostOneCameraSessionAndTheCameraCostIsLogged";
			CComPtr<IDXGIAdapter1> nvidia;
			CComPtr<ID3D11Device> device;
			if (!NvidiaDeviceOrSkip(test, nvidia, device))
				return;
			const uint64_t gpu = Sessions::AdapterKey(device);
			Assert::IsTrue(gpu != Sessions::kUnknownAdapterKey, L"the adapter key");
			SessionsResetGuard sessionsGuard;
			VramUsersResetGuard vramGuard;
			const Pan pan(1920, 1080, 8, 4, 1717u);
			constexpr int N = 16;

			const StreamRun on = RunStream(device, gpu, pan, true, false, N);
			if (on.engineMissing)
			{
				SkipMissing(test, "optical flow engine missing: " + on.error);
				return;
			}
			Assert::IsTrue(on.session == CameraState::Open, Wide("camera session: " + on.sessionError).c_str());
			Assert::AreEqual(1, on.mostEngine, L"exactly one Engine session throughout");
			Assert::IsTrue(on.mostCamera <= 1, L"at most one Camera session throughout");
			Assert::AreEqual(1, Sessions::Peak(SessionKind::Camera, gpu), L"the camera session did open, once at a time");
			Assert::AreEqual(1, Sessions::Peak(SessionKind::Engine, gpu));
			Assert::AreEqual<unsigned long long>(0, Sessions::Violations(), L"Engine + Camera is not a violation; no second of either");
			Assert::AreEqual(0, on.engineAfterStop, L"the engine closes with the producer");
			Assert::AreEqual(0, on.cameraAfterStop, L"the camera session closes with the producer");

			const StreamRun off = RunStream(device, gpu, pan, false, false, N);
			Assert::AreEqual(1, off.mostEngine);
			Assert::AreEqual(0, off.mostCamera, L"negative control: camera off opens no camera session");
			Assert::AreEqual(0ull, off.stats.cameraPairs, L"camera off: no camera runs (no extra work)");
			Assert::IsTrue(off.session == CameraState::NotWanted);
			Assert::AreEqual<unsigned long long>(0, Sessions::Violations());

			const auto perPair = [](const StreamRun& r) { return r.stats.pairs ? r.stats.pairMsSum / static_cast<double>(r.stats.pairs) : 0.0; };
			// The camera session's own time per run (Stats::cameraPairMsSum / cameraPairs), logged for the record (no bar: a measurement).
			const double cameraPerPair = on.stats.cameraPairs ? on.stats.cameraPairMsSum / static_cast<double>(on.stats.cameraPairs) : 0.0;
			Assert::IsTrue(on.stats.cameraPairMsSum > 0.0, L"the camera session's own time is measured");
			Assert::AreEqual(0.0, off.stats.cameraPairMsSum, L"negative control: camera off, no camera session time");
			char line[512];
			std::snprintf(line, sizeof(line),
				"NVOF session cost 1920x1080 (engine half size), %d pairs: camera session %.3f ms/pair (%llu runs); camera ON shared engine "
				"%.3f ms/pair (last %.3f), wall %.3f ms/pair; camera OFF shared engine %.3f ms/pair (last %.3f), wall %.3f ms/pair\n",
				N, cameraPerPair, on.stats.cameraPairs, perPair(on), on.stats.lastPairMs, on.wallMsPerPair, perPair(off),
				off.stats.lastPairMs, off.wallMsPerPair);
			Logger::WriteMessage(line);
		}

		// Spec 2 + 5 (hardware): the camera session is closed when the camera stops consuming (the shared engine stays), and while it is
		// open its rings are declared to the VRAM governor as a SHEDDABLE user (kUserNvofCamera, not the producer's fixed T0), withdrawn on
		// close. The session closes at the worker's NEXT pair after the camera stops consuming, so pairs are run before the close is checked.
		// Bar: the camera engine's own flow + cost textures for both directions, exactly gridW * gridH * 2 * (4 B flow + 1 B cost)
		// (NvOpticalFlow FlowFormat R16G16_SINT, CostFormat R8_UINT; it reuses the shared luma inputs, so no input bytes are required).
		// Fails on the base: no camera session ever opened (the wait for Open fails) and no sheddable optical-flow user was declared.
		// Negative control: after the camera stops, no camera session, no sheddable user, and the camera counter stops.
		BEGIN_TEST_METHOD_ATTRIBUTE(TheCameraSessionClosesWhenTheCameraStopsAndItsRingIsSheddable)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TheCameraSessionClosesWhenTheCameraStopsAndItsRingIsSheddable)
		{
			using namespace NvofCameraStream;
			using NvOpticalFlow::Sessions;
			using NvOpticalFlow::SessionKind;
			const char* test = "TheCameraSessionClosesWhenTheCameraStopsAndItsRingIsSheddable";
			CComPtr<IDXGIAdapter1> nvidia;
			CComPtr<ID3D11Device> device;
			if (!NvidiaDeviceOrSkip(test, nvidia, device))
				return;
			const uint64_t gpu = Sessions::AdapterKey(device);
			SessionsResetGuard sessionsGuard;
			VramUsersResetGuard vramGuard;
			VpSkeleton::VramUsers& users = VpSkeleton::VramUsers::Instance();
			const Pan pan(1280, 720, 6, 2, 31337u);
			const auto sheddableHeld = [&users]() {
				const VpSkeleton::VramUsers::Snapshot s = users.Take();
				uint64_t held = 0;
				for (const VpSkeleton::VramUser& u : s.users)
				{
					if (u.id != VpSkeleton::kUserNvofCamera)
						continue;
					// Sheddable (spec 5): below the shared engine's fixed T0, with a shed level of 0 bytes.
					Assert::IsTrue(u.tier != VpSkeleton::Tier::T0 && u.levels.size() >= 2 && u.levels.back() == 0,
						L"the camera ring is a sheddable user, never the producer's protected fixed T0");
					for (const auto& h : s.heldById)
						if (h.first == u.id)
							held += h.second;
				}
				return held;
			};

			Producer producer;
			producer.SetTemporalHints(Producer::HintConsumer::Camera, false);
			producer.SetCameraConsumes(true);
			Assert::IsTrue(producer.Start(device, NvOpticalFlow::Preset::Slow), L"producer started");
			producer.Submit(1, 1, pan.Frame(0));
			uint64_t next = 2;
			int gridW = 0, gridH = 0;
			const auto runPairs = [&](int count) {
				for (int k = 0; k < count; ++k, ++next)
				{
					producer.Submit(next, 1, pan.Frame(static_cast<int>(next) - 1));
					const MotionAhead::FlowPtr flow = WaitPair(producer, next - 1, next);
					if (!flow)
						return false;
					gridW = flow->gridW;
					gridH = flow->gridH;
				}
				return true;
			};
			if (!runPairs(6))
			{
				const std::string err = producer.Error();
				producer.Stop();
				if (next == 2 && EngineMissing(err))
				{
					SkipMissing(test, "optical flow engine missing: " + err);
					return;
				}
				Assert::Fail(Wide("pairs were not produced: " + err).c_str());
			}
			Assert::IsTrue(WaitUntil([&] { return producer.CameraSession() == CameraState::Open; }, 3000),
				Wide(std::string("camera session ") + StateName(producer.CameraSession()) + ": " + producer.CameraSessionError()).c_str());
			Assert::AreEqual(1, Sessions::Open(SessionKind::Camera, gpu), L"camera consuming: its session is open");
			// The camera session's own textures: per direction one flow (R16G16_SINT, 4 B) and one cost (R8_UINT, 1 B) texel per cell,
			// two directions = 2 x grid x 5 B; the luma inputs are the shared engine's (spec 2), so nothing else is the camera's.
			const uint64_t ring = static_cast<uint64_t>(gridW) * static_cast<uint64_t>(gridH) * (2u * (4u + 1u));
			Assert::IsTrue(ring > 0);
			const uint64_t openHeld = sheddableHeld();
			Assert::AreEqual<uint64_t>(ring, openHeld, Wide("the camera ring held by kUserNvofCamera (held " + std::to_string(openHeld) +
				", derived " + std::to_string(ring) + ")").c_str());
			Assert::IsTrue(users.Take().unpopulated.empty(), L"no active optical-flow user is undeclared");

			producer.SetCameraConsumes(false);
			Assert::IsTrue(runPairs(4), Wide("shared pairs after the camera stopped: " + producer.Error()).c_str());
			Assert::IsTrue(WaitUntil([&] { return Sessions::Open(SessionKind::Camera, gpu) == 0; }, 3000), L"the camera session closed");
			Assert::IsTrue(producer.CameraSession() == CameraState::NotWanted, L"camera stopped: not wanted");
			Assert::AreEqual(1, Sessions::Open(SessionKind::Engine, gpu), L"the shared engine stays open");
			Assert::AreEqual<uint64_t>(0, sheddableHeld(), L"negative control: the camera ring is withdrawn with its session");
			const unsigned long long cameraRuns = producer.GetStats().cameraPairs;
			Assert::IsTrue(runPairs(3), L"more shared pairs");
			Assert::AreEqual(cameraRuns, producer.GetStats().cameraPairs, L"no camera runs while the camera is idle");
			producer.Stop();
			Assert::AreEqual(0, Sessions::Open(SessionKind::Engine, gpu));
			Assert::AreEqual<unsigned long long>(0, Sessions::Violations());
		}

		// Red C (CPU, real VectorEngine wiring over a StartForTest producer, whose camera session is simulated: Open at once unless a
		// seam forces it to fail): the camera fit wants the stream and the session open is forced to fail (FailCameraSessionOpenForTest,
		// "forced by test"). In one UpdateVectorEngine that saw the failure (Failed before and after the call): CameraSession() == Failed,
		// the camera fit is gated (motionCameraGated), the NvofCameraSession entry is engaged naming CameraSessionError(); the shared
		// stream's pairs go on with the temporal hints (TestEngine::onPairContinuous reports the shared decision: continuous == true).
		// Fails on the base: no camera session existed (nothing to fail visibly), and with the camera consuming the base's shared
		// decision was unhinted (onPairContinuous(..., false) for every pair).
		// Negative control: no forced failure -> Open, not gated, no entry, shared pairs hinted.
		TEST_METHOD(AForcedCameraSessionFailureIsVisibleAndGatesOnlyTheCameraFit)
		{
			using namespace NvofCameraStream;
			CpuPhase forced;
			RunCpuPhase(Seam::OpenFails, forced);
			AssertVisibleFailure(forced, "forced by test");
			CpuPhase control;
			RunCpuPhase(Seam::None, control);
			AssertOpenControl(control);
		}

		// (a) Red C for the VRAM governor (CPU, as above): the camera session's rings are refused by the governor
		// (ForceCameraVramShortForTest): Failed with an error naming "video memory (VRAM)", the entry engaged with it, the camera fit
		// gated, the shared pairs go on hinted.
		// Fails on the base: no camera session, no VRAM declaration for it, nothing to refuse visibly; base shared pairs unhinted.
		// Negative control: no refusal -> Open, not gated, no entry.
		TEST_METHOD(AVramRefusalOfTheCameraSessionIsVisibleAndGatesOnlyTheCameraFit)
		{
			using namespace NvofCameraStream;
			CpuPhase refused;
			RunCpuPhase(Seam::VramShort, refused);
			AssertVisibleFailure(refused, "video memory (VRAM)");
			CpuPhase control;
			RunCpuPhase(Seam::None, control);
			AssertOpenControl(control);
		}

		// Red C (hardware, real wiring through VectorEngine::PlanProducer + UpdateVectorEngine over the real producer): the camera
		// session open is forced to fail. In one UpdateVectorEngine that saw the failure: Failed with "forced by test", the camera fit
		// gated, the NvofCameraSession entry engaged naming the error; the shared pairs go on, hinted (Stats::pairs / hintedPairs grow).
		// Fails on the base: no camera session existed, so nothing could fail visibly; the base camera fit consumed the shared stream
		// and switched its hints off (the shared hinted count would not grow).
		// Negative control (fresh engine, no seam): Open, not gated, no entry, camera stream unhinted while the shared one is hinted
		// (and the Ctrl+I hints text names the camera stream unhinted when shown).
		BEGIN_TEST_METHOD_ATTRIBUTE(AFailedCameraSessionIsVisibleAndOnlyTheCameraFitIsGated)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AFailedCameraSessionIsVisibleAndOnlyTheCameraFitIsGated)
		{
			RunHardwareSeamAndControl("AFailedCameraSessionIsVisibleAndOnlyTheCameraFitIsGated", NvofCameraStream::Seam::OpenFails, "forced by test");
		}

		// (a) Red C for the VRAM governor (hardware, as above): ForceCameraVramShortForTest -> Failed with "video memory (VRAM)" in the
		// error, gated, the entry visible, the shared pairs go on hinted. Fails on the base and negative control as above.
		BEGIN_TEST_METHOD_ATTRIBUTE(AVramRefusalOfTheCameraSessionIsVisibleOnHardware)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AVramRefusalOfTheCameraSessionIsVisibleOnHardware)
		{
			RunHardwareSeamAndControl("AVramRefusalOfTheCameraSessionIsVisibleOnHardware", NvofCameraStream::Seam::VramShort, "video memory (VRAM)");
		}

		// Round 3, rewritten for blue 90f54d2a4 (the camera seed is made by the matcher): the bridge's camera seed is the CAMERA flow
		// in the matcher's seed layout. The real path, as the renderer's estimate (VectorEngineEstimate.inl) drives it: the producer
		// runs through VectorEngine::PlanProducer with the camera fit wanted (Flow::camera rides with each P2 pair); a real MotionWarp
		// behind EstimateState (the engine's IMatcherView) gets SetExternalFlow(pair), SetExternalCameraFlow(pair->camera) and
		// SetCameraSeedWanted(producer->CameraConsumes()), and VectorEngine::Estimate runs its Estimate. Then, for that pair:
		//  - CameraSeedFieldOf(pairTo) is true with fwd / bwd non-null and pairFrom / pairTo of the pair; layout preconditions asserted
		//    (720 lines: no halving, scaleToSourcePx 2, blockSize 16, one texel per 8 half-size px);
		//  - at sampled texels its vectors equal Flow::camera's readback converted by the SHARED seed's law, re-derived here from the
		//    matcher's OF_TO_SEARCH_BODY (DejudderWarp.cpp): the per-component median of the 2 x 2 engine cells 2b + (k & 1, k >> 1)
		//    (clamped), the mean of the middle two, S10.5 / 32 = half-size px; a median beyond the searches' reach is (0, 0) with SAD
		//    1e4. Tolerance = the texture's precision (|v| x 2^-11 for 16-bit floats, exact for 32-bit). Bar: the pan is (3, 1) half-size
		//    px per frame, far inside any reach, so at least half the sampled texels are the accepted branch;
		//  - the camera seed is NOT the shared seed (other textures) and differs from it somewhere (hinted vs unhinted flows);
		//  - VRAM: kUserNvofCamera is sheddable and holds its ring (2 x grid x 5 B) plus both seed textures.
		// (b) After the camera stops consuming: the session closes at the producer's next pair, the next Estimate (SetCameraSeedWanted
		// false) frees the camera seed textures, and kUserNvofCamera holds 0 B; CameraSeedFieldOf answers false while the shared
		// SeedFieldOf still answers for the same live pair (negative control: the camera never falls back to the shared seed).
		// Fails on the base: no camera stream, no CameraSeedFieldOf; the bridge read the shared, hinted seed.
		BEGIN_TEST_METHOD_ATTRIBUTE(CameraSeedIsTheCameraFlowInTheSeedLayoutOnHardware)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraSeedIsTheCameraFlowInTheSeedLayoutOnHardware)
		{
			using namespace NvofCameraStream;
			const char* test = "CameraSeedIsTheCameraFlowInTheSeedLayoutOnHardware";
			CComPtr<IDXGIAdapter1> nvidia;
			CComPtr<ID3D11Device> device;
			if (!NvidiaDeviceOrSkip(test, nvidia, device))
				return;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu plgpu = fixture.Gpu();
			pl_d3d11 d3dFixture = pl_d3d11_get(plgpu);
			Assert::IsTrue(d3dFixture && d3dFixture->device &&
				NvOpticalFlow::Sessions::AdapterKey(d3dFixture->device) == NvOpticalFlow::Sessions::AdapterKey(device),
				L"the libplacebo fixture device is not on the NVIDIA adapter (VP_TEST_GPU=hardware, VP_TEST_ADAPTER=NVIDIA)");
			SessionsResetGuard sessionsGuard;
			VramUsersResetGuard vramGuard;
			VpSkeleton::VramUsers& users = VpSkeleton::VramUsers::Instance();
			const Pan pan(1280, 720, 6, 2, 2024u);

			VpMotion::VectorEngine engine;
			VpMotion::EstimateState<int> state(engine);   // the engine's IMatcherView over the real matcher (binds itself)
			Dejudder::Settings settings = DejudderTestSettings();
			settings.opticalFlow = true;
			settings.opticalFlowCandidate = true;
			settings.opticalFlowSeed = true;
			settings.estCandidates = true;
			// Both engine-weight inputs off (explicitly, independent of their defaults): the matcher then creates no weight texture
			// (MotionWarp::UploadEngineWeights returns before creating its R32F blocks texture), so the camera weight texture holds
			// nothing and the VRAM total below is exact.
			settings.opticalFlowCostTrust = false;
			settings.opticalFlowFbCheck = false;
			state.dejudder.reset(new Dejudder::MotionWarp(fixture.Log(), plgpu, settings));
			Dejudder::MotionWarp& warp = *state.dejudder;

			std::atomic<bool> lowLatency{ false };
			std::atomic<size_t> queued{ 8 };
			VpMotion::VectorEngine::ProducerInputs pin;
			pin.lowLatency = &lowLatency;
			pin.queuedFutureFrames = &queued;
			pin.opticalFlow = true;
			pin.motionAheadFrames = 4;
			pin.generalRateFixes = true;
			pin.sourceHz = 24.0;
			pin.gpu = plgpu;
			pin.dejudderPresent = true;
			pin.dejudderCanEngage = true;
			pin.dejudderEstimating = true;
			VectorDemand::Input in;
			VpMotion::VectorEngine::UpdateFacts facts;
			CameraWantedInputs(engine, in, facts);
			RecordingHost host;
			std::shared_ptr<Producer> producer;
			uint64_t submitted = 0;
			bool skipped = false;
			// Frames 1..frames through the plan (one 24p period each); the producer's pairs land in P2.
			const auto drive = [&](uint64_t from, uint64_t frames) {
				for (uint64_t n = from; n < from + frames; ++n)
				{
					engine.PlanProducer(pin);
					producer = engine.LoopProducer();
					if (!producer)
					{
						skipped = EngineMissing(engine.motionProducerStartError);
						if (!skipped)
							Assert::Fail(Wide("the producer did not start: " + engine.motionProducerStartError).c_str());
						return;
					}
					producer->SetTemporalHints(Producer::HintConsumer::Camera, false);
					engine.UpdateVectorEngine(in, facts, host);
					const int depth = engine.motionAheadDepth.load(std::memory_order_acquire);
					while (depth > 0 && submitted < n + static_cast<uint64_t>(depth))
					{
						++submitted;
						producer->Submit(submitted, engine.motionValidity.StreamGeneration(), pan.Frame(static_cast<int>(submitted)));
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(42));
				}
			};
			// The matcher's planes of source frame `seq` (the producer was handed pan.Frame(seq)), as the de-judder uploads them.
			const auto planesOf = [&](uint64_t seq, DejudderGpuPlanes& out) {
				const int index = static_cast<int>(seq);
				UploadDejudderFrame(plgpu, MakeDejudderFrame(pan.W, pan.H,
					[&](int x, int y) { return static_cast<uint16_t>(pan.LumaAt(index, x, y) << 8); },
					[](int, int, int) { return static_cast<uint16_t>(32768); }), out);
			};
			// One estimate of the pair (to - 1, to) exactly as VectorEngineEstimate.inl hands it over.
			const auto estimate = [&](uint64_t to, const MotionAhead::FlowPtr& pair) {
				DejudderGpuPlanes pa, pb;
				planesOf(to - 1, pa);
				planesOf(to, pb);
				warp.SetExternalFlow(pair);
				warp.SetExternalCameraFlow(pair->camera);
				warp.SetCameraSeedWanted(producer && producer->CameraConsumes());
				const bool done = engine.Estimate(to - 1, to, false, 24.0, engine.motionValidity.Epoch(), false, warp,
					[&]() { return warp.Estimate(pa.planes, pb.planes); }, [](const FallbackCatalog::Decision&) {});
				if (done)
					state.dejudderLiveFieldFrom = to - 1;
				return done;
			};
			const auto newestPair = [&](bool wantCamera, uint64_t& to) {
				for (uint64_t t = submitted; t >= 2; --t)
				{
					const MotionAhead::FlowPtr pair = engine.P2().Find(t - 1, t);
					if (pair && (!wantCamera || pair->camera))
					{
						to = t;
						return pair;
					}
				}
				return MotionAhead::FlowPtr();
			};

			drive(1, 48);
			if (skipped || (producer && producer->GetStats().pairs == 0 && EngineMissing(producer->Error())))
			{
				SkipMissing(test, "optical flow engine missing");
				return;
			}
			Assert::IsTrue(producer->CameraConsumes(), L"the camera fit consumes the stream");
			uint64_t to = 0;
			const MotionAhead::FlowPtr pair = newestPair(true, to);
			Assert::IsTrue(pair != nullptr && pair->camera != nullptr, L"a P2 pair carries its camera flow");
			Assert::IsTrue(estimate(to, pair), Wide("the matcher's estimate: " + warp.LastError()).c_str());
			Assert::IsTrue(warp.ExternalFlowUsed(), L"the shared pair fed the matcher (size or device mismatch otherwise)");

			VpMotion::SeedField seed, shared;
			Assert::IsTrue(engine.CameraSeedFieldOf(to, seed), L"the served pair has a camera seed");
			Assert::IsTrue(engine.SeedFieldOf(to, shared), L"premise: the shared seed of the same estimate");
			const MotionAhead::Flow& cam = *pair->camera;
			Assert::IsTrue(seed.fwd != nullptr && seed.bwd != nullptr, L"both camera seed textures");
			Assert::IsTrue(seed.fwd != shared.fwd && seed.bwd != shared.bwd, L"the camera seed is its own textures, never the shared seed");
			Assert::AreEqual<uint64_t>(to - 1, seed.pairFrom, L"the camera pair's first frame");
			Assert::AreEqual<uint64_t>(to, seed.pairTo, L"the camera pair's second frame");
			Assert::AreEqual(640, cam.halfW, L"the camera flow is at the half size");
			Assert::AreEqual(2.0f, seed.scaleToSourcePx, L"no halving at 720 lines: seed px = half-size px");
			Assert::AreEqual(16, seed.blockSize);
			Assert::AreEqual((cam.halfW + 7) / 8, seed.gridW, L"one texel per 8 half-size px");
			Assert::AreEqual((cam.halfH + 7) / 8, seed.gridH);

			int accepted = 0, sampled = 0;
			bool differsFromShared = false;
			for (int dir = 0; dir < 2; ++dir)
			{
				const pl_tex tex = dir == 0 ? seed.fwd : seed.bwd;
				const std::vector<float> texels = DownloadRgbaFloat(plgpu, tex);
				const std::vector<float> sharedTexels = DownloadRgbaFloat(plgpu, dir == 0 ? shared.fwd : shared.bwd);
				const bool half = tex->params.format->component_depth[0] <= 16;
				const std::vector<int16_t>& field = dir == 0 ? cam.forward : cam.backward;
				for (int by = 1; by < seed.gridH; by += 7)
					for (int bx = 1; bx < seed.gridW; bx += 7)
					{
						float v[2] = {};
						for (int c = 0; c < 2; ++c)
						{
							float s[4];
							for (int k = 0; k < 4; ++k)
							{
								const int cx = (std::min)(bx * 2 + (k & 1), cam.gridW - 1);
								const int cy = (std::min)(by * 2 + (k >> 1), cam.gridH - 1);
								s[k] = static_cast<float>(field[(static_cast<size_t>(cy) * cam.gridW + cx) * 2 + c]) / 32.0f;
							}
							const float lo = (std::min)((std::min)(s[0], s[1]), (std::min)(s[2], s[3]));
							const float hi = (std::max)((std::max)(s[0], s[1]), (std::max)(s[2], s[3]));
							v[c] = (s[0] + s[1] + s[2] + s[3] - lo - hi) * 0.5f;
						}
						const size_t at = (static_cast<size_t>(by) * tex->params.w + bx) * 4;
						const float* t = &texels[at];
						differsFromShared = differsFromShared || t[0] != sharedTexels[at] || t[1] != sharedTexels[at + 1];
						++sampled;
						if (t[2] >= 1e4f)
						{
							Assert::IsTrue(t[0] == 0.0f && t[1] == 0.0f, L"a reach-rejected texel is (0, 0)");
							continue;
						}
						++accepted;
						for (int c = 0; c < 2; ++c)
						{
							const float tol = half ? std::fabs(v[c]) * std::ldexp(1.0f, -11) + 1e-7f : 1e-6f;
							Assert::IsTrue(std::fabs(t[c] - v[c]) <= tol, Wide("camera seed texel (" + std::to_string(bx) + ", " +
								std::to_string(by) + ") dir " + std::to_string(dir) + " comp " + std::to_string(c) + ": " + std::to_string(t[c]) +
								" vs the camera flow's " + std::to_string(v[c])).c_str());
						}
					}
			}
			Assert::IsTrue(sampled > 0 && accepted * 2 >= sampled, L"most sampled texels carry the pan (accepted branch)");
			// Informational only (hinted and unhinted flows of a clean pan may coincide on the sampled texels): logged, not asserted.
			Logger::WriteMessage(differsFromShared ? "camera seed differs from the shared seed on the sampled texels\n"
				: "camera seed equals the shared seed on the sampled texels (clean pan)\n");

			// VRAM: kUserNvofCamera is a sheddable user holding, while the camera seed is made: the producer's camera ring (flow + cost,
			// both directions: 2 x grid x (4 + 1) B), the two camera seed textures (read above: w x h x texel size each), and the
			// matcher's two uploaded camera flow fields (the engine's flow layout at the engine grid: NvOpticalFlow::Engine::FlowFormat()
			// R16G16_SINT, 4 B per 4 x 4 half-size px cell, gridW x gridH each). The camera weight texture is absent here (both weight
			// inputs off, see the settings above), so the total is exact; it is never below ring + seed textures.
			const uint64_t grid = static_cast<uint64_t>(cam.gridW) * static_cast<uint64_t>(cam.gridH);
			const uint64_t ring = grid * (2u * (4u + 1u));
			const uint64_t seedBytes = 2u * static_cast<uint64_t>(seed.fwd->params.w) * seed.fwd->params.h * seed.fwd->params.format->texel_size;
			Assert::IsTrue(NvOpticalFlow::Engine::FlowFormat() == DXGI_FORMAT_R16G16_SINT, L"premise: the engine flow texel is 4 B");
			const uint64_t camFlowBytes = 2u * grid * 4u;
			const auto cameraHeld = [&users](bool& sheddable) {
				const VpSkeleton::VramUsers::Snapshot s = users.Take();
				uint64_t held = 0;
				sheddable = true;
				for (const VpSkeleton::VramUser& u : s.users)
					if (u.id == VpSkeleton::kUserNvofCamera)
						sheddable = u.tier != VpSkeleton::Tier::T0 && u.levels.size() >= 2 && u.levels.back() == 0;
				for (const auto& h : s.heldById)
					if (h.first == VpSkeleton::kUserNvofCamera)
						held += h.second;
				return held;
			};
			bool sheddable = false;
			const uint64_t openHeld = cameraHeld(sheddable);
			Assert::IsTrue(sheddable, L"kUserNvofCamera is sheddable, never the producer's fixed T0");
			Assert::IsTrue(openHeld >= ring + seedBytes, Wide("kUserNvofCamera holds at least the ring + the camera seed textures (" +
				std::to_string(openHeld) + " < " + std::to_string(ring + seedBytes) + " B)").c_str());
			Assert::AreEqual<uint64_t>(ring + seedBytes + camFlowBytes, openHeld, Wide("kUserNvofCamera holds the ring + the camera seed "
				"textures + the uploaded camera flow fields (derived " + std::to_string(ring + seedBytes + camFlowBytes) + " B)").c_str());
			Assert::IsTrue(users.Take().unpopulated.empty(), L"no active user is undeclared");

			// (b) The camera stops: the session closes at the producer's next pair; the next Estimate frees the camera seed.
			engine.SetCameraFitWanted(false);
			drive(49, 12);
			Assert::IsFalse(skipped);
			Assert::IsFalse(producer->CameraConsumes(), L"the camera fit no longer consumes");
			Assert::IsTrue(WaitUntil([] { return NvOpticalFlow::Sessions::Open(NvOpticalFlow::SessionKind::Camera, 0) == 0; }, 3000),
				L"the camera session closed");
			uint64_t to2 = 0;
			const MotionAhead::FlowPtr pair2 = newestPair(false, to2);
			Assert::IsTrue(pair2 != nullptr, L"shared pairs go on");
			Assert::IsTrue(estimate(to2, pair2), Wide("the estimate after the camera stopped: " + warp.LastError()).c_str());
			Assert::AreEqual<uint64_t>(0, cameraHeld(sheddable), L"the camera ring and seed textures are withdrawn (kUserNvofCamera 0 B)");
			VpMotion::SeedField none, stillShared;
			Assert::IsTrue(engine.SeedFieldOf(to2, stillShared), L"premise: the shared seed answers for the live pair");
			Assert::IsFalse(engine.CameraSeedFieldOf(to2, none), L"negative control: no camera seed, never the shared one");
			Assert::IsTrue(none.fwd == nullptr && none.bwd == nullptr);
		}

		// (c) A camera-seed error with the session Open (blue 90f54d2a4: IMatcherView::LiveCameraSeedError, folded by
		// VectorEngine::UpdateVectorEngine) is shown on the NvofCameraSession entry as "the camera seed could not be made: <why>",
		// WITHOUT gating the camera fit (the session itself works). CPU: a StartForTest producer (simulated session, Open) and a fake
		// matcher view whose only answer is the seed error.
		// Fails on the base: no camera session, no camera seed and no entry: a camera seed that cannot be made was silent.
		// Negative control: the same view with an empty error -> the entry is never engaged, the camera fit is not gated.
		TEST_METHOD(ACameraSeedErrorIsShownWithoutGatingTheCameraFit)
		{
			using namespace NvofCameraStream;
			struct SeedErrorView : VpMotion::IMatcherView
			{
				std::string error;
				pl_tex LiveField() const override { return nullptr; }
				uint64_t LiveFieldFrom() const override { return 0; }
				bool MatcherGlobalFromEngine() const override { return false; }
				std::string LiveCameraSeedError() const override { return error; }
			};
			const std::string why = "the camera flow's size does not fit the search (forced by this test)";
			const auto run = [&](const std::string& error, EnginePhase& ph) {
				auto producer = std::make_shared<Producer>();
				auto seam = std::make_shared<Producer::TestEngine>();
				seam->job = [](uint64_t, uint64_t) { return true; };
				Assert::IsTrue(producer->StartForTest(seam), L"test producer started");
				VpMotion::VectorEngine engine;
				SeedErrorView view;
				view.error = error;
				engine.BindMatcher(&view);
				engine.PublishProducer(producer);
				VectorDemand::Input in;
				VpMotion::VectorEngine::UpdateFacts facts;
				CameraWantedInputs(engine, in, facts);
				for (uint64_t seq = 1; seq <= 8; ++seq)
				{
					engine.UpdateVectorEngine(in, facts, ph.host);
					producer->Submit(seq, 1, AnalysisLumaSource());
					WaitUntil([&] { return producer->CameraSession() == CameraState::Open; }, 500);
				}
				engine.UpdateVectorEngine(in, facts, ph.host);
				EndPhase(engine, *producer, ph);
				producer->Stop();
				engine.PublishProducer(nullptr);
				engine.BindMatcher(nullptr);
			};
			EnginePhase failed;
			run(why, failed);
			Assert::IsTrue(failed.endState == CameraState::Open, L"premise: the camera session itself is open");
			const FallbackCatalog::Decision* d = failed.host.Last(CameraEntryId());
			Assert::IsTrue(d != nullptr && d->engaged, L"the camera seed error is shown (never silent)");
			Assert::IsTrue(d->reason.find("the camera seed could not be made: " + why) != std::string::npos, Wide("names it: " + d->reason).c_str());
			Assert::IsFalse(failed.endGated, L"the camera fit is not gated by a seed error");

			EnginePhase clean;
			run(std::string(), clean);
			Assert::IsTrue(clean.endState == CameraState::Open);
			Assert::IsFalse(clean.entryEverEngaged, L"negative control: no error, no entry");
			Assert::IsFalse(clean.endGated);
		}

		// RA1-M2 (hardware): with the camera session open vs closed on synthetic frames, verify shared StageSample
		// timings stay finite and well-formed, cameraPairs advances cleanly, and EnsureSize (resolution changes) +
		// Stop / Start restart cycles clean up camEventQuery and sessions with zero leaks or violations.
		BEGIN_TEST_METHOD_ATTRIBUTE(CameraTimingDecoupledAndQueryLifecycleCleanAcrossResizeAndRestart)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraTimingDecoupledAndQueryLifecycleCleanAcrossResizeAndRestart)
		{
			using namespace NvofCameraStream;
			using NvOpticalFlow::Sessions;
			using NvOpticalFlow::SessionKind;
			const char* test = "CameraTimingDecoupledAndQueryLifecycleCleanAcrossResizeAndRestart";
			CComPtr<IDXGIAdapter1> nvidia;
			CComPtr<ID3D11Device> device;
			if (!NvidiaDeviceOrSkip(test, nvidia, device))
				return;
			const uint64_t gpu = Sessions::AdapterKey(device);
			Assert::IsTrue(gpu != Sessions::kUnknownAdapterKey, L"valid NVIDIA adapter key");
			SessionsResetGuard sessionsGuard;
			VramUsersResetGuard vramGuard;
			VpSkeleton::VramUsers& users = VpSkeleton::VramUsers::Instance();

			struct ProducerStopGuard
			{
				Producer& prod;
				explicit ProducerStopGuard(Producer& p) : prod(p) {}
				~ProducerStopGuard() { prod.Stop(); }
				ProducerStopGuard(const ProducerStopGuard&) = delete;
				ProducerStopGuard& operator=(const ProducerStopGuard&) = delete;
			};

			auto vramHeldFor = [&users](uint16_t userId) -> uint64_t {
				const VpSkeleton::VramUsers::Snapshot snap = users.Take();
				uint64_t total = 0;
				for (const auto& h : snap.heldById)
					if (h.first == userId)
						total += h.second;
				return total;
			};

			auto checkStage = [](const Producer::StageSample& st) {
				Assert::IsTrue(std::isfinite(st.engineMs) && st.engineMs >= 0.0, L"shared engineMs finite and non-negative");
				Assert::IsTrue(std::isfinite(st.mapMs) && st.mapMs >= 0.0, L"shared mapMs finite and non-negative");
				Assert::IsTrue(std::isfinite(st.serviceMs) && st.serviceMs >= st.engineMs + st.mapMs - 1e-9,
					L"shared serviceMs covers shared engineMs + mapMs");
				Assert::IsTrue(std::isfinite(st.submitToPublishMs) && st.submitToPublishMs >= 0.0);
			};

			const Pan pan720(1280, 720, 6, 2, 5150u);
			const Pan pan540(960, 540, 4, 2, 6260u);
			const Pan pan720Again(1280, 720, 6, 2, 7370u);

			auto drivePairs = [&](Producer& prod, const Pan& pan, uint64_t gen, int count, bool expectCamera, bool& engineMissing) {
				prod.Submit(1, gen, pan.Frame(0));
				int cameraAttached = 0;
				for (int i = 1; i <= count; ++i)
				{
					const uint64_t from = static_cast<uint64_t>(i);
					const uint64_t to = from + 1;
					prod.Submit(to, gen, pan.Frame(i));
					const MotionAhead::FlowPtr flow = WaitPair(prod, from, to);
					if (!flow)
					{
						const std::string err = prod.Error();
						engineMissing = (gen == 1 && i == 1 && EngineMissing(err));
						if (!engineMissing)
							Assert::Fail(Wide("pair " + std::to_string(i) + " gen " + std::to_string(gen) + " failed: " + err).c_str());
						return 0;
					}
					if (expectCamera)
					{
						if (flow->camera)
						{
							++cameraAttached;
							const size_t cells = static_cast<size_t>(flow->camera->gridW) * static_cast<size_t>(flow->camera->gridH);
							Assert::IsTrue(cells > 0 && flow->camera->forward.size() == cells * 2u,
								L"camera flow payload matches its grid");
						}
					}
					else
					{
						Assert::IsTrue(flow->camera == nullptr, L"negative control: camera closed produces no camera flow");
					}
				}
				return cameraAttached;
			};

			// 1. Camera OPEN across initial 720p run, two EnsureSize resolution changes (720p -> 540p -> 720p),
			//    and a full Stop() + Start() restart cycle exercising camEventQuery release and recreation.
			{
				Producer prod;
				ProducerStopGuard guard(prod);
				prod.SetTemporalHints(Producer::HintConsumer::Camera, false);
				prod.SetTemporalHints(Producer::HintConsumer::Other, true);
				prod.SetCameraConsumes(true);
				Assert::IsTrue(prod.Start(device, NvOpticalFlow::Preset::Slow), L"producer started (camera open)");

				bool missing = false;
				const int camAttached1 = drivePairs(prod, pan720, 1, 6, true, missing);
				if (missing)
				{
					SkipMissing(test, "optical flow engine missing: " + prod.Error());
					return;
				}
				Assert::IsTrue(WaitUntil([&] {
					const Producer::Stats s = prod.GetStats();
					return s.pairs >= 6 && s.cameraPairs >= 5;
				}, 3000));
				Assert::IsTrue(prod.CameraSession() == CameraState::Open,
					Wide("phase 1 camera session: " + prod.CameraSessionError()).c_str());
				Assert::IsTrue(camAttached1 >= 5, L"camera flows attached to published pairs");
				const Producer::Stats st1 = prod.GetStats();
				checkStage(st1.lastStage);
				Assert::IsTrue(st1.stageCount >= 6, L"stage samples recorded");
				Assert::IsTrue(st1.cameraPairMsSum > 0.0, L"camera timing accumulated separately");
				Assert::AreEqual(0ull, st1.failures);

				// Resize to 960x540 (triggers EnsureSize releasing and recreating camEventQuery).
				const unsigned long long camBefore540 = st1.cameraPairs;
				drivePairs(prod, pan540, 2, 4, true, missing);
				Assert::IsFalse(missing);
				Assert::IsTrue(WaitUntil([&] {
					return prod.GetStats().cameraPairs >= camBefore540 + 3;
				}, 3000));
				Assert::IsTrue(prod.CameraSession() == CameraState::Open,
					Wide("540p resize camera session: " + prod.CameraSessionError()).c_str());
				const Producer::Stats st2 = prod.GetStats();
				checkStage(st2.lastStage);
				Assert::IsTrue(st2.cameraPairs >= camBefore540 + 3, L"cameraPairs advances cleanly after 720p -> 540p EnsureSize");
				Assert::AreEqual(0ull, st2.failures);
				Assert::AreEqual(1, Sessions::Open(SessionKind::Engine, gpu));
				Assert::AreEqual(1, Sessions::Open(SessionKind::Camera, gpu));
				Assert::AreEqual(0ull, Sessions::Violations());

				// Resize back to 1280x720 (second EnsureSize cycle).
				const unsigned long long camBefore720 = st2.cameraPairs;
				drivePairs(prod, pan720Again, 3, 4, true, missing);
				Assert::IsFalse(missing);
				Assert::IsTrue(WaitUntil([&] {
					return prod.GetStats().cameraPairs >= camBefore720 + 3;
				}, 3000));
				const Producer::Stats st3 = prod.GetStats();
				checkStage(st3.lastStage);
				Assert::IsTrue(st3.cameraPairs >= camBefore720 + 3, L"cameraPairs advances cleanly after 540p -> 720p EnsureSize");
				Assert::AreEqual(0ull, st3.failures);

				// Stop -> ReleaseEngine releases camEventQuery, sessions, and VRAM declarations cleanly.
				prod.Stop();
				Assert::AreEqual(0, Sessions::Open(SessionKind::Engine, gpu), L"engine session closed after Stop");
				Assert::AreEqual(0, Sessions::Open(SessionKind::Camera, gpu), L"camera session closed after Stop");
				Assert::AreEqual(0ull, Sessions::Violations());
				Assert::AreEqual<uint64_t>(0, vramHeldFor(VpSkeleton::kUserNvofProducer), L"producer VRAM withdrawn on Stop");
				Assert::AreEqual<uint64_t>(0, vramHeldFor(VpSkeleton::kUserNvofCamera), L"camera VRAM withdrawn on Stop");

				// Restart the same Producer instance and verify clean second lifecycle.
				prod.SetCameraConsumes(true);
				Assert::IsTrue(prod.Start(device, NvOpticalFlow::Preset::Slow), L"producer restarted cleanly");
				drivePairs(prod, pan720, 1, 4, true, missing);
				Assert::IsFalse(missing);
				Assert::IsTrue(WaitUntil([&] {
					const Producer::Stats s = prod.GetStats();
					return s.pairs >= 4 && s.cameraPairs >= 3;
				}, 3000));
				const Producer::Stats stRestart = prod.GetStats();
				checkStage(stRestart.lastStage);
				Assert::IsTrue(stRestart.cameraPairs >= 3, L"cameraPairs advances cleanly after Stop/Start restart");
				Assert::AreEqual(0ull, stRestart.failures);
				prod.Stop();
				Assert::AreEqual(0, Sessions::Open(SessionKind::Engine, gpu), L"engine session closed after restart Stop");
				Assert::AreEqual(0, Sessions::Open(SessionKind::Camera, gpu), L"camera session closed after restart Stop");
				Assert::AreEqual(0ull, Sessions::Violations());
				Assert::AreEqual<uint64_t>(0, vramHeldFor(VpSkeleton::kUserNvofProducer));
				Assert::AreEqual<uint64_t>(0, vramHeldFor(VpSkeleton::kUserNvofCamera));
			}

			// 2. Negative control: camera CLOSED on the exact same 720p frames -> zero cameraPairs / cameraPairMsSum,
			//    shared lastStage still populated and finite.
			{
				Producer off;
				ProducerStopGuard guard(off);
				off.SetTemporalHints(Producer::HintConsumer::Other, true);
				off.SetCameraConsumes(false);
				Assert::IsTrue(off.Start(device, NvOpticalFlow::Preset::Slow), L"negative control producer started");
				bool missing = false;
				drivePairs(off, pan720, 1, 6, false, missing);
				Assert::IsFalse(missing);
				Assert::IsTrue(WaitUntil([&] {
					return off.GetStats().pairs >= 6;
				}, 3000));
				const Producer::Stats stOff = off.GetStats();
				checkStage(stOff.lastStage);
				Assert::IsTrue(off.CameraSession() == CameraState::NotWanted, L"negative control: camera NotWanted");
				Assert::AreEqual(0ull, stOff.cameraPairs, L"negative control: zero cameraPairs when camera closed");
				Assert::AreEqual(0.0, stOff.cameraPairMsSum, L"negative control: zero cameraPairMsSum when camera closed");
				Assert::AreEqual(0, Sessions::Open(SessionKind::Camera, gpu), L"negative control: no camera session opened");
				off.Stop();
				Assert::AreEqual(0, Sessions::Open(SessionKind::Engine, gpu));
				Assert::AreEqual(0ull, Sessions::Violations());
			}
		}

		// GAP-12 (Batch 3): StartForTest reaches CameraSessionState::Open, CloseCameraSession transitions Open -> Opening
		// (when CameraConsumes()==true on GPU mode) vs Open -> NotWanted (when CameraConsumes()==false), and 3 consecutive
		// worker failures invoke ReleaseEngine + RestartCameraSessionState without stranding stale Open/Failed state.
		TEST_METHOD(CameraSessionReachesOpenAndTransitionsAcrossCloseAndEngineFailureRecovery)
		{
			using namespace NvofCameraStream;
			SessionsResetGuard sessionsGuard;
			VramUsersResetGuard vramGuard;

			// 1. StartForTest with SetCameraConsumes(true) reaches CameraSessionState::Open and runs pairs on the worker.
			{
				Producer producer;
				struct StopGuard { Producer& p; ~StopGuard() { p.Stop(); } } stopGuard{ producer };
				Assert::IsTrue(producer.CameraSession() == CameraState::NotWanted);
				producer.SetCameraConsumes(true);
				Assert::IsTrue(producer.CameraSession() == CameraState::Opening,
					L"before StartForTest, enabling camera consumption enters Opening");

				Assert::IsTrue(producer.StartForTest(std::make_shared<Producer::TestEngine>()));
				Assert::IsTrue(producer.CameraSession() == CameraState::Open,
					L"started test producer with CameraConsumes()==true must reach CameraSessionState::Open");

				AnalysisLumaSource empty;
				producer.Submit(1, 1, empty);
				producer.Submit(2, 1, empty);
				Assert::IsTrue(WaitUntil([&] { return producer.GetStats().pairs >= 1; }, 3000));
				Assert::IsTrue(producer.CameraSession() == CameraState::Open);

				// Stop() -> ReleaseEngine() -> CloseCameraSession(false) while CameraSession()==Open and CameraConsumes()==true
				// immediately demotes Open -> Opening (even on cpuOnlyForTest).
				producer.Stop();
				Assert::IsTrue(producer.CameraSession() == CameraState::Opening,
					L"GAP-12: Stop() -> CloseCameraSession(false) while CameraConsumes()==true must demote Open -> Opening");

				// Direct CloseCameraSession(false) while Open also demotes Open -> Opening, and Stop() preserves Opening.
				Assert::IsTrue(producer.StartForTest(std::make_shared<Producer::TestEngine>()));
				Assert::IsTrue(producer.CameraSession() == CameraState::Open);
				InvokeCloseCameraSessionForTest(producer, false);
				Assert::IsTrue(producer.CameraSession() == CameraState::Opening,
					L"GAP-12: direct CloseCameraSession(false) while CameraConsumes()==true must demote Open -> Opening");
				producer.Stop();
				Assert::IsTrue(producer.CameraSession() == CameraState::Opening,
					L"GAP-12: Stop() preserves Opening while CameraConsumes()==true");

				// Same-input negative control: when CameraConsumes()==false, CloseCameraSession transitions Open -> NotWanted.
				Assert::IsTrue(producer.StartForTest(std::make_shared<Producer::TestEngine>()));
				Assert::IsTrue(producer.CameraSession() == CameraState::Open);
				producer.Stop();
				producer.SetCameraConsumes(false);
				Assert::IsTrue(producer.CameraSession() == CameraState::NotWanted,
					L"disabling CameraConsumes transitions to NotWanted");
			}

			// 2. Three consecutive seam job failures trigger HandleEngineFailureLocked -> ReleaseEngine + RestartCameraSessionState.
			{
				std::atomic<int> attempts{ 0 };
				Producer producer;
				struct StopGuard { Producer& p; ~StopGuard() { p.Stop(); } } stopGuard{ producer };
				producer.SetRecoveryTimeDivisorForTest(1000000u);
				producer.SetCameraConsumes(true);
				auto seam = std::make_shared<Producer::TestEngine>();
				seam->job = [&attempts](uint64_t, uint64_t) {
					attempts.fetch_add(1, std::memory_order_release);
					return false;
				};
				Assert::IsTrue(producer.StartForTest(seam));
				Assert::IsTrue(producer.CameraSession() == CameraState::Open);

				AnalysisLumaSource empty;
				producer.Submit(1, 1, empty);
				producer.Submit(2, 1, empty);
				producer.Submit(3, 1, empty);
				Assert::IsTrue(WaitUntil([&] { return attempts.load(std::memory_order_acquire) >= 3 && !producer.Running(); }, 3000),
					L"3 consecutive failures must enter HandleEngineFailureLocked recovery");
				// Wait briefly for recovery loop (divisor=1e6 -> ~0ms) to run ReleaseEngine() + RestartCameraSessionState().
				std::this_thread::sleep_for(std::chrono::milliseconds(30));
				Assert::IsTrue(producer.CameraSession() == CameraState::Open || producer.CameraSession() == CameraState::Opening,
					L"RestartCameraSessionState during device-lost recovery keeps wanted camera session re-armed (never Failed/NotWanted)");
				producer.SetCameraConsumes(false);
				Assert::IsTrue(producer.CameraSession() == CameraState::NotWanted);
			}
		}

		// Team 3: cold-start open-then-shed guard. With a governor attached and no plan published yet,
		// EnsureCameraSession declares 0-held demand and stays Opening (never attempts device/NVOF open).
		// Once a plan sheds kUserNvofCamera, it transitions straight to Shed with FallbackCatalog engaged.
		BEGIN_TEST_METHOD_ATTRIBUTE(CameraSessionWaitsForGovernorPlanBeforeOpening_ZeroChurnOnShed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraSessionWaitsForGovernorPlanBeforeOpening_ZeroChurnOnShed)
		{
			using namespace NvofCameraStream;
			VramUsersResetGuard vramGuard;
			auto& vr = VpSkeleton::VramUsers::Instance();
			const int govOwner = 1;

			Producer producer;
			struct StopGuard { Producer& p; ~StopGuard() { p.Stop(); } } stopGuard{ producer };
			vr.SetGovernorAttached(&govOwner, true);
			producer.SetCameraConsumes(true);

			// 1. Before any GovernorPlan exists: must hold in Opening with 0 held bytes (zero NVOF/texture churn).
			Assert::IsFalse(InvokeEnsureCameraSessionForTest(producer, 960, 540),
				L"awaiting governor plan must return false non-blockingly");
			Assert::AreEqual(StateName(CameraState::Opening), StateName(producer.CameraSession()),
				L"must remain Opening while awaiting initial governor plan");
			const VpSkeleton::VramUsers::Snapshot snapOpen = vr.Take();
			bool foundDemand = false;
			for (const VpSkeleton::VramUser& u : snapOpen.users)
			{
				if (u.id == VpSkeleton::kUserNvofCamera)
				{
					foundDemand = true;
					Assert::IsTrue(!u.levels.empty() && u.levels[0] > 0,
						L"governor must see real non-zero byte demand on frame 1");
				}
			}
			bool foundHeldOpen = false;
			for (const auto& h : snapOpen.heldById)
			{
				if (h.first == VpSkeleton::kUserNvofCamera)
				{
					foundHeldOpen = true;
					Assert::AreEqual(uint64_t(0), h.second,
						L"awaiting-plan demand entry must hold 0 bytes");
				}
			}
			Assert::IsTrue(foundDemand && foundHeldOpen, L"kUserNvofCamera must be declared to VramUsers before first plan");

			// 2. Publish a shed plan for kUserNvofCamera: transitions directly to Shed with Rule 4 fallback engaged.
			auto shedPlan = std::make_shared<VpSkeleton::GovernorPlan>();
			VpSkeleton::UserGrant g;
			g.id = VpSkeleton::kUserNvofCamera;
			g.tier = VpSkeleton::Tier::T1;
			g.shed = true;
			g.bytes = 0;
			shedPlan->grants.push_back(g);
			vr.SetGovernorPlan(&govOwner, shedPlan);

			Assert::IsFalse(InvokeEnsureCameraSessionForTest(producer, 960, 540));
			Assert::AreEqual(StateName(CameraState::Shed), StateName(producer.CameraSession()),
				L"shed plan must transition directly to Shed");
			Assert::AreEqual(std::string("shed by VRAM governor"), producer.CameraSessionError());
			const FallbackCatalog::Decision fb = FallbackCatalog::NvofCameraSession(true, false, producer.CameraSessionError());
			Assert::IsTrue(fb.engaged, L"Rule 4: NvofCameraSession fallback must stay visibly engaged when shed");
			const VpSkeleton::VramUsers::Snapshot snapShed = vr.Take();
			for (const auto& h : snapShed.heldById)
				if (h.first == VpSkeleton::kUserNvofCamera)
					Assert::AreEqual(uint64_t(0), h.second, L"shed entry must hold 0 bytes");
		}

		// Team 3 negative control: (A) clearing the shed grant lets EnsureCameraSession advance past both
		// IsShed and awaiting-plan gates; (B) standalone producer (no governor attached, no plan) does NOT wait in Opening.
		BEGIN_TEST_METHOD_ATTRIBUTE(CameraSessionNegativeControl_StandaloneWithoutGovernorOrAfterGrant)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraSessionNegativeControl_StandaloneWithoutGovernorOrAfterGrant)
		{
			using namespace NvofCameraStream;
			// Part A: same-input un-shed transition clears Shed and passes both governor gates.
			{
				VramUsersResetGuard vramGuard;
				auto& vr = VpSkeleton::VramUsers::Instance();
				const int govOwner = 1;
				Producer producer;
				struct StopGuard { Producer& p; ~StopGuard() { p.Stop(); } } stopGuard{ producer };
				vr.SetGovernorAttached(&govOwner, true);
				producer.SetCameraConsumes(true);
				producer.ForceCameraVramShortForTest(true);

				auto shedPlan = std::make_shared<VpSkeleton::GovernorPlan>();
				VpSkeleton::UserGrant gShed;
				gShed.id = VpSkeleton::kUserNvofCamera;
				gShed.tier = VpSkeleton::Tier::T1;
				gShed.shed = true;
				gShed.bytes = 0;
				shedPlan->grants.push_back(gShed);
				vr.SetGovernorPlan(&govOwner, shedPlan);
				Assert::IsFalse(InvokeEnsureCameraSessionForTest(producer, 960, 540));
				Assert::AreEqual(StateName(CameraState::Shed), StateName(producer.CameraSession()));

				// Replace with an active grant: must advance past IsShed and awaiting-plan gates into try-open (Forced VramShort -> Failed).
				auto grantPlan = std::make_shared<VpSkeleton::GovernorPlan>();
				VpSkeleton::UserGrant gAllow;
				gAllow.id = VpSkeleton::kUserNvofCamera;
				gAllow.tier = VpSkeleton::Tier::T1;
				gAllow.shed = false;
				gAllow.reduced = false;
				gAllow.bytes = 128ull * 1024ull * 1024ull;
				grantPlan->grants.push_back(gAllow);
				vr.SetGovernorPlan(&govOwner, grantPlan);
				Assert::IsFalse(InvokeEnsureCameraSessionForTest(producer, 960, 540));
				Assert::AreEqual(StateName(CameraState::Failed), StateName(producer.CameraSession()),
					L"grant must pass both governor gates and reach try-open (forced VRAM short -> Failed, not Shed/Opening)");
			}

			// Part B: standalone producer (no governor attached, no plan) opens immediately without waiting in Opening.
			{
				VramUsersResetGuard vramGuard;
				auto& vr = VpSkeleton::VramUsers::Instance();
				Assert::IsFalse(vr.IsGovernorAttached());
				Assert::IsFalse(vr.HasGovernorPlan());
				Producer producer;
				struct StopGuard { Producer& p; ~StopGuard() { p.Stop(); } } stopGuard{ producer };
				producer.SetCameraConsumes(true);
				producer.ForceCameraVramShortForTest(true);
				Assert::IsFalse(InvokeEnsureCameraSessionForTest(producer, 960, 540));
				Assert::AreEqual(StateName(CameraState::Failed), StateName(producer.CameraSession()),
					L"standalone producer with no governor must bypass awaiting-plan wait and reach try-open immediately");
			}
		}

	private:
		static void RunHardwareSeamAndControl(const char* test, NvofCameraStream::Seam seam, const char* errorWords)
		{
			using namespace NvofCameraStream;
			CComPtr<IDXGIAdapter1> nvidia;
			CComPtr<ID3D11Device> device;
			if (!NvidiaDeviceOrSkip(test, nvidia, device))
				return;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu plgpu = fixture.Gpu();
			pl_d3d11 d3dFixture = pl_d3d11_get(plgpu);
			Assert::IsTrue(d3dFixture && d3dFixture->device &&
				NvOpticalFlow::Sessions::AdapterKey(d3dFixture->device) == NvOpticalFlow::Sessions::AdapterKey(device),
				L"the libplacebo fixture device is not on the NVIDIA adapter (VP_TEST_GPU=hardware, VP_TEST_ADAPTER=NVIDIA)");
			SessionsResetGuard sessionsGuard;
			VramUsersResetGuard vramGuard;
			const Pan pan(1280, 720, 6, 2, 99u);

			HardwarePhase failed;
			RunHardwarePhase(plgpu, pan, seam, failed);
			if (failed.skipped)
			{
				SkipMissing(test, "optical flow engine missing");
				return;
			}
			AssertVisibleFailure(failed, errorWords);
			Assert::IsTrue(failed.endStats.pairs > failed.pairsAtFailure, L"the shared pairs go on after the failure");

			HardwarePhase control;
			RunHardwarePhase(plgpu, pan, Seam::None, control);
			Assert::IsFalse(control.skipped, L"the engine ran in the failure phase, so it must run in the control");
			AssertOpenControl(control);
			Assert::IsTrue(control.endStats.cameraPairs > 0, L"the camera stream ran");
			Assert::AreEqual(0ull, control.endStats.cameraHintedPairs, L"unhinted (camera setting off)");
			Assert::IsTrue(control.endStats.hintedPairs > 0, L"while the shared stream stayed hinted");
			if (control.lastHints && control.lastHints->engaged)
				Assert::IsTrue(control.lastHints->reason.find("unhinted") != std::string::npos,
					Wide("Ctrl+I states the camera stream unhinted (spec 7): " + control.lastHints->reason).c_str());
			Logger::WriteMessage((std::string(test) + ": failure entry: " + failed.entryReasonAtFailure + "\n").c_str());
		}
	};
}
