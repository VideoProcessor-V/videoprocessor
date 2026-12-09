// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CFA-2 (tests): the motion engine starts only for the owner-listed users (owner decision OD:1176, 11-15 Q1 users list OD:814,
// deband_vp alone no start OD:634; spec D:\codex\vp-handover\p3-audit\cf-a-spec.md "CFA-2"). Pure CPU, VectorDemand.h only.
//
// Contract (pinned by the spec): VectorDemand::Starts(Consumer) is true for SigmaDelta, ResidualStabilise and CameraFit;
// Reason::ReuseOnly is appended (after NoPairs); Input::synthesisRunsProducer is the host fact "the de-judder / hiccup synthesis
// demand runs the producer". The reuse-only consumers (GrainMap, DebandHold, DetailPulse, EntranceSegment, SourceMonitorPan,
// MotionIntent, TextureRestore, TemporalDetail) are served only while the producer runs for a starter or for that synthesis demand;
// otherwise they are unserved with Reason::ReuseOnly and the producer stays off. A deliberate design state: named in the engine
// status line from the unserved mask, never a Fallbacks entry.
//
// Fails on the base (08b3520a4): DecideForHost serves every non-synthesis want and sets producer = served != 0 (VectorDemand.h
// "d.producer = served != 0"), so the default configuration's SourceMonitorPan (source_resolution auto) and deband_vp's DebandHold
// start NVOF with no vector user. The contract names do not exist on the base (Starts, ReuseOnly, synthesisRunsProducer), so the
// file does not compile there; with the names added but the base decision kept, every assertion marked "fails on base" below fails
// on the producer / served / reason fields. Negative controls: the same wants plus a starter, or with synthesisRunsProducer, are
// served and run the producer (the base behaviour, which the owner decision keeps for those cases).
// Built without the test project's precompiled header (as VectorDemandTests): keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/motion/estimation/VectorDemand.h>

#include <initializer_list>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace VectorDemand;

namespace VectorDemandStartersTest
{
	namespace
	{
		// The default ON engine (vector_demand on, slots run, the standard queue ahead, pairs expected).
		Input Make(std::initializer_list<Consumer> wants)
		{
			Input in;
			in.enabled = true;
			in.slotsRun = true;
			in.queueAheadCapacity = 4;
			for (Consumer c : wants)
				in.wants[static_cast<int>(c)] = true;
			return in;
		}
		unsigned Bit(Consumer c) { return 1u << static_cast<int>(c); }
		bool Has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }
		std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		// The owner's users (Owner 2026-12-09 TD Pre-Compute Contract; OD:1176 / OD:814 / OD:818) that start the engine from VectorDemand.
		const Consumer kStarters[] = { Consumer::SigmaDelta, Consumer::ResidualStabilise, Consumer::TemporalDetail, Consumer::CameraFit };
		// Every other non-synthesis consumer reuses the vectors of a running producer.
		const Consumer kReuseOnly[] = { Consumer::GrainMap, Consumer::DebandHold, Consumer::DetailPulse, Consumer::EntranceSegment,
			Consumer::SourceMonitorPan, Consumer::MotionIntent, Consumer::TextureRestore };

		// The idle decision every reuse-only want set without a starter and without the synthesis demand gets.
		void AssertIdle(const Decision& d, unsigned reuse, const wchar_t* what)
		{
			Assert::IsFalse(d.producer, what);                        // fails on base: producer = served != 0
			Assert::IsFalse(d.estimate, what);
			Assert::AreEqual(0u, d.served, what);                     // fails on base: every want served
			Assert::AreEqual(reuse, d.unserved, what);                // fails on base: unserved 0
			Assert::IsTrue(d.reason == Reason::ReuseOnly, what);      // fails on base: Reason::Forward
			Assert::IsTrue(d.mode == Mode::Off, what);                // fails on base: Mode::Forward
			Assert::AreEqual(reuse, d.wants & reuse, what);           // the wants are still recorded
		}
	}

	TEST_CLASS(VectorDemandStartersTests)
	{
	public:
		// The starter set is exactly the owner's list; synthesis consumers keep their own path (not pinned here).
		TEST_METHOD(StartsIsTrueForTheOwnerUsersAndFalseForTheReuseOnlyConsumers)
		{
			for (Consumer c : kStarters)
				Assert::IsTrue(Starts(c), W(std::string("starter: ") + Name(c)).c_str());
			for (Consumer c : kReuseOnly)
				Assert::IsFalse(Starts(c), W(std::string("reuse only: ") + Name(c)).c_str());
			Assert::IsTrue(Starts(Consumer::TemporalDetail), L"TD Pre-Compute Contract: temporal detail is a standalone starter");
			Assert::IsFalse(ReuseOnly(Consumer::TemporalDetail), L"TD Pre-Compute Contract: temporal detail is not ReuseOnly");
			// Append-only enum: NoStarter stays retired at 8, NoPairs at 9, ReuseOnly appended after them.
			Assert::AreEqual(8, static_cast<int>(Reason::NoStarter));
			Assert::AreEqual(9, static_cast<int>(Reason::NoPairs));
			Assert::AreEqual(10, static_cast<int>(Reason::ReuseOnly), L"ReuseOnly appended, no index moved");
			Assert::IsFalse(Input().synthesisRunsProducer, L"the synthesis fact defaults to false (the host sets it)");
		}

		// The DEFAULT configuration wants only the source monitor (source_resolution auto): nothing starts (fails on base).
		TEST_METHOD(DefaultSourceMonitorAloneStartsNothing)
		{
			const Decision d = DecideForHost(Make({ Consumer::SourceMonitorPan }));
			AssertIdle(d, Bit(Consumer::SourceMonitorPan), L"source monitor alone: idle, unserved ReuseOnly");
			Assert::AreEqual(Bit(Consumer::SourceMonitorPan), d.wants, L"the want is recorded");
			// Negative control: the same want with the de-judder's synthesis demand running the producer is served (base behaviour).
			Input run = Make({ Consumer::SourceMonitorPan });
			run.synthesisRunsProducer = true;
			const Decision r = DecideForHost(run);
			Assert::IsTrue(r.producer && r.Serves(Consumer::SourceMonitorPan) && r.unserved == 0u, L"control: served with the producer");
			Assert::IsTrue(r.mode == Mode::Forward && r.reason == Reason::Forward, L"control: forward");
		}

		// OD:634: deband_vp on alone does not start the engine (fails on base); with the source monitor too, still nothing.
		TEST_METHOD(DebandHoldAloneStartsNothing)
		{
			AssertIdle(DecideForHost(Make({ Consumer::DebandHold })), Bit(Consumer::DebandHold), L"deband hold alone: idle");
			AssertIdle(DecideForHost(Make({ Consumer::DebandHold, Consumer::SourceMonitorPan })),
				Bit(Consumer::DebandHold) | Bit(Consumer::SourceMonitorPan), L"deband hold + source monitor: idle");
		}

		// Every reuse-only consumer alone, and all of them together, start nothing (fails on base for each).
		TEST_METHOD(EveryReuseOnlyWantWithoutAStarterStartsNothing)
		{
			unsigned all = 0;
			Input together = Make({});
			for (Consumer c : kReuseOnly)
			{
				AssertIdle(DecideForHost(Make({ c })), Bit(c), W(std::string("alone: ") + Name(c)).c_str());
				together.wants[static_cast<int>(c)] = true;
				all |= Bit(c);
			}
			AssertIdle(DecideForHost(together), all, L"all reuse-only wants together: idle");
			// A synthesis WANT alone is not the synthesis demand: the interpolator / mask wants (their own policies) start nothing.
			Input mask = together;
			mask.wants[static_cast<int>(Consumer::Interpolator)] = true;
			mask.wants[static_cast<int>(Consumer::OcclusionMask)] = true;
			AssertIdle(DecideForHost(mask), all, L"+ interpolator / mask wants without the synthesis demand: idle");
		}

		// Negative control (the reuse consumers ride a starter): + output dither -> producer, deband hold and source monitor served.
		TEST_METHOD(AStarterServesTheReuseConsumers)
		{
			const Decision d = DecideForHost(Make({ Consumer::DebandHold, Consumer::SourceMonitorPan, Consumer::SigmaDelta }));
			Assert::IsTrue(d.producer, L"the dither starts the producer");
			Assert::AreEqual(Bit(Consumer::DebandHold) | Bit(Consumer::SourceMonitorPan) | Bit(Consumer::SigmaDelta), d.served);
			Assert::AreEqual(0u, d.unserved, L"nothing unserved");
			Assert::IsTrue(d.mode == Mode::Forward && d.reason == Reason::Forward, L"forward");
			for (Consumer s : kStarters)
				for (Consumer c : kReuseOnly)
				{
					const Decision x = DecideForHost(Make({ s, c }));
					Assert::IsTrue(x.producer && x.Serves(s) && x.Serves(c) && x.unserved == 0u, W(std::string(Name(s)) + " + " + Name(c)).c_str());
				}
		}

		// The de-judder / hiccup synthesis demand running the producer serves the reuse consumers (fails on base: the field is new).
		TEST_METHOD(TheSynthesisDemandServesTheReuseConsumers)
		{
			Input in = Make({ Consumer::DejudderExtras, Consumer::DebandHold, Consumer::SourceMonitorPan });
			in.synthesisRunsProducer = true;
			const Decision d = DecideForHost(in);
			Assert::IsTrue(d.producer, L"the producer runs (for the synthesis demand)");
			Assert::AreEqual(Bit(Consumer::DebandHold) | Bit(Consumer::SourceMonitorPan), d.served, L"reuse served; synthesis never in served");
			Assert::AreEqual(0u, d.unserved);
			Assert::IsTrue(d.reason == Reason::Forward);
			// Same wants without the demand (the de-judder's WANT alone is not the running demand): idle.
			in.synthesisRunsProducer = false;
			AssertIdle(DecideForHost(in), Bit(Consumer::DebandHold) | Bit(Consumer::SourceMonitorPan), L"want without the demand: idle");
			Input hiccup = Make({ Consumer::HiccupRepair, Consumer::GrainMap });
			hiccup.synthesisRunsProducer = true;
			Assert::IsTrue(DecideForHost(hiccup).producer && DecideForHost(hiccup).Serves(Consumer::GrainMap), L"hiccup's demand too");
		}

		// Each starter alone starts the producer (the owner's users; the integrator's camera fit). Passes on base: the control that the
		// starter path keeps its decision field for field (pairs expected: the render-time estimate only for the camera fit's field).
		TEST_METHOD(EachStarterAloneStartsTheProducer)
		{
			for (Consumer c : kStarters)
			{
				const Decision d = DecideForHost(Make({ c }));
				const std::wstring what = W(Name(c));
				Assert::IsTrue(d.producer, what.c_str());
				Assert::AreEqual(Bit(c), d.served, what.c_str());
				Assert::AreEqual(0u, d.unserved, what.c_str());
				Assert::IsTrue(d.mode == Mode::Forward && d.reason == Reason::Forward, what.c_str());
				Assert::AreEqual(c == Consumer::CameraFit, d.estimate, what.c_str());
			}
		}

		// Visible as a design state, never a failure: no vector_engine / motion engine Fallbacks entry, nothing "affected", Off (not
		// Degraded). Fails on base: the base serves the reuse want and, with no producer running yet, derives Degraded with it affected.
		TEST_METHOD(ReuseOnlyIsNotAFallbacksEntryNorAFailure)
		{
			const Decision d = DecideForHost(Make({ Consumer::DebandHold, Consumer::SourceMonitorPan }));
			Assert::IsFalse(FallbackCatalog::VectorEngine(d).engaged, L"not a vector_engine entry");
			EngineFacts f;
			f.decision = d;
			f.producerRunning = false;   // nothing started it
			const MotionEngineStatus st = DeriveEngineStatus(f);
			Assert::AreEqual(0u, st.affected, L"nothing affected: a deliberate idle state");          // fails on base: served bits
			Assert::IsTrue(st.state == MotionEngineState::Off, L"idle is Off, not Degraded");          // fails on base: Degraded
			Assert::IsFalse(FallbackCatalog::MotionEngine(st).engaged, L"not a motion engine entry");

			// Negative control: with a starter the engine is served and, before its producer runs, Degraded with the consumers affected.
			EngineFacts g;
			g.decision = DecideForHost(Make({ Consumer::DebandHold, Consumer::SourceMonitorPan, Consumer::SigmaDelta }));
			g.producerRunning = false;
			const MotionEngineStatus sg = DeriveEngineStatus(g);
			Assert::IsTrue(sg.state == MotionEngineState::Degraded, L"control: served, producer not yet running: degraded");
			Assert::AreEqual(g.decision.served, sg.affected, L"control: the served consumers are affected meanwhile");
		}

		// The engine status line names the unserved reuse consumers by Name(), built from the unserved mask (never a fixed string),
		// and the idle wording is absent when a starter runs.
		TEST_METHOD(StatusLineNamesTheIdleReuseConsumersAndIsAbsentWithAStarter)
		{
			const Decision both = DecideForHost(Make({ Consumer::DebandHold, Consumer::SourceMonitorPan }));
			const std::string s = StatusLine(both);
			const std::wstring ws = W(s);
			Assert::IsTrue(Has(s, Name(Consumer::DebandHold)) && Has(s, Name(Consumer::SourceMonitorPan)), ws.c_str());
			Assert::IsFalse(Has(s, "on (forward)"), ws.c_str());   // fails on base: "Vector engine: on (forward) for deband hold, source monitor"
			// The idle state has its own why, never another cause's (UnservedWhy's last return is the competitive one).
			for (const char* other : { "competitive low latency", "interlaced", "smooth motion", "no optical-flow pairs" })
				Assert::IsFalse(Has(s, other), ws.c_str());

			// Built from the mask: each line names exactly its own consumers.
			const std::string deband = StatusLine(DecideForHost(Make({ Consumer::DebandHold })));
			const std::string monitor = StatusLine(DecideForHost(Make({ Consumer::SourceMonitorPan })));
			Assert::IsTrue(Has(deband, "deband hold") && !Has(deband, "source monitor"), W(deband).c_str());
			Assert::IsTrue(Has(monitor, "source monitor") && !Has(monitor, "deband hold"), W(monitor).c_str());
			Assert::IsFalse(Has(deband, "on (forward)") || Has(monitor, "on (forward)"), L"idle lines are not the running line");
			for (Consumer c : kReuseOnly)
			{
				const std::string one = StatusLine(DecideForHost(Make({ c })));
				Assert::IsTrue(Has(one, Name(c)), W(one).c_str());
			}

			// A starter runs: the ordinary running line, no idle wording, nothing unserved (exact: the base wording for this case).
			const Decision run = DecideForHost(Make({ Consumer::DebandHold, Consumer::SourceMonitorPan, Consumer::SigmaDelta }));
			Assert::AreEqual(std::string(), UnservedText(run), L"a starter runs: nothing unserved");
			Assert::AreEqual(std::string("Vector engine: on (forward) for output dither, deband hold, source monitor"), StatusLine(run));
			Input synth = Make({ Consumer::DejudderExtras, Consumer::DebandHold, Consumer::SourceMonitorPan });
			synth.synthesisRunsProducer = true;
			Assert::AreEqual(std::string("Vector engine: on (forward) for deband hold, source monitor"), StatusLine(DecideForHost(synth)),
				L"the synthesis demand runs it: the running line");
		}
	};
}
