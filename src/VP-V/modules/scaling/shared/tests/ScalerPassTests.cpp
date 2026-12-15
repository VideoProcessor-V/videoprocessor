// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// scaling.shared: ScalerPass. ScalerModelTests exercise the table, the geometry and the CPU reference sampler
// (no GPU). ScalerPassGpuTests compare the GPU pass with that reference and with today's users' libplacebo call
// sequences (migration identity) on a libplacebo device: WARP (software, CPU tier) unless VP_TEST_GPU=hardware.
// The timing test is hardware only (category GpuHardware).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <VP-V/modules/scaling/rebase/KernelInverse.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>
#include <VP-V/modules/scaling/chroma_upscale/ChromaCfl.h>
#include <VP-V/modules/scaling/shared/KernelTable.h>
#include <VP-V/modules/scaling/shared/ScalerGeometry.h>
#include <VP-V/modules/scaling/shared/ScalerPass.h>
#include <VP-V/modules/scaling/shared/ScalerPassFixed.h>
#include <VP-V/modules/scaling/shared/ScalerReference.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace ScalerPassTestsNs
{
	using ScalerKernels::Kind;
	using ScalerKernels::Spec;
	using ScalerReference::Image;

	// The brief's ratios (upscale factors), incl. unequal axes.
	const double kFactors[5] = { 1.48, 2.0, 2.22, 3.0, 3.75 };

	void Log(const std::string& s) { Logger::WriteMessage(s.c_str()); }
	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	Spec Lanczos(int r) { Spec s; s.kind = Kind::Lanczos; s.radius = r; return s; }
	Spec Plain(Kind k) { Spec s; s.kind = k; return s; }

	// A textured picture (edges + ripple), values 0..1.
	Image MakeImage(int w, int h)
	{
		Image im(w, h);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				const double ripple = 0.15 * std::sin(0.9 * x + 0.3) * std::cos(0.7 * y);
				const double edge = ((x / 7 + y / 5) & 1) ? 0.62 : 0.28;
				im.at(x, y) = (std::min)(1.0, (std::max)(0.0, edge + ripple));
			}
		return im;
	}

	double MaxDiff(const Image& a, const Image& b)
	{
		double m = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i) m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
		return m;
	}

	TEST_CLASS(ScalerModelTests)
	{
	public:
		TEST_METHOD(ScalerKernelTableMatchesKernelInverseTaps)
		{
			const auto& inv = KernelInverse::Candidates();
			size_t seen = 0;
			for (const KernelInverse::Candidate& c : inv)
			{
				const int idx = ScalerKernels::Find(c.name);
				Assert::IsTrue(idx >= 0, Wide("table lacks KernelInverse candidate " + c.name).c_str());
				const ScalerKernels::Entry& e = ScalerKernels::Table()[static_cast<size_t>(idx)];
				Assert::IsTrue(e.inKernelInverse, L"flagged as a KernelInverse entry");
				for (int p = 0; p < 2; ++p)
				{
					const ScalerKernels::PhaseTaps t = ScalerKernels::Phase(e.spec, p == 0 ? -0.25 : 0.25);
					Assert::AreEqual(c.phaseFirst, t.first, Wide(c.name + " first tap").c_str());
					Assert::AreEqual(c.phase[p].size(), t.taps.size(), Wide(c.name + " tap count").c_str());
					for (size_t i = 0; i < t.taps.size(); ++i)
						Assert::IsTrue(c.phase[p][i] == t.taps[i], Wide(c.name + " tap value (bit for bit)").c_str());
				}
				++seen;
			}
			Assert::AreEqual(static_cast<size_t>(7), seen);
		}

		TEST_METHOD(ScalerKernelTableOrderAndExtras)
		{
			const auto& t = ScalerKernels::Table();
			const auto& inv = KernelInverse::Candidates();
			Assert::IsTrue(t.size() >= inv.size() + 2);
			for (size_t i = 0; i < inv.size(); ++i) Assert::AreEqual(inv[i].name, t[i].name);
			Assert::IsTrue(ScalerKernels::Find("hermite") >= 0);
			Assert::IsTrue(ScalerKernels::IsPolar(t[static_cast<size_t>(ScalerKernels::Find("ewa_lanczossharp"))].spec.kind));
			Assert::AreEqual(-1, ScalerKernels::Find("no such kernel"));
		}

		TEST_METHOD(ScalerCatmullRomTapWeightsSharedWithChromaCfl)
		{
			for (int i = 0; i <= 16; ++i)
			{
				const double t = i / 16.0;
				double a[4], b[4];
				ScalerKernels::CatmullRomTapWeights(t, a);
				ChromaUpscale::CatmullRomWeights(t, b);
				double sum = 0.0;
				for (int k = 0; k < 4; ++k)
				{
					Assert::IsTrue(a[k] == b[k], L"chroma CfL weights are the shared table weights (bit for bit)");
					sum += a[k];
					const double viaKernel = ScalerKernels::Cubic(0.0, 0.5, std::fabs(t - (k - 1)));
					Assert::IsTrue(std::fabs(a[k] - viaKernel) < 1e-12, L"tap weight equals Cubic(0,0.5) at its distance");
				}
				Assert::IsTrue(std::fabs(sum - 1.0) < 1e-12, L"Catmull-Rom taps sum to one");
			}
		}

		TEST_METHOD(ScalerGeometryDerivesRatiosPerAxis)
		{
			ScalerGeometry::Span x{ 0.0f, 720.0f, 1920 }, y{ 0.0f, 480.0f, 1080 };   // SD, non-square pixels
			Assert::AreEqual(0.375, x.Ratio(), 1e-12);
			Assert::AreEqual(480.0 / 1080.0, y.Ratio(), 1e-12);
			Assert::IsTrue(x.Scales() && y.Scales());
			Assert::IsTrue(ScalerGeometry::Unequal(x.Ratio(), y.Ratio()));
			ScalerGeometry::Span same{ 10.0f, 30.0f, 20 };
			Assert::IsFalse(same.Scales());
			Assert::IsFalse(ScalerGeometry::Unequal(0.5, 0.52));
		}

		TEST_METHOD(ScalerGeometryIntegerWindow)
		{
			const ScalerGeometry::Window w = ScalerGeometry::IntegerWindow(2.5f, 98.5f);
			Assert::AreEqual(2, w.origin);
			Assert::AreEqual(97, w.size);
			const ScalerGeometry::Window whole = ScalerGeometry::IntegerWindow(0.0f, 144.0f);
			Assert::AreEqual(0, whole.origin);
			Assert::AreEqual(144, whole.size);
		}

		TEST_METHOD(ScalerReferenceWeightsSumToOneAndFlatStaysFlat)
		{
			const Spec specs[5] = { Lanczos(3), Plain(Kind::CatmullRom), Plain(Kind::Hermite), Plain(Kind::Bilinear), Lanczos(2) };
			const Image flat(50, 40, 0.4375);
			for (const Spec& s : specs)
				for (double fx : kFactors)
					for (double fy : kFactors)   // includes every unequal pair
					{
						const int dw = static_cast<int>(std::lround(50 * fx)), dh = static_cast<int>(std::lround(40 * fy));
						const Image o = ScalerReference::Resample(flat, dw, dh, s);
						for (double v : o.v) Assert::AreEqual(0.4375, v, 1e-12);
					}
			std::vector<double> w;
			int first = 0;
			ScalerReference::Taps(Lanczos(3), 0.0, 1.0 / 2.22, 17, w, first);
			double sum = 0.0;
			for (double v : w) sum += v;
			Assert::AreEqual(1.0, sum, 1e-12);
			ScalerReference::Taps(Lanczos(3), 0.0, 3.75, 4, w, first);   // downscale: support stretched by the ratio
			Assert::IsTrue(w.size() >= static_cast<size_t>(2 * 3 * 3.75) - 1);
		}

		TEST_METHOD(ScalerReferenceUnityRatioIsIdentity)
		{
			const Image im = MakeImage(40, 30);
			const Spec specs[3] = { Lanczos(3), Plain(Kind::CatmullRom), Plain(Kind::Hermite) };
			for (const Spec& s : specs)
				Assert::IsTrue(MaxDiff(im, ScalerReference::Resample(im, 40, 30, s)) < 1e-9);
		}

		TEST_METHOD(ScalerReferenceBilinearStaysWithinInputRange)
		{
			Image step(16, 1, 0.1);
			for (int x = 8; x < 16; ++x) step.at(x, 0) = 0.9;
			const Image o = ScalerReference::Resample(step, 48, 1, Plain(Kind::Bilinear));
			for (double v : o.v) Assert::IsTrue(v >= 0.1 - 1e-12 && v <= 0.9 + 1e-12);
			Assert::AreEqual(0.1, o.at(0, 0), 1e-12);   // clamp to edge
			Assert::AreEqual(0.9, o.at(47, 0), 1e-12);
		}

		TEST_METHOD(ScalerReferenceSitingPhaseShiftsTheSpan)
		{
			const Image im = MakeImage(20, 1);
			const Image o = ScalerReference::ResampleAxis(im, true, 0.0, 20.0, 20, Lanczos(3), 1.0);   // one texel
			for (int x = 0; x < 19; ++x) Assert::AreEqual(im.at(x + 1, 0), o.at(x, 0), 1e-9);
			Assert::AreEqual(im.at(19, 0), o.at(19, 0), 1e-9);   // clamp to edge
		}

		TEST_METHOD(ScalerReferenceAxisOrderAgrees)
		{
			const Image im = MakeImage(37, 29);
			const Image a = ScalerReference::Resample(im, 82, 107, Lanczos(3), false);
			const Image b = ScalerReference::Resample(im, 82, 107, Lanczos(3), true);
			Assert::IsTrue(MaxDiff(a, b) < 1e-9);
		}

		TEST_METHOD(ScalerReferenceDeterministic)
		{
			const Image im = MakeImage(33, 21);
			const Image a = ScalerReference::Resample(im, 70, 50, Lanczos(4));
			const Image b = ScalerReference::Resample(im, 70, 50, Lanczos(4));
			Assert::IsTrue(a.v == b.v);
		}

		// ---- CF-2 B5a-2 step 2: the Q14 fixed-point mode (ScalerPassFixed.h) --------------------------------------------------
		// GPU rows the W4 build must prove: BasicChromaGpuTests' CPU == GPU byte comparison (unchanged) now runs the GLSL this
		// mode generates ("BC" prefix); the text equality to the pre-step-2 GLSL was checked by emulation at authoring time.

		// Independent analytical Q14 phase-table builder (written directly from textbook sinc / cubic / linear definitions;
		// zero calls to FixedQ14::BuildPhaseTable or KernelTable::Weight).
		static void BuildIndependentAnalyticalQ14(Kind kind, int radius, int factor, int outPhases, int outTaps,
			int outW[ScalerPass::FixedQ14::kMaxPhases][ScalerPass::FixedQ14::kMaxTaps])
		{
			const double pi = 3.14159265358979323846;
			auto sinc = [pi](double x) { return std::fabs(x) < 1e-12 ? 1.0 : std::sin(pi * x) / (pi * x); };
			auto eval = [&](double d) -> double {
				const double ad = std::fabs(d);
				if (kind == Kind::Bilinear)
					return ad < 1.0 ? (1.0 - ad) : 0.0;
				if (kind == Kind::CatmullRom)
				{
					if (ad < 1.0) return 1.5 * ad * ad * ad - 2.5 * ad * ad + 1.0;
					if (ad < 2.0) return -0.5 * ad * ad * ad + 2.5 * ad * ad - 4.0 * ad + 2.0;
					return 0.0;
				}
				return ad < radius ? sinc(d) * sinc(d / radius) : 0.0;
			};
			const int off = outTaps / 2 - 1;
			for (int p = 0; p < outPhases; ++p)
			{
				const double frac = static_cast<double>(p) / outPhases;
				double raw[ScalerPass::FixedQ14::kMaxTaps] = {}, dsum = 0.0;
				for (int k = 0; k < outTaps; ++k)
				{
					raw[k] = eval((k - off) - frac);
					dsum += raw[k];
				}
				int sum = 0, best = 0;
				for (int k = 0; k < outTaps; ++k)
				{
					outW[p][k] = static_cast<int>(std::floor(raw[k] / dsum * 16384.0 + 0.5));
					sum += outW[p][k];
					if (std::abs(outW[p][k]) > std::abs(outW[p][best])) best = k;
				}
				outW[p][best] += 16384 - sum;
			}
		}

		// The pre-step-2 BasicChroma loops, written out independently (6 taps a = 3, int32 horizontal intermediate unclamped, the
		// container clamp at the end), using independent analytical Lanczos-3 Q14 tables (zero self-reference to BuildPhaseTable).
		static std::vector<uint16_t> LegacyQ14(const std::vector<uint16_t>& c, const ScalerPass::FixedQ14::Axis& ax,
			const ScalerPass::FixedQ14::Axis& ay)
		{
			int wx[ScalerPass::FixedQ14::kMaxPhases][ScalerPass::FixedQ14::kMaxTaps] = {};
			int wy[ScalerPass::FixedQ14::kMaxPhases][ScalerPass::FixedQ14::kMaxTaps] = {};
			BuildIndependentAnalyticalQ14(Kind::Lanczos, 3, ax.factor, 4 * ax.factor, 6, wx);
			BuildIndependentAnalyticalQ14(Kind::Lanczos, 3, ay.factor, 4 * ay.factor, 6, wy);
			const int W = ax.out, H = ay.out, cw = ax.in, ch = ay.in;
			std::vector<int> hrow(static_cast<size_t>(W) * ch);
			for (int x = 0; x < W; ++x)
			{
				const int n = 4 * x + 2 - ax.s4 - 2 * ax.factor, den = 4 * ax.factor;
				const int i0 = static_cast<int>(std::floor(static_cast<double>(n) / den)), ph = n - i0 * den;
				int lo, hi;
				if (x >= ax.L && x < ax.R) { lo = ax.cL; hi = ax.cR - 1; }
				else if (x < ax.L) { lo = 0; hi = (std::max)(ax.cL - 1, 0); }
				else { lo = (std::min)(ax.cR, cw - 1); hi = cw - 1; }
				for (int y = 0; y < ch; ++y)
				{
					int acc = 0;
					for (int k = 0; k < 6; ++k)
						acc += static_cast<int>(c[static_cast<size_t>(y) * cw + (std::min)((std::max)(i0 - 2 + k, lo), hi)]) * wx[ph][k];
					hrow[static_cast<size_t>(y) * W + x] = (acc + 8192) >> 14;
				}
			}
			std::vector<uint16_t> out(static_cast<size_t>(W) * H);
			for (int y = 0; y < H; ++y)
			{
				const int n = 4 * y + 2 - ay.s4 - 2 * ay.factor, den = 4 * ay.factor;
				const int j0 = static_cast<int>(std::floor(static_cast<double>(n) / den)), ph = n - j0 * den;
				int lo, hi;
				if (y >= ay.L && y < ay.R) { lo = ay.cL; hi = ay.cR - 1; }
				else if (y < ay.L) { lo = 0; hi = (std::max)(ay.cL - 1, 0); }
				else { lo = (std::min)(ay.cR, ch - 1); hi = ch - 1; }
				for (int x = 0; x < W; ++x)
				{
					int acc = 0;
					for (int k = 0; k < 6; ++k)
						acc += hrow[static_cast<size_t>((std::min)((std::max)(j0 - 2 + k, lo), hi)) * W + x] * wy[ph][k];
					out[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((std::min)((std::max)((acc + 8192) >> 14, 0), 65535));
				}
			}
			return out;
		}

		static ScalerPass::FixedQ14::Axis FixedAxis(int out, int factor, int s4, int L, int R)
		{
			ScalerPass::FixedQ14::Axis a;
			a.out = out; a.factor = factor; a.in = (out + factor - 1) / factor; a.s4 = s4;
			a.L = L; a.R = R;
			a.cL = (std::max)(0, (std::min)(a.in, L / factor));
			a.cR = (std::max)(0, (std::min)(a.in, (R + factor - 1) / factor));
			return a;
		}

		// A hard-edged plane with BTB / WTW codes and the container extremes (overshoot reaches both container ends).
		static std::vector<uint16_t> FixedPlane(int w, int h)
		{
			std::vector<uint16_t> v(static_cast<size_t>(w) * h);
			const uint16_t codes[6] = { 0, 1000, 4096, 40000, 63000, 65535 };   // 0, BTB, 10-bit black << 6, mid, WTW, container top
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					v[static_cast<size_t>(y) * w + x] = codes[((x / 2) * 7 + (y / 3) * 5 + x * y) % 6];
			return v;
		}

		TEST_METHOD(FixedQ14ReproducesTheBasicChromaIntegerLoops)
		{
			// Factors 1 / 2 / 4 incl. unequal axes, co-sited / centred / bottom shifts, bars on both axes and none.
			struct Case { int W, H, fx, fy, s4x, s4y, ax0, ax1, ay0, ay1; };
			const Case cases[] = {
				{ 37, 23, 2, 2, -2, -2, 0, 37, 0, 23 },
				{ 37, 23, 2, 2, 0, 0, 5, 31, 3, 20 },
				{ 40, 24, 2, 1, -2, 0, 4, 36, 0, 24 },
				{ 41, 18, 4, 1, -6, 0, 6, 35, 2, 16 },
				{ 33, 29, 4, 2, 0, 2, 0, 33, 4, 25 },
				{ 19, 34, 1, 4, 0, -6, 0, 19, 0, 34 },
			};
			bool hitFloor = false, hitTop = false;
			for (const Case& k : cases)
			{
				const ScalerPass::FixedQ14::Axis ax = FixedAxis(k.W, k.fx, k.s4x, k.ax0, k.ax1);
				const ScalerPass::FixedQ14::Axis ay = FixedAxis(k.H, k.fy, k.s4y, k.ay0, k.ay1);
				const std::vector<uint16_t> src = FixedPlane(ax.in, ay.in);
				std::vector<uint16_t> got;
				Assert::IsTrue(ScalerPass::FixedQ14::Upsample(src.data(), src.size(), ax, ay, Lanczos(3), got));
				Assert::IsTrue(got == LegacyQ14(src, ax, ay), Wide("fixed mode == legacy loops, " + std::to_string(k.W) + "x" +
					std::to_string(k.H) + " f " + std::to_string(k.fx) + "," + std::to_string(k.fy)).c_str());
				hitFloor = hitFloor || std::find(got.begin(), got.end(), uint16_t(0)) != got.end();
				hitTop = hitTop || std::find(got.begin(), got.end(), uint16_t(65535)) != got.end();
			}
			Assert::IsTrue(hitFloor && hitTop, L"overshoot is clamped to the 16-bit container only");
		}

		TEST_METHOD(FixedQ14FlatBtbWtwCodesPassExactly)
		{
			// Every phase sums to exactly 16384: a flat plane at any code (BTB, WTW, 12-bit << 4) comes back unchanged, no
			// video-range clamp, for each separable kernel the mode takes.
			const Spec kernels[4] = { Lanczos(3), Lanczos(2), Plain(Kind::CatmullRom), Plain(Kind::Bilinear) };
			const uint16_t codes[5] = { 0, 1000, 3 << 4, 63000, 65535 };
			for (const Spec& sp : kernels)
				for (int f = 1; f <= 4; f *= 2)
				{
					const ScalerPass::FixedQ14::PhaseTable t = ScalerPass::FixedQ14::BuildPhaseTable(sp, f);
					Assert::AreEqual(ScalerPass::FixedQ14::TapsOf(sp), t.taps);
					for (int p = 0; p < t.phases; ++p)
					{
						int sum = 0;
						for (int k = 0; k < t.taps; ++k) sum += t.w[p][k];
						Assert::AreEqual(16384, sum, L"each phase sums to exactly 16384");
					}
					for (uint16_t code : codes)
					{
						const ScalerPass::FixedQ14::Axis ax = FixedAxis(21, f, 0, 0, 21), ay = FixedAxis(13, 2, -2, 0, 13);
						const std::vector<uint16_t> src(static_cast<size_t>(ax.in) * ay.in, code);
						std::vector<uint16_t> got;
						Assert::IsTrue(ScalerPass::FixedQ14::Upsample(src.data(), src.size(), ax, ay, sp, got));
						for (uint16_t v : got) Assert::AreEqual(static_cast<int>(code), static_cast<int>(v), L"flat stays flat at every code");
					}
				}
		}

		TEST_METHOD(FixedQ14RefusesWhatItCannotRunVisibly)
		{
			namespace F = ScalerPass::FixedQ14;
			const F::Axis ok = FixedAxis(20, 2, 0, 0, 20);
			const std::vector<uint16_t> src(10 * 10, 500);
			std::vector<uint16_t> got(3, 1);
			Assert::IsFalse(F::Upsample(src.data(), src.size(), ok, ok, Plain(Kind::EwaLanczosSharp), got), L"polar refused");
			Assert::IsTrue(got.empty());
			Assert::IsFalse(F::Upsample(src.data(), src.size(), ok, ok, Lanczos(4), got), L"8 taps refused (max 6)");
			Assert::IsFalse(F::Upsample(src.data(), src.size(), FixedAxis(20, 3, 0, 0, 20), ok, Lanczos(3), got), L"factor 3 refused");
			Assert::IsFalse(F::Upsample(src.data(), 99, ok, ok, Lanczos(3), got), L"short source refused");
			Assert::IsTrue(F::GlslHeader("VP", "vp", ok, ok, Plain(Kind::EwaLanczosSharp)).empty());
		}

		TEST_METHOD(FixedQ14GlslIsIntegerOnlyForEveryTapCount)
		{
			namespace F = ScalerPass::FixedQ14;
			const F::Axis ax = FixedAxis(64, 2, -2, 0, 64), ay = FixedAxis(48, 2, 0, 0, 48);
			const std::string h3 = F::GlslHeader("VP", "vp", ax, ay, Lanczos(3)), b3 = F::GlslBody("VP", "vp", Lanczos(3));
			const std::string h2 = F::GlslHeader("VP", "vp", ax, ay, Lanczos(2)), b2 = F::GlslBody("VP", "vp", Lanczos(2));
			Assert::IsTrue(h3.find("const int VPX_W[96]") != std::string::npos && h3.find("const int VPY_W[96]") != std::string::npos);
			Assert::IsTrue(h2.find("const int VPX_W[64]") != std::string::npos);
			Assert::IsTrue(h3.find("#define VP_S4X -2\n") != std::string::npos && h3.find("void vp_range(") != std::string::npos);
			for (const std::string* s : { &h3, &b3, &h2, &b2 })
			{
				Assert::IsTrue(s->find("const float") == std::string::npos, L"no float constant in the arithmetic");
				Assert::IsTrue(s->find('@') == std::string::npos, L"every template token filled");
			}
			Assert::IsTrue(b3.find("VPX_W[phx * 6 + tx]") != std::string::npos && b3.find("iy0 - 2 + ty") != std::string::npos);
			Assert::IsTrue(b2.find("VPX_W[phx * 4 + tx]") != std::string::npos && b2.find("iy0 - 1 + ty") != std::string::npos);
			Assert::IsTrue(b3.find(">> 14") != std::string::npos && b3.find("floor(t * 65535.0 + 0.5)") != std::string::npos &&
				b3.find("texelFetch(vp_src") != std::string::npos && b3.find("imageStore(vp_dst") != std::string::npos);
		}

		// S3-H3 (CPU): Verify FixedQ14::BuildPhaseTable tap-by-tap against independent analytical weights across all 4
		// supported kernels (Bilinear 2-tap, CatmullRom 4-tap, Lanczos2 4-tap, Lanczos3 6-tap) and factors {1, 2, 4},
		// and verify subpixel linear-ramp phase reconstruction across non-zero s4 shifts (with reversed-tap negative control).
		TEST_METHOD(FixedQ14PhaseTablesMatchAnalyticalWeightsAndSubpixelLinearRamp)
		{
			namespace F = ScalerPass::FixedQ14;
			struct KCase { Spec spec; int expectedTaps; bool exactLinear; };
			const KCase kernels[4] = {
				{ Plain(Kind::Bilinear), 2, true },
				{ Plain(Kind::CatmullRom), 4, true },
				{ Lanczos(2), 4, false },
				{ Lanczos(3), 6, false }
			};
			for (const KCase& kc : kernels)
			{
				for (int factor : { 1, 2, 4 })
				{
					const F::PhaseTable got = F::BuildPhaseTable(kc.spec, factor);
					Assert::AreEqual(kc.expectedTaps, got.taps);
					Assert::AreEqual(4 * factor, got.phases);
					int want[F::kMaxPhases][F::kMaxTaps] = {};
					BuildIndependentAnalyticalQ14(kc.spec.kind, kc.spec.radius, factor, got.phases, got.taps, want);
					int reversedMismatches = 0;
					for (int p = 0; p < got.phases; ++p)
						for (int k = 0; k < got.taps; ++k)
						{
							Assert::AreEqual(want[p][k], got.w[p][k], L"BuildPhaseTable tap weight differs from analytical formula");
							if (got.w[p][k] != got.w[p][got.taps - 1 - k])
								++reversedMismatches;
						}
					Assert::IsTrue(reversedMismatches > 0, L"non-symmetric fractional phases must detect tap-order reversal");

					if (kc.exactLinear)
					{
						for (int s4x : { -6, -2, 0, 2 })
						{
							const F::Axis ax = FixedAxis(48, factor, s4x, 0, 48);
							const F::Axis ay = FixedAxis(32, 2, -2, 0, 32);
							std::vector<uint16_t> ramp(static_cast<size_t>(ax.in) * ay.in, 0u);
							for (int cy = 0; cy < ay.in; ++cy)
								for (int cx = 0; cx < ax.in; ++cx)
									ramp[static_cast<size_t>(cy) * ax.in + cx] = static_cast<uint16_t>(8000 + 512 * cx + 384 * cy);
							std::vector<uint16_t> out;
							Assert::IsTrue(F::Upsample(ramp.data(), ramp.size(), ax, ay, kc.spec, out));
							const int marginX = 3 * factor, marginY = 6;
							for (int y = marginY; y < ay.out - marginY; ++y)
								for (int x = marginX; x < ax.out - marginX; ++x)
								{
									const double ux = static_cast<double>(4 * x + 2 - ax.s4 - 2 * ax.factor) / (4.0 * ax.factor);
									const double uy = static_cast<double>(4 * y + 2 - ay.s4 - 2 * ay.factor) / (4.0 * ay.factor);
									const double exact = 8000.0 + 512.0 * ux + 384.0 * uy;
									const int diff = std::abs(static_cast<int>(out[static_cast<size_t>(y) * ax.out + x]) -
										static_cast<int>(std::lround(exact)));
									Assert::IsTrue(diff <= 1, L"subpixel linear ramp phase reconstruction off by > 1 code");
								}
						}
					}
				}
			}
		}
	};

	// --- GPU side (SC-10: scoped inside ScalerPassGpuTests so GPU device helpers never bleed into CPU class) ---
	TEST_CLASS(ScalerPassGpuTests)
	{
		struct GpuDevice
		{
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_dispatch dispatch = nullptr;
			~GpuDevice()
			{
				if (dispatch) pl_dispatch_destroy(&dispatch);
				if (d3d11) pl_d3d11_destroy(&d3d11);
				if (log) pl_log_destroy(&log);
			}
			bool Create()
			{
				pl_log_params lp{};
				lp.log_level = PL_LOG_WARN;
				log = pl_log_create(PL_API_VER, &lp);
				std::string name;
				const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(&name);
				Log("scaler pass GPU tests on: " + name);
				d3d11 = pl_d3d11_create(log, &params);
				if (!d3d11) return false;
				dispatch = pl_dispatch_create(log, d3d11->gpu);
				return dispatch != nullptr;
			}
			pl_gpu Gpu() const { return d3d11->gpu; }
		};

		static pl_tex UploadRaw(pl_gpu gpu, int w, int h, const char* format, const void* data)
		{
			pl_tex_params p{};
			p.w = w; p.h = h; p.format = pl_find_named_fmt(gpu, format); p.sampleable = true; p.initial_data = data;
			return pl_tex_create(gpu, &p);
		}

		// An image (0..1) as a 16-bit unorm single-channel texture, normalised raw / 65535 (what the sampler returns).
		static pl_tex UploadR16(pl_gpu gpu, const Image& im, std::vector<uint16_t>* rawOut = nullptr)
		{
			std::vector<uint16_t> raw(im.v.size());
			for (size_t i = 0; i < raw.size(); ++i) raw[i] = static_cast<uint16_t>(std::lround((std::min)(1.0, (std::max)(0.0, im.v[i])) * 65535.0));
			if (rawOut) *rawOut = raw;
			return UploadRaw(gpu, im.w, im.h, "r16", raw.data());
		}

		// The image the GPU actually samples (the quantised raw values), as the reference input.
		static Image FromRaw(const std::vector<uint16_t>& raw, int w, int h)
		{
			Image im(w, h);
			for (size_t i = 0; i < raw.size(); ++i) im.v[i] = raw[i] / 65535.0;
			return im;
		}

		// A texture read back as raw bytes (any host-readable format the pass produces).
		static bool DownloadBytes(pl_gpu gpu, pl_tex tex, std::vector<uint8_t>& bytes)
		{
			const pl_fmt fmt = tex->params.format;
			pl_tex_params rp{};
			rp.w = tex->params.w; rp.h = tex->params.h; rp.format = fmt; rp.host_readable = true; rp.blit_dst = true;
			pl_tex readable = pl_tex_create(gpu, &rp);
			if (!readable) return false;
			struct ScopedReadable
			{
				pl_gpu g;
				pl_tex t;
				~ScopedReadable() { if (t && g) pl_tex_destroy(g, &t); }
			} readableGuard{ gpu, readable };
			pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable;
			pl_tex_blit(gpu, &bp);
			bytes.assign(static_cast<size_t>(rp.w) * rp.h * fmt->texel_size, 0);
			pl_tex_transfer_params d{}; d.tex = readable; d.ptr = bytes.data();
			return pl_tex_download(gpu, &d);
		}

		// A one-component 32-bit float texture as an image.
		static bool DownloadFloatImage(pl_gpu gpu, pl_tex tex, Image& im)
		{
			const pl_fmt fmt = tex->params.format;
			if (fmt->type != PL_FMT_FLOAT || fmt->component_depth[0] != 32 || fmt->num_components != 1) return false;
			std::vector<uint8_t> bytes;
			if (!DownloadBytes(gpu, tex, bytes)) return false;
			im = Image(tex->params.w, tex->params.h);
			for (size_t i = 0; i < im.v.size(); ++i)
			{
				float f;
				std::memcpy(&f, bytes.data() + i * sizeof(float), sizeof f);
				im.v[i] = f;
			}
			return true;
		}

		static void SetRepr(pl_frame& f)
		{
			f.repr.sys = PL_COLOR_SYSTEM_BT_709; f.repr.levels = PL_COLOR_LEVELS_LIMITED;
			f.repr.bits.sample_depth = 16; f.repr.bits.color_depth = 10; f.repr.bits.bit_shift = 6;
			f.color = pl_color_space_bt709;
		}

		struct GpuCase
		{
			int sw, sh, dw, dh;
			ScalerPass::Axis axis;
		};

		// Counts real libplacebo shader dispatches via pl_dispatch_callback (RAII restore on scope exit).
		struct DispatchCounter
		{
			pl_dispatch dispatch = nullptr;
			int dispatches = 0;

			explicit DispatchCounter(pl_dispatch d) : dispatch(d)
			{
				pl_dispatch_callback(dispatch, this, &DispatchCounter::OnDispatch);
			}
			~DispatchCounter()
			{
				if (dispatch) pl_dispatch_callback(dispatch, nullptr, nullptr);
			}
			DispatchCounter(const DispatchCounter&) = delete;
			DispatchCounter& operator=(const DispatchCounter&) = delete;

			void Reset() { dispatches = 0; }

			static void OnDispatch(void* priv, const pl_dispatch_info*)
			{
				++static_cast<DispatchCounter*>(priv)->dispatches;
			}
		};

		struct ScalerGuard
		{
			pl_gpu gpu = nullptr;
			ScalerPass::Module& mod;
			ScalerGuard(pl_gpu g, ScalerPass::Module& m) : gpu(g), mod(m) {}
			~ScalerGuard() { mod.Release(gpu); }
			ScalerGuard(const ScalerGuard&) = delete;
			ScalerGuard& operator=(const ScalerGuard&) = delete;
		};

		struct RebaseGuard
		{
			pl_gpu gpu = nullptr;
			SourceRebase::Module& mod;
			RebaseGuard(pl_gpu g, SourceRebase::Module& m) : gpu(g), mod(m) {}
			~RebaseGuard() { if (gpu) mod.Release(gpu); }
			RebaseGuard(const RebaseGuard&) = delete;
			RebaseGuard& operator=(const RebaseGuard&) = delete;
		};

		struct TexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~TexGuard() { if (tex && gpu) pl_tex_destroy(gpu, &tex); }
			TexGuard(const TexGuard&) = delete;
			TexGuard& operator=(const TexGuard&) = delete;
		};

		struct TexRefGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex& tex;
			TexRefGuard(pl_gpu g, pl_tex& t) : gpu(g), tex(t) {}
			~TexRefGuard() { if (tex && gpu) pl_tex_destroy(gpu, &tex); }
			TexRefGuard(const TexRefGuard&) = delete;
			TexRefGuard& operator=(const TexRefGuard&) = delete;
		};

		struct ShaderObjGuard
		{
			pl_shader_obj obj = nullptr;
			~ShaderObjGuard() { pl_shader_obj_destroy(&obj); }
			ShaderObjGuard() = default;
			ShaderObjGuard(const ShaderObjGuard&) = delete;
			ShaderObjGuard& operator=(const ShaderObjGuard&) = delete;
		};

		struct FilterGuard
		{
			pl_filter filter = nullptr;
			explicit FilterGuard(pl_filter f) : filter(f) {}
			~FilterGuard() { pl_filter_free(&filter); }
			FilterGuard(const FilterGuard&) = delete;
			FilterGuard& operator=(const FilterGuard&) = delete;
		};

		// High-contrast 2D step pattern (values in [0.05, 0.95], flat near outer edges, sharp interior steps).
		static Image MakeSharpStepImage(int w, int h)
		{
			Image im(w, h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double vx = (x >= w / 2) ? 0.50 : 0.0;
					const double vy = (y >= h / 2) ? 0.40 : 0.0;
					im.at(x, y) = 0.05 + vx + vy;
				}
			return im;
		}

		// Top half: 12-bit horizontal ramp (0..4064 << 4); bottom half: full-swing 0..65535 vertical bars (7-px period).
		static std::vector<uint16_t> MakeRampAndBarsRaw(int w, int h)
		{
			std::vector<uint16_t> raw(static_cast<size_t>(w) * h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					if (y < h / 2)
					{
						const int code12 = (std::min)(4095, (x * 4095) / (std::max)(1, w - 1));
						raw[static_cast<size_t>(y) * w + x] = static_cast<uint16_t>(code12 << 4);
					}
					else
					{
						raw[static_cast<size_t>(y) * w + x] = (((x / 7) & 1) != 0) ? uint16_t(65535) : uint16_t(0);
					}
				}
			return raw;
		}

		static void CompareWithReference(GpuDevice& dev, const GpuCase& c, const Spec& spec, double tolerance, const char* name)
		{
			pl_gpu gpu = dev.Gpu();
			std::vector<uint16_t> raw;
			const Image src = MakeImage(c.sw, c.sh);
			pl_tex tex = UploadR16(gpu, src, &raw);
			TexGuard texGuard(gpu, tex);
			Assert::IsNotNull(tex, L"source upload");
			const Image in = FromRaw(raw, c.sw, c.sh);
			ScalerPass::Module pass;
			ScalerGuard passGuard(gpu, pass);
			ScalerPass::Settings st;
			st.filter = spec;
			st.axis = c.axis;
			st.precision = ScalerPass::Precision::F32;
			ScalerPass::Source s;
			s.tex = tex;
			pl_tex out = nullptr;
			const int argW = c.axis == ScalerPass::Axis::Y ? 0 : c.dw, argH = c.axis == ScalerPass::Axis::X ? 0 : c.dh;
			Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, argW, argH, st, out), Wide(pass.LastError()).c_str());
			Image got;
			Assert::IsTrue(DownloadFloatImage(gpu, out, got), L"readable f32 output");
			Image want;
			if (c.axis == ScalerPass::Axis::X) want = ScalerReference::ResampleAxis(in, true, 0.0, c.sw, c.dw, spec);
			else if (c.axis == ScalerPass::Axis::Y) want = ScalerReference::ResampleAxis(in, false, 0.0, c.sh, c.dh, spec);
			else want = ScalerReference::Resample(in, c.dw, c.dh, spec);
			Assert::AreEqual(want.w, got.w);
			Assert::AreEqual(want.h, got.h);
			const double worst = MaxDiff(want, got) * 1023.0;   // codes at 10-bit
			char line[200];
			std::snprintf(line, sizeof line, "%s: %dx%d -> %dx%d worst %.4f codes (10-bit)", name, c.sw, c.sh, got.w, got.h, worst);
			Log(line);
			Assert::IsTrue(worst <= tolerance, Wide(line).c_str());
		}

	public:
		TEST_METHOD(ScalerGpuParityAtTheBriefsRatios)
		{
			// CPU reference vs GPU within 1 code at 10-bit: each ratio on both axes, then unequal pairs, then downscales.
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			for (double f : kFactors)
			{
				const int dw = static_cast<int>(std::lround(48 * f)), dh = static_cast<int>(std::lround(32 * f));
				CompareWithReference(dev, { 48, 32, dw, dh, ScalerPass::Axis::Both }, Lanczos(3), 1.0, "lanczos3 both");
			}
			const double pairs[3][2] = { { 1.48, 3.75 }, { 2.0, 2.22 }, { 3.0, 1.48 } };
			for (const auto& p : pairs)
				CompareWithReference(dev, { 48, 32, static_cast<int>(std::lround(48 * p[0])), static_cast<int>(std::lround(32 * p[1])), ScalerPass::Axis::Both },
					Lanczos(3), 1.0, "lanczos3 unequal");
			CompareWithReference(dev, { 48, 32, 107, 32, ScalerPass::Axis::X }, Lanczos(3), 1.0, "lanczos3 x only");
			CompareWithReference(dev, { 48, 32, 48, 71, ScalerPass::Axis::Y }, Lanczos(3), 1.0, "lanczos3 y only");
			CompareWithReference(dev, { 96, 64, 48, 32, ScalerPass::Axis::Both }, Lanczos(3), 1.0, "lanczos3 down 2x");
			CompareWithReference(dev, { 96, 64, 26, 17, ScalerPass::Axis::Both }, Lanczos(3), 1.0, "lanczos3 down 3.7x");
			Spec cubic; cubic.kind = Kind::Bicubic; cubic.B = 0.3; cubic.C = 0.35;
			const Spec others[5] = { Plain(Kind::CatmullRom), cubic, Plain(Kind::Hermite), Plain(Kind::Bilinear), Lanczos(2) };
			for (const Spec& s : others)
				CompareWithReference(dev, { 48, 32, 107, 71, ScalerPass::Axis::Both }, s, 1.0, "other kernel 2.22x");
		}

		TEST_METHOD(ScalerGpu12BitRampWithinOneLsbOfTheF32Reference)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			const int w = 256, h = 8;
			std::vector<uint16_t> raw(static_cast<size_t>(w) * h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x) raw[static_cast<size_t>(y) * w + x] = static_cast<uint16_t>((x * 16) << 4);   // 12-bit codes in 16 bits
			pl_tex tex = UploadRaw(gpu, w, h, "r16", raw.data());
			TexGuard texGuard(gpu, tex);
			Assert::IsNotNull(tex);
			const Image in = FromRaw(raw, w, h);
			ScalerPass::Module pass;
			ScalerGuard passGuard(gpu, pass);
			ScalerPass::Settings st;
			st.filter = Lanczos(3);
			st.axis = ScalerPass::Axis::X;
			ScalerPass::Source s;
			s.tex = tex;
			pl_tex out = nullptr;
			const int dw = static_cast<int>(std::lround(w * 3.75));
			Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, dw, 0, st, out), Wide(pass.LastError()).c_str());
			Image got;
			Assert::IsTrue(DownloadFloatImage(gpu, out, got));
			const Image want = ScalerReference::ResampleAxis(in, true, 0.0, w, dw, Lanczos(3));
			const double lsb12 = 1.0 / 4095.0;
			double worst = 0.0;
			double worst10Bit = 0.0;
			for (int x = 0; x < dw; ++x)
			{
				const double g = got.at(x, 3);
				const double wref = want.at(x, 3);
				worst = (std::max)(worst, std::fabs(g - wref));
				const double q10 = std::round(g * 1023.0) / 1023.0;
				worst10Bit = (std::max)(worst10Bit, std::fabs(q10 - wref));
			}
			Log("12-bit ramp 3.75x: worst " + std::to_string(worst / lsb12) + " LSB (10-bit ctrl " + std::to_string(worst10Bit / lsb12) + " LSB)");
			Assert::IsTrue(worst <= lsb12, L"within 1 LSB at 12 bits of the f32 reference");
			Assert::IsTrue(worst10Bit > lsb12,
				L"SC-22 negative control: 10-bit quantized ramp must fail 12-bit <= 1 LSB bound");
		}

		TEST_METHOD(ScalerGpuMigrationIdentityRebaseChromaPasses)
		{
			// ScalerPass(lanczos, ortho, antiring 0.5, chroma, across first, target format) == the chroma planes of
			// SourceRebase::Module::Apply (default separable path), bit for bit.
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			const int w = 256, h = 144, cw = 128, ch = 72;
			const Image luma = MakeImage(w, h), cbi = MakeImage(cw, ch);
			std::vector<uint16_t> craw(static_cast<size_t>(cw) * ch * 2);
			for (size_t i = 0; i < cbi.v.size(); ++i)
			{
				craw[i * 2] = static_cast<uint16_t>(std::lround(cbi.v[i] * 65535.0));
				craw[i * 2 + 1] = static_cast<uint16_t>(std::lround((1.0 - cbi.v[i] * 0.8) * 65535.0));
			}
			pl_tex ytex = UploadR16(gpu, luma), ctex = UploadRaw(gpu, cw, ch, "rg16", craw.data());
			TexGuard ytexGuard(gpu, ytex);
			TexGuard ctexGuard(gpu, ctex);
			Assert::IsTrue(ytex && ctex);
			pl_frame src{};
			src.num_planes = 2;
			src.planes[0].texture = ytex; src.planes[0].components = 1; src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.planes[1].texture = ctex; src.planes[1].components = 2;
			src.planes[1].component_mapping[0] = PL_CHANNEL_CB; src.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			src.planes[1].shift_x = -0.5f;
			SetRepr(src);
			SourceRebase::Module rebase;
			RebaseGuard rebaseGuard(gpu, rebase);
			pl_frame rebased{};
			Assert::IsTrue(rebase.Apply(gpu, dev.dispatch, src, 0.5, 0.5, rebased), Wide(rebase.LastError()).c_str());
			pl_tex want = rebased.planes[1].texture;
			Assert::IsNotNull(want);

			ScalerPass::Module pass;
			ScalerGuard passGuard(gpu, pass);
			ScalerPass::Settings st;
			st.filter = Lanczos(3);
			st.axis = ScalerPass::Axis::Both;
			st.plane = ScalerPass::Plane::Chroma;
			st.order = ScalerPass::Order::AcrossFirst;
			st.antiring = rebase.antiring;
			st.precision = ScalerPass::Precision::Target;
			st.targetFormat = want->params.format;
			ScalerPass::Source s;
			s.tex = ctex;
			pl_tex got = nullptr;
			Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, want->params.w, want->params.h, st, got), Wide(pass.LastError()).c_str());
			Assert::AreEqual(want->params.w, got->params.w);
			Assert::AreEqual(want->params.h, got->params.h);
			std::vector<uint8_t> a, b;
			Assert::IsTrue(DownloadBytes(gpu, want, a) && DownloadBytes(gpu, got, b));
			Assert::IsTrue(a == b, L"ScalerPass chroma == re-base chroma passes, bit for bit");
		}

		TEST_METHOD(ScalerGpuCroppedWindowMatchesLibplaceboOrtho2)
		{
			// ScalerPass(ortho, down first, integer window, antiring) == the faithful ortho branch's libplacebo call
			// sequence as AdaptiveDownscale makes it (quoted here: vertical pass over whole columns ox..ox+w, then
			// the offset rect), rgba32f picture, bit for bit.
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			const int sw = 100, sh = 60, dw = 48, dh = 27;
			const float sx0 = 2.5f, sy0 = 1.5f, sx1 = 98.5f, sy1 = 54.5f;
			std::vector<float> px(static_cast<size_t>(sw) * sh * 4);
			const Image base = MakeImage(sw, sh);
			for (size_t i = 0; i < base.v.size(); ++i)
			{
				px[i * 4] = static_cast<float>(base.v[i]);
				px[i * 4 + 1] = static_cast<float>(1.0 - base.v[i]);
				px[i * 4 + 2] = static_cast<float>(base.v[i] * base.v[i]);
				px[i * 4 + 3] = 1.0f;
			}
			pl_tex tex = UploadRaw(gpu, sw, sh, "rgba32f", px.data());
			TexGuard texGuard(gpu, tex);
			Assert::IsNotNull(tex);
			const float antiring = 0.5f;

			// the quoted sequence
			const int ox = static_cast<int>(std::floor(sx0));
			const int w = (std::max)(1, static_cast<int>(std::ceil(sx1)) - ox);
			const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_LINEAR);
			pl_fmt f32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, caps);
			Assert::IsNotNull(f32);
			pl_tex mid = nullptr, want = nullptr;
			TexRefGuard midGuard(gpu, mid);
			TexRefGuard wantGuard(gpu, want);
			pl_tex_params tp{};
			tp.format = f32; tp.sampleable = true; tp.renderable = true; tp.blit_src = true;
			tp.w = w; tp.h = dh;
			Assert::IsTrue(pl_tex_recreate(gpu, &mid, &tp));
			tp.w = dw; tp.h = dh;
			Assert::IsTrue(pl_tex_recreate(gpu, &want, &tp));
			ShaderObjGuard lut[2];
			for (int pass = 0; pass < 2; ++pass)
			{
				pl_shader sh = pl_dispatch_begin(dev.dispatch);
				pl_sample_src src{};
				src.components = 4;
				if (pass == 0)
				{
					src.tex = tex;
					src.rect = { static_cast<float>(ox), sy0, static_cast<float>(ox + w), sy1 };
					src.new_w = w;
					src.new_h = dh;
				}
				else
				{
					src.tex = mid;
					src.rect = { sx0 - ox, 0.0f, sx1 - ox, static_cast<float>(dh) };
					src.new_w = dw;
					src.new_h = dh;
				}
				pl_sample_filter_params filter{};
				filter.filter = pl_filter_lanczos;
				filter.antiring = antiring;
				filter.lut = &lut[pass].obj;
				pl_dispatch_params dp{};
				dp.shader = &sh;
				dp.target = pass == 0 ? mid : want;
				const bool sampled = pl_shader_sample_ortho2(sh, &src, &filter);
				if (!sampled && sh) pl_dispatch_abort(dev.dispatch, &sh);
				const bool finished = sampled && pl_dispatch_finish(dev.dispatch, &dp);
				Assert::IsTrue(finished);
			}

			ScalerPass::Module pass;
			ScalerGuard passGuard(gpu, pass);
			ScalerPass::Settings st;
			st.filter = Lanczos(3);
			st.axis = ScalerPass::Axis::Both;
			st.order = ScalerPass::Order::DownFirst;
			st.antiring = antiring;
			st.precision = ScalerPass::Precision::F32;
			ScalerPass::Source s;
			s.tex = tex; s.x0 = sx0; s.y0 = sy0; s.x1 = sx1; s.y1 = sy1;
			pl_tex got = nullptr;
			Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, dw, dh, st, got), Wide(pass.LastError()).c_str());
			std::vector<uint8_t> a, b;
			Assert::IsTrue(DownloadBytes(gpu, want, a) && DownloadBytes(gpu, got, b));
			Assert::IsTrue(a == b, L"ScalerPass == the faithful ortho call sequence, bit for bit");
		}

		TEST_METHOD(ScalerGpuPolarFlatStaysFlatAndIsDeterministic)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			const Image flat(40, 30, 0.5);
			pl_tex tex = UploadR16(gpu, flat);
			TexGuard texGuard(gpu, tex);
			Assert::IsNotNull(tex);
			ScalerPass::Module pass;
			ScalerGuard passGuard(gpu, pass);
			ScalerPass::Settings st;
			st.filter = Plain(Kind::EwaLanczosSharp);
			st.axis = ScalerPass::Axis::Both;
			ScalerPass::Source s;
			s.tex = tex;
			pl_tex o1 = nullptr;
			Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, 89, 67, st, o1), Wide(pass.LastError()).c_str());
			Image a, b;
			Assert::IsTrue(DownloadFloatImage(gpu, o1, a));
			for (double v : a.v) Assert::AreEqual(0.5, v, 2e-3);
			pl_tex o2 = nullptr;
			Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, 89, 67, st, o2, 1), Wide(pass.LastError()).c_str());
			Assert::IsTrue(DownloadFloatImage(gpu, o2, b));
			Assert::IsTrue(a.v == b.v, L"deterministic");
			// a polar filter on a single axis is refused visibly
			st.axis = ScalerPass::Axis::X;
			Assert::IsFalse(pass.Apply(gpu, dev.dispatch, s, 89, 0, st, o2));
			Assert::IsFalse(pass.LastError().empty());
		}

		TEST_METHOD(ScalerGpuHalfFloatIsAnnouncedAndLinearLightRefused)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			const Image im = MakeImage(32, 24);
			pl_tex tex = UploadR16(gpu, im);
			TexGuard texGuard(gpu, tex);
			Assert::IsNotNull(tex);
			ScalerPass::Module pass;
			ScalerGuard passGuard(gpu, pass);
			ScalerPass::Settings st;
			st.filter = Lanczos(3);
			ScalerPass::Source s;
			s.tex = tex;
			pl_tex out = nullptr;
			Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, 64, 48, st, out), Wide(pass.LastError()).c_str());
			Assert::IsNotNull(out, L"F32 output texture");
			Assert::IsTrue(pass.Note().empty(), L"f32 default: no downgrade note");
			out = nullptr;
			st.precision = ScalerPass::Precision::F16;
			Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, 64, 48, st, out), Wide(pass.LastError()).c_str());
			Assert::IsNotNull(out, L"F16 output texture");
			Assert::IsFalse(pass.Note().empty(), L"f16 is visible (no silent fallback)");
			st.precision = ScalerPass::Precision::F32;
			st.light = ScalerPass::Light::Linear;
			Assert::IsFalse(pass.Apply(gpu, dev.dispatch, s, 64, 48, st, out));
			Assert::IsFalse(pass.LastError().empty());
		}

		TEST_METHOD(ScalerGpuSingleAxisKeepsItsWindow)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			pl_tex tex = UploadR16(gpu, MakeImage(32, 24));
			TexGuard texGuard(gpu, tex);
			Assert::IsNotNull(tex);
			ScalerPass::Module pass;
			ScalerGuard passGuard(gpu, pass);
			ScalerPass::Settings st;
			st.filter = Lanczos(3);
			st.axis = ScalerPass::Axis::X;
			ScalerPass::Source s;
			s.tex = tex;
			pl_tex out = nullptr;
			Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, 70, 0, st, out), Wide(pass.LastError()).c_str());
			Assert::AreEqual(24, out->params.h);
			Assert::IsFalse(pass.Apply(gpu, dev.dispatch, s, 70, 25, st, out), L"a mismatched unscaled axis is refused");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ScalerGpuTiming)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ScalerGpuTiming)
		{
			// Hardware benchmark (VP_TEST_BENCH=1 + VP_TEST_GPU=hardware): 1920x1080 -> 3840x2160 luma, one ScalerPass call,
			// median over 40 frames with pl_gpu_finish per frame, plus final-frame pixel parity verification outside the timed loop.
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "ScalerGpuTiming",
				HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1"))
				return;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, "ScalerGpuTiming",
				ExtendedRangeGpuProbe::OnHardwareGpu(), "VP_TEST_GPU=hardware only; not run"))
				return;
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			std::vector<uint16_t> raw(1920u * 1080u);
			for (int y = 0; y < 1080; ++y)
				for (int x = 0; x < 1920; ++x) raw[static_cast<size_t>(y) * 1920 + x] = static_cast<uint16_t>((((x >> 5) + (y >> 5)) & 1 ? 40000 : 20000) + ((x * 7 + y * 13) & 63));
			pl_tex tex = UploadRaw(gpu, 1920, 1080, "r16", raw.data());
			TexGuard texGuard(gpu, tex);
			Assert::IsNotNull(tex);
			const Spec specs[2] = { Lanczos(3), Plain(Kind::EwaLanczosSharp) };
			for (const Spec& spec : specs)
			{
				ScalerPass::Module pass;
				ScalerGuard passGuard(gpu, pass);
				ScalerPass::Settings st;
				st.filter = spec;
				st.axis = ScalerPass::Axis::Both;
				st.precision = ScalerPass::Precision::Target;
				ScalerPass::Source s;
				s.tex = tex;
				std::vector<double> ms;
				pl_tex lastOut = nullptr;
				for (int k = 0; k < 40; ++k)
				{
					pl_tex out = nullptr;
					pl_gpu_finish(gpu);
					const auto t0 = std::chrono::steady_clock::now();
					Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, 3840, 2160, st, out), Wide(pass.LastError()).c_str());
					Assert::IsNotNull(out, L"scaler output texture must be non-null");
					pl_gpu_finish(gpu);
					ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
					lastOut = out;
				}
				std::sort(ms.begin(), ms.end());
				const double medianMs = ms[ms.size() / 2];
				Assert::IsTrue(std::isfinite(medianMs) && medianMs > 0.0, L"median GPU timing must be finite and positive");

				// S3-L2: Verify output pixel accuracy on the untimed final frame.
				Assert::AreEqual(3840, lastOut->params.w);
				Assert::AreEqual(2160, lastOut->params.h);
				std::vector<uint8_t> outBytes;
				Assert::IsTrue(DownloadBytes(gpu, lastOut, outBytes), L"ScalerGpuTiming output must be downloadable");
				const pl_fmt outFmt = lastOut->params.format;
				auto readNorm = [&](int ox, int oy) -> double {
					const size_t idx = static_cast<size_t>(oy) * 3840u + static_cast<size_t>(ox);
					if (outFmt->type == PL_FMT_FLOAT && outFmt->component_depth[0] == 32)
					{
						float f = 0.0f;
						std::memcpy(&f, outBytes.data() + idx * sizeof(float), sizeof(float));
						return f;
					}
					uint16_t u = 0;
					std::memcpy(&u, outBytes.data() + idx * sizeof(uint16_t), sizeof(uint16_t));
					return u / 65535.0;
				};
				// Checker block (0,0) -> source [0..31]x[0..31] (~20031/65535) vs block (1,0) -> source [32..63]x[0..31] (~40031/65535).
				const double gotLo = readNorm(32, 32);
				const double gotHi = readNorm(96, 32);
				Assert::IsTrue(std::fabs(gotLo - (20031.0 / 65535.0)) < 2e-3 && std::fabs(gotHi - (40031.0 / 65535.0)) < 2e-3,
					L"ScalerGpuTiming output pixels must match source checker levels");

				char line[200];
				std::snprintf(line, sizeof line, "ScalerPass 1080->2160 luma (%s): median %.3f ms over %zu frames (first %.3f ms)",
					pass.Status().c_str(), medianMs, ms.size(), ms.front());
				Log(line);
			}
		}

		// S3-H3 (GPU): Compile and execute FixedQ14::GlslHeader + FixedQ14::GlslBody on WARP across 2-tap (Bilinear),
		// 4-tap (CatmullRom & Lanczos2), and 6-tap (Lanczos3) kernels x factors {1, 2, 4} with non-zero s4 shifts and
		// letterbox active intervals, asserting 0-code byte-exact equality with FixedQ14::Upsample on both RG16 channels.
		BEGIN_TEST_METHOD_ATTRIBUTE(FixedQ14GeneratedGlslMatchesCpuZeroCodesForAllTapCounts)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FixedQ14GeneratedGlslMatchesCpuZeroCodesForAllTapCounts)
		{
			namespace F = ScalerPass::FixedQ14;
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			pl_fmt rg16SrcFmt = pl_find_named_fmt(gpu, "rg16");
			const auto dstCaps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_BLITTABLE);
			pl_fmt rg16DstFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16, dstCaps);
			Assert::IsTrue(rg16SrcFmt != nullptr && rg16DstFmt != nullptr, L"rg16 sampleable/storable format required");

			const Spec kernels[4] = {
				Plain(Kind::Bilinear),     // 2 taps (@T=2, @O=0)
				Plain(Kind::CatmullRom),   // 4 taps (@T=4, @O=1)
				Lanczos(2),                // 4 taps (@T=4, @O=1)
				Lanczos(3)                 // 6 taps (@T=6, @O=2)
			};
			struct Geom { int W, H, fx, fy, s4x, s4y, ax0, ax1, ay0, ay1; };
			const Geom geoms[3] = {
				{ 36, 24, 1, 2, 0, -2, 0, 36, 0, 24 },
				{ 38, 26, 2, 2, -2, 0, 4, 34, 4, 22 },
				{ 40, 24, 4, 2, -6, 2, 8, 32, 2, 22 }
			};

			const uint16_t palette[6] = { 0u, 1000u, 4096u, 32768u, 62000u, 65535u };
			for (const Spec& sp : kernels)
			{
				for (const Geom& gm : geoms)
				{
					const F::Axis ax = ScalerModelTests::FixedAxis(gm.W, gm.fx, gm.s4x, gm.ax0, gm.ax1);
					const F::Axis ay = ScalerModelTests::FixedAxis(gm.H, gm.fy, gm.s4y, gm.ay0, gm.ay1);

					std::vector<uint16_t> ch0(static_cast<size_t>(ax.in) * ay.in);
					std::vector<uint16_t> ch1(static_cast<size_t>(ax.in) * ay.in);
					std::vector<uint16_t> packedIn(ch0.size() * 2u);
					for (int y = 0; y < ay.in; ++y)
						for (int x = 0; x < ax.in; ++x)
						{
							const size_t idx = static_cast<size_t>(y) * ax.in + x;
							const bool inBar = (x < ax.cL || x >= ax.cR || y < ay.cL || y >= ay.cR);
							ch0[idx] = inBar ? 32768u : palette[(x * 5 + y * 3 + x * y) % 6];
							ch1[idx] = inBar ? 4096u : static_cast<uint16_t>(1200 + ((x * 911 + y * 353) & 0x7FFFu));
							packedIn[idx * 2u + 0] = ch0[idx];
							packedIn[idx * 2u + 1] = ch1[idx];
						}

					std::vector<uint16_t> want0, want1;
					Assert::IsTrue(F::Upsample(ch0.data(), ch0.size(), ax, ay, sp, want0));
					Assert::IsTrue(F::Upsample(ch1.data(), ch1.size(), ax, ay, sp, want1));

					pl_tex_params spTex{};
					spTex.w = ax.in; spTex.h = ay.in; spTex.format = rg16SrcFmt; spTex.sampleable = true; spTex.initial_data = packedIn.data();
					pl_tex srcTex = pl_tex_create(gpu, &spTex);
					TexGuard srcTexGuard(gpu, srcTex);
					pl_tex_params dpTex{};
					dpTex.w = ax.out; dpTex.h = ay.out; dpTex.format = rg16DstFmt; dpTex.sampleable = true; dpTex.storable = true; dpTex.blit_src = true;
					pl_tex dstTex = pl_tex_create(gpu, &dpTex);
					TexGuard dstTexGuard(gpu, dstTex);
					Assert::IsTrue(srcTex != nullptr && dstTex != nullptr);

					const std::string header = F::GlslHeader("FX", "fx", ax, ay, sp);
					const std::string body = F::GlslBody("FX", "fx", sp);
					Assert::IsFalse(header.empty() || body.empty());

					pl_shader_desc descs[2] = {};
					descs[0].desc.name = "fx_src";
					descs[0].desc.type = PL_DESC_SAMPLED_TEX;
					descs[0].binding.object = srcTex;
					descs[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
					descs[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
					descs[1].desc.name = "fx_dst";
					descs[1].desc.type = PL_DESC_STORAGE_IMG;
					descs[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
					descs[1].binding.object = dstTex;

					pl_custom_shader cs{};
					cs.description = "FixedQ14 multi-tap GPU parity test";
					cs.header = header.c_str();
					cs.body = body.c_str();
					cs.input = PL_SHADER_SIG_NONE;
					cs.output = PL_SHADER_SIG_NONE;
					cs.descriptors = descs;
					cs.num_descriptors = 2;
					cs.compute = true;
					cs.compute_group_size[0] = 16;
					cs.compute_group_size[1] = 16;

					pl_shader sh = pl_dispatch_begin(dev.dispatch);
					const bool compiled = pl_shader_custom(sh, &cs);
					if (!compiled)
					{
						if (sh) pl_dispatch_abort(dev.dispatch, &sh);
						Assert::Fail(L"FixedQ14 generated GLSL failed to compile on WARP");
					}
					pl_dispatch_compute_params cp{};
					cp.shader = &sh;
					cp.dispatch_size[0] = (ax.out + 15) / 16;
					cp.dispatch_size[1] = (ay.out + 15) / 16;
					cp.dispatch_size[2] = 1;
					const bool ran = pl_dispatch_compute(dev.dispatch, &cp);
					Assert::IsTrue(ran, L"FixedQ14 generated GLSL compute dispatch failed");

					std::vector<uint8_t> rawOut;
					Assert::IsTrue(DownloadBytes(gpu, dstTex, rawOut));

					Assert::AreEqual(want0.size() * 4u, rawOut.size());
					for (size_t i = 0; i < want0.size(); ++i)
					{
						uint16_t gotPair[2] = {};
						std::memcpy(gotPair, rawOut.data() + i * 4u, 4u);
						Assert::AreEqual(static_cast<int>(want0[i]), static_cast<int>(gotPair[0]),
							L"FixedQ14 GPU channel 0 diverged from CPU FixedQ14::Upsample (must be 0-code exact)");
						Assert::AreEqual(static_cast<int>(want1[i]), static_cast<int>(gotPair[1]),
							L"FixedQ14 GPU channel 1 diverged from CPU FixedQ14::Upsample (must be 0-code exact)");
					}
				}
			}
		}

		// Q#11 (GEM-080): Axis::Both must bypass 2-pass ortho on exact 1:1 identity, collapse to a single
		// ortho pass when only one axis scales, match ScalerReference / explicit single-axis passes, and
		// destroy unused temps[slot] in VRAM (both AcrossFirst and DownFirst orders).
		BEGIN_TEST_METHOD_ATTRIBUTE(OneToOneAndSingleAxisBothBypassMatchReferenceAndFreeTemp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OneToOneAndSingleAxisBothBypassMatchReferenceAndFreeTemp)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 128, sh = 96;
			const double lsb12 = 1.0 / 4095.0;
			std::vector<uint16_t> raw;
			const Image srcImg = MakeImage(sw, sh);
			TexGuard srcTex(gpu, UploadR16(gpu, srcImg, &raw));
			Assert::IsNotNull(srcTex.tex, L"source upload");
			const Image in = FromRaw(raw, sw, sh);

			// Reference explicit single-axis outputs on an independent module so slot-0 VRAM accounting stays isolated.
			Image explicitX, explicitY;
			{
				ScalerPass::Module refPass;
				ScalerGuard refGuard(gpu, refPass);
				ScalerPass::Source s;
				s.tex = srcTex.tex;

				ScalerPass::Settings stX;
				stX.filter = Lanczos(3);
				stX.axis = ScalerPass::Axis::X;
				stX.precision = ScalerPass::Precision::F32;
				pl_tex outX = nullptr;
				Assert::IsTrue(refPass.Apply(gpu, dev.dispatch, s, 96, 0, stX, outX), Wide(refPass.LastError()).c_str());
				Assert::IsTrue(DownloadFloatImage(gpu, outX, explicitX), L"readable explicit Axis::X f32 output");

				ScalerPass::Settings stY;
				stY.filter = Lanczos(3);
				stY.axis = ScalerPass::Axis::Y;
				stY.precision = ScalerPass::Precision::F32;
				pl_tex outY = nullptr;
				Assert::IsTrue(refPass.Apply(gpu, dev.dispatch, s, 0, 64, stY, outY), Wide(refPass.LastError()).c_str());
				Assert::IsTrue(DownloadFloatImage(gpu, outY, explicitY), L"readable explicit Axis::Y f32 output");
			}

			const Image wantX = ScalerReference::ResampleAxis(in, true, 0.0, sw, 96, Lanczos(3));
			const Image wantY = ScalerReference::ResampleAxis(in, false, 0.0, sh, 64, Lanczos(3));

			// Same-format blittable r32f source (RAII TexGuard) for full-frame and sub-crop 1:1 blit checks.
			std::vector<float> f32Data(in.v.size());
			for (size_t i = 0; i < in.v.size(); ++i) f32Data[i] = static_cast<float>(in.v[i]);
			pl_fmt r32fFmt = pl_find_named_fmt(gpu, "r32f");
			Assert::IsNotNull(r32fFmt, L"r32f format");
			const bool r32fBlittable = (r32fFmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			pl_tex_params f32Tp{};
			f32Tp.w = sw;
			f32Tp.h = sh;
			f32Tp.format = r32fFmt;
			f32Tp.sampleable = true;
			f32Tp.blit_src = r32fBlittable;
			f32Tp.initial_data = f32Data.data();
			TexGuard f32Src(gpu, pl_tex_create(gpu, &f32Tp));
			Assert::IsNotNull(f32Src.tex, L"blittable r32f source upload");

			// Integer sub-crop references + same-input negative controls (ix0=16, iy0=8, 64x48 inside 128x96).
			const int subIx0 = 16, subIy0 = 8;
			const int subW = 64, subH = 48;
			const int subOutW = 48;
			Image wantSubId(subW, subH);
			Image originZeroSubId(subW, subH);
			for (int y = 0; y < subH; ++y)
				for (int x = 0; x < subW; ++x)
				{
					wantSubId.at(x, y) = in.at(x + subIx0, y + subIy0);
					originZeroSubId.at(x, y) = in.at(x, y);
				}
			Assert::IsTrue(MaxDiff(wantSubId, originZeroSubId) > 0.1,
				L"sub-crop 1:1 negative control: origin-(0,0) crop must differ from origin-(16,8) crop by > 0.1");

			const Image wantSubXFull = ScalerReference::ResampleAxis(
				in, true, static_cast<double>(subIx0), static_cast<double>(subIx0 + subW), subOutW, Lanczos(3));
			Image wantSubX(subOutW, subH);
			Image originZeroYSubX(subOutW, subH);
			for (int y = 0; y < subH; ++y)
				for (int x = 0; x < subOutW; ++x)
				{
					wantSubX.at(x, y) = wantSubXFull.at(x, y + subIy0);
					originZeroYSubX.at(x, y) = wantSubXFull.at(x, y);
				}
			Assert::IsTrue(MaxDiff(wantSubX, originZeroYSubX) > 0.1,
				L"sub-crop X-scale negative control: rows 0..47 must differ from rows 8..55 by > 0.1");

			DispatchCounter counter(dev.dispatch);
			const ScalerPass::Order orders[2] = { ScalerPass::Order::AcrossFirst, ScalerPass::Order::DownFirst };
			for (ScalerPass::Order order : orders)
			{
				const char* orderName = order == ScalerPass::Order::AcrossFirst ? "AcrossFirst" : "DownFirst";
				ScalerPass::Module pass;
				ScalerGuard passGuard(gpu, pass);
				ScalerPass::Settings st;
				st.filter = Lanczos(3);
				st.axis = ScalerPass::Axis::Both;
				st.order = order;
				st.precision = ScalerPass::Precision::F32;
				ScalerPass::Source s;
				s.tex = srcTex.tex;

				auto runTwoAxisBaseline = [&](int& outDispatches, size_t& outTwoAxisBytes) {
					pl_tex out2d = nullptr;
					counter.Reset();
					Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, 96, 64, st, out2d), Wide(pass.LastError()).c_str());
					outDispatches = counter.dispatches;
					Assert::IsNotNull(out2d, L"two-axis output texture");
					Assert::AreEqual(96, out2d->params.w);
					Assert::AreEqual(64, out2d->params.h);
					Assert::AreEqual(2, outDispatches, Wide(std::string(orderName) + " two-axis baseline must run 2 ortho dispatches").c_str());
					outTwoAxisBytes = pass.TextureBytes();
					const size_t outBytesTwoAxis = static_cast<size_t>(96) * 64 * out2d->params.format->texel_size;
					Assert::IsTrue(outTwoAxisBytes > outBytesTwoAxis,
						Wide(std::string(orderName) + " two-axis baseline must hold temps[slot] in VRAM").c_str());
					Image got2d;
					Assert::IsTrue(DownloadFloatImage(gpu, out2d, got2d), L"readable two-axis f32 output");
					const Image want2d = ScalerReference::Resample(in, 96, 64, Lanczos(3), order == ScalerPass::Order::DownFirst);
					Assert::IsTrue(MaxDiff(want2d, got2d) * 1023.0 <= 1.0,
						Wide(std::string(orderName) + " two-axis baseline matches reference within 1 code at 10-bit").c_str());
				};

				// (a) Two-axis baseline (128x96 -> 96x64): establishes temps[0] in VRAM.
				int twoAxisDispatches = 0;
				size_t twoAxisBytes = 0;
				runTwoAxisBaseline(twoAxisDispatches, twoAxisBytes);

				// (b) Exact 1:1 identity (128x96 -> 128x96, zero siting shift, full crop):
				//     must bypass 2-pass ortho, match source within <= 1e-5, and free unused temps[0].
				{
					pl_tex outId = nullptr;
					counter.Reset();
					Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, sw, sh, st, outId), Wide(pass.LastError()).c_str());
					const int idDispatches = counter.dispatches;
					Assert::IsNotNull(outId, L"1:1 identity output texture");
					Assert::AreEqual(sw, outId->params.w);
					Assert::AreEqual(sh, outId->params.h);
					Assert::IsTrue(idDispatches < twoAxisDispatches,
						Wide(std::string(orderName) + " exact 1:1 identity must bypass 2-pass ortho (< 2 dispatches)").c_str());
					const size_t idBytes = pass.TextureBytes();
					const size_t outBytesId = static_cast<size_t>(sw) * sh * outId->params.format->texel_size;
					Assert::IsTrue(idBytes < twoAxisBytes,
						Wide(std::string(orderName) + " 1:1 identity must free unused temps[slot] (< twoAxisBytes)").c_str());
					Assert::AreEqual(outBytesId, idBytes,
						Wide(std::string(orderName) + " 1:1 identity must retain only output texture bytes (zero temp bytes)").c_str());
					Image gotId;
					Assert::IsTrue(DownloadFloatImage(gpu, outId, gotId), L"readable 1:1 identity f32 output");
					const double errId = MaxDiff(in, gotId);
					char line[512];
					std::snprintf(line, sizeof line, "GEM-080 %s 1:1 identity: dispatches=%d texBytes=%zu maxDiff=%.3e",
						orderName, idDispatches, idBytes, errId);
					Log(line);
					Assert::IsTrue(errId <= 1e-5, Wide(line).c_str());

					// Also exercise same-format blittable r32f -> r32f 1:1 identity (direct pl_tex_blit when blittable).
					ScalerPass::Source sf;
					sf.tex = f32Src.tex;
					pl_tex outF32 = nullptr;
					counter.Reset();
					Assert::IsTrue(pass.Apply(gpu, dev.dispatch, sf, sw, sh, st, outF32), Wide(pass.LastError()).c_str());
					const int blitDispatches = counter.dispatches;
					Assert::IsNotNull(outF32, L"r32f 1:1 identity output texture");
					Assert::IsTrue(blitDispatches < twoAxisDispatches,
						Wide(std::string(orderName) + " same-format blittable 1:1 identity must bypass 2-pass ortho (< 2 dispatches)").c_str());
					if (r32fBlittable)
					{
						Assert::AreEqual(0, blitDispatches,
							Wide(std::string(orderName) + " same-format blittable r32f 1:1 identity must use pl_tex_blit (0 dispatches)").c_str());
						Assert::IsTrue(pass.Status().find("[1:1 blit]") != std::string::npos,
							Wide(std::string(orderName) + " same-format blittable r32f 1:1 identity must report [1:1 blit] in Status()").c_str());
					}
					const size_t blitBytes = pass.TextureBytes();
					const size_t outBytesF32 = static_cast<size_t>(sw) * sh * outF32->params.format->texel_size;
					Assert::AreEqual(outBytesF32, blitBytes,
						Wide(std::string(orderName) + " same-format blittable 1:1 identity must retain only output texture bytes").c_str());
					Image gotF32;
					Assert::IsTrue(DownloadFloatImage(gpu, outF32, gotF32), L"readable r32f 1:1 identity output");
					const double errF32 = MaxDiff(in, gotF32);
					std::snprintf(line, sizeof line, "GEM-080 %s r32f 1:1 identity: blittable=%d dispatches=%d maxDiff=%.3e status=%s",
						orderName, r32fBlittable ? 1 : 0, blitDispatches, errF32, pass.Status().c_str());
					Log(line);
					Assert::IsTrue(errF32 <= 1e-5, Wide(line).c_str());
				}

				// Re-establish temps[0] before single-axis X collapse so transition 2-axis -> X-only is proven directly.
				runTwoAxisBaseline(twoAxisDispatches, twoAxisBytes);

				// (c1) Single-axis X via Axis::Both (128x96 -> 96x96): X scales, Y is exact 1:1.
				{
					pl_tex outX = nullptr;
					counter.Reset();
					Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, 96, sh, st, outX), Wide(pass.LastError()).c_str());
					const int xDispatches = counter.dispatches;
					Assert::IsNotNull(outX, L"single-axis X output texture");
					Assert::AreEqual(96, outX->params.w);
					Assert::AreEqual(sh, outX->params.h);
					Assert::AreEqual(1, xDispatches,
						Wide(std::string(orderName) + " single-axis X via Axis::Both must collapse to 1 ortho dispatch").c_str());
					const size_t xBytes = pass.TextureBytes();
					const size_t outBytesX = static_cast<size_t>(96) * sh * outX->params.format->texel_size;
					Assert::IsTrue(xBytes < twoAxisBytes,
						Wide(std::string(orderName) + " single-axis X via Axis::Both must free unused temps[slot]").c_str());
					Assert::AreEqual(outBytesX, xBytes,
						Wide(std::string(orderName) + " single-axis X via Axis::Both must retain only output texture bytes (zero temp bytes)").c_str());
					Image gotX;
					Assert::IsTrue(DownloadFloatImage(gpu, outX, gotX), L"readable single-axis X f32 output");
					const double refErrX = MaxDiff(wantX, gotX);
					const double explicitDiffX = MaxDiff(explicitX, gotX);
					char line[256];
					std::snprintf(line, sizeof line, "GEM-080 %s Axis::Both X-only 128x96->96x96: dispatches=%d texBytes=%zu refErr=%.4f LSB12 vsAxisX=%.3e",
						orderName, xDispatches, xBytes, refErrX / lsb12, explicitDiffX);
					Log(line);
					Assert::IsTrue(refErrX <= lsb12, Wide(line).c_str());
					Assert::IsTrue(explicitDiffX <= 1e-6, Wide(std::string(orderName) + " Axis::Both X-only must match explicit Axis::X").c_str());
				}

				// Re-establish temps[0] before single-axis Y collapse so transition 2-axis -> Y-only is proven directly.
				runTwoAxisBaseline(twoAxisDispatches, twoAxisBytes);

				// (c2) Single-axis Y via Axis::Both (128x96 -> 128x64): Y scales, X is exact 1:1.
				{
					pl_tex outY = nullptr;
					counter.Reset();
					Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, sw, 64, st, outY), Wide(pass.LastError()).c_str());
					const int yDispatches = counter.dispatches;
					Assert::IsNotNull(outY, L"single-axis Y output texture");
					Assert::AreEqual(sw, outY->params.w);
					Assert::AreEqual(64, outY->params.h);
					Assert::AreEqual(1, yDispatches,
						Wide(std::string(orderName) + " single-axis Y via Axis::Both must collapse to 1 ortho dispatch").c_str());
					const size_t yBytes = pass.TextureBytes();
					const size_t outBytesY = static_cast<size_t>(sw) * 64 * outY->params.format->texel_size;
					Assert::IsTrue(yBytes < twoAxisBytes,
						Wide(std::string(orderName) + " single-axis Y via Axis::Both must free unused temps[slot]").c_str());
					Assert::AreEqual(outBytesY, yBytes,
						Wide(std::string(orderName) + " single-axis Y via Axis::Both must retain only output texture bytes (zero temp bytes)").c_str());
					Image gotY;
					Assert::IsTrue(DownloadFloatImage(gpu, outY, gotY), L"readable single-axis Y f32 output");
					const double refErrY = MaxDiff(wantY, gotY);
					const double explicitDiffY = MaxDiff(explicitY, gotY);
					char line[256];
					std::snprintf(line, sizeof line, "GEM-080 %s Axis::Both Y-only 128x96->128x64: dispatches=%d texBytes=%zu refErr=%.4f LSB12 vsAxisY=%.3e",
						orderName, yDispatches, yBytes, refErrY / lsb12, explicitDiffY);
					Log(line);
					Assert::IsTrue(refErrY <= lsb12, Wide(line).c_str());
					Assert::IsTrue(explicitDiffY <= 1e-6, Wide(std::string(orderName) + " Axis::Both Y-only must match explicit Axis::Y").c_str());
				}

				// Re-establish temps[0] before integer sub-crop 1:1 bypass.
				runTwoAxisBaseline(twoAxisDispatches, twoAxisBytes);

				// (d1) Exact 1:1 integer sub-crop (ix0=16, iy0=8, 64x48 inside 128x96):
				//      must bypass 2-pass ortho, free temps[0], and match in.at(x+16, y+8) within <= 1e-5
				//      on both r16->r32f single-pass and blittable r32f->r32f pl_tex_blit (src_rc offset).
				{
					ScalerPass::Source subSrc;
					subSrc.tex = srcTex.tex;
					subSrc.x0 = static_cast<float>(subIx0);
					subSrc.y0 = static_cast<float>(subIy0);
					subSrc.x1 = static_cast<float>(subIx0 + subW);
					subSrc.y1 = static_cast<float>(subIy0 + subH);

					pl_tex outSubId = nullptr;
					counter.Reset();
					Assert::IsTrue(pass.Apply(gpu, dev.dispatch, subSrc, subW, subH, st, outSubId), Wide(pass.LastError()).c_str());
					const int subIdDispatches = counter.dispatches;
					Assert::IsNotNull(outSubId, L"integer sub-crop 1:1 output texture");
					Assert::AreEqual(subW, outSubId->params.w);
					Assert::AreEqual(subH, outSubId->params.h);
					Assert::IsTrue(subIdDispatches < twoAxisDispatches,
						Wide(std::string(orderName) + " integer sub-crop 1:1 must bypass 2-pass ortho (< 2 dispatches)").c_str());
					const size_t subIdBytes = pass.TextureBytes();
					const size_t outBytesSubId = static_cast<size_t>(subW) * subH * outSubId->params.format->texel_size;
					Assert::IsTrue(subIdBytes < twoAxisBytes,
						Wide(std::string(orderName) + " integer sub-crop 1:1 must free unused temps[slot]").c_str());
					Assert::AreEqual(outBytesSubId, subIdBytes,
						Wide(std::string(orderName) + " integer sub-crop 1:1 must retain only output texture bytes").c_str());
					Image gotSubId;
					Assert::IsTrue(DownloadFloatImage(gpu, outSubId, gotSubId), L"readable integer sub-crop 1:1 f32 output");
					const double errSubId = MaxDiff(wantSubId, gotSubId);
					char line[512];
					std::snprintf(line, sizeof line, "GEM-080 %s integer sub-crop 1:1 (16,8)+64x48: dispatches=%d texBytes=%zu maxDiff=%.3e",
						orderName, subIdDispatches, subIdBytes, errSubId);
					Log(line);
					Assert::IsTrue(errSubId <= 1e-5, Wide(line).c_str());

					// Also verify same-format blittable r32f integer sub-crop honours src_rc=(ix0,iy0).
					ScalerPass::Source f32SubSrc = subSrc;
					f32SubSrc.tex = f32Src.tex;
					pl_tex outSubF32 = nullptr;
					counter.Reset();
					Assert::IsTrue(pass.Apply(gpu, dev.dispatch, f32SubSrc, subW, subH, st, outSubF32), Wide(pass.LastError()).c_str());
					const int subBlitDispatches = counter.dispatches;
					Assert::IsNotNull(outSubF32, L"r32f integer sub-crop 1:1 output texture");
					Assert::AreEqual(subW, outSubF32->params.w);
					Assert::AreEqual(subH, outSubF32->params.h);
					Assert::IsTrue(subBlitDispatches < twoAxisDispatches,
						Wide(std::string(orderName) + " r32f integer sub-crop 1:1 must bypass 2-pass ortho (< 2 dispatches)").c_str());
					if (r32fBlittable)
					{
						Assert::AreEqual(0, subBlitDispatches,
							Wide(std::string(orderName) + " r32f integer sub-crop 1:1 must use pl_tex_blit (0 dispatches)").c_str());
						Assert::IsTrue(pass.Status().find("[1:1 blit]") != std::string::npos,
							Wide(std::string(orderName) + " r32f integer sub-crop 1:1 must report [1:1 blit] in Status()").c_str());
					}
					const size_t subBlitBytes = pass.TextureBytes();
					const size_t outBytesSubF32 = static_cast<size_t>(subW) * subH * outSubF32->params.format->texel_size;
					Assert::AreEqual(outBytesSubF32, subBlitBytes,
						Wide(std::string(orderName) + " r32f integer sub-crop 1:1 must retain only output texture bytes").c_str());
					Image gotSubF32;
					Assert::IsTrue(DownloadFloatImage(gpu, outSubF32, gotSubF32), L"readable r32f integer sub-crop 1:1 output");
					const double errSubF32 = MaxDiff(wantSubId, gotSubF32);
					std::snprintf(line, sizeof line, "GEM-080 %s r32f integer sub-crop 1:1 (16,8)+64x48: blittable=%d dispatches=%d maxDiff=%.3e status=%s",
						orderName, r32fBlittable ? 1 : 0, subBlitDispatches, errSubF32, pass.Status().c_str());
					Log(line);
					Assert::IsTrue(errSubF32 <= 1e-5, Wide(line).c_str());
				}

				// Re-establish temps[0] before single-axis X-scale with integer Y sub-crop.
				runTwoAxisBaseline(twoAxisDispatches, twoAxisBytes);

				// (d2) Single-axis X-scale with integer Y sub-crop (ix0=16, iy0=8, [16,80)x[8,56) -> 48x48):
				//      X scales 64->48 while Y stays exact integer sub-crop on rows 8..55;
				//      must collapse to 1 ortho dispatch, free temps[0], and match ScalerReference within <= 1/4095.
				{
					ScalerPass::Source subSrc;
					subSrc.tex = srcTex.tex;
					subSrc.x0 = static_cast<float>(subIx0);
					subSrc.y0 = static_cast<float>(subIy0);
					subSrc.x1 = static_cast<float>(subIx0 + subW);
					subSrc.y1 = static_cast<float>(subIy0 + subH);

					pl_tex outSubX = nullptr;
					counter.Reset();
					Assert::IsTrue(pass.Apply(gpu, dev.dispatch, subSrc, subOutW, subH, st, outSubX), Wide(pass.LastError()).c_str());
					const int subXDispatches = counter.dispatches;
					Assert::IsNotNull(outSubX, L"integer Y sub-crop X-scale output texture");
					Assert::AreEqual(subOutW, outSubX->params.w);
					Assert::AreEqual(subH, outSubX->params.h);
					Assert::AreEqual(1, subXDispatches,
						Wide(std::string(orderName) + " single-axis X-scale with integer Y sub-crop must collapse to 1 ortho dispatch").c_str());
					Assert::IsTrue(pass.Status().find("[x-only bypass]") != std::string::npos,
						Wide(std::string(orderName) + " single-axis X-scale with integer Y sub-crop must report [x-only bypass]").c_str());
					const size_t subXBytes = pass.TextureBytes();
					const size_t outBytesSubX = static_cast<size_t>(subOutW) * subH * outSubX->params.format->texel_size;
					Assert::IsTrue(subXBytes < twoAxisBytes,
						Wide(std::string(orderName) + " single-axis X-scale with integer Y sub-crop must free unused temps[slot]").c_str());
					Assert::AreEqual(outBytesSubX, subXBytes,
						Wide(std::string(orderName) + " single-axis X-scale with integer Y sub-crop must retain only output texture bytes").c_str());
					Image gotSubX;
					Assert::IsTrue(DownloadFloatImage(gpu, outSubX, gotSubX), L"readable integer Y sub-crop X-scale f32 output");
					const double refErrSubX = MaxDiff(wantSubX, gotSubX);
					char line[512];
					std::snprintf(line, sizeof line, "GEM-080 %s integer Y sub-crop X-scale (16,8)+64x48->48x48: dispatches=%d texBytes=%zu refErr=%.4f LSB12 status=%s",
						orderName, subXDispatches, subXBytes, refErrSubX / lsb12, pass.Status().c_str());
					Log(line);
					Assert::IsTrue(refErrSubX <= lsb12, Wide(line).c_str());
				}
			}
		}

		// Q#11 (GEM-080) negative controls + AMEND item 4 preservation:
		// (a) 1:1 output dimensions with ANY non-zero subpixel shift (siting phase or fractional crop origin)
		//     must NEVER wrongly take the 1:1 bypass; output must genuinely shift/interpolate and match ScalerReference.
		// (b) Hermite and Bilinear must still take the exact-tap ortho path (-1e-12 tail kept, radius > radius_zero),
		//     matching ScalerReference within <= 1 LSB at 12 bits while the unprotected stock libplacebo filters
		//     collapse to hardware-bilinear half-fetches and violate the 1 LSB at 12-bit invariant on the exact same input.
		BEGIN_TEST_METHOD_ATTRIBUTE(SubpixelShiftNeverTakesBypassAndHermiteBilinearExactTapsPreserved)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SubpixelShiftNeverTakesBypassAndHermiteBilinearExactTapsPreserved)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			DispatchCounter counter(dev.dispatch);

			// --- (a) Negative control against unsafe 1:1 bypass on subpixel-shifted 128x96 -> 128x96 ---
			{
				const int sw = 128, sh = 96;
				std::vector<uint16_t> raw;
				const Image stepImg = MakeSharpStepImage(sw, sh);
				TexGuard stepTex(gpu, UploadR16(gpu, stepImg, &raw));
				Assert::IsNotNull(stepTex.tex, L"sharp step upload");
				const Image in = FromRaw(raw, sw, sh);

				struct ShiftCase
				{
					const char* label;
					ScalerPass::Order order;
					float sx0, sy0, sx1, sy1;
					float sitingX, sitingY;
					int minDispatches;
					Image want;
				};
				const Image wantSitingX = ScalerReference::ResampleAxis(in, true, 0.0, sw, sw, Lanczos(3), 0.5);
				const Image wantCropX = ScalerReference::ResampleAxis(in, true, 0.25, sw + 0.25, sw, Lanczos(3), 0.0);
				const Image wantSitingY = ScalerReference::ResampleAxis(in, false, 0.0, sh, sh, Lanczos(3), 0.5);
				const Image wantBothCrop = ScalerReference::ResampleAxis(
					ScalerReference::ResampleAxis(in, true, 0.25, sw + 0.25, sw, Lanczos(3), 0.0),
					false, 0.25, sh + 0.25, sh, Lanczos(3), 0.0);

				const ShiftCase cases[] = {
					{ "AcrossFirst sitingX=0.5", ScalerPass::Order::AcrossFirst, 0.0f, 0.0f, 0.0f, 0.0f, 0.5f, 0.0f, 1, wantSitingX },
					{ "DownFirst sitingX=0.5",   ScalerPass::Order::DownFirst,   0.0f, 0.0f, 0.0f, 0.0f, 0.5f, 0.0f, 1, wantSitingX },
					{ "AcrossFirst cropX=+0.25", ScalerPass::Order::AcrossFirst, 0.25f, 0.0f, sw + 0.25f, static_cast<float>(sh), 0.0f, 0.0f, 1, wantCropX },
					{ "AcrossFirst sitingY=0.5", ScalerPass::Order::AcrossFirst, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.5f, 1, wantSitingY },
					{ "DownFirst sitingY=0.5",   ScalerPass::Order::DownFirst,   0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.5f, 1, wantSitingY },
					{ "AcrossFirst cropXY=+0.25", ScalerPass::Order::AcrossFirst, 0.25f, 0.25f, sw + 0.25f, sh + 0.25f, 0.0f, 0.0f, 2, wantBothCrop },
				};

				ScalerPass::Module pass;
				ScalerGuard passGuard(gpu, pass);
				for (const ShiftCase& c : cases)
				{
					// In-test negative control: an unsafe 1:1 bypass returning unshifted `in` MUST violate reference parity (> 0.05).
					const double naiveBypassErr = MaxDiff(in, c.want);
					Assert::IsTrue(naiveBypassErr > 0.05,
						Wide(std::string(c.label) + " negative control: unshifted bypass must differ from shifted reference by > 0.05").c_str());

					ScalerPass::Settings st;
					st.filter = Lanczos(3);
					st.axis = ScalerPass::Axis::Both;
					st.order = c.order;
					st.precision = ScalerPass::Precision::F32;
					st.sitingX = c.sitingX;
					st.sitingY = c.sitingY;
					ScalerPass::Source s;
					s.tex = stepTex.tex;
					s.x0 = c.sx0; s.y0 = c.sy0; s.x1 = c.sx1; s.y1 = c.sy1;

					pl_tex out = nullptr;
					counter.Reset();
					Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, sw, sh, st, out), Wide(pass.LastError()).c_str());
					const int dispatches = counter.dispatches;
					Assert::IsTrue(dispatches >= c.minDispatches,
						Wide(std::string(c.label) + " subpixel shift must NOT take 1:1 bypass").c_str());

					Image got;
					Assert::IsTrue(DownloadFloatImage(gpu, out, got), L"readable subpixel-shifted f32 output");
					const double diffFromRaw = MaxDiff(in, got);
					const double refErr = MaxDiff(c.want, got);
					char line[256];
					std::snprintf(line, sizeof line, "GEM-080 shift %s: dispatches=%d diffFromRaw=%.4f refErr=%.3e (naiveBypassErr=%.4f)",
						c.label, dispatches, diffFromRaw, refErr, naiveBypassErr);
					Log(line);
					Assert::IsTrue(diffFromRaw > 0.05, Wide(line).c_str());
					Assert::IsTrue(refErr <= 1e-3, Wide(line).c_str());
				}
			}

			// --- (b) AMEND item 4: Hermite & Bilinear exact-tap ortho preserved (no -1e-12 regression) ---
			{
				const int rw = 128, rh = 32;
				const int downW = 85, downH = 21;
				const int upW = 284; // 2.22x X upscale to expose 8-bit hardware-bilinear subtexel quantization in negative control
				const double lsb12 = 1.0 / 4095.0;

				const std::vector<uint16_t> raw = MakeRampAndBarsRaw(rw, rh);
				TexGuard rampTex(gpu, UploadRaw(gpu, rw, rh, "r16", raw.data()));
				Assert::IsNotNull(rampTex.tex, L"ramp+bars upload");
				const Image in = FromRaw(raw, rw, rh);

				const auto renderCaps = static_cast<enum pl_fmt_caps>(
					PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_LINEAR);
				pl_fmt f32Fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, renderCaps);
				Assert::IsNotNull(f32Fmt, L"r32f format");
				pl_tex_params naiveTp{};
				naiveTp.w = upW;
				naiveTp.h = rh;
				naiveTp.format = f32Fmt;
				naiveTp.sampleable = true;
				naiveTp.renderable = true;
				naiveTp.blit_src = true;
				TexGuard naiveOut(gpu, pl_tex_create(gpu, &naiveTp));
				Assert::IsNotNull(naiveOut.tex, L"naive negative-control target");

				struct ExactTapCase
				{
					const char* name;
					Spec spec;
					pl_filter_config stockNaiveCfg;
				};
				const ExactTapCase filters[2] = {
					{ "hermite",  Plain(Kind::Hermite),  pl_filter_hermite },
					{ "bilinear", Plain(Kind::Bilinear), pl_filter_bilinear },
				};

				ScalerPass::Module pass;
				ScalerGuard passGuard(gpu, pass);
				for (const ExactTapCase& fc : filters)
				{
					// (b1) Structural filter proof + negative control: stock all-positive filter collapses to
					//      radius == radius_zero (hardware-bilinear half-fetch), whereas ScalerPass::FilterConfig
					//      preserves radius > radius_zero (exact one-tap-per-texel ortho via -1e-12 tail).
					{
						pl_filter_params nfp{};
						nfp.config = fc.stockNaiveCfg;
						nfp.lut_entries = 64;
						nfp.row_stride_align = 4;
						FilterGuard naiveF(pl_filter_generate(nullptr, &nfp));
						Assert::IsNotNull(naiveF.filter, L"stock filter generate");
						Assert::IsTrue(naiveF.filter->radius == naiveF.filter->radius_zero,
							Wide(std::string(fc.name) + " negative control: stock libplacebo filter must have radius == radius_zero").c_str());

						pl_filter_params pfp{};
						pfp.config = ScalerPass::FilterConfig(fc.spec);
						pfp.lut_entries = 64;
						pfp.row_stride_align = 4;
						FilterGuard prodF(pl_filter_generate(nullptr, &pfp));
						Assert::IsNotNull(prodF.filter, L"production filter generate");
						Assert::IsTrue(prodF.filter->radius > prodF.filter->radius_zero,
							Wide(std::string(fc.name) + " production FilterConfig must keep exact-tap tail (radius > radius_zero)").c_str());
					}

					ScalerPass::Source s;
					s.tex = rampTex.tex;

					// (b2) 1:1 ramp+bars (128x32 -> 128x32): exact-tap guard succeeds and output matches source within <= 1e-5.
					{
						ScalerPass::Settings st;
						st.filter = fc.spec;
						st.axis = ScalerPass::Axis::Both;
						st.precision = ScalerPass::Precision::F32;
						pl_tex out1to1 = nullptr;
						Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, rw, rh, st, out1to1), Wide(pass.LastError()).c_str());
						Image got1to1;
						Assert::IsTrue(DownloadFloatImage(gpu, out1to1, got1to1), L"readable 1:1 f32 output");
						Assert::IsTrue(MaxDiff(in, got1to1) <= 1e-5,
							Wide(std::string(fc.name) + " 1:1 ramp+bars must match source within <= 1e-5").c_str());
					}

					// (b3) Downscale ramp+bars (128x32 -> 85x21): exact-tap ortho matches ScalerReference within <= 1 LSB at 12 bits.
					{
						ScalerPass::Settings st;
						st.filter = fc.spec;
						st.axis = ScalerPass::Axis::Both;
						st.precision = ScalerPass::Precision::F32;
						pl_tex outDown = nullptr;
						Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, downW, downH, st, outDown), Wide(pass.LastError()).c_str());
						Image gotDown;
						Assert::IsTrue(DownloadFloatImage(gpu, outDown, gotDown), L"readable downscale f32 output");
						const Image wantDown = ScalerReference::Resample(in, downW, downH, fc.spec);
						const double downErr = MaxDiff(wantDown, gotDown);
						char line[256];
						std::snprintf(line, sizeof line, "GEM-080 exact-tap %s downscale 128x32->85x21: worst %.4f LSB12",
							fc.name, downErr / lsb12);
						Log(line);
						Assert::IsTrue(downErr <= lsb12, Wide(line).c_str());
					}

					// (b4) Live GPU negative control on exact same ramp+bars texture (128x32 -> 284x32, Axis::X):
					//      unprotected stock pl_filter_hermite / pl_filter_bilinear violates <= 1 LSB at 12 bits due to
					//      8-bit hardware-bilinear subtexel quantization, while ScalerPass stays <= 1 LSB at 12 bits.
					{
						const Image wantUp = ScalerReference::ResampleAxis(in, true, 0.0, rw, upW, fc.spec);

						// Naive unprotected baseline via pl_shader_sample_ortho2 with stock filter
						ShaderObjGuard naiveLut;
						{
							pl_shader sh = pl_dispatch_begin(dev.dispatch);
							pl_sample_src ss{};
							ss.tex = rampTex.tex;
							ss.rect = { 0.0f, 0.0f, static_cast<float>(rw), static_cast<float>(rh) };
							ss.new_w = upW;
							ss.new_h = rh;
							ss.components = 1;
							pl_sample_filter_params sfp{};
							sfp.filter = fc.stockNaiveCfg;
							sfp.antiring = 0.0f;
							sfp.lut = &naiveLut.obj;
							pl_dispatch_params dp{};
							dp.shader = &sh;
							dp.target = naiveOut.tex;
							Assert::IsTrue(pl_shader_sample_ortho2(sh, &ss, &sfp) && pl_dispatch_finish(dev.dispatch, &dp),
								L"naive stock ortho dispatch");
						}
						Image gotNaive;
						Assert::IsTrue(DownloadFloatImage(gpu, naiveOut.tex, gotNaive), L"readable naive f32 output");
						const double naiveErr = MaxDiff(wantUp, gotNaive);

						// Protected ScalerPass::Apply on exact same source
						ScalerPass::Settings st;
						st.filter = fc.spec;
						st.axis = ScalerPass::Axis::X;
						st.precision = ScalerPass::Precision::F32;
						pl_tex outUp = nullptr;
						Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, upW, 0, st, outUp), Wide(pass.LastError()).c_str());
						Image gotUp;
						Assert::IsTrue(DownloadFloatImage(gpu, outUp, gotUp), L"readable exact-tap f32 output");
						const double exactErr = MaxDiff(wantUp, gotUp);

						char line[256];
						std::snprintf(line, sizeof line, "GEM-080 exact-tap %s 128x32->284x32: exact=%.4f LSB12 vs naiveStock=%.4f LSB12",
							fc.name, exactErr / lsb12, naiveErr / lsb12);
						Log(line);
						Assert::IsTrue(naiveErr > lsb12,
							Wide(std::string(fc.name) + " negative control: unprotected stock filter must violate <= 1 LSB at 12-bit on hardware-bilinear").c_str());
						Assert::IsTrue(exactErr <= lsb12, Wide(line).c_str());
					}
				}
			}
		}

		// POD2-M6 regression test (WARP): SelectFloatFormat must preserve F32 precision before
		// keeping PL_FMT_CAP_STORABLE (F32+storable -> F32+renderable -> F16+storable -> F16+renderable).
		BEGIN_TEST_METHOD_ATTRIBUTE(SelectFloatFormatPrefersF32RenderableOverF16Storable)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SelectFloatFormatPrefersF32RenderableOverF16Storable)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			struct ScopedCapsMask
			{
				struct Saved { pl_fmt_t* fmt; enum pl_fmt_caps caps; };
				std::vector<Saved> saved;
				void ClearMask(pl_gpu g, int minDepth, enum pl_fmt_caps mask)
				{
					if (!g || !g->formats) return;
					for (int i = 0; i < g->num_formats; ++i)
					{
						pl_fmt f = g->formats[i];
						if (!f || f->type != PL_FMT_FLOAT || f->component_depth[0] < minDepth)
							continue;
						if ((static_cast<unsigned>(f->caps) & static_cast<unsigned>(mask)) == 0u)
							continue;
						pl_fmt_t* mut = const_cast<pl_fmt_t*>(f);
						saved.push_back({ mut, mut->caps });
						mut->caps = static_cast<enum pl_fmt_caps>(
							static_cast<unsigned>(mut->caps) & ~static_cast<unsigned>(mask));
					}
				}
				~ScopedCapsMask()
				{
					for (size_t i = saved.size(); i > 0; --i)
						saved[i - 1].fmt->caps = saved[i - 1].caps;
				}
			};

			// Baseline: F32+storable available -> picks F32+storable.
			bool fell16 = false;
			pl_fmt fBase = ScalerPass::Module::SelectFloatFormat(gpu, 4, ScalerPass::Precision::F32, true, fell16);
			Assert::IsNotNull(fBase);
			Assert::AreEqual(32, fBase->component_depth[0], L"baseline must pick F32");
			Assert::IsFalse(fell16, L"baseline must not report F16 fallback");

			// POD2-M6 core case: mask STORABLE on F32 only (F32 stays renderable, F16 stays storable+renderable).
			{
				ScopedCapsMask mask;
				mask.ClearMask(gpu, 32, PL_FMT_CAP_STORABLE);
				bool fell = false;
				pl_fmt f = ScalerPass::Module::SelectFloatFormat(gpu, 4, ScalerPass::Precision::F32, true, fell);
				Assert::IsNotNull(f, L"F32 renderable fallback must succeed");
				Assert::AreEqual(32, f->component_depth[0],
					L"POD2-M6: F32+renderable must beat F16+storable when F32 lacks STORABLE");
				Assert::IsFalse(fell, L"POD2-M6: keeping F32+renderable must not mark fellBackTo16");

				// Negative control: also mask RENDERABLE on F32 -> must fall back to F16+storable with fellBackTo16=true.
				mask.ClearMask(gpu, 32, PL_FMT_CAP_RENDERABLE);
				bool fellNeg = false;
				pl_fmt fNeg = ScalerPass::Module::SelectFloatFormat(gpu, 4, ScalerPass::Precision::F32, true, fellNeg);
				Assert::IsNotNull(fNeg, L"negative control: F16 fallback must succeed when F32 is unavailable");
				Assert::AreEqual(16, fNeg->component_depth[0], L"negative control: must pick F16 when F32 is unavailable");
				Assert::IsTrue(fellNeg, L"negative control: F16 fallback must set fellBackTo16=true");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OrthoPhysics1DGatesTwoTapKernelsAndDownscaleWhileEngagingLanczosUpscale)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OrthoPhysics1DGatesTwoTapKernelsAndDownscaleWhileEngagingLanczosUpscale)
		{
			// AUD04-G17: Verify ScalerPass OrthoPhysics1D (antiring > 0 && quantStep > 0 on 1D upscale)
			// gates out 2-tap Hermite and Bilinear (maxDiff == 0.0f vs antiring=0, quantStep=0),
			// engages on Lanczos(3) 64x64 -> 192x192 upscale (maxDiff > 1e-3f), and skips OrthoPhysics1D
			// on 192x192 -> 96x96 downscale.
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"WARP device");
			pl_gpu gpu = dev.Gpu();

			struct ScopedTex
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				~ScopedTex() { if (t) pl_tex_destroy(g, &t); }
			};
			struct ScopedPass
			{
				pl_gpu g = nullptr;
				ScalerPass::Module* m = nullptr;
				~ScopedPass() { if (m && g) m->Release(g); }
			};

			const int upInW = 64, upInH = 64, upOutW = 192, upOutH = 192;
			std::vector<uint16_t> upRaw(static_cast<size_t>(upInW) * upInH);
			for (int y = 0; y < upInH; ++y)
				for (int x = 0; x < upInW; ++x)
				{
					const bool hi = (((x / 3) ^ (y / 3)) & 1) != 0;
					upRaw[static_cast<size_t>(y) * upInW + x] = static_cast<uint16_t>(hi ? 58000u : 7000u);
				}
			ScopedTex upTex{ gpu, UploadRaw(gpu, upInW, upInH, "r16", upRaw.data()) };
			Assert::IsNotNull(upTex.t);

			auto runScale = [&](pl_tex srcTex, int dstW, int dstH, const Spec& spec, float ar, float qs) -> Image
			{
				ScalerPass::Module pass;
				ScopedPass guard{ gpu, &pass };
				ScalerPass::Settings st;
				st.filter = spec;
				st.axis = ScalerPass::Axis::Both;
				st.precision = ScalerPass::Precision::F32;
				st.antiring = ar;
				st.quantStep = qs;
				ScalerPass::Source s;
				s.tex = srcTex;
				pl_tex out = nullptr;
				Assert::IsTrue(pass.Apply(gpu, dev.dispatch, s, dstW, dstH, st, out), Wide(pass.LastError()).c_str());
				Image img;
				Assert::IsTrue(DownloadFloatImage(gpu, out, img));
				return img;
			};

			// 1) 2-tap Hermite and Bilinear 64x64 -> 192x192: OrthoPhysics1D is gated out (maxDiff == 0.0).
			const Image hermitePhys = runScale(upTex.t, upOutW, upOutH, Plain(Kind::Hermite), 0.8f, 0.05f);
			const Image hermitePlain = runScale(upTex.t, upOutW, upOutH, Plain(Kind::Hermite), 0.0f, 0.0f);
			Assert::AreEqual(0.0, MaxDiff(hermitePhys, hermitePlain), 0.0,
				L"2-tap Hermite must gate out OrthoPhysics1D and match antiring=0, quantStep=0 bit-for-bit");

			const Image bilinearPhys = runScale(upTex.t, upOutW, upOutH, Plain(Kind::Bilinear), 0.8f, 0.05f);
			const Image bilinearPlain = runScale(upTex.t, upOutW, upOutH, Plain(Kind::Bilinear), 0.0f, 0.0f);
			Assert::AreEqual(0.0, MaxDiff(bilinearPhys, bilinearPlain), 0.0,
				L"2-tap Bilinear must gate out OrthoPhysics1D and match antiring=0, quantStep=0 bit-for-bit");

			// 2) Negative/positive control: Lanczos(3) (radius = 3 > 1) 64x64 -> 192x192 engages OrthoPhysics1D (maxDiff > 1e-3).
			const float effAr = ScalerPass::EffectiveAntiring(0.8f, 0.0f, 0.05f);
			const Image lanczosPhys = runScale(upTex.t, upOutW, upOutH, Lanczos(3), 0.8f, 0.05f);
			const Image lanczosPlain = runScale(upTex.t, upOutW, upOutH, Lanczos(3), 0.0f, 0.0f);
			const Image lanczosEffOnly = runScale(upTex.t, upOutW, upOutH, Lanczos(3), effAr, 0.0f);
			Assert::IsTrue(MaxDiff(lanczosPhys, lanczosPlain) > 1e-3,
				L"Lanczos(3) upscale with antiring=0.8, quantStep=0.05 must engage OrthoPhysics1D (>1e-3 vs plain)");
			Assert::IsTrue(MaxDiff(lanczosPhys, lanczosEffOnly) > 1e-3,
				L"Lanczos(3) OrthoPhysics1D slack clamp must diverge >1e-3 from stock zero-slack ortho2");

			// 3) Downscale skip check: 192x192 -> 96x96 (outDim <= inSpan) skips OrthoPhysics1D and uses stock ortho2(effAr).
			const int dnInW = 192, dnInH = 192, dnOutW = 96, dnOutH = 96;
			std::vector<uint16_t> dnRaw(static_cast<size_t>(dnInW) * dnInH);
			for (int y = 0; y < dnInH; ++y)
				for (int x = 0; x < dnInW; ++x)
					dnRaw[static_cast<size_t>(y) * dnInW + x] = static_cast<uint16_t>((((x / 3) ^ (y / 3)) & 1) ? 58000u : 7000u);
			ScopedTex dnTex{ gpu, UploadRaw(gpu, dnInW, dnInH, "r16", dnRaw.data()) };
			Assert::IsNotNull(dnTex.t);

			const Image downPhys = runScale(dnTex.t, dnOutW, dnOutH, Lanczos(3), 0.8f, 0.05f);
			const Image downEffOnly = runScale(dnTex.t, dnOutW, dnOutH, Lanczos(3), effAr, 0.0f);
			Assert::AreEqual(0.0, MaxDiff(downPhys, downEffOnly), 0.0,
				L"192x192 -> 96x96 downscale must skip OrthoPhysics1D and match stock EffectiveAntiring bit-for-bit");
		}
	};
}
