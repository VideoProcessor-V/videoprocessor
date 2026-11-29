// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD-ROLES (brief F, 2026-11-28): frame-role repair of the ForensicPeakV2 cadence lock and detector on AV1
// hierarchies, x265 3+5 / adaptive-B streams and closed-GOP IDRs. Every fixture is picture-only evidence shaped like
// the measured cues of the step-0 streams (mer_smoke svtav1_low / x265_low): the composite score barely separates an
// AV1 base frame from its layer-1 frame, the intrinsic cues (aligned sharpness, AC sparsity) and the bidirectional
// asymmetry do. CPU only.
//   1. AV1-like hierarchy, base every 8 + layer-1 at 4: the repaired lock settles on 8 (not 4 or 2) and stays there;
//      the Pass-4 lock (negative control) does not.
//   2. The same at 16 (base every 16, layer-1 at 8).
//   3. HEVC-like 3+5 with irregular spacing: secondary phase 3 recovered; a cue-strong off-cadence Peak is kept.
//   4. A closed-GOP IDR followed by near-copies: seeded as the only Peak.
//   5. A static scene: no Peak invented.
//   6. A cut: lock, hysteresis and lock statistics reset.
//   7. Every new field at its default: decisions byte-identical to the base (golden FNV-1a of the records,
//      captured on r2/td-opt 6e4ad2c0a), forensic ON and OFF.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace TdV2FrameRoleRepairNs
	{
		using namespace TdV2;
		using QualityPattern::FrameRole;

		inline std::wstring W(const char* fmt, ...)
		{
			char buf[512];
			va_list ap;
			va_start(ap, fmt);
			std::vsnprintf(buf, sizeof(buf), fmt, ap);
			va_end(ap);
			std::wstring w;
			for (const char* c = buf; *c; ++c)
				w.push_back(static_cast<wchar_t>(*c));
			return w;
		}

		// Repaired configuration (the operating point the replay measured: harmonic resolution, 128-sample history,
		// cadence arbitration; hysteresis off; IDR seed off unless a test sets it).
		inline ForensicPeakV2Config RepairedCfg()
		{
			ForensicPeakV2Config c;
			c.enableForensicGopPeakV2 = true;
			c.enableCadenceLock = true;
			c.enableHarmonicPeriodResolution = true;
			c.cadenceHistorySamples = 128;
			c.enableCadencePeakArbitration = true;
			return c;
		}

		inline ForensicPeakV2Config Pass4Cfg()
		{
			ForensicPeakV2Config c;
			c.enableForensicGopPeakV2 = true;
			c.enableCadenceLock = true;
			return c;
		}

		// One frame's cue means by layer (mer_smoke svtav1_low phase table, 2026-11-28 fF_ev1): composite, aligned,
		// pi0 (AC sparsity, lower = finer quantiser), bidir. Gaussian noise of the measured per-phase SD is added.
		struct LayerCues
		{
			double composite, aligned, pi0, bidir;
		};

		inline FrameRoleEvidence MakeForensicEv(uint64_t seq, const LayerCues& m, std::mt19937& rng, double noiseScale = 1.0)
		{
			std::normal_distribution<double> n(0.0, 1.0);
			FrameRoleEvidence ev;
			ev.seq = seq;
			ev.sourceBits = 10;
			const double comp = RampMath::Clamp01(m.composite + 0.035 * noiseScale * n(rng));
			ev.qualityScore = comp;
			ev.forensicPeakScore = comp;
			ev.hasForensicScore = true;
			ev.forensicActiveCueCount = 4;
			ev.alignedSharpnessScore = RampMath::Clamp01(m.aligned + 0.012 * noiseScale * n(rng));
			ev.hasAlignedSharpness = true;
			ev.acSparsityPi0 = RampMath::Clamp01(m.pi0 + 0.006 * noiseScale * n(rng));
			ev.bidirAsymmetryRatio = RampMath::Clamp01(m.bidir + 0.025 * noiseScale * n(rng));
			return ev;
		}

		// AV1-like hierarchy of period `base` (8 or 16): layer 0 at 0, layer 1 at base / 2, deeper layers elsewhere.
		inline LayerCues Av1Layer(uint64_t t, int base)
		{
			const int ph = static_cast<int>(t % static_cast<uint64_t>(base));
			if (ph == 0)
				return { 0.600, 0.488, 0.610, 0.830 };
			if (ph == base / 2)
				return { 0.586, 0.470, 0.622, 0.778 };
			if ((ph % 2) == 0)
				return { 0.540, 0.476, 0.620, 0.684 };
			return { 0.515, 0.477, 0.621, 0.618 };
		}

		struct RunResult
		{
			std::map<uint64_t, FrameRoleDecision> decisions;
			std::vector<int> lockedPeriodAtPush; // the lock's period after each push
			std::vector<int> lockedPhaseAtPush;
		};

		inline void Record(RunResult& rr, const FrameRoleDecision& d)
		{
			for (const auto& fl : d.flushedBeforeCut)
				if (fl.produced)
					rr.decisions[fl.record.seq] = fl;
			if (d.produced)
				rr.decisions[d.record.seq] = d;
		}

		template <class MakeFn>
		inline RunResult RunStream(const ForensicPeakV2Config& cfg, uint64_t frames, MakeFn make)
		{
			RunResult rr;
			TdV2FrameRoleDetector det(2, cfg);
			for (uint64_t t = 0; t < frames; ++t)
			{
				Record(rr, det.PushAndClassify(make(t)));
				rr.lockedPeriodAtPush.push_back(det.CadenceLock().LockedPeriod());
				rr.lockedPhaseAtPush.push_back(det.CadenceLock().LockedPhase());
			}
			for (const auto& d : det.FlushEndOfStream())
				Record(rr, d);
			return rr;
		}

		inline bool IsPeak(const RunResult& rr, uint64_t seq)
		{
			const auto it = rr.decisions.find(seq);
			return it != rr.decisions.end() && it->second.record.role == static_cast<uint8_t>(FrameRole::Peak);
		}

		// Settled-lock check: from `from` on, the lock's period is `period` and its phase `phase` on at least
		// `minFrac` of the pushes, and never a period that does not fold `period` (period's divisors or multiples).
		inline void AssertSettled(const RunResult& rr, size_t from, int period, int phase, double minFrac, const char* tag)
		{
			size_t on = 0, n = 0;
			for (size_t i = from; i < rr.lockedPeriodAtPush.size(); ++i)
			{
				++n;
				if (rr.lockedPeriodAtPush[i] == period && rr.lockedPhaseAtPush[i] == phase)
					++on;
			}
			const double frac = n ? static_cast<double>(on) / static_cast<double>(n) : 0.0;
			Assert::IsTrue(frac >= minFrac, W("%s: lock on period %d phase %d for %.0f %% of the settled pushes (need >= %.0f %%)",
			                                   tag, period, phase, 100.0 * frac, 100.0 * minFrac).c_str());
		}

		// FNV-1a over the decision fields every consumer reads (record bytes + cadence telemetry), in seq order.
		inline uint64_t HashDecisions(const RunResult& rr)
		{
			uint64_t h = 1469598103934665603ull;
			auto mix = [&h](const void* p, size_t n)
			{
				const unsigned char* b = static_cast<const unsigned char*>(p);
				for (size_t i = 0; i < n; ++i)
				{
					h ^= b[i];
					h *= 1099511628211ull;
				}
			};
			for (const auto& kv : rr.decisions)
			{
				const FrameRoleDecision& d = kv.second;
				const QualityPattern::Record& r = d.record;
				mix(&r.seq, sizeof(r.seq));
				mix(&r.role, sizeof(r.role));
				mix(&r.peakValley, sizeof(r.peakValley));
				mix(&r.rank, sizeof(r.rank));
				mix(&r.windowFrames, sizeof(r.windowFrames));
				mix(&r.leadUsed, sizeof(r.leadUsed));
				mix(&r.validityBits, sizeof(r.validityBits));
				mix(&r.exactCopyFlags, sizeof(r.exactCopyFlags));
				mix(&r.score, sizeof(r.score));
				const uint8_t a = static_cast<uint8_t>(d.abstain);
				mix(&a, 1);
				const int tele[4] = { d.cadenceLocked ? 1 : 0, d.lockedGopPeriod, d.lockedGopPhase, d.lockedSecondaryPhase };
				mix(tele, sizeof(tele));
				const uint8_t flags = static_cast<uint8_t>((d.postCutIFrameSeeded ? 1 : 0) | (d.cadencePromotedPeak ? 2 : 0));
				mix(&flags, 1);
			}
			return h;
		}

		// The base fixtures of test 7: an AV1-like and a 3+5 stream (forensic cues), a plain quality saw-tooth with
		// exact copies, a cut and a fade (aligned path), all deterministic.
		inline FrameRoleEvidence BaseFixtureEv(int fixture, uint64_t t, std::mt19937& rng)
		{
			if (fixture == 0)
				return MakeForensicEv(t, Av1Layer(t, 8), rng);
			if (fixture == 1)
			{
				const uint64_t ph = t % 8u;
				const LayerCues pri { 0.673, 0.459, 0.531, 0.802 };
				const LayerCues sec { 0.655, 0.453, 0.526, 0.795 };
				const LayerCues aft { 0.660, 0.427, 0.545, 0.803 };
				const LayerCues val { 0.618, 0.443, 0.548, 0.730 };
				FrameRoleEvidence ev = MakeForensicEv(t, ph == 0 ? pri : (ph == 3 ? sec : (ph == 4 ? aft : val)), rng);
				if (t == 41)
					ev.isCut = true;
				return ev;
			}
			std::normal_distribution<double> n(0.0, 0.01);
			FrameRoleEvidence ev;
			ev.seq = t;
			ev.sourceBits = 10;
			ev.qualityScore = RampMath::Clamp01(((t % 4u) == 0 ? 0.8 : 0.4) + n(rng));
			ev.stepMean = 1.0;
			ev.stepP90 = 1.5;
			ev.stepMax = 2.0;
			ev.alignedSharpnessScore = ev.qualityScore;
			ev.hasAlignedSharpness = true;
			if ((t % 10u) == 7u)
				ev.exactCopyFracPrev1 = 1.0;
			ev.isCut = (t == 30);
			ev.isFade = (t >= 50 && t < 54);
			return ev;
		}
	}

	TEST_CLASS(TdV2FrameRoleRepairTests)
	{
	public:
		// 1. AV1-like hierarchy at 8: the lock settles on 8 / phase 0 and stays there; Peaks land on the base layer.
		TEST_METHOD(RolesRepair_Av1Hierarchy8_LocksEightAndHolds)
		{
			using namespace TdV2FrameRoleRepairNs;
			const uint64_t kFrames = 240;
			std::mt19937 rngA(20261128u), rngB(20261128u);
			const RunResult rep = RunStream(RepairedCfg(), kFrames, [&](uint64_t t) { return MakeForensicEv(t, Av1Layer(t, 8), rngA); });
			const RunResult p4 = RunStream(Pass4Cfg(), kFrames, [&](uint64_t t) { return MakeForensicEv(t, Av1Layer(t, 8), rngB); });

			AssertSettled(rep, 96, 8, 0, 0.85, "repaired AV1 8");
			// Negative control: the Pass-4 lock (smallest separating period, +1 sigma rule) does not hold 8.
			size_t p4On8 = 0;
			for (size_t i = 96; i < p4.lockedPeriodAtPush.size(); ++i)
				if (p4.lockedPeriodAtPush[i] == 8)
					++p4On8;
			Assert::IsTrue(p4On8 < (p4.lockedPeriodAtPush.size() - 96) * 95 / 100,
			               L"negative control: the Pass-4 lock must not already hold period 8 on >= 95 % of the pushes");

			// Roles in the settled stretch: every base frame a Peak, no layer-1 frame a Peak.
			size_t baseHit = 0, baseN = 0, l1Peaks = 0;
			for (uint64_t t = 96; t + 4 < kFrames; ++t)
			{
				if ((t % 8u) == 0u)
				{
					++baseN;
					if (IsPeak(rep, t))
						++baseHit;
				}
				else if ((t % 8u) == 4u && IsPeak(rep, t))
					++l1Peaks;
			}
			Assert::IsTrue(baseHit * 10 >= baseN * 9, W("base-layer recall %zu / %zu (need >= 90 %%)", baseHit, baseN).c_str());
			size_t p4L1Peaks = 0;
			for (uint64_t t = 96; t + 4 < kFrames; ++t)
				if ((t % 8u) == 4u && IsPeak(p4, t))
					++p4L1Peaks;
			// The layer-1 frame looks as fresh as the base frame on the composite, so the composite-based cadence demotion
			// does not remove every one of them (open item, reported); bound them, do not claim zero.
			Assert::IsTrue(l1Peaks * 4 <= baseN,
			               W("layer-1 frames marked Peak: %zu (Pass-4 %zu; need <= 25 %% of %zu)", l1Peaks, p4L1Peaks, baseN).c_str());
		}

		// 2. The same hierarchy at 16 (base every 16, layer-1 at 8): the lock settles on 16 / phase 0.
		TEST_METHOD(RolesRepair_Av1Hierarchy16_LocksSixteen)
		{
			using namespace TdV2FrameRoleRepairNs;
			const uint64_t kFrames = 320;
			std::mt19937 rng(7u);
			const RunResult rep = RunStream(RepairedCfg(), kFrames, [&](uint64_t t) { return MakeForensicEv(t, Av1Layer(t, 16), rng); });
			AssertSettled(rep, 160, 16, 0, 0.80, "repaired AV1 16");
			size_t baseHit = 0, baseN = 0;
			for (uint64_t t = 160; t + 4 < kFrames; t += 16)
			{
				++baseN;
				if (IsPeak(rep, t))
					++baseHit;
			}
			Assert::IsTrue(baseHit * 10 >= baseN * 9, W("base-layer recall %zu / %zu at 16", baseHit, baseN).c_str());
		}

		// 3. x265-like 3+5 inside 8 (P at 0 and 3; the b-frame after the P at 3 fires the temporal cues but has a coarser
		//    quantiser), with irregular spacing: the secondary phase 3 is recovered and a cue-strong off-cadence P is kept.
		TEST_METHOD(RolesRepair_Hevc3Plus5Irregular_KeepsOffCadencePeaks)
		{
			using namespace TdV2FrameRoleRepairNs;
			const uint64_t kFrames = 240;
			const LayerCues pri { 0.673, 0.459, 0.531, 0.802 };
			const LayerCues sec { 0.655, 0.453, 0.526, 0.795 };
			const LayerCues aft { 0.660, 0.427, 0.545, 0.803 };
			const LayerCues val { 0.618, 0.443, 0.548, 0.730 };
			const LayerCues strongOff { 0.80, 0.47, 0.520, 0.85 };
			// Off-cadence P frames (adaptive B placement), each on a valley phase.
			const std::vector<uint64_t> offCadence = { 150, 182, 213 };
			auto isOff = [&](uint64_t t) { for (uint64_t o : offCadence) if (o == t) return true; return false; };
			std::mt19937 rng(35u);
			const RunResult rep = RunStream(RepairedCfg(), kFrames, [&](uint64_t t)
			{
				const uint64_t ph = t % 8u;
				const LayerCues& m = isOff(t) ? strongOff : (ph == 0 ? pri : (ph == 3 ? sec : (ph == 4 ? aft : val)));
				return MakeForensicEv(t, m, rng, 0.72); // measured x265_low per-phase composite SD ~0.025
			});
			AssertSettled(rep, 128, 8, 0, 0.80, "repaired 3+5");
			size_t secHit = 0, secN = 0, aftPeaks = 0;
			for (uint64_t t = 128; t + 4 < kFrames; ++t)
			{
				if (isOff(t) || isOff(t + 1) || isOff(t - 1))
					continue;
				if ((t % 8u) == 3u)
				{
					++secN;
					if (IsPeak(rep, t))
						++secHit;
				}
				else if ((t % 8u) == 4u && IsPeak(rep, t))
					++aftPeaks;
			}
			Assert::IsTrue(secHit * 10 >= secN * 8, W("secondary-phase (3) recall %zu / %zu (need >= 80 %%)", secHit, secN).c_str());
			Assert::IsTrue(aftPeaks * 5 <= secN, W("frames after the P at 3 marked Peak: %zu of %zu", aftPeaks, secN).c_str());
			for (uint64_t o : offCadence)
			{
				Assert::IsTrue(IsPeak(rep, o), W("cue-strong off-cadence P at %llu must stay a Peak", static_cast<unsigned long long>(o)).c_str());
				Assert::IsFalse(rep.decisions.at(o).cadenceDemotedPeak, L"a cue-strong off-cadence Peak is never demoted");
			}
		}

		// 4. A closed-GOP IDR (no scene cut) followed by near-copies: the IDR's innovation resets and it is the only Peak.
		TEST_METHOD(RolesRepair_IdrFollowedByNearCopies_SeededAsOnlyPeak)
		{
			using namespace TdV2FrameRoleRepairNs;
			const uint64_t kIdr = 40;
			auto make = [&](uint64_t t)
			{
				FrameRoleEvidence ev;
				ev.seq = t;
				ev.sourceBits = 10;
				// Before the IDR: a weak saw-tooth; the IDR: top score and an innovation reset; after: near-copies of it.
				// The composite is built as ComputeForensicFrameSignals does: 3 other cues + the unnormalised innovation cue.
				const double other = (t < kIdr) ? (0.50 + (((t % 4u) == 0u) ? 0.02 : 0.0)) : (t == kIdr ? 0.62 : 0.60 - 0.0004 * static_cast<double>(t - kIdr));
				ev.rawInnovationRatio = (t == kIdr) ? 11.0 : ((t > kIdr) ? 0.05 : 1.0 + 0.1 * static_cast<double>(t % 3u));
				const double sc = (3.0 * other + NormalizeInnovationCue(ev.rawInnovationRatio, 0.0)) / 4.0;
				ev.qualityScore = sc;
				ev.forensicPeakScore = sc;
				ev.hasForensicScore = true;
				ev.forensicActiveCueCount = 4;
				ev.alignedSharpnessScore = 0.5;
				ev.hasAlignedSharpness = true;
				return ev;
			};
			ForensicPeakV2Config cfg = RepairedCfg();
			cfg.enableInnovationResetSeed = true;
			const RunResult seeded = RunStream(cfg, 64, make);
			Assert::IsTrue(IsPeak(seeded, kIdr), L"the IDR must be a Peak");
			Assert::IsTrue(seeded.decisions.at(kIdr).innovationResetSeeded, L"the IDR must be seeded by the innovation reset");
			for (uint64_t t = kIdr + 1; t < kIdr + 8; ++t)
				Assert::IsFalse(IsPeak(seeded, t), W("near-copy %llu after the IDR must not be a Peak", static_cast<unsigned long long>(t)).c_str());
			// Seed OFF (negative control): the reset is not used.
			ForensicPeakV2Config off = RepairedCfg();
			const RunResult plain = RunStream(off, 64, make);
			Assert::IsFalse(plain.decisions.at(kIdr).innovationResetSeeded, L"seed flag must stay inert when the field is off");
		}

		// 5. A static scene (scores constant within sampling noise): nothing is invented as a Peak.
		TEST_METHOD(RolesRepair_StaticScene_NoPeakInvented)
		{
			using namespace TdV2FrameRoleRepairNs;
			std::mt19937 rng(5u);
			const LayerCues flat { 0.55, 0.48, 0.60, 0.70 };
			ForensicPeakV2Config cfg = RepairedCfg();
			cfg.enableInnovationResetSeed = true;
			cfg.cadenceLockHysteresis = 4;
			const RunResult rr = RunStream(cfg, 200, [&](uint64_t t) { return MakeForensicEv(t, flat, rng, 0.004); });
			size_t peaks = 0, promoted = 0;
			for (const auto& kv : rr.decisions)
			{
				if (kv.second.record.role == static_cast<uint8_t>(FrameRole::Peak))
					++peaks;
				if (kv.second.cadencePromotedPeak || kv.second.innovationResetSeeded)
					++promoted;
			}
			Assert::AreEqual<size_t>(0u, promoted, L"no cadence promotion or seed on a static scene");
			Assert::IsTrue(peaks * 20 <= rr.decisions.size(), W("static scene: %zu Peaks in %zu frames (need <= 5 %%)", peaks, rr.decisions.size()).c_str());
		}

		// 6. A cut resets the lock, its hysteresis and statistics (the held lock never survives a cut).
		TEST_METHOD(RolesRepair_Cut_ResetsLockHysteresisAndStats)
		{
			using namespace TdV2FrameRoleRepairNs;
			std::mt19937 rng(6u);
			ForensicPeakV2Config cfg = RepairedCfg();
			cfg.cadenceLockHysteresis = 8;
			TdV2FrameRoleDetector det(2, cfg);
			for (uint64_t t = 0; t < 200; ++t)
				det.PushAndClassify(MakeForensicEv(t, Av1Layer(t, 8), rng));
			Assert::IsTrue(det.CadenceLock().IsLocked() && det.CadenceLock().LockedPeriod() == 8, L"locked on 8 before the cut");
			Assert::IsTrue(det.CadenceLock().LockPeakMean() >= 0.0, L"lock statistics present before the cut");
			FrameRoleEvidence cut = MakeForensicEv(200, Av1Layer(0, 8), rng);
			cut.isCut = true;
			det.PushAndClassify(cut);
			Assert::IsFalse(det.CadenceLock().IsLocked(), L"a cut clears the lock (hysteresis must not hold it)");
			Assert::IsTrue(det.CadenceLock().LockPeakMean() < 0.0, L"a cut clears the lock statistics");
			Assert::AreEqual<uint64_t>(0u, det.CadenceLock().HeldDecisions(), L"a cut clears the held-decision count");
			Assert::AreEqual<uint64_t>(1u, det.CadenceLock().UniqueFrameIndex(), L"the post-cut frame is unique index 0");
		}

		// 7. Every new field at its default: byte-identical decisions to the base (r2/td-opt 6e4ad2c0a) on the fixtures,
		//    forensic ON (lock and no lock) and OFF.
		TEST_METHOD(RolesRepair_DefaultsByteIdenticalToBase)
		{
			using namespace TdV2FrameRoleRepairNs;
			// Golden FNV-1a values captured with this exact code on the base detector (6e4ad2c0a plus only the inert
			// TD-ROLES field declarations that the fixtures set: commit "TD-ROLES (prod): fields", 2026-11-28); the
			// replay of the real step-0 evidence (mer_smoke / mer_dark / mer_storm, aligned / nolock / lock) is also
			// byte-identical to 6e4ad2c0a (coder log).
			const uint64_t kGolden[3][3] = {
				{ 0xa575ddd0571dec8bull, 0x81cd3b74045bf83bull, 0x353a9b8c4d6b74aaull },
				{ 0x16a12888787dc0e5ull, 0x7872dfccfb950819ull, 0x8debb476cde56434ull },
				{ 0xb51c45d579cf58bdull, 0xb51c45d579cf58bdull, 0x890ae766f52fb5e8ull },
			};
			int mismatches = 0;
			for (int fx = 0; fx < 3; ++fx)
			{
				for (int mode = 0; mode < 3; ++mode)
				{
					ForensicPeakV2Config cfg; // every TD-ROLES field at its default
					cfg.enableForensicGopPeakV2 = (mode != 0);
					cfg.enableCadenceLock = (mode == 2);
					std::mt19937 rng(1000u + static_cast<unsigned>(fx));
					const RunResult rr = RunStream(cfg, 120, [&](uint64_t t) { return BaseFixtureEv(fx, t, rng); });
					const uint64_t h = HashDecisions(rr);
					const bool same = (h == kGolden[fx][mode]);
					Logger::WriteMessage(W("fixture %d mode %d hash 0x%016llx%s\n", fx, mode, static_cast<unsigned long long>(h),
					                       same ? "" : " MISMATCH").c_str());
					if (!same)
						++mismatches;
				}
			}
			Assert::AreEqual(0, mismatches, L"decisions differ from the base on some fixture / mode (see the log)");
		}

		// 8. Item 6, one frame late: a dark x265-like 3+5 stream whose temporal-difference cues (grain freeze, clean
		//    innovation; both against t-1) fire on the frame after each P as strongly as on the P, with flat intrinsic
		//    cues (mer_dark x265_low phase table, fF_ev1). With the phase-correct two-sided cues the Peaks land on the
		//    P frames (phases 0 and 3), not one frame late; without them (negative control) the late marks dominate.
		TEST_METHOD(RolesRepair_LateTemporalCues_PeaksOnTheTruePhase)
		{
			using namespace TdV2FrameRoleRepairNs;
			const double fresh[8] = { 0.324, 0.357, 0.238, 0.322, 0.299, 0.220, 0.240, 0.258 };
			const double innov[8] = { 1.72, 1.41, 0.48, 1.13, 1.03, 0.69, 0.70, 0.77 };
			const double bidir[8] = { 0.855, 0.789, 0.780, 0.859, 0.876, 0.848, 0.745, 0.719 };
			auto run = [&](bool phaseCorrect)
			{
				std::mt19937 rng(66u);
				std::normal_distribution<double> n(0.0, 1.0);
				ForensicPeakV2Config cfg = RepairedCfg();
				cfg.enablePhaseCorrectTemporalCues = phaseCorrect;
				return RunStream(cfg, 200, [&](uint64_t t)
				{
					const int ph = static_cast<int>(t % 8u);
					FrameRoleEvidence ev;
					ev.seq = t;
					ev.sourceBits = 10;
					ev.skipGrainFreezeFrac = RampMath::Clamp01(1.0 - (fresh[ph] + 0.03 * n(rng)));
					ev.rawInnovationRatio = (std::max)(0.0, innov[ph] + 0.15 * n(rng));
					ev.acSparsityPi0 = RampMath::Clamp01(0.464 + 0.006 * n(rng));
					ev.bidirAsymmetryRatio = RampMath::Clamp01(bidir[ph] + 0.04 * n(rng));
					// The composite exactly as ComputeForensicFrameSignals forms it (4 cues, unnormalised innovation).
					const double comp = ((1.0 - ev.skipGrainFreezeFrac) + (1.0 - ev.acSparsityPi0) +
					                     NormalizeInnovationCue(ev.rawInnovationRatio, 0.0) + ev.bidirAsymmetryRatio) / 4.0;
					ev.qualityScore = comp;
					ev.forensicPeakScore = comp;
					ev.hasForensicScore = true;
					ev.forensicActiveCueCount = 4;
					ev.alignedSharpnessScore = RampMath::Clamp01(0.5 + 0.002 * n(rng));
					ev.hasAlignedSharpness = true;
					return ev;
				});
			};
			auto count = [&](const RunResult& rr, size_t& on, size_t& late, size_t& truth)
			{
				on = late = truth = 0;
				for (uint64_t t = 64; t + 4 < 200; ++t)
				{
					const uint64_t ph = t % 8u;
					if (ph == 0 || ph == 3)
					{
						++truth;
						if (IsPeak(rr, t))
							++on;
					}
					else if ((ph == 1 || ph == 4) && IsPeak(rr, t))
						++late;
				}
			};
			size_t onC, lateC, truthC, onO, lateO, truthO;
			count(run(true), onC, lateC, truthC);
			count(run(false), onO, lateO, truthO);
			Logger::WriteMessage(W("phase-correct: on %zu late %zu of %zu; one-sided: on %zu late %zu\n", onC, lateC, truthC, onO, lateO).c_str());
			// Real mer_dark x265_low reaches 57 % recall this way (replay fF_ev1); the bound keeps margin under it.
			Assert::IsTrue(onC * 20 >= truthC * 9, W("phase-correct on-phase recall %zu / %zu (need >= 45 %%)", onC, truthC).c_str());
			Assert::IsTrue(lateC * 3 <= onC, W("phase-correct late marks %zu vs on-phase %zu (need <= 1/3)", lateC, onC).c_str());
			Assert::IsTrue(lateC * 2 <= lateO && onO <= onC,
			               W("negative control: one-sided late %zu / on %zu must be worse (late at least twice)", lateO, onO).c_str());
		}
	};
}
