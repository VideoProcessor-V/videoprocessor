// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// CFA-1 (tests): U7 demand-driven for the source-resolution latch, the motion cut veto and the HDR veto (owner 2026-12-05 10:18 "U7
// demand-driven", OD:1168; spec D:\codex\vp-handover\p3-audit\cf-a-spec.md section CFA-1). CPU only.
//
// Contract under test (pinned by the spec; written before the production code exists):
//   Vpv::Skeleton::SceneDemand (modules/control/skeleton/SceneDemand.h): Ensure(host, owner, consumerId, name, reason) / Clear(owner) /
//   Active() / Host(), constants kSceneDemandSourceResolution 0x5352, kSceneDemandMotionCutVeto 0x4D56, kSceneDemandHdrVeto 0x4856;
//   SourceResolutionMonitor::Monitor::SyncSceneDemand(host, running), VpMotion::VectorEngine::SyncSceneDemand(host, vectorsRunning),
//   HdrInference::SyncSceneDemand(host, running); the reasons "source-resolution latch", "motion cut veto", "HDR veto".
//
// What fails on the base (08b3520a4) and why:
//   - Every test but the last: SceneDemand.h and the three Sync entries do not exist (compile failure = the missing contract). In
//     behaviour the base is each test's NEGATIVE CONTROL: in the default configuration (analysis_lane off, frame_analysis_store off) no
//     consumer raises U7, so the store stays off and the SRM / matcher / HDR veto / MotionValidity veto take their stand-ins.
//   - TheStoreOffVetoTextNamesTheConfigurationAndNoConsumerDemand also fails at RUN time on the base: SceneVetoOffText(StoreOff) is
//     "frame-analysis store off (frame_analysis_store=false)" and does not say that no consumer raised it (spec item 4).
// Bars: none are fitted. Counts are exact (one read, one hit); the cut is the two-still-shot sequence the skeleton tests already
// classify (SkeletonModuleTests ShapeTwoStillShots: every cell and the histogram change across 11 -> 12), asserted as a precondition.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <VP-V/core/AnalysisLaneInternal.h>
#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SceneDemand.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/signal/HdrInference.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysisHost.h>
#include <VP-V/modules/motion/estimation/MotionValidity.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SceneDemandTestsNs
{
	namespace RE = RendererExtension;
	namespace Tap = VpFrameAnalysis::SourceFrameTap;
	using Vpv::Skeleton::SkeletonModule;
	using VpSkeleton::SourceFrameView;

	constexpr uint32_t kW = 64;
	constexpr uint32_t kH = 48;
	constexpr uint64_t kCutFrame = 12;   // the first frame of the second still shot
	constexpr uint64_t kLastFrame = kCutFrame + 1;   // the frame whose seal confirms the cut and delivers it (cut + cutLate)

	const char* const kReasonSrm = "source-resolution latch";
	const char* const kReasonMotion = "motion cut veto";
	const char* const kReasonHdr = "HDR veto";

	bool Has(const std::vector<std::string>& lines, const std::string& part)
	{
		for (const std::string& l : lines)
			if (l.find(part) != std::string::npos)
				return true;
		return false;
	}

	bool HasId(const std::vector<std::string>& lines, const char* id)
	{
		const std::string prefix = std::string(id) + ": ";
		for (const std::string& l : lines)
			if (l.compare(0, prefix.size(), prefix) == 0)
				return true;
		return false;
	}

	struct TempCfg
	{
		std::string path;
		explicit TempCfg(const std::string& text)
		{
			static std::atomic<int> counter{ 0 };
			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			path = std::string(dir) + "vp-scenedemand-test-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(counter++) + ".cfg";
			std::ofstream out(path, std::ios::binary | std::ios::trunc);
			out << text;
		}
		~TempCfg() { std::remove(path.c_str()); }
		Vpv::Skeleton::ConfigLoader Loader() const
		{
			const std::string p = path;
			return [p](ConfigFile& c) { return c.Load(p, ConfigFile::ReadPolicy::Fresh); };
		}
	};

	// The DEFAULT configuration: analysis_lane off (frame_analysis_store off is the store Host's Configure(false) below).
	const char* const kDefaultCfg = "[vpv.skeleton]\nanalysis_lane=off\n";

	struct FakeRenderer
	{
		VpResync::Shadow resync;
		VpResync::Drive resyncDrive;
		Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
	};

	// One fake renderer driven through the REAL SkeletonModule and ResyncExtension (the SkeletonModuleTests rig's shape). The source
	// frames are two still shots (SkeletonModuleTests::ShapeTwoStillShots): frames 1 .. 11 a left-to-right ramp, frames 12 .. a
	// top-to-bottom ramp the other way, so U7 confirms a cut at kCutFrame at the seal of kCutFrame + 1.
	struct Rig
	{
		explicit Rig(const char* cfgText = kDefaultCfg, bool startWorkers = false)
			: cfg(cfgText), sk(cfg.Loader(), [this]() { return base.load() + calls.fetch_add(1); }), store(kFrames * kW * kH)
		{
			// Deterministic rig timing (matches SkeletonModuleTests): keep the background worker off unless a test
			// explicitly tests live ahead worker confirmation (WorkerOnConfirmsCutOnTimeAtCutFrame).
			sk.SetWorkerThreadsForTesting(startWorkers);
			for (size_t s = 0; s < kFrames; ++s)
				for (uint32_t y = 0; y < kH; ++y)
					for (uint32_t x = 0; x < kW; ++x)
					{
						const bool second = s >= kCutFrame;
						const uint32_t v = second ? 900u - (y * 700u) / kH + ((x * 3u + y) & 7u) : 150u + (x * 700u) / kW + ((x + y) & 7u);
						store[s * kW * kH + size_t(y) * kW + x] = uint16_t(v);
					}
		}
		~Rig() { Life(RE::Lifecycle::GpuReleased); }

		static constexpr size_t kFrames = 64;
		TempCfg cfg;
		std::atomic<uint64_t> base{ 1000 };
		std::atomic<uint64_t> calls{ 0 };
		SkeletonModule sk;
		Vpv::Resync::ResyncExtension resync;
		FakeRenderer r;
		std::vector<uint16_t> store;

		const void* Host() const { return &r; }

		Vpv::Skeleton::IExternalDemand* Demand()
		{
			auto* d = static_cast<Vpv::Skeleton::IExternalDemand*>(sk.Query(Vpv::Skeleton::kExternalDemandQueryId));
			Assert::IsNotNull(d);
			return d;
		}

		void Life(RE::Lifecycle kind, int code = 0)
		{
			RE::LifecycleFacts f;
			f.host = &r; f.kind = kind;
			f.code = code; f.value = 0.0;
			sk.OnLifecycle(f);
		}

		// VP-V pathway (SettingsApplied code 0), the seal on.
		void Start()
		{
			RE::LifecycleFacts f;
			f.host = &r; f.kind = RE::Lifecycle::SettingsApplied;
			f.subject = "on";
			f.code = 0; f.value = 0;
			resync.OnLifecycle(f);
			Life(RE::Lifecycle::GpuCreated);
			Life(RE::Lifecycle::SettingsApplied, 0);
		}

		SourceFrameView View(uint64_t seq) const
		{
			SourceFrameView v;
			v.seq = seq;
			v.luma = store.data() + size_t(seq % kFrames) * kW * kH;
			v.width = kW;
			v.height = kH;
			v.strideSamples = kW;
			v.msbShift = 6;
			return v;
		}

		void Frame(int64_t seq)
		{
			RE::IngressContext in;
			in.host = &r; in.seq = seq;
			in.queueGeneration = 1; in.stateKey = 0x1000;
			in.formatKey = 7;
			in.frameCounter = seq; in.timestamp = seq * 1000;
			in.ticksPerSecond = 24000; in.measuredRateHz = 24.0;
			resync.OnIngress(in);
			if (seq == 1)
				Tap::Deliver(&r, View(1));
			Tap::Deliver(&r, View(uint64_t(seq) + 1));
			base += 40000;   // 25 fps
			RE::FrameContext c;
			c.host = &r; c.phase = RE::FramePhase::Begin;
			c.seq = seq;
			resync.OnFrame(c);
			Assert::IsFalse(sk.OnFrame(c), L"the skeleton never takes a frame over");
			c.phase = RE::FramePhase::AfterRender;
			Assert::IsFalse(sk.OnFrame(c));
		}

		std::vector<std::string> Lines(RE::StatusKind kind)
		{
			std::vector<std::string> lines;
			RE::Context c; c.host = &r;
			sk.OnStatus(c, kind, lines, nullptr, nullptr);
			return lines;
		}

		std::string Command()
		{
			std::string reply;
			RE::Context c; c.host = &r;
			Assert::IsTrue(sk.OnCommand(c, "skeleton", "status", reply));
			return reply;
		}
	};

	// Puts one IExternalDemand (the real module's or a fake) in the hub, where Vpv::Skeleton::Demand() (and so SceneDemand and
	// SceneRecordReader) finds it; empties the hub however the test ends.
	struct HubForward : Vpv::Hub::ISkeletonModule
	{
		Vpv::Skeleton::IExternalDemand* demand;
		explicit HubForward(Vpv::Skeleton::IExternalDemand* d) : demand(d) {}
		const char* Name() const override { return "test.cfa1.scene_demand"; }
		void* Query(const char* iid) override
		{
			return iid != nullptr && std::strcmp(iid, Vpv::Skeleton::kExternalDemandQueryId) == 0 ? demand : nullptr;
		}
	};

	struct HubScope
	{
		explicit HubScope(Vpv::Skeleton::IExternalDemand* d)
		{
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			if (d != nullptr)
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new HubForward(d)));
		}
		~HubScope() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
	};

	struct ClearSceneDemand
	{
		const void* host = nullptr;
		explicit ClearSceneDemand(const void* h) : host(h) {}
		~ClearSceneDemand()
		{
			if (host != nullptr)
				HdrInference::SyncSceneDemand(host, false);
			HdrInference::SyncSceneDemand(nullptr, false);
		}
	};

	// A recording IExternalDemand: every (host, owner) entry as declared, the calls counted, the erasure count scripted.
	struct RecordingDemand : Vpv::Skeleton::IExternalDemand
	{
		struct Entry
		{
			const void* host = nullptr;
			const void* owner = nullptr;
			std::vector<VpSkeleton::ConsumerDecl> consumers;
			std::string reason;
		};
		std::vector<Entry> entries;
		int raiseCalls = 0;
		int clearCalls = 0;
		std::map<const void*, uint64_t> erasures;

		void SetExternalDemand(const void* host, const void* owner, const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>& outside) override
		{
			SetRaisingExternalDemand(host, owner, consumers, outside, std::string());
		}
		void SetRaisingExternalDemand(const void* host, const void* owner, const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>&, const std::string& reason) override
		{
			++raiseCalls;
			Entry* e = FindMutable(host, owner);
			if (e == nullptr)
			{
				entries.push_back(Entry());
				e = &entries.back();
				e->host = host;
				e->owner = owner;
			}
			e->consumers = consumers;
			e->reason = reason;
		}
		void ClearExternalDemand(const void* host, const void* owner) override
		{
			++clearCalls;
			for (size_t i = 0; i < entries.size(); ++i)
				if (entries[i].host == host && entries[i].owner == owner)
				{
					entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(i));
					return;
				}
		}
		uint64_t ExternalErasures(const void* host) const override
		{
			const auto it = erasures.find(host);
			return it == erasures.end() ? 0 : it->second;
		}
		// The skeleton's rule an erasure models: the entries of `host` are gone and the count grows.
		void Erase(const void* host)
		{
			for (size_t i = entries.size(); i-- > 0;)
				if (entries[i].host == host)
					entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(i));
			++erasures[host];
		}
		Entry* FindMutable(const void* host, const void* owner)
		{
			for (Entry& e : entries)
				if (e.host == host && e.owner == owner)
					return &e;
			return nullptr;
		}
		// The one raising entry of `host` with this reason (null when none, or more than one: a duplicate is a failure too).
		const Entry* RaisingWith(const void* host, const std::string& reason) const
		{
			const Entry* found = nullptr;
			for (const Entry& e : entries)
				if (e.host == host && e.reason == reason && !e.consumers.empty())
				{
					if (found != nullptr)
						return nullptr;
					found = &e;
				}
			return found;
		}
		size_t EntriesOf(const void* host) const
		{
			size_t n = 0;
			for (const Entry& e : entries)
				if (e.host == host)
					++n;
			return n;
		}
	};

	// The declaration the spec pins (the EnsureSceneSeamDemand pattern): one consumer, the given id, P4 at lag 0 and at lag 1.
	void AssertP4LagZeroAndOne(const RecordingDemand::Entry& e, uint16_t id, const wchar_t* who)
	{
		Assert::AreEqual(size_t(1), e.consumers.size(), who);
		const VpSkeleton::ConsumerDecl& c = e.consumers[0];
		Assert::AreEqual(uint32_t(id), uint32_t(c.id), who);
		Assert::IsTrue(c.name != nullptr && c.name[0] != 0, L"the consumer is named (the lane graph and Ctrl+I show it)");
		Assert::AreEqual(uint32_t(2), uint32_t(c.count), who);
		bool lag0 = false, lag1 = false;
		for (uint8_t i = 0; i < c.count; ++i)
		{
			Assert::IsTrue(c.consumes[i].product == VpSkeleton::kP4SourceStats, L"U7 reads P4 only");
			lag0 = lag0 || c.consumes[i].lag == 0;
			lag1 = lag1 || c.consumes[i].lag == 1;
		}
		Assert::IsTrue(lag0 && lag1, L"P4 of the frame and of its predecessor (the scene pair)");
	}

	// The two-still-shot run on the default configuration: frames 1 .. kLastFrame, the scene records of kCutFrame and kLastFrame opened
	// before their seals (the source tap opens them at arrival in production; Store::Begin returns 0 and opens nothing while it is off).
	void RunTwoShots(Rig& rig, VpFrameAnalysis::Host& frameHost)
	{
		for (int64_t s = 1; s < int64_t(kCutFrame); ++s)
			rig.Frame(s);
		for (uint64_t s = kCutFrame; s <= kLastFrame; ++s)
		{
			FrameAnalysis::Identity id;
			id.seq = s;
			frameHost.Store().Begin(id, FrameAnalysis::kScene);
		}
		rig.Frame(int64_t(kCutFrame));
		rig.Frame(int64_t(kLastFrame));
	}

	// The store and Ctrl+I show U7 raised for exactly `reason` (configuration unchanged).
	void AssertRaisedFor(Rig& rig, VpFrameAnalysis::Host& frameHost, const std::string& reason)
	{
		Assert::AreEqual(reason, rig.sk.RaiseReasonOf(rig.Host()), L"the skeleton holds the consumer's raise under its reason");
		Assert::IsTrue(frameHost.Enabled(), L"the frame-analysis store runs for the consumer");
		Assert::IsTrue(frameHost.RaisedByDemand(), L"on only for the demand: frame_analysis_store stays false in the configuration");
		Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Lines), "frame-analysis store on (demand: " + reason + ")"), L"Ctrl+I names the consumer");
	}

	// Precondition of every consumer read: the skeleton published the confirmed cut into the raised store.
	void AssertCutPublished(VpFrameAnalysis::Host& frameHost)
	{
		FrameAnalysis::Scene cutGroup, nextGroup;
		Assert::IsTrue(frameHost.Store().PeekScene(kCutFrame, cutGroup) && cutGroup.confirmed && cutGroup.cutHere,
			L"precondition: U7 confirmed the cut at kCutFrame");
		Assert::IsTrue(frameHost.Store().PeekScene(kLastFrame, nextGroup) && nextGroup.cut,
			L"precondition: the cut is delivered (one frame late) at kLastFrame");
	}

	// The default configuration with NO consumer raise: the store stays off and nothing is published (the base's behaviour).
	void AssertNotRaised(Rig& rig, VpFrameAnalysis::Host& frameHost)
	{
		Assert::IsTrue(rig.sk.RaiseReasonOf(rig.Host()).empty(), L"no consumer raised U7");
		Assert::IsFalse(frameHost.Enabled(), L"frame_analysis_store=false and no demand: the store is off");
		Assert::IsNull(rig.sk.LaneOf(rig.Host()), L"analysis_lane=off and no demand: no lane");
		FrameAnalysis::Scene s;
		Assert::IsFalse(frameHost.Store().PeekScene(kLastFrame, s), L"nothing published");
	}

	// Eight textured 256 x 256 tiles (a deterministic LCG; locally never blank) for the SRM's analysed frame.
	std::vector<float> TexturedTiles()
	{
		const size_t n = size_t(8) * SourceResolutionMonitor::Monitor::kTile * SourceResolutionMonitor::Monitor::kTile;
		std::vector<float> tiles(n);
		uint32_t x = 20261205u;
		for (float& v : tiles)
		{
			x = x * 1664525u + 1013904223u;
			v = float(200u + ((x >> 12) % 600u)) / 1023.0f;
		}
		return tiles;
	}

	// One analysed SRM frame at `seq` through the default (uninjected) shared readers.
	SourceResolutionMonitor::Snapshot AnalyseAt(SourceResolutionMonitor::Monitor& mon, uint64_t seq)
	{
		static const std::vector<float> tiles = TexturedTiles();
		mon.AnalyseTilesForTest(tiles, 8, 1.0, 1920, 1080, {}, {}, 8, SourceResolutionMonitor::Monitor::kTile, 64.0 / 1023.0, seq);
		return mon.Read();
	}

	// Two analysed HDR-veto frames with IDENTICAL signatures: the private GridHistCut stand-in finds no cut (grid difference 0,
	// histogram distance 0, both under every CutFadeJudge limit), so a cut returned here can only be U7's.
	struct HdrPair
	{
		bool cut = false;
		HdrVetoCutDiag diag;
	};
	HdrPair HdrAcrossTheCut()
	{
		HdrVetoFrameStats stats;
		stats.measured = true;
		stats.activePicture = true;
		HdrVetoCutDetector detector;
		HdrPair p;
		Assert::IsFalse(detector.Observe(stats, kCutFrame - 1, nullptr, &p.diag), L"the first frame only sets the previous one");
		p.cut = detector.Observe(stats, kLastFrame, nullptr, &p.diag);   // scans (11, 13]: the delivered cut is at 13
		return p;
	}
}

namespace VideoProcessorTest
{
	using namespace SceneDemandTestsNs;
	using Vpv::Skeleton::SceneDemand;

	// The helper (spec CFA-1 blue item 1) on its own.
	TEST_CLASS(SceneDemandTests)
	{
	public:
		// Old behaviour: no helper; nothing ever raises U7 for these consumers. Negative control: never Ensured -> no reason, store off.
		TEST_METHOD(EnsureRaisesTheStoreWithItsReasonAndClearWithdrawsIt)
		{
			Rig rig;
			HubScope hub(rig.Demand());
			VpFrameAnalysis::Host frameHost;
			frameHost.Owner(rig.Host()).Configure(false);   // frame_analysis_store=false (the default)
			rig.Start();

			SceneDemand demand;
			int owner = 0;
			for (int64_t s = 1; s <= 2; ++s)
				rig.Frame(s);
			Assert::IsFalse(demand.Active(), L"negative control: never Ensured");
			Assert::IsTrue(rig.sk.RaiseReasonOf(rig.Host()).empty(), L"negative control: never Ensured -> no reason");
			Assert::IsFalse(frameHost.Enabled(), L"negative control: the store stays off");

			Assert::IsTrue(demand.Ensure(rig.Host(), &owner, Vpv::Skeleton::kSceneDemandSourceResolution, "cfa1 test consumer", kReasonSrm),
				L"Ensure returns true while the raise is held");
			Assert::IsTrue(demand.Active());
			Assert::IsTrue(demand.Host() == rig.Host());
			for (int64_t s = 3; s <= 5; ++s)
			{
				Assert::IsTrue(demand.Ensure(rig.Host(), &owner, Vpv::Skeleton::kSceneDemandSourceResolution, "cfa1 test consumer", kReasonSrm));
				rig.Frame(s);
			}
			AssertRaisedFor(rig, frameHost, kReasonSrm);

			demand.Clear(&owner);
			Assert::IsFalse(demand.Active(), L"Clear withdraws");
			Assert::IsTrue(rig.sk.RaiseReasonOf(rig.Host()).empty(), L"withdrawn: no reason");
			rig.Frame(6);
			Assert::IsFalse(frameHost.Enabled(), L"withdrawn: back to the configured off");
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Lines), "frame-analysis store on (demand:"));
		}

		// Old behaviour: no helper. Idempotent per frame: three Ensures with nothing changed declare once (negative control: before
		// the first Ensure nothing was declared).
		TEST_METHOD(EnsureIsIdempotentAndDeclaresP4AtLagZeroAndOneOnce)
		{
			RecordingDemand rec;
			HubScope hub(&rec);
			int host = 0, owner = 0;
			SceneDemand demand;
			Assert::AreEqual(0, rec.raiseCalls, L"negative control: nothing declared before Ensure");
			for (int i = 0; i < 3; ++i)
				Assert::IsTrue(demand.Ensure(&host, &owner, Vpv::Skeleton::kSceneDemandMotionCutVeto, "cfa1 idempotent", kReasonMotion));
			Assert::AreEqual(1, rec.raiseCalls, L"idempotent: one declaration while nothing changed");
			const RecordingDemand::Entry* e = rec.RaisingWith(&host, kReasonMotion);
			Assert::IsNotNull(e, L"a RAISING declaration with the exact reason");
			Assert::IsTrue(e->owner == &owner);
			AssertP4LagZeroAndOne(*e, Vpv::Skeleton::kSceneDemandMotionCutVeto, L"the motion consumer's declaration");
			demand.Clear(&owner);
			Assert::AreEqual(size_t(0), rec.EntriesOf(&host), L"Clear withdraws the entry");
		}

		// Old behaviour: no helper. A GpuReleased / Shutdown erasure removes the entry; the next Ensure must declare again (the
		// EnsureSceneSeamDemand erasure key). Negative control: without an erasure, Ensure does not re-declare.
		TEST_METHOD(EnsureReDeclaresAfterAnErasure)
		{
			{
				RecordingDemand rec;
				HubScope hub(&rec);
				int host = 0, owner = 0;
				SceneDemand demand;
				Assert::IsTrue(demand.Ensure(&host, &owner, Vpv::Skeleton::kSceneDemandHdrVeto, "cfa1 erasure", kReasonHdr));
				Assert::IsTrue(demand.Ensure(&host, &owner, Vpv::Skeleton::kSceneDemandHdrVeto, "cfa1 erasure", kReasonHdr));
				Assert::AreEqual(1, rec.raiseCalls, L"negative control: no erasure, no re-declaration");
				rec.Erase(&host);
				Assert::IsNull(rec.RaisingWith(&host, kReasonHdr), L"precondition: the erasure removed the entry");
				Assert::IsTrue(demand.Ensure(&host, &owner, Vpv::Skeleton::kSceneDemandHdrVeto, "cfa1 erasure", kReasonHdr));
				Assert::AreEqual(2, rec.raiseCalls, L"re-declared after the erasure");
				Assert::IsNotNull(rec.RaisingWith(&host, kReasonHdr), L"held again");
				demand.Clear(&owner);
			}
			{
				// The same with the real skeleton: GpuReleased erases the host's external entries.
				Rig rig;
				HubScope hub(rig.Demand());
				rig.Start();
				SceneDemand demand;
				int owner = 0;
				Assert::IsTrue(demand.Ensure(rig.Host(), &owner, Vpv::Skeleton::kSceneDemandHdrVeto, "cfa1 erasure", kReasonHdr));
				Assert::AreEqual(std::string(kReasonHdr), rig.sk.RaiseReasonOf(rig.Host()));
				rig.Life(RE::Lifecycle::GpuReleased);
				Assert::IsTrue(rig.sk.RaiseReasonOf(rig.Host()).empty(), L"precondition: the skeleton erased the entry");
				rig.Life(RE::Lifecycle::GpuCreated);
				Assert::IsTrue(demand.Ensure(rig.Host(), &owner, Vpv::Skeleton::kSceneDemandHdrVeto, "cfa1 erasure", kReasonHdr));
				Assert::AreEqual(std::string(kReasonHdr), rig.sk.RaiseReasonOf(rig.Host()), L"re-declared after the skeleton's erasure");
				demand.Clear(&owner);
			}
		}

		// Old behaviour: no helper. A new renderer key moves the raise: the old host's entry is cleared, never left raising.
		// Negative control: the first host held the raise before the move.
		TEST_METHOD(EnsureMovesToANewHostCleanly)
		{
			RecordingDemand rec;
			HubScope hub(&rec);
			int hostA = 0, hostB = 0, owner = 0;
			SceneDemand demand;
			Assert::IsTrue(demand.Ensure(&hostA, &owner, Vpv::Skeleton::kSceneDemandSourceResolution, "cfa1 move", kReasonSrm));
			Assert::IsNotNull(rec.RaisingWith(&hostA, kReasonSrm), L"negative control: host A held it");
			Assert::IsTrue(demand.Ensure(&hostB, &owner, Vpv::Skeleton::kSceneDemandSourceResolution, "cfa1 move", kReasonSrm));
			Assert::AreEqual(size_t(0), rec.EntriesOf(&hostA), L"the old host's entry is cleared");
			Assert::IsNotNull(rec.RaisingWith(&hostB, kReasonSrm), L"the new host holds it");
			Assert::IsTrue(demand.Host() == &hostB);
			demand.Clear(&owner);
			Assert::AreEqual(size_t(0), rec.EntriesOf(&hostB));
		}

		// The pinned ids ("SR", "MV", "HV") are distinct from each other and from the ids already declared through IExternalDemand
		// (0x5343 scene seam, 0x444E dither, 0x0600 LED, 0x0620 dither need, as LvrHostAccess.inl / SkeletonModuleTests record them).
		// Old behaviour: the constants do not exist. Negative control: the known ids are themselves distinct (the check can fail).
		TEST_METHOD(TheConsumerIdsArePinnedAndUnique)
		{
			Assert::AreEqual(uint32_t(0x5352), uint32_t(Vpv::Skeleton::kSceneDemandSourceResolution));
			Assert::AreEqual(uint32_t(0x4D56), uint32_t(Vpv::Skeleton::kSceneDemandMotionCutVeto));
			Assert::AreEqual(uint32_t(0x4856), uint32_t(Vpv::Skeleton::kSceneDemandHdrVeto));
			const uint32_t ids[] = { uint32_t(Vpv::Skeleton::kSceneDemandSourceResolution), uint32_t(Vpv::Skeleton::kSceneDemandMotionCutVeto),
				uint32_t(Vpv::Skeleton::kSceneDemandHdrVeto), 0x5343u, 0x444Eu, 0x0600u, 0x0620u };
			const size_t n = sizeof(ids) / sizeof(ids[0]);
			for (size_t i = 0; i < n; ++i)
				for (size_t j = i + 1; j < n; ++j)
					Assert::AreNotEqual(ids[i], ids[j], L"a consumer id is used once");
		}
	};

	// The three consumers (spec CFA-1 blue item 2) in the DEFAULT configuration: their Sync entry raises U7 and their read takes U7's
	// answer; without it (the base) the store stays off and the stand-in / visible fallback runs.
	TEST_CLASS(SceneDemandConsumerTests)
	{
	public:
		// SRM. Old behaviour: no Monitor::SyncSceneDemand; the store stays off, AcquireScene misses and the SRM counts a U7 fallback
		// (its private FrameCutJudge / tile check decides). Negative control: running=false -> no raise, u7SceneFallback 1.
		TEST_METHOD(SourceResolutionSyncRaisesTheStoreAndTheMonitorReadsU7)
		{
			{
				Rig rig;
				HubScope hub(rig.Demand());
				VpFrameAnalysis::Host frameHost;
				frameHost.Owner(rig.Host()).Configure(false);
				rig.Start();
				SourceResolutionMonitor::Monitor mon;
				mon.SyncSceneDemand(rig.Host(), false);
				RunTwoShots(rig, frameHost);
				AssertNotRaised(rig, frameHost);
				const SourceResolutionMonitor::Snapshot s = AnalyseAt(mon, kLastFrame);
				Assert::AreEqual(0ull, s.u7SceneShared, L"negative control: no raise, U7 does not answer");
				Assert::AreEqual(1ull, s.u7SceneFallback, L"negative control: the visible fallback is counted");
				Assert::IsFalse(s.u7SceneFallbackWhy.empty(), L"and named");
			}
			{
				Rig rig;
				HubScope hub(rig.Demand());
				VpFrameAnalysis::Host frameHost;
				frameHost.Owner(rig.Host()).Configure(false);
				rig.Start();
				SourceResolutionMonitor::Monitor mon;
				mon.SyncSceneDemand(rig.Host(), true);
				RunTwoShots(rig, frameHost);
				AssertRaisedFor(rig, frameHost, kReasonSrm);
				AssertCutPublished(frameHost);
				const SourceResolutionMonitor::Snapshot s = AnalyseAt(mon, kLastFrame);
				Assert::AreEqual(1ull, s.u7SceneShared, L"the SRM read takes U7's answer");
				Assert::AreEqual(0ull, s.u7SceneFallback, L"its stand-in does not run");

				mon.SyncSceneDemand(rig.Host(), false);   // the monitor stopped (source_resolution off / Original / teardown)
				rig.Frame(int64_t(kLastFrame + 1));
				Assert::IsTrue(rig.sk.RaiseReasonOf(rig.Host()).empty(), L"stopped: the raise is withdrawn");
				Assert::IsFalse(frameHost.Enabled(), L"stopped: the store is off again");
			}
		}

		// Motion (the matcher's read, DejudderWarp -> SceneRecordReader::AcquireScene). Old behaviour: no VectorEngine::SyncSceneDemand;
		// AcquireScene misses ("motion.u7_scene" engaged, TrustCut decides). Negative control: vectorsRunning=false -> the miss.
		TEST_METHOD(MotionSyncRaisesTheStoreAndTheMatcherReadsU7)
		{
			{
				Rig rig;
				HubScope hub(rig.Demand());
				VpFrameAnalysis::Host frameHost;
				frameHost.Owner(rig.Host()).Configure(false);
				rig.Start();
				VpMotion::VectorEngine engine;
				engine.SyncSceneDemand(rig.Host(), false);
				RunTwoShots(rig, frameHost);
				AssertNotRaised(rig, frameHost);
				VpSkeleton::SceneRecordReader::SceneVerdict v;
				const char* why = nullptr;
				Assert::IsFalse(VpSkeleton::SceneRecordReader::AcquireScene(kLastFrame, v, &why), L"negative control: U7 cannot answer");
				Assert::IsTrue(why != nullptr && why[0] != 0, L"negative control: the miss is named (the visible fallback's reason)");
			}
			{
				Rig rig;
				HubScope hub(rig.Demand());
				VpFrameAnalysis::Host frameHost;
				frameHost.Owner(rig.Host()).Configure(false);
				rig.Start();
				VpMotion::VectorEngine engine;
				engine.SyncSceneDemand(rig.Host(), true);
				RunTwoShots(rig, frameHost);
				AssertRaisedFor(rig, frameHost, kReasonMotion);
				AssertCutPublished(frameHost);
				VpSkeleton::SceneRecordReader::SceneVerdict v;
				const char* why = nullptr;
				Assert::IsTrue(VpSkeleton::SceneRecordReader::AcquireScene(kLastFrame, v, &why), L"the matcher's U7 read answers");
				Assert::IsTrue(v.cut, L"with U7's verdict: the delivered cut");

				engine.SyncSceneDemand(rig.Host(), false);   // vectors stopped
				rig.Frame(int64_t(kLastFrame + 1));
				Assert::IsTrue(rig.sk.RaiseReasonOf(rig.Host()).empty());
				Assert::IsFalse(frameHost.Enabled());
			}
		}

		// MotionValidity's confirmed-cut veto, served by the SAME motion raise. Old behaviour: SceneVetoOffCode == StoreOff in the default
		// configuration, so a pair across a real cut is accepted. Negative control (no raise): accepted, nothing refused. (With no lane the
		// skeleton builds no status, so the base's StoreOff is not even on Ctrl+I in the default configuration; the raised run shows "on".)
		TEST_METHOD(MotionSyncMakesTheConfirmedCutVetoRefuseAPairAcrossTheCut)
		{
			{
				Rig rig;
				HubScope hub(rig.Demand());
				VpFrameAnalysis::Host frameHost;
				frameHost.Owner(rig.Host()).Configure(false);
				rig.Start();
				RunTwoShots(rig, frameHost);
				AssertNotRaised(rig, frameHost);
				MotionValidity::State mv;
				mv.SetHost(rig.Host());
				Assert::IsTrue(mv.PairValidAt(kCutFrame - 1, kCutFrame), L"negative control: StoreOff, the pair across the cut passes");
				Assert::AreEqual(uint64_t(0), mv.ConfirmedCutRefusals());
			}
			{
				Rig rig;
				HubScope hub(rig.Demand());
				VpFrameAnalysis::Host frameHost;
				frameHost.Owner(rig.Host()).Configure(false);
				rig.Start();
				VpMotion::VectorEngine engine;
				engine.SyncSceneDemand(rig.Host(), true);
				RunTwoShots(rig, frameHost);
				AssertCutPublished(frameHost);
				MotionValidity::State mv;
				mv.SetHost(rig.Host());
				Assert::IsFalse(mv.PairValidAt(kCutFrame - 1, kCutFrame), L"the pair across the U7-confirmed cut is refused");
				Assert::AreEqual(uint64_t(1), mv.ConfirmedCutRefusals(), L"one refusal, counted");
				Assert::IsTrue(mv.PairValidAt(kCutFrame, kLastFrame), L"inside the second shot nothing is refused");
				Assert::IsFalse(HasId(rig.Lines(RE::StatusKind::Fallbacks), "skeleton_scene_veto"), L"SceneVetoOffCode == On");
				Assert::IsTrue(rig.Command().find("vector cut veto on") != std::string::npos);
				engine.SyncSceneDemand(rig.Host(), false);
			}
		}

		// HDR veto (HdrVetoCutDetector reads SceneRecordReader::CutOf, the store). Old behaviour: no HdrInference::SyncSceneDemand; the
		// store is off, CutOf misses and GridHistCut decides (identical signatures: no cut). Negative control: running=false -> that.
		TEST_METHOD(HdrSyncRaisesTheStoreAndTheVetoReadsU7)
		{
			HdrInference::SyncSceneDemand(nullptr, false);
			{
				Rig rig;
				HubScope hub(rig.Demand());
				ClearSceneDemand clearHdr(rig.Host());
				VpFrameAnalysis::Host frameHost;
				frameHost.Owner(rig.Host()).Configure(false);
				rig.Start();
				HdrInference::SyncSceneDemand(rig.Host(), false);
				RunTwoShots(rig, frameHost);
				AssertNotRaised(rig, frameHost);
				const HdrPair p = HdrAcrossTheCut();
				Assert::IsFalse(p.cut, L"negative control: the stand-in sees identical signatures, no cut");
				Assert::AreEqual(uint64_t(0), p.diag.sharedHits);
				Assert::AreEqual(uint64_t(1), p.diag.fallbackCount, L"negative control: the fallback is counted");
				Assert::IsTrue(p.diag.usedFallback && p.diag.lastFallbackReason != nullptr, L"and named");
			}
			{
				Rig rig;
				HubScope hub(rig.Demand());
				ClearSceneDemand clearHdr(rig.Host());
				VpFrameAnalysis::Host frameHost;
				frameHost.Owner(rig.Host()).Configure(false);
				rig.Start();
				HdrInference::SyncSceneDemand(rig.Host(), true);
				RunTwoShots(rig, frameHost);
				AssertRaisedFor(rig, frameHost, kReasonHdr);
				AssertCutPublished(frameHost);
				Assert::IsTrue(Tap::SingleStore() == &frameHost.Store(), L"precondition: the veto's store is this renderer's");
				const HdrPair p = HdrAcrossTheCut();
				Assert::IsTrue(p.cut, L"U7's cut, which the identical signatures could not give");
				Assert::AreEqual(uint64_t(1), p.diag.sharedHits, L"the HDR veto read takes U7's answer");
				Assert::AreEqual(uint64_t(0), p.diag.fallbackCount, L"GridHistCut does not run");

				HdrInference::SyncSceneDemand(rig.Host(), false);
				rig.Frame(int64_t(kLastFrame + 1));
				Assert::IsTrue(rig.sk.RaiseReasonOf(rig.Host()).empty());
				Assert::IsFalse(frameHost.Enabled());
			}
		}

		// With the lane worker ON, P4 for kCutFrame + 1 is published ahead of Begin(kCutFrame), so U7 confirms
		// the planted cut ON TIME at kCutFrame (cut=true, cutHere=true, confirmed=true, cutLate=false) instead of
		// delivering it one frame late at kLastFrame.
		// Mandatory in-test negative control: on the exact same input with worker OFF, kCutFrame is provisional
		// (confirmed=false, cut=false) and only confirmed late at kLastFrame.
		BEGIN_TEST_METHOD_ATTRIBUTE(WorkerOnConfirmsCutOnTimeAtCutFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WorkerOnConfirmsCutOnTimeAtCutFrame)
		{
			// 1. Protected path: worker threads ON -> P4(kCutFrame + 1) publishes ahead of Begin(kCutFrame).
			{
				Rig rig(kDefaultCfg, true);
				HubScope hub(rig.Demand());
				VpFrameAnalysis::Host frameHost;
				frameHost.Owner(rig.Host()).Configure(false);
				rig.Start();
				VpMotion::VectorEngine engine;
				engine.SyncSceneDemand(rig.Host(), true);

				for (int64_t s = 1; s < int64_t(kCutFrame); ++s)
					rig.Frame(s);
				for (uint64_t s = kCutFrame; s <= kLastFrame; ++s)
				{
					FrameAnalysis::Identity id;
					id.seq = s;
					frameHost.Store().Begin(id, FrameAnalysis::kScene);
				}

				// Deliver kCutFrame + 1 ahead and wait for the real CPU worker thread to publish its P4 slot.
				RE::IngressContext in;
				in.host = const_cast<void*>(rig.Host());
				in.seq = int64_t(kCutFrame);
				in.queueGeneration = 1;
				in.stateKey = 0x1000;
				in.formatKey = 7;
				in.frameCounter = int64_t(kCutFrame);
				in.timestamp = int64_t(kCutFrame) * 1000;
				in.ticksPerSecond = 24000;
				in.measuredRateHz = 24.0;
				rig.resync.OnIngress(in);
				Tap::Deliver(rig.Host(), rig.View(kLastFrame));

				VpSkeleton::AnalysisLane* const lane = rig.sk.LaneOf(rig.Host());
				Assert::IsNotNull(lane, L"worker-on precondition: raised lane must exist");
				bool p4AheadPublished = false;
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
				while (std::chrono::steady_clock::now() < deadline)
				{
					if (const std::shared_ptr<VpSkeleton::LaneState> st = lane->State())
					{
						const int p4Idx = st->IndexOf(VpSkeleton::kP4SourceStats);
						if (p4Idx >= 0 && st->table &&
							st->table->At(size_t(p4Idx)).StateOf(kLastFrame) == VpSkeleton::SlotState::Published)
						{
							p4AheadPublished = true;
							break;
						}
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				Assert::IsTrue(p4AheadPublished, L"worker-on precondition: CPU worker must publish P4(kCutFrame+1) ahead of Begin(kCutFrame)");

				rig.base += 40000;
				RE::FrameContext c;
				c.host = const_cast<void*>(rig.Host());
				c.phase = RE::FramePhase::Begin;
				c.seq = int64_t(kCutFrame);
				rig.resync.OnFrame(c);
				Assert::IsFalse(rig.sk.OnFrame(c));
				c.phase = RE::FramePhase::AfterRender;
				Assert::IsFalse(rig.sk.OnFrame(c));

				FrameAnalysis::Scene cutGroup;
				Assert::IsTrue(frameHost.Store().PeekScene(kCutFrame, cutGroup), L"worker-on: scene record published at kCutFrame");
				Assert::IsTrue(cutGroup.confirmed, L"worker-on: cut must be confirmed ON TIME at kCutFrame");
				Assert::IsTrue(cutGroup.cutHere, L"worker-on: cutHere must be true at kCutFrame");
				Assert::IsTrue(cutGroup.cut, L"worker-on: cut must be delivered ON TIME at kCutFrame");
				Assert::IsFalse(cutGroup.cutLate, L"worker-on: on-time confirmed cut must not be flagged cutLate");

				rig.Frame(int64_t(kLastFrame));
				FrameAnalysis::Scene nextGroup;
				Assert::IsTrue(frameHost.Store().PeekScene(kLastFrame, nextGroup));
				Assert::IsFalse(nextGroup.cut, L"worker-on: already-delivered on-time cut must not double-deliver at kLastFrame");

				engine.SyncSceneDemand(rig.Host(), false);
			}

			// 2. Mandatory in-test negative control: exact same frames with worker OFF -> kCutFrame is provisional (unconfirmed)
			//    until kLastFrame delivers it late.
			{
				Rig rigOff(kDefaultCfg, false);
				HubScope hub(rigOff.Demand());
				VpFrameAnalysis::Host frameHost;
				frameHost.Owner(rigOff.Host()).Configure(false);
				rigOff.Start();
				VpMotion::VectorEngine engine;
				engine.SyncSceneDemand(rigOff.Host(), true);

				for (int64_t s = 1; s < int64_t(kCutFrame); ++s)
					rigOff.Frame(s);
				for (uint64_t s = kCutFrame; s <= kLastFrame; ++s)
				{
					FrameAnalysis::Identity id;
					id.seq = s;
					frameHost.Store().Begin(id, FrameAnalysis::kScene);
				}
				rigOff.Frame(int64_t(kCutFrame));
				FrameAnalysis::Scene cutAtK;
				Assert::IsTrue(frameHost.Store().PeekScene(kCutFrame, cutAtK));
				Assert::IsFalse(cutAtK.confirmed, L"negative control (worker off): cut cannot confirm at kCutFrame without ahead P4");
				Assert::IsFalse(cutAtK.cut, L"negative control (worker off): unconfirmed cut is not delivered yet at kCutFrame");

				rigOff.Frame(int64_t(kLastFrame));
				AssertCutPublished(frameHost);
				engine.SyncSceneDemand(rigOff.Host(), false);
			}
		}

		// Each Sync entry declares its OWN id and reason through the one helper, and running=false withdraws only its own entry.
		// Old behaviour: no entries. Negative control: running=false first declares nothing.
		TEST_METHOD(EachConsumerSyncDeclaresItsOwnIdAndReason)
		{
			HdrInference::SyncSceneDemand(nullptr, false);
			RecordingDemand rec;
			HubScope hub(&rec);
			int host = 0;
			ClearSceneDemand clearHdr(&host);
			SourceResolutionMonitor::Monitor mon;
			VpMotion::VectorEngine engine;
			mon.SyncSceneDemand(&host, false);
			engine.SyncSceneDemand(&host, false);
			HdrInference::SyncSceneDemand(&host, false);
			Assert::AreEqual(0, rec.raiseCalls, L"negative control: nothing running, nothing declared");
			Assert::AreEqual(size_t(0), rec.EntriesOf(&host));

			mon.SyncSceneDemand(&host, true);
			engine.SyncSceneDemand(&host, true);
			HdrInference::SyncSceneDemand(&host, true);
			const RecordingDemand::Entry* srm = rec.RaisingWith(&host, kReasonSrm);
			const RecordingDemand::Entry* motion = rec.RaisingWith(&host, kReasonMotion);
			const RecordingDemand::Entry* hdr = rec.RaisingWith(&host, kReasonHdr);
			Assert::IsNotNull(srm, L"the SRM raises with \"source-resolution latch\"");
			Assert::IsNotNull(motion, L"motion raises with \"motion cut veto\"");
			Assert::IsNotNull(hdr, L"the HDR veto raises with \"HDR veto\"");
			AssertP4LagZeroAndOne(*srm, Vpv::Skeleton::kSceneDemandSourceResolution, L"SRM");
			AssertP4LagZeroAndOne(*motion, Vpv::Skeleton::kSceneDemandMotionCutVeto, L"motion");
			AssertP4LagZeroAndOne(*hdr, Vpv::Skeleton::kSceneDemandHdrVeto, L"HDR");
			Assert::AreEqual(size_t(3), rec.EntriesOf(&host), L"three owners, one entry each");

			engine.SyncSceneDemand(&host, false);
			Assert::IsNull(rec.RaisingWith(&host, kReasonMotion), L"motion withdrew its own entry");
			Assert::IsNotNull(rec.RaisingWith(&host, kReasonSrm), L"the others stay");
			Assert::IsNotNull(rec.RaisingWith(&host, kReasonHdr));
			mon.SyncSceneDemand(&host, false);
			HdrInference::SyncSceneDemand(&host, false);
			Assert::AreEqual(size_t(0), rec.EntriesOf(&host));
		}

		// Ctrl+I from the reasons: all three together, comma-joined, each once although every Sync runs every frame. Old behaviour: no
		// Sync entries, no line. Negative control: before any Sync, no "(demand:" line.
		TEST_METHOD(ThreeConsumersShareOneRaiseNamedOnCtrlIWithoutDuplicates)
		{
			HdrInference::SyncSceneDemand(nullptr, false);
			Rig rig;
			HubScope hub(rig.Demand());
			ClearSceneDemand clearHdr(rig.Host());
			VpFrameAnalysis::Host frameHost;
			frameHost.Owner(rig.Host()).Configure(false);
			rig.Start();
			rig.Frame(1);
			Assert::IsFalse(Has(rig.Lines(RE::StatusKind::Lines), "frame-analysis store on (demand:"), L"negative control: no consumer, no line");

			SourceResolutionMonitor::Monitor mon;
			VpMotion::VectorEngine engine;
			for (int64_t s = 2; s <= 5; ++s)
			{
				mon.SyncSceneDemand(rig.Host(), true);
				engine.SyncSceneDemand(rig.Host(), true);
				HdrInference::SyncSceneDemand(rig.Host(), true);
				rig.Frame(s);
			}
			const std::string all = std::string(kReasonSrm) + ", " + kReasonMotion + ", " + kReasonHdr;
			AssertRaisedFor(rig, frameHost, all);
			Assert::IsTrue(Has(rig.Lines(RE::StatusKind::Lines), "analysis lane on (demand: " + all + ")"), L"the lane line names them too");

			engine.SyncSceneDemand(rig.Host(), false);
			rig.Frame(6);
			AssertRaisedFor(rig, frameHost, std::string(kReasonSrm) + ", " + kReasonHdr);
			mon.SyncSceneDemand(rig.Host(), false);
			HdrInference::SyncSceneDemand(rig.Host(), false);
			rig.Frame(7);
			Assert::IsTrue(rig.sk.RaiseReasonOf(rig.Host()).empty());
			Assert::IsFalse(frameHost.Enabled());
		}

		// Spec item 4: the StoreOff text names the configuration AND that no consumer raised the store. The text is shown where the lane
		// runs and the renderer's store is off (SkeletonModuleTests TheVectorCutVetoStateIsShown's shape: analysis_lane=on, a store that
		// is not raised). Old behaviour (a RUN-TIME failure on the base): "frame-analysis store off (frame_analysis_store=false)".
		// Negative control: the same rig with the store on shows no StoreOff text (the extraction below can tell them apart).
		TEST_METHOD(TheStoreOffVetoTextNamesTheConfigurationAndNoConsumerDemand)
		{
			const char* const laneOn = "[vpv.skeleton]\nanalysis_lane=on\n";
			for (int storeOn = 0; storeOn <= 1; ++storeOn)
			{
				Rig rig(laneOn);
				FrameAnalysis::Store store(FrameAnalysis::RingDepth(4, 4));
				store.SetEnabled(storeOn != 0);
				Tap::SetStore(rig.Host(), &store);
				struct Unregister
				{
					const void* h;
					~Unregister() { Tap::SetStore(h, nullptr); }
				} unregister{ rig.Host() };
				rig.Start();
				for (int64_t s = 1; s <= 4; ++s)
					rig.Frame(s);
				const std::string reply = rig.Command();
				const size_t at = reply.find("vector cut veto off (frame-analysis store idle (no active consumer demand)");
				if (storeOn != 0)
				{
					Assert::IsTrue(at == std::string::npos, L"negative control: store on, no StoreOff text");
					Assert::IsTrue(reply.find("vector cut veto on") != std::string::npos);
					continue;
				}
				Assert::IsTrue(at != std::string::npos, L"precondition: StoreOff idle wording is shown (A10)");
				Assert::IsTrue(HasId(rig.Lines(RE::StatusKind::Fallbacks), "skeleton_scene_veto"), L"and engaged visibly");
				const size_t end = reply.find(" vector pair(s) refused", at);   // the veto clause ends where the refusal count begins
				const std::string text = reply.substr(at, end == std::string::npos ? std::string::npos : end - at);
				Assert::IsTrue(text.find("no active consumer demand") != std::string::npos, L"names that no active consumer raised demand (A10)");
			}
		}
	};
}
