// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Chaos Soak v2 Deterministic Seeded Generator, Transition Journal & Policy Validator
// Target destination: src/VP-V/tests/harness/ChaosSoakV2Generator.h (Wave-A Chaos Soak Overhaul @ 6b25070c4)
//
// Pure C++17 header-only engine (zero Windows/D3D11/DXGI/libplacebo headers, parenthesized (std::min)/(std::max),
// zero warnings under MSVC /W4 and g++ -Wall -Wextra) providing:
//   1. Single 64-bit seed replay (VP_CHAOS_SEED hex 0x... / decimal parser, documented CI default seed, replay CLI formatter).
//   2. Self-contained SplitMix64 + Xoshiro256StarStar PRNG with portable 64x64->128-bit Lemire unbiased bounded draw
//      and integer-milli deterministic float quantization (zero std::rand, zero std::uniform_*_distribution drift).
//   3. Machine-replayable transition step journal (seed, stepIndex, transitionFamily 1..10 + InvalidBoundary,
//      section, keyDelta key=old->new, expectedApplyClass, Rule-4 outcome contract, ring buffer + full dump + parser).
//   4. Full-spectrum valid-combination coverage across ALL 10 finalized transition families (including all 15 TD v2
//      tuning toggles, 4K60-Lean RealTime4k60 vs Full TD, [vpv.camera] / camera_ahead_fit, [vpv.skeleton],
//      OD-05 Rebuild triggers fbo_float32 & dejudder_warp_stage, pipeline_original_pathway, pipeline_slots_off
//      paused-teardown, Display LUT hot-reloads, [shader.standard.*] param_* overrides, repeat_render_reuse
//      invalidation probes, SDR/HDR10/HDR10+/HLG/DV tunnel/LLDV/RPU, letterbox/pillarbox/asymmetric crop, D3D11 device recreate).
//   5. Compile/runtime validator cross-checking VpvSchemaKeys.h, VpvRetiredKeys.cpp / RetiredSettings.h /
//      RetiredChoiceNotice.h, PipelineSlots.h, and VpvApplyPolicy.h / ConfigurationApplyPolicy.h.
//   6. Rule-4 Adversarial Invalid-Combo & Edge-Combo sub-schedule (out-of-range floats, unknown enums, conflicting
//      TD/Original/pipeline_slots_off/competitive combos, invalid LUT paths) with mandatory non-silent outcome contracts.

#include <ConfigFile.h>
#include <ConfigurationApplyPolicy.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/lib/RetiredChoiceNotice.h>
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/modules/control/config/VpvApplyPolicy.h>

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunknown-pragmas"
#endif
#include <VP-V/modules/control/config/VpvSchemaKeys.h>
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace ChaosSoakV2
{
	// =========================================================================
	// 1. Seed Parsing & Deterministic Replay Formatting (VP_CHAOS_SEED)
	// =========================================================================

	// Documented deterministic default seed for CI runs when VP_CHAOS_SEED is unset or empty.
	// Encodes ASCII "VPV_CHA2" (0x56='V', 0x50='P', 0x56='V', 0x5F='_', 0x43='C', 0x48='H', 0x41='A', 0x32='2').
	constexpr uint64_t kDefaultCiChaosSeed = 0x5650565F43484132ULL;
	constexpr const char* kChaosSeedEnvVar = "VP_CHAOS_SEED";

	enum class SeedSource : uint8_t
	{
		DefaultCi = 0,
		ExplicitHex = 1,
		ExplicitDecimal = 2,
		InvalidFallbackDefault = 3
	};

	struct SeedParseResult
	{
		uint64_t seed = kDefaultCiChaosSeed;
		SeedSource source = SeedSource::DefaultCi;
		bool valid = true;
		std::string diagnostic;
	};

	inline std::string FormatHex64(uint64_t value)
	{
		static constexpr char kHexDigits[17] = "0123456789ABCDEF";
		std::string out(18, '0');
		out[0] = '0';
		out[1] = 'x';
		for (int i = 15; i >= 0; --i)
		{
			out[static_cast<size_t>(2 + (15 - i))] = kHexDigits[(value >> (i * 4)) & 0xFULL];
		}
		return out;
	}

	inline std::string FormatStepIndexFixed(uint64_t stepIndex, size_t minWidth = 6)
	{
		const std::string raw = std::to_string(stepIndex);
		if (raw.size() >= minWidth)
			return raw;
		return std::string(minWidth - raw.size(), '0') + raw;
	}

	inline std::string TrimAsciiWhitespace(const std::string& raw)
	{
		size_t b = 0;
		while (b < raw.size() && (raw[b] == ' ' || raw[b] == '\t' || raw[b] == '\r' || raw[b] == '\n'))
			++b;
		size_t e = raw.size();
		while (e > b && (raw[e - 1] == ' ' || raw[e - 1] == '\t' || raw[e - 1] == '\r' || raw[e - 1] == '\n'))
			--e;
		return raw.substr(b, e - b);
	}

	// Strict, locale-independent 64-bit seed parser supporting hex (0x... / 0X...) and unsigned decimal.
	// Never uses strtoull (which silently accepts leading '-' via modular negation!).
	inline SeedParseResult ParseChaosSeedString(const std::string& rawInput)
	{
		SeedParseResult res;
		const std::string s = TrimAsciiWhitespace(rawInput);
		if (s.empty())
		{
			res.seed = kDefaultCiChaosSeed;
			res.source = SeedSource::DefaultCi;
			res.valid = true;
			return res;
		}

		if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
		{
			if (s.size() == 2)
			{
				res.seed = kDefaultCiChaosSeed;
				res.source = SeedSource::InvalidFallbackDefault;
				res.valid = false;
				res.diagnostic = "VP_CHAOS_SEED='" + rawInput + "' has hex prefix '0x' with no hex digits; falling back to default CI seed " +
					FormatHex64(kDefaultCiChaosSeed);
				return res;
			}
			uint64_t acc = 0;
			size_t sigDigits = 0;
			bool leadingZeros = true;
			for (size_t i = 2; i < s.size(); ++i)
			{
				const char c = s[i];
				uint64_t nibble = 0;
				if (c >= '0' && c <= '9')
					nibble = static_cast<uint64_t>(c - '0');
				else if (c >= 'a' && c <= 'f')
					nibble = static_cast<uint64_t>(10 + (c - 'a'));
				else if (c >= 'A' && c <= 'F')
					nibble = static_cast<uint64_t>(10 + (c - 'A'));
				else
				{
					res.seed = kDefaultCiChaosSeed;
					res.source = SeedSource::InvalidFallbackDefault;
					res.valid = false;
					res.diagnostic = "VP_CHAOS_SEED='" + rawInput + "' contains non-hex character '" + std::string(1, c) +
						"'; falling back to default CI seed " + FormatHex64(kDefaultCiChaosSeed);
					return res;
				}
				if (nibble != 0 || !leadingZeros)
				{
					leadingZeros = false;
					++sigDigits;
					if (sigDigits > 16)
					{
						res.seed = kDefaultCiChaosSeed;
						res.source = SeedSource::InvalidFallbackDefault;
						res.valid = false;
						res.diagnostic = "VP_CHAOS_SEED='" + rawInput + "' overflows 64-bit unsigned hex range; falling back to default CI seed " +
							FormatHex64(kDefaultCiChaosSeed);
						return res;
					}
				}
				acc = (acc << 4) | nibble;
			}
			res.seed = acc;
			res.source = SeedSource::ExplicitHex;
			res.valid = true;
			return res;
		}

		// Unsigned decimal path: strictly ASCII digits '0'..'9'.
		constexpr uint64_t kMaxU64 = (std::numeric_limits<uint64_t>::max)();
		uint64_t acc = 0;
		for (size_t i = 0; i < s.size(); ++i)
		{
			const char c = s[i];
			if (c < '0' || c > '9')
			{
				res.seed = kDefaultCiChaosSeed;
				res.source = SeedSource::InvalidFallbackDefault;
				res.valid = false;
				res.diagnostic = "VP_CHAOS_SEED='" + rawInput + "' is neither valid 0x-hex nor unsigned decimal; falling back to default CI seed " +
					FormatHex64(kDefaultCiChaosSeed);
				return res;
			}
			const uint64_t digit = static_cast<uint64_t>(c - '0');
			if (acc > (kMaxU64 - digit) / 10ULL)
			{
				res.seed = kDefaultCiChaosSeed;
				res.source = SeedSource::InvalidFallbackDefault;
				res.valid = false;
				res.diagnostic = "VP_CHAOS_SEED='" + rawInput + "' overflows 64-bit unsigned decimal range; falling back to default CI seed " +
					FormatHex64(kDefaultCiChaosSeed);
				return res;
			}
			acc = acc * 10ULL + digit;
		}
		res.seed = acc;
		res.source = SeedSource::ExplicitDecimal;
		res.valid = true;
		return res;
	}

	inline SeedParseResult ReadChaosSeedFromEnv(const char* envVarName = kChaosSeedEnvVar)
	{
		if (!envVarName || envVarName[0] == '\0')
			return ParseChaosSeedString(std::string());
		std::string raw;
#if defined(_MSC_VER)
		char* buf = nullptr;
		size_t len = 0;
		if (_dupenv_s(&buf, &len, envVarName) == 0 && buf != nullptr)
		{
			raw.assign(buf);
			std::free(buf);
		}
#else
		if (const char* v = std::getenv(envVarName))
			raw.assign(v);
#endif
		return ParseChaosSeedString(raw);
	}

	inline std::string FormatReplayInstructions(
		uint64_t seed,
		uint64_t failingStepIndex,
		const char* testFullyQualifiedFilter = "ChaosSoakV2")
	{
		const std::string hexSeed = FormatHex64(seed);
		const std::string stepText = std::to_string(failingStepIndex);
		const std::string filter = (testFullyQualifiedFilter && testFullyQualifiedFilter[0] != '\0')
			? std::string(testFullyQualifiedFilter)
			: std::string("ChaosSoakV2");
		std::ostringstream oss;
		oss << "Deterministic Chaos Soak v2 Replay Instructions (seed=" << hexSeed
		    << " [" << seed << "], targetStep=" << stepText << "):\n"
		    << "  PowerShell : $env:VP_CHAOS_SEED='" << hexSeed << "'; $env:VP_CHAOS_STOP_AT_STEP='" << stepText
		    << "'; vstest.console.exe VideoProcessor-Test.dll /Tests:" << filter << "\n"
		    << "  CMD        : set VP_CHAOS_SEED=" << hexSeed << " && set VP_CHAOS_STOP_AT_STEP=" << stepText
		    << " && vstest.console.exe VideoProcessor-Test.dll /Tests:" << filter;
		return oss.str();
	}

	// =========================================================================
	// 2. Self-Contained SplitMix64 + Xoshiro256StarStar + Lemire Unbiased Draw
	// =========================================================================

	// Portable 64x64 -> 128-bit unsigned multiplication using pure 32-bit limbs (zero <intrin.h>, zero __uint128_t).
	// Produces bit-for-bit identical (outLo, outHi) across MSVC x64, MSVC Win32, GCC, and Clang.
	inline void Mul64To128(uint64_t a, uint64_t b, uint64_t& outLo, uint64_t& outHi) noexcept
	{
		const uint64_t aLo = a & 0xFFFFFFFFULL;
		const uint64_t aHi = a >> 32;
		const uint64_t bLo = b & 0xFFFFFFFFULL;
		const uint64_t bHi = b >> 32;

		const uint64_t p0 = aLo * bLo;
		const uint64_t p1 = aLo * bHi;
		const uint64_t p2 = aHi * bLo;
		const uint64_t p3 = aHi * bHi;

		const uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
		outLo = (p0 & 0xFFFFFFFFULL) | (mid << 32);
		outHi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
	}

	// Sebastiano Vigna's canonical SplitMix64 seeder (used strictly to expand one 64-bit seed into Xoshiro256**'s 256-bit state).
	class SplitMix64
	{
	public:
		explicit constexpr SplitMix64(uint64_t seed) noexcept : m_state(seed) {}

		constexpr uint64_t NextU64() noexcept
		{
			uint64_t z = (m_state += 0x9E3779B97F4A7C15ULL);
			z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
			z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
			return z ^ (z >> 31);
		}

	private:
		uint64_t m_state;
	};

	// David Blackman & Sebastiano Vigna's canonical xoshiro256** 1.0 PRNG.
	class Xoshiro256StarStar
	{
	public:
		explicit constexpr Xoshiro256StarStar(uint64_t seed = kDefaultCiChaosSeed) noexcept
			: m_s{ 0, 0, 0, 0 }
		{
			Reseed(seed);
		}

		constexpr void Reseed(uint64_t seed) noexcept
		{
			SplitMix64 sm(seed);
			m_s[0] = sm.NextU64();
			m_s[1] = sm.NextU64();
			m_s[2] = sm.NextU64();
			m_s[3] = sm.NextU64();
			// SplitMix64 is a bijection over 2^64 with nonzero increment, so all four words cannot be simultaneously zero.
		}

		static constexpr uint64_t Rotl64(uint64_t x, int k) noexcept
		{
			return (x << k) | (x >> (64 - k));
		}

		constexpr uint64_t NextU64() noexcept
		{
			const uint64_t result = Rotl64(m_s[1] * 5ULL, 7) * 9ULL;
			const uint64_t t = m_s[1] << 17;

			m_s[2] ^= m_s[0];
			m_s[3] ^= m_s[1];
			m_s[1] ^= m_s[2];
			m_s[0] ^= m_s[3];

			m_s[2] ^= t;
			m_s[3] = Rotl64(m_s[3], 45);
			return result;
		}

		// Canonical 2^128 jump polynomial from Blackman & Vigna xoshiro256** reference implementation.
		constexpr void Jump() noexcept
		{
			constexpr uint64_t kJump[4] = {
				0x180EC6D33CFD0ABAULL,
				0xD5A61266F0C9392CULL,
				0xA9582618E03FC9AAULL,
				0x39ABDC4529B1661CULL
			};
			uint64_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
			for (int i = 0; i < 4; ++i)
			{
				for (int b = 0; b < 64; ++b)
				{
					if ((kJump[i] & (1ULL << b)) != 0ULL)
					{
						s0 ^= m_s[0];
						s1 ^= m_s[1];
						s2 ^= m_s[2];
						s3 ^= m_s[3];
					}
					NextU64();
				}
			}
			m_s[0] = s0;
			m_s[1] = s1;
			m_s[2] = s2;
			m_s[3] = s3;
		}

		// Daniel Lemire's exact unbiased bounded integer draw in [0, bound).
		// Zero modulo bias and zero platform-dependent std::uniform_int_distribution variation.
		uint64_t NextBounded(uint64_t bound) noexcept
		{
			if (bound <= 1ULL)
				return 0ULL;
			uint64_t x = NextU64();
			uint64_t lo = 0;
			uint64_t hi = 0;
			Mul64To128(x, bound, lo, hi);
			if (lo < bound)
			{
				const uint64_t threshold = (0ULL - bound) % bound;
				while (lo < threshold)
				{
					x = NextU64();
					Mul64To128(x, bound, lo, hi);
				}
			}
			return hi;
		}

		int64_t NextIntClosed(int64_t minVal, int64_t maxVal) noexcept
		{
			if (maxVal <= minVal)
				return minVal;
			const uint64_t span = static_cast<uint64_t>(maxVal - minVal) + 1ULL;
			if (span == 0ULL) // Full 64-bit range wrap
				return static_cast<int64_t>(NextU64());
			return minVal + static_cast<int64_t>(NextBounded(span));
		}

		// Deterministic quantized fixed-point draw on [minMilli, maxMilli] with step stepMilli (1 milli = 1e-3).
		// Eliminates IEEE-754 std::uniform_real_distribution and CRT float-formatting drift across compilers.
		int64_t NextQuantizedMilli(int64_t minMilli, int64_t maxMilli, int64_t stepMilli) noexcept
		{
			if (maxMilli <= minMilli || stepMilli <= 0)
				return minMilli;
			const uint64_t steps = static_cast<uint64_t>((maxMilli - minMilli) / stepMilli);
			const uint64_t k = NextBounded(steps + 1ULL);
			return minMilli + static_cast<int64_t>(k) * stepMilli;
		}

		template <typename Container>
		void Shuffle(Container& c) noexcept
		{
			const size_t n = c.size();
			if (n <= 1u)
				return;
			for (size_t i = n - 1u; i > 0u; --i)
			{
				const size_t j = static_cast<size_t>(NextBounded(static_cast<uint64_t>(i + 1u)));
				if (i != j)
				{
					auto tmp = std::move(c[i]);
					c[i] = std::move(c[j]);
					c[j] = std::move(tmp);
				}
			}
		}

		std::array<uint64_t, 4> State() const noexcept
		{
			return std::array<uint64_t, 4>{ { m_s[0], m_s[1], m_s[2], m_s[3] } };
		}

	private:
		uint64_t m_s[4]{ 0ULL, 0ULL, 0ULL, 0ULL };
	};

	// Pure integer-to-ASCII canonical decimal formatter for milli-units (10^-3).
	// Examples: 1000 -> "1.0", 1250 -> "1.25", 375 -> "0.375", 0 -> "0.0", -500 -> "-0.5".
	inline std::string FormatQuantizedMilli(int64_t milli)
	{
		const bool neg = milli < 0;
		const uint64_t absMilli = neg
			? (static_cast<uint64_t>(-(milli + 1)) + 1ULL)
			: static_cast<uint64_t>(milli);
		const uint64_t whole = absMilli / 1000ULL;
		const uint64_t frac = absMilli % 1000ULL;

		std::string s = (neg ? "-" : "") + std::to_string(whole) + ".";
		if (frac == 0ULL)
		{
			s += "0";
			return s;
		}
		char fracBuf[4] = {
			static_cast<char>('0' + ((frac / 100ULL) % 10ULL)),
			static_cast<char>('0' + ((frac / 10ULL) % 10ULL)),
			static_cast<char>('0' + (frac % 10ULL)),
			'\0'
		};
		std::string fracStr(fracBuf, 3);
		while (fracStr.size() > 1u && fracStr.back() == '0')
			fracStr.pop_back();
		s += fracStr;
		return s;
	}

	// =========================================================================
	// 3. Transition Families, Apply Classes, Rule-4 Contract & Step Journal
	// =========================================================================

	constexpr size_t kValidTransitionFamilyCount = 10u;

	enum class TransitionFamily : uint8_t
	{
		Family1_NonTdAndTdSettings = 1,
		Family2_LiveReloadHotToggles = 2,
		Family3_PipelineRebuildTriggers = 3,
		Family4_Lean4k60VsFullTd = 4,
		Family5_OriginalPathwayToggle = 5,
		Family6_PipelineSlotsOffPausedTeardown = 6,
		Family7_DisplayLutHotReload = 7,
		Family8_StandardShaderParamOverrides = 8,
		Family9_RepeatRenderReuseProbes = 9,
		Family10_SignalGeometryAndDevice = 10,
		InvalidBoundary = 11
	};

	inline const char* TransitionFamilyToken(TransitionFamily f) noexcept
	{
		switch (f)
		{
		case TransitionFamily::Family1_NonTdAndTdSettings: return "F01_NonTdAndTdSettings";
		case TransitionFamily::Family2_LiveReloadHotToggles: return "F02_LiveReloadHotToggles";
		case TransitionFamily::Family3_PipelineRebuildTriggers: return "F03_PipelineRebuildTriggers";
		case TransitionFamily::Family4_Lean4k60VsFullTd: return "F04_Lean4k60VsFullTd";
		case TransitionFamily::Family5_OriginalPathwayToggle: return "F05_OriginalPathwayToggle";
		case TransitionFamily::Family6_PipelineSlotsOffPausedTeardown: return "F06_PipelineSlotsOffPausedTeardown";
		case TransitionFamily::Family7_DisplayLutHotReload: return "F07_DisplayLutHotReload";
		case TransitionFamily::Family8_StandardShaderParamOverrides: return "F08_StandardShaderParamOverrides";
		case TransitionFamily::Family9_RepeatRenderReuseProbes: return "F09_RepeatRenderReuseProbes";
		case TransitionFamily::Family10_SignalGeometryAndDevice: return "F10_SignalGeometryAndDevice";
		case TransitionFamily::InvalidBoundary: return "InvalidBoundary";
		}
		return "UnknownFamily";
	}

	inline bool ParseTransitionFamilyToken(const std::string& tok, TransitionFamily& out) noexcept
	{
		for (uint8_t id = 1; id <= 11; ++id)
		{
			const TransitionFamily cand = static_cast<TransitionFamily>(id);
			if (tok == TransitionFamilyToken(cand))
			{
				out = cand;
				return true;
			}
		}
		return false;
	}

	enum class ExpectedApplyClass : uint8_t
	{
		Live = 0,
		Rebuild = 1,
		PausedTeardown = 2,
		DeviceRecreate = 3,
		SignalGeometry = 4,
		InvalidBoundary = 5
	};

	inline const char* ExpectedApplyClassToken(ExpectedApplyClass c) noexcept
	{
		switch (c)
		{
		case ExpectedApplyClass::Live: return "Live";
		case ExpectedApplyClass::Rebuild: return "Rebuild";
		case ExpectedApplyClass::PausedTeardown: return "PausedTeardown";
		case ExpectedApplyClass::DeviceRecreate: return "DeviceRecreate";
		case ExpectedApplyClass::SignalGeometry: return "SignalGeometry";
		case ExpectedApplyClass::InvalidBoundary: return "InvalidBoundary";
		}
		return "UnknownApplyClass";
	}

	inline bool ParseExpectedApplyClassToken(const std::string& tok, ExpectedApplyClass& out) noexcept
	{
		for (uint8_t id = 0; id <= 5; ++id)
		{
			const ExpectedApplyClass cand = static_cast<ExpectedApplyClass>(id);
			if (tok == ExpectedApplyClassToken(cand))
			{
				out = cand;
				return true;
			}
		}
		return false;
	}

	enum class AdversarialKind : uint8_t
	{
		None = 0,
		OutOfRangeFloat = 1,
		UnknownEnumToken = 2,
		ConflictingCombination = 3,
		InvalidLutPath = 4
	};

	inline const char* AdversarialKindToken(AdversarialKind k) noexcept
	{
		switch (k)
		{
		case AdversarialKind::None: return "none";
		case AdversarialKind::OutOfRangeFloat: return "out_of_range_float";
		case AdversarialKind::UnknownEnumToken: return "unknown_enum_token";
		case AdversarialKind::ConflictingCombination: return "conflicting_combination";
		case AdversarialKind::InvalidLutPath: return "invalid_lut_path";
		}
		return "none";
	}

	inline bool ParseAdversarialKindToken(const std::string& tok, AdversarialKind& out) noexcept
	{
		for (uint8_t id = 0; id <= 4; ++id)
		{
			const AdversarialKind cand = static_cast<AdversarialKind>(id);
			if (tok == AdversarialKindToken(cand))
			{
				out = cand;
				return true;
			}
		}
		return false;
	}

	// Rule 4 adversarial outcome contract: invalid or conflicting inputs MUST NEVER crash and MUST NEVER
	// be silently swallowed (every adversarial step requires an explicit visible notice, clamp, or fallback
	// plus clean recovery on the next valid step).
	struct Rule4OutcomeContract
	{
		bool isAdversarial = false;
		AdversarialKind kind = AdversarialKind::None;
		bool expectZeroCrash = true;
		bool expectVisibleNoticeClampOrFallback = false;
		bool expectCleanRecoveryNextValidStep = false;
		std::string expectedDiagnosticTag;

		bool operator==(const Rule4OutcomeContract& o) const
		{
			return isAdversarial == o.isAdversarial &&
				kind == o.kind &&
				expectZeroCrash == o.expectZeroCrash &&
				expectVisibleNoticeClampOrFallback == o.expectVisibleNoticeClampOrFallback &&
				expectCleanRecoveryNextValidStep == o.expectCleanRecoveryNextValidStep &&
				expectedDiagnosticTag == o.expectedDiagnosticTag;
		}
		bool operator!=(const Rule4OutcomeContract& o) const { return !(*this == o); }
	};

	struct ChaosTransitionStep
	{
		uint64_t seed = kDefaultCiChaosSeed;
		uint64_t stepIndex = 0;
		TransitionFamily transitionFamily = TransitionFamily::Family1_NonTdAndTdSettings;
		std::string section; // Bracketed section header, e.g. "[vpv]", "[vpv.camera]", "[vprenderer.default]"
		std::string key;
		std::string oldValue;
		std::string newValue;
		ExpectedApplyClass expectedApplyClass = ExpectedApplyClass::Live;
		std::string featureTag;
		Rule4OutcomeContract rule4;

		std::string NormalizedSection() const
		{
			std::string s = TrimAsciiWhitespace(section);
			if (s.size() >= 2u && s.front() == '[' && s.back() == ']')
				s = s.substr(1u, s.size() - 2u);
			return ConfigurationApplyPolicy::NormalizeSection(s);
		}

		std::string FormatKeyDelta() const
		{
			return key + "=" + oldValue + "->" + newValue;
		}

		bool operator==(const ChaosTransitionStep& o) const
		{
			return seed == o.seed &&
				stepIndex == o.stepIndex &&
				transitionFamily == o.transitionFamily &&
				section == o.section &&
				key == o.key &&
				oldValue == o.oldValue &&
				newValue == o.newValue &&
				expectedApplyClass == o.expectedApplyClass &&
				featureTag == o.featureTag &&
				rule4 == o.rule4;
		}
		bool operator!=(const ChaosTransitionStep& o) const { return !(*this == o); }
	};

	namespace JournalCodecDetail
	{
		// Escapes spaces, tabs, '\r', '\n', and '%' inside value fields so single-line journal records remain
		// unambiguously machine-parseable even when values contain spaces (e.g. pipeline_slots_off lists).
		inline std::string EscapeToken(const std::string& raw)
		{
			if (raw.empty())
				return "%00";
			static constexpr char kHex[17] = "0123456789ABCDEF";
			std::string out;
			out.reserve(raw.size());
			for (size_t i = 0; i < raw.size(); ++i)
			{
				const unsigned char c = static_cast<unsigned char>(raw[i]);
				if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '%' || c == '=')
				{
					out.push_back('%');
					out.push_back(kHex[(c >> 4) & 0xFU]);
					out.push_back(kHex[c & 0xFU]);
				}
				else
				{
					out.push_back(static_cast<char>(c));
				}
			}
			return out;
		}

		inline bool UnescapeToken(const std::string& enc, std::string& out)
		{
			if (enc == "%00")
			{
				out.clear();
				return true;
			}
			out.clear();
			out.reserve(enc.size());
			auto hexVal = [](char c, unsigned char& v) -> bool {
				if (c >= '0' && c <= '9') { v = static_cast<unsigned char>(c - '0'); return true; }
				if (c >= 'a' && c <= 'f') { v = static_cast<unsigned char>(10 + (c - 'a')); return true; }
				if (c >= 'A' && c <= 'F') { v = static_cast<unsigned char>(10 + (c - 'A')); return true; }
				return false;
			};
			for (size_t i = 0; i < enc.size(); ++i)
			{
				if (enc[i] == '%')
				{
					if (i + 2u >= enc.size())
						return false;
					unsigned char hi = 0, lo = 0;
					if (!hexVal(enc[i + 1u], hi) || !hexVal(enc[i + 2u], lo))
						return false;
					out.push_back(static_cast<char>((hi << 4) | lo));
					i += 2u;
				}
				else
				{
					out.push_back(enc[i]);
				}
			}
			return true;
		}
	}

	// Compact machine-replayable single-line step formatter:
	//   seed=0x5650565F43484132 step=000000 family=F01_NonTdAndTdSettings section=[vprenderer.default] keyDelta=temporal_detail=off->on apply=Live tag=...
	inline std::string FormatStepJournalLine(const ChaosTransitionStep& step)
	{
		std::ostringstream oss;
		oss << "seed=" << FormatHex64(step.seed)
		    << " step=" << FormatStepIndexFixed(step.stepIndex, 6)
		    << " family=" << TransitionFamilyToken(step.transitionFamily)
		    << " section=" << JournalCodecDetail::EscapeToken(step.section)
		    << " keyDelta=" << step.key << "="
		    << JournalCodecDetail::EscapeToken(step.oldValue) << "->"
		    << JournalCodecDetail::EscapeToken(step.newValue)
		    << " apply=" << ExpectedApplyClassToken(step.expectedApplyClass)
		    << " tag=" << JournalCodecDetail::EscapeToken(step.featureTag);
		if (step.rule4.isAdversarial)
		{
			oss << " advKind=" << AdversarialKindToken(step.rule4.kind)
			    << " rule4=" << (step.rule4.expectZeroCrash ? "1" : "0")
			    << (step.rule4.expectVisibleNoticeClampOrFallback ? "1" : "0")
			    << (step.rule4.expectCleanRecoveryNextValidStep ? "1" : "0")
			    << " diag=" << JournalCodecDetail::EscapeToken(step.rule4.expectedDiagnosticTag);
		}
		return oss.str();
	}

	// Inverse machine-replay parser reconstructing an exact ChaosTransitionStep from FormatStepJournalLine.
	inline bool ParseStepJournalLine(const std::string& line, ChaosTransitionStep& outStep, std::string& outError)
	{
		outStep = ChaosTransitionStep{};
		outError.clear();
		std::istringstream iss(TrimAsciiWhitespace(line));
		std::map<std::string, std::string> fields;
		std::string token;
		while (iss >> token)
		{
			const size_t eq = token.find('=');
			if (eq == std::string::npos)
			{
				outError = "malformed journal field without '=': " + token;
				return false;
			}
			fields[token.substr(0, eq)] = token.substr(eq + 1u);
		}

		for (const char* req : { "seed", "step", "family", "section", "keyDelta", "apply", "tag" })
		{
			if (fields.count(req) == 0u)
			{
				outError = std::string("missing required journal field '") + req + "'";
				return false;
			}
		}

		const SeedParseResult sp = ParseChaosSeedString(fields["seed"]);
		if (!sp.valid)
		{
			outError = "invalid seed in journal: " + sp.diagnostic;
			return false;
		}
		outStep.seed = sp.seed;

		const SeedParseResult stepParsed = ParseChaosSeedString(fields["step"]);
		if (!stepParsed.valid || stepParsed.source != SeedSource::ExplicitDecimal)
		{
			outError = "invalid decimal step index in journal: " + fields["step"];
			return false;
		}
		outStep.stepIndex = stepParsed.seed;

		if (!ParseTransitionFamilyToken(fields["family"], outStep.transitionFamily))
		{
			outError = "unknown transitionFamily token: " + fields["family"];
			return false;
		}

		if (!JournalCodecDetail::UnescapeToken(fields["section"], outStep.section))
		{
			outError = "failed to unescape section token";
			return false;
		}

		const std::string& kd = fields["keyDelta"];
		const size_t eqPos = kd.find('=');
		const size_t arrowPos = (eqPos == std::string::npos) ? std::string::npos : kd.find("->", eqPos + 1u);
		if (eqPos == std::string::npos || arrowPos == std::string::npos)
		{
			outError = "malformed keyDelta (expected key=old->new): " + kd;
			return false;
		}
		outStep.key = kd.substr(0, eqPos);
		if (!JournalCodecDetail::UnescapeToken(kd.substr(eqPos + 1u, arrowPos - (eqPos + 1u)), outStep.oldValue) ||
			!JournalCodecDetail::UnescapeToken(kd.substr(arrowPos + 2u), outStep.newValue))
		{
			outError = "failed to unescape old/new values in keyDelta";
			return false;
		}

		if (!ParseExpectedApplyClassToken(fields["apply"], outStep.expectedApplyClass))
		{
			outError = "unknown expectedApplyClass token: " + fields["apply"];
			return false;
		}

		if (!JournalCodecDetail::UnescapeToken(fields["tag"], outStep.featureTag))
		{
			outError = "failed to unescape tag token";
			return false;
		}

		if (fields.count("advKind") != 0u)
		{
			outStep.rule4.isAdversarial = true;
			if (!ParseAdversarialKindToken(fields["advKind"], outStep.rule4.kind))
			{
				outError = "unknown advKind token: " + fields["advKind"];
				return false;
			}
			const std::string bits = fields.count("rule4") ? fields["rule4"] : std::string();
			if (bits.size() != 3u)
			{
				outError = "malformed rule4 bitmask: " + bits;
				return false;
			}
			outStep.rule4.expectZeroCrash = (bits[0] == '1');
			outStep.rule4.expectVisibleNoticeClampOrFallback = (bits[1] == '1');
			outStep.rule4.expectCleanRecoveryNextValidStep = (bits[2] == '1');
			if (fields.count("diag") != 0u && !JournalCodecDetail::UnescapeToken(fields["diag"], outStep.rule4.expectedDiagnosticTag))
			{
				outError = "failed to unescape diag token";
				return false;
			}
		}
		return true;
	}

	// Ring-buffered + optional full-history transition journal for deterministic crash/breach post-mortems.
	class ChaosStepJournal
	{
	public:
		static constexpr size_t kDefaultRingCapacity = 256u;

		explicit ChaosStepJournal(
			uint64_t seed = kDefaultCiChaosSeed,
			size_t ringCapacity = kDefaultRingCapacity,
			bool keepFullHistory = true)
			: m_seed(seed)
			, m_ringCapacity((std::max)(size_t{ 1 }, ringCapacity))
			, m_keepFullHistory(keepFullHistory)
			, m_ring(m_ringCapacity)
		{
		}

		void Clear(uint64_t newSeed)
		{
			m_seed = newSeed;
			m_ringHead = 0;
			m_ringCount = 0;
			m_totalRecorded = 0;
			m_fullHistory.clear();
		}

		void Record(const ChaosTransitionStep& step)
		{
			m_ring[m_ringHead] = step;
			m_ringHead = (m_ringHead + 1u) % m_ringCapacity;
			if (m_ringCount < m_ringCapacity)
				++m_ringCount;
			if (m_keepFullHistory)
				m_fullHistory.push_back(step);
			++m_totalRecorded;
		}

		uint64_t Seed() const noexcept { return m_seed; }
		size_t RingCapacity() const noexcept { return m_ringCapacity; }
		size_t RingSize() const noexcept { return m_ringCount; }
		uint64_t TotalRecorded() const noexcept { return m_totalRecorded; }
		const std::vector<ChaosTransitionStep>& FullHistory() const noexcept { return m_fullHistory; }

		std::vector<ChaosTransitionStep> RingSnapshot() const
		{
			std::vector<ChaosTransitionStep> out;
			out.reserve(m_ringCount);
			const size_t start = (m_ringCount == m_ringCapacity) ? m_ringHead : 0u;
			for (size_t i = 0; i < m_ringCount; ++i)
			{
				out.push_back(m_ring[(start + i) % m_ringCapacity]);
			}
			return out;
		}

		std::string DumpFailureReport(
			uint64_t failingStepIndex,
			const std::string& failureReason,
			bool includeFullHistory = false,
			const char* testFilter = "ChaosSoakV2") const
		{
			std::ostringstream oss;
			oss << "=== CHAOS SOAK V2 FAILURE JOURNAL DUMP ===\n"
			    << "Reason       : " << failureReason << "\n"
			    << "Seed         : " << FormatHex64(m_seed) << " (" << m_seed << ")\n"
			    << "FailingStep  : " << failingStepIndex << "\n"
			    << "RecordedSteps: " << m_totalRecorded << " (ringSize=" << m_ringCount
			    << "/" << m_ringCapacity << ")\n"
			    << FormatReplayInstructions(m_seed, failingStepIndex, testFilter) << "\n";

			const std::vector<ChaosTransitionStep> ring = RingSnapshot();
			oss << "--- Recent Ring-Buffered Steps (" << ring.size() << ") ---\n";
			for (const ChaosTransitionStep& s : ring)
			{
				if (s.stepIndex <= failingStepIndex)
					oss << FormatStepJournalLine(s) << "\n";
			}

			if (includeFullHistory && m_keepFullHistory)
			{
				oss << "--- Full Step History (" << m_fullHistory.size() << ") ---\n";
				for (const ChaosTransitionStep& s : m_fullHistory)
				{
					if (s.stepIndex <= failingStepIndex)
						oss << FormatStepJournalLine(s) << "\n";
				}
			}
			oss << "=== END CHAOS SOAK V2 FAILURE JOURNAL DUMP ===\n";
			return oss.str();
		}

	private:
		uint64_t m_seed = kDefaultCiChaosSeed;
		size_t m_ringCapacity = kDefaultRingCapacity;
		bool m_keepFullHistory = true;
		std::vector<ChaosTransitionStep> m_ring;
		size_t m_ringHead = 0;
		size_t m_ringCount = 0;
		uint64_t m_totalRecorded = 0;
		std::vector<ChaosTransitionStep> m_fullHistory;
	};

	// =========================================================================
	// 4. Zero-Retired-Key, VpvSchemaKeys & VpvApplyPolicy Cross-Check Validator
	// =========================================================================

	namespace PolicyAndSchemaOracle
	{
		// Retired [led_drive] / [dynamic_drive] keys from MASTER-SETTINGS.md Appendix D (LedDriveConfig.cpp).
		inline bool IsRetiredLedDriveKeyOrValue(const std::string& normSec, const std::string& normKey, const std::string& value, std::string& reason)
		{
			const bool isLedSec = (normSec == "led_drive" ||
				ConfigurationApplyPolicy::HasPrefix(normSec, "led_drive") ||
				normSec == "dynamic_drive" ||
				ConfigurationApplyPolicy::HasPrefix(normSec, "dynamic_drive"));
			if (!isLedSec)
				return false;
			static constexpr const char* kRetiredLedKeys[] = {
				"fade_frames", "fade_min_slope", "fade_min_step", "fade_ms",
				"lead_ms", "led_response_ms", "listen_log", "listen_port",
				"listen_script", "python", "python_drives_port", "python_feed"
			};
			for (const char* rk : kRetiredLedKeys)
			{
				if (normKey == rk)
				{
					reason = "retired [led_drive] key '" + normKey + "' (MASTER-SETTINGS.md Appendix D)";
					return true;
				}
			}
			if (normKey == "command_source" && ConfigFile::NormalizeName(value) == "python")
			{
				reason = "retired [led_drive] choice command_source=python";
				return true;
			}
			return false;
		}

		// Cross-checks RetiredSettings.h (FindKey, FindValue), VpvRetiredKeys.cpp (FindVpvKey, FindVpvGeneralKey),
		// RetiredChoiceNotice.h (RetiredChoice::Find), and retired [led_drive] entries.
		inline bool IsRetiredKeyOrValue(
			const std::string& rawSection,
			const std::string& rawKey,
			const std::string& rawValue,
			std::string& outReason)
		{
			outReason.clear();
			const std::string normSec = ConfigurationApplyPolicy::NormalizeSection(rawSection);
			const std::string normKey = ConfigFile::NormalizeName(rawKey);

			if (const RetiredSettings::Key* k1 = RetiredSettings::FindKey(normKey))
			{
				outReason = RetiredSettings::KeyNote(normSec, *k1);
				return true;
			}
			if (const RetiredSettings::Key* k2 = RetiredSettings::FindVpvKey(normKey))
			{
				outReason = RetiredSettings::KeyNote(normSec, *k2);
				return true;
			}
			if (const RetiredSettings::Key* k3 = RetiredSettings::FindVpvGeneralKey(normKey))
			{
				outReason = RetiredSettings::KeyNote(normSec, *k3);
				return true;
			}
			if (const RetiredSettings::Value* v1 = RetiredSettings::FindValue(normKey, rawValue))
			{
				outReason = RetiredSettings::ValueNote(normSec, *v1);
				return true;
			}
			if (const RetiredChoice::Migration* m1 = RetiredChoice::Find(normKey, rawValue))
			{
				outReason = RetiredChoice::Note(normSec, *m1);
				return true;
			}
			if (IsRetiredLedDriveKeyOrValue(normSec, normKey, rawValue, outReason))
				return true;
			return false;
		}

		// Exact ground-truth apply classification derived directly from VpvApplyPolicy.h and ConfigurationApplyPolicy.h @ 6b25070c4.
		inline ExpectedApplyClass DeriveExpectedApplyClassFromVpvPolicy(
			const std::string& normalizedSection,
			const std::string& normalizedKey,
			TransitionFamily family)
		{
			if (family == TransitionFamily::InvalidBoundary)
				return ExpectedApplyClass::InvalidBoundary;
			if (normalizedSection == "device")
				return ExpectedApplyClass::DeviceRecreate;
			if (normalizedSection == "signal" || normalizedSection == "geometry")
				return ExpectedApplyClass::SignalGeometry;
			if (normalizedSection == "lut.fs")
				return ExpectedApplyClass::Live; // CalibrationLutHost::ReloadPolicy live file hot-reload / transactional probe

			// Family 6 explicitly executes paused-teardown & resume cycles on [vpv] pipeline_slots_off.
			if (family == TransitionFamily::Family6_PipelineSlotsOffPausedTeardown &&
				normalizedSection == "vpv" && normalizedKey == "pipeline_slots_off")
			{
				// Verify VpvApplyPolicy classifies [vpv] pipeline_slots_off as a live section (not a restart/rebuild-only key).
				if (!Vpv::ApplyPolicyDetail::IsVpvRestartKey(normalizedSection, normalizedKey) &&
					!Vpv::ApplyPolicy::IsVpvRendererRebuildKey(normalizedSection, normalizedKey) &&
					Vpv::ApplyPolicyDetail::IsVpvLiveSection(normalizedSection))
				{
					return ExpectedApplyClass::PausedTeardown;
				}
			}

			// 1. OD-05 renderer pipeline/FBO graph rebuild keys (fbo_float32, dejudder_warp_stage).
			if (Vpv::ApplyPolicy::IsVpvRendererRebuildKey(normalizedSection, normalizedKey))
				return ExpectedApplyClass::Rebuild;

			// 2. VpvApplyPolicy restart/rebuild keys ([vpv] pipeline_original_pathway, pipeline_order, etc.).
			if (Vpv::ApplyPolicyDetail::IsVpvRestartKey(normalizedSection, normalizedKey))
				return ExpectedApplyClass::Rebuild;

			// 3. VpvApplyPolicy UI keys ([vpv] activity_toast*).
			if (Vpv::ApplyPolicyDetail::IsVpvInterfaceKey(normalizedSection, normalizedKey))
				return ExpectedApplyClass::Live;

			// 4. VpvApplyPolicy live sections ([vpv], [vpv.camera], [vpv.skeleton], [ambient], [led_drive*], [projector*], [calibration*]).
			if (Vpv::ApplyPolicyDetail::IsVpvLiveSection(normalizedSection))
				return ExpectedApplyClass::Live;

			// 5. Host ConfigurationApplyPolicy fallback wrapped by Vpv::ApplyPolicyDetail::ClassifyChangeFallback.
			const ConfigurationApplyPolicy::Action hostBase = ConfigurationApplyPolicy::ClassifyChange(
				ConfigurationApplyPolicy::Change{ normalizedSection, normalizedKey },
				/*directShowRendererActive=*/false);
			const ConfigurationApplyPolicy::Action effective = Vpv::ApplyPolicyDetail::ClassifyChangeFallback(
				normalizedSection, normalizedKey, hostBase);

			if (effective == ConfigurationApplyPolicy::Action::RestartRenderer ||
				effective == ConfigurationApplyPolicy::Action::RestartCapture)
			{
				return ExpectedApplyClass::Rebuild;
			}
			return ExpectedApplyClass::Live;
		}

		inline bool ValidatePipelineSlotsOffList(const std::string& rawList, std::string& outError)
		{
			std::string token;
			auto checkTok = [&](const std::string& tok) -> bool {
				const std::string norm = ConfigFile::NormalizeName(tok);
				if (norm.empty())
					return true;
				if (PipelineSlots::FromName(norm.c_str()) == PipelineSlots::Id::Count)
				{
					outError = "unknown PipelineSlots token '" + norm + "' in pipeline_slots_off";
					return false;
				}
				return true;
			};
			for (size_t i = 0; i < rawList.size(); ++i)
			{
				const char c = rawList[i];
				if (c == ',' || c == ';' || c == ' ' || c == '\t')
				{
					if (!checkTok(token))
						return false;
					token.clear();
				}
				else
				{
					token.push_back(c);
				}
			}
			return checkTok(token);
		}

		inline bool ValidateVpvCameraKeyAndValue(const std::string& key, const std::string& val, std::string& outError)
		{
			const std::string normVal = ConfigFile::NormalizeName(val);
			if (key == "camera_model_overlay")
			{
				if (normVal == "off" || normVal == "labels" || normVal == "residual" || normVal == "vectors")
					return true;
				outError = "[vpv.camera] invalid camera_model_overlay '" + val + "'";
				return false;
			}
			static constexpr const char* kCamBools[] = {
				"camera_model", "camera_labels_gpu",
				"camera_meas_model_global", "camera_meas_guided_candidate", "camera_meas_narrow_window",
				"camera_meas_e1_skip", "camera_meas_static_gate", "camera_meas_cut_skip",
				"camera_meas_fade_normalised", "camera_meas_flash_bridge", "camera_meas_temporal_seed",
				"camera_meas_tiny_mover_roi",
				"camera_use_grain", "camera_use_detail", "camera_use_dither",
				"camera_use_deband", "camera_use_filler", "camera_use_dejudder", "camera_use_drive",
				"camera_ahead_fit",
				"camera_fit_water_exclude", "camera_fit_dyn_texture", "camera_fit_static_camera"
			};
			bool found = false;
			for (const char* k : kCamBools)
				found = found || (key == k);
			if (!found)
			{
				outError = "[vpv.camera] unknown key '" + key + "'";
				return false;
			}
			if (normVal != "on" && normVal != "off")
			{
				outError = "[vpv.camera] invalid boolean value '" + val + "' for " + key;
				return false;
			}
			return true;
		}

		inline bool ValidateVpvSkeletonKeyAndValue(const std::string& key, const std::string& val, std::string& outError)
		{
			const std::string normVal = ConfigFile::NormalizeName(val);
			if (key == "analysis_lane")
				return (normVal == "off" || normVal == "shadow" || normVal == "on") ||
					(outError = "[vpv.skeleton] invalid analysis_lane '" + val + "'", false);
			if (key == "analysis_lane_chunk_us" || key == "analysis_lane_test_wait_ms")
			{
				int parsed = 0;
				return RendererProfileConfig::ParseInteger(normVal, 0, 4000000, parsed) ||
					(outError = "[vpv.skeleton] invalid integer '" + val + "' for " + key, false);
			}
			if (key == "analysis_lane_deterministic")
				return (normVal == "auto" || normVal == "on" || normVal == "off") ||
					(outError = "[vpv.skeleton] invalid analysis_lane_deterministic '" + val + "'", false);
			if (key == "skeleton_gpu_gap")
				return (normVal == "off" || normVal == "after_render") ||
					(outError = "[vpv.skeleton] invalid skeleton_gpu_gap '" + val + "'", false);
			if (key == "grain_split_storage")
				return (normVal == "full" || normVal == "compact") ||
					(outError = "[vpv.skeleton] invalid grain_split_storage '" + val + "'", false);
			if (key == "lane_tap_source")
				return (normVal == "auto" || normVal == "cpu") ||
					(outError = "[vpv.skeleton] invalid lane_tap_source '" + val + "'", false);
			if (key == "camera_link")
				return (normVal == "off" || normVal == "report") ||
					(outError = "[vpv.skeleton] invalid camera_link '" + val + "'", false);
			if (key == "source_stats_walk")
				return (normVal == "original" || normVal == "lane") ||
					(outError = "[vpv.skeleton] invalid source_stats_walk '" + val + "'", false);
			if (key == "face_detect")
				return (normVal == "off" || normVal == "on") ||
					(outError = "[vpv.skeleton] invalid face_detect '" + val + "'", false);
			outError = "[vpv.skeleton] unknown key '" + key + "'";
			return false;
		}

		inline bool ValidateShaderParamOverride(const std::string& key, const std::string& val, std::string& outError)
		{
			if (key.compare(0, 6, "param_") != 0 || key.size() <= 6u)
			{
				outError = "shader parameter key '" + key + "' must begin with 'param_'";
				return false;
			}
			const std::string name = key.substr(6u);
			const unsigned char c0 = static_cast<unsigned char>(name[0]);
			if (!std::isalpha(c0) && name[0] != '_')
			{
				outError = "invalid shader parameter identifier '" + name + "'";
				return false;
			}
			for (size_t i = 1u; i < name.size(); ++i)
			{
				const unsigned char ci = static_cast<unsigned char>(name[i]);
				if (!std::isalnum(ci) && name[i] != '_')
				{
					outError = "invalid shader parameter identifier '" + name + "'";
					return false;
				}
			}
			const std::string trimmed = ConfigFile::Trim(val);
			if (trimmed.empty())
			{
				outError = "empty shader parameter value for '" + key + "'";
				return false;
			}
			std::istringstream iss(trimmed);
			iss.imbue(std::locale::classic());
			double numeric = 0.0;
			char trailing = '\0';
			if (!(iss >> numeric) || (iss >> trailing) || !std::isfinite(numeric))
			{
				outError = "shader parameter '" + key + "' must be a finite scalar, got '" + val + "'";
				return false;
			}
			return true;
		}

		// Validates valid-step key/value pairs directly against VpvSchemaKeys.h & section validators.
		inline bool ValidateValidStepSchema(const ChaosTransitionStep& step, std::string& outError)
		{
			const std::string sec = step.NormalizedSection();
			const std::string key = ConfigFile::NormalizeName(step.key);
			const std::string& val = step.newValue;

			if (sec == "signal" || sec == "geometry" || sec == "device" || sec == "lut.fs")
				return true;

			if (sec == "vpv.camera")
				return ValidateVpvCameraKeyAndValue(key, val, outError);

			if (sec == "vpv.skeleton")
				return ValidateVpvSkeletonKeyAndValue(key, val, outError);

			if (sec == "shader.standard" || ConfigurationApplyPolicy::HasPrefix(sec, "shader.standard"))
				return ValidateShaderParamOverride(key, val, outError);

			if (sec == "ambient" || sec == "calibration" || ConfigurationApplyPolicy::HasPrefix(sec, "calibration") ||
				sec == "led_drive" || ConfigurationApplyPolicy::HasPrefix(sec, "led_drive") ||
				sec == "projector" || ConfigurationApplyPolicy::HasPrefix(sec, "projector"))
			{
				return !val.empty() || (outError = "empty value in [" + sec + "] " + key, false);
			}

			if (sec == "vpv")
			{
				if (!RendererProfileConfig::ProfileSchemaHooks::IsKnownGlobalKey("vpv", key) &&
					key != "fbo_float32")
				{
					outError = "[vpv] unknown global key '" + key + "' in VpvSchemaKeys.h";
					return false;
				}
				if (key == "activity_toast" || key == "activity_toast_corner" || key == "activity_toast_seconds")
				{
					if (key == "activity_toast")
					{
						VpvActivityToast::Mode m = VpvActivityToast::Mode::Off;
						return VpvActivityToast::ParseMode(val, m) || (outError = "[vpv] invalid activity_toast", false);
					}
					if (key == "activity_toast_corner")
					{
						VpvActivityToast::Corner c = VpvActivityToast::Corner::BottomLeft;
						return VpvActivityToast::ParseCorner(val, c) || (outError = "[vpv] invalid activity_toast_corner", false);
					}
					int s = 0;
					return VpvActivityToast::ParseSeconds(val, s) || (outError = "[vpv] invalid activity_toast_seconds", false);
				}
				if (key == "pipeline_slots_off" && !ValidatePipelineSlotsOffList(val, outError))
					return false;
				const auto vBase = RendererProfileConfig::ProfileSchemaHooks::Validate("base", key, val);
				const auto vIn = RendererProfileConfig::ProfileSchemaHooks::Validate("input", key, val);
				if (vBase != RendererProfileConfig::ProfileSchemaHooks::Verdict::Valid &&
					vIn != RendererProfileConfig::ProfileSchemaHooks::Verdict::Valid)
				{
					outError = "[vpv] VpvSchemaKeys::Validate rejected " + key + "='" + val + "'";
					return false;
				}
				return true;
			}

			// Renderer profile & queue sections ([vprenderer.*], [queue.*]): query VpvSchemaKeys.h directly,
			// falling back to RendererProfileConfig::ValidateProfileSetting / ValidateBaseSetting for upstream host keys.
			const char* kGroups[] = { "input", "motion", "scaling", "viewport", "queue", "base" };
			for (const char* g : kGroups)
			{
				const auto verdict = RendererProfileConfig::ProfileSchemaHooks::Validate(g, key, val);
				if (verdict == RendererProfileConfig::ProfileSchemaHooks::Verdict::Valid)
					return true;
				if (verdict == RendererProfileConfig::ProfileSchemaHooks::Verdict::Invalid)
				{
					outError = "[" + sec + "] VpvSchemaKeys::Validate(" + g + ") rejected " + key + "='" + val + "'";
					return false;
				}
			}

			// Check upstream host profile validator (e.g. calibration_lut_enabled, output_range).
			std::string expected;
			if (ConfigurationApplyPolicy::HasPrefix(sec, "vprenderer.color"))
			{
				if (RendererProfileConfig::ValidateProfileSetting("color", key, val, expected))
					return true;
			}
			if (RendererProfileConfig::ValidateBaseSetting(key, val))
				return true;

			outError = "[" + sec + "] key '" + key + "'='" + val + "' was rejected by both VpvSchemaKeys and RendererProfileConfig";
			return false;
		}
	}

	struct ChaosStepValidator
	{
		static bool ValidateStep(const ChaosTransitionStep& step, std::string& outError)
		{
			outError.clear();
			if (step.section.size() < 3u || step.section.front() != '[' || step.section.back() != ']')
			{
				outError = "step " + std::to_string(step.stepIndex) + ": section '" + step.section + "' must be bracketed '[...]'";
				return false;
			}
			if (step.key.empty())
			{
				outError = "step " + std::to_string(step.stepIndex) + ": empty key";
				return false;
			}
			if (step.oldValue == step.newValue)
			{
				outError = "step " + std::to_string(step.stepIndex) + ": zero-delta transition (" + step.FormatKeyDelta() + ")";
				return false;
			}

			// Guard 1: Zero retired/stale keys or retired choice values on ANY generated step!
			std::string retiredReason;
			if (PolicyAndSchemaOracle::IsRetiredKeyOrValue(step.NormalizedSection(), step.key, step.newValue, retiredReason))
			{
				outError = "step " + std::to_string(step.stepIndex) + ": retired key/value forbidden in Chaos Soak v2 (" + retiredReason + ")";
				return false;
			}
			if (PolicyAndSchemaOracle::IsRetiredKeyOrValue(step.NormalizedSection(), step.key, step.oldValue, retiredReason))
			{
				outError = "step " + std::to_string(step.stepIndex) + ": retired oldValue forbidden in Chaos Soak v2 (" + retiredReason + ")";
				return false;
			}

			// Guard 2: Exact VpvApplyPolicy / ConfigurationApplyPolicy cross-check!
			const ExpectedApplyClass actualPolicyClass = PolicyAndSchemaOracle::DeriveExpectedApplyClassFromVpvPolicy(
				step.NormalizedSection(), ConfigFile::NormalizeName(step.key), step.transitionFamily);
			if (step.expectedApplyClass != actualPolicyClass)
			{
				outError = "step " + std::to_string(step.stepIndex) + " [" + step.NormalizedSection() + "] " + step.key +
					": expectedApplyClass mismatch — step declared '" + ExpectedApplyClassToken(step.expectedApplyClass) +
					"' but VpvApplyPolicy @ 6b25070c4 classifies it as '" + ExpectedApplyClassToken(actualPolicyClass) + "'";
				return false;
			}

			// Guard 3: Adversarial InvalidBoundary Rule-4 non-silent contract vs Valid-step VpvSchemaKeys check.
			if (step.transitionFamily == TransitionFamily::InvalidBoundary)
			{
				if (!step.rule4.isAdversarial || step.rule4.kind == AdversarialKind::None)
				{
					outError = "step " + std::to_string(step.stepIndex) + ": InvalidBoundary step missing adversarial kind";
					return false;
				}
				if (!step.rule4.expectZeroCrash)
				{
					outError = "step " + std::to_string(step.stepIndex) + ": Rule 4 violation — InvalidBoundary must require zero crash";
					return false;
				}
				if (!step.rule4.expectVisibleNoticeClampOrFallback)
				{
					outError = "step " + std::to_string(step.stepIndex) +
						": Rule 4 violation — silent-swallow expectation forbidden; InvalidBoundary must expect explicit visible notice/clamp/fallback";
					return false;
				}
				if (!step.rule4.expectCleanRecoveryNextValidStep)
				{
					outError = "step " + std::to_string(step.stepIndex) +
						": Rule 4 violation — InvalidBoundary must expect clean recovery on the next valid step";
					return false;
				}
				if (step.rule4.expectedDiagnosticTag.empty())
				{
					outError = "step " + std::to_string(step.stepIndex) +
						": Rule 4 violation — InvalidBoundary must carry non-empty expectedDiagnosticTag";
					return false;
				}
				// Verify out-of-range floats and unknown enums genuinely fail VpvSchemaKeys / section schema!
				if (step.rule4.kind == AdversarialKind::OutOfRangeFloat ||
					step.rule4.kind == AdversarialKind::UnknownEnumToken)
				{
					std::string schemaRejectMsg;
					if (PolicyAndSchemaOracle::ValidateValidStepSchema(step, schemaRejectMsg))
					{
						outError = "step " + std::to_string(step.stepIndex) +
							": adversarial OutOfRangeFloat/UnknownEnumToken unexpectedly passed valid schema check (" +
							step.FormatKeyDelta() + ")";
						return false;
					}
				}
				return true;
			}

			if (step.rule4.isAdversarial)
			{
				outError = "step " + std::to_string(step.stepIndex) + ": valid family marked isAdversarial=true";
				return false;
			}

			std::string schemaErr;
			if (!PolicyAndSchemaOracle::ValidateValidStepSchema(step, schemaErr))
			{
				outError = "step " + std::to_string(step.stepIndex) + ": " + schemaErr;
				return false;
			}
			return true;
		}

		static bool ValidateSchedule(const std::vector<ChaosTransitionStep>& steps, std::string& outError)
		{
			outError.clear();
			bool prevWasAdversarial = false;
			uint64_t prevAdvStepIdx = 0;
			for (size_t i = 0; i < steps.size(); ++i)
			{
				if (steps[i].stepIndex != static_cast<uint64_t>(i))
				{
					outError = "non-contiguous stepIndex at position " + std::to_string(i);
					return false;
				}
				if (!ValidateStep(steps[i], outError))
					return false;
				if (prevWasAdversarial)
				{
					if (steps[i].transitionFamily == TransitionFamily::InvalidBoundary)
					{
						outError = "Rule 4 schedule violation: adversarial step " + std::to_string(prevAdvStepIdx) +
							" was not followed by a valid clean-recovery step (got back-to-back InvalidBoundary at step " +
							std::to_string(steps[i].stepIndex) + ")";
						return false;
					}
					prevWasAdversarial = false;
				}
				if (steps[i].transitionFamily == TransitionFamily::InvalidBoundary)
				{
					prevWasAdversarial = true;
					prevAdvStepIdx = steps[i].stepIndex;
				}
			}
			if (prevWasAdversarial)
			{
				outError = "Rule 4 schedule violation: trailing adversarial step " + std::to_string(prevAdvStepIdx) +
					" has no subsequent valid clean-recovery step";
				return false;
			}
			return true;
		}
	};

	// =========================================================================
	// 5. Complete 10-Family + Rule-4 Adversarial Catalogs & Derived Step Bounds
	// =========================================================================

	namespace CatalogDetail
	{
		enum class ValueDomainKind : uint8_t
		{
			DiscreteChoices = 0,
			QuantizedMilliRange = 1,
			PinnedTargetChoice = 2 // Guarantees transitioning INTO specific target token on deck visit
		};

		struct TransitionTemplate
		{
			const char* section;
			const char* key;
			const char* defaultValue;
			ValueDomainKind domainKind;
			std::array<const char*, 8> choices;
			size_t choiceCount;
			int64_t minMilli;
			int64_t maxMilli;
			int64_t stepMilli;
			const char* pinnedTarget;
			const char* featureTag;
		};

		inline TransitionTemplate MakeChoices(
			const char* section,
			const char* key,
			const char* defaultValue,
			std::initializer_list<const char*> list,
			const char* featureTag)
		{
			TransitionTemplate t{};
			t.section = section;
			t.key = key;
			t.defaultValue = defaultValue;
			t.domainKind = ValueDomainKind::DiscreteChoices;
			size_t idx = 0;
			for (const char* item : list)
			{
				if (idx < t.choices.size())
					t.choices[idx++] = item;
			}
			t.choiceCount = idx;
			t.featureTag = featureTag;
			return t;
		}

		inline TransitionTemplate MakeMilliRange(
			const char* section,
			const char* key,
			const char* defaultValue,
			int64_t minMilli,
			int64_t maxMilli,
			int64_t stepMilli,
			const char* featureTag)
		{
			TransitionTemplate t{};
			t.section = section;
			t.key = key;
			t.defaultValue = defaultValue;
			t.domainKind = ValueDomainKind::QuantizedMilliRange;
			t.minMilli = minMilli;
			t.maxMilli = maxMilli;
			t.stepMilli = stepMilli;
			t.featureTag = featureTag;
			return t;
		}

		inline TransitionTemplate MakePinnedTarget(
			const char* section,
			const char* key,
			const char* defaultValue,
			const char* pinnedTarget,
			const char* alternateFallback,
			const char* featureTag)
		{
			TransitionTemplate t{};
			t.section = section;
			t.key = key;
			t.defaultValue = defaultValue;
			t.domainKind = ValueDomainKind::PinnedTargetChoice;
			t.choices[0] = pinnedTarget;
			t.choices[1] = alternateFallback;
			t.choiceCount = 2u;
			t.pinnedTarget = pinnedTarget;
			t.featureTag = featureTag;
			return t;
		}

		// Family 1: Non-TD (Input, Motion, Deband, Grain, Texture Restore, Detail Pulse, Scaling, Colour,
		// Dynamic Drive/LED, Output, Control/System, Developer) + ALL 21 TD v2 keys (6 main + ALL 15 tuning toggles).
		inline const std::vector<TransitionTemplate>& Family1Catalog()
		{
			static const std::vector<TransitionTemplate> kCat = {
				// Input unit
				MakeChoices("[vprenderer.default]", "capture_upload", "auto", { "auto", "render", "early" }, "unit:input:capture_upload"),
				MakeChoices("[vprenderer.default]", "source_range", "auto", { "auto", "full", "limited" }, "unit:input:source_range"),
				MakeChoices("[vprenderer.default]", "source_resolution", "auto", { "auto", "native", "720", "1080" }, "unit:input:source_resolution"),
				MakeChoices("[vprenderer.default]", "latency_mode", "standard", { "standard", "avr_safe", "games", "competitive" }, "unit:input:latency_mode"),
				MakeChoices("[vprenderer.default]", "dv_tunnel_gpu_unpack", "on", { "on", "off" }, "unit:input:dv_tunnel_gpu_unpack"),
				// Motion unit
				MakeMilliRange("[vprenderer.default]", "dejudder_strength", "0.0", 0, 1000, 250, "unit:motion:dejudder_strength"),
				MakeChoices("[vprenderer.default]", "dejudder_even_rates", "whole", { "whole", "whole_and_1001" }, "unit:motion:dejudder_even_rates"),
				MakeChoices("[vprenderer.default]", "optical_flow", "on", { "on", "off" }, "unit:motion:optical_flow"),
				MakeChoices("[vprenderer.default]", "motion_ahead_frames", "4", { "0", "1", "2", "3", "4" }, "unit:motion:motion_ahead_frames"),
				MakeChoices("[vprenderer.default]", "interpolation", "off", { "off", "auto", "always" }, "unit:motion:interpolation"),
				MakeChoices("[vprenderer.default]", "fast_objects", "off", { "off", "on" }, "unit:motion:fast_objects"),
				// Deband unit
				MakeChoices("[vprenderer.default]", "deband_vp", "off", { "off", "auto", "on" }, "unit:deband:deband_vp"),
				MakeChoices("[vprenderer.default]", "deband_vp_grain_guard", "on", { "on", "veto", "off" }, "unit:deband:deband_vp_grain_guard"),
				MakeChoices("[vprenderer.default]", "deband_vp_exclusive", "on", { "on", "off" }, "unit:deband:deband_vp_exclusive"),
				MakeChoices("[vprenderer.default]", "low_bitrate_handling", "auto", { "auto", "off", "on" }, "unit:deband:low_bitrate_handling"),
				// Grain unit
				MakeChoices("[vprenderer.default]", "grain_separation", "off", { "off", "auto", "full", "lean", "minimal" }, "unit:grain:grain_separation"),
				MakeChoices("[vprenderer.default]", "grain_separation_stepdown_share", "12", { "5", "12", "25", "50" }, "unit:grain:grain_separation_stepdown_share"),
				MakeChoices("[vprenderer.default]", "grain_sep_repeat_gate", "auto", { "auto", "off" }, "unit:grain:grain_sep_repeat_gate"),
				// Texture Restore & Detail Pulse units
				MakeChoices("[vprenderer.default]", "texture_restore", "off", { "off", "statistical" }, "unit:texture_restore:texture_restore"),
				MakeMilliRange("[vprenderer.default]", "texture_restore_cap", "1.5", 1000, 2000, 250, "unit:texture_restore:texture_restore_cap"),
				MakeChoices("[vprenderer.default]", "detail_pulse_stabilise", "off", { "off", "on" }, "unit:detail_pulse:detail_pulse_stabilise"),
				MakeMilliRange("[vprenderer.default]", "detail_pulse_cap", "1.35", 1000, 1500, 125, "unit:detail_pulse:detail_pulse_cap"),
				MakeChoices("[vprenderer.default]", "cut_soft_reset", "on", { "on", "off" }, "unit:detail_pulse:cut_soft_reset"),
				// Scaling unit (adaptive_faithful excludes retired 'polar')
				MakeChoices("[vprenderer.default]", "adaptive_downscale", "off", { "off", "on" }, "unit:scaling:adaptive_downscale"),
				MakeChoices("[vprenderer.default]", "adaptive_upscale", "off", { "off", "on" }, "unit:scaling:adaptive_upscale"),
				MakeChoices("[vprenderer.default]", "upscale_route", "off", { "off", "rebased_only", "always_4k" }, "unit:scaling:upscale_route"),
				MakeChoices("[vprenderer.default]", "upscale_sharp", "lanczos3", { "lanczos3", "ewa_lanczossharp", "catmull_rom", "bicubic" }, "unit:scaling:upscale_sharp"),
				MakeChoices("[vprenderer.default]", "adaptive_faithful", "auto", { "auto", "ortho" }, "unit:scaling:adaptive_faithful"),
				MakeChoices("[vprenderer.scaling.default]", "chroma_upscale_vp", "off", { "off", "cfl" }, "unit:scaling:chroma_upscale_vp"),
				// Colour unit (uses live extended_range_more_cases; NEVER retired preserve_extended_range / ambient_adapt)
				MakeChoices("[vprenderer.default]", "extended_range_more_cases", "on", { "on", "off" }, "unit:colour:extended_range_more_cases"),
				MakeChoices("[vprenderer.default]", "sdr_tone_shape", "off", { "off", "knee" }, "unit:colour:sdr_tone_shape"),
				MakeChoices("[vprenderer.default]", "appearance", "off", { "off", "on" }, "unit:colour:appearance"),
				MakeChoices("[vprenderer.default]", "appearance_room", "cinema", { "cinema", "living_low", "living_lit", "auto" }, "unit:colour:appearance_room"),
				MakeChoices("[vprenderer.default]", "hdr10_plus", "off", { "off", "auto" }, "unit:colour:hdr10_plus"),
				MakeChoices("[vprenderer.default]", "dv_tone_mapping", "libplacebo", { "libplacebo", "dolby_style" }, "unit:colour:dv_tone_mapping"),
				MakeChoices("[vprenderer.default]", "dv_trims", "on", { "on", "off" }, "unit:colour:dv_trims"),
				// Dynamic Drive / LED unit (excludes retired 'python' and Appendix D keys)
				MakeChoices("[vprenderer.default]", "intent_black", "off", { "off", "report", "led_protect" }, "unit:led_drive:intent_black"),
				MakeChoices("[led_drive.default]", "enabled", "off", { "off", "on" }, "unit:led_drive:enabled"),
				MakeChoices("[led_drive.default]", "command_source", "none", { "none", "compensate", "internal_script" }, "unit:led_drive:command_source"),
				// Output unit
				MakeChoices("[vprenderer.default]", "output_depth", "auto", { "auto", "8", "10", "12" }, "unit:output:output_depth"),
				MakeChoices("[vprenderer.default]", "temporal_dither", "auto", { "auto", "off", "libplacebo", "sigma_delta" }, "unit:output:temporal_dither"),
				MakeChoices("[vpv]", "dither_need", "off", { "off", "auto" }, "unit:output:dither_need"),
				MakeChoices("[vprenderer.default]", "render_ahead", "off", { "off", "on" }, "unit:output:render_ahead"),
				// Control / System & Developer units
				MakeChoices("[vpv]", "activity_toast", "off", { "off", "brief", "detailed" }, "unit:control:activity_toast"),
				MakeChoices("[queue.normal]", "target_latency_ms", "250", { "0", "80", "200", "250" }, "unit:control:target_latency_ms"),
				MakeChoices("[vprenderer.default]", "intent_display", "off", { "off", "report" }, "unit:developer:intent_display"),
				MakeChoices("[vprenderer.default]", "motion_estimate_ahead_spare", "auto", { "auto", "on", "off" }, "unit:developer:motion_estimate_ahead_spare"),
				// Temporal Detail v2 Main Keys (6)
				MakeChoices("[vprenderer.default]", "temporal_detail", "off", { "off", "shadow", "on" }, "td_main:temporal_detail"),
				MakeChoices("[vprenderer.default]", "td_mode", "cell", { "cell", "strict" }, "td_main:td_mode"),
				MakeChoices("[vprenderer.default]", "td_lookahead_frames", "4", { "4", "6" }, "td_main:td_lookahead_frames"),
				MakeMilliRange("[vprenderer.default]", "td_limit_kappa", "1.0", 1000, 3000, 500, "td_main:td_limit_kappa"),
				MakeChoices("[vprenderer.default]", "td_overlay", "off", { "off", "weights", "maps", "focus", "motion" }, "td_main:td_overlay"),
				MakeChoices("[vprenderer.default]", "td_games_mode", "off", { "off", "on" }, "td_main:td_games_mode"),
				// ALL 15 TD v2 Tuning Toggles from VpvSchemaKeys.h / VpvTdV2Settings.h (1..15)
				MakeChoices("[vprenderer.default]", "td_solver", "active_set", { "active_set", "legacy_clip" }, "td_tune_01:td_solver"),
				MakeChoices("[vprenderer.default]", "td_quality_signal", "aligned_a2e", { "aligned_a2e", "non_block_step", "legacy_block_8px" }, "td_tune_02:td_quality_signal"),
				MakeChoices("[vprenderer.default]", "td_stats_pooling", "band_shrink", { "band_shrink", "two_frame_same_role", "legacy_1x1" }, "td_tune_03:td_stats_pooling"),
				MakeChoices("[vprenderer.default]", "td_anchored_carry", "off", { "off", "on" }, "td_tune_04:td_anchored_carry"),
				MakeChoices("[vprenderer.default]", "td_smooth_warp", "on", { "on", "off" }, "td_tune_05:td_smooth_warp"),
				MakeChoices("[vprenderer.default]", "td_hard_fb_gate", "on", { "on", "off" }, "td_tune_06:td_hard_fb_gate"),
				MakeChoices("[vprenderer.default]", "td_chroma_weights", "independent", { "independent", "reuse_luma" }, "td_tune_07:td_chroma_weights"),
				MakeChoices("[vprenderer.default]", "td_smooth_grain_guard", "on", { "on", "off" }, "td_tune_08:td_smooth_grain_guard"),
				MakeChoices("[vprenderer.default]", "td_subpixel_debias", "off", { "off", "on" }, "td_tune_09:td_subpixel_debias"),
				MakeChoices("[vprenderer.default]", "td_edge_upsample", "off", { "off", "on" }, "td_tune_10:td_edge_upsample"),
				MakeChoices("[vprenderer.default]", "td_neighborhood_clamp", "off", { "off", "on" }, "td_tune_11:td_neighborhood_clamp"),
				MakeChoices("[vprenderer.default]", "td_region_tailoring", "off", { "off", "on" }, "td_tune_12:td_region_tailoring"),
				MakeChoices("[vprenderer.default]", "td_bokeh_match_delta", "off", { "off", "0.125", "0.25", "0.375" }, "td_tune_13:td_bokeh_match_delta"),
				MakeChoices("[vprenderer.default]", "td_region_deband", "off", { "off", "on" }, "td_tune_14:td_region_deband"),
				MakeMilliRange("[vprenderer.default]", "td_h_band_top_sigma", "0.0", 0, 850, 170, "td_tune_15:td_h_band_top_sigma")
			};
			return kCat;
		}

		// Family 2: Live-Reload Hot-Toggles (VpvApplyPolicy Live: [vpv.camera] / camera_ahead_fit, [vpv.skeleton],
		// td_anchored_carry, td_stats_pooling, live profile overrides, live pathway switches).
		inline const std::vector<TransitionTemplate>& Family2Catalog()
		{
			static const std::vector<TransitionTemplate> kCat = {
				MakeChoices("[vpv.camera]", "camera_model", "off", { "off", "on" }, "hot_camera:camera_model"),
				MakeChoices("[vpv.camera]", "camera_ahead_fit", "off", { "off", "on" }, "hot_camera:camera_ahead_fit"),
				MakeChoices("[vpv.camera]", "camera_model_overlay", "off", { "off", "labels", "residual", "vectors" }, "hot_camera:camera_model_overlay"),
				MakeChoices("[vpv.camera]", "camera_labels_gpu", "off", { "off", "on" }, "hot_camera:camera_labels_gpu"),
				MakeChoices("[vpv.camera]", "camera_meas_guided_candidate", "off", { "off", "on" }, "hot_camera:camera_meas_guided_candidate"),
				MakeChoices("[vpv.camera]", "camera_meas_narrow_window", "off", { "off", "on" }, "hot_camera:camera_meas_narrow_window"),
				MakeChoices("[vpv.camera]", "camera_use_detail", "off", { "off", "on" }, "hot_camera:camera_use_detail"),
				MakeChoices("[vpv.camera]", "camera_use_deband", "off", { "off", "on" }, "hot_camera:camera_use_deband"),
				MakeChoices("[vpv.camera]", "camera_use_drive", "off", { "off", "on" }, "hot_camera:camera_use_drive"),
				MakeChoices("[vpv.camera]", "camera_fit_static_camera", "off", { "off", "on" }, "hot_camera:camera_fit_static_camera"),
				MakeChoices("[vpv.skeleton]", "analysis_lane", "off", { "off", "shadow", "on" }, "hot_skeleton:analysis_lane"),
				MakeChoices("[vpv.skeleton]", "skeleton_gpu_gap", "off", { "off", "after_render" }, "hot_skeleton:skeleton_gpu_gap"),
				MakeChoices("[vpv.skeleton]", "grain_split_storage", "compact", { "compact", "full" }, "hot_skeleton:grain_split_storage"),
				MakeChoices("[vpv.skeleton]", "lane_tap_source", "auto", { "auto", "cpu" }, "hot_skeleton:lane_tap_source"),
				MakeChoices("[vpv.skeleton]", "camera_link", "off", { "off", "report" }, "hot_skeleton:camera_link"),
				MakeChoices("[vpv.skeleton]", "source_stats_walk", "original", { "original", "lane" }, "hot_skeleton:source_stats_walk"),
				MakeChoices("[vpv.skeleton]", "face_detect", "off", { "off", "on" }, "hot_skeleton:face_detect"),
				MakeChoices("[vprenderer.default]", "td_anchored_carry", "off", { "off", "on" }, "hot_td_arena:td_anchored_carry"),
				MakeChoices("[vprenderer.default]", "td_stats_pooling", "band_shrink", { "band_shrink", "two_frame_same_role", "legacy_1x1" }, "hot_td_epoch:td_stats_pooling"),
				MakeChoices("[vprenderer.hdr]", "temporal_detail", "off", { "off", "shadow", "on" }, "hot_profile_override:hdr_td"),
				MakeChoices("[vprenderer.cinema]", "deband_vp", "off", { "off", "auto", "on" }, "hot_profile_override:cinema_deband"),
				MakeChoices("[vprenderer.default]", "dv_display_mapping", "vp", { "vp", "original" }, "hot_pathway_live:dv_display_mapping"),
				MakeChoices("[vpv]", "hdr_inference", "vp", { "vp", "original" }, "hot_pathway_live:hdr_inference"),
				MakeChoices("[vprenderer.default]", "capture_path", "gpu", { "gpu", "standard" }, "hot_pathway_live:capture_path"),
				MakeChoices("[vprenderer.default]", "motion_engine", "auto", { "auto", "vp", "smooth_motion" }, "hot_pathway_live:motion_engine")
			};
			return kCat;
		}

		// Family 3: Pipeline-Rebuild Triggers (VpvApplyPolicy Rebuild: OD-05 fbo_float32 & dejudder_warp_stage
		// plus all rebuild/restart-classified pipeline keys in VpvApplyPolicy.h).
		inline const std::vector<TransitionTemplate>& Family3Catalog()
		{
			static const std::vector<TransitionTemplate> kCat = {
				MakeChoices("[vprenderer.default]", "fbo_float32", "auto", { "auto", "on", "off" }, "rebuild_od05:fbo_float32"),
				MakeChoices("[vprenderer.default]", "dejudder_warp_stage", "rendered", { "rendered", "source" }, "rebuild_od05:dejudder_warp_stage"),
				MakeChoices("[vprenderer.cinema]", "fbo_float32", "auto", { "auto", "on", "off" }, "rebuild_od05_profile:fbo_float32"),
				MakeChoices("[vprenderer.cinema]", "dejudder_warp_stage", "rendered", { "rendered", "source" }, "rebuild_od05_profile:dejudder_warp_stage"),
				MakeChoices("[vpv]", "pipeline_entrance_once", "on", { "on", "off" }, "rebuild_vpv:pipeline_entrance_once"),
				MakeChoices("[vpv]", "output_segments_merged", "off", { "off", "on" }, "rebuild_vpv:output_segments_merged"),
				MakeChoices("[vpv]", "frame_analysis_store", "off", { "off", "on" }, "rebuild_vpv:frame_analysis_store"),
				MakeChoices("[vpv]", "resync_event", "off", { "off", "shadow", "on" }, "rebuild_vpv:resync_event"),
				MakeChoices("[vpv]", "entrance_gpu_drain", "off", { "off", "flush", "finish" }, "rebuild_vpv:entrance_gpu_drain"),
				MakeChoices("[vpv]", "pipeline_order", "", { "", "repair.deband > repair.texture_restore", "colour.sdr_tone_shape > colour.appearance" }, "rebuild_vpv:pipeline_order")
			};
			return kCat;
		}

		// Family 4: 4K60-Lean (RealTime4k60: bandRing off at 4K SC-14b, SC-12 F3 Lean Chroma reuse_luma) vs Full TD
		// (off|shadow|on, independent chroma, bandRing on sub-4K, td_lookahead_frames 4<->6, td_overlay modes).
		inline const std::vector<TransitionTemplate>& Family4Catalog()
		{
			static const std::vector<TransitionTemplate> kCat = {
				MakePinnedTarget("[vprenderer.default]", "td_chroma_weights", "independent", "reuse_luma", "independent", "lean_4k60:RealTime4k60_BandRingOff_F3LeanChroma"),
				MakePinnedTarget("[vprenderer.default]", "td_chroma_weights", "independent", "independent", "reuse_luma", "full_td:FullTd_BandRingOn_IndependentChroma"),
				MakePinnedTarget("[vprenderer.default]", "temporal_detail", "off", "on", "shadow", "lean_4k60_vs_full:temporal_detail_on"),
				MakePinnedTarget("[vprenderer.default]", "temporal_detail", "off", "shadow", "off", "lean_4k60_vs_full:temporal_detail_shadow"),
				MakePinnedTarget("[vprenderer.default]", "temporal_detail", "off", "off", "on", "lean_4k60_vs_full:temporal_detail_off"),
				MakeChoices("[vprenderer.default]", "td_lookahead_frames", "4", { "4", "6" }, "lean_4k60_vs_full:td_lookahead_frames"),
				MakePinnedTarget("[vprenderer.default]", "td_overlay", "off", "weights", "off", "lean_4k60_vs_full:td_overlay_weights"),
				MakePinnedTarget("[vprenderer.default]", "td_overlay", "off", "maps", "off", "lean_4k60_vs_full:td_overlay_maps"),
				MakePinnedTarget("[vprenderer.default]", "td_overlay", "off", "focus", "off", "lean_4k60_vs_full:td_overlay_focus"),
				MakePinnedTarget("[vprenderer.default]", "td_overlay", "off", "motion", "off", "lean_4k60_vs_full:td_overlay_motion")
			};
			return kCat;
		}

		// Family 5: pipeline_original_pathway (ADR-0019 Original <-> VP-V toggle; Rebuild per VpvApplyPolicy::IsVpvRestartKey).
		inline const std::vector<TransitionTemplate>& Family5Catalog()
		{
			static const std::vector<TransitionTemplate> kCat = {
				MakePinnedTarget("[vpv]", "pipeline_original_pathway", "off", "on", "off", "adr0019:OriginalPathway_Engage"),
				MakePinnedTarget("[vpv]", "pipeline_original_pathway", "off", "off", "on", "adr0019:OriginalPathway_ReturnToVpv")
			};
			return kCat;
		}

		// Family 6: pipeline_slots_off Paused-Teardown & Resume cycles (every token verified against PipelineSlots.h).
		inline const std::vector<TransitionTemplate>& Family6Catalog()
		{
			static const std::vector<TransitionTemplate> kCat = {
				MakePinnedTarget("[vpv]", "pipeline_slots_off", "", "repair.temporal_detail", "", "paused_teardown:slot_repair.temporal_detail"),
				MakePinnedTarget("[vpv]", "pipeline_slots_off", "", "repair.deband, repair.texture_restore", "", "paused_teardown:slots_repair_deband_texture"),
				MakePinnedTarget("[vpv]", "pipeline_slots_off", "", "motion.estimation, motion.consumers", "", "paused_teardown:slots_motion"),
				MakePinnedTarget("[vpv]", "pipeline_slots_off", "", "scaling.rebase, scaling.route_4k", "", "paused_teardown:slots_scaling"),
				MakePinnedTarget("[vpv]", "pipeline_slots_off", "", "colour.sdr_tone_shape, colour.appearance", "", "paused_teardown:slots_colour"),
				MakePinnedTarget("[vpv]", "pipeline_slots_off", "", "drive.led_measure, drive.led_compensation, drive.projector_control", "", "paused_teardown:slots_dynamic_drive"),
				MakePinnedTarget("[vpv]", "pipeline_slots_off", "", "output.calibration_lut, output.dither", "", "paused_teardown:slots_output"),
				MakePinnedTarget("[vpv]", "pipeline_slots_off", "", "", "repair.temporal_detail", "paused_teardown:resume_all_slots")
			};
			return kCat;
		}

		// Family 7: Display LUT Hot-Reloads ([calibration*], calibration_lut_stage, 3D .cube hot-reload, invalidation,
		// transactional missing/invalid LUT visible-fallback keeping last-good LUT).
		inline const std::vector<TransitionTemplate>& Family7Catalog()
		{
			static const std::vector<TransitionTemplate> kCat = {
				MakeChoices("[vpv]", "calibration_lut_stage", "auto", { "auto", "vp", "libplacebo" }, "lut_hot:calibration_lut_stage"),
				MakeChoices("[calibration]", "lut_size", "33", { "17", "33", "65" }, "lut_hot:calibration_lut_size"),
				MakeChoices("[calibration]", "target_transfer", "bt1886", { "bt1886", "gamma" }, "lut_hot:calibration_target_transfer"),
				MakeChoices("[calibration]", "display_kind", "projector", { "projector", "oled", "lcd", "other" }, "lut_hot:calibration_display_kind"),
				MakePinnedTarget("[lut.fs]", "active_3dlut_file", "identity_17.cube", "non_identity_warm_17.cube", "identity_17.cube", "lut_hot:reload_non_identity_cube"),
				MakePinnedTarget("[lut.fs]", "active_3dlut_file", "identity_17.cube", "rec2020_33.cube", "identity_17.cube", "lut_hot:reload_33cube_invalidation"),
				MakePinnedTarget("[lut.fs]", "active_3dlut_file", "identity_17.cube", "missing_reload_keep_last_good.cube", "non_identity_warm_17.cube", "lut_hot:missing_lut_visible_fallback"),
				MakeChoices("[vprenderer.color.rec709]", "calibration_lut_enabled", "false", { "false", "true" }, "lut_rebuild:color_profile_lut_enable")
			};
			return kCat;
		}

		// Family 8: Standard Shader param_* Overrides (TargetShaderPolicy / VpvStandardShaderSettings; real //!PARAM names).
		inline const std::vector<TransitionTemplate>& Family8Catalog()
		{
			static const std::vector<TransitionTemplate> kCat = {
				MakeChoices("[shader.standard.sigma_delta]", "param_enabled", "1", { "0", "1" }, "shader_param:sigma_delta_enabled"),
				MakeMilliRange("[shader.standard.sigma_delta]", "param_noise_amplitude", "0.15", 0, 500, 125, "shader_param:sigma_delta_noise_amplitude"),
				MakeMilliRange("[shader.standard.sigma_delta]", "param_motion_threshold", "1.0", 500, 8000, 1500, "shader_param:sigma_delta_motion_threshold"),
				MakeMilliRange("[shader.standard.sigma_delta]", "param_match_tolerance", "1.5", 500, 8000, 1500, "shader_param:sigma_delta_match_tolerance"),
				MakeChoices("[shader.standard.sigma_delta]", "param_motion_compensation", "0", { "0", "1" }, "shader_param:sigma_delta_motion_compensation"),
				MakeMilliRange("[shader.standard.ssim_superres]", "param_vp_grain_strength", "0.0", 0, 1000, 500, "shader_param:ssim_superres_grain_strength"),
				MakeMilliRange("[shader.standard.cfl_chroma]", "param_distance_coeff", "2.0", 1000, 4000, 1000, "shader_param:cfl_distance_coeff"),
				MakeMilliRange("[shader.standard.cfl_chroma]", "param_intensity_coeff", "128.0", 64000, 256000, 64000, "shader_param:cfl_intensity_coeff")
			};
			return kCat;
		}

		// Family 9: repeat_render_reuse transitions paired with live setting / LUT / geometry / pathway invalidation probes.
		inline const std::vector<TransitionTemplate>& Family9Catalog()
		{
			static const std::vector<TransitionTemplate> kCat = {
				MakePinnedTarget("[vprenderer.default]", "repeat_render_reuse", "off", "on", "off", "repeat_reuse:arm_on"),
				MakeChoices("[vprenderer.default]", "deband_vp", "off", { "off", "on" }, "repeat_reuse_probe:live_setting_invalidation"),
				MakeChoices("[vpv]", "calibration_lut_stage", "auto", { "auto", "vp", "libplacebo" }, "repeat_reuse_probe:lut_generation_invalidation"),
				MakeChoices("[vprenderer.viewport.default]", "blank_left", "0", { "0", "32", "64" }, "repeat_reuse_probe:geometry_blank_invalidation"),
				MakeChoices("[vprenderer.scaling.default]", "deband_grain", "off", { "off", "on" }, "repeat_reuse_probe:temporal_state_refusal"),
				MakeChoices("[vprenderer.default]", "dv_display_mapping", "vp", { "vp", "original" }, "repeat_reuse_probe:live_pathway_invalidation"),
				MakePinnedTarget("[vprenderer.default]", "repeat_render_reuse", "off", "off", "on", "repeat_reuse:disarm_off")
			};
			return kCat;
		}

		// Family 10: Signal (SDR, HDR10, HDR10+, HLG, Dolby Vision tunnel/LLDV/RPU), Geometry (resolution, aspect ratio,
		// letterbox, pillarbox, asymmetric active-crop, odd target), and D3D11 Device Recreate / Lost-Device transitions.
		inline const std::vector<TransitionTemplate>& Family10Catalog()
		{
			static const std::vector<TransitionTemplate> kCat = {
				// Signal EOTF / dynamic metadata / container modes (boot state distinct from all 8 targets so Pass 1 hits 100% as newValue)
				MakePinnedTarget("[signal]", "video_signal_mode", "HDMI_COLD_BOOT_1080p60", "SDR_BT709_P010_1080p24", "HDR10_PQ_BT2020_P010_2160p24", "signal:SDR"),
				MakePinnedTarget("[signal]", "video_signal_mode", "HDMI_COLD_BOOT_1080p60", "HDR10_PQ_BT2020_P010_2160p24", "SDR_BT709_P010_1080p24", "signal:HDR10"),
				MakePinnedTarget("[signal]", "video_signal_mode", "HDMI_COLD_BOOT_1080p60", "HDR10_PLUS_ST2094_40_P010_2160p24", "HDR10_PQ_BT2020_P010_2160p24", "signal:HDR10_PLUS"),
				MakePinnedTarget("[signal]", "video_signal_mode", "HDMI_COLD_BOOT_1080p60", "HLG_BT2020_P210_2160p50", "SDR_BT709_P010_1080p24", "signal:HLG"),
				MakePinnedTarget("[signal]", "video_signal_mode", "HDMI_COLD_BOOT_1080p60", "DV_TUNNEL_R210_1080p24_L1L2L8", "SDR_BT709_P010_1080p24", "signal:DV_TUNNEL"),
				MakePinnedTarget("[signal]", "video_signal_mode", "HDMI_COLD_BOOT_1080p60", "DV_LLDV_BT2020_P010_2160p24", "HDR10_PQ_BT2020_P010_2160p24", "signal:DV_LLDV"),
				MakePinnedTarget("[signal]", "video_signal_mode", "HDMI_COLD_BOOT_1080p60", "DV_RPU_PROFILE8_P010_2160p24", "HDR10_PQ_BT2020_P010_2160p24", "signal:DV_RPU"),
				MakePinnedTarget("[signal]", "video_signal_mode", "HDMI_COLD_BOOT_1080p60", "RGB_12BIT_R12L_1080p60", "SDR_BT709_P010_1080p24", "signal:RGB_12BIT_R12L"),
				// Resolution / aspect-ratio / letterbox / pillarbox / asymmetric active-crop
				MakePinnedTarget("[geometry]", "active_raster_crop", "WindowBoot_1920x1080", "Full16x9_1920x1080", "Uhd16x9_3840x2160_60Hz", "geometry:Full16x9"),
				MakePinnedTarget("[geometry]", "active_raster_crop", "WindowBoot_1920x1080", "Uhd16x9_3840x2160_60Hz", "Full16x9_1920x1080", "geometry:Uhd4k60"),
				MakePinnedTarget("[geometry]", "active_raster_crop", "WindowBoot_1920x1080", "Scope239_Letterbox_Top140_Bot140", "Full16x9_1920x1080", "geometry:Letterbox_Scope239"),
				MakePinnedTarget("[geometry]", "active_raster_crop", "WindowBoot_1920x1080", "Pillarbox43_Left240_Right240", "Full16x9_1920x1080", "geometry:Pillarbox_43"),
				MakePinnedTarget("[geometry]", "active_raster_crop", "WindowBoot_1920x1080", "AsymmetricCrop_Top36_Bot144_Left24_Right56", "Full16x9_1920x1080", "geometry:AsymmetricActiveCrop"),
				MakePinnedTarget("[geometry]", "active_raster_crop", "WindowBoot_1920x1080", "OddTargetWindow_2561x1441", "Full16x9_1920x1080", "geometry:OddTargetWindow"),
				// D3D11 device-recreate / lost-device recovery
				MakePinnedTarget("[device]", "d3d11_device_state", "Healthy_Gen0", "DeviceLost_DXGI_ERROR_DEVICE_REMOVED_Recover", "AdapterSwapchainRecreate_GenNext", "device:D3D11_DeviceLost"),
				MakePinnedTarget("[device]", "d3d11_device_state", "Healthy_Gen0", "DeviceReset_DXGI_ERROR_DEVICE_RESET_Recover", "Healthy_Gen0", "device:D3D11_DeviceReset"),
				MakePinnedTarget("[device]", "d3d11_device_state", "Healthy_Gen0", "AdapterSwapchainRecreate_GenNext", "Healthy_Gen0", "device:D3D11_SwapchainRecreate")
			};
			return kCat;
		}

		inline const std::vector<TransitionTemplate>& CatalogForFamily(TransitionFamily f)
		{
			switch (f)
			{
			case TransitionFamily::Family1_NonTdAndTdSettings: return Family1Catalog();
			case TransitionFamily::Family2_LiveReloadHotToggles: return Family2Catalog();
			case TransitionFamily::Family3_PipelineRebuildTriggers: return Family3Catalog();
			case TransitionFamily::Family4_Lean4k60VsFullTd: return Family4Catalog();
			case TransitionFamily::Family5_OriginalPathwayToggle: return Family5Catalog();
			case TransitionFamily::Family6_PipelineSlotsOffPausedTeardown: return Family6Catalog();
			case TransitionFamily::Family7_DisplayLutHotReload: return Family7Catalog();
			case TransitionFamily::Family8_StandardShaderParamOverrides: return Family8Catalog();
			case TransitionFamily::Family9_RepeatRenderReuseProbes: return Family9Catalog();
			case TransitionFamily::Family10_SignalGeometryAndDevice: return Family10Catalog();
			case TransitionFamily::InvalidBoundary: break;
			}
			return Family1Catalog();
		}

		struct AdversarialTemplate
		{
			const char* section;
			const char* key;
			const char* defaultOldValue;
			const char* badValue;
			AdversarialKind kind;
			const char* featureTag;
			const char* expectedDiagnosticTag;
		};

		// Rule-4 Adversarial Invalid-Combo & Edge-Combo Lane covering all 4 mandated fault classes:
		//   1. Out-of-range floats / malformed numbers
		//   2. Unknown enum tokens
		//   3. Conflicting TD / Original / pipeline_slots_off / competitive combinations
		//   4. Invalid / missing / corrupt LUT paths
		inline const std::vector<AdversarialTemplate>& AdversarialCatalog()
		{
			static const std::vector<AdversarialTemplate> kAdv = {
				// 1. Out-of-range floats
				{ "[vprenderer.default]", "td_limit_kappa", "1.0", "9.75", AdversarialKind::OutOfRangeFloat,
					"adv_float:td_limit_kappa_above_max", "schema_reject:td_limit_kappa_gt_3.0_retain_base" },
				{ "[vprenderer.default]", "td_limit_kappa", "1.0", "0.25", AdversarialKind::OutOfRangeFloat,
					"adv_float:td_limit_kappa_below_min", "schema_reject:td_limit_kappa_lt_1.0_retain_base" },
				{ "[vprenderer.default]", "td_limit_kappa", "1.0", "3/2", AdversarialKind::OutOfRangeFloat,
					"adv_float:td_limit_kappa_fraction_syntax", "schema_reject:td_limit_kappa_fraction_forbidden" },
				{ "[vprenderer.default]", "td_h_band_top_sigma", "0.0", "1.0", AdversarialKind::OutOfRangeFloat,
					"adv_float:td_h_band_top_sigma_at_exclusive_1.0", "schema_reject:td_h_band_top_sigma_ge_1.0_retain_base" },
				{ "[vprenderer.default]", "dejudder_strength", "0.0", "-0.5", AdversarialKind::OutOfRangeFloat,
					"adv_float:dejudder_strength_negative", "schema_reject:dejudder_strength_lt_0.0_retain_base" },
				{ "[vprenderer.default]", "detail_pulse_cap", "1.35", "2.5", AdversarialKind::OutOfRangeFloat,
					"adv_float:detail_pulse_cap_above_1.5", "schema_reject:detail_pulse_cap_gt_1.5_retain_base" },
				{ "[shader.standard.sigma_delta]", "param_noise_amplitude", "0.15", "not_a_number", AdversarialKind::OutOfRangeFloat,
					"adv_float:shader_param_non_finite", "shader_param_reject:non_finite_scalar_visible_error" },
				// 2. Unknown enum tokens
				{ "[vprenderer.default]", "temporal_detail", "off", "ultra_magic", AdversarialKind::UnknownEnumToken,
					"adv_enum:temporal_detail_unknown", "invalid_choice_notice:temporal_detail_retain_base" },
				{ "[vprenderer.default]", "td_solver", "active_set", "neural_qp", AdversarialKind::UnknownEnumToken,
					"adv_enum:td_solver_unknown", "invalid_choice_notice:td_solver_retain_base" },
				{ "[vprenderer.default]", "latency_mode", "standard", "zero_lag_turbo", AdversarialKind::UnknownEnumToken,
					"adv_enum:latency_mode_unknown", "invalid_choice_notice:latency_mode_retain_base" },
				{ "[vpv.camera]", "camera_model_overlay", "off", "heatmap_3d", AdversarialKind::UnknownEnumToken,
					"adv_enum:camera_model_overlay_unknown", "fallback:camera_settings_invalid_overlay_keep_default" },
				{ "[vpv.skeleton]", "analysis_lane", "off", "turbo", AdversarialKind::UnknownEnumToken,
					"adv_enum:skeleton_analysis_lane_unknown", "fallback:skeleton_settings_invalid_analysis_lane" },
				// 3. Conflicting TD / Original / pipeline_slots_off / competitive combinations
				{ "[vprenderer.default]", "td_combo_conflict", "clean", "latency_mode=competitive+td_games_mode=on", AdversarialKind::ConflictingCombination,
					"adv_conflict:competitive_refuses_td_games_mode", "visible_fallback:td_games_mode_refused_in_competitive" },
				{ "[vpv]", "pathway_td_conflict", "clean", "pipeline_original_pathway=on+temporal_detail=on", AdversarialKind::ConflictingCombination,
					"adv_conflict:original_pathway_forces_td_off", "visible_override:original_pathway_forces_temporal_detail_off" },
				{ "[vpv]", "slots_off_td_conflict", "clean", "pipeline_slots_off=repair.temporal_detail+temporal_detail=on", AdversarialKind::ConflictingCombination,
					"adv_conflict:slot_off_overrides_td_on", "visible_status:temporal_detail_inactive_slot_switched_off" },
				{ "[vpv.camera]", "camera_inert_conflict", "clean", "camera_model=off+camera_ahead_fit=on", AdversarialKind::ConflictingCombination,
					"adv_conflict:camera_ahead_fit_inert_without_camera_model", "visible_fallback:camera_model_off_subswitches_inert" },
				// 4. Invalid LUT paths & corrupt .cube files
				{ "[lut.fs]", "active_3dlut_file", "identity_17.cube", "Z:\\nonexistent\\missing_3dlut.cube", AdversarialKind::InvalidLutPath,
					"adv_lut:missing_cube_path", "visible_fallback:Active_(reload_rejected:_file_not_found)_keep_last_good" },
				{ "[lut.fs]", "active_3dlut_file", "identity_17.cube", "corrupt_lut_3d_size_0_nan.cube", AdversarialKind::InvalidLutPath,
					"adv_lut:corrupt_cube_payload", "visible_fallback:Active_(VP_stage;_reload_rejected:_parse_error)_keep_last_good" }
			};
			return kAdv;
		}
	}

	// -------------------------------------------------------------------------
	// Mathematically Derived Step Budget Bounds (Rule 1 — Zero Magic Numbers)
	// -------------------------------------------------------------------------
	// 1. Classical IID Uniform Coupon-Collector Upper Bound:
	//    For N equiprobable items drawn IID with replacement, by the union bound over N items:
	//      P(miss any item after B steps) <= N * (1 - 1/N)^B <= N * exp(-B / N).
	//    Setting N * exp(-B / N) <= failureProbEpsilon gives:
	//      B_coupon(N, eps) = ceil(N * ln(N / eps)).
	inline size_t DeriveIidCouponCollectorStepBound(size_t numCoupons, double failureProbEpsilon = 1e-6)
	{
		if (numCoupons <= 1u)
			return numCoupons;
		const double n = static_cast<double>(numCoupons);
		const double eps = (std::max)(1e-15, (std::min)(0.5, failureProbEpsilon));
		return static_cast<size_t>(std::ceil(n * std::log(n / eps)));
	}

	// 2. Exact Stratified Fisher-Yates Epoch Reachability Bound (Probability = 1.0 across ALL 2^64 seeds):
	//    - Each valid family epoch of length F = kValidTransitionFamilyCount (10) visits a fresh Fisher-Yates
	//      permutation of all 10 families {1..10}, so every family executes EXACTLY once per epoch.
	//    - Within each family f, its catalog deck of size M_f advances through Fisher-Yates permutations without
	//      replacement before reshuffling, so every catalog item in family f executes at least once within M_f epochs.
	//    - Therefore, after K_valid = max_{1 <= f <= 10} M_f epochs, EVERY family and EVERY catalog item across
	//      all 10 families is mathematically guaranteed (0% miss probability for EVERY seed) to be visited in:
	//        B_valid = F * max_{1 <= f <= 10} M_f  valid steps!
	inline size_t MaxFamilyCatalogSize()
	{
		size_t maxSize = 0;
		for (uint8_t id = 1; id <= static_cast<uint8_t>(kValidTransitionFamilyCount); ++id)
		{
			const size_t sz = CatalogDetail::CatalogForFamily(static_cast<TransitionFamily>(id)).size();
			maxSize = (std::max)(maxSize, sz);
		}
		return maxSize;
	}

	inline size_t TotalValidCatalogItems()
	{
		size_t sum = 0;
		for (uint8_t id = 1; id <= static_cast<uint8_t>(kValidTransitionFamilyCount); ++id)
			sum += CatalogDetail::CatalogForFamily(static_cast<TransitionFamily>(id)).size();
		return sum;
	}

	inline size_t DerivedValidOnlyReachabilityStepBound()
	{
		return kValidTransitionFamilyCount * MaxFamilyCatalogSize();
	}

	// 3. Interleaved Valid + Rule-4 Adversarial Reachability Step Bound:
	//    When adversarial injection is enabled, each epoch emits F = 10 permuted valid family steps plus 1 permuted
	//    adversarial InvalidBoundary probe placed strictly inside [0, F - 1) so the final step of every epoch is ALWAYS
	//    a valid step (guaranteeing zero back-to-back adversarial steps across epoch boundaries AND guaranteeing a valid
	//    clean-recovery step after the last adversarial probe!).
	//    Total steps per interleaved epoch = F + 1 = 11.
	//    Required epochs to cover 100% of valid items (M_max) AND 100% of adversarial items (A = |AdversarialCatalog|):
	//      K_full = max(M_max, A),   B_full = (F + 1) * max(M_max, A).
	inline size_t DerivedFullReachabilityStepBound()
	{
		const size_t kEpochs = (std::max)(MaxFamilyCatalogSize(), CatalogDetail::AdversarialCatalog().size());
		return (kValidTransitionFamilyCount + 1u) * kEpochs;
	}

	// =========================================================================
	// 6. ChaosSoakV2Generator — Deterministic Stateful Schedule & Replay Engine
	// =========================================================================

	struct GeneratorOptions
	{
		uint64_t seed = kDefaultCiChaosSeed;
		bool includeAdversarial = true;
		size_t journalRingCapacity = ChaosStepJournal::kDefaultRingCapacity;
		bool keepFullJournalHistory = true;
	};

	class ChaosSoakV2Generator
	{
	public:
		explicit ChaosSoakV2Generator(const GeneratorOptions& options = GeneratorOptions{})
			: m_options(options)
			, m_rng(options.seed)
			, m_journal(options.seed, options.journalRingCapacity, options.keepFullJournalHistory)
		{
			Reset(options.seed);
		}

		void Reset(uint64_t newSeed)
		{
			m_options.seed = newSeed;
			m_rng.Reseed(newSeed);
			m_stepIndex = 0;
			m_journal.Clear(newSeed);
			m_liveState.clear();
			m_visitedNewValues.clear();
			m_epochBuffer.clear();
			m_epochCursor = 0;

			// Seed initial live state map from every catalog item's documented default so step deltas always
			// carry exact key=old->new transitions from the active configuration state.
			for (uint8_t fId = 1; fId <= static_cast<uint8_t>(kValidTransitionFamilyCount); ++fId)
			{
				const auto& cat = CatalogDetail::CatalogForFamily(static_cast<TransitionFamily>(fId));
				for (const auto& item : cat)
				{
					auto& secMap = m_liveState[item.section];
					if (secMap.find(item.key) == secMap.end())
						secMap[item.key] = item.defaultValue;
				}
			}
			for (const auto& adv : CatalogDetail::AdversarialCatalog())
			{
				auto& secMap = m_liveState[adv.section];
				if (secMap.find(adv.key) == secMap.end())
					secMap[adv.key] = adv.defaultOldValue;
			}

			// Initialize per-family Fisher-Yates permutation decks.
			for (size_t fIdx = 0; fIdx < kValidTransitionFamilyCount; ++fIdx)
			{
				const TransitionFamily fam = static_cast<TransitionFamily>(fIdx + 1u);
				const size_t sz = CatalogDetail::CatalogForFamily(fam).size();
				m_familyDecks[fIdx].resize(sz);
				for (size_t i = 0; i < sz; ++i)
					m_familyDecks[fIdx][i] = i;
				m_rng.Shuffle(m_familyDecks[fIdx]);
				m_familyDeckPos[fIdx] = 0u;
			}

			const size_t advSz = CatalogDetail::AdversarialCatalog().size();
			m_advDeck.resize(advSz);
			for (size_t i = 0; i < advSz; ++i)
				m_advDeck[i] = i;
			m_rng.Shuffle(m_advDeck);
			m_advDeckPos = 0u;
		}

		uint64_t Seed() const noexcept { return m_options.seed; }
		uint64_t NextStepIndex() const noexcept { return m_stepIndex; }
		const ChaosStepJournal& Journal() const noexcept { return m_journal; }

		ChaosTransitionStep NextStep()
		{
			if (m_epochCursor >= m_epochBuffer.size())
				RefillEpochBuffer();

			const EpochSlot slot = m_epochBuffer[m_epochCursor++];
			ChaosTransitionStep step = slot.isAdversarial
				? BuildAdversarialStep()
				: BuildValidFamilyStep(slot.family);

			m_journal.Record(step);
			++m_stepIndex;
			return step;
		}

		std::vector<ChaosTransitionStep> GenerateSchedule(size_t stepCount)
		{
			std::vector<ChaosTransitionStep> out;
			out.reserve(stepCount);
			for (size_t i = 0; i < stepCount; ++i)
				out.push_back(NextStep());
			return out;
		}

		// Deterministic fast-forward replay from fresh seed up to and including targetStepIndex.
		static std::vector<ChaosTransitionStep> ReplayUpToStep(
			uint64_t seed,
			uint64_t targetStepIndex,
			bool includeAdversarial = true)
		{
			GeneratorOptions opt;
			opt.seed = seed;
			opt.includeAdversarial = includeAdversarial;
			ChaosSoakV2Generator gen(opt);
			return gen.GenerateSchedule(static_cast<size_t>(targetStepIndex) + 1u);
		}

	private:
		struct EpochSlot
		{
			bool isAdversarial = false;
			TransitionFamily family = TransitionFamily::Family1_NonTdAndTdSettings;
		};

		void RefillEpochBuffer()
		{
			m_epochBuffer.clear();
			m_epochCursor = 0;

			std::array<TransitionFamily, kValidTransitionFamilyCount> families = { {
				TransitionFamily::Family1_NonTdAndTdSettings,
				TransitionFamily::Family2_LiveReloadHotToggles,
				TransitionFamily::Family3_PipelineRebuildTriggers,
				TransitionFamily::Family4_Lean4k60VsFullTd,
				TransitionFamily::Family5_OriginalPathwayToggle,
				TransitionFamily::Family6_PipelineSlotsOffPausedTeardown,
				TransitionFamily::Family7_DisplayLutHotReload,
				TransitionFamily::Family8_StandardShaderParamOverrides,
				TransitionFamily::Family9_RepeatRenderReuseProbes,
				TransitionFamily::Family10_SignalGeometryAndDevice
			} };
			m_rng.Shuffle(families);

			if (!m_options.includeAdversarial)
			{
				m_epochBuffer.reserve(kValidTransitionFamilyCount);
				for (TransitionFamily f : families)
					m_epochBuffer.push_back(EpochSlot{ false, f });
				return;
			}

			// Place 1 adversarial InvalidBoundary probe at a seeded slot in [0, F - 1] BEFORE the final valid slot,
			// so every epoch ends with at least 1 valid step (preventing back-to-back adversarial steps across
			// epoch boundaries AND guaranteeing a valid clean-recovery step at the end of any full-epoch schedule!).
			const size_t advInsertPos = static_cast<size_t>(
				m_rng.NextBounded(static_cast<uint64_t>(kValidTransitionFamilyCount)));
			m_epochBuffer.reserve(kValidTransitionFamilyCount + 1u);
			for (size_t i = 0; i < kValidTransitionFamilyCount; ++i)
			{
				if (i == advInsertPos)
					m_epochBuffer.push_back(EpochSlot{ true, TransitionFamily::InvalidBoundary });
				m_epochBuffer.push_back(EpochSlot{ false, families[i] });
			}
		}

		size_t DrawFamilyItemIndex(TransitionFamily fam)
		{
			const size_t fIdx = static_cast<size_t>(fam) - 1u;
			auto& deck = m_familyDecks[fIdx];
			if (m_familyDeckPos[fIdx] >= deck.size())
			{
				m_rng.Shuffle(deck);
				m_familyDeckPos[fIdx] = 0u;
			}
			return deck[m_familyDeckPos[fIdx]++];
		}

		size_t DrawAdversarialIndex()
		{
			if (m_advDeckPos >= m_advDeck.size())
			{
				m_rng.Shuffle(m_advDeck);
				m_advDeckPos = 0u;
			}
			return m_advDeck[m_advDeckPos++];
		}

		ChaosTransitionStep BuildValidFamilyStep(TransitionFamily fam)
		{
			const auto& catalog = CatalogDetail::CatalogForFamily(fam);
			const size_t itemIdx = DrawFamilyItemIndex(fam);
			const CatalogDetail::TransitionTemplate& tmpl = catalog[itemIdx];

			std::string& curVal = m_liveState[tmpl.section][tmpl.key];
			const std::string oldVal = curVal;
			std::string nextVal;

			if (tmpl.domainKind == CatalogDetail::ValueDomainKind::PinnedTargetChoice)
			{
				if (oldVal != tmpl.pinnedTarget)
					nextVal = tmpl.pinnedTarget;
				else
					nextVal = tmpl.choices[1];
			}
			else if (tmpl.domainKind == CatalogDetail::ValueDomainKind::QuantizedMilliRange)
			{
				const uint64_t numTicks = static_cast<uint64_t>((tmpl.maxMilli - tmpl.minMilli) / tmpl.stepMilli) + 1ULL;
				int64_t picked = m_rng.NextQuantizedMilli(tmpl.minMilli, tmpl.maxMilli, tmpl.stepMilli);
				nextVal = FormatQuantizedMilli(picked);
				if (nextVal == oldVal && numTicks > 1ULL)
				{
					// Deterministic non-equal step offset by 1 + bounded(numTicks - 1).
					const uint64_t curIdx = static_cast<uint64_t>((picked - tmpl.minMilli) / tmpl.stepMilli);
					const uint64_t delta = 1ULL + m_rng.NextBounded(numTicks - 1ULL);
					const uint64_t altIdx = (curIdx + delta) % numTicks;
					picked = tmpl.minMilli + static_cast<int64_t>(altIdx) * tmpl.stepMilli;
					nextVal = FormatQuantizedMilli(picked);
				}
			}
			else
			{
				// DiscreteChoices: prioritize unvisited choices != oldVal uniformly via Lemire draw so every
				// choice token is reached in minimum visits before free uniform non-repeating walk resumes.
				const auto& seenSet = m_visitedNewValues[tmpl.section][tmpl.key];
				std::vector<const char*> unvisited;
				std::vector<const char*> allOther;
				unvisited.reserve(tmpl.choiceCount);
				allOther.reserve(tmpl.choiceCount);
				for (size_t i = 0; i < tmpl.choiceCount; ++i)
				{
					if (oldVal != tmpl.choices[i])
					{
						allOther.push_back(tmpl.choices[i]);
						if (seenSet.count(tmpl.choices[i]) == 0u)
							unvisited.push_back(tmpl.choices[i]);
					}
				}
				const std::vector<const char*>& pool = !unvisited.empty() ? unvisited : allOther;
				if (pool.empty())
					nextVal = tmpl.choices[0];
				else
					nextVal = pool[static_cast<size_t>(m_rng.NextBounded(static_cast<uint64_t>(pool.size())))];
			}

			curVal = nextVal;
			m_visitedNewValues[tmpl.section][tmpl.key].insert(nextVal);

			ChaosTransitionStep step;
			step.seed = m_options.seed;
			step.stepIndex = m_stepIndex;
			step.transitionFamily = fam;
			step.section = tmpl.section;
			step.key = tmpl.key;
			step.oldValue = oldVal;
			step.newValue = nextVal;
			step.featureTag = tmpl.featureTag;
			step.expectedApplyClass = PolicyAndSchemaOracle::DeriveExpectedApplyClassFromVpvPolicy(
				step.NormalizedSection(), ConfigFile::NormalizeName(step.key), fam);
			return step;
		}

		ChaosTransitionStep BuildAdversarialStep()
		{
			const auto& advCat = CatalogDetail::AdversarialCatalog();
			const CatalogDetail::AdversarialTemplate& tmpl = advCat[DrawAdversarialIndex()];

			// Note: Rule 4 rejection / clamp / visible fallback preserves last-good m_liveState[section][key]!
			const std::string& preservedVal = m_liveState[tmpl.section][tmpl.key];

			ChaosTransitionStep step;
			step.seed = m_options.seed;
			step.stepIndex = m_stepIndex;
			step.transitionFamily = TransitionFamily::InvalidBoundary;
			step.section = tmpl.section;
			step.key = tmpl.key;
			step.oldValue = preservedVal;
			step.newValue = tmpl.badValue;
			step.expectedApplyClass = ExpectedApplyClass::InvalidBoundary;
			step.featureTag = tmpl.featureTag;
			step.rule4.isAdversarial = true;
			step.rule4.kind = tmpl.kind;
			step.rule4.expectZeroCrash = true;
			step.rule4.expectVisibleNoticeClampOrFallback = true;
			step.rule4.expectCleanRecoveryNextValidStep = true;
			step.rule4.expectedDiagnosticTag = tmpl.expectedDiagnosticTag;
			return step;
		}

		GeneratorOptions m_options;
		Xoshiro256StarStar m_rng;
		uint64_t m_stepIndex = 0;
		ChaosStepJournal m_journal;
		std::map<std::string, std::map<std::string, std::string>> m_liveState;
		std::map<std::string, std::map<std::string, std::set<std::string>>> m_visitedNewValues;
		std::array<std::vector<size_t>, kValidTransitionFamilyCount> m_familyDecks;
		std::array<size_t, kValidTransitionFamilyCount> m_familyDeckPos{};
		std::vector<size_t> m_advDeck;
		size_t m_advDeckPos = 0;
		std::vector<EpochSlot> m_epochBuffer;
		size_t m_epochCursor = 0;
	};
}
