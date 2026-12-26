// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Pure CPU MSTest Unit Suite for ChaosSoakV2Generator.h
// Target destination: src/VP-V/tests/harness/ChaosSoakV2GeneratorTests.cpp (Wave-A Chaos Soak Overhaul @ 6b25070c4)
//
// Every TEST_METHOD declares TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu"), zero RequireOrSkip, zero GPU dependencies,
// and explicit Rule-3 same-input negative controls.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include "ChaosSoakV2Generator.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace ChaosSoakV2TestsNs
{
	using namespace ChaosSoakV2;

	namespace
	{
		std::wstring ToWideAscii(const std::string& s)
		{
			std::wstring out;
			out.reserve(s.size());
			for (size_t i = 0; i < s.size(); ++i)
				out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(s[i])));
			return out;
		}

		class ScopedChaosSeedEnv
		{
		public:
			explicit ScopedChaosSeedEnv(const char* value)
			{
#if defined(_MSC_VER)
				char* prev = nullptr;
				size_t len = 0;
				if (_dupenv_s(&prev, &len, kChaosSeedEnvVar) == 0 && prev != nullptr)
				{
					m_hadPrev = true;
					m_prev.assign(prev);
					std::free(prev);
				}
				_putenv_s(kChaosSeedEnvVar, value ? value : "");
#else
				if (const char* prev = std::getenv(kChaosSeedEnvVar))
				{
					m_hadPrev = true;
					m_prev.assign(prev);
				}
				if (value != nullptr)
					::setenv(kChaosSeedEnvVar, value, 1);
				else
					::unsetenv(kChaosSeedEnvVar);
#endif
			}

			~ScopedChaosSeedEnv()
			{
#if defined(_MSC_VER)
				_putenv_s(kChaosSeedEnvVar, m_hadPrev ? m_prev.c_str() : "");
#else
				if (m_hadPrev)
					::setenv(kChaosSeedEnvVar, m_prev.c_str(), 1);
				else
					::unsetenv(kChaosSeedEnvVar);
#endif
			}

			ScopedChaosSeedEnv(const ScopedChaosSeedEnv&) = delete;
			ScopedChaosSeedEnv& operator=(const ScopedChaosSeedEnv&) = delete;

		private:
			bool m_hadPrev = false;
			std::string m_prev;
		};

		struct CoverageAuditReport
		{
			std::set<TransitionFamily> familiesSeen;
			std::set<std::string> tdTuningKeysSeen;
			std::set<std::string> tdMainKeysSeen;
			bool saw4k60Lean = false;
			bool sawFullTd = false;
			bool sawVpvCamera = false;
			bool sawCameraAheadFit = false;
			bool sawVpvSkeleton = false;
			bool sawFboFloat32 = false;
			bool sawDejudderWarpStage = false;
			bool sawOriginalPathwayOn = false;
			bool sawOriginalPathwayOff = false;
			bool sawPipelineSlotsOffEngage = false;
			bool sawPipelineSlotsOffResume = false;
			bool sawLutHotReload = false;
			bool sawLutMissingVisibleFallback = false;
			bool sawShaderParamOverride = false;
			bool sawRepeatRenderReuseOn = false;
			bool sawRepeatRenderReuseProbe = false;
			bool sawSignalSdr = false;
			bool sawSignalHdr10 = false;
			bool sawSignalHdr10Plus = false;
			bool sawSignalHlg = false;
			bool sawSignalDvTunnel = false;
			bool sawSignalDvLldv = false;
			bool sawSignalDvRpu = false;
			bool sawGeometryLetterbox = false;
			bool sawGeometryPillarbox = false;
			bool sawGeometryAsymmetricCrop = false;
			bool sawDeviceRecreate = false;
			std::set<AdversarialKind> adversarialKindsSeen;

			bool AllMandatoryCovered(std::string& missingOut) const
			{
				missingOut.clear();
				auto req = [&](bool ok, const char* label) {
					if (!ok)
					{
						if (!missingOut.empty())
							missingOut += ", ";
						missingOut += label;
					}
				};

				for (uint8_t f = 1; f <= 10; ++f)
				{
					const TransitionFamily fam = static_cast<TransitionFamily>(f);
					req(familiesSeen.count(fam) != 0u, TransitionFamilyToken(fam));
				}
				req(familiesSeen.count(TransitionFamily::InvalidBoundary) != 0u, "InvalidBoundary");

				static constexpr const char* kAll15TdTuningToggles[15] = {
					"td_solver", "td_quality_signal", "td_stats_pooling", "td_anchored_carry",
					"td_smooth_warp", "td_hard_fb_gate", "td_chroma_weights", "td_smooth_grain_guard",
					"td_subpixel_debias", "td_edge_upsample", "td_neighborhood_clamp", "td_region_tailoring",
					"td_bokeh_match_delta", "td_region_deband", "td_h_band_top_sigma"
				};
				for (const char* tdKey : kAll15TdTuningToggles)
					req(tdTuningKeysSeen.count(tdKey) != 0u, tdKey);

				static constexpr const char* kTdMainKeys[6] = {
					"temporal_detail", "td_mode", "td_lookahead_frames", "td_limit_kappa", "td_overlay", "td_games_mode"
				};
				for (const char* mKey : kTdMainKeys)
					req(tdMainKeysSeen.count(mKey) != 0u, mKey);

				req(saw4k60Lean, "4K60-Lean(RealTime4k60)");
				req(sawFullTd, "FullTD");
				req(sawVpvCamera, "[vpv.camera]");
				req(sawCameraAheadFit, "camera_ahead_fit");
				req(sawVpvSkeleton, "[vpv.skeleton]");
				req(sawFboFloat32, "fbo_float32");
				req(sawDejudderWarpStage, "dejudder_warp_stage");
				req(sawOriginalPathwayOn && sawOriginalPathwayOff, "pipeline_original_pathway(on+off)");
				req(sawPipelineSlotsOffEngage && sawPipelineSlotsOffResume, "pipeline_slots_off(teardown+resume)");
				req(sawLutHotReload, "LUT_hot_reload");
				req(sawLutMissingVisibleFallback, "LUT_missing_visible_fallback");
				req(sawShaderParamOverride, "shader_param_*");
				req(sawRepeatRenderReuseOn && sawRepeatRenderReuseProbe, "repeat_render_reuse+probes");
				req(sawSignalSdr, "Signal:SDR");
				req(sawSignalHdr10, "Signal:HDR10");
				req(sawSignalHdr10Plus, "Signal:HDR10+");
				req(sawSignalHlg, "Signal:HLG");
				req(sawSignalDvTunnel && sawSignalDvLldv && sawSignalDvRpu, "Signal:DV(tunnel+LLDV+RPU)");
				req(sawGeometryLetterbox && sawGeometryPillarbox && sawGeometryAsymmetricCrop, "Geometry(letterbox+pillarbox+asymCrop)");
				req(sawDeviceRecreate, "D3D11_DeviceRecreate");
				req(adversarialKindsSeen.count(AdversarialKind::OutOfRangeFloat) != 0u, "Adv:OutOfRangeFloat");
				req(adversarialKindsSeen.count(AdversarialKind::UnknownEnumToken) != 0u, "Adv:UnknownEnumToken");
				req(adversarialKindsSeen.count(AdversarialKind::ConflictingCombination) != 0u, "Adv:ConflictingCombination");
				req(adversarialKindsSeen.count(AdversarialKind::InvalidLutPath) != 0u, "Adv:InvalidLutPath");
				return missingOut.empty();
			}
		};

		CoverageAuditReport AuditScheduleCoverage(const std::vector<ChaosTransitionStep>& steps)
		{
			CoverageAuditReport rep;
			static const std::set<std::string> kTd15Set = {
				"td_solver", "td_quality_signal", "td_stats_pooling", "td_anchored_carry",
				"td_smooth_warp", "td_hard_fb_gate", "td_chroma_weights", "td_smooth_grain_guard",
				"td_subpixel_debias", "td_edge_upsample", "td_neighborhood_clamp", "td_region_tailoring",
				"td_bokeh_match_delta", "td_region_deband", "td_h_band_top_sigma"
			};
			static const std::set<std::string> kTdMainSet = {
				"temporal_detail", "td_mode", "td_lookahead_frames", "td_limit_kappa", "td_overlay", "td_games_mode"
			};

			for (const ChaosTransitionStep& s : steps)
			{
				rep.familiesSeen.insert(s.transitionFamily);
				if (s.transitionFamily == TransitionFamily::InvalidBoundary)
				{
					rep.adversarialKindsSeen.insert(s.rule4.kind);
					continue;
				}

				if (kTd15Set.count(s.key) != 0u)
					rep.tdTuningKeysSeen.insert(s.key);
				if (kTdMainSet.count(s.key) != 0u)
					rep.tdMainKeysSeen.insert(s.key);

				if (s.featureTag.find("lean_4k60:RealTime4k60") != std::string::npos)
					rep.saw4k60Lean = true;
				if (s.featureTag.find("full_td:FullTd") != std::string::npos)
					rep.sawFullTd = true;

				const std::string sec = s.NormalizedSection();
				if (sec == "vpv.camera")
					rep.sawVpvCamera = true;
				if (sec == "vpv.camera" && s.key == "camera_ahead_fit")
					rep.sawCameraAheadFit = true;
				if (sec == "vpv.skeleton")
					rep.sawVpvSkeleton = true;

				if (s.key == "fbo_float32" && s.expectedApplyClass == ExpectedApplyClass::Rebuild)
					rep.sawFboFloat32 = true;
				if (s.key == "dejudder_warp_stage" && s.expectedApplyClass == ExpectedApplyClass::Rebuild)
					rep.sawDejudderWarpStage = true;

				if (s.transitionFamily == TransitionFamily::Family5_OriginalPathwayToggle && s.key == "pipeline_original_pathway")
				{
					if (s.newValue == "on") rep.sawOriginalPathwayOn = true;
					if (s.newValue == "off") rep.sawOriginalPathwayOff = true;
				}

				if (s.transitionFamily == TransitionFamily::Family6_PipelineSlotsOffPausedTeardown && s.key == "pipeline_slots_off")
				{
					if (!s.newValue.empty()) rep.sawPipelineSlotsOffEngage = true;
					if (s.newValue.empty()) rep.sawPipelineSlotsOffResume = true;
				}

				if (s.transitionFamily == TransitionFamily::Family7_DisplayLutHotReload)
				{
					if (sec == "calibration" || s.key == "calibration_lut_stage" || sec == "lut.fs")
						rep.sawLutHotReload = true;
					if (s.featureTag == "lut_hot:missing_lut_visible_fallback")
						rep.sawLutMissingVisibleFallback = true;
				}

				if (s.transitionFamily == TransitionFamily::Family8_StandardShaderParamOverrides &&
					s.key.compare(0, 6, "param_") == 0)
				{
					rep.sawShaderParamOverride = true;
				}

				if (s.transitionFamily == TransitionFamily::Family9_RepeatRenderReuseProbes)
				{
					if (s.key == "repeat_render_reuse" && s.newValue == "on")
						rep.sawRepeatRenderReuseOn = true;
					if (s.featureTag.find("repeat_reuse_probe:") == 0u)
						rep.sawRepeatRenderReuseProbe = true;
				}

				if (s.transitionFamily == TransitionFamily::Family10_SignalGeometryAndDevice)
				{
					if (s.newValue.find("SDR_BT709") != std::string::npos) rep.sawSignalSdr = true;
					if (s.newValue.find("HDR10_PQ_") != std::string::npos) rep.sawSignalHdr10 = true;
					if (s.newValue.find("HDR10_PLUS_ST2094_40") != std::string::npos) rep.sawSignalHdr10Plus = true;
					if (s.newValue.find("HLG_BT2020") != std::string::npos) rep.sawSignalHlg = true;
					if (s.newValue.find("DV_TUNNEL_") != std::string::npos) rep.sawSignalDvTunnel = true;
					if (s.newValue.find("DV_LLDV_") != std::string::npos) rep.sawSignalDvLldv = true;
					if (s.newValue.find("DV_RPU_") != std::string::npos) rep.sawSignalDvRpu = true;

					if (s.newValue.find("Letterbox") != std::string::npos) rep.sawGeometryLetterbox = true;
					if (s.newValue.find("Pillarbox") != std::string::npos) rep.sawGeometryPillarbox = true;
					if (s.newValue.find("AsymmetricCrop") != std::string::npos) rep.sawGeometryAsymmetricCrop = true;

					if (sec == "device" && s.expectedApplyClass == ExpectedApplyClass::DeviceRecreate)
						rep.sawDeviceRecreate = true;
				}
			}
			return rep;
		}
	}

	TEST_CLASS(ChaosSoakV2GeneratorTests)
	{
	public:
		// 1. Identical bit-for-bit schedule, journal serialization, parser round-trip & step-exact replay from same seed.
		BEGIN_TEST_METHOD_ATTRIBUTE(BitExactScheduleAndJournalReplayFromSameSeed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BitExactScheduleAndJournalReplayFromSameSeed)
		{
			constexpr uint64_t kSeed = 0xC0FFEE123456789AULL;
			constexpr size_t kSteps = 2048u;

			GeneratorOptions opt;
			opt.seed = kSeed;
			opt.includeAdversarial = true;
			opt.journalRingCapacity = 64u;
			opt.keepFullJournalHistory = true;

			ChaosSoakV2Generator genA(opt);
			ChaosSoakV2Generator genB(opt);

			const std::vector<ChaosTransitionStep> schedA = genA.GenerateSchedule(kSteps);
			const std::vector<ChaosTransitionStep> schedB = genB.GenerateSchedule(kSteps);

			Assert::AreEqual(kSteps, schedA.size());
			Assert::AreEqual(kSteps, schedB.size());

			for (size_t i = 0; i < kSteps; ++i)
			{
				Assert::IsTrue(schedA[i] == schedB[i], L"Same seed must produce bit-identical ChaosTransitionStep structs");
				const std::string lineA = FormatStepJournalLine(schedA[i]);
				const std::string lineB = FormatStepJournalLine(schedB[i]);
				Assert::AreEqual(lineA, lineB, L"Same seed must produce character-identical journal lines");

				ChaosTransitionStep parsed;
				std::string parseErr;
				Assert::IsTrue(ParseStepJournalLine(lineA, parsed, parseErr), ToWideAscii("Journal parse failed: " + parseErr).c_str());
				Assert::IsTrue(parsed == schedA[i], L"Parsed journal step must round-trip losslessly to original ChaosTransitionStep");
			}

			// Verify fast-forward crash replay up to step 777 matches steps [0..777] identically.
			constexpr uint64_t kCrashStep = 777ULL;
			const std::vector<ChaosTransitionStep> replayed = ChaosSoakV2Generator::ReplayUpToStep(kSeed, kCrashStep, true);
			Assert::AreEqual(static_cast<size_t>(kCrashStep + 1ULL), replayed.size());
			for (size_t i = 0; i <= static_cast<size_t>(kCrashStep); ++i)
				Assert::IsTrue(replayed[i] == schedA[i], L"ReplayUpToStep must match original run step-for-step");

			// Verify ring buffer holds exactly the last 64 steps [kSteps - 64 .. kSteps - 1] and failure report formats replay CLI.
			const std::vector<ChaosTransitionStep> ring = genA.Journal().RingSnapshot();
			Assert::AreEqual(size_t{ 64 }, ring.size());
			for (size_t i = 0; i < 64u; ++i)
				Assert::AreEqual(static_cast<uint64_t>(kSteps - 64u + i), ring[i].stepIndex);

			const std::string dump = genA.Journal().DumpFailureReport(kSteps - 1u, "synthetic_breach_probe", false, "ChaosSoakV2");
			Assert::IsTrue(dump.find("VP_CHAOS_SEED") != std::string::npos);
			Assert::IsTrue(dump.find(FormatHex64(kSeed)) != std::string::npos);
			Assert::IsTrue(dump.find("synthetic_breach_probe") != std::string::npos);
		}

		// 2. Distinct schedules from distinct seeds + SplitMix64/Xoshiro256**/Mul64To128/Lemire/Quantizer determinism.
		BEGIN_TEST_METHOD_ATTRIBUTE(DistinctSchedulesFromDistinctSeedsAndPrngInvariants)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DistinctSchedulesFromDistinctSeedsAndPrngInvariants)
		{
			// Verify portable 64x64 -> 128-bit multiplication at 64-bit max boundary:
			// (2^64 - 1) * (2^64 - 1) = 2^128 - 2*2^64 + 1 -> hi = 0xFFFFFFFFFFFFFFFE, lo = 1.
			uint64_t lo = 0, hi = 0;
			Mul64To128(0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL, lo, hi);
			Assert::AreEqual(uint64_t{ 1ULL }, lo);
			Assert::AreEqual(uint64_t{ 0xFFFFFFFFFFFFFFFEULL }, hi);

			// Verify SplitMix64 + Xoshiro256StarStar exact reference vector at seed = 0 (Blackman & Vigna canonical reference).
			SplitMix64 sm0(0ULL);
			Assert::AreEqual(uint64_t{ 0xE220A8397B1DCDAFULL }, sm0.NextU64());
			Assert::AreEqual(uint64_t{ 0x6E789E6AA1B965F4ULL }, sm0.NextU64());
			Assert::AreEqual(uint64_t{ 0x06C45D188009454FULL }, sm0.NextU64());
			Assert::AreEqual(uint64_t{ 0xF88BB8A8724C81ECULL }, sm0.NextU64());

			// Verify Lemire unbiased bounded integer draw uniformity over non-power-of-two modulus bound = 13.
			Xoshiro256StarStar rng(kDefaultCiChaosSeed);
			constexpr uint64_t kBuckets = 13ULL;
			constexpr uint64_t kSamples = 26000ULL; // Expected 2000 per bucket
			std::array<uint64_t, kBuckets> counts{};
			for (uint64_t i = 0; i < kSamples; ++i)
			{
				const uint64_t v = rng.NextBounded(kBuckets);
				Assert::IsTrue(v < kBuckets);
				++counts[static_cast<size_t>(v)];
			}
			double chiSq = 0.0;
			const double expected = static_cast<double>(kSamples) / static_cast<double>(kBuckets);
			for (size_t b = 0; b < kBuckets; ++b)
			{
				const double diff = static_cast<double>(counts[b]) - expected;
				chiSq += (diff * diff) / expected;
			}
			// Chi-squared df=12 critical value at alpha=1e-6 is 48.10; unbiased PRNG sits well below 48.10.
			Assert::IsTrue(chiSq < 48.10, L"Lemire NextBounded(13) failed chi-squared uniformity check");

			// Verify deterministic integer-milli decimal formatting (zero locale/CRT float formatting drift).
			Assert::AreEqual(std::string("0.0"), FormatQuantizedMilli(0));
			Assert::AreEqual(std::string("1.0"), FormatQuantizedMilli(1000));
			Assert::AreEqual(std::string("1.5"), FormatQuantizedMilli(1500));
			Assert::AreEqual(std::string("0.375"), FormatQuantizedMilli(375));
			Assert::AreEqual(std::string("-0.5"), FormatQuantizedMilli(-500));

			// Verify distinct seeds produce distinct schedules immediately within the first epoch.
			const uint64_t kSeeds[5] = {
				0ULL, 1ULL, 2ULL, kDefaultCiChaosSeed, 0xFFFFFFFFFFFFFFFFULL
			};
			std::vector<std::vector<ChaosTransitionStep>> schedules;
			for (size_t s = 0; s < 5u; ++s)
			{
				GeneratorOptions opt;
				opt.seed = kSeeds[s];
				ChaosSoakV2Generator g(opt);
				schedules.push_back(g.GenerateSchedule(64u));
			}
			for (size_t i = 0; i < schedules.size(); ++i)
			{
				for (size_t j = i + 1u; j < schedules.size(); ++j)
				{
					bool differs = false;
					for (size_t k = 0; k < 64u; ++k)
					{
						if (schedules[i][k].transitionFamily != schedules[j][k].transitionFamily ||
							schedules[i][k].key != schedules[j][k].key ||
							schedules[i][k].newValue != schedules[j][k].newValue)
						{
							differs = true;
							break;
						}
					}
					Assert::IsTrue(differs, L"Distinct seeds must produce distinct transition schedules");
				}
			}
		}

		// 3. VP_CHAOS_SEED hex / decimal / unset / invalid parser determinism & environment round-trip.
		BEGIN_TEST_METHOD_ATTRIBUTE(VpChaosSeedEnvParserHexDecimalAndInvalidDeterminism)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpChaosSeedEnvParserHexDecimalAndInvalidDeterminism)
		{
			// Empty / whitespace -> documented CI default seed.
			const SeedParseResult defEmpty = ParseChaosSeedString("");
			Assert::IsTrue(defEmpty.valid);
			Assert::IsTrue(defEmpty.source == SeedSource::DefaultCi);
			Assert::AreEqual(kDefaultCiChaosSeed, defEmpty.seed);

			const SeedParseResult defWs = ParseChaosSeedString("   \t\r\n ");
			Assert::IsTrue(defWs.valid);
			Assert::IsTrue(defWs.source == SeedSource::DefaultCi);
			Assert::AreEqual(kDefaultCiChaosSeed, defWs.seed);

			// Valid hex (0x / 0X, mixed case, leading zeros, 0, UINT64_MAX).
			const SeedParseResult hex1 = ParseChaosSeedString("0x5650565f43484132");
			Assert::IsTrue(hex1.valid);
			Assert::IsTrue(hex1.source == SeedSource::ExplicitHex);
			Assert::AreEqual(kDefaultCiChaosSeed, hex1.seed);

			const SeedParseResult hexMax = ParseChaosSeedString("  0X0000FFFFFFFFFFFFFFFF  ");
			Assert::IsTrue(hexMax.valid);
			Assert::IsTrue(hexMax.source == SeedSource::ExplicitHex);
			Assert::AreEqual(uint64_t{ 0xFFFFFFFFFFFFFFFFULL }, hexMax.seed);

			const SeedParseResult hexZero = ParseChaosSeedString("0x0");
			Assert::IsTrue(hexZero.valid);
			Assert::AreEqual(uint64_t{ 0ULL }, hexZero.seed);

			// Valid unsigned decimal (0, mid, UINT64_MAX = 18446744073709551615).
			const SeedParseResult decMid = ParseChaosSeedString("9876543210123456789");
			Assert::IsTrue(decMid.valid);
			Assert::IsTrue(decMid.source == SeedSource::ExplicitDecimal);
			Assert::AreEqual(uint64_t{ 9876543210123456789ULL }, decMid.seed);

			const SeedParseResult decMax = ParseChaosSeedString("18446744073709551615");
			Assert::IsTrue(decMax.valid);
			Assert::AreEqual(uint64_t{ 18446744073709551615ULL }, decMax.seed);

			// Invalid tokens (negative, bare 0x, 65-bit hex overflow, decimal overflow, trailing chars) -> Rule-4 visible diagnostic!
			const char* const kInvalidTokens[] = {
				"0x",
				"0X",
				"0x10000000000000000",
				"18446744073709551616",
				"-1",
				"+42",
				"0x123G",
				"12345abc",
				"chaos_seed"
			};
			for (const char* bad : kInvalidTokens)
			{
				const SeedParseResult r = ParseChaosSeedString(bad);
				Assert::IsFalse(r.valid, ToWideAscii(std::string("Must reject invalid seed token: ") + bad).c_str());
				Assert::IsTrue(r.source == SeedSource::InvalidFallbackDefault);
				Assert::AreEqual(kDefaultCiChaosSeed, r.seed);
				Assert::IsFalse(r.diagnostic.empty(), L"Invalid seed fallback must emit explicit non-empty diagnostic");
			}

			// Live VP_CHAOS_SEED environment variable round-trip.
			{
				ScopedChaosSeedEnv envHex("0xCAFEBABE00001337");
				const SeedParseResult envParsed = ReadChaosSeedFromEnv();
				Assert::IsTrue(envParsed.valid);
				Assert::AreEqual(uint64_t{ 0xCAFEBABE00001337ULL }, envParsed.seed);
			}
			{
				ScopedChaosSeedEnv envUnset(nullptr);
				const SeedParseResult envDefault = ReadChaosSeedFromEnv();
				Assert::IsTrue(envDefault.valid);
				Assert::AreEqual(kDefaultCiChaosSeed, envDefault.seed);
			}
		}

		// 4. 100% reachability of all 10 transition families + all 15 TD v2 tuning toggles + all mandated sub-features
		//    within the mathematically derived step bound (with same-seed under-budget negative control).
		BEGIN_TEST_METHOD_ATTRIBUTE(DerivedBoundedBudgetReaches100PercentOfAll10FamiliesAndMandatoryFeatures)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DerivedBoundedBudgetReaches100PercentOfAll10FamiliesAndMandatoryFeatures)
		{
			// Verify TdV2::ShortcutLedger() in 6b25070c4 documents SC-12 (Lean chroma) & SC-14b (4K bandRing disable).
			size_t scCount = 0;
			const TdV2::ShortcutEntry* ledger = TdV2::ShortcutLedger(scCount);
			bool foundSc12 = false, foundSc14b = false;
			for (size_t i = 0; i < scCount; ++i)
			{
				if (std::string(ledger[i].id) == "SC-12" && ledger[i].activeInRealTime4k60)
					foundSc12 = true;
				if (std::string(ledger[i].id) == "SC-14b" && ledger[i].activeInRealTime4k60)
					foundSc14b = true;
			}
			Assert::IsTrue(foundSc12 && foundSc14b, L"TdV2::ShortcutLedger must contain SC-12 and SC-14b for RealTime4k60");

			// Verify OriginalPathway::Overrides() in 6b25070c4 is non-empty.
			Assert::IsTrue(!OriginalPathway::Overrides().empty());

			// Verify derived stratified bound B_valid = F * M_max is strictly tighter than IID coupon-collector bound!
			const size_t validBound = DerivedValidOnlyReachabilityStepBound();
			const size_t fullBound = DerivedFullReachabilityStepBound();
			const size_t iidCouponBound = DeriveIidCouponCollectorStepBound(TotalValidCatalogItems(), 1e-6);
			Assert::AreEqual(kValidTransitionFamilyCount * MaxFamilyCatalogSize(), validBound);
			Assert::IsTrue(validBound < iidCouponBound,
				L"Stratified Fisher-Yates epoch bound must strictly beat pure IID coupon-collector step bound");

			// Prove 100% reachability within exact derived fullBound across 8 diverse 64-bit seeds!
			const uint64_t kTestSeeds[8] = {
				0ULL,
				1ULL,
				kDefaultCiChaosSeed,
				0x123456789ABCDEF0ULL,
				0xFEDCBA9876543210ULL,
				0xAAAAAAAAAAAAAAAAULL,
				0x5555555555555555ULL,
				0xFFFFFFFFFFFFFFFFULL
			};

			for (size_t sIdx = 0; sIdx < 8u; ++sIdx)
			{
				GeneratorOptions opt;
				opt.seed = kTestSeeds[sIdx];
				opt.includeAdversarial = true;
				ChaosSoakV2Generator gen(opt);
				const std::vector<ChaosTransitionStep> schedule = gen.GenerateSchedule(fullBound);

				std::string scheduleErr;
				const bool scheduleValid = ChaosStepValidator::ValidateSchedule(schedule, scheduleErr);
				Assert::IsTrue(scheduleValid,
					ToWideAscii("Schedule validation failed: " + scheduleErr).c_str());

				const CoverageAuditReport audit = AuditScheduleCoverage(schedule);
				std::string missing;
				Assert::IsTrue(audit.AllMandatoryCovered(missing),
					ToWideAscii("Seed " + FormatHex64(kTestSeeds[sIdx]) + " missed mandatory items within derived bound " +
						std::to_string(fullBound) + ": " + missing).c_str());
				Assert::AreEqual(size_t{ 15 }, audit.tdTuningKeysSeen.size(),
					L"All 15 TD v2 tuning toggles must be reached within derived step bound");
			}

			// Same-seed Negative Control (Rule 3): an under-budget prefix smaller than 1 family epoch (e.g. 5 steps < 10 families)
			// CANNOT reach all 10 families and MUST fail the coverage gate!
			{
				GeneratorOptions optShort;
				optShort.seed = kDefaultCiChaosSeed;
				optShort.includeAdversarial = true;
				ChaosSoakV2Generator genShort(optShort);
				const std::vector<ChaosTransitionStep> shortSched = genShort.GenerateSchedule(5u);
				const CoverageAuditReport shortAudit = AuditScheduleCoverage(shortSched);
				std::string shortMissing;
				Assert::IsFalse(shortAudit.AllMandatoryCovered(shortMissing),
					L"Negative control: 5-step under-budget schedule must fail 10-family completeness check");
				Assert::IsFalse(shortMissing.empty());
			}
		}

		// 5. Zero retired / stale keys emitted across 12,000+ generated steps (cross-checked against VpvRetiredKeys,
		//    RetiredSettings.h, RetiredChoiceNotice.h, PipelineSlots.h, and VpvSchemaKeys.h).
		BEGIN_TEST_METHOD_ATTRIBUTE(TenThousandPlusStepsEmitZeroRetiredOrStaleKeysCrossCheckedAgainstVpvSchema)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TenThousandPlusStepsEmitZeroRetiredOrStaleKeysCrossCheckedAgainstVpvSchema)
		{
			constexpr size_t kLongRunSteps = 12000u; // > 10,000 steps required
			GeneratorOptions opt;
			opt.seed = kDefaultCiChaosSeed;
			opt.includeAdversarial = true;
			opt.journalRingCapacity = 256u;
			opt.keepFullJournalHistory = false; // O(1) bounded memory mode for multi-hour endurance runs

			ChaosSoakV2Generator gen(opt);
			const std::vector<ChaosTransitionStep> steps = gen.GenerateSchedule(kLongRunSteps);
			Assert::AreEqual(kLongRunSteps, steps.size());
			Assert::AreEqual(size_t{ 256 }, gen.Journal().RingSize());
			Assert::AreEqual(uint64_t{ kLongRunSteps }, gen.Journal().TotalRecorded());

			std::string validationError;
			const bool validSchedule = ChaosStepValidator::ValidateSchedule(steps, validationError);
			Assert::IsTrue(validSchedule,
				ToWideAscii("12,000-step schedule validation failed: " + validationError).c_str());

			// Direct independent audit against RetiredSettings.h & VpvRetiredKeys.cpp functions on every single step.
			for (const ChaosTransitionStep& s : steps)
			{
				const std::string normKey = ConfigFile::NormalizeName(s.key);
				Assert::IsNull(RetiredSettings::FindKey(normKey),
					ToWideAscii("Emitted RetiredSettings::FindKey key: " + normKey).c_str());
				Assert::IsNull(RetiredSettings::FindVpvKey(normKey),
					ToWideAscii("Emitted RetiredSettings::FindVpvKey key: " + normKey).c_str());
				Assert::IsNull(RetiredSettings::FindVpvGeneralKey(normKey),
					ToWideAscii("Emitted RetiredSettings::FindVpvGeneralKey key: " + normKey).c_str());
				Assert::IsNull(RetiredSettings::FindValue(normKey, s.newValue),
					ToWideAscii("Emitted RetiredSettings::FindValue choice: " + normKey + "=" + s.newValue).c_str());
				Assert::IsNull(RetiredChoice::Find(normKey, s.newValue),
					ToWideAscii("Emitted RetiredChoice::Find choice: " + normKey + "=" + s.newValue).c_str());
			}
		}

		// 6. Cross-check that every generated key's expectedApplyClass matches actual VpvApplyPolicy in 6b25070c4.
		BEGIN_TEST_METHOD_ATTRIBUTE(ExpectedApplyClassMatchesActualVpvApplyPolicyIn6b25070c4)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ExpectedApplyClassMatchesActualVpvApplyPolicyIn6b25070c4)
		{
			GeneratorOptions opt;
			opt.seed = 0x202612156B25070CULL;
			opt.includeAdversarial = true;
			ChaosSoakV2Generator gen(opt);
			const std::vector<ChaosTransitionStep> steps = gen.GenerateSchedule(10500u);

			std::map<ExpectedApplyClass, size_t> classCounts;
			for (const ChaosTransitionStep& s : steps)
			{
				++classCounts[s.expectedApplyClass];
				const std::string sec = s.NormalizedSection();
				const std::string key = ConfigFile::NormalizeName(s.key);

				if (s.transitionFamily == TransitionFamily::InvalidBoundary)
				{
					Assert::IsTrue(s.expectedApplyClass == ExpectedApplyClass::InvalidBoundary);
					continue;
				}
				if (sec == "device")
				{
					Assert::IsTrue(s.expectedApplyClass == ExpectedApplyClass::DeviceRecreate);
					continue;
				}
				if (sec == "signal" || sec == "geometry")
				{
					Assert::IsTrue(s.expectedApplyClass == ExpectedApplyClass::SignalGeometry);
					continue;
				}
				if (s.transitionFamily == TransitionFamily::Family6_PipelineSlotsOffPausedTeardown)
				{
					Assert::AreEqual(std::string("vpv"), sec);
					Assert::AreEqual(std::string("pipeline_slots_off"), key);
					Assert::IsTrue(Vpv::ApplyPolicyDetail::IsVpvLiveSection(sec));
					Assert::IsFalse(Vpv::ApplyPolicyDetail::IsVpvRestartKey(sec, key));
					Assert::IsTrue(s.expectedApplyClass == ExpectedApplyClass::PausedTeardown);
					continue;
				}
				if (sec == "lut.fs")
				{
					Assert::IsTrue(s.expectedApplyClass == ExpectedApplyClass::Live);
					continue;
				}

				// Direct ground-truth evaluation against VpvApplyPolicy.h + ConfigurationApplyPolicy.h!
				const bool isOd05Rebuild = Vpv::ApplyPolicy::IsVpvRendererRebuildKey(sec, key);
				const bool isVpvRestart = Vpv::ApplyPolicyDetail::IsVpvRestartKey(sec, key);
				const bool isVpvUi = Vpv::ApplyPolicyDetail::IsVpvInterfaceKey(sec, key);
				const bool isVpvLiveSec = Vpv::ApplyPolicyDetail::IsVpvLiveSection(sec);
				const auto hostAction = ConfigurationApplyPolicy::ClassifyChange({ sec, key }, false);
				const auto finalAction = Vpv::ApplyPolicyDetail::ClassifyChangeFallback(sec, key, hostAction);

				const bool policyRequiresRebuild = isOd05Rebuild || isVpvRestart ||
					(!isVpvUi && !isVpvLiveSec &&
						(finalAction == ConfigurationApplyPolicy::Action::RestartRenderer ||
						 finalAction == ConfigurationApplyPolicy::Action::RestartCapture));

				const ExpectedApplyClass expectedFrom6b25070c4 =
					policyRequiresRebuild ? ExpectedApplyClass::Rebuild : ExpectedApplyClass::Live;

				Assert::IsTrue(s.expectedApplyClass == expectedFrom6b25070c4,
					ToWideAscii("VpvApplyPolicy mismatch on [" + sec + "] " + key).c_str());
			}

			// Confirm every single one of the 6 ExpectedApplyClass categories was exercised!
			Assert::IsTrue(classCounts[ExpectedApplyClass::Live] > 0u);
			Assert::IsTrue(classCounts[ExpectedApplyClass::Rebuild] > 0u);
			Assert::IsTrue(classCounts[ExpectedApplyClass::PausedTeardown] > 0u);
			Assert::IsTrue(classCounts[ExpectedApplyClass::DeviceRecreate] > 0u);
			Assert::IsTrue(classCounts[ExpectedApplyClass::SignalGeometry] > 0u);
			Assert::IsTrue(classCounts[ExpectedApplyClass::InvalidBoundary] > 0u);
		}

		// 7. Rule-3 Same-Input Negative Controls: prove the validator FAILS when a retired key/value,
		//    a mismatched VpvApplyPolicy class (e.g. fbo_float32 marked Live instead of Rebuild), or a
		//    silent-swallow Rule-4 invalid-combo expectation is injected.
		BEGIN_TEST_METHOD_ATTRIBUTE(SameInputNegativeControlsRejectRetiredKeysMismatchedApplyPolicyAndSilentSwallow)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SameInputNegativeControlsRejectRetiredKeysMismatchedApplyPolicyAndSilentSwallow)
		{
			GeneratorOptions opt;
			opt.seed = kDefaultCiChaosSeed;
			opt.includeAdversarial = true;
			ChaosSoakV2Generator gen(opt);
			const std::vector<ChaosTransitionStep> baseline = gen.GenerateSchedule(DerivedFullReachabilityStepBound());

			std::string baseErr;
			const bool baseOk = ChaosStepValidator::ValidateSchedule(baseline, baseErr);
			Assert::IsTrue(baseOk,
				ToWideAscii("Baseline positive control must pass: " + baseErr).c_str());

			// Locate clean passing steps to mutate one field at a time (same-input negative controls).
			ChaosTransitionStep validLiveStep{};
			ChaosTransitionStep validFboRebuildStep{};
			ChaosTransitionStep validWarpRebuildStep{};
			ChaosTransitionStep validOrigRebuildStep{};
			ChaosTransitionStep validAdvStep{};
			bool gotLive = false, gotFbo = false, gotWarp = false, gotOrig = false, gotAdv = false;

			for (const ChaosTransitionStep& s : baseline)
			{
				if (!gotLive && s.NormalizedSection() == "vprenderer.default" && s.key == "temporal_detail" &&
					s.transitionFamily == TransitionFamily::Family1_NonTdAndTdSettings)
				{
					validLiveStep = s;
					gotLive = true;
				}
				if (!gotFbo && s.key == "fbo_float32" && s.expectedApplyClass == ExpectedApplyClass::Rebuild)
				{
					validFboRebuildStep = s;
					gotFbo = true;
				}
				if (!gotWarp && s.key == "dejudder_warp_stage" && s.expectedApplyClass == ExpectedApplyClass::Rebuild)
				{
					validWarpRebuildStep = s;
					gotWarp = true;
				}
				if (!gotOrig && s.key == "pipeline_original_pathway" && s.expectedApplyClass == ExpectedApplyClass::Rebuild)
				{
					validOrigRebuildStep = s;
					gotOrig = true;
				}
				if (!gotAdv && s.transitionFamily == TransitionFamily::InvalidBoundary &&
					s.rule4.kind == AdversarialKind::OutOfRangeFloat)
				{
					validAdvStep = s;
					gotAdv = true;
				}
			}
			Assert::IsTrue(gotLive && gotFbo && gotWarp && gotOrig && gotAdv, L"Failed to locate baseline reference steps");

			// --- Negative Control A: Injecting retired keys & retired choice values MUST FAIL ---
			struct RetiredInjection
			{
				const char* section;
				const char* key;
				const char* oldVal;
				const char* newVal;
			};
			const RetiredInjection kRetiredInjections[] = {
				// VpvRetiredKeys.cpp (FindVpvKey)
				{ "[vprenderer.default]", "preserve_extended_range", "off", "on" },
				{ "[vprenderer.default]", "ambient_adapt", "off", "on" },
				{ "[vprenderer.default]", "ambient_adapt_strength", "0.0", "0.5" },
				// VpvRetiredKeys.cpp (FindVpvGeneralKey, OD-10)
				{ "[general]", "magewell_recover_faults", "false", "true" },
				{ "[general]", "capture_display_fixes", "false", "true" },
				// RetiredSettings.h (FindKey)
				{ "[vprenderer.default]", "fix_scene_cooldown", "off", "on" },
				{ "[vprenderer.default]", "dejudder_picture_area", "off", "on" },
				{ "[vprenderer.default]", "dither_vectors_new_frame", "off", "on" },
				// RetiredSettings.h (FindValue) & RetiredChoiceNotice.h (RetiredChoice::Find)
				{ "[vprenderer.default]", "adaptive_faithful", "auto", "polar" },
				{ "[vprenderer.default]", "dejudder_even_rates", "whole", "30" },
				{ "[vprenderer.default]", "dejudder_even_rates", "whole", "30_and_29.97" },
				{ "[vprenderer.default]", "interpolation_grain", "preserve", "blend" },
				{ "[vprenderer.default]", "dither_vectors", "auto", "own" },
				// MASTER-SETTINGS.md Appendix D (LedDriveConfig.cpp)
				{ "[led_drive.default]", "fade_frames", "0", "4" },
				{ "[led_drive.default]", "python", "off", "on" },
				{ "[led_drive.default]", "command_source", "none", "python" }
			};
			for (const RetiredInjection& inj : kRetiredInjections)
			{
				ChaosTransitionStep bad = validLiveStep;
				bad.section = inj.section;
				bad.key = inj.key;
				bad.oldValue = inj.oldVal;
				bad.newValue = inj.newVal;
				std::string err;
				Assert::IsFalse(ChaosStepValidator::ValidateStep(bad, err),
					ToWideAscii(std::string("Negative control A failed to reject retired key/value: ") + inj.key + "=" + inj.newVal).c_str());
				Assert::IsTrue(err.find("retired") != std::string::npos);
			}

			// --- Negative Control B: Mismatched VpvApplyPolicy classifications MUST FAIL ---
			{
				// B1: Marking OD-05 fbo_float32 as Live instead of Rebuild MUST fail!
				ChaosTransitionStep badFbo = validFboRebuildStep;
				badFbo.expectedApplyClass = ExpectedApplyClass::Live;
				std::string err;
				Assert::IsFalse(ChaosStepValidator::ValidateStep(badFbo, err),
					L"Negative control B1: marking fbo_float32 as Live instead of Rebuild must fail");
				Assert::IsTrue(err.find("expectedApplyClass mismatch") != std::string::npos);
			}
			{
				// B2: Marking OD-05 dejudder_warp_stage as Live instead of Rebuild MUST fail!
				ChaosTransitionStep badWarp = validWarpRebuildStep;
				badWarp.expectedApplyClass = ExpectedApplyClass::Live;
				std::string err;
				Assert::IsFalse(ChaosStepValidator::ValidateStep(badWarp, err),
					L"Negative control B2: marking dejudder_warp_stage as Live instead of Rebuild must fail");
				Assert::IsTrue(err.find("expectedApplyClass mismatch") != std::string::npos);
			}
			{
				// B3: Marking [vpv] pipeline_original_pathway as Live instead of Rebuild MUST fail!
				ChaosTransitionStep badOrig = validOrigRebuildStep;
				badOrig.expectedApplyClass = ExpectedApplyClass::Live;
				std::string err;
				Assert::IsFalse(ChaosStepValidator::ValidateStep(badOrig, err),
					L"Negative control B3: marking pipeline_original_pathway as Live instead of Rebuild must fail");
				Assert::IsTrue(err.find("expectedApplyClass mismatch") != std::string::npos);
			}
			{
				// B4: Marking live [vprenderer.default] temporal_detail as Rebuild instead of Live MUST fail!
				ChaosTransitionStep badLive = validLiveStep;
				badLive.expectedApplyClass = ExpectedApplyClass::Rebuild;
				std::string err;
				Assert::IsFalse(ChaosStepValidator::ValidateStep(badLive, err),
					L"Negative control B4: marking live temporal_detail as Rebuild instead of Live must fail");
				Assert::IsTrue(err.find("expectedApplyClass mismatch") != std::string::npos);
			}

			// --- Negative Control C: Rule-4 Silent-Swallow / Unrecovered Adversarial Expectations MUST FAIL ---
			{
				// C1: Silent-swallow expectation (expectVisibleNoticeClampOrFallback = false) MUST fail!
				ChaosTransitionStep silentSwallow = validAdvStep;
				silentSwallow.rule4.expectVisibleNoticeClampOrFallback = false;
				std::string err;
				Assert::IsFalse(ChaosStepValidator::ValidateStep(silentSwallow, err),
					L"Negative control C1: silent-swallow Rule-4 adversarial expectation must fail");
				Assert::IsTrue(err.find("silent-swallow") != std::string::npos);
			}
			{
				// C2: Missing clean-recovery expectation (expectCleanRecoveryNextValidStep = false) MUST fail!
				ChaosTransitionStep noRecover = validAdvStep;
				noRecover.rule4.expectCleanRecoveryNextValidStep = false;
				std::string err;
				Assert::IsFalse(ChaosStepValidator::ValidateStep(noRecover, err),
					L"Negative control C2: missing clean-recovery expectation must fail");
			}
			{
				// C3: Adversarial OutOfRangeFloat step that actually supplies a valid in-range float MUST fail!
				ChaosTransitionStep fakeAdv = validAdvStep;
				fakeAdv.section = "[vprenderer.default]";
				fakeAdv.key = "td_limit_kappa";
				fakeAdv.oldValue = "1.0";
				fakeAdv.newValue = "2.0"; // Valid in [1.0, 3.0]!
				std::string err;
				Assert::IsFalse(ChaosStepValidator::ValidateStep(fakeAdv, err),
					L"Negative control C3: valid value masquerading as OutOfRangeFloat adversarial step must fail");
			}
			{
				// C4: Trailing unrecovered InvalidBoundary step at end of schedule MUST fail ValidateSchedule!
				ChaosTransitionStep trailingAdv = validAdvStep;
				trailingAdv.stepIndex = 0;
				std::string err;
				Assert::IsFalse(ChaosStepValidator::ValidateSchedule({ trailingAdv }, err),
					L"Negative control C4: trailing InvalidBoundary step without subsequent valid recovery step must fail");
				Assert::IsTrue(err.find("clean-recovery") != std::string::npos);
			}
		}
	};
}
