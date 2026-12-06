// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// LS-MO-VEC (LOW sweep, input + motion; spec p3-audit\ls-mo-vec-spec.md): the red tests whose production seam does not exist on the
// base (e25669215). They are kept in this one file so the seams they pin are in one place:
//   item 3 (MOA-9)  VpMotion::ProducerPlan::LifecycleInput::vectorDemandEnabled (bool, default true = today's decision)
//   item 4 (MOA-6)  MotionAhead::Producer::Submit(sequence, generation, luma, breakBefore, int framesAhead): the frame's own index in
//                   the queue ahead of the frame on screen (0 = on screen now); the 4-argument form keeps today's lead rule
//   item 6 (MOA-8)  MotionAhead::LeadCapRunFrames(double periodMs), VpMotion::VectorEngine::GlobalPairRunFrames(double periodMs) and
//                   VpMotion::VectorEngine::ProducerSkipRunFrames(double periodMs): the sustain thresholds from the measured period
//   item 5 (MOA-7)  NvOpticalFlow::Engine::Registrations() const, on a plain session and (CFA-4: the long pair's second session,
//                   HintedEngine, is gone; its hinted path is Engine::Open(..., externalHints) / Run(..., hint)) on a hinted one
//   item 3 (MOA-9 / MOB-2 extras gate) DejudderExtrasGate.h (blue 0c9999bda, signature from the integrator): NoEstimateForFrame,
//                   NlsRecoveryRedrew, EpochOver and the composite PairStillServes
// Each test names the old behaviour that fails it and carries its negative control. On the base the file does not compile (the
// seams are missing); that is the first failure, the behavioural one is written next to each test.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/Indicator.h>
#include <VP-V/core/lib/GeneralRateAssumed.h>
#include <VP-V/modules/motion/consumers/tests/DejudderDecisionRunnerHost.h>
#include <VP-V/modules/motion/estimation/DejudderExtrasGate.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/NvOpticalFlow.h>
#include <VP-V/modules/motion/estimation/ProducerPlan.h>
#include <VP-V/modules/motion/estimation/VectorDemand.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <d3d11.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		// LS-MO-VEC 3 (MOA-9): the de-judder decision facts with the adaptive grain map's estimate want and the matcher held (the
		// de-judder "present"), 24p film on a 60 Hz display, the next frame queued and matching. `engineOn` is the vector_demand switch;
		// the vector-demand decision is the production DecideForHost for the grain map's want with no optical-flow pairs expected
		// (the matcher estimate then serves a source-field consumer), so with the switch ON the decision reaches the estimate.
		DejudderDecisionLegacy::Facts GrainMapFacts(bool engineOn)
		{
			DejudderDecisionLegacy::Facts f;
			f.activeSettings.vectorDemand = engineOn;
			f.activeSettings.interpolationFillGaps = false;   // ApplyEngineOff forces it off with the engine; kept equal in both arms
			f.adaptiveGrainMapWanted = true;
			f.dejudder = true;
			f.sourceHz = 23.976;
			f.measuredDisplayHz = 60.0;
			f.haveNext = true;
			f.nextMatches = true;
			VectorDemand::Input in;
			in.enabled = engineOn;
			in.slotsRun = true;
			in.pairsExpected = false;
			in.wants[static_cast<int>(VectorDemand::Consumer::GrainMap)] = true;
			f.vectorDemand = VectorDemand::DecideForHost(in);
			return f;
		}

		// LS-MO-VEC 4 (MOA-6): a producer on the CPU test engine whose FIRST job blocks until released (whatever frame it is: a front
		// frame already due may be skipped before any job runs), recording which frames ran their job (a late frame never does).
		struct BlockingProducerRig
		{
			std::mutex m;
			std::condition_variable cv;
			bool blocking = false;
			bool release = false;
			bool firstTaken = false;
			std::set<uint64_t> ran;
			MotionAhead::Producer producer;

			bool Start()
			{
				auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
				seam->job = [this](uint64_t seq, uint64_t) {
					std::unique_lock<std::mutex> lock(m);
					ran.insert(seq);
					if (!firstTaken)
					{
						firstTaken = true;
						blocking = true;
						cv.notify_all();
						cv.wait_for(lock, std::chrono::seconds(10), [this] { return release; });
					}
					return true;
				};
				return producer.StartForTest(seam);
			}
			bool WaitBlocking()
			{
				std::unique_lock<std::mutex> lock(m);
				return cv.wait_for(lock, std::chrono::seconds(5), [this] { return blocking; });
			}
			void Unblock()
			{
				{
					std::lock_guard<std::mutex> lock(m);
					release = true;
				}
				cv.notify_all();
			}
			bool Ran(uint64_t seq)
			{
				std::lock_guard<std::mutex> lock(m);
				return ran.count(seq) != 0;
			}
			bool WaitFrames(unsigned long long frames)
			{
				const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
				while (producer.GetStats().frames < frames && std::chrono::steady_clock::now() < until)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				return producer.GetStats().frames >= frames;
			}
			~BlockingProducerRig()
			{
				Unblock();   // never leave the worker parked on the gate (the producer joins it)
				producer.Stop();
			}
		};

		// LS-MO-VEC 6 (MOA-8): the sustain threshold must hold the SAME TIME at every rate. Bar (derived, not fitted): the threshold is
		// a whole number of frames, so the best any rate can do is the reference time rounded to its own frame grid, an error of at most
		// one period P at that rate (nearest rounding gives <= P / 2, ceiling < P; any monotone rounding stays within P). Hence
		// |frames(P) * P - reference seconds| <= P, and at least one frame.
		void AssertSameSeconds(unsigned (*framesFor)(double), unsigned referenceFrames, const wchar_t* what)
		{
			const double referencePeriodMs = 1000.0 / 60.0;   // the spec's reference rate (no design rate is stated: 115 register, comments)
			const double referenceMs = referenceFrames * referencePeriodMs;
			Assert::AreEqual(referenceFrames, framesFor(referencePeriodMs),
				(std::wstring(what) + L": exactly today's count at the 60 Hz reference").c_str());
			for (const double hz : { 23.976, 24.0, 25.0, 29.97, 50.0, 59.94, 60.0, 120.0 })
			{
				const double periodMs = 1000.0 / hz;
				const unsigned frames = framesFor(periodMs);
				const double heldMs = frames * periodMs;
				const std::wstring msg = std::wstring(what) + L": the same seconds within one frame at " + std::to_wstring(hz) +
					L" Hz (" + std::to_wstring(frames) + L" frames = " + std::to_wstring(heldMs) + L" ms vs " +
					std::to_wstring(referenceMs) + L" ms)";
				Assert::IsTrue(frames >= 1u, msg.c_str());
				Assert::IsTrue(std::fabs(heldMs - referenceMs) <= periodMs, msg.c_str());
			}
		}

		unsigned LeadCapRun(double periodMs) { return MotionAhead::LeadCapRunFrames(periodMs); }
		unsigned GlobalPairRun(double periodMs) { return VpMotion::VectorEngine::GlobalPairRunFrames(periodMs); }
		unsigned ProducerSkipRun(double periodMs) { return VpMotion::VectorEngine::ProducerSkipRunFrames(periodMs); }

		// LS-MO-VEC 6 (MOA-8, M3): the visible "rate assumed" site of the sustain thresholds (GeneralRate::NoteFallback).
		const char* const kSustainSite = "motion sustain thresholds";
		bool SustainSiteAssumed(double& hz)
		{
			for (const GeneralRate::AssumedRate& entry : GeneralRate::AssumedRatesSnapshot())
				if (entry.site == kSustainSite)
				{
					hz = entry.hz;
					return true;
				}
			return false;
		}
		void AllThreeAt(double periodMs)
		{
			LeadCapRun(periodMs);
			GlobalPairRun(periodMs);
			ProducerSkipRun(periodMs);
		}
	}

	TEST_CLASS(MotionVectorSeamTests)
	{
	public:
		// LS-MO-VEC 3 (MOA-9 + S02 N-22): vector_demand OFF means no producer and no estimate, even with the de-judder's matcher present
		// (ProducerPlan's dejudderPresent), with an on-demand want and with the adaptive grain map's estimate want.
		// Old behaviour that fails it: Lifecycle wants a producer whenever dejudderPresent && optical flow && motion_ahead_frames > 0
		// outside low latency (ProducerPlan.h), so a held matcher keeps (or starts) the producer device with the engine OFF; and the
		// switch is not an input of the plan at all (the seam is missing).
		// Negative control: the same inputs with the switch ON (the default) are today's decision: wanted, Start or kept running.
		// Estimate leg: the production RunDejudderDecision (DejudderDecisionRunner) with the grain map's want and the matcher held never
		// reaches the estimate (PairCheck / analysis estimate) with the switch OFF; with it ON the same facts do (the rig can reach it).
		// The estimate leg already holds on the base (the OFF decision has estimate = false); it pins that the grain map's want cannot
		// open the estimate with the engine off, the half of MOA-9 the audit left unconfirmed.
		TEST_METHOD(VectorDemandOffMeansNoProducerAndNoEstimateWithTheDejudderPresent)
		{
			using namespace VpMotion::ProducerPlan;
			for (const bool exists : { false, true })
				for (const bool onDemand : { false, true })
				{
					LifecycleInput l;
					l.opticalFlow = true;
					l.motionAheadFrames = 4;
					l.dejudderPresent = true;
					l.gpuAvailable = true;
					l.producerExists = exists;
					l.producerRunning = exists;
					l.onDemandWanted = onDemand;
					l.queueAheadCapacity = 4;
					l.vectorProducer = false;   // DecideForHost with the switch off: producer false
					Assert::IsTrue(l.vectorDemandEnabled, L"the default is today's decision (switch on)");
					const LifecycleOutput on = Lifecycle(l);
					Assert::IsTrue(on.wanted, L"control: switch ON, de-judder present: today's decision wants the producer");
					Assert::IsTrue(on.action == (exists ? Action::None : Action::Start), L"control: started, or kept running");
					l.vectorDemandEnabled = false;
					const LifecycleOutput off = Lifecycle(l);
					Assert::IsFalse(off.wanted, L"MOA-9: vector_demand off wants no producer, the matcher held or not");
					Assert::IsTrue(off.action != Action::Start, L"MOA-9: nothing starts with the engine off");
					if (exists)
					{
						Assert::IsTrue(off.action == Action::Stop, L"MOA-9: a running producer is stopped (no device kept with the engine off)");
						Assert::IsFalse(off.keepBriefly, L"MOA-9: and not kept briefly (that is for a released de-judder)");
					}
					Assert::IsTrue(off.disengage, L"MOA-9: no look-ahead engagement survives");
				}

			const DejudderDecisionLegacy::Observed onRow = DejudderDecisionRunner::RunRow(GrainMapFacts(true));
			Assert::IsTrue(onRow.outcome == DejudderDecisionLegacy::Outcome::PairCheck && onRow.analysisEstimate,
				L"control: engine ON, the grain map's want reaches the estimate (PairCheck, analysis estimate)");
			const DejudderDecisionLegacy::Observed offRow = DejudderDecisionRunner::RunRow(GrainMapFacts(false));
			Assert::IsFalse(offRow.analysisEstimate, L"MOA-9: engine OFF, no analysis estimate for the grain map");
			Assert::IsTrue(offRow.outcome != DejudderDecisionLegacy::Outcome::PairCheck,
				L"MOA-9: engine OFF, the decision never reaches the estimate (no PairCheck)");
		}

		// LS-MO-VEC 3 (MOA-9 + S02 N-22, MOB-2): the de-judder extras gate with a STAMP change in the estimated pair's span while the epoch
		// stays the same. Bound to an Indicator, a SettingsChange does not move the epoch at request time: it writes settings[motion] for
		// the first unsealed frame (MotionValidity::State::Invalidate), and the epoch moves only at that frame's seal. Frames 1..10 are
		// sealed, the pair (10, 11) was estimated in epoch e, then the settings change stamps frame 11: the pair spans it although
		// Current(e) still holds. The gate must hold the extras for that pair.
		// Old behaviour that fails it: the extras gate was the epoch form only (DejudderExtrasPresent.cpp: !motionValidity.Current(
		// dejudderEstimatedEpoch)), so the stamped pair was presented; the composite DejudderExtrasGate::PairStillServes is that gate.
		// Production predicates asserted directly: NoEstimateForFrame / NlsRecoveryRedrew are not the reason (the frame was estimated,
		// no NLS redraw); EpochOver(validity, e) stays false (plausibility: the epoch did not move, so the epoch form cannot see it).
		// Negative controls: the same rig with no settings change serves the pair; an epoch move (unbound Invalidate) is EpochOver.
		TEST_METHOD(TheExtrasGateHoldsAPairWhoseSpanCarriesASettingsStampInTheSameEpoch)
		{
			const uint64_t estimated = 10, shown = 10, noNlsRetry = 0;
			for (const bool settingsChange : { false, true })
			{
				::MotionValidity::State validity;
				std::shared_ptr<VpIndicator::Indicator> ind = std::make_shared<VpIndicator::Indicator>(VpIndicator::NextEra(), 64);
				validity.Bind(ind);
				for (uint64_t seq = 1; seq <= estimated; ++seq)
					ind->SealAndObserve(seq);
				const uint64_t e = validity.Epoch();   // the epoch the pair (10, 11) was estimated in
				if (settingsChange)
					validity.Invalidate(::MotionValidity::Cause::SettingsChange);   // bound: settings[motion] stamped at frame 11
				Assert::AreEqual(e, validity.Epoch(), L"plausibility: bound, the settings change does not move the epoch yet");
				Assert::AreEqual(settingsChange,
					validity.SpanStatus(estimated, estimated + 1) == ::MotionValidity::State::SpanState::Invalid,
					L"plausibility: only the settings change stamps the span (10, 11]");
				Assert::IsFalse(DejudderExtrasGate::NoEstimateForFrame(estimated, shown), L"the frame shown was estimated");
				Assert::IsFalse(DejudderExtrasGate::NlsRecoveryRedrew(noNlsRetry, shown), L"no NLS recovery redraw");
				Assert::IsFalse(DejudderExtrasGate::EpochOver(validity, e), L"plausibility: the epoch form alone sees nothing");
				Assert::AreEqual(settingsChange, DejudderExtrasGate::SpanStampChanged(validity, estimated, e),
					L"MOA-9 / MOB-2: the stamp form over (10, 11] sees the settings stamp, and only it");
				const bool serves = DejudderExtrasGate::PairStillServes(validity, estimated, e, noNlsRetry, shown);
				if (settingsChange)
					Assert::IsFalse(serves, L"MOA-9 / MOB-2: a settings stamp in the pair's span holds the extras in the same epoch");
				else
					Assert::IsTrue(serves, L"control: no stamp change, the same epoch: the extras present the pair");
				validity.Unbind();
			}
			// Control: an epoch move (unbound, immediate) is the epoch form's own reason.
			::MotionValidity::State unbound;
			const uint64_t e0 = unbound.Epoch();
			unbound.Invalidate(::MotionValidity::Cause::SettingsChange);
			Assert::IsTrue(DejudderExtrasGate::EpochOver(unbound, e0), L"control: an epoch move is EpochOver");
			Assert::IsFalse(DejudderExtrasGate::PairStillServes(unbound, estimated, e0, noNlsRetry, shown), L"control: and holds");
		}

		// LS-MO-VEC 6 (MOA-8, integrator M3): with no measured period (0, negative, NaN, infinity) the sustain thresholds keep today's
		// counts at the 60 Hz reference AND say so: the site "motion sustain thresholds" is in GeneralRate::AssumedRatesSnapshot at
		// 60 Hz (the visible "rate assumed" fallback, never log-only); a measured period clears it.
		// Old behaviour that fails it: the counts were constants that never read a period, so an unknown rate was never shown (and the
		// period functions are missing: the seam).
		// Negative control: measured periods only (24 to 120 Hz) never put the site in the snapshot.
		TEST_METHOD(AnUnknownPeriodKeepsTheReferenceCountsAndShowsTheRateAssumed)
		{
			double hz = 0.0;
			AllThreeAt(1000.0 / 60.0);   // a measured period first: clears a site left by an earlier test in this process
			Assert::IsFalse(SustainSiteAssumed(hz), L"plausibility: no site after a measured period");
			for (const double rate : { 23.976, 24.0, 50.0, 59.94, 60.0, 120.0 })
			{
				AllThreeAt(1000.0 / rate);
				Assert::IsFalse(SustainSiteAssumed(hz), L"control: measured periods only never show the rate assumed");
			}

			for (const double unknown : { 0.0, -16.0, std::nan(""), std::numeric_limits<double>::infinity() })
			{
				Assert::AreEqual(24u, LeadCapRun(unknown), L"M3: an unknown period keeps the reference lead-cap run");
				Assert::AreEqual(24u, GlobalPairRun(unknown), L"M3: and the reference global-pair run");
				Assert::AreEqual(48u, ProducerSkipRun(unknown), L"M3: and the reference producer run");
				Assert::IsTrue(SustainSiteAssumed(hz), L"M3: the unknown period is shown: the site is in AssumedRatesSnapshot");
				Assert::AreEqual(60.0, hz, 1e-9, L"M3: assuming the 60 Hz reference");
			}

			AllThreeAt(1000.0 / 24.0);
			Assert::IsFalse(SustainSiteAssumed(hz), L"M3: a measured period clears the rate-assumed site");
		}

		// LS-MO-VEC 4 (MOA-6): at engage the walk hands the producer the whole queue in one pass (frames 1..7, the frame on screen and
		// six ahead at lead 6). Each job's deadline must come from ITS OWN place in the queue, so the front frames, whose display time
		// passes while the first job runs, are skipped as late (counted `late`, no job run) instead of computed late.
		// Old behaviour that fails it: every job's deadline is submit + lead x period (MotionAheadProducer.cpp Submit: DeadlineFor with
		// the active lead), here submit + 300 ms for all seven, so with the worker held 200 ms nothing is late (late == 0).
		// Bars (derived from the period, P = 50 ms, worker held H = 200 ms): a frame k places ahead of the screen is due k x P after
		// the hand-off (or (k + 1) x P if the implementation counts the pair's second frame; or with a one-frame floor): frames due at
		// <= 150 ms are past due when the worker comes back at 200 ms, which is at least two frames in every one of those conventions
		// (k = 1, 2 or k = 2, 3); frames 6 and 7 are due at >= 250 ms, 50 ms after the release, and must still run (they are not
		// late; the work left is trivial). The old deadline (300 ms) is 100 ms after the release: no frame late.
		TEST_METHOD(AtEngageTheFrontFramesPastTheirDisplayAreSkippedAsLate)
		{
			BlockingProducerRig rig;
			Assert::IsTrue(rig.Start());
			const int lead = MotionAhead::kMaxLead;
			Assert::AreEqual(6, lead, L"plausibility: the bars below are worked out for the lead of 6");
			rig.producer.SetDepth(lead);
			rig.producer.SetLead(lead);
			const double periodMs = 50.0;
			rig.producer.SetSourcePeriodMs(periodMs);
			AnalysisLumaSource empty;
			for (int k = 0; k <= lead; ++k)
				rig.producer.Submit(static_cast<uint64_t>(k + 1), 1, empty, false, k);   // the engage pass: frame on screen + six ahead
			Assert::IsTrue(rig.WaitBlocking(), L"the first job runs");
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			rig.Unblock();
			Assert::IsTrue(rig.WaitFrames(static_cast<unsigned long long>(lead + 1)), L"every handed-over frame is processed");
			const MotionAhead::Producer::Stats st = rig.producer.GetStats();
			Assert::IsTrue(st.late >= 2ull, (L"MOA-6: the front frames past their display are skipped as late (late = " +
				std::to_wstring(st.late) + L"; the old lead-from-submit deadline gives 0)").c_str());
			Assert::IsTrue(rig.Ran(6) && rig.Ran(7), L"MOA-6: the frames still ahead of their display run (not late)");
			rig.producer.Stop();
		}

		// LS-MO-VEC 4 (MOA-6) negative control: in the steady state each new frame enters the queue at the lead (framesAhead = lead), so
		// its deadline is today's submit + lead x period, bit for bit: with the worker held 200 ms (P = 50 ms, lead 6: deadline 300 ms)
		// nothing is late and every frame runs, exactly as the 4-argument (today's) form, run on a second rig with the same timing.
		TEST_METHOD(SteadyStateDeadlinesAreTodaysLeadTimesThePeriod)
		{
			const int lead = MotionAhead::kMaxLead;
			for (const bool withIndex : { true, false })
			{
				BlockingProducerRig rig;
				Assert::IsTrue(rig.Start());
				rig.producer.SetDepth(lead);
				rig.producer.SetLead(lead);
				rig.producer.SetSourcePeriodMs(50.0);
				AnalysisLumaSource empty;
				for (uint64_t s = 1; s <= 3; ++s)
				{
					if (withIndex)
						rig.producer.Submit(s, 1, empty, false, lead);   // a steady-state frame enters at the lead
					else
						rig.producer.Submit(s, 1, empty);                // today's form
				}
				Assert::IsTrue(rig.WaitBlocking());
				std::this_thread::sleep_for(std::chrono::milliseconds(200));
				rig.Unblock();
				Assert::IsTrue(rig.WaitFrames(3ull));
				const MotionAhead::Producer::Stats st = rig.producer.GetStats();
				Assert::AreEqual(0ull, st.late, withIndex ? L"steady state (framesAhead = lead): nothing late, as today" :
					L"today's form: nothing late");
				Assert::IsTrue(rig.Ran(1) && rig.Ran(2) && rig.Ran(3), L"every frame ran");
				rig.producer.Stop();
			}
			// The deadline arithmetic itself is unchanged at the lead (bit-equal: the same function, the same inputs).
			const auto t0 = std::chrono::steady_clock::now();
			Assert::IsTrue(MotionAhead::DeadlineFor(t0, lead, 50.0) == t0 + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
				std::chrono::duration<double, std::milli>(lead * 50.0)), L"submit + lead x period");
		}

		// LS-MO-VEC 6 (MOA-8): the three sustain thresholds are times, not frame counts: the look-ahead lead cap's run (kLeadCapRun 24),
		// the global-pair miss run (NoteGlobalPair's kRun 24) and the producer's "stores nothing" run (48 submitted frames). No design
		// rate is stated for them (comments, register 115), so the reference is 60 Hz (spec): 24/60 s and 48/60 s.
		// Old behaviour that fails it: fixed counts (MotionAhead.h LeadCapTracker::kLeadCapRun, VectorEngine.cpp kRun and "+ 48"): at 24p
		// 24 frames hold 1.0 s instead of 0.4 s, outside one frame (41.7 ms); and no function of the period exists (the seam).
		// Negative control: exactly today's counts at the reference rate (24, 24, 48).
		TEST_METHOD(SustainThresholdsHoldTheSameSecondsAtEveryRate)
		{
			AssertSameSeconds(&LeadCapRun, 24u, L"lead cap run");
			AssertSameSeconds(&GlobalPairRun, 24u, L"global-pair miss run");
			AssertSameSeconds(&ProducerSkipRun, 48u, L"producer no-pair run");
			Assert::AreEqual(24u, MotionAhead::LeadCapTracker::kLeadCapRun, L"control: the reference count is today's constant");
		}
	};

	namespace
	{
		// LS-MO-VEC 5 (MOA-7): the NVIDIA adapter, or null.
		CComPtr<IDXGIAdapter1> NvidiaAdapter()
		{
			CComPtr<IDXGIFactory1> factory;
			CComPtr<IDXGIAdapter1> nvidia;
			if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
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
			return nvidia;
		}

		CComPtr<ID3D11Texture2D> MakeTexture(ID3D11Device* device, int w, int h, DXGI_FORMAT format)
		{
			D3D11_TEXTURE2D_DESC d{};
			d.Width = static_cast<UINT>(w);
			d.Height = static_cast<UINT>(h);
			d.MipLevels = 1;
			d.ArraySize = 1;
			d.Format = format;
			d.SampleDesc.Count = 1;
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;   // as the producer's ring
			CComPtr<ID3D11Texture2D> t;
			Assert::IsTrue(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &t)) && t != nullptr, L"texture created");
			return t;
		}

		// One engine's texture set: two inputs, two flows, two costs (the formats of NvOpticalFlow::Engine).
		struct FlowTextures
		{
			CComPtr<ID3D11Texture2D> from, to, forward, backward, forwardCost, backwardCost;
			void Create(ID3D11Device* device, int w, int h)
			{
				const int gw = (w + NvOpticalFlow::Engine::Grid - 1) / NvOpticalFlow::Engine::Grid;
				const int gh = (h + NvOpticalFlow::Engine::Grid - 1) / NvOpticalFlow::Engine::Grid;
				from = MakeTexture(device, w, h, NvOpticalFlow::Engine::InputFormat());
				to = MakeTexture(device, w, h, NvOpticalFlow::Engine::InputFormat());
				forward = MakeTexture(device, gw, gh, NvOpticalFlow::Engine::FlowFormat());
				backward = MakeTexture(device, gw, gh, NvOpticalFlow::Engine::FlowFormat());
				forwardCost = MakeTexture(device, gw, gh, NvOpticalFlow::Engine::CostFormat());
				backwardCost = MakeTexture(device, gw, gh, NvOpticalFlow::Engine::CostFormat());
			}
		};

		// Releases `slot` and creates input textures until one lands at the address the released one had (kept alive meanwhile, so the
		// allocator moves on). True when the address was reused; the new texture is in `slot`.
		bool RecreateAtTheSameAddress(ID3D11Device* device, int w, int h, CComPtr<ID3D11Texture2D>& slot)
		{
			const void* const oldAddress = static_cast<const void*>(slot.p);
			slot.Release();
			std::vector<CComPtr<ID3D11Texture2D>> others;
			for (int attempt = 0; attempt < 256; ++attempt)
			{
				CComPtr<ID3D11Texture2D> t = MakeTexture(device, w, h, NvOpticalFlow::Engine::InputFormat());
				if (static_cast<const void*>(t.p) == oldAddress)
				{
					slot = t;
					return true;
				}
				others.push_back(t);
			}
			return false;
		}
	}

	// LS-MO-VEC 5 (MOA-7): the NvOF registration cache must not hand a NEW texture the registration of a released one that happened to
	// live at the same address. Hardware only (VP_TEST_GPU=hardware, an NVIDIA GPU with the optical flow engine).
	// Old behaviour that fails it: Engine::Registered (and the former HintedEngine::Registered, now Engine's hinted path) looks the raw
	// ID3D11Texture2D* up in a map that is never unregistered (NvOpticalFlow.cpp), so a texture recreated at the same address reuses
	// the old registration (no new registration: the count does not rise; the engine runs on a buffer of a released resource).
	// Negative control (same engine, same run): the same textures run again register nothing new.
	// The test needs the allocator to reuse the address; when 256 allocations never do, it FAILS (it cannot judge, and a skip is
	// never a pass).
	TEST_CLASS(NvofRegistrationCacheTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(ATextureRecreatedAtTheSameAddressGetsAFreshRegistration)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ATextureRecreatedAtTheSameAddressGetsAFreshRegistration)
		{
			CComPtr<IDXGIAdapter1> nvidia = NvidiaAdapter();
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, "ATextureRecreatedAtTheSameAddressGetsAFreshRegistration",
					nvidia != nullptr, "no NVIDIA adapter"))
				return;
			CComPtr<ID3D11Device> device;
			CComPtr<ID3D11DeviceContext> context;
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nvidia, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
				nullptr, &context)));
			const int W = 640, H = 360;
			NvOpticalFlow::Engine engine;
			if (!engine.Open(device, context, W, H, NvOpticalFlow::Preset::Fast))
			{
				HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, "ATextureRecreatedAtTheSameAddressGetsAFreshRegistration",
					false, "the optical flow engine is not available: " + engine.LastError());
				return;
			}
			FlowTextures t;
			t.Create(device, W, H);
			Assert::AreEqual(uint64_t(0), engine.Registrations(), L"nothing registered before the first run");
			Assert::IsTrue(engine.Run(t.from, t.to, t.forward, t.backward, t.forwardCost, t.backwardCost), L"the first run");
			const uint64_t afterFirst = engine.Registrations();
			Assert::AreEqual(uint64_t(6), afterFirst, L"plausibility: six textures, six registrations");
			Assert::IsTrue(engine.Run(t.from, t.to, t.forward, t.backward, t.forwardCost, t.backwardCost), L"the same textures again");
			Assert::AreEqual(afterFirst, engine.Registrations(), L"control: the same textures reused register nothing new");

			if (!RecreateAtTheSameAddress(device, W, H, t.from))
				Assert::Fail(L"MOA-7: the allocator never reused the released texture's address in 256 tries: the test cannot judge");
			Assert::IsTrue(engine.Run(t.from, t.to, t.forward, t.backward, t.forwardCost, t.backwardCost), L"the run with the new texture");
			Assert::AreEqual(afterFirst + 1, engine.Registrations(),
				L"MOA-7: the texture recreated at the released one's address gets a fresh registration (exactly one: the others are reused)");
		}

		// CFA-4 (tests) port of AHintedEngineTextureRecreatedAtTheSameAddressGetsAFreshRegistration: the long pair's second session
		// (NvOpticalFlow::HintedEngine) is deleted and its hinted path is now NvOpticalFlow::Engine opened with external hints and run with
		// a hint texture (continuous = false, the long pair's call). Same intent, mapped: the HINTED session's registration cache must
		// register a texture recreated at a released one's address afresh - for an input texture (as before) and, new on this path, for
		// the hint texture. Old behaviour that fails it: the cache keyed by the raw pointer reuses the stale registration (count flat).
		// Negative control (same engine, same run): the same seven textures run again register nothing new.
		BEGIN_TEST_METHOD_ATTRIBUTE(AHintedSessionTextureRecreatedAtTheSameAddressGetsAFreshRegistration)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AHintedSessionTextureRecreatedAtTheSameAddressGetsAFreshRegistration)
		{
			const char* test = "AHintedSessionTextureRecreatedAtTheSameAddressGetsAFreshRegistration";
			CComPtr<IDXGIAdapter1> nvidia = NvidiaAdapter();
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, test, nvidia != nullptr, "no NVIDIA adapter"))
				return;
			CComPtr<ID3D11Device> device;
			CComPtr<ID3D11DeviceContext> context;
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nvidia, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
				nullptr, &context)));
			const int W = 640, H = 360;
			NvOpticalFlow::Engine engine;
			if (!engine.Open(device, context, W, H, NvOpticalFlow::Preset::Fast, true, NvOpticalFlow::SessionKind::Engine, true))
			{
				HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, test, false,
					"the optical flow engine with external hints is not available: " + engine.LastError());
				return;
			}
			Assert::IsTrue(engine.ExternalHints(), L"the session was opened with external hints");
			FlowTextures t;
			t.Create(device, W, H);
			const int gw = (W + NvOpticalFlow::Engine::Grid - 1) / NvOpticalFlow::Engine::Grid;
			const int gh = (H + NvOpticalFlow::Engine::Grid - 1) / NvOpticalFlow::Engine::Grid;
			CComPtr<ID3D11Texture2D> hint = MakeTexture(device, gw, gh, NvOpticalFlow::Engine::FlowFormat());
			auto run = [&]() {
				return engine.Run(t.from, t.to, t.forward, t.backward, t.forwardCost, t.backwardCost, nullptr, false, hint);
			};
			Assert::AreEqual(uint64_t(0), engine.Registrations(), L"nothing registered before the first run");
			Assert::IsTrue(run(), (L"the first hinted run: " + std::wstring(engine.LastError().begin(), engine.LastError().end())).c_str());
			const uint64_t afterFirst = engine.Registrations();
			Assert::AreEqual(uint64_t(7), afterFirst, L"plausibility: six textures and the hint, seven registrations");
			Assert::IsTrue(run(), L"the same textures again");
			Assert::AreEqual(afterFirst, engine.Registrations(), L"control: the same textures reused register nothing new");

			if (!RecreateAtTheSameAddress(device, W, H, t.from))
				Assert::Fail(L"MOA-7: the allocator never reused the released texture's address in 256 tries: the test cannot judge");
			Assert::IsTrue(run(), L"the run with the new input texture");
			Assert::AreEqual(afterFirst + 1, engine.Registrations(),
				L"MOA-7: the hinted session registers the input texture recreated at the released one's address afresh");

			// The hint texture (the hinted path's own extra registration): recreated at its released address, it is registered afresh too.
			const void* const oldHint = static_cast<const void*>(hint.p);
			hint.Release();
			std::vector<CComPtr<ID3D11Texture2D>> others;
			for (int attempt = 0; attempt < 256 && !hint; ++attempt)
			{
				CComPtr<ID3D11Texture2D> h = MakeTexture(device, gw, gh, NvOpticalFlow::Engine::FlowFormat());
				if (static_cast<const void*>(h.p) == oldHint)
					hint = h;
				else
					others.push_back(h);
			}
			if (!hint)
				Assert::Fail(L"MOA-7: the allocator never reused the released hint texture's address in 256 tries: the test cannot judge");
			Assert::IsTrue(run(), L"the run with the new hint texture");
			Assert::AreEqual(afterFirst + 2, engine.Registrations(),
				L"MOA-7: the hint texture recreated at the released one's address is registered afresh (exactly one more)");
		}
	};
}
