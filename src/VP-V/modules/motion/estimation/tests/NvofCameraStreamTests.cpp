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
//   C  a failure to open the second session is visible (catalog CPU + producer CPU + VectorEngine hardware: here);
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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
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
			return s == CameraState::Open ? "Open" : s == CameraState::Failed ? "Failed" : "NotWanted";
		}

		// False = skipped (no driver library). With the library present, a missing NVIDIA adapter or a device failure FAILS.
		inline bool NvidiaDeviceOrSkip(const char* test, CComPtr<IDXGIAdapter1>& nvidia, CComPtr<ID3D11Device>& device)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, test, NvofDriverPresent(),
					"nvofapi64.dll not found (no NVIDIA driver with the optical flow engine)"))
				return false;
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
	}

	TEST_CLASS(NvofCameraStreamTests)
	{
	public:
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
			NvOpticalFlow::Sessions::ResetForTest();
			VpSkeleton::VramUsers::Instance().ResetForTesting();
			const Pan pan(1280, 720, 6, 2, 4242u);
			constexpr int N = 12;

			const StreamRun run = RunStream(device, gpu, pan, true, false, N);
			if (run.engineMissing)
			{
				HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, test, false, "optical flow engine missing: " + run.error);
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
			Sessions::ResetForTest();
			VpSkeleton::VramUsers::Instance().ResetForTesting();
			const Pan pan(1920, 1080, 8, 4, 1717u);
			constexpr int N = 16;

			const StreamRun on = RunStream(device, gpu, pan, true, false, N);
			if (on.engineMissing)
			{
				HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, test, false, "optical flow engine missing: " + on.error);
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
			char line[400];
			std::snprintf(line, sizeof(line),
				"NVOF session cost 1920x1080 (engine half size), %d pairs: camera ON shared engine %.3f ms/pair (last %.3f), wall %.3f ms/pair; "
				"camera OFF shared engine %.3f ms/pair (last %.3f), wall %.3f ms/pair; camera stream wall cost %.3f ms/pair\n",
				N, perPair(on), on.stats.lastPairMs, on.wallMsPerPair, perPair(off), off.stats.lastPairMs, off.wallMsPerPair,
				on.wallMsPerPair - off.wallMsPerPair);
			Logger::WriteMessage(line);
		}

		// Spec 2 + 5 (hardware): the camera session is closed when the camera stops consuming (the shared engine stays), and while it is
		// open its rings are declared to the VRAM governor as a SHEDDABLE user (not the producer's fixed T0), withdrawn on close.
		// Bar: the camera engine's own flow + cost textures for both directions are at least gridW * gridH * (2 * 4 B flow + 2 * 1 B cost)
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
			Sessions::ResetForTest();
			VpSkeleton::VramUsers& users = VpSkeleton::VramUsers::Instance();
			users.ResetForTesting();
			const Pan pan(1280, 720, 6, 2, 31337u);
			const auto sheddableHeld = [&users]() {
				const VpSkeleton::VramUsers::Snapshot s = users.Take();
				uint64_t held = 0;
				for (const VpSkeleton::VramUser& u : s.users)
				{
					if (u.tier == VpSkeleton::Tier::T0 || u.levels.size() < 2 || u.levels.back() != 0)
						continue;   // fixed / protected users (the producer's T0 ring) are not the camera's sheddable ring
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
					HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, test, false, "optical flow engine missing: " + err);
					return;
				}
				Assert::Fail(Wide("pairs were not produced: " + err).c_str());
			}
			Assert::IsTrue(WaitUntil([&] { return producer.CameraSession() == CameraState::Open; }, 3000),
				Wide(std::string("camera session ") + StateName(producer.CameraSession()) + ": " + producer.CameraSessionError()).c_str());
			Assert::AreEqual(1, Sessions::Open(SessionKind::Camera, gpu), L"camera consuming: its session is open");
			const uint64_t minRing = static_cast<uint64_t>(gridW) * static_cast<uint64_t>(gridH) * (2u * 4u + 2u * 1u);
			Assert::IsTrue(minRing > 0);
			const uint64_t openHeld = sheddableHeld();
			Assert::IsTrue(openHeld >= minRing, Wide("the camera ring is declared as a sheddable VRAM user (held " + std::to_string(openHeld) +
				", at least " + std::to_string(minRing) + ")").c_str());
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

		// Red C (hardware, real wiring through VectorEngine): the camera fit wants the stream, the producer's camera session open is
		// forced to fail (FailCameraSessionOpenForTest). Then, in one UpdateVectorEngine that saw the failure (state Failed before and
		// after the call): CameraSession() == Failed with "forced by test" in CameraSessionError(), the camera fit is gated
		// (motionCameraGated), and the NvofCameraSession entry is engaged naming that error; the shared pairs go on, hinted.
		// Fails on the base: no camera session existed, so nothing could fail visibly; the base camera fit consumed the shared stream
		// and switched its hints off (the shared hinted count would not grow).
		// Negative control (fresh engine, no forced failure): the session is Open, the camera fit is not gated, the entry never engaged,
		// and the camera stream is unhinted while the shared one is hinted (with the Ctrl+I hints text naming it unhinted when shown).
		BEGIN_TEST_METHOD_ATTRIBUTE(AFailedCameraSessionIsVisibleAndOnlyTheCameraFitIsGated)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AFailedCameraSessionIsVisibleAndOnlyTheCameraFitIsGated)
		{
			using namespace NvofCameraStream;
			const char* test = "AFailedCameraSessionIsVisibleAndOnlyTheCameraFitIsGated";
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
			NvOpticalFlow::Sessions::ResetForTest();
			VpSkeleton::VramUsers::Instance().ResetForTesting();
			const Pan pan(1280, 720, 6, 2, 99u);
			const std::string cameraEntry = FallbackCatalog::NvofCameraSession(true, false, "x").id;
			const std::string hintsEntry = FallbackCatalog::NvofTemporalHints(false, true, false, true).id;

			struct Phase
			{
				bool skipped = false;
				bool failureSeen = false;          // an UpdateVectorEngine that saw Failed before and after the call
				bool gatedAtFailure = false, entryAtFailure = false;
				std::string errorAtFailure, entryReasonAtFailure;
				unsigned long long pairsAtFailure = 0, hintedAtFailure = 0;
				Producer::Stats endStats;
				CameraState endState = CameraState::NotWanted;
				std::string endError;
				bool endGated = true, entryEverEngaged = false;
				const FallbackCatalog::Decision* lastHints = nullptr;
				RecordingHost host;
			};
			const auto runPhase = [&](bool forceFail, Phase& ph) {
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
				in.enabled = true;
				in.slotsRun = true;
				in.queueAheadCapacity = 4;
				VpMotion::VectorEngine::UpdateFacts facts;
				facts.vectorDemandSetting = true;
				facts.opticalFlow = true;
				engine.SetCameraFitWanted(true);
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
						if (forceFail)
							producer->FailCameraSessionOpenForTest(true);   // before the first UpdateVectorEngine sets the camera consuming
					}
					Assert::IsTrue(producer.get() == first, L"the producer was not restarted (a restart would lose the test seam)");
					const CameraState before = producer->CameraSession();
					engine.UpdateVectorEngine(in, facts, ph.host);
					const CameraState after = producer->CameraSession();
					if (forceFail && !ph.failureSeen && before == CameraState::Failed && after == CameraState::Failed)
					{
						ph.failureSeen = true;
						ph.gatedAtFailure = engine.motionCameraGated;
						ph.errorAtFailure = producer->CameraSessionError();
						const FallbackCatalog::Decision* d = ph.host.Last(cameraEntry);
						ph.entryAtFailure = d && d->engaged;
						ph.entryReasonAtFailure = d ? d->reason : std::string();
						ph.pairsAtFailure = producer->GetStats().pairs;
						ph.hintedAtFailure = producer->GetStats().hintedPairs;
					}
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
				ph.endStats = producer->GetStats();
				ph.endState = producer->CameraSession();
				ph.endError = producer->CameraSessionError();
				ph.endGated = engine.motionCameraGated;
				ph.entryEverEngaged = ph.host.EverEngaged(cameraEntry);
				ph.lastHints = ph.host.Last(hintsEntry);
			};

			Phase forced;
			runPhase(true, forced);
			if (forced.skipped)
			{
				HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, test, false, "optical flow engine missing");
				return;
			}
			Assert::IsTrue(forced.failureSeen, L"CameraSession() == Failed was never reported across an UpdateVectorEngine");
			Assert::IsTrue(forced.errorAtFailure.find("forced by test") != std::string::npos,
				Wide("CameraSessionError() names the forced failure: " + forced.errorAtFailure).c_str());
			Assert::IsTrue(forced.gatedAtFailure, L"the camera fit is gated while its session failed");
			Assert::IsTrue(forced.entryAtFailure, L"the NvofCameraSession entry is engaged (never silent)");
			Assert::IsTrue(forced.entryReasonAtFailure.find(forced.errorAtFailure) != std::string::npos,
				Wide("the entry names the error: " + forced.entryReasonAtFailure).c_str());
			Assert::IsTrue(forced.endStats.pairs > forced.pairsAtFailure, L"the shared pairs go on after the failure");
			Assert::IsTrue(forced.endStats.hintedPairs > forced.hintedAtFailure, L"and stay hinted");

			Phase control;
			runPhase(false, control);
			Assert::IsFalse(control.skipped, L"the engine ran in the forced phase, so it must run in the control");
			Assert::IsTrue(control.endState == CameraState::Open, Wide("negative control: camera session Open (" + control.endError + ")").c_str());
			Assert::IsFalse(control.endGated, L"negative control: the camera fit is not gated");
			Assert::IsFalse(control.entryEverEngaged, L"negative control: no NvofCameraSession entry");
			Assert::IsTrue(control.endStats.cameraPairs > 0, L"the camera stream ran");
			Assert::AreEqual(0ull, control.endStats.cameraHintedPairs, L"unhinted (camera setting off)");
			Assert::IsTrue(control.endStats.hintedPairs > 0, L"while the shared stream stayed hinted");
			if (control.lastHints && control.lastHints->engaged)
				Assert::IsTrue(control.lastHints->reason.find("unhinted") != std::string::npos,
					Wide("Ctrl+I states the camera stream unhinted (spec 7): " + control.lastHints->reason).c_str());
			Logger::WriteMessage(("forced failure entry: " + forced.entryReasonAtFailure + "\n").c_str());
		}
	};
}
