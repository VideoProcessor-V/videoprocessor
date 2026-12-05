/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// SID fix tests (2026-11-28, closes the Claude opus audit of gemini/source-id @ bdf62b58f). Every test drives production code:
// ChainEstimator, ChainJointLatch, ChainStepMark, EvidenceLog, CaptureTrackerReferenceDetails, Pipeline, core/Radix2Fft.
// Red-green: each test FAILS on the mutant build that keeps the new API but restores the audited behaviour (fix log, mutant run),
// and passes at the fix tip.
#include "pch.h"
#include "CppUnitTest.h"

#include "ChainEstimatorFixtures.h"
#include "SidSynthSnapshot.h"

#include <VP-V/core/Radix2Fft.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdPipeline.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainEvidenceLog.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainJointLatch.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainStepMark.h>
#include <VP-V/modules/input/source_analysis/identity/chain/SidGates.h>
#include <VP-V/modules/scaling/geometry/SourceGeometrySet.h>

#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace SidFix
	{
		namespace C = SourceIdentity::Chain;
		namespace G = SourceIdentity::Geometry;

		// C4: feed 12 synthetic 1080p frames (0.5 s apart) and count evaluations and evaluations on which any SOTA detector filled its
		// raw-score block (EvaluationDetail::sota: nsrRan / intlBobRan / intlWeaveRan / rankValid / ewaRan).
		inline void RunSotaProbe(C::ChainEstimator& est, ChainFx::ManualClock& clock, int& evals, int& sotaRan)
		{
			evals = 0;
			sotaRan = 0;
			est.SetSynchronous(true);
			est.SetEvaluationObserver([&evals, &sotaRan](const C::EvaluationDetail& d) {
				++evals;
				const C::EvaluationDetail::SotaRaw& r = d.sota;
				const bool ran = r.nsrRan[0] || r.nsrRan[1] || r.intlBobRan || r.intlWeaveRan || r.rankValid[0] || r.rankValid[1] || r.ewaRan;
				if (ran)
					++sotaRan;
			});
			est.SetMode(C::EstimatorMode::Shadow);
			const ChainFx::Plane p = ChainFx::MakePlane(1920, 1080, 33, 1);
			for (int i = 0; i < 12; ++i)
			{
				const double t = 0.5 * i;
				clock.Set(t * 1000.0);
				ChainFx::Feed(est, p, static_cast<uint64_t>(i) + 1, t);
			}
			est.Stop();
			est.SetEvaluationObserver(C::EvaluationObserver());
		}

		constexpr int kW = 1920, kH = 1080;

		inline C::JointLatchSettings JointOn()
		{
			C::JointLatchSettings s;
			s.enabled = true;
			return s;
		}

		inline int64_t Us(double sec) { return static_cast<int64_t>(sec * 1e6); }

		// A joint-latch input at time t on a 1920x1080 raster (nothing proposed).
		inline C::JointLatchInput In(double sec)
		{
			C::JointLatchInput in;
			in.timeUs = Us(sec);
			in.rasterW = kW;
			in.rasterH = kH;
			return in;
		}

		// Witness A reads 960x540 (a conventional pair), B has current-shot credit `credit` x c1 on that pair after `dwell` s.
		inline void TwoWitness(C::JointLatchInput& in, double credit, double dwell)
		{
			in.classicalValid = true;
			in.classicalNx = 960; in.classicalNxDenom = kW;
			in.classicalNy = 540; in.classicalNyDenom = kH;
			in.currentShotDwellSec = dwell;
			in.currentShotCreditX = in.currentShotCreditY = credit * in.c1;
			in.currentShotNewestCreditUs = in.timeUs;
		}

		// B alone holds a confident 960x540 pair over `shots` shots with LLR `llr` x c1.
		inline void ChainPair(C::JointLatchInput& in, double llr, int shots)
		{
			in.haveChainPair = true;
			in.chainNx = 960; in.chainNxDenom = kW;
			in.chainNy = 540; in.chainNyDenom = kH;
			in.chainLlrX = in.chainLlrY = llr * in.c1;
			in.chainShots = shots;
			in.chainInformative = true;
		}

		inline bool IsEntry(C::JointLatchEvent e) { return e == C::JointLatchEvent::EnteredChainAlone || e == C::JointLatchEvent::EnteredJoint; }

		// ---- M4 reference: the private stage-layout FFT the shared unit replaced (verbatim arithmetic of the three copies) ----
		inline void OldStageFft(std::vector<double>& re, std::vector<double>& im)
		{
			const size_t n = re.size();
			std::vector<size_t> bitRev(n, 0u);
			for (size_t i = 1, j = 0; i < n; ++i)
			{
				size_t bit = n >> 1;
				for (; (j & bit) != 0u; bit >>= 1)
					j ^= bit;
				j ^= bit;
				bitRev[i] = j;
			}
			std::vector<double> twRe(n - 1), twIm(n - 1);
			const double kPi = 3.14159265358979323846;
			for (size_t len = 2; len <= n; len <<= 1)
			{
				const size_t halfLen = len >> 1;
				const size_t offset = halfLen - 1;
				const double angStep = -2.0 * kPi / static_cast<double>(len);
				for (size_t j = 0; j < halfLen; ++j)
				{
					const double ang = angStep * static_cast<double>(j);
					twRe[offset + j] = std::cos(ang);
					twIm[offset + j] = std::sin(ang);
				}
			}
			for (size_t i = 1; i < n; ++i)
			{
				const size_t j = bitRev[i];
				if (i < j)
				{
					std::swap(re[i], re[j]);
					std::swap(im[i], im[j]);
				}
			}
			for (size_t len = 2; len <= n; len <<= 1)
			{
				const size_t halfLen = len >> 1;
				const size_t offset = halfLen - 1;
				for (size_t start = 0; start < n; start += len)
					for (size_t j = 0; j < halfLen; ++j)
					{
						const double wr = twRe[offset + j], wi = twIm[offset + j];
						const size_t u = start + j, v = u + halfLen;
						const double vr = re[v] * wr - im[v] * wi;
						const double vi = re[v] * wi + im[v] * wr;
						const double ur = re[u], ui = im[u];
						re[u] = ur + vr; im[u] = ui + vi;
						re[v] = ur - vr; im[v] = ui - vi;
					}
			}
		}
	}

	using namespace SidFix;

	TEST_CLASS(SidFixTests)
	{
	public:
		// ---- H2: the joint latch is hard-disabled on every runtime path until E1c passes ---------------------------------------
		TEST_METHOD(H2_JointLatchRuntimeSettersAreHeldOffByTheE1cGate)
		{
			using namespace SidFix;
			Assert::IsFalse(C::Gates::kJointLatchE1cPassed, L"E1c has not passed: the gate is closed");
			ChainFx::ManualClock clock;
			C::ChainEstimator est(C::EstimatorSettings(), clock.Fn());
			est.SetJointLatchSettings(JointOn());
			Assert::IsFalse(est.GetJointLatchSettings().enabled, L"a runtime setter cannot switch the joint latch on");
			Assert::AreEqual<uint64_t>(1, est.GetCounters().gatedRuntimeRequests, L"the refusal is counted");
			Assert::IsTrue(est.StatusLine().find("held off by measurement gate: joint latch") != std::string::npos, L"and shown on the status line");
			// The monitor's setter (the product path a Config key would use) goes through the same gate.
			SourceResolutionMonitor::Monitor mon;
			mon.SetChainJointLatch(JointOn());
			Assert::IsFalse(mon.ChainEstimatorRef().GetJointLatchSettings().enabled, L"the monitor path is held off too");
			// Construction settings are the offline-evaluation path: honoured, and labelled.
			C::EstimatorSettings evalCfg;
			evalCfg.jointLatch.enabled = true;
			C::ChainEstimator evalEst(evalCfg, clock.Fn());
			Assert::IsTrue(evalEst.StatusLine().find("EVALUATION ONLY") != std::string::npos, L"evaluation construction is visible");
		}

		// ---- H3: the SOTA detectors stay off on every runtime path ----------------------------------------------------------------
		TEST_METHOD(H3_SotaRuntimeSettersAreHeldOff)
		{
			ChainFx::ManualClock clock;
			C::ChainEstimator est(C::EstimatorSettings(), clock.Fn());
			C::HdrNoiseSettings hdr; hdr.enabled = true;
			C::NeuralSrSettings nsr; nsr.enabled = true;
			C::InterlacedSettings intl; intl.enabled = true;
			C::StaticPatchRankSettings rank; rank.enabled = true;
			C::EwaJincSettings ewa; ewa.enabled = true;
			est.SetHdrNoiseSettings(hdr);
			est.SetNeuralSrSettings(nsr);
			est.SetInterlacedSettings(intl);
			est.SetStaticPatchRankSettings(rank);
			est.SetEwaJincSettings(ewa);
			Assert::AreEqual<uint64_t>(5, est.GetCounters().gatedRuntimeRequests, L"all five SOTA requests are refused and counted");
			const std::string st = est.StatusLine();
			Assert::IsTrue(st.find("SOTA #2 neural SR") != std::string::npos && st.find("SOTA #5 EWA-Jinc") != std::string::npos, L"and named");

			// C4 (P6-SID-GATE): counts and status text survive a pass-through mutant (a setter that counts and names the refusal but still
			// applies the settings). Evaluate frames and read the detectors' own raw-score block, EvaluationDetail::sota, which each
			// detector fills only while it is enabled (ChainEstimator.h SotaRaw): with every request held, none may have run.
			int heldEvals = 0;
			int heldSotaRan = 0;
			RunSotaProbe(est, clock, heldEvals, heldSotaRan);
			Assert::IsTrue(heldEvals > 0, L"fixture: the held estimator evaluated frames");
			Assert::AreEqual(0, heldSotaRan, L"no SOTA detector ran on any evaluation (every runtime request held off)");

			// Control: the same frames with the same five detectors given at CONSTRUCTION (the evaluation-build route, honoured in the
			// test project) do run, so "nothing ran" above is the gate, not an input on which the detectors never run.
			C::EstimatorSettings evalCfg;
			evalCfg.hdrNoise.enabled = true;
			evalCfg.neuralSr.enabled = true;
			evalCfg.interlaced.enabled = true;
			evalCfg.staticPatchRank.enabled = true;
			evalCfg.ewaJinc.enabled = true;
			ChainFx::ManualClock evalClock;
			C::ChainEstimator evalEst(evalCfg, evalClock.Fn());
			int evalEvals = 0;
			int evalSotaRan = 0;
			RunSotaProbe(evalEst, evalClock, evalEvals, evalSotaRan);
			Assert::IsTrue(evalEvals > 0, L"control fixture: the evaluation-build estimator evaluated frames");
			Assert::IsTrue(evalSotaRan > 0, L"control: given at construction, the SOTA detectors run on the same frames");
		}

		// ---- H2 / E1c criterion (4): classical frames never confirm an ABR step mark -----------------------------------------------
		TEST_METHOD(H2_StepMarkClassicalPairNeverConfirms)
		{
			C::StepMarkSettings s;
			s.enabled = true;
			s.classicalPairConfirm = true;   // even switched on, the closed E1c gate holds it
			C::ChainStepMark sm(s);
			C::StepMarkLatchContext ctx;
			ctx.latched = true;
			ctx.nx = 960; ctx.Nx = 1920; ctx.ny = 540; ctx.Ny = 1080;
			sm.OnAbrStep(10000000, -0.25);
			Assert::IsTrue(sm.IsPending());
			for (int i = 0; i < 4; ++i)
			{
				C::StepMarkClassicalFrame f;
				f.timeUs = 10000000 + 500000 * (i + 1);
				f.informative = true;
				f.hasPair = true;
				f.nx = 480; f.Nx = 1920; f.ny = 270; f.Ny = 1080;   // another conventional size (1/4), fresh every frame
				f.rasterW = 1920; f.rasterH = 1080;
				const C::StepMarkOutput o = sm.OnClassicalFrame(f, ctx);
				Assert::IsTrue(o.reason != C::StepMarkReason::ConfirmedByClassicalPair, L"the E1c quality-proxy class never confirms");
				Assert::IsTrue(o.action == C::StepMarkAction::None, L"no void / release from classical frames");
			}
			Assert::AreEqual<uint64_t>(0, sm.Counters().confirmedByClassical);
			Assert::AreEqual<uint64_t>(4, sm.Counters().classicalFramesIgnoredByGate, L"visibly counted");
			// The chain-contradiction path (0 false confirmations in E1c) still confirms.
			C::TentativeEvalRecord rec;
			rec.timeUs = 12500000;
			rec.chainContradicts = true;
			const C::StepMarkOutput o = sm.OnChainEvaluation(rec, ctx);
			Assert::IsTrue(o.reason == C::StepMarkReason::ConfirmedByChainContradiction);
		}

		// ---- H2 / E1c criterion (1) + L2: joint entry never uses pre-step or other-shot evidence --------------------------------
		TEST_METHOD(H2_JointEntryRefusesPreStepAndOtherShotEvidence)
		{
			using namespace SidFix;
			// (a) the E1c failure: the chain shot began (5 s) before an ABR mark (10 s); A is fresh (12 s).
			{
				C::ChainJointLatch jl(JointOn());
				C::JointLatchInput in = In(12.0);
				TwoWitness(in, 1.0, 7.0);
				in.currentShotStartUs = Us(5.0);
				in.lastAbrMarkUs = Us(10.0);
				in.classicalTimeUs = Us(12.0);
				const C::JointLatchOutput o = jl.Step(in);
				Assert::IsFalse(o.latched, L"credit gathered across a step does not enter");
				Assert::IsTrue(o.reason == C::JointLatchReason::PreStepEvidence);
				Assert::AreEqual<uint64_t>(1, jl.Counters().preStepEvidenceRefused);
			}
			// (b) A's row predates the step although the shot started after it.
			{
				C::ChainJointLatch jl(JointOn());
				C::JointLatchInput in = In(16.0);
				TwoWitness(in, 1.0, 4.0);
				in.currentShotStartUs = Us(12.0);
				in.lastAbrMarkUs = Us(11.0);
				in.classicalTimeUs = Us(10.5);
				Assert::IsFalse(jl.Step(in).latched, L"A from before the step");
			}
			// (c) L2: A from the previous shot (no mark at all).
			{
				C::ChainJointLatch jl(JointOn());
				C::JointLatchInput in = In(16.0);
				TwoWitness(in, 1.0, 4.0);
				in.currentShotStartUs = Us(12.0);
				in.classicalTimeUs = Us(11.0);
				Assert::IsFalse(jl.Step(in).latched, L"A straddles a cut");
			}
			// Control: all evidence after the mark and inside the shot enters.
			{
				C::ChainJointLatch jl(JointOn());
				C::JointLatchInput in = In(16.0);
				TwoWitness(in, 1.0, 4.0);
				in.currentShotStartUs = Us(12.0);
				in.lastAbrMarkUs = Us(11.0);
				in.classicalTimeUs = Us(15.5);
				const C::JointLatchOutput o = jl.Step(in);
				Assert::IsTrue(o.latched && o.event == C::JointLatchEvent::EnteredJoint, L"the control enters: the refusals above are not vacuous");
			}
		}

		// ---- M6: overlays and starvation releases keep the established-stream bar --------------------------------------------
		TEST_METHOD(M6_MenuHoldAndStarvationKeepTheEarnedBar)
		{
			using namespace SidFix;
			{
				C::ChainJointLatch jl(JointOn());
				for (int t = 0; t <= 200; ++t)
					jl.Step(In(t));
				const double c1 = In(0).c1;
				Assert::AreEqual(2.0 * c1, jl.Bar(Us(200.0), c1), 1e-9, L"fixture: 200 s of stable stream earned the grown bar");
				C::JointLatchInput menu = In(201.0);
				menu.menuHold = true;
				jl.Step(menu);
				Assert::AreEqual(2.0 * c1, jl.Bar(Us(202.0), c1), 1e-9, L"a pause menu is not a material change: the bar is kept");
				Assert::AreEqual(1.0, jl.JointFraction(Us(202.0)), 1e-9, L"and the joint fraction");
			}
			{
				C::ChainJointLatch jl(JointOn());
				C::JointLatchInput e = In(0.0);
				ChainPair(e, 2.0, 2);
				Assert::IsTrue(jl.Step(e).latched, L"fixture: chain-alone entry");
				double releasedAt = -1.0;
				C::JointLatchEvent cause = C::JointLatchEvent::None;
				for (int t = 1; t <= 400 && releasedAt < 0; ++t)
				{
					C::JointLatchInput in = In(t);
					in.shotBoundary = (t % 30) == 0;
					const C::JointLatchOutput o = jl.Step(in);
					if (C::JointLatchEventIsRelease(o.event))
					{
						releasedAt = t;
						cause = o.event;
					}
				}
				Assert::IsTrue(releasedAt > 0 && releasedAt <= 181.0, L"fixture: a starved latch releases within the 180 s guarantee");
				Assert::IsTrue(cause != C::JointLatchEvent::ReleasedNative && cause != C::JointLatchEvent::ReleasedReset);
				const double c1 = In(0).c1;
				Assert::IsTrue(jl.Bar(Us(releasedAt + 1.0), c1) > 1.5 * c1, L"re-entry after a starvation release starts at the bar the stream earned");
			}
		}

		// ---- M6: one simulated hour in each direction, driving ChainJointLatch::Step at a 1 s cadence ----------------------
		TEST_METHOD(M6_OneHourAntiFlapBothDirections)
		{
			using namespace SidFix;
			// (a) A stable NATIVE hour: every 300 s a pause menu (5 s), then a 20 s two-witness misreading burst (A reads 960x540,
			// B has 0.6 c1 current-shot credit) plus a chain-alone burst (1.2 c1 over 2 shots). Nothing may enter.
			{
				C::ChainJointLatch jl(JointOn());
				int entries = 0;
				for (int t = 0; t < 3600; ++t)
				{
					C::JointLatchInput in = In(t);
					in.shotBoundary = (t % 45) == 0;
					const int phase = t % 300;
					if (t >= 300 && phase >= 290)
						in.menuHold = true;
					else if (t >= 300 && phase < 20)
					{
						TwoWitness(in, 0.6, 5.0);
						in.classicalTimeUs = in.timeUs;
						in.currentShotStartUs = in.timeUs - Us(5.0);
						ChainPair(in, 1.2, 2);
					}
					if (IsEntry(jl.Step(in).event))
						++entries;
				}
				Assert::AreEqual(0, entries, L"an hour into a stable native stream, menus and short misreadings never latch it (OD 11-08 23:25)");
			}
			// (b) A true UPSCALE hour: fresh chain proof every 10 s; a pause menu (3 s) every 600 s. The latch drops only for the
			// menus (R7) and resumes after each one; no other release, latched >= 99 % of the hour.
			{
				C::ChainJointLatch jl(JointOn());
				C::JointLatchInput e = In(0.0);
				ChainPair(e, 2.0, 2);
				Assert::IsTrue(jl.Step(e).latched);
				int releases = 0, menuReleases = 0, latchedSec = 0;
				for (int t = 1; t < 3600; ++t)
				{
					C::JointLatchInput in = In(t);
					in.shotBoundary = (t % 45) == 0;
					in.chainInformative = true;
					in.rawX = in.rawY = 0.1;
					if (t % 10 == 0)
					{
						in.gainX = in.gainY = 0.3 * in.c1;
						in.gainTimeX = in.gainTimeY = in.timeUs;
					}
					const int phase = t % 600;
					if (t >= 600 && phase < 3)
						in.menuHold = true;
					else
						ChainPair(in, 1.2, 2);   // the chain keeps reading the pair (below the grown bar, above the base bar)
					const C::JointLatchOutput o = jl.Step(in);
					if (C::JointLatchEventIsRelease(o.event))
					{
						++releases;
						if (o.event == C::JointLatchEvent::ReleasedMenu)
							++menuReleases;
					}
					if (o.latched)
						++latchedSec;
				}
				Assert::AreEqual(menuReleases, releases, L"a true upscale releases only for the menus");
				Assert::AreEqual(5, menuReleases);
				Assert::IsTrue(latchedSec >= 3564, L"and stays latched >= 99 % of the hour (no flicker, OD 11-08 23:35)");
				Assert::AreEqual<uint64_t>(5, jl.Counters().menuResumes, L"each menu is followed by a resume of the same pair");
			}
		}

		// ---- M7: the Live empirical floor needs a calibrated null for its own statistic ---------------------------------------
		TEST_METHOD(M7_LiveEmpiricalFloorIsHeldToShadowWithoutACalibratedNull)
		{
			// C6 (P6-SID-GATE): per-evaluation floors, so the test can tell "held" (measured != theory, applied == theory) from "no
			// effect" (nothing measured, or a measured floor equal to theory, where holding it changes nothing).
			struct FloorSeen
			{
				int evals = 0;
				int measuredDiffers = 0;   // valid measured floor differing from the theoretical one by > 10 %
				int appliedNotTheory = 0;  // applied floor != theoretical floor
			};
			auto run = [](C::EmpiricalFloorMode mode, uint64_t* held, FloorSeen* seen) {
				C::EstimatorSettings s;
				s.empiricalFloorMode = mode;
				ChainFx::ManualClock clock;
				C::ChainEstimator est(s, clock.Fn());
				est.SetSynchronous(true);
				if (seen)
				{
					est.SetEvaluationObserver([seen](const C::EvaluationDetail& d) {
						++seen->evals;
						const double theory = d.theoreticalFloorCodes;
						if (d.empiricalFloorValid[0] && std::fabs(d.empiricalFloorCodes[0] - theory) > 0.1 * theory)
							++seen->measuredDiffers;
						if (std::fabs(d.floorCodes - theory) > 1e-12)
							++seen->appliedNotTheory;
					});
				}
				est.SetMode(C::EstimatorMode::Shadow);
				const ChainFx::Plane p = ChainFx::MakePlane(1920, 1080, 21, 4);   // an 8-bit ladder: the measured floor differs from theory
				std::string trace;
				for (int i = 0; i < 24; ++i)
				{
					const double t = 0.5 * i;
					clock.Set(t * 1000.0);
					ChainFx::Feed(est, p, static_cast<uint64_t>(i) + 1, t);
					G::Record rec;
					if (est.Held().ReadLatest(0, rec))
					{
						const G::Packed pk = G::Pack(rec);
						trace.append(reinterpret_cast<const char*>(pk.bytes), G::kRecordBytesMax);
					}
				}
				if (held)
					*held = est.GetCounters().liveFloorHeldNoCalibratedNull;
				est.Stop();
				return trace;
			};
			uint64_t held = 0;
			FloorSeen liveSeen;
			const std::string off = run(C::EmpiricalFloorMode::Off, nullptr, nullptr);
			const std::string live = run(C::EmpiricalFloorMode::Live, &held, &liveSeen);
			Assert::IsTrue(held > 0, L"the Live floor was measured and held (counted)");
			// C6: "" == "" would pass if ReadLatest never succeeded; both traces must hold published records.
			Assert::IsFalse(off.empty(), L"fixture: the Off run published records");
			Assert::IsFalse(live.empty(), L"fixture: the Live run published records");
			Assert::AreEqual(off.size(), live.size(), L"the same number of records was read in both runs");
			Assert::IsTrue(off == live, L"without a calibrated null the Live floor cannot change a published record");
			// C6 control, held vs no effect: on this input the measured floor differs from theory (sd of the +-7 code uniform noise is
			// 14 / sqrt(12) = 4.0 codes, against a step-4 rounding floor of 4 / sqrt(12) = 1.15: > 3x, so a 10 % bar has wide margin), so
			// applying it WOULD change the gate statistic; the hold is what kept the applied floor on theory.
			Assert::IsTrue(liveSeen.evals > 0, L"fixture: the Live run evaluated");
			Assert::IsTrue(liveSeen.measuredDiffers > 0, L"control: the Live floor measured a value that differs from theory");
			Assert::AreEqual(0, liveSeen.appliedNotTheory, L"held: the applied floor stayed the theoretical one on every evaluation");
		}

		// ---- M5: candidate ratios come from the scaling module, never from a private list ----------------------------------
		TEST_METHOD(M5_ReferenceRatiosComeOnlyFromTheScalingModule)
		{
			const SourceResolution::Tracker t, h, v;
			const SourceResolutionMonitor::ClassicalRefDetailSnapshot snap =
				SourceResolutionMonitor::CaptureTrackerReferenceDetails(t, h, v, 3840, 2160, false, nullptr);
			Assert::IsTrue(!snap.entries.empty(), L"fixture: the published geometries give candidate ratios");
			std::size_t count = 0;
			const Scaling::GeometrySet::Geometry* geoms = Scaling::GeometrySet::Geometries(count);
			for (const SourceResolutionMonitor::ClassicalRefDetailSnapshot::Entry& e : snap.entries)
			{
				bool published = false;
				for (std::size_t gi = 0; gi < count && !published; ++gi)
				{
					double rx[2], ry[2];
					const int forms = Scaling::GeometrySet::RatioForms(geoms[gi], 3840, 2160, rx, ry);
					for (int f = 0; f < forms; ++f)
						if (std::fabs(rx[f] - e.ratio) <= 1e-6 || std::fabs(ry[f] - e.ratio) <= 1e-6)
							published = true;
				}
				Assert::IsTrue(published, (L"ratio not from Scaling::GeometrySet: " + std::to_wstring(e.ratio)).c_str());
			}
			const SourceResolutionMonitor::ClassicalRefDetailSnapshot none =
				SourceResolutionMonitor::CaptureTrackerReferenceDetails(t, h, v, 0, 0, false, nullptr);
			Assert::AreEqual<size_t>(0, none.entries.size(), L"no raster, no published geometries, no invented ratios");
		}

		// ---- M8: the classical-only refusal is posted once per episode, not on every evaluation -----------------------------
		TEST_METHOD(M8_ClassicalOnlyRefusalNoticeIsPostedOnItsEdgeOnly)
		{
			C::EstimatorSettings cfg;
			cfg.jointLatch.enabled = true;   // construction = the offline-evaluation path (SidGates.h)
			ChainFx::ManualClock clock;
			C::ChainEstimator est(cfg, clock.Fn());
			est.SetSynchronous(true);
			est.SetMode(C::EstimatorMode::On);
			const ChainFx::Plane native = ChainFx::MakePlane(1920, 1080, 31, 1);   // the chain proposes no upscaled pair
			for (int i = 0; i < 40; ++i)
			{
				const double t = 0.5 * i;
				clock.Set(t * 1000.0);
				est.SetClassicalFresh(true, 0.5, 0.5, false, false, false, false);   // A alone reads 960x540 on every frame
				ChainFx::Feed(est, native, static_cast<uint64_t>(i) + 1, t);
			}
			Assert::IsTrue(est.GetCounters().jointLatch.wouldBeClassicalOnly >= 10, L"fixture: A alone proposed on many evaluations");
			int classicalOnly = 0;
			std::string text;
			while (est.TakeNotice(text))
				if (text.find("classical only") != std::string::npos)
					++classicalOnly;
			Assert::AreEqual(1, classicalOnly, L"one notice for the episode, not one per evaluation");
		}

		// ---- M8: the notice queue is bounded and coalesces repeats ---------------------------------------------------------
		TEST_METHOD(M8_NoticeQueueIsBoundedAndCoalescesRepeats)
		{
			C::EvidenceLog log(C::EvidenceLogSettings(), nullptr, []() { return 0.0; }, []() { return std::string("20261128-000000"); });
			for (int i = 0; i < 3600; ++i)
				log.PostNotice("Source identity: would-be (classical only)");
			std::string text;
			int taken = 0;
			while (log.TakeNotice(text))
				++taken;
			Assert::AreEqual(1, taken, L"an hour of the same refusal is one queued notice");
			Assert::IsTrue(text.find("(x3600)") != std::string::npos, L"carrying its count");
			for (int i = 0; i < 100; ++i)
				log.PostNotice("Source identity: event " + std::to_string(i));
			taken = 0;
			std::string last;
			while (log.TakeNotice(text))
			{
				++taken;
				last = text;
			}
			Assert::IsTrue(taken <= 32, L"the queue is bounded");
			Assert::IsTrue(last.find("older notices dropped") != std::string::npos, L"and the drops are visible");
		}

		// ---- M3: owner decision A (classical alone never switches) whenever the chain voter is wired -----------------------
		TEST_METHOD(M3_ClassicalAloneCannotStepLowerWhileTheChainVoterIsWired)
		{
			auto run = [](bool wireChain) {
				SourceIdentity::Pipeline p;
				p.SetConsensusOn(true);
				G::HeldState geo;   // wired but silent: the chain has no confident reading
				if (wireChain)
					p.SetGeometrySource(&geo);
				SourceIdentity::Record r;
				for (int i = 0; i < 80; ++i)
				{
					SourceIdentity::FrameInput in;
					in.seq = static_cast<uint64_t>(i + 1);
					in.timeUs = static_cast<int64_t>(i + 1) * 500000;
					in.streamKey = 1;
					in.deliveredRatio = 1.0;
					in.apl = 0.4;
					in.nativeHeight = 1080;
					in.classical.reading = true;
					in.classical.bitrateQuality = 0.95;
					in.classical.kernel = -1;
					in.classical.declaredRatio = i >= 20 ? 0.5 : 1.0;
					in.classical.confidence = i >= 20 ? 0.9 : 0.0;
					in.classical.axisRatioX = in.classical.axisRatioY = i >= 20 ? 0.5 : 1.0;
					in.classical.axisConfidence = i >= 20 ? 0.9 : 0.0;
					r = p.Push(in);
				}
				return r;
			};
			const SourceIdentity::Record alone = run(false);
			Assert::IsTrue(alone.ratioH < 0.99f, L"control: with no chain voter the W1 classical-only consensus still re-bases");
			const SourceIdentity::Record wired = run(true);
			Assert::AreEqual(1.0f, wired.ratioH, L"with the chain voter wired, classical alone never steps the axis lower");
			Assert::AreEqual(1.0f, wired.ratioV);
		}

		// ---- M4: one shared FFT unit, bit-identical to the copies it replaced ----------------------------------------------
		TEST_METHOD(M4_SharedFftIsBitIdenticalToTheReplacedCopies)
		{
			namespace F = VpCore::Radix2Fft;
			for (size_t n : { size_t(64), size_t(256), size_t(1024) })
			{
				std::vector<double> re(n), im(n, 0.0);
				uint32_t x = 12345u + static_cast<uint32_t>(n);
				for (size_t i = 0; i < n; ++i)
				{
					x = x * 1664525u + 1013904223u;
					re[i] = static_cast<double>(x >> 8) / 16777216.0 - 0.5;
				}
				std::vector<double> oRe = re, oIm = im;
				SidFix::OldStageFft(oRe, oIm);
				F::Plan plan;
				plan.Ensure(n);
				std::vector<double> sRe = re, sIm = im;
				plan.Forward(sRe.data(), sIm.data());
				Assert::AreEqual(0, std::memcmp(oRe.data(), sRe.data(), n * sizeof(double)), L"forward re: bit-identical");
				Assert::AreEqual(0, std::memcmp(oIm.data(), sIm.data(), n * sizeof(double)), L"forward im: bit-identical");
				// Against the definition (naive DFT) and the inverse round trip.
				const double kPi = 3.14159265358979323846;
				for (size_t k = 0; k < n; k += n / 8)
				{
					double dr = 0.0, di = 0.0;
					for (size_t i = 0; i < n; ++i)
					{
						dr += re[i] * std::cos(-2.0 * kPi * k * i / n);
						di += re[i] * std::sin(-2.0 * kPi * k * i / n);
					}
					Assert::AreEqual(dr, sRe[k], 1e-9);
					Assert::AreEqual(di, sIm[k], 1e-9);
				}
				plan.InverseScaled(sRe.data(), sIm.data());
				for (size_t i = 0; i < n; ++i)
				{
					Assert::AreEqual(re[i], sRe[i], 1e-12);
					Assert::AreEqual(0.0, sIm[i], 1e-12);
				}
			}
		}

		// ---- SW-COREMISC item 5 (FS-7): U28 refuses a length that is not a power of two ---------------------------------------
		// Forward's butterflies assume n = 2^k: at n = 12 the last stage (len 8, start 8) writes re / im[12..15], past the caller's n
		// samples. Each buffer carries kGuard sentinels after its n samples (16 >= the 4 past-the-end writes, so even an out-of-bounds
		// write stays inside the test's own allocation and is SEEN instead of corrupting the heap). Refused = no sample written, no
		// sentinel touched, the plan never Ready for 12. The power-of-two n = 16 in the same kind of buffers is the positive control
		// (transformed, against the naive DFT, sentinels intact).
		TEST_METHOD(FS7_Radix2FftRefusesANonPowerOfTwoLengthWithoutWriting)
		{
			namespace F = VpCore::Radix2Fft;
			const double kPi = 3.14159265358979323846;
			const size_t kGuard = 16;
			const double kSentinel = -7777.25;
			auto filled = [&](size_t n) {
				std::vector<double> v(n + kGuard, kSentinel);
				for (size_t i = 0; i < n; ++i)
					v[i] = std::sin(0.7 * static_cast<double>(i) + 0.3);
				return v;
			};
			auto guardsIntact = [&](const std::vector<double>& v, size_t n) {
				for (size_t i = n; i < v.size(); ++i)
					if (v[i] != kSentinel)
						return false;
				return true;
			};

			const size_t bad = 12;
			Assert::IsFalse(F::IsPowerOfTwo(bad));
			std::vector<size_t> bitRev(bad, 0u);
			std::vector<double> twRe(bad - 1, 0.0);
			std::vector<double> twIm(bad - 1, 0.0);
			F::BuildBitReverse(bad, bitRev.data());
			F::BuildStageTwiddles(bad, twRe.data(), twIm.data());

			std::vector<double> re = filled(bad);
			std::vector<double> im = filled(bad);
			const std::vector<double> re0 = re;
			const std::vector<double> im0 = im;
			F::Forward(re.data(), im.data(), bitRev.data(), twRe.data(), twIm.data(), bad);
			Assert::IsTrue(guardsIntact(re, bad) && guardsIntact(im, bad), L"Forward(n = 12) wrote past the n samples");
			Assert::IsTrue(re == re0 && im == im0, L"Forward(n = 12) is refused: no sample changed");

			re = filled(bad);
			im = filled(bad);
			F::InverseScaled(re.data(), im.data(), bitRev.data(), twRe.data(), twIm.data(), bad);
			Assert::IsTrue(guardsIntact(re, bad) && guardsIntact(im, bad), L"InverseScaled(n = 12) wrote past the n samples");

			F::Plan plan;
			plan.Ensure(bad);
			Assert::IsFalse(plan.Ready(bad), L"Plan::Ensure(12) is refused: never Ready for a non-power-of-two length");
			re = filled(bad);
			im = filled(bad);
			plan.Forward(re.data(), im.data());
			Assert::IsTrue(guardsIntact(re, bad) && guardsIntact(im, bad), L"a refused plan writes nothing past n");
			Assert::IsTrue(re == re0 && im == im0, L"a refused plan transforms nothing");

			// Positive control: n = 16 in the same kind of guarded buffers.
			const size_t good = 16;
			plan.Ensure(good);
			Assert::IsTrue(plan.Ready(good), L"Plan::Ensure(16) builds");
			re = filled(good);
			im = std::vector<double>(good + kGuard, kSentinel);
			for (size_t i = 0; i < good; ++i)
				im[i] = 0.0;
			const std::vector<double> x = re;
			plan.Forward(re.data(), im.data());
			Assert::IsTrue(guardsIntact(re, good) && guardsIntact(im, good), L"n = 16 stays inside its samples");
			Assert::IsTrue(re != x, L"n = 16 is transformed");
			for (size_t k = 0; k < good; ++k)
			{
				double dr = 0.0;
				double di = 0.0;
				for (size_t i = 0; i < good; ++i)
				{
					dr += x[i] * std::cos(-2.0 * kPi * static_cast<double>(k * i) / static_cast<double>(good));
					di += x[i] * std::sin(-2.0 * kPi * static_cast<double>(k * i) / static_cast<double>(good));
				}
				Assert::AreEqual(dr, re[k], 1e-9);
				Assert::AreEqual(di, im[k], 1e-9);
			}
		}

		// ---- Review M5: the shared Welch-PSD building blocks are bit-identical to the private loops they replaced -----------
		TEST_METHOD(M5_SharedWindowedPsdIsBitIdenticalToTheReplacedLoops)
		{
			namespace F = VpCore::Radix2Fft;
			const size_t n = 256;
			const int winLen = 200;   // zero-padded segment, as in the residual / chroma wrappers when the line is short
			std::vector<double> line(600), win(winLen);
			uint32_t x = 777u;
			for (double& v : line)
			{
				x = x * 1664525u + 1013904223u;
				v = 300.0 + static_cast<double>(x >> 20) / 16.0;
			}
			const double kPi = 3.14159265358979323846;
			for (int i = 0; i < winLen; ++i)
				win[static_cast<size_t>(i)] = 0.5 - 0.5 * std::cos(2.0 * kPi * (i + 0.5) / winLen);
			F::Plan plan;
			plan.Ensure(n);
			const int half = static_cast<int>(n / 2);
			for (int oneSided = 0; oneSided < 2; ++oneSided)
			{
				std::vector<double> psdOld(n / 2 + 1, 0.0), psdNew(n / 2 + 1, 0.0);
				for (int start = 0; start + winLen <= static_cast<int>(line.size()); start += 137)
				{
					// the private loop (verbatim arithmetic of the four wrappers)
					std::vector<double> re(n), im(n);
					double mean = 0.0;
					for (int i = 0; i < winLen; ++i)
						mean += line[static_cast<size_t>(start + i)];
					mean /= static_cast<double>(winLen);
					for (int i = 0; i < static_cast<int>(n); ++i)
					{
						re[static_cast<size_t>(i)] = (i < winLen) ? (line[static_cast<size_t>(start + i)] - mean) * win[static_cast<size_t>(i)] : 0.0;
						im[static_cast<size_t>(i)] = 0.0;
					}
					SidFix::OldStageFft(re, im);
					for (int k = 0; k <= half; ++k)
					{
						const double rk = re[static_cast<size_t>(k)], ik = im[static_cast<size_t>(k)];
						if (oneSided)
							psdOld[static_cast<size_t>(k)] += (rk * rk + ik * ik) * ((k == 0 || k == half) ? 1.0 : 2.0);
						else
							psdOld[static_cast<size_t>(k)] += rk * rk + ik * ik;
					}
					// the shared unit
					std::vector<double> sre(n), sim(n);
					F::WindowedSegmentSpectrum(line.data() + start, winLen, win.data(), n, plan.bitRev.data(), plan.twRe.data(), plan.twIm.data(),
						sre.data(), sim.data());
					F::AccumulatePower(sre.data(), sim.data(), 0, half, half, oneSided != 0, psdNew.data());
				}
				Assert::AreEqual(0, std::memcmp(psdOld.data(), psdNew.data(), psdOld.size() * sizeof(double)), L"bit-identical PSD");
			}
		}

		// ---- Review M3: closed-gate construction settings are refused outside an evaluation build --------------------------
		TEST_METHOD(M3_ConstructionSettingsCannotOpenAGateInAProductionBuild)
		{
			Assert::IsTrue(C::Gates::kEvaluationBuild, L"fixture: the test project is the evaluation build (VP_SID_EVALUATION_BUILD)");
			// C3 (P6-SID-GATE): all SIX construction-gated items (ApplyConstructionGates' table), not 3 of them. The build-file side (no
			// product project defines VP_SID_EVALUATION_BUILD) is tools/test_sid_evaluation_define.py in the PY lane.
			C::EstimatorSettings s;
			s.jointLatch.enabled = true;
			s.hdrNoise.enabled = true;
			s.neuralSr.enabled = true;
			s.interlaced.enabled = true;
			s.staticPatchRank.enabled = true;
			s.ewaJinc.enabled = true;
			const uint32_t allSix = C::Gates::kGateJointLatch | C::Gates::kGateHdrNoise | C::Gates::kGateNeuralSr |
				C::Gates::kGateInterlaced | C::Gates::kGateStaticPatchRank | C::Gates::kGateEwaJinc;
			uint32_t held = 0u, evaluation = 0u;
			C::EstimatorSettings product = s;
			C::ApplyConstructionGates(product, false, held, evaluation);   // the production build's call (kEvaluationBuild == false)
			Assert::IsFalse(product.jointLatch.enabled, L"production: joint latch stripped");
			Assert::IsFalse(product.hdrNoise.enabled, L"production: SOTA #1 HDR noise floor stripped");
			Assert::IsFalse(product.neuralSr.enabled, L"production: SOTA #2 neural SR stripped");
			Assert::IsFalse(product.interlaced.enabled, L"production: SOTA #3 interlaced stripped");
			Assert::IsFalse(product.staticPatchRank.enabled, L"production: SOTA #4 static rank stripped");
			Assert::IsFalse(product.ewaJinc.enabled, L"production: SOTA #5 EWA-Jinc stripped");
			Assert::AreEqual(allSix, held, L"production: each of the six is reported held");
			Assert::AreEqual(0u, evaluation);
			C::EstimatorSettings eval = s;
			C::ApplyConstructionGates(eval, true, held, evaluation);
			Assert::IsTrue(eval.jointLatch.enabled && eval.hdrNoise.enabled && eval.neuralSr.enabled, L"evaluation build: honoured");
			Assert::IsTrue(eval.interlaced.enabled && eval.staticPatchRank.enabled && eval.ewaJinc.enabled, L"evaluation build: honoured");
			Assert::AreEqual(0u, held);
			Assert::AreEqual(allSix, evaluation, L"evaluation build: each of the six is labelled EVALUATION ONLY");
			// Control: items that were not requested are neither held nor labelled.
			C::EstimatorSettings none;
			C::ApplyConstructionGates(none, false, held, evaluation);
			Assert::AreEqual(0u, held, L"control: nothing requested, nothing held");
			Assert::AreEqual(0u, evaluation);
		}

		// ---- Review M4: the joint latch's pre-step guard is fed ABR marks with the step mark OFF --------------------------
		// LS-IN-SIDT3 C10: the test asserted only the plumbing counter (abrMarksForJoint); it now asserts the REFUSED EVIDENCE. Stream:
		// SourceIdStageS2Tests::EndToEndChainEstimatorJointLatchEntriesAndOd2HardBoundG1VsG2 part (b), sample for sample (SidSynthSnapshot.h):
		// one cut-free 5 s shot of 1080p-in-4K with classical A reading 0.5 x 0.5, on which the joint latch enters (proven there and by the
		// unmarked twin below). Here an ABR mark at t0 = 1 s, after the shot started at 0 s, makes every joint entry of that shot pre-step
		// evidence (ChainJointLatch: the chain shot began before the newest mark), with the step mark OFF.
		// Fails if: the estimator feeds lastAbrMarkUs to the joint latch only while the step mark is on (the M4 defect: then the marked run
		// enters like its twin), or the joint latch's pre-step guard is removed.
		TEST_METHOD(M4_JointLatchPreStepGuardIsFedWithTheStepMarkOff)
		{
			namespace Syn = SidSynth;
			struct RunOut
			{
				int latchNx = -1;
				C::EstimatorCounters counters;
			};
			auto run = [](bool noteMark) {
				RunOut out;
				C::EstimatorSettings cfg;
				cfg.jointLatch.enabled = true;   // evaluation construction
				cfg.stepMark.enabled = false;
				cfg.conventionDrivenProposals = true;
				ChainFx::ManualClock clock;
				C::ChainEstimator est(cfg, clock.Fn());
				est.SetSynchronous(true);
				est.SetMode(C::EstimatorMode::On);
				est.SetClassicalFresh(true, 0.5, 0.5, false);
				for (int s = 0; s <= 5; ++s)
				{
					clock.Set(static_cast<double>(s) * 1500.0);
					const uint64_t seq = static_cast<uint64_t>(10 + s);
					if (noteMark && s == 1)
						est.NoteAbrStepEvent(1000000, 0.25, seq);
					const C::LineSnapshot up = Syn::MakeSynthSnapshot(Syn::kUhdW, Syn::kUhdH, 1920, 1080, Syn::kBilinear, 1, seq,
						static_cast<int64_t>(s) * 1000000, 4101u + static_cast<uint64_t>(s), s == 0);
					Assert::IsTrue(est.SubmitLines(up));
				}
				out.latchNx = est.StatusInput().latchNx;
				out.counters = est.GetCounters();
				return out;
			};

			const RunOut marked = run(true);
			Assert::AreEqual<uint64_t>(1, marked.counters.abrMarksForJoint, L"the mark reached the joint latch's guard without the step mark");
			Assert::AreEqual(0, marked.latchNx, L"the shot straddles the mark: no joint entry");
			Assert::AreEqual<uint64_t>(0, marked.counters.jointLatch.entriesJoint);
			Assert::IsTrue(marked.counters.jointLatch.preStepEvidenceRefused >= 1u, L"the refused entry is the pre-step guard's, visibly counted");
			Assert::AreEqual<uint64_t>(0, marked.counters.stepMark.marksRaised, L"the step mark itself stayed off");

			// Negative control: the identical stream without the mark enters jointly (S2 5 (b)), so the refusal above is the mark's.
			const RunOut unmarked = run(false);
			Assert::AreEqual(1920, unmarked.latchNx, L"control: without the mark the same shot latches 1920x1080 jointly");
			Assert::AreEqual<uint64_t>(1, unmarked.counters.jointLatch.entriesJoint);
			Assert::AreEqual<uint64_t>(0, unmarked.counters.jointLatch.preStepEvidenceRefused);
			Assert::AreEqual<uint64_t>(0, unmarked.counters.abrMarksForJoint);
		}

		// ---- Review L3: a FALSE latch released by a menu may resume, and is then released again by its own evidence -------
		TEST_METHOD(L3_FalseLatchResumedAfterAMenuIsReleasedByItsOwnEvidence)
		{
			using namespace SidFix;
			C::ChainJointLatch jl(JointOn());
			C::JointLatchInput e = In(0.0);
			ChainPair(e, 2.0, 2);
			Assert::IsTrue(jl.Step(e).latched, L"fixture: a (false) chain-alone latch");
			for (int t = 1; t < 50; ++t)
				jl.Step(In(t));
			C::JointLatchInput menu = In(50.0);
			menu.menuHold = true;
			Assert::IsTrue(jl.Step(menu).event == C::JointLatchEvent::ReleasedMenu);
			C::JointLatchInput back = In(52.0);
			ChainPair(back, 1.1, 2);   // the misreading persists at the base bar only
			Assert::IsTrue(jl.Step(back).latched, L"the menu-released pair resumes at the base bar");
			Assert::AreEqual<uint64_t>(1, jl.Counters().menuResumes);
			double releasedAt = -1.0;
			for (int t = 53; t <= 400 && releasedAt < 0; ++t)
			{
				C::JointLatchInput in = In(t);
				in.shotBoundary = (t % 30) == 0;
				in.chainInformative = true;   // informative but never re-crediting the false pair
				if (C::JointLatchEventIsRelease(jl.Step(in).event))
					releasedAt = t;
			}
			Assert::IsTrue(releasedAt > 0 && releasedAt <= 52.0 + 181.0, L"no fresh proof: released within the 180 s guarantee after resuming");
			C::JointLatchInput again = In(releasedAt + 5.0);
			ChainPair(again, 1.1, 2);
			Assert::IsFalse(jl.Step(again).latched, L"after its own starvation release the false pair faces the earned bar, not the base bar");
		}
	};
}
