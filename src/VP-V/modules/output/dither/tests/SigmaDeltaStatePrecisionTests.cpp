// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-CAMERA-ACQUIRE part 3 (red tests; spec p3-audit/p-camera-acquire-spec.md "Textures"): the sigma-delta's PREV / PREV_NEXT
// (the last presented input value x = src.rgb * in_scale, in output codes WITH its fraction, BTB/WTW so possibly < 0 or > code_max)
// and LQPREV (quarter-res luma .r, coarse luma .b in 8-bit units, VALID_TAG .g, pair flag .a) are compared against thresholds
// whose floors are 0 (motion_threshold) and 0.1 8-bit code (match_tolerance). fp16 rounds them; rgba32f stores them exactly.
//   * Fp16StateBreaksTheZeroThresholdGate: DERIVATION test (passes on any code): a CPU model of carried()'s motion gate and the
//     exact fp16 round-off over the whole 10-bit code range with BTB/WTW margins; it documents why the format had to change.
//   * ShaderStateTexturesAreFloat32: the red test (fails at 6d216ca55, where the three are rgba16f).
//   * LqprevTagValuesAreExactInFp16AndFp32: negative control (the tag / flag logic is unaffected by the format change).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/tests/SettingsTestSupport.h>

#include <cfenv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <sstream>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		const char* const kSigmaDeltaShader = "shaders\\Temporal sigma-delta.glsl";

		// IEEE 754 binary16 storage, model 1 (arithmetic): the value nearest to x on the binade's grid, ties to even. A finite |x| in
		// [2^E, 2^(E+1)) has the step 2^(E-10) (11 significant bits); below 2^-14 the subnormal step 2^-24. Exact in double here.
		double Fp16Arithmetic(double x)
		{
			if (x == 0.0)
				return x;
			int e = 0;
			std::frexp(std::fabs(x), &e);   // |x| = m * 2^e, m in [0.5, 1): the binade exponent is e - 1
			int binade = e - 1;
			if (binade < -14)
				binade = -14;
			const double step = std::ldexp(1.0, binade - 10);
			return std::nearbyint(x / step) * step;   // the default rounding mode (FE_TONEAREST) is ties-to-even
		}

		// IEEE 754 binary16 storage, model 2 (bit level, independent of model 1): float -> half bits, round to nearest even, -> double.
		uint16_t FloatToHalfBits(float f)
		{
			uint32_t b = 0;
			std::memcpy(&b, &f, sizeof(b));
			const uint32_t sign = (b >> 16) & 0x8000u;
			const int32_t exp = static_cast<int32_t>((b >> 23) & 0xFFu) - 127 + 15;
			uint32_t mant = b & 0x7FFFFFu;
			if ((b & 0x7FFFFFFFu) == 0)
				return static_cast<uint16_t>(sign);
			if (exp >= 31)
				return static_cast<uint16_t>(sign | 0x7C00u);   // beyond the half range: infinity (not reached by the sweeps)
			if (exp <= 0)
			{
				if (exp < -10)
					return static_cast<uint16_t>(sign);
				mant |= 0x800000u;
				const uint32_t shift = static_cast<uint32_t>(14 - exp);
				uint32_t half = mant >> shift;
				const uint32_t rem = mant & ((1u << shift) - 1u);
				const uint32_t halfway = 1u << (shift - 1u);
				if (rem > halfway || (rem == halfway && (half & 1u)))
					++half;
				return static_cast<uint16_t>(sign | half);
			}
			uint32_t half = sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13);
			const uint32_t rem = mant & 0x1FFFu;
			if (rem > 0x1000u || (rem == 0x1000u && (half & 1u)))
				++half;   // a carry out of the mantissa moves to the next binade, as IEEE rounding does
			return static_cast<uint16_t>(half);
		}

		double HalfBitsToDouble(uint16_t h)
		{
			const double sign = (h & 0x8000u) ? -1.0 : 1.0;
			const int e = (h >> 10) & 0x1F;
			const int m = h & 0x3FF;
			if (e == 0)
				return sign * std::ldexp(static_cast<double>(m), -24);
			return sign * std::ldexp(static_cast<double>(1024 + m), e - 25);
		}

		double Fp16BitLevel(float f) { return HalfBitsToDouble(FloatToHalfBits(f)); }

		// rgba32f storage: IEEE binary32, the texel holds the float's 4 bytes.
		float Fp32Store(float f)
		{
			uint8_t texel[4];
			std::memcpy(texel, &f, sizeof(texel));
			float back = 0.0f;
			std::memcpy(&back, texel, sizeof(back));
			return back;
		}

		// carried()'s motion gate per channel (shaders/Temporal sigma-delta.glsl): abs(x - PREV) <= motion_threshold * units * gate_scale.
		bool GatePasses(float x, float stored, float threshold) { return std::fabs(x - stored) <= threshold; }

		std::string Lf(std::string text)
		{
			std::string out;
			out.reserve(text.size());
			for (char c : text)
				if (c != '\r')
					out += c;
			return out;
		}

		std::string ReadShader()
		{
			return Lf(SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot() + kSigmaDeltaShader));
		}

		// //!TEXTURE NAME blocks -> their //!FORMAT operand (the directive lines that follow the TEXTURE line, up to the first other line).
		std::map<std::string, std::string> TextureFormats(const std::string& lf, int& textureBlocks)
		{
			std::map<std::string, std::string> out;
			textureBlocks = 0;
			std::istringstream in(lf);
			std::string line, current;
			while (std::getline(in, line))
			{
				if (line.compare(0, 3, "//!") != 0)
				{
					current.clear();
					continue;
				}
				std::istringstream words(line.substr(3));
				std::string directive, operand;
				words >> directive >> operand;
				if (directive == "TEXTURE")
				{
					current = operand;
					++textureBlocks;
				}
				else if (directive == "FORMAT" && !current.empty())
					out[current] = operand;
			}
			return out;
		}

		// The //!MINIMUM of a //!PARAM block (NaN when absent).
		double ParamMinimum(const std::string& lf, const std::string& param)
		{
			const size_t at = lf.find("//!PARAM " + param + "\n");
			if (at == std::string::npos)
				return std::nan("");
			const size_t end = lf.find("\n\n", at);
			const size_t m = lf.find("//!MINIMUM ", at);
			if (m == std::string::npos || (end != std::string::npos && m > end))
				return std::nan("");
			return std::stod(lf.substr(m + std::strlen("//!MINIMUM ")));
		}

		std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		int64_t FloorDiv(int64_t a, int64_t b)   // b > 0
		{
			const int64_t q = a / b;
			return (a % b != 0 && a < 0) ? q - 1 : q;
		}
	}

	TEST_CLASS(SigmaDeltaStatePrecisionTests)
	{
	public:
		// DERIVATION test, not a red test: it passes on any code (it models the gate and the two storage formats on the CPU). It
		// documents why PREV / PREV_NEXT / LQPREV had to leave rgba16f. Every bar is derived from the binary16 format, never fitted.
		TEST_METHOD(Fp16StateBreaksTheZeroThresholdGate)
		{
			Assert::AreEqual(FE_TONEAREST, std::fegetround(), L"premise: the default rounding mode (ties to even) for the arithmetic model");
			const std::string lf = ReadShader();
			Assert::IsFalse(lf.empty(), L"shaders/Temporal sigma-delta.glsl not found");
			const double gateFloor = ParamMinimum(lf, "motion_threshold");
			const double matchFloor = ParamMinimum(lf, "match_tolerance");
			Assert::AreEqual(0.0, gateFloor, L"premise: motion_threshold can be 0 (its //!MINIMUM)");
			Assert::IsTrue(matchFloor > 0.0, L"premise: match_tolerance has a positive //!MINIMUM");

			// 1. The spec's case: a static 10-bit pixel x = 700.3 (in_scale codes) at threshold 0.
			const float x = 700.3f;
			const double h = Fp16BitLevel(x);
			Assert::AreEqual(Fp16Arithmetic(x), h, L"the two fp16 models agree");
			Assert::AreEqual(700.5, h, L"fp16 has 11 significant bits: the step in [512, 1024) is 0.5, so 700.3 is stored as 700.5");
			Assert::IsFalse(GatePasses(x, static_cast<float>(h), static_cast<float>(gateFloor)), L"fp16 PREV: |dx| = 0.2 > 0, a static pixel fails");
			Assert::IsTrue(GatePasses(x, Fp32Store(x), static_cast<float>(gateFloor)), L"fp32 PREV: exact, the static pixel passes");

			// 2. The whole 10-bit code range with BTB / WTW margins, [-64, 1100] in steps of 1/64 code (every x is exact in binary32).
			// Derived expectation per binade [2^E, 2^(E+1)): fp16 step s = 2^(E-10); of its 64 * 2^E sweep points exactly 2^E / s = 1024 are
			// on the fp16 grid when s >= 1/64 (E >= 4), the rest fail the 0-threshold gate; the worst round-off is s / 2, attained at
			// the midpoints (on the sweep grid for E >= 5).
			const int kLo = -64 * 64, kHi = 1100 * 64;
			uint64_t fp16Fail = 0, fp32Fail = 0;
			std::map<int, double> worst;          // binade -> max |fp16(x) - x|
			std::map<int, uint64_t> failsOf;      // binade -> fp16 gate failures
			for (int k = kLo; k <= kHi; ++k)
			{
				const float v = static_cast<float>(k) / 64.0f;
				const double a = Fp16Arithmetic(v), b = Fp16BitLevel(v);
				if (a != b)
					Assert::Fail((L"fp16 models disagree at " + std::to_wstring(v)).c_str());
				const int e = v == 0.0f ? -99 : static_cast<int>(std::floor(std::log2(std::fabs(static_cast<double>(v)))));
				const double err = std::fabs(a - static_cast<double>(v));
				if (err > worst[e])
					worst[e] = err;
				if (!GatePasses(v, static_cast<float>(a), static_cast<float>(gateFloor)))
				{
					++fp16Fail;
					++failsOf[e];
				}
				if (!GatePasses(v, Fp32Store(v), static_cast<float>(gateFloor)))
					++fp32Fail;
			}
			// Integer form of the derivation (independent of both fp16 models): x = k/64 with |x| in [2^E, 2^(E+1)) is on the fp16 grid iff
			// k is a multiple of 64 * 2^(E-10) = 2^(E-4) (E >= 4; below that every k is on the grid, subnormals included).
			uint64_t expected = 0;
			for (int e = 4; e <= 10; ++e)
			{
				const int64_t lo = int64_t(64) << e, hi = (int64_t(64) << (e + 1)) - 1;   // |k| in [lo, hi]
				const int64_t m = int64_t(1) << (e - 4);
				const int64_t sides[2][2] = { { lo, hi }, { -hi, -lo } };
				for (const auto& side : sides)
				{
					const int64_t a = side[0] > kLo ? side[0] : kLo;
					const int64_t b = side[1] < kHi ? side[1] : kHi;
					if (a > b)
						continue;
					const int64_t multiples = FloorDiv(b, m) - FloorDiv(a + m - 1, m) + 1;   // multiples of m in [a, b]
					expected += static_cast<uint64_t>((b - a + 1) - multiples);
				}
				if (e >= 5)
					Assert::AreEqual(std::ldexp(1.0, e - 10) / 2.0, worst[e],
						(L"worst fp16 round-off in binade 2^" + std::to_wstring(e) + L" is half its step").c_str());
			}
			Assert::IsTrue(fp16Fail > 0, L"fp16 state fails the 0-threshold gate somewhere in the code range");
			Assert::AreEqual(expected, fp16Fail, L"fp16 gate failures = the derived count of sweep points off the fp16 grid");
			Assert::AreEqual(uint64_t(0), failsOf[3] + failsOf[2] + failsOf[1] + failsOf[0], L"below 2^4 every 1/64 code is on the fp16 grid");
			Assert::AreEqual(0.25, worst[9], L"near white ([512, 1024)) a stored fp16 PREV is off by up to 0.25 code");
			Assert::AreEqual(uint64_t(0), fp32Fail, L"rgba32f: no static pixel fails the gate anywhere in the range");

			// 3. LQPREV luma (8-bit units): in [128, 256) the fp16 step is 2^-3, the worst round-off 2^-4 = 0.0625 code, a large share of the
			// match_tolerance floor; binary32 stores it exactly.
			double lqWorst = 0.0, lqFp32Worst = 0.0;
			for (int k = 128 * 64; k <= 255 * 64; ++k)
			{
				const float v = static_cast<float>(k) / 64.0f;
				lqWorst = std::fmax(lqWorst, std::fabs(Fp16BitLevel(v) - v));
				lqFp32Worst = std::fmax(lqFp32Worst, std::fabs(static_cast<double>(Fp32Store(v)) - v));
			}
			Assert::AreEqual(std::ldexp(1.0, 7 - 10) / 2.0, lqWorst, L"LQPREV luma fp16 worst round-off = half of the [128, 256) step");
			Assert::IsTrue(lqWorst / matchFloor > 0.5, L"the fp16 round-off is more than half of the match_tolerance floor");
			Assert::AreEqual(0.0, lqFp32Worst, L"rgba32f LQPREV luma is exact");
		}

		// RED (fails at 6d216ca55): PREV, PREV_NEXT, LQPREV and MVPREV (62e87d77c INSTANCE_STAMP) are rgba32f;
		// RESID and RESID_NEXT stay rgba16f (negative control: only the float32 state textures change).
		TEST_METHOD(ShaderStateTexturesAreFloat32)
		{
			const std::string lf = ReadShader();
			Assert::IsFalse(lf.empty(), L"shaders/Temporal sigma-delta.glsl not found");
			int blocks = 0;
			const std::map<std::string, std::string> fmt = TextureFormats(lf, blocks);
			Assert::AreEqual(static_cast<int>(fmt.size()), blocks, L"every //!TEXTURE block carries exactly one //!FORMAT");
			const std::map<std::string, std::string> want = {
				{ "PREV", "rgba32f" }, { "PREV_NEXT", "rgba32f" }, { "LQPREV", "rgba32f" },
				{ "RESID", "rgba16f" }, { "RESID_NEXT", "rgba16f" }, { "MVPREV", "rgba32f" },
			};
			for (const auto& w : want)
			{
				const auto it = fmt.find(w.first);
				Assert::IsTrue(it != fmt.end(), (L"//!TEXTURE " + W(w.first) + L" not found").c_str());
				Assert::AreEqual(w.second, it->second, (L"//!FORMAT of " + W(w.first)).c_str());
			}
		}

		// Negative control (passes at base and after): the tag and flag values LQPREV / RESID carry are exact in both formats, so the
		// tag logic (abs(tag - VALID_TAG) < 1e-3, the pair flag) is unaffected by the format change.
		TEST_METHOD(LqprevTagValuesAreExactInFp16AndFp32)
		{
			const std::string lf = ReadShader();
			Assert::AreNotEqual(std::string::npos, lf.find("#define VALID_TAG (0.25 + 0.0078125 * mod(floor(instance_tag), 64.0))"),
				L"premise: VALID_TAG = 0.25 + k/128, k = instance_tag mod 64");
			for (int k = 0; k < 64; ++k)
			{
				const float tag = 0.25f + 0.0078125f * static_cast<float>(k);
				Assert::AreEqual(static_cast<double>(tag), Fp16BitLevel(tag), (L"fp16 VALID_TAG k=" + std::to_wstring(k)).c_str());
				Assert::AreEqual(static_cast<double>(tag), Fp16Arithmetic(tag), (L"fp16 (arithmetic) VALID_TAG k=" + std::to_wstring(k)).c_str());
				Assert::AreEqual(tag, Fp32Store(tag), (L"fp32 VALID_TAG k=" + std::to_wstring(k)).c_str());
			}
			for (const float flag : { 0.25f, 0.75f })
			{
				Assert::AreEqual(static_cast<double>(flag), Fp16BitLevel(flag), L"fp16 pair flag");
				Assert::AreEqual(flag, Fp32Store(flag), L"fp32 pair flag");
			}
			// The control can fail: a value that is not on the fp16 grid is caught by the same comparison.
			Assert::AreNotEqual(static_cast<double>(700.3f), Fp16BitLevel(700.3f));
		}
	};
}
