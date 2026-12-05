// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Q0-A part 2: SettingsStamp, FramesInFlight, ResyncInject and the LED reader helper.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/FramesInFlight.h>
#include <VP-V/core/Indicator.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_compensation/LedResyncPolicy.h>
#include <VP-V/modules/input/signal/ResyncInject.h>
#include <VP-V/modules/input/signal/SettingsStamp.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <VP-V/tests/support/LedDriveTestSupport.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace VpResync;
using VpIndicator::Bit;

namespace Tests
{
	namespace ResyncQ0
	{
		using Map = std::map<std::string, std::string>;

		SettingsStamp::Getter From(const Map& m)
		{
			return [&m](const std::string& key, std::string& value) {
				const auto it = m.find(key);
				if (it == m.end())
					return false;
				value = it->second;
				return true;
			};
		}

		// Records every call the LED resync policy makes (P6-LEDRESYNC: FULL -> OnSourceRestart,
		// else TIMING -> ResetPeriodSmoothing, else nothing).
		struct FakeLed
		{
			int restarts = 0;
			uint64_t seq = 0;
			double fps = -1.0;
			int periodResets = 0;
			double periodFps = -1.0;
			void OnSourceRestart(uint64_t s, double f) { ++restarts; seq = s; fps = f; }
			void ResetPeriodSmoothing(double f) { ++periodResets; periodFps = f; }
		};

		// P6-LEDRESYNC negative control: the policy with FULL and TIMING swapped in priority (TIMING
		// checked first). The FULL|TIMING contract check must reject it.
		struct SwappedPriorityPolicy
		{
			template <class LedModule>
			VpResync::ResyncAction operator()(LedModule& led, VpIndicator::CounterMask changed, uint64_t seq, double hz) const
			{
				if ((changed & VpIndicator::Bit(VpIndicator::kTiming)) != 0) {
					led.ResetPeriodSmoothing(hz);
					return VpResync::ResyncAction::PeriodReset;
				}
				if ((changed & VpIndicator::Bit(VpIndicator::kFull)) != 0) {
					led.OnSourceRestart(seq, hz);
					return VpResync::ResyncAction::Restart;
				}
				return VpResync::ResyncAction::None;
			}
		};

		// The production policy as a callable, so the same contract check runs on it and on the mutant.
		struct ProductionPolicy
		{
			template <class LedModule>
			VpResync::ResyncAction operator()(LedModule& led, VpIndicator::CounterMask changed, uint64_t seq, double hz) const
			{
				return VpResync::ApplyToLed(led, changed, seq, hz);
			}
		};

		// The FULL-wins contract: FULL|TIMING restarts the LED exactly once and never resets the period
		// smoothing on its own (OnSourceRestart already restarts it at the new rate).
		template <class Policy>
		bool FullWinsOverTiming(const Policy& policy)
		{
			FakeLed led;
			const VpIndicator::CounterMask both = VpIndicator::Bit(VpIndicator::kFull) | VpIndicator::Bit(VpIndicator::kTiming);
			const VpResync::ResyncAction act = policy(led, both, 7, 25.0);
			return act == VpResync::ResyncAction::Restart && led.restarts == 1 && led.periodResets == 0;
		}

		ResyncInject::Getter Env(const char* value)
		{
			return [value](const char* name) -> const char* { return std::strcmp(name, "VP_RESYNC_INJECT") == 0 ? value : nullptr; };   // only the arming variable
		}

		// SW-DRIVE (SCO-D-2, SCO-D-3): mode compensate with the CNTR assist on a stand-in Barco projector, on the
		// test's manual clock, set up as LedDriveCompensateTests::ModuleCntrAssistPairsWithTheModelledLed runs it
		// (its Assisted() recipe and the faster rate preset). Each frame shows a dark scene (code 18) with a sustained
		// 1% highlight (code 230): the LED dims as far as CNTR's headroom allows, so the assist raises CNTR above 50.
		struct AssistRig
		{
			std::shared_ptr<FakeProjector> projector = std::make_shared<FakeProjector>();
			TestClock clock;
			LedDrive::ProjectorConfig port = FastBarcoPortConfig();
			LedDrive::LedDriveConfig config;
			int frame = 0;
			// Last: destroyed first (its Stop() runs while the clock and the projector still exist).
			std::unique_ptr<LedDrive::LedDriveModule> module;

			static constexpr double kFps = 60.0;

			AssistRig()
			{
				projector->contrast = 50;   // the projector is at CNTR 50: the start-up sends no CNTR
				config.enabled = true;
				config.mode = LedDrive::Mode::Compensate;
				config.ledFloor = 60;
				config.ledFloorReactive = 60;
				LedDrive::ParseCurve("0:60, 20:60, 40:200, 70:230, 100:255, 255:255", config.curve);
				config.maxCutDip = 0.0;
				config.shapedRecovery = false;
				config.blackPreliftMax = 255;
				config.cntrAssist = true;
				LedDrive::ApplyRatePreset(config, true);
				// CNTR lands whole after cntr_latency_ms (no settle ramp), so the model holds exactly one landed
				// value: pairing.Light(c) = (c / 50)^compensation_eotf.
				port.cntrSettleMs = 0;
				const std::shared_ptr<FakeProjector> shared = projector;
				module = std::make_unique<LedDrive::LedDriveModule>(port, config,
					[shared] { return std::make_unique<FakePort>(shared); }, clock);
				Bind(clock, *module, projector);
			}

			bool StartDriving()
			{
				module->Start();
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
				while (std::chrono::steady_clock::now() < deadline)
				{
					if (module->DrivingProjector() && projector->light == 255)
						return true;
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				return false;
			}

			static LedDrive::RawMeasurement DarkSceneWithHighlight()
			{
				const uint32_t blocks = 10000, bright = 100;
				LedDrive::RawMeasurement raw{};
				raw.histogram[18] += blocks - bright;
				raw.histogram[230] += bright;
				raw.blocks = blocks;
				raw.sum = static_cast<uint32_t>((18.0 * (blocks - bright) + 230.0 * bright) * LedDrive::SUM_SCALE);
				return raw;
			}

			// One output frame at the next 60 Hz time (sequence 0, as the module tests run it). `measure`: the
			// frame's statistics arrive first (else none: after a restart, compensate does not step without them).
			void Frame(bool measure)
			{
				++frame;
				if (measure)
					module->SubmitMeasurement(DarkSceneWithHighlight());
				BeginFrameOn(clock, *module, 0, frame * 1000.0 / kFps);
			}

			double ContrastLight(int contrast) const { return std::pow(contrast / 50.0, config.compensationEotf); }
		};

		// SCO-D-3: runs frames until the frame whose BeginFrame took a CNTR above 50 into the module's landing queue
		// (the projector reported a new CNTR write before that frame, so this frame's status read queued it) while
		// an earlier assist CNTR had already landed (the CNTR model above 50's light, 1.0). Returns that CNTR, or -1.
		// The caller acts right after that frame, before the clock settles again.
		int RunToQueuedCntr(AssistRig& rig, int maxFrames)
		{
			int seen = rig.module->ProjectorStatus().contrastSends;
			for (int i = 0; i < maxFrames; ++i)
			{
				const LedDrive::DriverStatus before = rig.module->ProjectorStatus();
				const bool fresh = before.contrastSends != seen && before.lastSentContrast > 50;
				seen = before.contrastSends;
				const double landedLight = rig.module->ModelledContrastLight();
				rig.Frame(true);
				if (fresh && landedLight > 1.0 + 1e-9)
					return before.lastSentContrast;
				if (!rig.clock.Settle())
					return -1;
			}
			return -1;
		}

		// SCO-D-2: runs frames until the assist holds CNTR above 50 and the projector has it. False when it never does.
		bool RunToRaisedCntr(AssistRig& rig, int maxFrames)
		{
			for (int i = 0; i < maxFrames; ++i)
			{
				rig.Frame(true);
				if (!rig.clock.Settle())
					return false;
				const int assist = rig.module->AssistContrast();
				if (assist > 50 && rig.projector->contrast == assist)
					return true;
			}
			return false;
		}

		// The ":CNTR50" writes in `writes` from index `from` on.
		int Cntr50WritesFrom(const std::vector<std::string>& writes, size_t from)
		{
			int count = 0;
			for (size_t i = from; i < writes.size(); ++i)
				count += writes[i] == ":CNTR50\r" ? 1 : 0;
			return count;
		}

		// SCO-D-2 outcome of one run: the restart (or, for the control, none) after the assist raised CNTR.
		struct BaselineOutcome
		{
			bool raised = false;
			int raisedTo = 0;
			int paired = -1;
			int projectorContrast = -1;
			int cntr50Writes = 0;
		};

		BaselineOutcome RunAssistThenMaybeRestart(bool restart)
		{
			AssistRig rig;
			BaselineOutcome out;
			if (!rig.StartDriving())
				return out;
			out.raised = RunToRaisedCntr(rig, 900);
			if (!out.raised)
				return out;
			out.raisedTo = rig.module->AssistContrast();
			const size_t writesBefore = rig.projector->Writes().size();
			if (restart)
				VpResync::ApplyToLed(*rig.module, VpIndicator::Bit(VpIndicator::kFull), 0, AssistRig::kFps);
			rig.clock.Settle();
			out.paired = rig.module->PairedContrastForTest();
			out.projectorContrast = rig.projector->contrast;
			out.cntr50Writes = Cntr50WritesFrom(rig.projector->Writes(), writesBefore);
			return out;
		}

		// SCO-D-3 outcome of one run: the CNTR model at every frame after the queued CNTR (restart or not).
		struct LandingOutcome
		{
			int queued = -1;
			double queuedLight = 0.0;
			std::vector<double> modelled;
		};

		LandingOutcome RunQueuedCntrThenMaybeRestart(bool restart)
		{
			AssistRig rig;
			LandingOutcome out;
			if (!rig.StartDriving())
				return out;
			out.queued = RunToQueuedCntr(rig, 900);
			if (out.queued <= 50)
				return out;
			out.queuedLight = rig.ContrastLight(out.queued);
			if (restart)
				VpResync::ApplyToLed(*rig.module, VpIndicator::Bit(VpIndicator::kFull), 0, AssistRig::kFps);
			rig.clock.Settle();
			// The window: the queued CNTR was written before the capture frame and lands cntr_latency_ms after its
			// write, on the frame nearest that time (LedDriveModule::LandsLocked: within half a frame). Two latencies
			// of frames plus one cover that landing (and the 50 the restart sends) at any phase:
			// ceil(2 x 80 ms / 16.67 ms) + 1 = 11 frames at the default cntr_latency_ms and 60 Hz.
			const double periodMs = 1000.0 / AssistRig::kFps;
			const int window = static_cast<int>(std::ceil(2.0 * rig.port.cntrLatencyMs / periodMs)) + 1;
			for (int k = 0; k < window; ++k)
			{
				rig.Frame(false);   // no new statistics in either run: the only difference is the restart
				rig.clock.Settle();
				out.modelled.push_back(rig.module->ModelledContrastLight());
			}
			return out;
		}
	}

	TEST_CLASS(SettingsStampTests)
	{
	public:
		TEST_METHOD(FirstConfigureOnlyRecords)
		{
			VpIndicator::Indicator ind(VpIndicator::NextEra(), 64);
			SettingsStamp stamp;
			ResyncQ0::Map m{ { "motion_engine", "nvof" }, { "render_ahead", "auto" } };
			const SettingsStamp::Result r = stamp.Configure(ResyncQ0::From(m), &ind, 5);
			Assert::IsTrue(r.first);
			Assert::AreEqual<uint32_t>(0, r.advanced);
			for (int c = 0; c < int(VpIndicator::kCounterCount); ++c)
				Assert::AreEqual<uint32_t>(0, ind.Total(VpIndicator::Counter(c)));
		}

		TEST_METHOD(UnchangedReconfigureAdvancesNothing)
		{
			VpIndicator::Indicator ind(VpIndicator::NextEra(), 64);
			SettingsStamp stamp;
			ResyncQ0::Map m{ { "motion_engine", "nvof" } };
			stamp.Configure(ResyncQ0::From(m), &ind, 1);
			const SettingsStamp::Result r = stamp.Configure(ResyncQ0::From(m), &ind, 2);
			Assert::IsFalse(r.first);
			Assert::AreEqual<uint32_t>(0, r.advanced);
			Assert::AreEqual<uint32_t>(0, ind.Total(VpIndicator::kSettingsMotion));
		}

		TEST_METHOD(OnlyTheChangedDomainAdvances)
		{
			VpIndicator::Indicator ind(VpIndicator::NextEra(), 64);
			SettingsStamp stamp;
			ResyncQ0::Map m{ { "motion_engine", "nvof" }, { "rebase_kernel_match", "1" }, { "subtitle_fit", "0" },
				{ "render_ahead", "auto" } };
			stamp.Configure(ResyncQ0::From(m), &ind, 1);

			m["motion_engine"] = "matcher";
			SettingsStamp::Result r = stamp.Configure(ResyncQ0::From(m), &ind, 3);
			Assert::AreEqual<uint32_t>(Bit(VpIndicator::kSettingsMotion), r.advanced);
			Assert::AreEqual<uint32_t>(1, ind.Total(VpIndicator::kSettingsMotion));
			Assert::AreEqual<uint32_t>(0, ind.Total(VpIndicator::kSettingsRebase));
			Assert::AreEqual<uint32_t>(0, ind.Total(VpIndicator::kSettingsAnalysis));
			Assert::AreEqual<uint32_t>(0, ind.Total(VpIndicator::kSettingsOutput));

			m["rebase_kernel_match"] = "0";
			r = stamp.Configure(ResyncQ0::From(m), &ind, 4);
			Assert::AreEqual<uint32_t>(Bit(VpIndicator::kSettingsRebase), r.advanced);
			m["subtitle_fit"] = "1";
			r = stamp.Configure(ResyncQ0::From(m), &ind, 5);
			Assert::AreEqual<uint32_t>(Bit(VpIndicator::kSettingsAnalysis), r.advanced);
			m["render_ahead"] = "off";
			r = stamp.Configure(ResyncQ0::From(m), &ind, 6);
			Assert::AreEqual<uint32_t>(Bit(VpIndicator::kSettingsOutput), r.advanced);
			Assert::AreEqual<uint32_t>(1, ind.Total(VpIndicator::kSettingsOutput));

			// The Advance carries the SettingsApply cause and the stamp's fromSeq.
			VpIndicator::Event ev[8];
			const size_t n = ind.Snapshot(ev, 8);
			Assert::AreEqual<size_t>(4, n);
			Assert::IsTrue(ev[0].cause == Cause::SettingsApply && ev[0].counter == VpIndicator::kSettingsMotion);
			Assert::AreEqual<uint64_t>(3, ev[0].fromSeq);
		}

		TEST_METHOD(AKeyInTwoDomainsMovesBoth)
		{
			VpIndicator::Indicator ind(VpIndicator::NextEra(), 64);
			SettingsStamp stamp;
			ResyncQ0::Map m{ { "source_resolution", "auto" } };
			stamp.Configure(ResyncQ0::From(m), &ind, 1);
			m["source_resolution"] = "1080";
			const SettingsStamp::Result r = stamp.Configure(ResyncQ0::From(m), &ind, 2);
			Assert::AreEqual<uint32_t>(Bit(VpIndicator::kSettingsRebase) | Bit(VpIndicator::kSettingsAnalysis), r.advanced);
		}

		TEST_METHOD(KeyOrderDoesNotMatter)
		{
			SettingsStamp a, b;
			a.SetDomainKeys(SettingsStamp::Domain::Motion, { "k1", "k2", "k3" });
			b.SetDomainKeys(SettingsStamp::Domain::Motion, { "k3", "k1", "k2", "k1" });
			ResyncQ0::Map m{ { "k1", "a" }, { "k2", "b" }, { "k3", "c" } };
			Assert::IsTrue(a.HashDomain(SettingsStamp::Domain::Motion, ResyncQ0::From(m)) ==
				b.HashDomain(SettingsStamp::Domain::Motion, ResyncQ0::From(m)));
			ResyncQ0::Map changed{ { "k1", "a" }, { "k2", "B" }, { "k3", "c" } };
			Assert::IsTrue(a.HashDomain(SettingsStamp::Domain::Motion, ResyncQ0::From(m)) !=
				b.HashDomain(SettingsStamp::Domain::Motion, ResyncQ0::From(changed)));
		}

		TEST_METHOD(MissingKeyDiffersFromEmptyValue)
		{
			SettingsStamp s;
			s.SetDomainKeys(SettingsStamp::Domain::Output, { "only" });
			ResyncQ0::Map missing;
			ResyncQ0::Map empty{ { "only", "" } };
			Assert::IsTrue(s.HashDomain(SettingsStamp::Domain::Output, ResyncQ0::From(missing)) !=
				s.HashDomain(SettingsStamp::Domain::Output, ResyncQ0::From(empty)));

			VpIndicator::Indicator ind(VpIndicator::NextEra(), 64);
			s.Configure(ResyncQ0::From(missing), &ind, 1);
			const SettingsStamp::Result r = s.Configure(ResyncQ0::From(empty), &ind, 2);
			Assert::AreEqual<uint32_t>(Bit(VpIndicator::kSettingsOutput), r.advanced, L"missing -> empty is a change");
		}

		TEST_METHOD(NullIndicatorOnlyRecords)
		{
			SettingsStamp s;
			ResyncQ0::Map m{ { "motion_engine", "a" } };
			s.Configure(ResyncQ0::From(m), nullptr, 1);
			m["motion_engine"] = "b";
			const SettingsStamp::Result r = s.Configure(ResyncQ0::From(m), nullptr, 2);
			Assert::AreEqual<uint32_t>(0, r.advanced);
			ResyncQ0::Map again{ { "motion_engine", "b" } };
			Assert::AreEqual<uint32_t>(0, s.Configure(ResyncQ0::From(again), nullptr, 3).advanced);
		}

		TEST_METHOD(ReKeyingADomainRerecordsWithoutAdvance)
		{
			VpIndicator::Indicator ind(VpIndicator::NextEra(), 64);
			SettingsStamp s;
			ResyncQ0::Map m{ { "motion_engine", "a" }, { "x", "1" } };
			s.Configure(ResyncQ0::From(m), &ind, 1);
			s.SetDomainKeys(SettingsStamp::Domain::Motion, { "motion_engine", "x" });
			Assert::IsFalse(s.Recorded(SettingsStamp::Domain::Motion));
			const SettingsStamp::Result r = s.Configure(ResyncQ0::From(m), &ind, 2);
			Assert::AreEqual<uint32_t>(0, r.advanced);
			Assert::IsTrue(r.first);
		}

		TEST_METHOD(DefaultTableIsFilled)
		{
			SettingsStamp s;
			Assert::IsTrue(s.DomainKeys(SettingsStamp::Domain::Motion).size() > 10);
			Assert::AreEqual<size_t>(3, s.DomainKeys(SettingsStamp::Domain::Rebase).size());
			Assert::IsTrue(!s.DomainKeys(SettingsStamp::Domain::Analysis).empty());
			Assert::IsTrue(!s.DomainKeys(SettingsStamp::Domain::Output).empty());
		}

		TEST_METHOD(AdvanceGraphWritesTheGraphCounter)
		{
			VpIndicator::Indicator ind(VpIndicator::NextEra(), 64);
			Assert::AreEqual<uint64_t>(7, SettingsStamp::AdvanceGraph(ind, 7));
			Assert::AreEqual<uint32_t>(1, ind.Total(VpIndicator::kGraph));
			VpIndicator::Event ev[2];
			Assert::AreEqual<size_t>(1, ind.Snapshot(ev, 2));
			Assert::IsTrue(ev[0].cause == Cause::GraphRebuild && ev[0].counter == VpIndicator::kGraph);
		}
	};

	TEST_CLASS(FramesInFlightTests)
	{
	public:
		TEST_METHOD(IsTheSumPlusOne)
		{
			Assert::AreEqual<size_t>(1, FramesInFlight(0, 0, 0, 0, 0));
			Assert::AreEqual<size_t>(1 + 20 + 6 + 4 + 2 + 1, FramesInFlight(20, 6, 4, 2, 1));
		}

		TEST_METHOD(SaturatesInsteadOfWrapping)
		{
			const size_t max = std::numeric_limits<size_t>::max();
			Assert::IsTrue(FramesInFlight(max, 5, 5, 5, 5) == max);
			Assert::IsTrue(FramesInFlight(max - 1, 1, 0, 0, 0) == max);
			Assert::IsTrue(FramesInFlight(1, max, max, max, max) == max);
		}

		TEST_METHOD(RingHoldsEveryFrameInFlightAtRenderAheadTwoLaneLeadOne)
		{
			const size_t frames = FramesInFlight(20, 6, 4, 2, 1);   // 34
			Assert::AreEqual<size_t>(34, frames);
			VpIndicator::Indicator ind(VpIndicator::NextEra(), VpIndicator::Indicator::RequiredCapacity(frames));
			Assert::AreEqual<size_t>(256, ind.Capacity());   // NextPow2(34 * 4)
			const VpIndicator::Counter counters[VpIndicator::Indicator::kMaxEventsPerFrame] = {
				VpIndicator::kContinuity, VpIndicator::kTiming, VpIndicator::kContinuity, VpIndicator::kGraph };
			for (size_t f = 1; f <= frames; ++f)
				for (size_t e = 0; e < VpIndicator::Indicator::kMaxEventsPerFrame; ++e)
					ind.Advance(counters[e], Cause::GapOther, f);   // nothing sealed: all unsealed frames
			Assert::AreEqual<uint32_t>(0, ind.PrematureFolds());
		}

		TEST_METHOD(UndersizedRingFoldsPrematurely)
		{
			// Without the render-ahead depth and the lane lead: 31 frames -> 124 events -> a 128 ring,
			// but 34 frames write 136 events into it.
			const size_t frames = FramesInFlight(20, 6, 4, 2, 1);
			const size_t undersized = frames - 2 - 1;
			VpIndicator::Indicator ind(VpIndicator::NextEra(), VpIndicator::Indicator::RequiredCapacity(undersized));
			Assert::AreEqual<size_t>(128, ind.Capacity());
			for (size_t f = 1; f <= frames; ++f)
				for (size_t e = 0; e < VpIndicator::Indicator::kMaxEventsPerFrame; ++e)
					ind.Advance(VpIndicator::kContinuity, Cause::GapOther, f);
			Assert::IsTrue(ind.PrematureFolds() > 0);
		}
	};

	TEST_CLASS(ResyncInjectTests)
	{
	public:
		TEST_METHOD(UnarmedIsInert)
		{
			ResyncInject inj(ResyncQ0::Env(nullptr));
			Assert::IsFalse(inj.Armed());
			Assert::AreEqual<std::string>("not armed", inj.Invoke("resync.inject", "seek"));
			Assert::AreEqual<std::string>("not armed", inj.Invoke("resync.inject", "gap 5"));
			ResyncInject::Request r;
			Assert::IsFalse(inj.Poll(r));
			Assert::AreEqual<uint32_t>(0, inj.TakeGapFramesToDrop());
			Assert::AreEqual<uint32_t>(0, inj.TakeStallMs());
			Assert::AreEqual(1.0, inj.TimestampScale(), 0.0);
			Assert::AreEqual<std::string>("", inj.StatusText());
			inj.ApplyRate(500);
			Assert::AreEqual(1.0, inj.TimestampScale(), 0.0, L"ApplyRate ignored unarmed");
		}

		TEST_METHOD(OnlyExactlyOneArms)
		{
			const char* const values[] = { "0", "", "true", "11", "1 ", "yes" };
			for (const char* v : values)
			{
				ResyncInject inj(ResyncQ0::Env(v));
				Assert::IsFalse(inj.Armed());
			}
			ResyncInject armed(ResyncQ0::Env("1"));
			Assert::IsTrue(armed.Armed());
			Assert::AreEqual<std::string>("resync injection armed", armed.StatusText());
		}

		TEST_METHOD(EveryKindParsesWhenArmed)
		{
			ResyncInject inj(ResyncQ0::Env("1"));
			Assert::AreEqual<std::string>("ok: queued seek", inj.Invoke("resync.inject", "seek"));
			Assert::AreEqual<std::string>("ok: queued reset", inj.Invoke("resync.inject", "reset"));
			Assert::AreEqual<std::string>("ok: queued inplace", inj.Invoke("resync.inject", "inplace"));
			Assert::AreEqual<std::string>("ok: queued rebuild", inj.Invoke("resync.inject", "rebuild"));
			Assert::AreEqual<std::string>("ok: queued gap", inj.Invoke("resync.inject", "gap 3"));
			Assert::AreEqual<std::string>("ok: queued rate", inj.Invoke("resync.inject", "rate -250"));
			Assert::AreEqual<std::string>("ok: queued stall", inj.Invoke("resync.inject", "stall 40"));
			Assert::AreEqual<std::string>("ok: queued capture_restart", inj.Invoke("resync.inject", "capture_restart"));
			const ResyncInject::Kind order[] = { ResyncInject::Kind::Seek, ResyncInject::Kind::Reset,
				ResyncInject::Kind::InPlace, ResyncInject::Kind::Rebuild, ResyncInject::Kind::Gap,
				ResyncInject::Kind::Rate, ResyncInject::Kind::Stall, ResyncInject::Kind::CaptureRestart };
			const int64_t values[] = { 0, 0, 0, 0, 3, -250, 40, 0 };
			for (size_t i = 0; i < 8; ++i)
			{
				ResyncInject::Request r;
				Assert::IsTrue(inj.Poll(r));
				Assert::IsTrue(r.kind == order[i]);
				Assert::IsTrue(r.value == values[i]);
			}
			ResyncInject::Request none;
			Assert::IsFalse(inj.Poll(none));
		}

		TEST_METHOD(BadArgumentsAreRejected)
		{
			ResyncInject inj(ResyncQ0::Env("1"));
			const char* const bad[] = { "", "   ", "bogus", "gap", "gap 0", "gap -1", "gap 1001", "gap abc", "gap 1.5",
				"gap 3 4", "rate", "rate 1000001", "rate -1000001", "rate x", "rate -", "stall", "stall 0",
				"stall 60001", "stall 1234567890", "seek 3", "reset 1", "capture_restart 2" };
			for (const char* a : bad)
			{
				const std::string out = inj.Invoke("resync.inject", a);
				Assert::IsTrue(out.rfind("error: ", 0) == 0);
			}
			Assert::IsTrue(inj.Invoke("other.command", "seek").rfind("error: ", 0) == 0);
			ResyncInject::Request r;
			Assert::IsFalse(inj.Poll(r), L"rejected requests queue nothing");
			Assert::AreEqual<uint32_t>(0, inj.TakeGapFramesToDrop());
			Assert::AreEqual(1.0, inj.TimestampScale(), 0.0);
		}

		TEST_METHOD(BoundariesAreAccepted)
		{
			ResyncInject inj(ResyncQ0::Env("1"));
			Assert::AreEqual<std::string>("ok: queued gap", inj.Invoke("resync.inject", "gap 1000"));
			Assert::AreEqual<std::string>("ok: queued stall", inj.Invoke("resync.inject", "stall 60000"));
			Assert::AreEqual<std::string>("ok: queued rate", inj.Invoke("resync.inject", "rate 1000000"));
			Assert::AreEqual<std::string>("ok: queued rate", inj.Invoke("resync.inject", "rate -1000000"));
			Assert::AreEqual<std::string>("ok: queued rate", inj.Invoke("resync.inject", "rate 0"));
			Assert::AreEqual(1.0, inj.TimestampScale(), 0.0);
		}

		TEST_METHOD(QueueIsBoundedAtSixteen)
		{
			ResyncInject inj(ResyncQ0::Env("1"));
			for (int i = 0; i < 16; ++i)
				Assert::AreEqual<std::string>("ok: queued seek", inj.Invoke("resync.inject", "seek"));
			Assert::AreEqual<std::string>("error: queue full", inj.Invoke("resync.inject", "seek"));
			// A full queue applies nothing: no gap was added.
			Assert::AreEqual<std::string>("error: queue full", inj.Invoke("resync.inject", "gap 9"));
			Assert::AreEqual<uint32_t>(0, inj.TakeGapFramesToDrop());
			ResyncInject::Request r;
			Assert::IsTrue(inj.Poll(r));
			Assert::AreEqual<std::string>("ok: queued gap", inj.Invoke("resync.inject", "gap 9"), L"a slot is free again");
			size_t n = 0;
			while (inj.Poll(r))
				++n;
			Assert::AreEqual<size_t>(16, n);
		}

		TEST_METHOD(AdapterAccessors)
		{
			ResyncInject inj(ResyncQ0::Env("1"));
			inj.Invoke("resync.inject", "gap 3");
			inj.Invoke("resync.inject", "gap 4");
			Assert::AreEqual<uint32_t>(7, inj.TakeGapFramesToDrop());
			Assert::AreEqual<uint32_t>(0, inj.TakeGapFramesToDrop(), L"taken once");
			inj.Invoke("resync.inject", "stall 120");
			Assert::AreEqual<uint32_t>(120, inj.TakeStallMs());
			Assert::AreEqual<uint32_t>(0, inj.TakeStallMs());
			Assert::AreEqual(1.0, inj.TimestampScale(), 0.0);
			inj.Invoke("resync.inject", "rate 1000");
			Assert::AreEqual(1.001, inj.TimestampScale(), 1e-12);
			inj.Invoke("resync.inject", "rate -500000");
			Assert::AreEqual(0.5, inj.TimestampScale(), 1e-12);
			inj.ApplyRate(2000000);   // clamped to the range
			Assert::AreEqual(2.0, inj.TimestampScale(), 1e-12);
		}
	};

	TEST_CLASS(LedResyncPolicyTests)
	{
	public:
		// P6-LEDRESYNC: the one LED resync policy (VpResync::ApplyToLed) that production's
		// DynamicDriveFrame::OnResync goes through.
		TEST_METHOD(FullRestartsTheLedOnceWithSeqAndRate)
		{
			ResyncQ0::FakeLed led;
			const ResyncAction act = VpResync::ApplyToLed(led, Bit(VpIndicator::kFull), 42, 59.94);
			Assert::IsTrue(act == ResyncAction::Restart, L"FULL -> Restart");
			Assert::AreEqual(1, led.restarts);
			Assert::AreEqual<uint64_t>(42, led.seq);
			Assert::AreEqual(59.94, led.fps, 1e-12);
			Assert::AreEqual(0, led.periodResets, L"FULL alone does not reset the period separately");
			// 0 = rate unknown, passed through unchanged.
			Assert::IsTrue(VpResync::ApplyToLed(led, Bit(VpIndicator::kFull) | Bit(VpIndicator::kContinuity), 43, 0.0) == ResyncAction::Restart);
			Assert::AreEqual(2, led.restarts);
			Assert::AreEqual<uint64_t>(43, led.seq);
			Assert::AreEqual(0.0, led.fps, 0.0, L"0 = rate unknown, passed through");
			Assert::AreEqual(0, led.periodResets);
		}

		TEST_METHOD(FullTakesPriorityOverTiming)
		{
			ResyncQ0::FakeLed led;
			const ResyncAction act = VpResync::ApplyToLed(led, Bit(VpIndicator::kFull) | Bit(VpIndicator::kTiming), 50, 23.976);
			Assert::IsTrue(act == ResyncAction::Restart, L"FULL|TIMING -> Restart");
			Assert::AreEqual(1, led.restarts);
			Assert::AreEqual<uint64_t>(50, led.seq);
			Assert::AreEqual(23.976, led.fps, 1e-12);
			Assert::AreEqual(0, led.periodResets, L"FULL|TIMING must not call ResetPeriodSmoothing");
			// Every counter at once (a new era) is a FULL.
			ResyncQ0::FakeLed all;
			Assert::IsTrue(VpResync::ApplyToLed(all, VpIndicator::kAllCounters, 51, 60.0) == ResyncAction::Restart);
			Assert::AreEqual(1, all.restarts);
			Assert::AreEqual(0, all.periodResets, L"kAllCounters must not call ResetPeriodSmoothing");
		}

		TEST_METHOD(TimingWithoutFullResetsThePeriodOnly)
		{
			ResyncQ0::FakeLed led;
			Assert::IsTrue(VpResync::ApplyToLed(led, Bit(VpIndicator::kTiming), 60, 50.0) == ResyncAction::PeriodReset,
				L"TIMING -> PeriodReset");
			Assert::AreEqual(1, led.periodResets);
			Assert::AreEqual(50.0, led.periodFps, 1e-12);
			Assert::AreEqual(0, led.restarts, L"TIMING never restarts the LED");
			// A continuity slip riding along does not turn TIMING into a restart.
			Assert::IsTrue(VpResync::ApplyToLed(led, Bit(VpIndicator::kTiming) | Bit(VpIndicator::kContinuity), 61, 0.0) ==
				ResyncAction::PeriodReset);
			Assert::AreEqual(2, led.periodResets);
			Assert::AreEqual(0.0, led.periodFps, 0.0, L"0 = rate unknown, passed through");
			Assert::AreEqual(0, led.restarts);
		}

		TEST_METHOD(ContinuityOnlyAndNothingDoNothing)
		{
			ResyncQ0::FakeLed led;
			Assert::IsTrue(VpResync::ApplyToLed(led, Bit(VpIndicator::kContinuity), 70, 24.0) == ResyncAction::None,
				L"CONTINUITY -> None (hold)");
			Assert::IsTrue(VpResync::ApplyToLed(led, 0, 71, 24.0) == ResyncAction::None, L"0 -> None");
			Assert::AreEqual(0, led.restarts);
			Assert::AreEqual(0, led.periodResets);
		}

		// Negative control (rule 14): the FULL-wins check accepts the production policy and rejects
		// a mutant with the FULL/TIMING priority swapped, so the priority assertions can fail.
		TEST_METHOD(SwappedFullTimingPriorityIsCaught)
		{
			Assert::IsTrue(ResyncQ0::FullWinsOverTiming(ResyncQ0::ProductionPolicy()), L"production: FULL wins");
			Assert::IsFalse(ResyncQ0::FullWinsOverTiming(ResyncQ0::SwappedPriorityPolicy()),
				L"the swapped-priority mutant must fail the FULL-wins contract");
		}

		TEST_METHOD(RealModuleRestartHoldsGainAndBaselinesCntr)
		{
			LedDrive::LedDriveConfig config;
			config.enabled = true;
			config.mode = LedDrive::Mode::Compensate;
			config.cntrAssist = false;
			LedDrive::LedDriveModule module(LedDrive::ProjectorConfig(), config);
			LedDrive::FrameStats prediction{};
			prediction.apl = 50.0;
			module.SubmitPrediction(105, prediction);
			Assert::IsTrue(module.PredictionFor(105, prediction));
			module.BeginFrameAt(100, 1000.0, 24.0);
			module.BeginFrameAt(101, 1041.7, 24.0);
			const uint64_t epoch = module.LookaheadEpoch();
			Assert::IsTrue(VpResync::ApplyToLed(module, Bit(VpIndicator::kContinuity), 102, 30.0) == ResyncAction::None);
			Assert::AreEqual(epoch, module.LookaheadEpoch());
			Assert::IsTrue(module.PredictionFor(105, prediction), L"a continuity slip keeps the look-ahead");
			// TIMING: the period smoothing restarts at the new rate; the look-ahead is kept.
			Assert::IsTrue(VpResync::ApplyToLed(module, Bit(VpIndicator::kTiming), 102, 50.0) == ResyncAction::PeriodReset);
			Assert::AreEqual(epoch, module.LookaheadEpoch(), L"TIMING does not restart the look-ahead");
			Assert::IsTrue(module.PredictionFor(105, prediction));
			Assert::AreEqual(20.0, module.FramePeriodMsForTest(), 1e-9);
			Assert::IsTrue(VpResync::ApplyToLed(module, Bit(VpIndicator::kFull), 102, 60.0) == ResyncAction::Restart);
			Assert::IsTrue(module.LookaheadEpoch() > epoch);
			Assert::IsFalse(module.PredictionFor(105, prediction), L"old predictions dropped on restart");
			Assert::IsFalse(module.HaveStatsForTest());
			Assert::AreEqual(50, module.PairedContrastForTest());
			Assert::AreEqual(1000.0 / 60.0, module.FramePeriodMsForTest(), 1e-9);
			module.ResetPeriodSmoothing(50.0);
			Assert::AreEqual(20.0, module.FramePeriodMsForTest(), 1e-9);
		}

		// SW-DRIVE SCO-D-2: RealModuleRestartHoldsGainAndBaselinesCntr runs with cntr_assist off and no driver, so CNTR
		// never leaves 50 and its "baseline 50" cannot fail. Here the assist first drives CNTR above 50 on the
		// projector; the FULL resync (through the production policy, VpResync::ApplyToLed) must put the pairing
		// back to 50 and send CNTR 50 to the port (OnSourceRestart's SetContrastAsync(50)).
		// GREEN at the base (OnSourceRestart already resets CNTR): a gap test. Negative control (rule 14): the same
		// run without the restart keeps CNTR above 50 and sends no CNTR 50, so each assertion fails when the reset
		// is missing (the "no CNTR reset" mutant).
		TEST_METHOD(RealModuleRestartReturnsAnAssistRaisedCntrToFifty)
		{
			const ResyncQ0::BaselineOutcome restarted = ResyncQ0::RunAssistThenMaybeRestart(true);
			Assert::IsTrue(restarted.raised, L"setup: the assist must raise CNTR above 50 on the projector");
			Assert::IsTrue(restarted.raisedTo > 50);
			Assert::AreEqual(50, restarted.paired, L"FULL resync: the assist's CNTR back to its baseline 50");
			Assert::IsTrue(restarted.cntr50Writes >= 1, L"FULL resync: CNTR 50 written to the projector");
			Assert::AreEqual(50, restarted.projectorContrast, L"FULL resync: the projector is back at CNTR 50");

			const ResyncQ0::BaselineOutcome control = ResyncQ0::RunAssistThenMaybeRestart(false);
			Assert::IsTrue(control.raised, L"control setup: the assist must raise CNTR above 50");
			Assert::IsTrue(control.paired > 50, L"negative control: without the restart the assist stays above 50");
			Assert::AreEqual(0, control.cntr50Writes, L"negative control: without the restart no CNTR 50 is written");
			Assert::IsTrue(control.projectorContrast > 50, L"negative control: the projector stays above 50");
		}

		// SW-DRIVE SCO-D-3: a CNTR the assist sent before a FULL resync, still waiting in the module's landing queue,
		// must never land after it. The restart sets CNTR's baseline 50 at once, so from the restart on the CNTR
		// model must hold 50's light (pairing.Light(50) = 1.0), and VP's gain (compensation / ModelledContrastLight,
		// see ModuleCntrAssistPairsWithTheModelledLed) uses CNTR 50.
		// RED at the base: OnSourceRestart clears neither landing queue nor the model, so the model keeps the
		// earlier landed assist CNTR (above 1.0) after the restart and the queued CNTR then lands
		// ((c / 50)^2.41 > 1.0; c = 51 already gives 1.049).
		// Negative control (rule 14): the same run without the restart lands the queued CNTR exactly
		// ((c / 50)^compensation_eotf within 1e-9: CNTR lands whole, cntr_settle_ms 0), so the window does reach
		// the landing and the check can fail.
		TEST_METHOD(RealModuleRestartDropsAQueuedCntrLanding)
		{
			const ResyncQ0::LandingOutcome restarted = ResyncQ0::RunQueuedCntrThenMaybeRestart(true);
			Assert::IsTrue(restarted.queued > 50,
				L"setup: a CNTR above 50 must be queued after an earlier one landed (the assist must step twice)");
			Assert::IsFalse(restarted.modelled.empty());
			for (size_t k = 0; k < restarted.modelled.size(); ++k)
			{
				// 1e-9: the model's value is exactly pairing.Light(50) = 1.0 once it holds 50 (no settle ramp).
				const std::wstring at = L"frame " + std::to_wstring(k + 1) + L" after the restart: CNTR model " +
					std::to_wstring(restarted.modelled[k]) + L", queued CNTR " + std::to_wstring(restarted.queued) +
					L" has light " + std::to_wstring(restarted.queuedLight);
				Assert::AreEqual(1.0, restarted.modelled[k], 1e-9, (L"the CNTR model must hold 50 after a FULL resync; " + at).c_str());
			}

			const ResyncQ0::LandingOutcome control = ResyncQ0::RunQueuedCntrThenMaybeRestart(false);
			Assert::IsTrue(control.queued > 50, L"control setup: a CNTR above 50 must be queued");
			bool landed = false;
			for (const double light : control.modelled)
				landed = landed || std::abs(light - control.queuedLight) <= 1e-9;
			Assert::IsTrue(landed, L"negative control: without the restart the queued CNTR lands inside the window");
		}
	};
}
