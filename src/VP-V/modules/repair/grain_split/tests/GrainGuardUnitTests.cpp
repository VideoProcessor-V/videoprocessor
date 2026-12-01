// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Direct CPU + WARP GLSL parity unit tests for GrainSplit::Guard (GrainGuard.h / GrainGuardGlsl.h, PROD-BUG-1 / RP-05)
// and P10gFacts / CodeToEightBitOf deduplication (PROD-BUG-8 / RP-17).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/GrainGuard.h>
#include <VP-V/modules/repair/grain_split/GrainGuardGlsl.h>
#include <VP-V/modules/repair/grain_split/P10gCpu.h>
#include <VP-V/modules/repair/grain_split/P10gFacts.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace GrainGuardUnitTestsNs
{
	using namespace GrainSplit::Guard;

	struct GuardCase
	{
		double o[kSums];
		double fall;
		double rise;
		bool initOn;
		double initWeight;
		double overrideV;
		bool useOverrideV;
	};

	GuardCase MakeCleanCase(double o0, double o1, double o2, double o3, double o4, double o5, double o6,
		bool initOn = false, double initWeight = 1.0, double fall = 0.2, double rise = 0.05)
	{
		GuardCase c{};
		c.o[0] = o0; c.o[1] = o1; c.o[2] = o2; c.o[3] = o3; c.o[4] = o4; c.o[5] = o5; c.o[6] = o6;
		c.fall = fall;
		c.rise = rise;
		c.initOn = initOn;
		c.initWeight = initWeight;
		c.overrideV = 0.0;
		c.useOverrideV = false;
		return c;
	}

	// Pre-fix unguarded ternary violation formula used purely as an in-test negative control
	// to prove that the planted NaN input genuinely fails open without the PROD-BUG-1 fix.
	double UnguardedViolationBaseline(const double* o)
	{
		double v = 0.0;
		if (o[0] > 1e-9)
		{
			const double L = std::sqrt(o[1] / o[0]);
			const double a = 1.0 - L, b = -o[2] / o[0];
			const double drop = a > b ? a : b;
			const double r1 = drop / kDropTrip, r2 = (L - 1.0) / kRiseTrip;
			v = r1 > r2 ? r1 : r2;
		}
		return v;
	}

	struct WarpGuardDevice
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_dispatch dispatch = nullptr;
		~WarpGuardDevice()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) pl_d3d11_destroy(&d3d11);
			if (log) pl_log_destroy(&log);
		}
		bool Create()
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_ERR;
			log = pl_log_create(PL_API_VER, &lp);
			std::string name;
			const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(&name);
			d3d11 = pl_d3d11_create(log, &params);
			if (!d3d11) return false;
			dispatch = pl_dispatch_create(log, d3d11->gpu);
			return dispatch != nullptr;
		}
		pl_gpu Gpu() const { return d3d11->gpu; }
	};
}

namespace VideoProcessorTest
{
	using namespace GrainGuardUnitTestsNs;

	TEST_CLASS(GrainGuardCpuTests)
	{
	public:
		TEST_METHOD(ExactTripReleaseAndZeroGrainBoundaries)
		{
			Assert::AreEqual(2u, kUnitVersion, L"PROD-BUG-1 bumps GrainSplit::Guard::kUnitVersion to 2");

			// 1. Zero-grain block: o[0] <= 1e-9 yields v == 0 and addBack == 0.
			{
				const double zero[kSums] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
				Assert::AreEqual(0.0, Violation(zero), 1e-12, L"zero grain yields zero violation");
				Assert::AreEqual(0.0, AddBack(zero), 1e-12, L"zero grain yields zero add-back");
				const double tiny[kSums] = { 1e-10, 1e-10, -1e-10, 0.0, 0.0, 0.0, 0.0 };
				Assert::AreEqual(0.0, Violation(tiny), 1e-12, L"sub-floor grain yields zero violation");
				Assert::AreEqual(0.0, AddBack(tiny), 1e-12, L"sub-floor grain yields zero add-back");
			}

			// 2. Drop boundary: drop = kDropTrip * (1 +- 1e-3) via L = 1 - drop.
			{
				const double dLo = kDropTrip * (1.0 - 1e-3);
				const double dHi = kDropTrip * (1.0 + 1e-3);
				const double lLo = 1.0 - dLo, lHi = 1.0 - dHi;
				const double oLo[kSums] = { 100.0, 100.0 * lLo * lLo, 0.0, 0.0, 0.0, 0.0, 0.0 };
				const double oHi[kSums] = { 100.0, 100.0 * lHi * lHi, 0.0, 0.0, 0.0, 0.0, 0.0 };
				Assert::IsTrue(Violation(oLo) < 1.0, L"drop just below kDropTrip stays < 1.0");
				Assert::IsTrue(Violation(oHi) > 1.0, L"drop just above kDropTrip trips > 1.0");
				bool on = false; double w = 1.0;
				Assert::IsFalse(Step(Violation(oLo), 0.2, 0.05, on, w), L"below-drop does not trip");
				Assert::IsFalse(on);
				Assert::IsTrue(Step(Violation(oHi), 0.2, 0.05, on, w), L"above-drop trips");
				Assert::IsTrue(on);
				Assert::IsTrue(w < 1.0, L"trip reduces weight");
			}

			// 3. Rise boundary: L - 1 = kRiseTrip * (1 +- 1e-3).
			{
				const double lLo = 1.0 + kRiseTrip * (1.0 - 1e-3);
				const double lHi = 1.0 + kRiseTrip * (1.0 + 1e-3);
				const double oLo[kSums] = { 100.0, 100.0 * lLo * lLo, 0.0, 0.0, 0.0, 0.0, 0.0 };
				const double oHi[kSums] = { 100.0, 100.0 * lHi * lHi, 0.0, 0.0, 0.0, 0.0, 0.0 };
				Assert::IsTrue(Violation(oLo) < 1.0, L"rise just below kRiseTrip stays < 1.0");
				Assert::IsTrue(Violation(oHi) > 1.0, L"rise just above kRiseTrip trips > 1.0");
			}

			// 4. Freeze boundary: lag-1 correlation increase = kFreezeTrip * (1 +- 1e-3).
			{
				const double fLo = kFreezeTrip * (1.0 - 1e-3);
				const double fHi = kFreezeTrip * (1.0 + 1e-3);
				const double oLo[kSums] = { 100.0, 100.0, 0.0, 10.0, 10.0 + 100.0 * fLo, 100.0, 100.0 };
				const double oHi[kSums] = { 100.0, 100.0, 0.0, 10.0, 10.0 + 100.0 * fHi, 100.0, 100.0 };
				Assert::IsTrue(Violation(oLo) < 1.0, L"freeze just below kFreezeTrip stays < 1.0");
				Assert::IsTrue(Violation(oHi) > 1.0, L"freeze just above kFreezeTrip trips > 1.0");
			}

			// 5. Hysteresis band around kRelease = 0.5: v = 0.6 holds on==true, v = 0.49 releases.
			{
				bool on = true; double w = 0.6;
				Assert::IsFalse(Step(0.6, 0.2, 0.05, on, w), L"already tripped does not re-emit trip");
				Assert::IsTrue(on, L"v = 0.6 holds hysteresis latched");
				Assert::AreEqual(0.6, w, 1e-12, L"weight holds steady inside hysteresis band");
				Assert::IsFalse(Step(0.49, 0.2, 0.05, on, w));
				Assert::IsFalse(on, L"v = 0.49 < kRelease releases guard");
				Assert::AreEqual(0.65, w, 1e-12, L"released guard ramps weight up by rise");
			}

			// 6. AddBack threshold and clamping.
			{
				const double oBelow[kSums] = { 100.0, 100.0, -0.5, 0.0, 0.0, 0.0, 0.0 };
				const double oMid[kSums] = { 100.0, 100.0, -25.0, 0.0, 0.0, 0.0, 0.0 };
				const double oOver[kSums] = { 100.0, 100.0, -250.0, 0.0, 0.0, 0.0, 0.0 };
				Assert::AreEqual(0.0, AddBack(oBelow), 1e-12, L"loss below kAddBackMin adds back 0");
				Assert::AreEqual(0.25, AddBack(oMid), 1e-12, L"measured loss adds back exact share");
				Assert::AreEqual(1.0, AddBack(oOver), 1e-12, L"add-back clamped to 1.0");
			}
		}

		TEST_METHOD(NonFiniteAndNegativeSumsTripFailClosedWithNegativeControl)
		{
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double posInf = std::numeric_limits<double>::infinity();
			const double negInf = -std::numeric_limits<double>::infinity();
			const double badVals[3] = { nan, posInf, negInf };

			// Mandatory in-test negative control: pre-fix unguarded formula on o[1] = NaN produces NaN and fails OPEN!
			{
				const double planted[kSums] = { 100.0, nan, 0.0, 0.0, 0.0, 100.0, 100.0 };
				const double badV = UnguardedViolationBaseline(planted);
				Assert::IsTrue(std::isnan(badV), L"negative control: unguarded formula propagates NaN");
				Assert::IsFalse(badV > 1.0, L"negative control: unguarded formula fails OPEN (NaN > 1.0 is false)");
			}

			// Every non-finite value in every slot o[0..6] must return finite kNonFiniteViolation (> 1.0) and trip Step fail-closed.
			for (int slot = 0; slot < kSums; ++slot)
			{
				for (double bad : badVals)
				{
					double o[kSums] = { 100.0, 100.0, -5.0, 10.0, 10.0, 100.0, 100.0 };
					o[slot] = bad;
					const double v = Violation(o);
					Assert::IsTrue(std::isfinite(v), L"Violation stays finite on planted non-finite sum");
					Assert::AreEqual(kNonFiniteViolation, v, 1e-12, L"non-finite sum returns kNonFiniteViolation");
					bool on = false; double w = 1.0;
					Assert::IsTrue(Step(v, 0.25, 0.05, on, w), L"Step trips on kNonFiniteViolation");
					Assert::IsTrue(on);
					Assert::IsTrue(std::isfinite(w) && w >= 0.0 && w < 1.0, L"weight strictly decreases and stays in [0, 1]");
				}
			}

			// Negative squared-energy sums (s[0], s[1], s[5], s[6]) must fail closed.
			for (int slot : { 0, 1, 5, 6 })
			{
				double o[kSums] = { 100.0, 100.0, 0.0, 0.0, 0.0, 100.0, 100.0 };
				o[slot] = -1.0;
				Assert::AreEqual(kNonFiniteViolation, Violation(o), 1e-12, L"negative squared sum returns kNonFiniteViolation");
			}

			// Direct Step(NaN/+Inf/-Inf) and non-finite weight fail closed cleanly.
			for (double bad : badVals)
			{
				bool on = false; double w = 0.8;
				Assert::IsTrue(Step(bad, 0.2, 0.05, on, w), L"Step(non-finite) trips fail-closed");
				Assert::IsTrue(on, L"Step(non-finite) sets on=true");
				Assert::IsTrue(std::isfinite(w) && w < 0.8 && w >= 0.0, L"Step(non-finite) reduces weight toward 0");

				bool on2 = false; double wNan = nan;
				(void)Step(0.0, 0.2, 0.05, on2, wNan);
				Assert::IsTrue(std::isfinite(wNan) && wNan >= 0.0 && wNan <= 1.0, L"non-finite weight recovers to finite [0, 1]");
			}

			// AddBack on non-finite o[0]/o[2] returns 0.0 (never NaN).
			for (double bad : badVals)
			{
				const double oA[kSums] = { bad, 100.0, -5.0, 0.0, 0.0, 0.0, 0.0 };
				const double oB[kSums] = { 100.0, 100.0, bad, 0.0, 0.0, 0.0, 0.0 };
				Assert::AreEqual(0.0, AddBack(oA), 1e-12, L"AddBack(non-finite o[0]) returns 0");
				Assert::AreEqual(0.0, AddBack(oB), 1e-12, L"AddBack(non-finite o[2]) returns 0");
			}
		}

		TEST_METHOD(P10gCodeToEightBitAndFactsContract)
		{
			// Single shared definition re-exported in both LevelCpu and LevelGpu.
			Assert::IsTrue(&GrainSplit::LevelCpu::CodeToEightBitOf == &GrainSplit::LevelGpu::CodeToEightBitOf,
				L"PROD-BUG-8: LevelCpu and LevelGpu share one canonical CodeToEightBitOf");

			// Valid depths: exact 255 / ((1 << b) - 1).
			for (int bits : { 1, 8, 10, 12, 16 })
			{
				const double want = 255.0 / static_cast<double>((1u << bits) - 1u);
				Assert::AreEqual(want, GrainSplit::CodeToEightBitOf(bits), 1e-12, L"exact depth scaling");
			}
			// Out-of-range depths fall back to 10-bit 255 / 1023.
			const double want10 = 255.0 / 1023.0;
			for (int bad : { 0, -1, 17, 99 })
			{
				Assert::AreEqual(want10, GrainSplit::CodeToEightBitOf(bad), 1e-12, L"out-of-range depth falls back to 10-bit");
			}

			// FactsOf positive and negative controls.
			auto facts = std::make_shared<GrainSplit::LevelGpu::P10gFacts>();
			facts->sourceBits = 12;
			facts->blockPx = 32;
			facts->codeToEightBit = GrainSplit::CodeToEightBitOf(12);

			VpSkeleton::AcquireResult good;
			good.status = VpSkeleton::AcquireStatus::Present;
			good.cause = VpSkeleton::AcquireCause::None;
			good.gpu.textureSet = GrainSplit::LevelGpu::P10gFactsTag();
			good.gpu.keepAlive = facts;
			const GrainSplit::LevelGpu::P10gFacts* got = GrainSplit::LevelGpu::FactsOf(good);
			Assert::IsNotNull(got, L"FactsOf returns pointer when Ok and tag matches");
			Assert::AreEqual(12, got->sourceBits);
			Assert::AreEqual(32, got->blockPx);

			// Negative control 1: !r.Ok() -> nullptr.
			VpSkeleton::AcquireResult failed = good;
			failed.status = VpSkeleton::AcquireStatus::Unavailable;
			failed.cause = VpSkeleton::AcquireCause::FrameReleased;
			Assert::IsNull(GrainSplit::LevelGpu::FactsOf(failed), L"negative control: !Ok returns nullptr");

			// Negative control 2: wrong textureSet tag -> nullptr.
			static const char wrongTag = 0;
			VpSkeleton::AcquireResult badTag = good;
			badTag.gpu.textureSet = &wrongTag;
			Assert::IsNull(GrainSplit::LevelGpu::FactsOf(badTag), L"negative control: mismatched tag returns nullptr");
		}
	};

	TEST_CLASS(GrainGuardWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(WarpGlslMatchesCpuAcrossBoundariesZeroGrainAndNonFiniteSums)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WarpGlslMatchesCpuAcrossBoundariesZeroGrainAndNonFiniteSums)
		{
			WarpGuardDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double posInf = std::numeric_limits<double>::infinity();
			const double negInf = -std::numeric_limits<double>::infinity();

			std::vector<GuardCase> cases;
			// Exact boundary and hysteresis cases
			cases.push_back(MakeCleanCase(0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0));
			cases.push_back(MakeCleanCase(100.0, 100.0 * std::pow(1.0 - kDropTrip * 0.999, 2.0), 0.0, 0.0, 0.0, 0.0, 0.0));
			cases.push_back(MakeCleanCase(100.0, 100.0 * std::pow(1.0 - kDropTrip * 1.001, 2.0), 0.0, 0.0, 0.0, 0.0, 0.0));
			cases.push_back(MakeCleanCase(100.0, 100.0 * std::pow(1.0 + kRiseTrip * 0.999, 2.0), 0.0, 0.0, 0.0, 0.0, 0.0));
			cases.push_back(MakeCleanCase(100.0, 100.0 * std::pow(1.0 + kRiseTrip * 1.001, 2.0), 0.0, 0.0, 0.0, 0.0, 0.0));
			cases.push_back(MakeCleanCase(100.0, 100.0, 0.0, 10.0, 10.0 + 100.0 * kFreezeTrip * 0.999, 100.0, 100.0));
			cases.push_back(MakeCleanCase(100.0, 100.0, 0.0, 10.0, 10.0 + 100.0 * kFreezeTrip * 1.001, 100.0, 100.0));
			cases.push_back(MakeCleanCase(100.0, 100.0, -25.0, 0.0, 0.0, 0.0, 0.0));
			// Hysteresis hold (v=0.6) and release (v=0.49)
			{
				GuardCase hold = MakeCleanCase(100.0, 100.0, 0.0, 0.0, 0.0, 0.0, 0.0, true, 0.6);
				hold.useOverrideV = true; hold.overrideV = 0.6;
				cases.push_back(hold);
				GuardCase rel = MakeCleanCase(100.0, 100.0, 0.0, 0.0, 0.0, 0.0, 0.0, true, 0.6);
				rel.useOverrideV = true; rel.overrideV = 0.49;
				cases.push_back(rel);
			}
			// Planted NaN / +Inf / -Inf in each sum o[0..6]
			for (int slot = 0; slot < kSums; ++slot)
			{
				for (double bad : { nan, posInf, negInf })
				{
					GuardCase c = MakeCleanCase(100.0, 100.0, -5.0, 10.0, 10.0, 100.0, 100.0);
					c.o[slot] = bad;
					cases.push_back(c);
				}
			}
			// Negative squared sums
			for (int slot : { 0, 1, 5, 6 })
			{
				GuardCase c = MakeCleanCase(100.0, 100.0, 0.0, 0.0, 0.0, 100.0, 100.0);
				c.o[slot] = -1.0;
				cases.push_back(c);
			}
			// Direct Step(NaN / +Inf) & non-finite weight
			for (double bad : { nan, posInf })
			{
				GuardCase c = MakeCleanCase(100.0, 100.0, 0.0, 0.0, 0.0, 0.0, 0.0, false, 0.8);
				c.useOverrideV = true; c.overrideV = bad;
				cases.push_back(c);
			}
			{
				GuardCase c = MakeCleanCase(100.0, 100.0, 0.0, 0.0, 0.0, 0.0, 0.0, false, nan);
				c.useOverrideV = true; c.overrideV = 0.0;
				cases.push_back(c);
			}

			// In-test negative control on the exact planted o[1] = NaN case
			{
				const double badV = UnguardedViolationBaseline(cases[10 + 3].o); // slot=1, NaN
				Assert::IsTrue(std::isnan(badV) && !(badV > 1.0), L"negative control: pre-fix unguarded formula fails open on planted o[1]=NaN");
			}

			const int N = static_cast<int>(cases.size());
			std::vector<float> inA(static_cast<size_t>(N) * 4, 0.0f);
			std::vector<float> inB(static_cast<size_t>(N) * 4, 0.0f);
			std::vector<float> inC(static_cast<size_t>(N) * 4, 0.0f);
			for (int i = 0; i < N; ++i)
			{
				inA[i * 4 + 0] = static_cast<float>(cases[i].o[0]);
				inA[i * 4 + 1] = static_cast<float>(cases[i].o[1]);
				inA[i * 4 + 2] = static_cast<float>(cases[i].o[2]);
				inA[i * 4 + 3] = static_cast<float>(cases[i].o[3]);
				inB[i * 4 + 0] = static_cast<float>(cases[i].o[4]);
				inB[i * 4 + 1] = static_cast<float>(cases[i].o[5]);
				inB[i * 4 + 2] = static_cast<float>(cases[i].o[6]);
				inB[i * 4 + 3] = cases[i].useOverrideV ? static_cast<float>(cases[i].overrideV) : 0.0f;
				inC[i * 4 + 0] = static_cast<float>(cases[i].fall);
				inC[i * 4 + 1] = static_cast<float>(cases[i].rise);
				inC[i * 4 + 2] = cases[i].initOn ? 1.0f : 0.0f;
				inC[i * 4 + 3] = static_cast<float>(cases[i].initWeight);
			}
			// Pack useOverrideV flag into a 4th texture row (or 2nd row of inC)
			std::vector<float> inFlags(static_cast<size_t>(N) * 4, 0.0f);
			for (int i = 0; i < N; ++i)
				inFlags[i * 4 + 0] = cases[i].useOverrideV ? 1.0f : 0.0f;

			pl_fmt f4 = pl_find_named_fmt(gpu, "rgba32f");
			Assert::IsNotNull(f4, L"rgba32f format available on WARP");
			auto makeIn = [&](const std::vector<float>& data) {
				pl_tex_params tp{};
				tp.w = N; tp.h = 1; tp.format = f4; tp.sampleable = true; tp.initial_data = data.data();
				return pl_tex_create(gpu, &tp);
			};
			pl_tex tA = makeIn(inA), tB = makeIn(inB), tC = makeIn(inC), tF = makeIn(inFlags);
			pl_tex_params op{};
			op.w = N; op.h = 1; op.format = f4; op.storable = true; op.host_readable = true;
			pl_tex outTex = pl_tex_create(gpu, &op);
			pl_tex outTex2 = pl_tex_create(gpu, &op);
			struct Cleanup {
				pl_gpu g;
				pl_tex* ts[6];
				~Cleanup() { for (pl_tex* t : ts) if (*t) pl_tex_destroy(g, t); }
			} cleanup{ gpu, { &tA, &tB, &tC, &tF, &outTex, &outTex2 } };
			Assert::IsTrue(tA && tB && tC && tF && outTex && outTex2, L"guard parity textures created");

			const pl_shader_desc desc[6] = {
				VpvGpu::Sampled("in_a", tA), VpvGpu::Sampled("in_b", tB),
				VpvGpu::Sampled("in_c", tC), VpvGpu::Sampled("in_f", tF),
				VpvGpu::Storage("out0", outTex), VpvGpu::Storage("out1", outTex2)
			};
			const std::string hdr = Defines() + Functions();
			const char* body = R"GLSL(
int i = int(gl_GlobalInvocationID.x);
if (i < imageSize(out0).x) {
    vec4 a = texelFetch(in_a, ivec2(i, 0), 0);
    vec4 b = texelFetch(in_b, ivec2(i, 0), 0);
    vec4 c = texelFetch(in_c, ivec2(i, 0), 0);
    vec4 fl = texelFetch(in_f, ivec2(i, 0), 0);
    float o[7];
    o[0] = a.x; o[1] = a.y; o[2] = a.z; o[3] = a.w;
    o[4] = b.x; o[5] = b.y; o[6] = b.z;
    float v = gs_guard_violation(o);
    float ab = gs_guard_addback(o[0], o[2]);
    float stepV = fl.x > 0.5 ? b.w : v;
    float on = c.z;
    float w = c.w;
    bool trip = gs_guard_step(stepV, c.x, c.y, on, w);
    imageStore(out0, ivec2(i, 0), vec4(v, ab, on, w));
    imageStore(out1, ivec2(i, 0), vec4(trip ? 1.0 : 0.0, 0.0, 0.0, 0.0));
}
)GLSL";
			Assert::IsTrue(VpvGpu::Pass(dev.dispatch, "grain guard parity test", hdr, body, desc, 6, nullptr, 0, (N + 15) / 16, 1, 0),
				L"GrainGuard GLSL compute pass succeeded");

			std::vector<float> got0(static_cast<size_t>(N) * 4, 0.0f);
			std::vector<float> got1(static_cast<size_t>(N) * 4, 0.0f);
			pl_tex_transfer_params tr0{}; tr0.tex = outTex; tr0.ptr = got0.data();
			pl_tex_transfer_params tr1{}; tr1.tex = outTex2; tr1.ptr = got1.data();
			Assert::IsTrue(pl_tex_download(gpu, &tr0) && pl_tex_download(gpu, &tr1), L"downloaded guard outputs");

			for (int i = 0; i < N; ++i)
			{
				const double cpuV = Violation(cases[i].o);
				const double cpuAb = AddBack(cases[i].o);
				bool cpuOn = cases[i].initOn;
				double cpuW = cases[i].initWeight;
				const bool cpuTrip = Step(cases[i].useOverrideV ? cases[i].overrideV : cpuV,
					cases[i].fall, cases[i].rise, cpuOn, cpuW);

				const float gpuV = got0[i * 4 + 0];
				const float gpuAb = got0[i * 4 + 1];
				const float gpuOn = got0[i * 4 + 2];
				const float gpuW = got0[i * 4 + 3];
				const float gpuTrip = got1[i * 4 + 0];

				Assert::IsTrue(std::isfinite(gpuV) && std::isfinite(gpuAb) && std::isfinite(gpuOn) && std::isfinite(gpuW),
					L"GLSL guard outputs are finite on every test vector");
				Assert::IsTrue(gpuW >= 0.0f && gpuW <= 1.0f, L"GLSL guard weight stays within [0, 1]");
				Assert::AreEqual(static_cast<float>(cpuV), gpuV, 1e-5f, L"GLSL vs CPU Violation parity <= 1e-5");
				Assert::AreEqual(static_cast<float>(cpuAb), gpuAb, 1e-5f, L"GLSL vs CPU AddBack parity <= 1e-5");
				Assert::AreEqual(cpuOn ? 1.0f : 0.0f, gpuOn, 1e-5f, L"GLSL vs CPU on-state parity");
				Assert::AreEqual(static_cast<float>(cpuW), gpuW, 1e-5f, L"GLSL vs CPU weight parity <= 1e-5");
				Assert::AreEqual(cpuTrip ? 1.0f : 0.0f, gpuTrip, 1e-5f, L"GLSL vs CPU trip-flag parity");
			}
		}
	};
}
