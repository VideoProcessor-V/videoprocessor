/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// Batch 3B (F97 Source Identity, safe subset — strictly excluding H1 & H2) V2 regression tests.
// Covers:
//   - H3: Monotone non-increasing LLR (all 4 classes + s0 == s1 linear case + ChainEvidence positive-tail pinning + negative control)
//   - SID-11: Chain-alone sub-harmonic roll-off disambiguation (unit + ChainEstimator wiring + negative control + kJointLatchE1cPassed == false)
//   - SID-20: Unreadable look-ahead refusal (!informative never agrees) + black frame & readable agreeing cut immediate commit (duration == 0.0)
//   - SID-32: Honest chroma origin status label while preserving W1 golden "; SID safety rules: off"
//   - SID-44: Local-only suspicious-clip saver (default off, UNC/traversal rejection, real disk writes, rolling cap + real disk eviction)
//   - L1: Preserve earlier pending nextDueMs when nativeHeld/dwell (true atomic CAS) + negative control
//   - L2: DumpR4 includes rasterW,rasterH while EvalsHeaderV4() remains 77 columns
//   - L3: Worker Run() try/catch counts workerExceptions, posts notice, surfaces status, and survives to process next job
//   - L7: DoReset() clears shot-start state so post-discontinuity blank/fade shots are not suppressed
//   - AbrStepDetector steady picture & AbrNoticePolicy drop-once
// Pure C++14, top-level TEST_CLASS (never in anonymous namespace).
// Registered in src/VP-V/build/VideoProcessor-Test.vcxproj.items.props by the Coordinator.
#include "pch.h"
#include "CppUnitTest.h"

#include "ChainEstimatorFixtures.h"
#include "SidSynthSnapshot.h"

#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/identity/AbrNoticePolicy.h>
#include <VP-V/modules/input/source_analysis/identity/AbrStepDetector.h>
#include <VP-V/modules/input/source_analysis/identity/SidDiagDump.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainCommon.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainEstimator.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainEvidence.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainNullTables.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainStatus.h>
#include <VP-V/modules/input/source_analysis/identity/chain/SidGates.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <process.h>
#else
#include <dirent.h>
#endif

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace SourceIdBatch3bV2
	{
		namespace C = SourceIdentity::Chain;
		namespace D = SourceIdentity::Diag;
		namespace G = SourceIdentity::Geometry;

		inline std::string UniqueTempBase(const char* prefix)
		{
			static std::atomic<uint64_t> seq{ 0 };
			const uint64_t id = seq.fetch_add(1, std::memory_order_relaxed) + 1;
			std::string base = "C:\\Windows\\Temp";
#ifdef _MSC_VER
			char* v = nullptr;
			size_t len = 0;
			if (_dupenv_s(&v, &len, "TEMP") == 0 && v != nullptr && v[0] != '\0')
				base = v;
			if (v != nullptr)
				std::free(v);
			const int pid = _getpid();
#else
			const char* v = std::getenv("TMPDIR");
			if (v != nullptr && v[0] != '\0')
				base = v;
			const int pid = 0;
#endif
			if (!base.empty() && base[base.size() - 1] != '\\' && base[base.size() - 1] != '/')
				base += "\\";
			return base + prefix + "_" + std::to_string(pid) + "_" + std::to_string(id);
		}

		inline bool FileExists(const std::string& path)
		{
			std::ifstream f(path.c_str(), std::ios::in | std::ios::binary);
			return f.is_open();
		}

		inline uint64_t FileSizeBytes(const std::string& path)
		{
			std::ifstream f(path.c_str(), std::ios::in | std::ios::binary | std::ios::ate);
			if (!f.is_open())
				return 0;
			const std::streamoff sz = f.tellg();
			return sz > 0 ? static_cast<uint64_t>(sz) : 0;
		}

		struct ScopedEnvVar
		{
			std::string name;
			bool hadOld = false;
			std::string oldVal;

			ScopedEnvVar(const char* n, const std::string& val) : name(n)
			{
#ifdef _MSC_VER
				char* v = nullptr;
				size_t len = 0;
				if (_dupenv_s(&v, &len, n) == 0 && v != nullptr)
				{
					hadOld = true;
					oldVal = v;
					std::free(v);
				}
				_putenv_s(n, val.c_str());
#else
				const char* v = std::getenv(n);
				if (v != nullptr)
				{
					hadOld = true;
					oldVal = v;
				}
				setenv(n, val.c_str(), 1);
#endif
			}
			~ScopedEnvVar()
			{
#ifdef _MSC_VER
				_putenv_s(name.c_str(), hadOld ? oldVal.c_str() : "");
#else
				if (hadOld)
					setenv(name.c_str(), oldVal.c_str(), 1);
				else
					unsetenv(name.c_str());
#endif
			}
		};

		struct ScopedTempFile
		{
			std::string path;
			explicit ScopedTempFile(const std::string& p) : path(p) { std::remove(path.c_str()); }
			~ScopedTempFile() { std::remove(path.c_str()); }
		};

		struct ScopedTempDir
		{
			std::string dir;
			std::vector<std::string> files;
			explicit ScopedTempDir(const std::string& d) : dir(d) {}
			void Track(const std::string& f) { files.push_back(f); }
			~ScopedTempDir()
			{
				for (size_t i = 0; i < files.size(); ++i)
					std::remove(files[i].c_str());
#ifdef _WIN32
				const std::string pattern = dir + "\\*";
				struct __finddata64_t fd;
				const intptr_t h = _findfirst64(pattern.c_str(), &fd);
				if (h != -1)
				{
					do
					{
						if ((fd.attrib & _A_SUBDIR) != 0)
							continue;
						const std::string nm(fd.name);
						if (nm != "." && nm != "..")
							std::remove((dir + "\\" + nm).c_str());
					} while (_findnext64(h, &fd) == 0);
					_findclose(h);
				}
				_rmdir(dir.c_str());
#else
				DIR* d = opendir(dir.c_str());
				if (d != nullptr)
				{
					struct dirent* ent = nullptr;
					while ((ent = readdir(d)) != nullptr)
					{
						const std::string nm(ent->d_name);
						if (nm != "." && nm != "..")
							std::remove((dir + "/" + nm).c_str());
					}
					closedir(d);
				}
				rmdir(dir.c_str());
#endif
			}
		};

		inline C::CandidateResult MakeCandidate(int n, double lineStat, double base)
		{
			C::CandidateResult cr;
			cr.nProposed = n;
			cr.n = n;
			cr.valid = true;
			cr.exactDone = true;
			cr.kernel = 0;
			cr.family = static_cast<int>(C::Family::Bilinear);
			cr.stat = lineStat;
			cr.lineCount = 32;
			cr.segCount = 16;
			cr.lineStat.assign(32, lineStat);
			cr.lineBase.assign(32, base);
			cr.lineRms.assign(32, 0.3);
			cr.segSum.assign(32 * 16, 1.0);
			cr.segRows.assign(32 * 16, C::kSegPx);
			cr.segStat.assign(32 * 16, lineStat);
			cr.segBase.assign(32 * 16, base);
			return cr;
		}

		inline SourceResolutionMonitor::Snapshot MakeUpscaleSnap(
			double declaredRatio, double confidence, unsigned long long moments, unsigned long long frames, bool black = false)
		{
			SourceResolutionMonitor::Snapshot s;
			s.reading = true;
			s.nativeWidth = 3840;
			s.nativeHeight = 2160;
			s.liveRatio = declaredRatio;
			s.declaredRatio = declaredRatio;
			s.frameRatio = declaredRatio;
			s.confidence = confidence;
			s.moments = moments;
			s.cuts = moments;
			s.frames = frames;
			s.momentSpan = 0.5;
			s.frameBlack = black;
			s.frameBlank = black;
			return s;
		}

		TEST_CLASS(SourceIdBatch3bV2Tests)
		{
		public:
			// H3: monotone non-increasing LLR across -0.60..+1.00 for all 4 classes + equal-sd linear case,
			// negative control showing raw parabolic LLR turns falsely positive on the positive tail,
			// and ChainEvidence positive-tail pinning counter check.
			TEST_METHOD(H3_MonotoneLogLikelihoodRatio_NeverRisesOnPositiveTail_AndHandlesEqualSd)
			{
				const C::NullTables t = C::NullTables::Placeholder();
				for (int c = 0; c < C::kNullClassCount; ++c)
				{
					const double xMin = t.StatAtMinimum(c);
					Assert::IsTrue(std::isfinite(xMin), L"StatAtMinimum must be finite");
					const double fMin = t.MonotoneLogLikelihoodRatio(c, xMin);
					Assert::IsTrue(std::isfinite(fMin) && fMin < 0.0, L"H3 minimum LLR must remain strictly negative");
					double prev = t.MonotoneLogLikelihoodRatio(c, -0.60);
					for (int i = 1; i <= 160; ++i)
					{
						const double stat = -0.60 + 0.01 * static_cast<double>(i);
						bool pinned = false;
						const double cur = t.MonotoneLogLikelihoodRatio(c, stat, &pinned);
						Assert::IsTrue(std::isfinite(cur), L"MonotoneLogLikelihoodRatio must remain finite");
						Assert::IsTrue(cur <= prev + 1e-12, L"H3 monotone LLR must never rise as stat increases");
						if (stat > xMin)
						{
							Assert::IsTrue(pinned, L"stat > xMin must set positive-tail pinned flag");
							Assert::AreEqual(fMin, cur, 1e-12, L"positive tail must stay pinned at f(xMin) < 0, never 0");
						}
						prev = cur;
					}
					// In-test negative control: raw parabolic LLR turns falsely positive on the positive tail.
					const double rawFarPos = t.LogLikelihoodRatio(c, 0.20);
					Assert::IsTrue(rawFarPos > 0.0, L"negative control: raw LLR turns falsely positive at stat = +0.20");
				}

				// Equal-sd linear case (s0 == s1 => denom == 0 <= 1e-12): must be finite, non-increasing, and negative on positive tail.
				C::NullTables eq = C::NullTables::Placeholder();
				for (int c = 0; c < C::kNullClassCount; ++c)
				{
					eq.nul[c].mean = -0.05;
					eq.nul[c].sd = 0.10;
					eq.alt[c].mean = -0.30;
					eq.alt[c].sd = 0.10;
				}
				const double eqMin = eq.StatAtMinimum(C::kClassGeneric);
				Assert::AreEqual(-0.05, eqMin, 1e-12, L"s0 == s1 StatAtMinimum must return finite nul.mean");
				double eqPrev = eq.MonotoneLogLikelihoodRatio(C::kClassGeneric, -0.60);
				for (int i = 1; i <= 160; ++i)
				{
					const double stat = -0.60 + 0.01 * static_cast<double>(i);
					const double cur = eq.MonotoneLogLikelihoodRatio(C::kClassGeneric, stat);
					Assert::IsTrue(std::isfinite(cur), L"equal-sd monotone LLR must be finite");
					Assert::IsTrue(cur <= eqPrev + 1e-12, L"equal-sd monotone LLR must never rise");
					if (stat >= eqMin)
						Assert::IsTrue(cur < 0.0, L"equal-sd monotone LLR must stay strictly negative on positive tail");
					eqPrev = cur;
				}

				// Non-finite input guard (NaN / +Inf): must pin safely at f(xMin) < 0 instead of propagating NaN.
				bool nanPinned = false;
				const double nanLlr = t.MonotoneLogLikelihoodRatio(C::kClassGeneric, std::numeric_limits<double>::quiet_NaN(), &nanPinned);
				Assert::IsTrue(nanPinned, L"NaN stat must pin at minimum");
				Assert::IsTrue(std::isfinite(nanLlr) && nanLlr < 0.0, L"NaN stat must return finite negative f(xMin)");

				// End-to-end ChainEvidence check: positive-tail candidate stat = +0.20 gets negative increment, bumps counter, and clears on Reset().
				C::ChainEvidence ev;
				C::VerifyResult vr;
				vr.candidates.push_back(MakeCandidate(1920, 0.20, 5.0));
				C::AxisObservation obs;
				obs.verify = &vr;
				obs.axisLen = 3840;
				obs.floorCodes = 0.29;
				obs.probeRan = true;
				obs.probeSeen = false;
				obs.shotId = 1;
				obs.timeUs = 0;
				obs.rasterW = 3840;
				obs.rasterH = 2160;
				C::EvidenceUpdate up;
				Assert::IsTrue(ev.Submit(0, obs, up));
				Assert::AreEqual(1, up.candidateCount);
				Assert::IsTrue(up.cand[0].informative);
				Assert::IsTrue(up.cand[0].increment < 0.0, L"ChainEvidence must yield negative increment on stat = +0.20");
				Assert::AreEqual(uint64_t(1), ev.PositiveTailPinnedCount(), L"positive-tail pin counter must increment");
				ev.Reset();
				Assert::AreEqual(uint64_t(0), ev.PositiveTailPinnedCount(), L"ChainEvidence::Reset() must clear positive-tail pin counter");
			}

			// SID-11: chain-alone sub-harmonic roll-off disambiguation (unit + real ChainEstimator wiring + negative control).
			TEST_METHOD(Sid11_ChainAloneHarmonicCheck_KeepsHalfOverQuarterHarmonic)
			{
				Assert::IsFalse(C::Gates::kJointLatchE1cPassed, L"kJointLatchE1cPassed must remain false");
				Assert::IsTrue(C::IsSubHarmonicRatio(540, 1080));
				Assert::IsTrue(C::IsSubHarmonicRatio(360, 1080));
				Assert::IsTrue(C::IsSubHarmonicRatio(720, 1080));
				Assert::IsFalse(C::IsSubHarmonicRatio(864, 1080), L"4/5 is not a sub-harmonic target");

				uint32_t reasons = 0u;
				// True 1/2 upscale (1080 on 2160) with a strong 1/4 harmonic dip (540 on 2160): HF energy remains between f_N(1/4) and f_N(1/2).
				const int picked = C::DisambiguateSubHarmonicRollOff(540, 1080, 0.45, 0.10, reasons);
				Assert::AreEqual(1080, picked, L"1/2 upscale must win over 1/4 harmonic dip when HF energy remains");
				Assert::IsTrue((reasons & C::kReasonHarmonicDisambiguated) != 0u, L"reason bit must record disambiguation");

				// Negative control: genuine 1/4 upscale whose energy strictly rolls off below f_N(1/4).
				uint32_t reasonsLow = 0u;
				const int pickedLow = C::DisambiguateSubHarmonicRollOff(540, 1080, 0.03, 0.10, reasonsLow);
				Assert::AreEqual(540, pickedLow, L"true 1/4 upscale with strict roll-off must keep 540");
				Assert::AreEqual(0u, reasonsLow & C::kReasonHarmonicDisambiguated, L"no disambiguation bit when roll-off confirms nLo");

				// Real ChainEstimator chain-alone integration check (jointLatch OFF, kJointLatchE1cPassed == false):
				// On 3840x2160 with convention-driven proposals, 3 bilinear 1/4 (960x540) frames in Shot 1 saturate both
				// 960/540 and its 2x super-grid 1920/1080 at the exact same shot cap (+7.43 nats), so ChainEvidence::Own's
				// smaller-n tie-breaker makes 1/4 lead 1/2:
				//   (1) Negative control on frame 3 (genuine 1/4): HF band rolls off (< 0.10), so 960x540 stays and bit is 0.
				//   (2) Trigger on frame 4 (same shot, broadband 1/2 Lanczos3 1920x1080): 960/540 STILL leads 1920/1080 in
				//       evidence (shotSum >= +12 capped to +7.43 == 1920's +7.43), while HF band energy in
				//       [1.05*f_N(1/4), 0.90*f_N(1/2)] exceeds kHarmonicRollOffThreshold -> Process() genuinely fires
				//       DisambiguateSubHarmonicRollOff, picks 1920x1080, and sets kReasonHarmonicDisambiguated on both axes.
				{
					constexpr int kLanczos3 = 5;
					C::EstimatorSettings es;
					es.evidence.minShotDwellSec = 0.0;
					es.conventionDrivenProposals = true;
					ChainFx::ManualClock clock;
					C::ChainEstimator est(es, clock.Fn());
					est.SetSynchronous(true);
					est.SetMode(C::EstimatorMode::Shadow);

					for (int i = 0; i < 3; ++i)
					{
						clock.Set(static_cast<double>(i) * 1000.0);
						const C::LineSnapshot snap14 = SidSynth::MakeSynthSnapshot(
							SidSynth::kUhdW, SidSynth::kUhdH, 960, 540, SidSynth::kBilinear, 1,
							static_cast<uint64_t>(i + 1), static_cast<int64_t>(i) * 1000000, 101ull, i == 0);
						Assert::IsTrue(est.SubmitLines(snap14));
					}
					G::Record recQuarter;
					Assert::IsTrue(est.Held().ReadLatest(0, recQuarter));
					Assert::IsTrue(std::abs(recQuarter.measured[0].n - 960) <= 2, L"negative control: genuine 1/4 H must keep 960");
					Assert::IsTrue(std::abs(recQuarter.measured[1].n - 540) <= 2, L"negative control: genuine 1/4 V must keep 540");
					Assert::AreEqual(0u, recQuarter.measured[0].reasonBits & C::kReasonHarmonicDisambiguated,
						L"negative control: genuine 1/4 H must keep kReasonHarmonicDisambiguated == 0");
					Assert::AreEqual(0u, recQuarter.measured[1].reasonBits & C::kReasonHarmonicDisambiguated,
						L"negative control: genuine 1/4 V must keep kReasonHarmonicDisambiguated == 0");

					clock.Set(3000.0);
					const C::LineSnapshot snapHalf = SidSynth::MakeSynthSnapshot(
						SidSynth::kUhdW, SidSynth::kUhdH, 1920, 1080, kLanczos3, 1,
						4u, 3000000, 202ull, false);
					Assert::IsTrue(est.SubmitLines(snapHalf));
					G::Record recHalf;
					Assert::IsTrue(est.Held().ReadLatest(0, recHalf));
					Assert::IsTrue(std::abs(recHalf.measured[0].n - 1920) <= 2,
						L"SID-11 integration: chain-alone must disambiguate 960 -> 1920 when HF energy remains");
					Assert::IsTrue(std::abs(recHalf.measured[1].n - 1080) <= 2,
						L"SID-11 integration: chain-alone must disambiguate 540 -> 1080 when HF energy remains");
					Assert::IsTrue((recHalf.measured[0].reasonBits & C::kReasonHarmonicDisambiguated) != 0u,
						L"SID-11 integration: H must set kReasonHarmonicDisambiguated");
					Assert::IsTrue((recHalf.measured[1].reasonBits & C::kReasonHarmonicDisambiguated) != 0u,
						L"SID-11 integration: V must set kReasonHarmonicDisambiguated");
					est.Stop();
				}
			}

			// SID-20: unreadable look-ahead (!informative) must NEVER count as agreement, while confirmed black frames
			// and cuts with readable agreeing look-ahead still commit immediately (nextFadeSeconds == 0.0).
			TEST_METHOD(Sid20_Monitor_RejectsUnreadableLookAhead_CommitsBlackAndAgreeingCutImmediately)
			{
				// 1. Protection case: unreadable look-ahead (informative == false) must be rejected even if ratio matches wanted.
				{
					SourceResolutionMonitor::Monitor m;
					m.InjectResultForTest(MakeUpscaleSnap(0.5, 0.95, 3, 10), 10);
					std::string why;
					double fx = 1.0, fy = 1.0;
					m.AutoFactors(3840, 2160, 0.8, why, fx, fy, 1.0, 10);
					Assert::AreEqual(1.0, fx, 1e-12, L"arm frame waits for cut/black");
					Assert::AreEqual(1.0, fy, 1e-12);

					SourceResolutionMonitor::Monitor::AheadState unread;
					unread.eventSequence = 11;
					unread.targetSequence = 12;
					unread.ready = true;
					unread.informative = false;
					unread.ratio = 0.5;
					m.SetAheadForTest(unread, 12);

					m.AutoFactors(3840, 2160, 0.8, why, fx, fy, 1.5, 11);
					Assert::AreEqual(1.0, fx, 1e-12, L"SID-20: unreadable look-ahead must NOT commit re-base");
					Assert::AreEqual(1.0, fy, 1e-12);
					Assert::AreEqual(1ull, m.Ahead().cancelled, L"unreadable look-ahead must count as cancelled");
					Assert::AreEqual(0ull, m.Ahead().verified, L"unreadable look-ahead must not count as verified");
				}

				// 2. Positive control: readable agreeing look-ahead commits immediately with zero fade (nextFadeSeconds == 0.0).
				{
					SourceResolutionMonitor::Monitor m;
					m.InjectResultForTest(MakeUpscaleSnap(0.5, 0.95, 3, 10), 10);
					std::string why;
					double fx = 1.0, fy = 1.0;
					m.AutoFactors(3840, 2160, 0.8, why, fx, fy, 1.0, 10);

					SourceResolutionMonitor::Monitor::AheadState agree;
					agree.eventSequence = 11;
					agree.targetSequence = 12;
					agree.ready = true;
					agree.informative = true;
					agree.ratio = 0.5;
					m.SetAheadForTest(agree, 12);

					m.AutoFactors(3840, 2160, 0.8, why, fx, fy, 1.5, 11);
					Assert::AreEqual(0.5, fx, 1e-12, L"readable agreeing cut must commit immediately");
					Assert::AreEqual(0.5, fy, 1e-12);
					Assert::AreEqual(0.0, m.AutoTransition(1.5).duration, 1e-12, L"agreeing cut must hard-switch (nextFadeSeconds == 0.0)");
					Assert::AreEqual(1ull, m.Ahead().verified);
				}

				// 3. Positive control: confirmed real black frame commits immediately with zero fade (nextFadeSeconds == 0.0).
				{
					SourceResolutionMonitor::Monitor m;
					m.InjectResultForTest(MakeUpscaleSnap(0.5, 0.95, 3, 10, false), 10);
					std::string why;
					double fx = 1.0, fy = 1.0;
					m.AutoFactors(3840, 2160, 0.8, why, fx, fy, 1.0, 10);
					Assert::AreEqual(1.0, fx, 1e-12);

					m.InjectResultForTest(MakeUpscaleSnap(0.5, 0.95, 3, 11, true), 11);
					m.AutoFactors(3840, 2160, 0.8, why, fx, fy, 1.5, 11);
					Assert::AreEqual(0.5, fx, 1e-12, L"confirmed black frame must commit immediately");
					Assert::AreEqual(0.5, fy, 1e-12);
					Assert::AreEqual(0.0, m.AutoTransition(1.5).duration, 1e-12, L"confirmed black frame must hard-switch (nextFadeSeconds == 0.0)");
				}
			}

			// SID-32: honest chroma origin label without altering the W1 golden "; SID safety rules: off" LatchClause,
			// verified through the real ChainDetailText / ChainEstimator::DetailText and SourceResolutionMonitor
			// ChainStatusCached / Describe production caller seams.
			TEST_METHOD(Sid32_ChromaOriginStatusText_HonestPendingAndPreservesW1LatchClause)
			{
				const std::string expectedOrigin = "chroma origin: uncalibrated table pending";
				Assert::AreEqual(
					expectedOrigin,
					C::StatusDetail::ChromaOriginStatusText());

				C::ChainStatusInput offIn;
				offIn.safetyRules = false;
				offIn.jointLatch = false;
				Assert::AreEqual(
					std::string("; SID safety rules: off"),
					C::StatusDetail::LatchClause(offIn),
					L"W1 golden LatchClause must stay byte-identical when safety rules and joint latch are off");

				// 1. ChainDetailText negative control (not running returns early without chroma origin line)
				//    and positive caller check (running with safetyRules=false, jointLatch=false).
				offIn.running = false;
				Assert::IsTrue(C::ChainDetailText(offIn).find(expectedOrigin) == std::string::npos,
					L"SID-32 negative control: stopped ChainDetailText returns early without chroma origin line");
				offIn.running = true;
				offIn.tapAttached = true;
				offIn.haveRecord = true;
				const std::string detailRunning = C::ChainDetailText(offIn);
				Assert::IsTrue(detailRunning.find(expectedOrigin) != std::string::npos,
					L"SID-32: ChainDetailText must emit honest chroma origin pending line");
				Assert::IsTrue(C::ChainStatusLine(offIn).find("; SID safety rules: off") != std::string::npos,
					L"SID-32: W1 LatchClause remains intact in ChainStatusLine when safety rules and joint latch are off");
				Assert::IsTrue(detailRunning.find("; SID safety rules: off") != std::string::npos,
					L"SID-32: W1 LatchClause remains intact inside ChainDetailText when safety rules and joint latch are off");

				// 2. Real ChainEstimator::DetailText() caller seam.
				{
					ChainFx::ManualClock clock;
					C::ChainEstimator est(C::EstimatorSettings(), clock.Fn());
					est.SetSynchronous(true);
					est.SetSafetyRules(false);
					est.SetMode(C::EstimatorMode::Shadow);
					const std::string estDetail = est.DetailText();
					Assert::IsTrue(estDetail.find(expectedOrigin) != std::string::npos,
						L"SID-32: ChainEstimator::DetailText() must surface honest chroma origin pending status");
					est.Stop();
				}

				// 3. Real SourceResolutionMonitor::Read() (ChainStatusCached) + Describe() + ChainDetailText() seams.
				{
					SourceResolutionMonitor::Monitor m;
					// Negative control: chain disabled -> no chainNote / no chroma origin in Describe().
					const SourceResolutionMonitor::Snapshot snapOff = m.Read();
					Assert::IsTrue(snapOff.chainNote.empty(),
						L"SID-32 negative control: chainNote must be empty while chain estimator is disabled");
					Assert::IsTrue(SourceResolutionMonitor::Describe(snapOff, 1.0, false).find("chroma origin:") == std::string::npos,
						L"SID-32 negative control: Describe() must omit chroma origin while chain estimator is disabled");

					m.SetSourceIdMode(SourceResolutionMonitor::Monitor::SourceIdMode::Shadow);
					m.SetChainEnabled(true);
					const SourceResolutionMonitor::Snapshot snapOn = m.Read();
					Assert::IsTrue(snapOn.chainNote.find(" | " + expectedOrigin) != std::string::npos,
						L"SID-32: Monitor::ChainStatusCached() via Read().chainNote must include honest chroma origin status");
					const std::string described = SourceResolutionMonitor::Describe(snapOn, 1.0, false);
					Assert::IsTrue(described.find(expectedOrigin) != std::string::npos,
						L"SID-32: SourceResolutionMonitor::Describe() must include honest chroma origin status");
					Assert::IsTrue(m.ChainDetailText().find(expectedOrigin) != std::string::npos,
						L"SID-32: Monitor::ChainDetailText() must include honest chroma origin status");
					m.SetChainEnabled(false);
				}
			}

			// SID-44: default-off zero writes, UNC & traversal rejection, real disk writes, rolling cap + real disk eviction.
			TEST_METHOD(Sid44_SuspiciousClipSaver_DefaultOff_LocalOnly_RealDiskWriteAndEviction)
			{
				// Verify default settings match contract (enabled = false, 256 MB total / 16 MB per bundle).
				const D::SuspiciousClipSettings defaults;
				Assert::IsFalse(defaults.enabled, L"source_id_save_suspicious_clips must default to false");
				Assert::AreEqual(256ULL * 1024ULL * 1024ULL, defaults.totalCapBytes);
				Assert::AreEqual(16ULL * 1024ULL * 1024ULL, defaults.maxBundleBytes);

				// Default OFF: zero writes and zero directory creation even when localDir is set.
				const std::string offDir = UniqueTempBase("vpv_sid44_off");
				ScopedTempDir offGuard(offDir);
				D::SuspiciousClipSettings offCfg;
				offCfg.localDir = offDir;
				D::SuspiciousClipSaver offSaver(offCfg);
				Assert::IsFalse(offSaver.Enabled());
				Assert::IsFalse(offSaver.SaveBundle("b0.bin", "spike", 1024));
				Assert::AreEqual(uint64_t(0), offSaver.SavedCount());
				Assert::IsFalse(FileExists(offDir + "\\b0.bin"), L"default-off saver must write zero files");

				// Network UNC / slash-slash / mixed-slash paths rejected (local-only guarantee) with visible LastError.
				const char* uncPaths[4] = {
					"\\\\server\\share\\sid",
					"//server/share/sid",
					"\\/server/share/sid",
					"/\\server\\share\\sid"
				};
				for (int i = 0; i < 4; ++i)
				{
					D::SuspiciousClipSettings uncCfg;
					uncCfg.enabled = true;
					uncCfg.localDir = uncPaths[i];
					D::SuspiciousClipSaver uncSaver(uncCfg);
					Assert::IsFalse(uncSaver.SaveBundle("b1.bin", "spike", 1024), L"UNC / mixed-slash network path must be rejected");
					Assert::AreEqual(uint64_t(0), uncSaver.SavedCount());
					Assert::IsFalse(uncSaver.LastError().empty(), L"rejected network path must populate LastError");
				}

				// Enabled with empty localDir, zero bytes, and oversize bundles must populate LastError visibly.
				{
					D::SuspiciousClipSettings emptyCfg;
					emptyCfg.enabled = true;
					D::SuspiciousClipSaver emptySaver(emptyCfg);
					Assert::IsFalse(emptySaver.SaveBundle("b.bin", "empty_dir", 1024));
					Assert::IsFalse(emptySaver.LastError().empty(), L"empty localDir rejection must set LastError");
				}

				// Enabled with real local temp directory: writes real files, logs path + reason, enforces rolling cap & deletes evicted files.
				const std::string tmpDir = UniqueTempBase("vpv_sid44_on");
				ScopedTempDir dirGuard(tmpDir);
				std::vector<std::string> logs;
				D::SuspiciousClipSettings capCfg;
				capCfg.enabled = true;
				capCfg.localDir = tmpDir;
				capCfg.totalCapBytes = 32ULL * 1024ULL;
				capCfg.maxBundleBytes = 16ULL * 1024ULL;
				capCfg.logSink = [&logs](const std::string& line) { logs.push_back(line); };
				D::SuspiciousClipSaver saver(capCfg);

				// Path traversal, zero-byte, and oversize bundles rejected with zero files written and visible LastError.
				Assert::IsFalse(saver.SaveBundle("..\\escape.bin", "bad_name", 1024), L"path traversal filename must be rejected");
				Assert::IsFalse(saver.LastError().empty());
				Assert::IsFalse(saver.SaveBundle("zero.bin", "empty", 0), L"zero-byte bundle must be rejected");
				Assert::IsFalse(saver.LastError().empty());
				Assert::IsFalse(saver.SaveBundle("too_big.bin", "oversize", 20ULL * 1024ULL), L"oversize bundle must be rejected");
				Assert::IsFalse(saver.LastError().empty());
				Assert::IsFalse(FileExists(tmpDir + "\\too_big.bin"));

				std::vector<char> payload1(16ULL * 1024ULL, 'A');
				std::vector<char> payload2(16ULL * 1024ULL, 'B');
				std::vector<char> payload3(16ULL * 1024ULL, 'C');
				std::vector<char> payload4(16ULL * 1024ULL, 'D');
				std::string p1, p2, p3, p4;
				Assert::IsTrue(saver.SaveBundle("sid_c1.txt", "wrong_lock", payload1.data(), payload1.size(), &p1));
				dirGuard.Track(p1);
				Assert::IsTrue(FileExists(p1), L"sid_c1.txt must actually be written to disk");
				Assert::AreEqual(uint64_t(payload1.size()), FileSizeBytes(p1), L"sid_c1.txt size on disk must match payload");
				Assert::AreEqual(size_t(1), logs.size());
				Assert::IsTrue(logs[0].find("sid_c1.txt") != std::string::npos && logs[0].find("wrong_lock") != std::string::npos,
					L"log entry must include saved filename and reason");
				Assert::IsTrue(logs[0].find(tmpDir) == std::string::npos,
					L"log entry must NOT leak localDir / user path");

				Assert::IsTrue(saver.SaveBundle("sid_c2.txt", "harmonic_conflict", payload2.data(), payload2.size(), &p2));
				dirGuard.Track(p2);
				Assert::IsTrue(FileExists(p2), L"sid_c2.txt must exist on disk");
				Assert::AreEqual(uint64_t(0), saver.EvictedCount());

				// Saving sid_c3.txt exceeds 32 KB rolling cap -> sid_c1.txt must be evicted AND deleted from disk.
				Assert::IsTrue(saver.SaveBundle("sid_c3.txt", "abr_mismatch", payload3.data(), payload3.size(), &p3));
				dirGuard.Track(p3);
				Assert::AreEqual(uint64_t(1), saver.EvictedCount(), L"oldest bundle must be evicted when cap exceeded");
				Assert::IsTrue(saver.TotalBytes() <= capCfg.totalCapBytes);
				Assert::IsFalse(FileExists(p1), L"evicted oldest bundle sid_c1.txt must be deleted from disk");
				Assert::IsTrue(FileExists(p2), L"sid_c2.txt must remain on disk");
				Assert::IsTrue(FileExists(p3), L"sid_c3.txt must exist on disk");
				Assert::AreEqual(uint64_t(payload3.size()), FileSizeBytes(p3));

				// Cross-restart rolling cap: a fresh SuspiciousClipSaver opening the populated directory must seed
				// existing sid_*.txt files (sid_c2.txt + sid_c3.txt = 32 KB) and evict oldest pre-existing sid_c2.txt on saving sid_c4.txt.
				D::SuspiciousClipSaver restartedSaver(capCfg);
				Assert::AreEqual(32ULL * 1024ULL, restartedSaver.TotalBytes(),
					L"restarted saver must seed existing sid_*.txt bundle bytes from localDir");
				Assert::IsTrue(restartedSaver.SaveBundle("sid_c4.txt", "post_restart", payload4.data(), payload4.size(), &p4));
				dirGuard.Track(p4);
				Assert::AreEqual(uint64_t(1), restartedSaver.EvictedCount(),
					L"cross-restart save must evict oldest pre-existing bundle from disk");
				Assert::IsTrue(restartedSaver.TotalBytes() <= capCfg.totalCapBytes);
				Assert::IsFalse(FileExists(p2), L"pre-existing oldest bundle sid_c2.txt must be deleted across restart");
				Assert::IsTrue(FileExists(p3), L"sid_c3.txt must remain on disk after restart eviction");
				Assert::IsTrue(FileExists(p4), L"sid_c4.txt must exist on disk after restart");
				Assert::AreEqual(uint64_t(payload4.size()), FileSizeBytes(p4));
			}

			// Should-Fix Clip Saver hardening guarantees:
			//   1. Hard maxFiles cap (even far below byte cap)
			//   2. Only touches its own sid_*.txt files (unrelated user files NEVER counted or deleted)
			//   3. Rejects non-sid_*.txt filenames visibly
			//   4. Logs and errors never leak localDir / Windows user path
			//   5. Render-thread SetSaveSuspiciousClips fast path does zero disk I/O / seeding
			TEST_METHOD(Sid44_SuspiciousClipSaver_HardeningGuarantees)
			{
				const std::string tmpDir = UniqueTempBase("vpv_sid44_harden");
				ScopedTempDir dirGuard(tmpDir);
#ifdef _WIN32
				_mkdir(tmpDir.c_str());
#else
				mkdir(tmpDir.c_str(), 0755);
#endif
				// Place unrelated user files in the same directory; they must NEVER be seeded or evicted.
				const std::string keepTxt = tmpDir + "\\keep_user_file.txt";
				const std::string keepBin = tmpDir + "\\family_notes.bin";
				{
					std::ofstream f1(keepTxt.c_str(), std::ios::binary);
					f1 << "do not delete me";
					std::ofstream f2(keepBin.c_str(), std::ios::binary);
					f2 << "also keep me";
				}
				dirGuard.Track(keepTxt);
				dirGuard.Track(keepBin);

				std::vector<std::string> logs;
				D::SuspiciousClipSettings cfg;
				cfg.enabled = true;
				cfg.localDir = tmpDir;
				cfg.totalCapBytes = 1024ULL * 1024ULL; // large byte cap so maxFiles triggers first
				cfg.maxBundleBytes = 4096ULL;
				cfg.maxFiles = 2u;
				cfg.logSink = [&logs](const std::string& line) { logs.push_back(line); };
				D::SuspiciousClipSaver saver(cfg);

				Assert::AreEqual(size_t(0), saver.TrackedFileCount(),
					L"unrelated files must NOT be counted in TrackedFileCount()");
				Assert::AreEqual(uint64_t(0), saver.TotalBytes(),
					L"unrelated files must NOT be counted in TotalBytes()");

				// Non-sid_*.txt writes are rejected visibly without leaking tmpDir.
				Assert::IsFalse(saver.SaveBundle("other.bin", "bad_ext", 64));
				Assert::IsFalse(saver.LastError().empty());
				Assert::IsTrue(saver.LastError().find(tmpDir) == std::string::npos,
					L"LastError() must NOT leak localDir path");

				// Write 3 small sid_*.txt files under maxFiles = 2 -> oldest evicted, unrelated files untouched.
				std::string p1, p2, p3;
				Assert::IsTrue(saver.SaveBundle("sid_1001_1.txt", "coding_unavailable", 64, &p1));
				dirGuard.Track(p1);
				Assert::IsTrue(saver.SaveBundle("sid_1001_2.txt", "abr_step", 64, &p2));
				dirGuard.Track(p2);
				Assert::IsTrue(saver.SaveBundle("sid_1001_3.txt", "forensic_low_rung_abstain", 64, &p3));
				dirGuard.Track(p3);

				Assert::AreEqual(size_t(2), saver.TrackedFileCount(), L"hard maxFiles=2 limit must be enforced");
				Assert::AreEqual(uint64_t(1), saver.EvictedCount(), L"oldest sid_*.txt must be evicted when maxFiles exceeded");
				Assert::IsFalse(FileExists(p1), L"oldest sid_*.txt must be removed");
				Assert::IsTrue(FileExists(p2) && FileExists(p3), L"newest 2 sid_*.txt must remain");
				Assert::IsTrue(FileExists(keepTxt) && FileExists(keepBin),
					L"unrelated user files must NEVER be deleted during eviction");

				// Log lines contain basename only, never tmpDir.
				Assert::AreEqual(size_t(3), logs.size());
				for (const std::string& line : logs)
				{
					Assert::IsTrue(line.find(tmpDir) == std::string::npos,
						L"log line must NEVER leak full directory / user path");
				}
				Assert::IsTrue(logs[0].find("sid_1001_1.txt") != std::string::npos);

				// Render-thread SetSaveSuspiciousClips never creates directory or writes files synchronously.
				const std::string lazyDir = UniqueTempBase("vpv_sid44_nodisk");
				SourceResolutionMonitor::Monitor mon;
				mon.SetSaveSuspiciousClips(true, lazyDir);
				mon.SetSaveSuspiciousClips(false);
				Assert::IsFalse(FileExists(lazyDir + "\\sid_1.txt"));
			}

			// L1: preserve an earlier pending acquiring/immediate re-test due time when nativeHeld/dwell is active,
			// with negative control verifying normal non-held scheduling still updates nextDueMs to plannedDue.
			TEST_METHOD(L1_ChainEstimator_PreservesEarlierNextDueMsWhenNativeHeld)
			{
				// Protection case: nativeHeld active during Process() with an earlier due time in (t0, plannedDue).
				{
					ChainFx::ManualClock clock;
					clock.Set(10000.0);
					C::ChainEstimator est(C::EstimatorSettings(), clock.Fn());
					est.SetSynchronous(true);
					est.SetEvaluationObserver([&est](const C::EvaluationDetail&) {
						est.NoteNativeHeld(1u);
						est.ForceNextDueForTest(10250.0);
					});
					est.SetMode(C::EstimatorMode::Shadow);
					const C::LineSnapshot snap = SidSynth::MakeSynthSnapshot(
						1920, 1080, 960, 540, SidSynth::kBilinear, 1, 1, 0, 301ull, true);
					Assert::IsTrue(est.SubmitLines(snap));
					clock.Set(10300.0);
					Assert::IsTrue(est.Wants(), L"L1: earlier nextDueMs (10250 ms) must be preserved when nativeHeld is active");
					est.Stop();
				}

				// Negative control: without nativeHeld or dwell, plannedDue (11000 ms) replaces 10250 ms.
				{
					ChainFx::ManualClock clock;
					clock.Set(10000.0);
					C::ChainEstimator est(C::EstimatorSettings(), clock.Fn());
					est.SetSynchronous(true);
					est.SetEvaluationObserver([&est](const C::EvaluationDetail&) {
						est.ForceNextDueForTest(10250.0);
					});
					est.SetMode(C::EstimatorMode::Shadow);
					const C::LineSnapshot snap = SidSynth::MakeSynthSnapshot(
						1920, 1080, 960, 540, SidSynth::kBilinear, 1, 1, 0, 302ull, true);
					Assert::IsTrue(est.SubmitLines(snap));
					clock.Set(10300.0);
					Assert::IsFalse(est.Wants(), L"negative control: without nativeHeld/dwell, plannedDue (11000 ms) applies");
					clock.Set(11000.0);
					Assert::IsTrue(est.Wants());
					est.Stop();
				}
			}

			// L2: DumpR4 CSV header & rows include rasterW,rasterH while EvalsHeaderV4() stays 77 columns untouched.
			TEST_METHOD(L2_DumpR4_IncludesRasterWH_WhileEvalsHeaderV4Stays77Columns)
			{
				const std::string evalsHdr = D::EvalsHeaderV4();
				size_t cols = 1;
				for (size_t i = 0; i < evalsHdr.size(); ++i)
					if (evalsHdr[i] == ',')
						++cols;
				Assert::AreEqual(size_t(77), cols, L"EvalsHeaderV4() must remain strictly 77 columns");

				const std::string csvPath = UniqueTempBase("vpv_r4_dump") + ".csv";
				ScopedTempFile fileGuard(csvPath);
				ScopedEnvVar envGuard("VP_SID_R4_DUMP_PATH", csvPath);

				ChainFx::ManualClock clock;
				C::ChainEstimator est(C::EstimatorSettings(), clock.Fn());
				est.SetSynchronous(true);
				est.SetMode(C::EstimatorMode::Shadow);
				const C::LineSnapshot snap = SidSynth::MakeSynthSnapshot(
					1920, 1080, 960, 540, SidSynth::kBilinear, 1, 1, 1000000, 401ull, true);
				Assert::IsTrue(est.SubmitLines(snap));
				est.Stop();

				std::ifstream in(csvPath.c_str());
				Assert::IsTrue(in.is_open(), L"R4 dump CSV must be created when VP_SID_R4_DUMP_PATH is set");
				std::string header;
				Assert::IsTrue(static_cast<bool>(std::getline(in, header)));
				Assert::AreEqual(
					std::string("seq,timeUs,rasterW,rasterH,axis,N,n,valid,stat,kernel,lines"),
					header,
					L"L2: DumpR4 header must include rasterW,rasterH");
				std::string row;
				Assert::IsTrue(static_cast<bool>(std::getline(in, row)), L"DumpR4 must emit at least one data row");
				Assert::IsTrue(row.find("1,1000000,1920,1080,") == 0, L"L2: DumpR4 data row must include rasterW=1920,rasterH=1080");
			}

			// L3: Worker Run() catches uncaught exceptions, counts workerExceptions, posts visible notice, and survives.
			TEST_METHOD(L3_WorkerRun_CatchesUncaughtException_CountsAndNoticesAndSurvives)
			{
				ChainFx::ManualClock clock;
				C::ChainEstimator est(C::EstimatorSettings(), clock.Fn());
				est.SetSynchronous(false);
				std::atomic<int> observerCalls{ 0 };
				est.SetEvaluationObserver([&observerCalls](const C::EvaluationDetail&) {
					const int n = observerCalls.fetch_add(1, std::memory_order_acq_rel) + 1;
					if (n == 1)
						throw std::runtime_error("l3_injected_boom");
				});
				est.SetMode(C::EstimatorMode::Shadow);
				Assert::IsTrue(est.WaitIdle(5000));

				const C::LineSnapshot snap1 = SidSynth::MakeSynthSnapshot(
					1920, 1080, 960, 540, SidSynth::kBilinear, 1, 1, 0, 501ull, true);
				Assert::IsTrue(est.SubmitLines(snap1));
				Assert::IsTrue(est.WaitIdle(5000));

				// Submit a second snapshot on the same async worker: completing it proves the worker survived AND
				// establishes happens-before after the catch block of snap1 on the worker thread.
				clock.Set(2000.0);
				const C::LineSnapshot snap2 = SidSynth::MakeSynthSnapshot(
					1920, 1080, 960, 540, SidSynth::kBilinear, 1, 2, 2000000, 502ull, false);
				Assert::IsTrue(est.SubmitLines(snap2));
				Assert::IsTrue(est.WaitIdle(5000));

				Assert::AreEqual(2, observerCalls.load(std::memory_order_acquire), L"worker must survive and process subsequent snapshot");
				const C::EstimatorCounters c = est.GetCounters();
				Assert::AreEqual(uint64_t(1), c.workerExceptions, L"L3: workerExceptions must count the caught exception");
				Assert::AreEqual(uint64_t(1), c.evaluations, L"second snapshot must complete normally");

				bool foundNotice = false;
				std::string notice;
				while (est.TakeNotice(notice))
				{
					if (notice.find("l3_injected_boom") != std::string::npos)
						foundNotice = true;
				}
				Assert::IsTrue(foundNotice, L"L3: worker exception must post a visible notice");
				Assert::IsTrue(est.StatusLine().find("worker exceptions: 1") != std::string::npos,
					L"L3: StatusLine must surface worker exception count");
				est.Stop();
			}

			// L7: DoReset() clears shot-start state so a blank/fade immediately after a discontinuity starts a new shot.
			TEST_METHOD(L7_DoReset_ClearsShotStartState_AllowsPostDiscontinuityFadeShot)
			{
				ChainFx::ManualClock clock;
				C::ChainEstimator est(C::EstimatorSettings(), clock.Fn());
				est.SetSynchronous(true);
				est.SetSafetyRules(true);
				est.SetMode(C::EstimatorMode::Shadow);

				// Eval 1 at t = 10 s with a cut anchors shotStartUs = 10 s.
				clock.Set(10000.0);
				C::LineSnapshot s1 = SidSynth::MakeSynthSnapshot(
					1920, 1080, 960, 540, SidSynth::kBilinear, 1, 1, 10000000, 601ull, true);
				Assert::IsTrue(est.SubmitLines(s1));
				Assert::AreEqual(uint64_t(0), est.GetCounters().fadeShots);

				// Negative control (same era, no discontinuity): a blank 0.5 s later (< 3.0 s minShotDwellSec) is suppressed.
				clock.Set(10500.0);
				C::LineSnapshot s2 = SidSynth::MakeSynthSnapshot(
					1920, 1080, 960, 540, SidSynth::kBilinear, 1, 2, 10500000, 602ull, false);
				s2.flags = C::kEvBlank;
				Assert::IsTrue(est.SubmitLines(s2));
				Assert::AreEqual(uint64_t(0), est.GetCounters().fadeShots,
					L"negative control: blank within minShotDwellSec of current shot must be rate-limited");

				// Discontinuity -> DoReset() must clear haveShotStart / shotStartUs / shotStartedNow.
				est.NoteDiscontinuity("l7_test_reset");

				// New era at t = 10.5 s with a blank must now start a fadeShot cleanly instead of being suppressed by stale shotStartUs.
				clock.Set(11000.0);
				C::LineSnapshot s3 = SidSynth::MakeSynthSnapshot(
					1920, 1080, 960, 540, SidSynth::kBilinear, 1, 3, 10500000, 603ull, false);
				s3.flags = C::kEvBlank;
				Assert::IsTrue(est.SubmitLines(s3));
				Assert::AreEqual(uint64_t(1), est.GetCounters().fadeShots,
					L"L7: DoReset() must clear shot-start state so post-discontinuity blank/fade starts a shot");
				est.Stop();
			}

			TEST_METHOD(AbrStepDetector_SteadyPictureProducesZeroEvents)
			{
				SourceIdentity::AbrStepDetector det;
				int events = 0;
				for (int i = 0; i < 40; ++i)
				{
					SourceIdentity::QualitySample s;
					s.seq = static_cast<uint64_t>(i + 1);
					s.timeUs = static_cast<int64_t>(i) * 250000;
					s.quality = 0.85;
					s.deliveredRatio = 1.0;
					s.apl = 0.45;
					SourceIdentity::AbrEvent ev;
					if (det.Push(s, ev))
						++events;
				}
				Assert::AreEqual(0, events, L"steady picture must never fire an ABR step event");

				// Positive control on the exact same detector & sample cadence: a real ABR drop step
				// (quality 0.85 -> 0.45, deliveredRatio 1.0 -> 0.50 at seq 21, t = 5.0 s) must fire once.
				SourceIdentity::AbrStepDetector stepDet;
				int stepEvents = 0;
				SourceIdentity::AbrEvent lastEv;
				for (int i = 0; i < 40; ++i)
				{
					const bool afterStep = (i >= 20);
					SourceIdentity::QualitySample s;
					s.seq = static_cast<uint64_t>(i + 1);
					s.timeUs = static_cast<int64_t>(i) * 250000;
					s.quality = afterStep ? 0.45 : 0.85;
					s.deliveredRatio = afterStep ? 0.50 : 1.0;
					s.apl = 0.45;
					SourceIdentity::AbrEvent ev;
					if (stepDet.Push(s, ev))
					{
						lastEv = ev;
						++stepEvents;
					}
				}
				Assert::AreEqual(1, stepEvents, L"positive control: real ABR drop step must fire exactly one event");
				Assert::IsTrue(lastEv.direction == SourceIdentity::AbrDirection::Drop,
					L"positive control: ABR event direction must be Drop");
				Assert::AreEqual(uint64_t(21), lastEv.seq,
					L"positive control: ABR event must localize boundary sample seq 21");
				Assert::AreEqual(int64_t(5000000), lastEv.timeUs,
					L"positive control: ABR event must localize boundary timestamp 5.0 s");
				Assert::AreEqual(0.40, lastEv.magnitude, 1e-9,
					L"positive control: ABR event magnitude must equal |0.45 - 0.85|");
				Assert::AreEqual(-0.50, lastEv.ratioStep, 1e-9,
					L"positive control: ABR event ratioStep must equal 0.50 - 1.00");
				Assert::IsTrue(lastEv.confidence > 0.0,
					L"positive control: ABR event confidence must be positive");
			}

			TEST_METHOD(AbrNoticePolicy_DropFiresOnce_SameTitle)
			{
				SourceIdentity::NoticePolicy policy;
				policy.NewTitle(42);
				SourceIdentity::AbrEvent drop;
				drop.direction = SourceIdentity::AbrDirection::Drop;
				drop.confidence = 0.9;
				drop.timeUs = 1000000;
				SourceIdentity::Result after;
				after.timeUs = 2000000;
				after.before.qualityTier = 3;
				after.value.qualityTier = 1;
				after.changedMask = 1u << static_cast<unsigned>(SourceIdentity::Field::Quality);
				std::string text;
				Assert::IsTrue(policy.Consider(drop, after, text), L"confirmed drop must fire notice once");
				Assert::IsFalse(policy.Consider(drop, after, text), L"repeat drop in same title must not fire twice");
			}

			// H1 regression: in the ascending superCands roll-off loop (960 / 1440 / 1920 / 2880 on 3840),
			// once curN advances 960 -> 1440, intermediate candidate 1920 fails IsSubHarmonicRatio(1440, 1920)
			// (1440/1920 = 0.75). The loop MUST break rather than skipping 1920 and jumping 1440 -> 2880
			// (1440/2880 = 0.50), which would wrongly attribute 1920's HF band energy to 2880.
			TEST_METHOD(H1_ChainEstimator_AscendingRollOffStopsOnNonSubHarmonicCandidate)
			{
				// Structural predicate invariant backing H1 on 3840-wide ladders.
				Assert::IsTrue(C::IsSubHarmonicRatio(960, 1440), L"H1 precondition: 960/1440 = 2/3");
				Assert::IsTrue(C::IsSubHarmonicRatio(960, 1920), L"H1 precondition: 960/1920 = 1/2");
				Assert::IsTrue(C::IsSubHarmonicRatio(960, 2880), L"H1 precondition: 960/2880 = 1/3");
				Assert::IsFalse(C::IsSubHarmonicRatio(1440, 1920), L"H1 precondition: 1440/1920 = 3/4 is NOT sub-harmonic");
				Assert::IsTrue(C::IsSubHarmonicRatio(1440, 2880), L"H1 hazard: 1440/2880 = 1/2 would jump over 1920 without break");

				// Real ChainEstimator integration test (3840x2160, jointLatch OFF):
				// Prime shot with 960x540 bilinear frames so 960 leads with {1440, 1920, 2880} as
				// positive superCands, then deliver a broadband 1920x1080 Lanczos3 frame.
				// Without H1's `break`, advancing 960 -> 1440 skips 1920 and attributes its HF energy to 2880!
				constexpr int kLanczos3 = 5;
				C::EstimatorSettings es;
				es.evidence.minShotDwellSec = 0.0;
				es.conventionDrivenProposals = true;
				ChainFx::ManualClock clock;
				C::ChainEstimator est(es, clock.Fn());
				est.SetSynchronous(true);
				est.SetMode(C::EstimatorMode::Shadow);

				for (int i = 0; i < 3; ++i)
				{
					clock.Set(static_cast<double>(i) * 1000.0);
					const C::LineSnapshot snap960 = SidSynth::MakeSynthSnapshot(
						SidSynth::kUhdW, SidSynth::kUhdH, 960, 540, SidSynth::kBilinear, 1,
						static_cast<uint64_t>(i + 1), static_cast<int64_t>(i) * 1000000, 311ull, i == 0);
					Assert::IsTrue(est.SubmitLines(snap960));
				}

				clock.Set(3000.0);
				const C::LineSnapshot snap1920 = SidSynth::MakeSynthSnapshot(
					SidSynth::kUhdW, SidSynth::kUhdH, 1920, 1080, kLanczos3, 1,
					4u, 3000000, 412ull, false);
				Assert::IsTrue(est.SubmitLines(snap1920));

				G::Record rec;
				Assert::IsTrue(est.Held().ReadLatest(0, rec));
				Assert::IsTrue(rec.evalSeq > 1u,
					L"H1: latest ChainEstimator record must advance past the initial frame");
				Assert::IsTrue(rec.measured[0].n >= 1440 - 2,
					L"H1: horizontal estimate must advance past 960 to at least ~1440 (not stuck at 0 or 960)");
				Assert::IsTrue(std::abs(rec.measured[0].n - 2880) > 10,
					L"H1: ChainEstimator must NOT skip non-sub-harmonic 1920 and jump 1440 -> 2880");
				Assert::IsTrue(rec.measured[0].n <= 1920 + 2,
					L"H1: horizontal estimate must not overshoot true 1920 broadband frame");
				est.Stop();
			}

			// H3 regression: Monitor::SetSaveSuspiciousClips(true, explicitDir) -> (true, "") must
			// transition cleanly back to the env dir (clearing suspiciousClipsHadExplicitDir), and
			// repeated (true, "") fast-path calls must stay enabled without stalling.
			TEST_METHOD(H3_Monitor_SetSaveSuspiciousClips_ExplicitToEnvDirTransitionAndFastPath)
			{
				const std::string envDir = UniqueTempBase("vpv_h3_env");
				const std::string explicitDir = UniqueTempBase("vpv_h3_exp");
				ScopedEnvVar envGuard("VP_SID_SUSPICIOUS_CLIPS_DIR", envDir);

				SourceResolutionMonitor::Monitor mon;
				Assert::IsFalse(mon.SaveSuspiciousClipsEnabled(),
					L"H3 precondition: suspicious clips saver defaults off");

				mon.SetSaveSuspiciousClips(true, explicitDir);
				Assert::IsTrue(mon.SaveSuspiciousClipsEnabled(),
					L"H3: enabling with explicitDir must activate saver");
				Assert::AreEqual(explicitDir, mon.SaveSuspiciousClipsDir(),
					L"H3: explicitDir must be recorded as the active suspicious-clips directory");

				// Transition explicit -> empty dir (must clear suspiciousClipsHadExplicitDir & revert to envDir).
				mon.SetSaveSuspiciousClips(true, std::string());
				Assert::IsTrue(mon.SaveSuspiciousClipsEnabled(),
					L"H3: reverting explicitDir -> empty env dir must keep saver enabled");
				Assert::AreEqual(envDir, mon.SaveSuspiciousClipsDir(),
					L"H2/H3: transitioning explicitDir -> empty must actually revert resolved dir to envDir");

				// Repeated empty-dir calls hit the lock-free fast path cleanly without disabling or changing envDir.
				for (int i = 0; i < 64; ++i)
				{
					mon.SetSaveSuspiciousClips(true, std::string());
					Assert::IsTrue(mon.SaveSuspiciousClipsEnabled());
					Assert::AreEqual(envDir, mon.SaveSuspiciousClipsDir());
				}

				mon.SetSaveSuspiciousClips(false);
				Assert::IsFalse(mon.SaveSuspiciousClipsEnabled(),
					L"H3: disabling must clear SaveSuspiciousClipsEnabled()");
				Assert::IsTrue(mon.SaveSuspiciousClipsDir().empty(),
					L"H3: disabling must clear SaveSuspiciousClipsDir()");
				mon.SetSaveSuspiciousClips(false);
				Assert::IsFalse(mon.SaveSuspiciousClipsEnabled());
			}
		};
	}
}
