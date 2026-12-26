/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// Scaling-chain estimator units (input.source_analysis (identity/chain/)). CPU only, synthetic only: the scene is a
// 1/f-like image built from value-noise octaves (sizes in the ratio 0.59, so no octave is itself an exact simple
// upscale) plus grain, generated with a fixed-seed LCG (never a random device, never a clock). Chains are made with
// the library's own kernel weights (KernelBank.h; its closed forms are pinned independently in
// ChainKernelBankTests) and rounded to 8 or 10 bits AFTER the upscale, like a player.
#include "pch.h"
#include "CppUnitTest.h"

#include "ChainEstimatorFixtures.h"

#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainEstimator.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainEvidence.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainWindowPolicy.h>
#include <VP-V/modules/input/source_analysis/identity/chain/DescaleVerifier.h>
#include <VP-V/modules/input/source_analysis/identity/chain/LineSampler.h>
#include <VP-V/modules/input/source_analysis/identity/chain/PolyphaseProposer.h>
#include <VP-V/modules/input/source_analysis/identity/chain/PowerProbe.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <cstring>
#include <functional>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace ChainSynth
	{
		using namespace SourceIdentity::Chain;

		constexpr int kFrameH = 1080;
		constexpr int kFrameW = 1920;
		constexpr double kHf = 5.0;        // amplitude (10-bit codes) of the finest octave of the scene
		constexpr double kGrain = 0.8;
		constexpr int kBilinear = 0;
		constexpr int kBicubic = 1;
		constexpr int kLanczos3 = 5;
		constexpr int kSpline36 = 8;

		struct Lcg
		{
			uint32_t x;
			explicit Lcg(uint32_t seed) : x(seed) {}
			double Next() { x = x * 1664525u + 1013904223u; return static_cast<double>(x >> 8) / 16777216.0; }
			double Normal()
			{
				double u1 = Next();
				if (u1 < 1e-12)
					u1 = 1e-12;
				const double u2 = Next();
				return std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * kPi * u2);
			}
		};

		struct Image
		{
			int h = 0;
			int w = 0;
			std::vector<double> v;
			double* Row(int y) { return v.data() + static_cast<size_t>(y) * static_cast<size_t>(w); }
			const double* Row(int y) const { return v.data() + static_cast<size_t>(y) * static_cast<size_t>(w); }
		};

		inline Image ResizeAxis(const Image& in, int axis, int nOut, int kernel)
		{
			const int r = Kernel(kernel).radius;
			const int taps = 2 * r;
			const int nIn = axis == 0 ? in.h : in.w;
			Image out;
			out.h = axis == 0 ? nOut : in.h;
			out.w = axis == 0 ? in.w : nOut;
			out.v.assign(static_cast<size_t>(out.h) * static_cast<size_t>(out.w), 0.0);
			std::vector<double> wt(static_cast<size_t>(nOut) * static_cast<size_t>(taps));
			std::vector<int> idx(static_cast<size_t>(nOut) * static_cast<size_t>(taps));
			for (int i = 0; i < nOut; ++i)
			{
				const double p = (static_cast<double>(i) + 0.5) * static_cast<double>(nIn) / static_cast<double>(nOut) - 0.5;
				const double fl = std::floor(p);
				TapWeights(kernel, p - fl, &wt[static_cast<size_t>(i) * static_cast<size_t>(taps)]);
				for (int s = 0; s < taps; ++s)
				{
					int c = static_cast<int>(fl) - r + 1 + s;
					c = c < 0 ? 0 : (c > nIn - 1 ? nIn - 1 : c);
					idx[static_cast<size_t>(i) * static_cast<size_t>(taps) + static_cast<size_t>(s)] = c;
				}
			}
			if (axis == 0)
			{
				for (int i = 0; i < nOut; ++i)
				{
					double* dst = out.Row(i);
					for (int s = 0; s < taps; ++s)
					{
						const size_t k = static_cast<size_t>(i) * static_cast<size_t>(taps) + static_cast<size_t>(s);
						const double w = wt[k];
						const double* src = in.Row(idx[k]);
						for (int x = 0; x < in.w; ++x)
							dst[x] += w * src[x];
					}
				}
			}
			else
			{
				for (int y = 0; y < in.h; ++y)
				{
					const double* src = in.Row(y);
					double* dst = out.Row(y);
					for (int i = 0; i < nOut; ++i)
					{
						double acc = 0.0;
						for (int s = 0; s < taps; ++s)
						{
							const size_t k = static_cast<size_t>(i) * static_cast<size_t>(taps) + static_cast<size_t>(s);
							acc += wt[k] * src[idx[k]];
						}
						dst[i] = acc;
					}
				}
			}
			return out;
		}

		// 1/f-like scene: octave j is a Gaussian grid of (h, w) x 0.59^j resized to (h, w); amplitude hf x 1.35^j.
		inline Image Scene(int h, int w, double hf, uint32_t seed, double grain, int maxOctaves = 99)
		{
			Lcg g(seed);
			Image img;
			img.h = h;
			img.w = w;
			img.v.assign(static_cast<size_t>(h) * static_cast<size_t>(w), 0.0);
			for (int j = 0;; ++j)
			{
				if (j >= maxOctaves)
					break;
				const int sh = static_cast<int>(std::floor(static_cast<double>(h) * std::pow(0.59, j) + 0.5));
				const int sw = static_cast<int>(std::floor(static_cast<double>(w) * std::pow(0.59, j) + 0.5));
				if (sh < 4 || sw < 4)
					break;
				Image grid;
				grid.h = sh;
				grid.w = sw;
				grid.v.resize(static_cast<size_t>(sh) * static_cast<size_t>(sw));
				for (size_t i = 0; i < grid.v.size(); ++i)
					grid.v[i] = g.Normal();
				const Image big = (sh == h && sw == w) ? grid : ResizeAxis(ResizeAxis(grid, 0, h, kBicubic), 1, w, kBicubic);
				const double amp = hf * std::pow(1.35, j);
				for (size_t i = 0; i < img.v.size(); ++i)
					img.v[i] += amp * big.v[i];
			}
			if (grain > 0.0)
				for (size_t i = 0; i < img.v.size(); ++i)
					img.v[i] += grain * g.Normal();
			for (size_t i = 0; i < img.v.size(); ++i)
				img.v[i] += 500.0;
			return img;
		}

		inline void Quantize(Image& img, int bits)
		{
			const double step = static_cast<double>(1 << (10 - bits));
			for (size_t i = 0; i < img.v.size(); ++i)
				img.v[i] = std::floor(img.v[i] / step + 0.5) * step;
		}

		// Unsharp mask, Gaussian sigma 1 (radius 3), edge replicated.
		inline Image Usm(const Image& in, double amount)
		{
			double k[7];
			double sum = 0.0;
			for (int i = 0; i < 7; ++i)
			{
				const double x = static_cast<double>(i - 3);
				k[i] = std::exp(-0.5 * x * x);
				sum += k[i];
			}
			for (int i = 0; i < 7; ++i)
				k[i] /= sum;
			Image t = in;
			for (int y = 0; y < in.h; ++y)
				for (int x = 0; x < in.w; ++x)
				{
					double a = 0.0;
					for (int i = -3; i <= 3; ++i)
					{
						int xx = x + i;
						xx = xx < 0 ? 0 : (xx > in.w - 1 ? in.w - 1 : xx);
						a += k[i + 3] * in.Row(y)[xx];
					}
					t.Row(y)[x] = a;
				}
			Image out = in;
			for (int y = 0; y < in.h; ++y)
				for (int x = 0; x < in.w; ++x)
				{
					double a = 0.0;
					for (int i = -3; i <= 3; ++i)
					{
						int yy = y + i;
						yy = yy < 0 ? 0 : (yy > in.h - 1 ? in.h - 1 : yy);
						a += k[i + 3] * t.Row(yy)[x];
					}
					out.Row(y)[x] = in.Row(y)[x] + amount * (in.Row(y)[x] - a);
				}
			return out;
		}

		// 8x8 "coded" blocks: the AC of every block is scaled by `ac` around its mean (an 8-px grid).
		inline Image Blocky(const Image& in, double ac)
		{
			Image out = in;
			const int h8 = in.h / 8 * 8;
			const int w8 = in.w / 8 * 8;
			for (int by = 0; by < h8; by += 8)
				for (int bx = 0; bx < w8; bx += 8)
				{
					double m = 0.0;
					for (int y = 0; y < 8; ++y)
						for (int x = 0; x < 8; ++x)
							m += in.Row(by + y)[bx + x];
					m /= 64.0;
					for (int y = 0; y < 8; ++y)
						for (int x = 0; x < 8; ++x)
							out.Row(by + y)[bx + x] = m + (in.Row(by + y)[bx + x] - m) * ac;
				}
			return out;
		}

		inline Image Letterbox(const Image& content, int frameH, double barLevel)
		{
			Image out;
			out.h = frameH;
			out.w = content.w;
			out.v.assign(static_cast<size_t>(frameH) * static_cast<size_t>(content.w), barLevel);
			const int y0 = (frameH - content.h) / 2;
			for (int y = 0; y < content.h; ++y)
				std::memcpy(out.Row(y0 + y), content.Row(y), static_cast<size_t>(content.w) * sizeof(double));
			return out;
		}

		inline LineRect MakeRect(int x, int y, int w, int h)
		{
			LineRect r;
			r.x = x;
			r.y = y;
			r.w = w;
			r.h = h;
			return r;
		}

		struct Axes
		{
			bool ok = false;
			LineSet h;   // axis 0, rows
			LineSet v;   // axis 1, columns
		};

		inline Axes MakeAxes(const Image& img, const LineRect& active, uint64_t seq)
		{
			Axes a;
			const LinePlan p = LineSampler::Plan(active, seq);
			a.ok = p.valid && LineSampler::Fill(p, 0, img.v.data(), img.w, 1.0, a.h) && LineSampler::Fill(p, 1, img.v.data(), img.w, 1.0, a.v);
			return a;
		}

		// Scenes are expensive; the sampled lines of one scene serve several tests.
		inline const Axes& Cached(const std::string& key, const std::function<Image()>& make, const LineRect& active)
		{
			static std::map<std::string, Axes> cache;
			auto it = cache.find(key);
			if (it == cache.end())
				it = cache.insert(std::make_pair(key, MakeAxes(make(), active, 7))).first;
			return it->second;
		}

		inline Image ChainScene(int latV, int latH, int outV, int outH, int kernel, uint32_t seed, int bits, double usm, double hf = kHf)
		{
			Image sc = Scene(latV, latH, hf, seed, kGrain);
			Image up = ResizeAxis(ResizeAxis(sc, 0, outV, kernel), 1, outH, kernel);
			if (usm > 0.0)
				up = Usm(up, usm);
			Quantize(up, bits);
			return up;
		}

		inline const Axes& FullChain(int latV, int latH, int kernel, uint32_t seed, int bits, double usm = 0.0)
		{
			std::ostringstream key;
			key << "chain" << latV << "x" << latH << "k" << kernel << "s" << seed << "b" << bits << "u" << usm;
			return Cached(key.str(), [=]() { return ChainScene(latV, latH, kFrameH, kFrameW, kernel, seed, bits, usm); }, MakeRect(0, 0, kFrameW, kFrameH));
		}

		inline const Axes& Native(double hf, uint32_t seed, int bits, double blockyAc = 0.0)
		{
			std::ostringstream key;
			key << "native" << hf << "s" << seed << "b" << bits << "k" << blockyAc;
			return Cached(key.str(), [=]() {
				Image im = Scene(kFrameH, kFrameW, hf, seed, 0.5 + 0.15 * hf);
				if (blockyAc > 0.0)
					im = Blocky(im, blockyAc);
				Quantize(im, bits);
				return im;
			}, MakeRect(0, 0, kFrameW, kFrameH));
		}

		struct AxisRun
		{
			VerifyResult vr;
			std::vector<ProposedCandidate> props;
			std::vector<PeriodScore> periods;
		};

		inline AxisRun Analyse(const LineSet& ls, const std::vector<int>& caller, DescaleVerifier& verifier, int evaluations = 1)
		{
			PolyphaseProposer prop;
			for (int e = 0; e < evaluations; ++e)
				prop.AddEvaluation(ls);
			ProposedCandidate pc[kMaxCandidates];
			const int np = prop.Propose(ls.axisLen, caller.empty() ? nullptr : caller.data(), static_cast<int>(caller.size()), pc, kMaxCandidates);
			AxisRun r;
			r.props.assign(pc, pc + np);
			PeriodScore ps[kMaxCandidates];
			const int nper = prop.Periods(ps, kMaxCandidates);
			r.periods.assign(ps, ps + nper);
			std::vector<int> cand;
			for (int i = 0; i < np; ++i)
				cand.push_back(pc[i].n);
			if (!cand.empty())
				verifier.Evaluate(ls, cand.data(), static_cast<int>(cand.size()), VerifyOptions(), r.vr);
			return r;
		}

		inline const CandidateResult* FindExact(const AxisRun& r, int n)
		{
			for (size_t i = 0; i < r.vr.candidates.size(); ++i)
				if (r.vr.candidates[i].valid && r.vr.candidates[i].exactDone && r.vr.candidates[i].n == n)
					return &r.vr.candidates[i];
			return nullptr;
		}

		inline bool HasProposal(const AxisRun& r, int n)
		{
			for (size_t i = 0; i < r.props.size(); ++i)
				if (r.props[i].n == n)
					return true;
			return false;
		}

		inline bool FamilyOk(int trueKernel, int foundKernel, bool bilinearBicubicAlike)
		{
			const Family a = Kernel(trueKernel).family;
			const Family b = Kernel(foundKernel).family;
			if (a == b)
				return true;
			const bool aLin = a == Family::Bilinear || a == Family::Bicubic;
			const bool bLin = b == Family::Bilinear || b == Family::Bicubic;
			return bilinearBicubicAlike && aLin && bLin;
		}

		inline std::wstring Wide(const std::string& s)
		{
			return std::wstring(s.begin(), s.end());
		}

		inline std::string Describe(const char* tag, const AxisRun& r)
		{
			std::ostringstream o;
			o << tag << ":";
			for (size_t i = 0; i < r.vr.candidates.size(); ++i)
			{
				const CandidateResult& c = r.vr.candidates[i];
				o << " [n=" << c.n << (c.exactDone ? " exact" : " coarse") << " T=" << c.stat << " k=" << (c.kernel >= 0 ? Kernel(c.kernel).name : "-") << "]";
			}
			return o.str();
		}

		// A found chain: the true size is verified at full lines, with at least `maxStat` of dip.
		inline void ExpectChain(const char* tag, const LineSet& ls, int trueN, int trueKernel, double maxStat, bool checkFamily, bool twoX, DescaleVerifier& verifier)
		{
			const AxisRun r = Analyse(ls, std::vector<int>(), verifier);
			const std::string msg = Describe(tag, r);
			Logger::WriteMessage(msg.c_str());
			Assert::IsTrue(HasProposal(r, trueN), Wide(std::string(tag) + ": the true size was not proposed").c_str());
			const CandidateResult* c = FindExact(r, trueN);
			Assert::IsTrue(c != nullptr, Wide(std::string(tag) + ": the true size was not verified at full lines").c_str());
			Assert::IsTrue(c->stat <= maxStat, Wide(std::string(tag) + ": the dip at the true size is too shallow").c_str());
			if (checkFamily)
				Assert::IsTrue(FamilyOk(trueKernel, c->kernel, twoX), Wide(std::string(tag) + ": wrong kernel family").c_str());
		}

		inline bool SameBytes(const std::vector<double>& a, const std::vector<double>& b)
		{
			return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(double)) == 0);
		}

		inline bool SameCandidate(const CandidateResult& a, const CandidateResult& b)
		{
			return a.nProposed == b.nProposed && a.n == b.n && a.valid == b.valid && a.exactDone == b.exactDone && a.kernel == b.kernel
				&& a.family == b.family && std::memcmp(&a.phase, &b.phase, sizeof(double)) == 0 && std::memcmp(&a.stat, &b.stat, sizeof(double)) == 0
				&& std::memcmp(&a.coarseStat, &b.coarseStat, sizeof(double)) == 0 && std::memcmp(&a.kernelMargin, &b.kernelMargin, sizeof(double)) == 0
				&& std::memcmp(&a.familyMargin, &b.familyMargin, sizeof(double)) == 0 && std::memcmp(&a.floorCodes, &b.floorCodes, sizeof(double)) == 0
				&& a.reason == b.reason && a.lineCount == b.lineCount && a.segCount == b.segCount
				&& SameBytes(a.lineStat, b.lineStat) && SameBytes(a.lineBase, b.lineBase) && SameBytes(a.lineRms, b.lineRms)
				&& SameBytes(a.segSum, b.segSum) && SameBytes(a.segStat, b.segStat) && SameBytes(a.segBase, b.segBase) && a.segRows == b.segRows;
		}

		// Hand-made verifier result for the evidence logic tests: 32 clean dip lines of detail `base` codes.
		inline CandidateResult MakeCandidate(int n, double lineStat, double base)
		{
			CandidateResult c;
			c.nProposed = n;
			c.n = n;
			c.valid = true;
			c.exactDone = true;
			c.kernel = kLanczos3;
			c.family = static_cast<int>(Family::Lanczos);
			c.stat = lineStat;
			c.lineCount = 32;
			c.segCount = 16;
			c.lineStat.assign(32, lineStat);
			c.lineBase.assign(32, base);
			c.lineRms.assign(32, 0.3);
			c.segSum.assign(32 * 16, 1.0);
			c.segRows.assign(32 * 16, kSegPx);
			c.segStat.assign(32 * 16, lineStat);
			c.segBase.assign(32 * 16, base);
			return c;
		}

		inline AxisObservation Observe(const VerifyResult& vr, int axisLen, uint32_t shot, bool seen)
		{
			AxisObservation o;
			o.verify = &vr;
			o.axisLen = axisLen;
			o.floorCodes = 0.29;
			o.probeRan = true;
			o.probeSeen = seen;
			o.shotId = shot;
			return o;
		}
	}

	TEST_CLASS(ChainKernelBankTests)
	{
	public:
		TEST_METHOD(EveryKernelIsAPartitionOfUnityAndSplinesMatchTheirClosedForms)
		{
			using namespace SourceIdentity::Chain;
			const double ts[] = { 0.0, 0.13, 0.5, 0.77, 0.999 };
			for (int k = 0; k < kKernelCount; ++k)
				for (size_t i = 0; i < sizeof(ts) / sizeof(ts[0]); ++i)
				{
					double w[8];
					TapWeights(k, ts[i], w);
					double sum = 0.0;
					for (int s = 0; s < 2 * Kernel(k).radius; ++s)
						sum += w[s];
					Assert::AreEqual(1.0, sum, 1e-12, L"weights sum to one");
				}
			// Spline36 / spline16 closed forms (Avisynth/zimg polynomials).
			auto spline36 = [](double x) {
				x = x < 0 ? -x : x;
				if (x < 1.0)
					return ((13.0 / 11.0 * x - 453.0 / 209.0) * x - 3.0 / 209.0) * x + 1.0;
				if (x < 2.0)
				{
					x -= 1.0;
					return ((-6.0 / 11.0 * x + 270.0 / 209.0) * x - 156.0 / 209.0) * x;
				}
				if (x < 3.0)
				{
					x -= 2.0;
					return ((1.0 / 11.0 * x - 45.0 / 209.0) * x + 26.0 / 209.0) * x;
				}
				return 0.0;
			};
			auto spline16 = [](double x) {
				x = x < 0 ? -x : x;
				if (x < 1.0)
					return ((x - 9.0 / 5.0) * x - 1.0 / 5.0) * x + 1.0;
				if (x < 2.0)
				{
					x -= 1.0;
					return ((-1.0 / 3.0 * x + 4.0 / 5.0) * x - 7.0 / 15.0) * x;
				}
				return 0.0;
			};
			auto spline64 = [](double x) {
				x = x < 0 ? -x : x;
				if (x < 1.0)
					return ((49.0 / 41.0 * x - 6387.0 / 2911.0) * x - 3.0 / 2911.0) * x + 1.0;
				if (x < 2.0)
				{
					x -= 1.0;
					return ((-24.0 / 41.0 * x + 4032.0 / 2911.0) * x - 2328.0 / 2911.0) * x;
				}
				if (x < 3.0)
				{
					x -= 2.0;
					return ((6.0 / 41.0 * x - 1008.0 / 2911.0) * x + 582.0 / 2911.0) * x;
				}
				if (x < 4.0)
				{
					x -= 3.0;
					return ((-1.0 / 41.0 * x + 168.0 / 2911.0) * x - 97.0 / 2911.0) * x;
				}
				return 0.0;
			};
			for (size_t i = 0; i < sizeof(ts) / sizeof(ts[0]); ++i)
			{
				double w64[8];
				TapWeights(9, ts[i], w64);
				for (int s = 0; s < 8; ++s)
					Assert::AreEqual(spline64(ts[i] - static_cast<double>(s - 3)), w64[s], 1e-12, L"spline64 matches its closed form");
			}
			for (size_t i = 0; i < sizeof(ts) / sizeof(ts[0]); ++i)
			{
				double w36[8];
				double w16[8];
				TapWeights(8, ts[i], w36);
				TapWeights(7, ts[i], w16);
				for (int s = 0; s < 6; ++s)
					Assert::AreEqual(spline36(ts[i] - static_cast<double>(s - 2)), w36[s], 1e-12, L"spline36 matches its closed form");
				for (int s = 0; s < 4; ++s)
					Assert::AreEqual(spline16(ts[i] - static_cast<double>(s - 1)), w16[s], 1e-12, L"spline16 matches its closed form");
			}
		}

		TEST_METHOD(InterpolatingKernelsReturnTheSampleAtPhaseZeroAndBilinearIsLinear)
		{
			using namespace SourceIdentity::Chain;
			const int centre[] = { 0, 1, 2, 4, 5, 6, 7, 8, 9 };   // every interpolating kernel (not B/C 1/3)
			for (size_t i = 0; i < sizeof(centre) / sizeof(centre[0]); ++i)
			{
				double w[8];
				TapWeights(centre[i], 0.0, w);
				const int r = Kernel(centre[i]).radius;
				for (int s = 0; s < 2 * r; ++s)
					Assert::AreEqual(s == r - 1 ? 1.0 : 0.0, w[s], 1e-12, L"phase zero is a copy");
			}
			double w[8];
			TapWeights(0, 0.25, w);
			Assert::AreEqual(0.75, w[0], 1e-12);
			Assert::AreEqual(0.25, w[1], 1e-12);
		}

		// SID-OPT step 1: the batched solve and the shared tap memo are result-preserving. 11 lines (a full batch of 8 and a partial one of 3)
		// of noisy ramps, three kernels of different tap counts; every number of ResidualBatch (residual, segment sums and rows) is compared
		// BYTE for byte with the single-line Residual of an operator built without a shared memo.
		TEST_METHOD(ResidualBatchAndASharedTapMemoAreBitIdenticalToTheSingleLineSolve)
		{
			using namespace SourceIdentity::Chain;
			const int N = 1080;
			const int n = 810;
			const int origin = 48;
			const int length = 984;
			const int lines = 11;
			ChainSynth::Lcg g(77u);
			std::vector<std::vector<double> > y(static_cast<size_t>(lines), std::vector<double>(static_cast<size_t>(length), 0.0));
			for (int l = 0; l < lines; ++l)
				for (int j = 0; j < length; ++j)
					y[static_cast<size_t>(l)][static_cast<size_t>(j)] = 400.0 + 0.3 * j + 60.0 * g.Normal() + 25.0 * std::sin(0.37 * j + l);
			const int kernels[3] = { 0, 5, 8 };
			TapMemo shared;
			for (int ki = 0; ki < 3; ++ki)
			{
				DescaleOperator plain;
				DescaleOperator memoed;
				DescaleOperator warm;
				Assert::IsTrue(plain.Build(N, n, kernels[ki], 0.0, origin, length));
				Assert::IsTrue(memoed.Build(N, n, kernels[ki], 0.0, origin, length, &shared));
				Assert::IsTrue(warm.Build(N, n, kernels[ki], 0.0, origin, length, &shared));   // every tap weight now comes from the memo
				Assert::IsTrue(plain.Nodes() == warm.Nodes() && plain.Margin() == warm.Margin());
				std::vector<double> scratch;
				for (int first = 0; first < lines; first += kResidualBatch)
				{
					const int lanes = (std::min)(kResidualBatch, lines - first);
					const double* ys[kResidualBatch];
					for (int l = 0; l < lanes; ++l)
						ys[l] = y[static_cast<size_t>(first + l)].data();
					double rssB[kResidualBatch];
					double segB[kResidualBatch * kMaxSegs];
					int segRowsB[kMaxSegs];
					int rowsB = 0;
					warm.ResidualBatch(ys, lanes, scratch, rssB, rowsB, segB, segRowsB);
					for (int l = 0; l < lanes; ++l)
					{
						double rss1 = 0.0;
						double rssM = 0.0;
						int rows1 = 0;
						int rowsM = 0;
						double seg1[kMaxSegs];
						double segM[kMaxSegs];
						int segRows1[kMaxSegs];
						int segRowsM[kMaxSegs];
						plain.Residual(ys[l], scratch, rss1, rows1, seg1, segRows1);
						memoed.Residual(ys[l], scratch, rssM, rowsM, segM, segRowsM);
						Assert::IsTrue(rows1 == rowsB && rows1 == rowsM, L"same inner rows");
						Assert::IsTrue(std::memcmp(&rss1, &rssB[l], sizeof(double)) == 0, L"batched residual is bit-identical");
						Assert::IsTrue(std::memcmp(&rss1, &rssM, sizeof(double)) == 0, L"shared tap memo gives a bit-identical operator");
						Assert::IsTrue(std::memcmp(seg1, &segB[l * kMaxSegs], sizeof(seg1)) == 0, L"batched segment sums are bit-identical");
						Assert::IsTrue(std::memcmp(seg1, segM, sizeof(seg1)) == 0);
						Assert::IsTrue(std::memcmp(segRows1, segRowsB, sizeof(segRows1)) == 0 && std::memcmp(segRows1, segRowsM, sizeof(segRows1)) == 0);
					}
				}
				Assert::IsTrue(plain.Bytes() > 0 && plain.Bytes() == memoed.Bytes());
			}
			Assert::IsTrue(shared.Size() > 0 && shared.Size() < 3 * 1024, L"a rational ratio costs a handful of weight evaluations per kernel");
		}
	};

	TEST_CLASS(ChainLineSamplerTests)
	{
	public:
		TEST_METHOD(PlanIsStratifiedInsideTheMarginAndDeterministic)
		{
			using namespace SourceIdentity::Chain;
			const LineRect active = ChainSynth::MakeRect(0, 0, 3840, 2160);
			const LinePlan a = LineSampler::Plan(active, 7);
			const LinePlan b = LineSampler::Plan(active, 7);
			const LinePlan c = LineSampler::Plan(active, 8);
			Assert::IsTrue(a.valid && a.rowCount == 32 && a.colCount == 32);
			bool differs = false;
			for (int i = 0; i < 32; ++i)
			{
				Assert::IsTrue(a.rowY[i] == b.rowY[i] && a.colX[i] == b.colX[i], L"same sequence, same plan");
				Assert::IsTrue(a.rowY[i] >= 48 && a.rowY[i] < 2160 - 48, L"rows inside the margin");
				Assert::IsTrue(a.colX[i] >= 48 && a.colX[i] < 3840 - 48, L"columns inside the margin");
				const int lo = 48 + static_cast<int>((static_cast<int64_t>(2160 - 96) * i) / 32);
				const int hi = 48 + static_cast<int>((static_cast<int64_t>(2160 - 96) * (i + 1)) / 32);
				Assert::IsTrue(a.rowY[i] >= lo && a.rowY[i] < hi, L"one row per stratum");
				if (i > 0)
					Assert::IsTrue(a.rowY[i] > a.rowY[i - 1], L"strata are disjoint, so the rows are distinct and ordered");
				if (a.rowY[i] != c.rowY[i] || a.colX[i] != c.colX[i])
					differs = true;
			}
			Assert::IsTrue(differs, L"another sequence number picks other lines");
		}

		TEST_METHOD(LetterboxedRectangleKeepsTheLinesInsideTheActiveArea)
		{
			using namespace SourceIdentity::Chain;
			const LineRect active = ChainSynth::MakeRect(0, 140, 1920, 800);
			const LinePlan p = LineSampler::Plan(active, 3);
			Assert::IsTrue(p.valid);
			for (int i = 0; i < p.rowCount; ++i)
				Assert::IsTrue(p.rowY[i] >= 140 + 48 && p.rowY[i] < 140 + 800 - 48, L"no row from the bars");
			for (int i = 0; i < p.colCount; ++i)
				Assert::IsTrue(p.colX[i] >= 48 && p.colX[i] < 1920 - 48);
			const LinePlan tiny = LineSampler::Plan(ChainSynth::MakeRect(0, 0, 100, 100), 3);
			Assert::IsFalse(tiny.valid, L"too little left after the margins");
		}

		TEST_METHOD(FillCopiesTheRightSamplesInCodeUnits)
		{
			using namespace SourceIdentity::Chain;
			const int w = 640;
			const int h = 480;
			std::vector<uint16_t> plane(static_cast<size_t>(w) * h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					plane[static_cast<size_t>(y) * w + x] = static_cast<uint16_t>((x * 3 + y * 5) & 1023);
			const LineRect active = ChainSynth::MakeRect(10, 20, 600, 440);
			const LinePlan p = LineSampler::Plan(active, 11);
			Assert::IsTrue(p.valid);
			LineSet rows;
			LineSet cols;
			Assert::IsTrue(LineSampler::Fill(p, 0, plane.data(), w, 1.0, rows));
			Assert::IsTrue(LineSampler::Fill(p, 1, plane.data(), w, 0.25, cols));
			Assert::IsTrue(rows.axis == 0 && rows.axisLen == 600 && rows.origin == 48 && rows.length == 600 - 96);
			Assert::IsTrue(cols.axis == 1 && cols.axisLen == 440 && cols.origin == 48 && cols.length == 440 - 96);
			// Bars baked into the scaled raster: the scaler axis is the whole frame.
			const LineRect frame = ChainSynth::MakeRect(0, 0, w, h);
			LineSet frameRows;
			Assert::IsTrue(LineSampler::Fill(p, 0, plane.data(), w, 1.0, frameRows, &frame));
			Assert::IsTrue(frameRows.axisLen == 640 && frameRows.origin == p.inner.x && frameRows.length == rows.length);
			for (int j = 0; j < rows.count; ++j)
				for (int i = 0; i < rows.length; i += 17)
					Assert::AreEqual(static_cast<double>(plane[static_cast<size_t>(p.rowY[j]) * w + p.inner.x + i]), rows.Line(j)[i], 0.0);
			for (int j = 0; j < cols.count; ++j)
				for (int i = 0; i < cols.length; i += 17)
					Assert::AreEqual(0.25 * static_cast<double>(plane[static_cast<size_t>(p.inner.y + i) * w + p.colX[j]]), cols.Line(j)[i], 0.0);
		}
	};

	TEST_CLASS(ChainVerifierTests)
	{
	public:
		TEST_METHOD(NoiselessLatentIsRecoveredExactlyAtTheTrueSizeOnly)
		{
			using namespace SourceIdentity::Chain;
			const int N = 1080;
			const int n = 540;
			const int origin = 48;
			const int length = 984;
			ChainSynth::Lcg g(5u);
			std::vector<double> z(n + 40, 0.0);
			for (size_t i = 0; i < z.size(); ++i)
				z[i] = 10.0 * g.Normal();
			std::vector<double> y(static_cast<size_t>(length), 0.0);
			const int r = Kernel(5).radius;
			for (int j = 0; j < length; ++j)
			{
				const double p = (static_cast<double>(origin + j) + 0.5) * n / N - 0.5;
				const double fl = std::floor(p);
				double w[8];
				TapWeights(5, p - fl, w);
				double acc = 0.0;
				for (int s = 0; s < 2 * r; ++s)
					acc += w[s] * z[static_cast<size_t>(static_cast<int>(fl) - r + 1 + s + 5)];
				y[static_cast<size_t>(j)] = acc;
			}
			std::vector<double> scratch;
			double seg[kMaxSegs];
			int segRows[kMaxSegs];
			DescaleOperator exact;
			Assert::IsTrue(exact.Build(N, n, 5, 0.0, origin, length));
			double rss = 0.0;
			int rows = 0;
			exact.Residual(y.data(), scratch, rss, rows, seg, segRows);
			Assert::IsTrue(rows == length - 2 * exact.Margin() && rows > 0);
			Assert::IsTrue(std::sqrt(rss / rows) < 1e-6, L"a true latent grid leaves no residual");
			DescaleOperator off;
			Assert::IsTrue(off.Build(N, n + 20, 5, 0.0, origin, length));
			off.Residual(y.data(), scratch, rss, rows, seg, segRows);
			Assert::IsTrue(std::sqrt(rss / rows) > 0.5, L"a wrong size cannot represent the line");
			double segTotal = 0.0;
			int segRowTotal = 0;
			for (int s = 0; s < kMaxSegs; ++s)
			{
				segTotal += seg[s];
				segRowTotal += segRows[s];
			}
			Assert::AreEqual(rss, segTotal, 1e-9 * (1.0 + rss), L"segment sums add up to the residual");
			Assert::IsTrue(segRowTotal == rows);
		}

		TEST_METHOD(HalfSizeChainsOfEveryFamilyAreFoundAt10Bits)
		{
			using namespace ChainSynth;
			DescaleVerifier v;
			const int kernels[4] = { kBilinear, kBicubic, kLanczos3, kSpline36 };
			for (int i = 0; i < 4; ++i)
			{
				const Axes& a = FullChain(540, 960, kernels[i], 101u + i, 10);
				Assert::IsTrue(a.ok);
				ExpectChain("1/2 V", a.v, 540, kernels[i], -0.5, true, true, v);
				ExpectChain("1/2 H", a.h, 960, kernels[i], -0.5, true, true, v);
			}
		}

		TEST_METHOD(OtherRatiosAreFoundAtBothBitDepths)
		{
			using namespace ChainSynth;
			DescaleVerifier v;
			struct Case { int latV; int latH; const char* tag; };
			const Case cases[3] = { { 720, 1280, "2/3" }, { 360, 640, "1/3" }, { 450, 800, "5/12" } };
			for (int i = 0; i < 3; ++i)
			{
				const Axes& a10 = FullChain(cases[i].latV, cases[i].latH, kLanczos3, 201u + i, 10);
				ExpectChain((std::string(cases[i].tag) + " lanczos3 10-bit V").c_str(), a10.v, cases[i].latV, kLanczos3, -0.5, true, false, v);
				const Axes& a8 = FullChain(cases[i].latV, cases[i].latH, kLanczos3, 201u + i, 8);
				ExpectChain((std::string(cases[i].tag) + " lanczos3 8-bit V").c_str(), a8.v, cases[i].latV, kLanczos3, -0.12, false, false, v);
			}
			const Axes& sp = FullChain(450, 800, kSpline36, 231u, 10);
			ExpectChain("5/12 spline36 10-bit H", sp.h, 800, kSpline36, -0.5, true, false, v);
			const Axes& bc = FullChain(720, 1280, kBicubic, 232u, 10);
			ExpectChain("2/3 bicubic 10-bit V", bc.v, 720, kBicubic, -0.5, true, false, v);
		}

		TEST_METHOD(SharpeningAfterTheUpscaleKeepsTheSizeAndTheFamily)
		{
			using namespace ChainSynth;
			DescaleVerifier v;
			const Axes& a10 = FullChain(540, 960, kLanczos3, 301u, 10, 0.6);
			ExpectChain("1/2 lanczos3 + USM 0.6 10-bit V", a10.v, 540, kLanczos3, -0.5, true, true, v);
			const Axes& a8 = FullChain(540, 960, kLanczos3, 301u, 8, 0.6);
			ExpectChain("1/2 lanczos3 + USM 0.6 8-bit V", a8.v, 540, kLanczos3, -0.12, false, true, v);
		}

		TEST_METHOD(DoubleScalingShowsAtLeastOneOfItsLatentGrids)
		{
			using namespace ChainSynth;
			DescaleVerifier v;
			const Axes& a = Cached("double", []() {
				Image sc = Scene(360, 640, kHf, 401u, kGrain);
				Image mid = ResizeAxis(ResizeAxis(sc, 0, 540, kBicubic), 1, 960, kBicubic);
				Image up = ResizeAxis(ResizeAxis(mid, 0, kFrameH, kLanczos3), 1, kFrameW, kLanczos3);
				Quantize(up, 10);
				return up;
			}, MakeRect(0, 0, kFrameW, kFrameH));
			const AxisRun r = Analyse(a.v, std::vector<int>(), v);
			Logger::WriteMessage(Describe("double 360->540->1080 V", r).c_str());
			const CandidateResult* last = FindExact(r, 540);
			const CandidateResult* first = FindExact(r, 360);
			Assert::IsTrue((last != nullptr && last->stat <= -0.12) || (first != nullptr && first->stat <= -0.12),
				L"one of the two latent grids is verified at full lines");
		}

		TEST_METHOD(LetterboxedPictureIsAnalysedInsideTheActiveArea)
		{
			using namespace ChainSynth;
			DescaleVerifier v;
			const Axes& a = Cached("letterbox", []() {
				Image content = ChainScene(400, 960, 800, kFrameW, kLanczos3, 501u, 10, 0.0);
				return Letterbox(content, kFrameH, 64.0);
			}, MakeRect(0, 140, kFrameW, 800));
			Assert::IsTrue(a.ok);
			Assert::IsTrue(a.v.axisLen == 800 && a.v.origin == 48 && a.h.axisLen == kFrameW);
			ExpectChain("letterbox V (N = 800)", a.v, 400, kLanczos3, -0.5, true, true, v);
			ExpectChain("letterbox H", a.h, 960, kLanczos3, -0.5, true, true, v);
		}

		TEST_METHOD(NativePicturesShowNoDipAtAnyCommonSize)
		{
			using namespace ChainSynth;
			DescaleVerifier v;
			const double hfs[3] = { 10.0, 5.0, 2.0 };
			for (int b = 0; b < 2; ++b)
				for (int i = 0; i < 3; ++i)
				{
					const int bits = b == 0 ? 10 : 8;
					const Axes& a = Native(hfs[i], 601u + i, bits);
					const int caller[7] = { 540, 720, 360, 450, 810, 945, 675 };
					const AxisRun r = Analyse(a.v, std::vector<int>(caller, caller + 7), v);
					Logger::WriteMessage(Describe("native V", r).c_str());
					int validCandidates = 0;
					for (size_t k = 0; k < r.vr.candidates.size(); ++k)
					{
						const CandidateResult& c = r.vr.candidates[k];
						if (c.valid)
						{
							++validCandidates;
							Assert::IsTrue(c.stat > (c.exactDone ? -0.2 : -0.3), L"a native picture shows no dip at a common size (coarse-only values use 8 lines, so a wider margin)");
						}
					}
					Assert::IsTrue(validCandidates >= 4, L"expected at least 4 valid common-size candidates on a native picture");
					for (size_t k = 0; k < r.props.size(); ++k)
						Assert::IsTrue(r.props[k].source == kSourceCaller, L"no polyphase evidence on a native picture");
				}
		}

		TEST_METHOD(EightPixelBlocksOnANativeGiveOnlyAShallowDipAtTheGridSizes)
		{
			using namespace ChainSynth;
			DescaleVerifier v;
			const Axes& a = Native(kHf, 701u, 10, 0.7);
			const int caller[7] = { 540, 810, 945, 675, 720, 360, 450 };
			const AxisRun r = Analyse(a.v, std::vector<int>(caller, caller + 7), v);
			Logger::WriteMessage(Describe("blocky native V", r).c_str());
			int validCount = 0;
			bool valid540 = false, valid810 = false;
			for (size_t k = 0; k < r.vr.candidates.size(); ++k)
			{
				const CandidateResult& c = r.vr.candidates[k];
				if (c.valid)
				{
					++validCount;
					if (c.nProposed == 540) valid540 = true;
					if (c.nProposed == 810) valid810 = true;
					Assert::IsTrue(c.stat > -0.3, L"a coding grid dips far less than an upscale");
				}
			}
			Assert::IsTrue(validCount >= 4, L"at least 4 candidate sizes must be validly evaluated");
			Assert::IsTrue(valid540 && valid810, L"grid sizes 540 and 810 must be validly evaluated");
		}

		TEST_METHOD(LatchedSizeIsAlwaysVerifiedAndFewerLinesAreHonoured)
		{
			using namespace ChainSynth;
			const Axes& a = FullChain(720, 1280, kBicubic, 232u, 10);
			VerifierSettings st;
			st.maxExactCandidates = 1;
			DescaleVerifier v(st);
			const int cand[4] = { 720, 360, 540, 810 };
			VerifyOptions opt;
			opt.forceExactN = 810;
			VerifyResult r;
			Assert::IsTrue(v.Evaluate(a.v, cand, 4, opt, r));
			int exact = 0;
			bool has720 = false;
			bool has810 = false;
			for (size_t i = 0; i < r.candidates.size(); ++i)
			{
				const CandidateResult& c = r.candidates[i];
				if (c.exactDone)
				{
					++exact;
					if (c.nProposed == 720)
						has720 = true;
					if (c.nProposed == 810)
						has810 = true;
				}
				else
					Assert::IsTrue((c.reason & kReasonCoarseOnly) != 0 || !c.valid, L"others stay coarse only");
			}
			Assert::IsTrue(exact == 2 && has720 && has810, L"the best candidate and the caller latched size reach the exact stage");
			VerifyOptions few;
			few.exactLines = 16;
			DescaleVerifier v2;
			VerifyResult r2;
			const int one[1] = { 720 };
			Assert::IsTrue(v2.Evaluate(a.v, one, 1, few, r2));
			Assert::IsTrue(r2.candidates[0].exactDone && r2.candidates[0].lineCount == 16 && r2.candidates[0].n == 720);
			Assert::IsTrue(r2.candidates[0].stat < -0.5, L"16 lines still show the dip");
			Assert::IsTrue(r2.solves > 0 && r2.operatorBuilds > 0 && r2.cold, L"deterministic work counters: the first call builds operators");
			VerifyResult r3;
			Assert::IsTrue(v2.Evaluate(a.v, one, 1, few, r3));
			Assert::IsTrue(r3.operatorBuilds == 0 && !r3.cold && r3.solves == r2.solves, L"the second call is warm and does the same solves");
			Assert::IsTrue(r2.candidates[0].lineStat.size() == 16 && r2.candidates[0].segStat.size() == 16u * static_cast<size_t>(r2.candidates[0].segCount));
		}

		TEST_METHOD(SameLinesGiveByteIdenticalResultsInAnyCandidateOrderAndWithAWarmCache)
		{
			using namespace ChainSynth;
			const Axes& a = FullChain(720, 1280, kBicubic, 232u, 10);
			const int fwd[4] = { 720, 360, 540, 810 };
			const int rev[4] = { 810, 540, 360, 720 };
			DescaleVerifier v1;
			DescaleVerifier v2;
			VerifyResult r1;
			VerifyResult r2;
			VerifyResult r3;
			VerifyResult r4;
			Assert::IsTrue(v1.Evaluate(a.v, fwd, 4, VerifyOptions(), r1));
			Assert::IsTrue(v2.Evaluate(a.v, fwd, 4, VerifyOptions(), r2));
			Assert::IsTrue(v1.Evaluate(a.v, rev, 4, VerifyOptions(), r3));   // warm cache, other order
			VerifierSettings st;
			st.cacheLimit = 3;
			DescaleVerifier v4(st);
			Assert::IsTrue(v4.Evaluate(a.v, fwd, 4, VerifyOptions(), r4));
			for (size_t i = 0; i < 4; ++i)
			{
				Assert::IsTrue(ChainSynth::SameCandidate(r1.candidates[i], r2.candidates[i]), L"two fresh runs agree bit for bit");
				Assert::IsTrue(ChainSynth::SameCandidate(r1.candidates[i], r4.candidates[i]), L"the cache size never changes a number");
				Assert::IsTrue(ChainSynth::SameCandidate(r1.candidates[i], r3.candidates[3 - i]), L"candidate order and a warm cache never change a number");
			}
			Assert::IsTrue(v1.CachedOperators() <= v1.Settings().cacheLimit);
		}

		// SID-OPT step 1: candidates that share integers (720/724 and 540/543 overlap in their coarse scans) read each other's solves; the
		// lines of a stage are solved as a batch. Neither may change a bit: every candidate of the combined call equals the same candidate
		// evaluated alone on a fresh verifier (no shared solves, nothing cached) and equals the single-line reference path.
		TEST_METHOD(SharedSolvesBatchedLinesAndTheOperatorCacheNeverChangeACandidate)
		{
			using namespace ChainSynth;
			const Axes& a = FullChain(720, 1280, kBicubic, 232u, 10);
			const int cands[6] = { 720, 724, 540, 543, 810, 360 };
			VerifierSettings all;
			all.maxExactCandidates = 8;   // every candidate to the exact stage, so a lone candidate and a combined one are comparable
			VerifierSettings single = all;
			single.batchedSolve = false;
			VerifierSettings tiny = all;
			tiny.cacheBytes = 3u * 1024u * 1024u;
			tiny.cacheLimit = 40;
			const LineSet* axes[2] = { &a.v, &a.h };
			for (int ax = 0; ax < 2; ++ax)
			{
				DescaleVerifier combined(all);
				DescaleVerifier reference(single);
				DescaleVerifier evicting(tiny);
				VerifyResult rc, rr, rs, rw;
				Assert::IsTrue(combined.Evaluate(*axes[ax], cands, 6, VerifyOptions(), rc));
				Assert::IsTrue(reference.Evaluate(*axes[ax], cands, 6, VerifyOptions(), rr));
				Assert::IsTrue(evicting.Evaluate(*axes[ax], cands, 6, VerifyOptions(), rs));
				Assert::IsTrue(evicting.Evaluate(*axes[ax], cands, 6, VerifyOptions(), rw));   // evicting cache, second pass
				Assert::IsTrue(rc.solves + rc.solvesReused == rr.solves + rr.solvesReused, L"same demand on the reference path");
				Assert::IsTrue(rc.solves == rr.solves, L"and the same executed solves (both share within the call)");
				int compared = 0;
				for (size_t i = 0; i < 6; ++i)
				{
					Assert::IsTrue(ChainSynth::SameCandidate(rc.candidates[i], rr.candidates[i]), L"batched = single-line reference path");
					Assert::IsTrue(ChainSynth::SameCandidate(rc.candidates[i], rs.candidates[i]), L"a evicting evicting cache never changes a number");
					Assert::IsTrue(ChainSynth::SameCandidate(rc.candidates[i], rw.candidates[i]), L"second pass on an evicting cache");
					if (!rc.candidates[i].valid)
						continue;   // a refined size equal to an earlier candidate's is dropped as a duplicate: only the combined call sees that
					DescaleVerifier alone(all);
					VerifyResult r1;
					Assert::IsTrue(alone.Evaluate(*axes[ax], &cands[i], 1, VerifyOptions(), r1));
					Assert::IsTrue(ChainSynth::SameCandidate(rc.candidates[i], r1.candidates[0]), L"shared solves equal a lone fresh evaluation");
					++compared;
				}
				Assert::IsTrue(compared >= 4, L"most candidates were compared");
				Assert::IsTrue(rc.solvesReused > 0, L"overlapping scans share solves");
				Assert::IsTrue(evicting.CachedOperators() <= tiny.cacheLimit);
				Assert::IsTrue(evicting.CachedBytes() <= tiny.cacheBytes, L"the byte budget holds for the TOTAL: operators + tap memo (+ kept solves, gone after the call)");
				Assert::IsTrue(combined.CachedBytes() <= all.cacheBytes, L"and the default budget too");
				Assert::IsTrue(evicting.CachedOperators() < combined.CachedOperators(), L"the evicting cache evicted");
			}
		}

		// SID-OPT levers on the coarse stage (Narrowing::kCoarseWindows, kCoarseRefine; OFF by default, measured later in order): one coarse window
		// per line, and a step-2 coarse grid with a refinement of the skipped integers. Both still refine an off-by-two candidate to the true size.
		TEST_METHOD(TheCoarseLeversAreOffByDefaultAndStillFindTheTrueSize)
		{
			using namespace ChainSynth;
			const Axes& a = FullChain(720, 1280, kBicubic, 232u, 10);
			Assert::IsTrue(VerifierSettings().coarseWindows == 2 && !VerifierSettings().coarseRefine && VerifierSettings().coarseStep == 1, L"shipped coarse stage");
			VerifierSettings one;
			one.coarseWindows = 1;
			VerifierSettings grid;
			grid.coarseStep = 2;
			grid.coarseRefine = true;
			const int cands[3] = { 722, 718, 720 };
			for (int c = 0; c < 3; ++c)
			{
				DescaleVerifier shipped;
				DescaleVerifier v1(one);
				DescaleVerifier v2(grid);
				VerifyResult r0, r1, r2;
				Assert::IsTrue(shipped.Evaluate(a.v, &cands[c], 1, VerifyOptions(), r0));
				Assert::IsTrue(v1.Evaluate(a.v, &cands[c], 1, VerifyOptions(), r1));
				Assert::IsTrue(v2.Evaluate(a.v, &cands[c], 1, VerifyOptions(), r2));
				Assert::IsTrue(r0.candidates[0].exactDone && r0.candidates[0].n == 720, L"shipped finds the true size");
				Assert::IsTrue(r1.candidates[0].exactDone && r1.candidates[0].n == 720, L"one coarse window finds it too");
				Assert::IsTrue(r2.candidates[0].exactDone && r2.candidates[0].n == 720, L"the step-2 grid with refinement finds it too");
				Assert::IsTrue(r1.solves < r0.solves && r2.solves < r0.solves, L"and does less work");
			}
		}

		// SID-OPT step 2 lever (Narrowing::kConfidentMaxExactCandidates, default 0 = off): when the caller forces its confident n, only that many
		// coarse-ranked challengers get the exact stage besides it. Default off: the shipped counts; on: the best challenger and the forced size.
		TEST_METHOD(TheConfidentAxisLeverPromotesFewerChallengersAndIsOffByDefault)
		{
			using namespace ChainSynth;
			const Axes& a = FullChain(720, 1280, kBicubic, 232u, 10);
			const int cand[4] = { 720, 360, 540, 810 };
			VerifyOptions forced;
			forced.forceExactN = 810;
			Assert::IsTrue(VerifierSettings().confidentMaxExactCandidates == 0 && VerifierSettings().exactHalfWidth == 1 && VerifierSettings().maxExactCandidates == 2,
				L"the shipped narrowing constants");
			DescaleVerifier shipped;
			VerifierSettings lv;
			lv.confidentMaxExactCandidates = 1;
			DescaleVerifier lever(lv);
			VerifyResult rs, rl, rn;
			Assert::IsTrue(shipped.Evaluate(a.v, cand, 4, forced, rs));
			Assert::IsTrue(lever.Evaluate(a.v, cand, 4, forced, rl));
			DescaleVerifier lever2(lv);
			Assert::IsTrue(lever2.Evaluate(a.v, cand, 4, VerifyOptions(), rn));   // nothing forced: the lever does not apply
			auto exactCount = [](const VerifyResult& r) {
				int e = 0;
				for (size_t i = 0; i < r.candidates.size(); ++i)
					if (r.candidates[i].exactDone)
						++e;
				return e;
			};
			Assert::IsTrue(exactCount(rl) == 2, L"the best challenger and the forced size");
			Assert::IsTrue(exactCount(rs) >= exactCount(rl) && exactCount(rs) <= 3, L"shipped: top 2 plus the forced size");
			Assert::IsTrue(exactCount(rn) == 2, L"unforced: the lever is idle");
			for (size_t i = 0; i < 4; ++i)
				if (rl.candidates[i].exactDone && rs.candidates[i].exactDone)
					Assert::IsTrue(ChainSynth::SameCandidate(rl.candidates[i], rs.candidates[i]), L"a candidate that gets the exact stage in both is the same number");
		}
	};

	TEST_CLASS(ChainProposerTests)
	{
	public:
		TEST_METHOD(PeriodsOfUpscaledChainsAreFoundAndNativesHaveNone)
		{
			using namespace ChainSynth;
			struct Case { int latV; int latH; int q; int n; };
			const Case cases[4] = { { 540, 960, 2, 540 }, { 720, 1280, 3, 720 }, { 360, 640, 3, 360 }, { 450, 800, 12, 450 } };
			for (int i = 0; i < 4; ++i)
			{
				const Axes& a = FullChain(cases[i].latV, cases[i].latH, kLanczos3, 801u + i, 10);
				PolyphaseProposer prop;
				Assert::IsTrue(prop.AddEvaluation(a.v));
				PeriodScore ps[kMaxCandidates];
				const int np = prop.Periods(ps, kMaxCandidates);
				bool found = false;
				for (int k = 0; k < np; ++k)
					if (ps[k].q == cases[i].q)
						found = true;
				Assert::IsTrue(found, L"the true period is accepted");
				ProposedCandidate pc[kMaxCandidates];
				const int c = prop.Propose(a.v.axisLen, nullptr, 0, pc, kMaxCandidates);
				bool has = false;
				for (int k = 0; k < c; ++k)
					if (pc[k].n == cases[i].n)
						has = true;
				Assert::IsTrue(has, L"the true size is among the proposals");
				Assert::IsTrue(c <= kMaxCandidates);
			}
			for (int b = 0; b < 2; ++b)
			{
				const Axes& a = Native(kHf, 811u, b == 0 ? 10 : 8);
				PolyphaseProposer prop;
				prop.AddEvaluation(a.v);
				prop.AddEvaluation(a.h);
				PeriodScore ps[kMaxCandidates];
				Assert::IsTrue(prop.Periods(ps, kMaxCandidates) == 0, L"a native picture has no phase period");
				PeriodScore all[32];
				const int na = prop.AllScores(all, 32);
				double maxRatio = 0.0;
				for (int k = 0; k < na; ++k)
					if (all[k].ratio > maxRatio)
						maxRatio = all[k].ratio;
				std::ostringstream mr;
				mr << "native max per-dof ratio over q = 2.." << (na + 1) << ": " << maxRatio << " (ratioMin 5)";
				Logger::WriteMessage(mr.str().c_str());
				Assert::IsTrue(maxRatio < 4.5, L"natives keep a safe margin below ratioMin");
			}
		}

		TEST_METHOD(CallerSizesComeFirstAndAreDeduplicated)
		{
			using namespace ChainSynth;
			const Axes& a = FullChain(540, 960, kLanczos3, 801u, 10);
			PolyphaseProposer prop;
			prop.AddEvaluation(a.v);
			const int caller[4] = { 777, 540, 777, 5 };   // 5 is not a plausible latent size
			ProposedCandidate pc[kMaxCandidates];
			const int c = prop.Propose(a.v.axisLen, caller, 4, pc, kMaxCandidates);
			Assert::IsTrue(c >= 2);
			Assert::IsTrue(pc[0].n == 777 && pc[0].source == kSourceCaller);
			Assert::IsTrue(pc[1].n == 540 && pc[1].source == kSourceCaller);
			int count540 = 0;
			for (int i = 0; i < c; ++i)
				if (pc[i].n == 540)
					++count540;
			Assert::IsTrue(count540 == 1, L"the polyphase 540 is not listed twice");
		}

		TEST_METHOD(AccumulationIsDeterministicAndResetClears)
		{
			using namespace ChainSynth;
			const Axes& a = FullChain(720, 1280, kLanczos3, 202u, 10);
			PolyphaseProposer p1;
			PolyphaseProposer p2;
			for (int e = 0; e < 3; ++e)
			{
				p1.AddEvaluation(a.v);
				p2.AddEvaluation(a.v);
			}
			PeriodScore s1[kMaxCandidates];
			PeriodScore s2[kMaxCandidates];
			const int n1 = p1.Periods(s1, kMaxCandidates);
			const int n2 = p2.Periods(s2, kMaxCandidates);
			Assert::IsTrue(n1 == n2 && n1 > 0);
			for (int i = 0; i < n1; ++i)
				Assert::IsTrue(s1[i].q == s2[i].q && std::memcmp(&s1[i].dBic, &s2[i].dBic, sizeof(double)) == 0, L"same sequence, same numbers");
			p1.Reset();
			Assert::IsTrue(p1.Periods(s1, kMaxCandidates) == 0 && p1.Evaluations() == 0);
		}
	};

	TEST_CLASS(ChainEvidenceTests)
	{
	public:
		TEST_METHOD(ThresholdsFollowTheDocumentedFormula)
		{
			using namespace SourceIdentity::Chain;
			const Thresholds t = ComputeThresholds(EvidenceSettings());
			Assert::IsTrue(t.c1 > 14.7 && t.c1 < 15.0, L"1 per 100 h, 10 s, 8 candidates x 10 kernels is about 15 nats");
			EvidenceSettings s;
			s.targetRatePerHour = 1.0;
			const Thresholds t2 = ComputeThresholds(s);
			Assert::IsTrue(t2.c1 < t.c1, L"a laxer target rate lowers c1");
			Assert::AreEqual(-std::log(1.0 * 10.0 / 3600.0) + std::log(80.0), t2.c1, 1e-9);
		}

		TEST_METHOD(NullClassesAreChosenByTheSizeRelativeToTheAxis)
		{
			using namespace SourceIdentity::Chain;
			Assert::IsTrue(ClassifyLatent(540, 1080) == kClassK8, L"1/2 = 4/8");
			Assert::IsTrue(ClassifyLatent(541, 1080) == kClassK8, L"within +-2");
			Assert::IsTrue(ClassifyLatent(945, 1080) == kClassK8, L"7/8");
			Assert::IsTrue(ClassifyLatent(675, 1080) == kClassK8, L"5/8 is k/8");
			Assert::IsTrue(ClassifyLatent(1080 * 9 / 16, 1080) == kClassK16, L"9/16");
			Assert::IsTrue(ClassifyLatent(720, 1080) == kClassRational, L"2/3");
			Assert::IsTrue(ClassifyLatent(360, 1080) == kClassRational, L"1/3");
			Assert::IsTrue(ClassifyLatent(450, 1080) == kClassGeneric, L"5/12 has q = 12 > 6");
			Assert::IsTrue(ClassifyLatent(1000, 1080) == kClassGeneric);
		}

		TEST_METHOD(PlaceholderIncrementsFavourADipAndPenaliseNoDip)
		{
			using namespace SourceIdentity::Chain;
			const NullTables t = NullTables::Placeholder();
			Assert::IsTrue(t.placeholder);
			for (int c = 0; c < kNullClassCount; ++c)
			{
				Assert::IsTrue(t.LogLikelihoodRatio(c, -1.2) > 5.0, L"a deep dip is decisive");
				Assert::IsTrue(t.LogLikelihoodRatio(c, 0.0) < 0.0, L"no dip counts against an upscale");
			}
			Assert::IsTrue(t.LogLikelihoodRatio(kClassK8, -0.15) < 0.0, L"a shallow dip at a coding-grid size is not evidence");
		}

		TEST_METHOD(OneShotIsCappedAndSeveralShotsReachC1)
		{
			using namespace ChainSynth;
			VerifyResult vr;
			vr.candidates.push_back(MakeCandidate(540, -1.2, 5.0));
			ChainEvidence ev;
			const double c1 = ev.GetThresholds().c1;
			EvidenceUpdate u;
			for (int e = 0; e < 6; ++e)
			{
				Assert::IsTrue(ev.Submit(1, Observe(vr, 1080, 1, false), u));
				Assert::IsTrue(u.informative && !u.hold);
			}
			AxisSummary s = ev.Summary(1);
			Assert::IsTrue(s.hasBest && s.n == 540);
			Assert::IsTrue(s.llr <= 0.5 * c1 + 1e-9 && s.llr > 0.5 * c1 - 1e-9, L"one shot saturates at c1 / 2");
			Assert::IsFalse(s.aboveC1);
			for (uint32_t shot = 2; shot <= 4; ++shot)
				for (int e = 0; e < 3; ++e)
					ev.Submit(1, Observe(vr, 1080, shot, false), u);
			s = ev.Summary(1);
			Assert::IsTrue(s.aboveC1, L"four shots of decisive evidence pass c1");
			Assert::IsTrue(s.shots == 4 && s.informativeEvals == 15);
			Assert::IsTrue(s.otherAxisAbstains, L"the other axis gave nothing: relaxed, no prior");
			Assert::AreEqual(0.0, s.prior, 0.0);
			Assert::IsTrue((u.reason & kReasonNoPower) != 0, L"unseen probe is reported");
			Assert::IsFalse(u.nativeCounted);
		}

		// ---- N3 (SID train r2): the recent window in seconds, derived from the measured evaluation rate ----------------------------------
		// One evaluation of the axis (1080 px) at second `t`: candidate `n` with a decisive dip, the probe unseen, shot `shot`.
		static void FeedAt(SourceIdentity::Chain::ChainEvidence& ev, int n, int t, uint32_t shot, bool timed, int64_t stepUs = 1000000)
		{
			using namespace ChainSynth;
			VerifyResult vr;
			vr.candidates.push_back(MakeCandidate(n, -1.2, 5.0));
			AxisObservation o = Observe(vr, 1080, shot, false);
			if (timed)
				o.timeUs = static_cast<int64_t>(t) * stepUs;
			EvidenceUpdate u;
			ev.Submit(1, o, u);
		}

		TEST_METHOD(AnAbrRungChangeMidPlayReConvergesWithinTheRecentWindowButNotWithoutOne)
		{
			using namespace SourceIdentity::Chain;
			ChainEvidence windowed, unlimited;
			// 40 s of a 540 upscale (4 shots), then the truth is 720 (shots 5, 6, ...; 540 is no longer evaluated).
			for (int t = 0; t < 40; ++t)
			{
				FeedAt(windowed, 540, t, 1 + static_cast<uint32_t>(t / 10), true);
				FeedAt(unlimited, 540, t, 1 + static_cast<uint32_t>(t / 10), false);
			}
			Assert::IsTrue(windowed.Summary(1).aboveC1 && windowed.Summary(1).n == 540 && unlimited.Summary(1).n == 540);
			for (int t = 40; t <= 65; ++t)
			{
				FeedAt(windowed, 720, t, 5 + static_cast<uint32_t>((t - 40) / 10), true);
				FeedAt(unlimited, 720, t, 5 + static_cast<uint32_t>((t - 40) / 10), false);
			}
			const AxisSummary w = windowed.Summary(1), u = unlimited.Summary(1);
			Assert::IsTrue(w.hasBest && w.n == 720 && w.aboveC1, L"the old 540 shots expired: the new rung reaches c1 inside the window");
			Assert::IsTrue(u.n == 540, L"without a window the old evidence still outvotes the new rung (the failure N3 removes)");
		}

		TEST_METHOD(TheWindowIsInSecondsDerivedFromTheMeasuredRateNeverAFrameCount)
		{
			using namespace SourceIdentity::Chain;
			ChainEvidence a, b, none;
			Assert::AreEqual(0.0, a.WindowSeconds(1), 0.0, L"no rate measured yet: no window");
			for (int t = 0; t < 12; ++t)
			{
				FeedAt(a, 540, t, 1, true, 1000000);        // one evaluation per second
				FeedAt(b, 540, t, 1, true, 5000000);        // one every five seconds
				FeedAt(none, 540, t, 1, false);
			}
			const EvidenceSettings s;
			const double c1 = ComputeThresholds(s).c1;
			const double w1 = s.windowMargin * (c1 / s.windowYieldNats) * 1.0;
			Assert::AreEqual(w1, a.WindowSeconds(1), 1e-6, L"margin x (c1 / yield) evaluation intervals");
			Assert::AreEqual(5.0 * w1, b.WindowSeconds(1), 1e-6, L"five times the interval, five times the window: seconds, not counts");
			Assert::AreEqual(0.0, none.WindowSeconds(1), 0.0, L"no source time given: nothing expires");
			EvidenceSettings fast;
			ChainEvidence f(fast);
			for (int t = 0; t < 4; ++t)
				FeedAt(f, 540, t, 1, true, 1000);           // 1 ms apart: clamped to the minimum
			Assert::AreEqual(fast.windowMinSec, f.WindowSeconds(1), 1e-9);
		}

		TEST_METHOD(AHoldEvaluationForgetsTheAccumulationOfThatAxisOnly)
		{
			using namespace SourceIdentity::Chain;
			using namespace ChainSynth;
			ChainEvidence ev;
			for (int t = 0; t < 40; ++t)
			{
				FeedAt(ev, 540, t, 1 + static_cast<uint32_t>(t / 5), true);   // shots of 5 s (were 10 s): three shots still fit inside the 15.9 s window (revert window, margin 1.5)
				VerifyResult other;
				other.candidates.push_back(MakeCandidate(540, -1.2, 5.0));
				EvidenceUpdate u0;
				ev.Submit(0, Observe(other, 1920, 1 + static_cast<uint32_t>(t / 5), false), u0);
			}
			Assert::IsTrue(ev.Summary(1).hasBest && ev.Summary(1).aboveC1);
			VerifyResult many;
			many.candidates.push_back(MakeCandidate(720, -0.6, 5.0));
			for (int j = 0; j < 10; ++j)
				many.candidates[0].lineStat[static_cast<size_t>(j)] = 0.0;      // 10 of 32 lines contradict: an overlay
			AxisObservation o = Observe(many, 1080, 5, true);
			o.timeUs = 40 * 1000000LL;
			EvidenceUpdate u;
			Assert::IsTrue(ev.Submit(1, o, u));
			Assert::IsTrue(u.hold, L"fixture: the overlay is a HOLD");
			Assert::IsFalse(ev.Summary(1).hasBest, L"an overlay / menu / PiP starts the accumulation of that axis over");
			Assert::IsTrue(ev.Summary(1).informativeEvals == 0 && ev.Summary(1).nativeEvals == 0);
			Assert::IsTrue(ev.Summary(0).hasBest, L"the other axis is untouched");
		}

		// ---- SID-CAL2 E2 (owner-approved latch-semantics change): the minimum informative-shot dwell, in source seconds --------------------------
		// A shot's evidence counts toward a candidate once the shot has lasted kMinShotDwellSec (3 s); a shot that ends sooner adds nothing.
		TEST_METHOD(TheMinimumShotDwellIsThreeSecondsAndDefaultsOn)
		{
			using namespace SourceIdentity::Chain;
			Assert::AreEqual(3.0, kMinShotDwellSec, 0.0, L"the owner decision: about 3 s of source time");
			Assert::AreEqual(kMinShotDwellSec, EvidenceSettings().minShotDwellSec, 0.0, L"the shipped setting is the named constant");
		}

		TEST_METHOD(RapidCutsShorterThanTheDwellAddNoEvidence)
		{
			using namespace SourceIdentity::Chain;
			EvidenceSettings off;
			off.minShotDwellSec = 0.0;
			ChainEvidence control(off);
			ChainEvidence everyOne, everyTwo;
			for (int t = 0; t < 40; ++t)
			{
				FeedAt(control, 540, t, 1 + static_cast<uint32_t>(t), true);           // a cut at every evaluation, no dwell: the evidence adds up
				FeedAt(everyOne, 540, t, 1 + static_cast<uint32_t>(t), true);          // a cut every 1 s
				FeedAt(everyTwo, 540, t, 1 + static_cast<uint32_t>(t / 2), true);      // a cut every 2 s
			}
			Assert::IsTrue(control.Summary(1).hasBest && control.Summary(1).aboveC1, L"fixture: without the dwell forty one-evaluation shots reach c1");
			const AxisSummary a = everyOne.Summary(1), b = everyTwo.Summary(1);
			Assert::IsFalse(a.hasBest || a.aboveC1, L"cuts every 1 s: every shot ended before it lasted 3 s, nothing was credited");
			Assert::IsFalse(b.hasBest || b.aboveC1, L"cuts every 2 s: the same");
			Assert::IsTrue(a.shots == 40 && a.informativeEvals == 40, L"the reading's own counters still see every informative evaluation");
			Assert::AreEqual(0.0, a.llr, 0.0);
		}

		TEST_METHOD(AShotThatLastsTheDwellIsCreditedWhenItsSuccessorStartsAndNotBefore)
		{
			using namespace SourceIdentity::Chain;
			ChainEvidence ev;
			// Shots of exactly 3 s (evaluations at t, t+1, t+2; the next shot starts at t+3): the shot lasted 3 s at the cut and is credited then.
			for (int t = 0; t < 40; ++t)
				FeedAt(ev, 540, t, 1 + static_cast<uint32_t>(t / 3), true);
			const AxisSummary s = ev.Summary(1);
			Assert::IsTrue(s.hasBest && s.n == 540 && s.aboveC1, L"three-second shots count in full (the boundary is inclusive)");
		}

		TEST_METHOD(ANormalFiveSecondShotKeepsItsEvidenceAndItIsOnlyLater)
		{
			using namespace SourceIdentity::Chain;
			EvidenceSettings off;
			off.minShotDwellSec = 0.0;
			ChainEvidence before(off), after;
			double llrBefore11 = 0.0, llrAfter11 = 0.0;
			for (int t = 0; t < 15; ++t)
			{
				const uint32_t shot = 1 + static_cast<uint32_t>(t / 5);              // three shots of 5 s
				FeedAt(before, 540, t, shot, true);
				FeedAt(after, 540, t, shot, true);
				if (t == 11)
				{
					llrBefore11 = before.Summary(1).llr;
					llrAfter11 = after.Summary(1).llr;
				}
			}
			Assert::IsTrue(llrAfter11 < llrBefore11 - 1.0, L"2 s into the third shot its evidence is still held (it has not lasted 3 s yet)");
			const AxisSummary b = before.Summary(1), a = after.Summary(1);
			Assert::AreEqual(b.llr, a.llr, 1e-9, L"once the shot has lasted the dwell its evidence is exactly what it was without the dwell");
			Assert::IsTrue(a.hasBest && a.n == b.n && a.shots == b.shots && a.informativeEvals == b.informativeEvals);
			Assert::IsTrue(a.aboveC1 == b.aboveC1);
		}

		TEST_METHOD(ThePerShotCapStillHoldsWithTheDwell)
		{
			using namespace SourceIdentity::Chain;
			ChainEvidence ev;
			for (int t = 0; t < 30; ++t)
				FeedAt(ev, 540, t, 1, true);                                            // one 30 s shot, decisive evaluations
			const AxisSummary s = ev.Summary(1);
			Assert::IsTrue(s.hasBest && s.n == 540);
			Assert::AreEqual(0.5 * ev.GetThresholds().c1, s.llr, 1e-9, L"one shot saturates at c1 / 2");
			Assert::IsFalse(s.aboveC1, L"c1 still needs two shots");
		}

		TEST_METHOD(WithoutSourceTimeTheDwellCannotApplyAndTheEvidenceCountsAtOnce)
		{
			using namespace SourceIdentity::Chain;
			ChainEvidence ev;
			for (int t = 0; t < 40; ++t)
				FeedAt(ev, 540, t, 1 + static_cast<uint32_t>(t), false);               // no timeUs: nothing to measure the dwell with
			Assert::IsTrue(ev.Summary(1).hasBest && ev.Summary(1).aboveC1, L"no source time: the former behaviour (evidence counts per shot at once)");
		}

		TEST_METHOD(AHoldEvaluationDropsTheEvidenceHeldForTheCurrentShot)
		{
			using namespace SourceIdentity::Chain;
			using namespace ChainSynth;
			ChainEvidence ev;
			FeedAt(ev, 540, 0, 1, true);                                                // held: the shot is 0 s old
			FeedAt(ev, 540, 1, 1, true);                                                // held
			VerifyResult many;
			many.candidates.push_back(MakeCandidate(720, -0.6, 5.0));
			for (int j = 0; j < 10; ++j)
				many.candidates[0].lineStat[static_cast<size_t>(j)] = 0.0;              // an overlay: HOLD
			AxisObservation o = Observe(many, 1080, 1, true);
			o.timeUs = 2 * 1000000LL;
			EvidenceUpdate u;
			Assert::IsTrue(ev.Submit(1, o, u) && u.hold);
			FeedAt(ev, 540, 3, 1, true);                                                // the shot has now lasted 3 s: only THIS evaluation is credited
			const AxisSummary s = ev.Summary(1);
			Assert::IsTrue(s.hasBest && s.n == 540 && s.informativeEvals == 1, L"the HOLD started the accumulation over, held evidence included");
			Assert::IsTrue(s.llr > 0.0 && s.llr < 6.0, L"one evaluation's increment (clamped at 5 nats), not three");
		}

		// ---- Revert window (owner-approved): window margin 3.0 -> 1.5, the first cut after a HOLD clears, black frames and ordinary cuts do not ----
		TEST_METHOD(TheRevertWindowIsAboutSixteenSecondsAtAOneSecondIntervalAndHoldsMoreEvaluationsThanC1Needs)
		{
			using namespace SourceIdentity::Chain;
			const EvidenceSettings s;
			const double c1 = ComputeThresholds(s).c1;
			const double needed = c1 / s.windowYieldNats;    // evaluations the F0 yield needs to reach c1
			Assert::AreEqual(1.5, s.windowMargin, 0.0, L"the window margin is 1.5 (it was 3.0)");
			ChainEvidence ev;
			for (int t = 0; t < 12; ++t)
				FeedAt(ev, 540, t, 1, true);                // one evaluation per second
			const double w = ev.WindowSeconds(1);
			char line[400];
			snprintf(line, sizeof(line), "revert window: c1 %.3f, yield %.1f nats per evaluation -> %.1f evaluations needed; W = %.1f x %.1f = %.2f s at a 1 s interval, "
				"so %.1f evaluations fit in the window (%.2f x what c1 needs)", c1, s.windowYieldNats, needed, s.windowMargin, needed, w, w / 1.0, w / needed);
			Logger::WriteMessage(line);
			Assert::AreEqual(s.windowMargin * needed, w, 1e-6, L"W = margin x (c1 / yield) x interval");
			Assert::IsTrue(w > 15.5 && w < 16.5, L"about 16 s at a 1 s interval");
			Assert::IsTrue(w > needed, L"the window holds more evaluations than the yield needs to reach c1");
		}

		TEST_METHOD(AnAbrRungChangeWithNoEventLetsTheOldRungGoAndFollowsTheNewOneWithinTheWindowThePrintedTimes)
		{
			using namespace SourceIdentity::Chain;
			// 40 s of a 540 upscale (shots of 10 s), then the truth is 720 with NO event (no discontinuity, no HOLD, no clear): only the
			// window and the new rung's own evidence move the reading. 540 is no longer evaluated, so no contrary evidence helps: the W case.
			ChainEvidence ev;
			for (int t = 0; t < 40; ++t)
				FeedAt(ev, 540, t, 1 + static_cast<uint32_t>(t / 10), true);
			Assert::IsTrue(ev.Summary(1).hasBest && ev.Summary(1).n == 540 && ev.Summary(1).aboveC1, L"fixture: 540 is confident before the change");
			const double window = ev.WindowSeconds(1);
			const double interval = 1.0;
			int letGo = -1, follow = -1;
			for (int t = 40; t <= 90; ++t)
			{
				FeedAt(ev, 720, t, 5 + static_cast<uint32_t>((t - 40) / 10), true);
				const AxisSummary s = ev.Summary(1);
				if (letGo < 0 && !(s.hasBest && s.n == 540 && s.aboveC1))
					letGo = t - 40;
				if (follow < 0 && s.hasBest && s.n == 720 && s.aboveC1)
					follow = t - 40;
			}
			char line[400];
			snprintf(line, sizeof(line), "ABR rung change, no event: the old rung (540) stops being confident %d s after the change, the new rung (720) is confident %d s after it; "
				"window %.1f s, evaluation interval %.1f s, shots of 10 s; bound W + 2 x interval = %.1f s", letGo, follow, window, interval, window + 2.0 * interval);
			Logger::WriteMessage(line);
			Assert::IsTrue(letGo >= 0 && follow >= 0, L"both happen");
			Assert::IsTrue(letGo <= follow, L"the old rung is let go no later than the new one is followed");
			Assert::IsTrue(letGo <= window + interval, L"every old shot is outside the window W after the last old evaluation (plus one evaluation to read it)");
			Assert::IsTrue(follow <= window + 2.0 * interval, L"the new rung reaches c1 within the window plus the evaluation and the shot granularity (two shots inside W)");
		}

		TEST_METHOD(TheFirstCutAfterAHoldClearsBothAxesButAnOrdinaryCutAndABlackEvaluationDoNot)
		{
			using namespace SourceIdentity::Chain;
			using namespace ChainSynth;
			ChainEvidence ev;
			EvidenceUpdate u;
			// Both axes read the same 540 upscale (1080 px axes), one evaluation per second, shots of 10 s.
			auto both = [&ev, &u](const VerifyResult& vr, int t, uint32_t shot) {
				for (int axis = 0; axis < 2; ++axis)
				{
					AxisObservation o = Observe(vr, 1080, shot, false);
					o.timeUs = static_cast<int64_t>(t) * 1000000;
					ev.Submit(axis, o, u);
				}
			};
			VerifyResult up;
			up.candidates.push_back(MakeCandidate(540, -1.2, 5.0));
			for (int t = 0; t < 40; ++t)
				both(up, t, 1 + static_cast<uint32_t>(t / 10));
			Assert::IsTrue(ev.Summary(0).aboveC1 && ev.Summary(1).aboveC1, L"fixture: both axes are confident");

			Assert::IsFalse(ev.NoteCut(), L"an ordinary cut (no HOLD happened) clears nothing");
			Assert::IsTrue(ev.Summary(0).aboveC1 && ev.Summary(1).aboveC1, L"the window is intact after an ordinary cut");

			// A black / flat evaluation: the line gate fails, nothing is informative, nothing is a HOLD.
			VerifyResult black;
			black.candidates.push_back(MakeCandidate(540, 0.0, 0.1));
			both(black, 40, 4);
			Assert::IsFalse(u.informative || u.hold, L"fixture: a black evaluation abstains and is no HOLD");
			Assert::IsFalse(ev.NoteCut(), L"a cut after a black frame clears nothing");
			Assert::IsTrue(ev.Summary(0).aboveC1 && ev.Summary(1).aboveC1, L"a black frame does not clear the window");

			// A HOLD on the V axis only (an overlay: 10 of 32 lines contradict), at t = 41.
			VerifyResult overlay;
			overlay.candidates.push_back(MakeCandidate(720, -0.6, 5.0));
			for (int j = 0; j < 10; ++j)
				overlay.candidates[0].lineStat[static_cast<size_t>(j)] = 0.0;
			AxisObservation oh = Observe(overlay, 1080, 4, true);
			oh.timeUs = 41 * 1000000LL;
			Assert::IsTrue(ev.Submit(1, oh, u) && u.hold, L"fixture: the overlay is a HOLD");
			Assert::IsFalse(ev.Summary(1).hasBest, L"the HOLD itself forgets that axis (the end of the episode needs no further clear)");
			Assert::IsTrue(ev.Summary(0).hasBest, L"the other axis is untouched");

			// The evidence re-gathers after the episode.
			for (int t = 42; t < 72; ++t)
				both(up, t, 1 + static_cast<uint32_t>(t / 10));
			Assert::IsTrue(ev.Summary(0).aboveC1 && ev.Summary(1).aboveC1, L"fixture: both axes are confident again after the episode");

			// The first cut after the episode: both axes start over (the HOLD was on one axis; the other is cleared too).
			Assert::IsTrue(ev.NoteCut(), L"the first cut after a HOLD episode clears");
			Assert::IsFalse(ev.Summary(0).hasBest || ev.Summary(1).hasBest, L"both axes are cleared");
			Assert::IsTrue(ev.Summary(0).informativeEvals == 0 && ev.Summary(1).informativeEvals == 0 && ev.Summary(1).nativeEvals == 0);
			Assert::IsFalse(ev.NoteCut(), L"only the first cut after the episode clears");
			both(up, 72, 8);
			Assert::IsFalse(ev.Summary(1).aboveC1, L"after the clear the reading needs new evidence (UNSURE): one evaluation does not reach c1");
		}

		TEST_METHOD(AResetClearsBothAxesAndTheHoldMemory)
		{
			using namespace SourceIdentity::Chain;
			using namespace ChainSynth;
			ChainEvidence ev;
			VerifyResult overlay;
			overlay.candidates.push_back(MakeCandidate(720, -0.6, 5.0));
			for (int j = 0; j < 10; ++j)
				overlay.candidates[0].lineStat[static_cast<size_t>(j)] = 0.0;
			EvidenceUpdate u;
			AxisObservation oh = Observe(overlay, 1080, 1, true);
			oh.timeUs = 1000000;
			Assert::IsTrue(ev.Submit(1, oh, u) && u.hold);
			ev.Reset();                                     // a resync / format change / ClearWindow: the same path
			Assert::IsFalse(ev.NoteCut(), L"a reset also ends the HOLD memory: the next cut is an ordinary one");
		}

		TEST_METHOD(NoDipEvidenceAccumulatesAgainstTheUpscaleAndForNativeOnlyWithPower)
		{
			using namespace ChainSynth;
			VerifyResult vr;
			vr.candidates.push_back(MakeCandidate(720, -0.005, 5.0));
			ChainEvidence ev;
			EvidenceUpdate u;
			for (uint32_t shot = 1; shot <= 4; ++shot)
				ev.Submit(0, Observe(vr, 1080, shot, false), u);
			Assert::IsTrue(ev.Summary(0).llr < 0.0, L"a flat statistic is evidence against an upscale");
			Assert::IsTrue(ev.Summary(0).nativeEvals == 0, L"no native evidence without power");
			ChainEvidence ev2;
			for (uint32_t shot = 1; shot <= 4; ++shot)
				for (int e = 0; e < 4; ++e)
					ev2.Submit(0, Observe(vr, 1080, shot, true), u);
			const AxisSummary s = ev2.Summary(0);
			Assert::IsTrue(s.nativeEvals == 16 && s.nativeLlr > 0.0, L"with power, no dip is positive native evidence");
			Assert::IsTrue(u.nativeCounted && u.nativeIncrement > 0.0);
			Assert::IsTrue(s.llr < ev2.GetThresholds().c1);
		}

		TEST_METHOD(LineGateMakesLowDetailEvaluationsAbstain)
		{
			using namespace ChainSynth;
			VerifyResult vr;
			vr.candidates.push_back(MakeCandidate(540, -1.0, 0.3));   // detail 0.3 codes: below 1.5 x the 10-bit floor (0.29) = 0.43
			ChainEvidence ev;
			EvidenceUpdate u;
			Assert::IsTrue(ev.Submit(1, Observe(vr, 1080, 1, false), u));
			Assert::IsFalse(u.informative);
			Assert::IsTrue((u.reason & kReasonLowDetail) != 0);
			Assert::IsFalse(ev.Summary(1).hasBest, L"abstaining leaves no hypothesis");
			// An 8-bit floor (1.155 codes) puts the gate at 1.73 codes.
			VerifyResult vr2;
			vr2.candidates.push_back(MakeCandidate(540, -1.0, 1.5));
			AxisObservation o = Observe(vr2, 1080, 1, false);
			o.floorCodes = 1.155;
			Assert::IsTrue(ev.Submit(1, o, u));
			Assert::IsFalse(u.informative, L"1.5 codes of detail is below the 8-bit gate");
			VerifyResult vr3;
			vr3.candidates.push_back(MakeCandidate(540, -1.0, 2.0));
			o = Observe(vr3, 1080, 1, false);
			o.floorCodes = 1.155;
			Assert::IsTrue(ev.Submit(1, o, u));
			Assert::IsTrue(u.informative, L"2 codes of detail passes the 8-bit gate (1.73)");
			// The old default (3 x the floor) would have abstained: the gate factor is a tunable.
			EvidenceSettings strict;
			strict.lineGateFactor = 3.0;
			ChainEvidence ev3(strict);
			Assert::IsTrue(ev3.Submit(1, o, u));
			Assert::IsFalse(u.informative);
			Assert::IsTrue((u.reason & kReasonLowDetail) != 0);
			Assert::AreEqual(1.5, EvidenceSettings().lineGateFactor, 0.0, L"default gate");
			Assert::AreEqual(1.5, ProbeSettings().lineGateFactor, 0.0, L"default probe gate");
		}

		TEST_METHOD(ContradictingLinesAreMaskedBelowTwentyPercentAndHoldAbove)
		{
			using namespace ChainSynth;
			ChainEvidence ev;
			EvidenceUpdate u;
			VerifyResult few;
			few.candidates.push_back(MakeCandidate(720, -0.6, 5.0));
			for (int j = 0; j < 4; ++j)
				few.candidates[0].lineStat[static_cast<size_t>(j * 8)] = 0.0;   // 4 of 32 lines (12.5%) see no dip
			Assert::IsTrue(ev.Submit(1, Observe(few, 1080, 1, false), u));
			Assert::IsTrue(u.informative && !u.hold);
			Assert::IsTrue((u.reason & kReasonMasked) != 0 && u.cand[0].linesMasked == 4);
			Assert::AreEqual(-0.6, u.cand[0].stat, 1e-9, L"the masked lines do not pull the statistic");
			VerifyResult many;
			many.candidates.push_back(MakeCandidate(720, -0.6, 5.0));
			for (int j = 0; j < 10; ++j)
				many.candidates[0].lineStat[static_cast<size_t>(j)] = 0.0;      // 10 of 32 (31%)
			ChainEvidence ev2;
			Assert::IsTrue(ev2.Submit(1, Observe(many, 1080, 1, true), u));
			Assert::IsTrue(u.hold && !u.informative && (u.reason & kReasonMixed) != 0, L"a mixed picture is a visible HOLD hint");
			Assert::IsFalse(ev2.Summary(1).hasBest, L"a HOLD accumulates nothing");
			Assert::IsTrue(ev2.Summary(1).informativeEvals == 0);
			// The segment map along the lines: ten of sixteen segments see no dip on every line.
			VerifyResult segs;
			segs.candidates.push_back(MakeCandidate(720, -0.6, 5.0));
			for (int j = 0; j < 32; ++j)
				for (int g = 0; g < 10; ++g)
					segs.candidates[0].segStat[static_cast<size_t>(j * 16 + g)] = 0.0;
			ChainEvidence ev3;
			Assert::IsTrue(ev3.Submit(1, Observe(segs, 1080, 1, true), u));
			Assert::IsTrue(u.hold && (u.reason & kReasonMixed) != 0, L"overlay over part of the line is a HOLD hint too");
		}

		TEST_METHOD(LoopNightHalfSizeUpscalesAt8BitsReachC1WithinFifteenEvaluations)
		{
			using namespace ChainSynth;
			const int kernels[2] = { kBilinear, kBicubic };
			const double floorCodes = 4.0 / std::sqrt(12.0);
			for (int ki = 0; ki < 2; ++ki)
			{
				const int kernel = kernels[ki];
				std::ostringstream key;
				key << "loopnight" << kernel;
				const Axes& a = Cached(key.str(), [=]() {
					Image sc = Scene(540, 960, 10.0, 1201u + static_cast<uint32_t>(kernel), kGrain);
					Image up = ResizeAxis(ResizeAxis(sc, 0, kFrameH, kernel), 1, kFrameW, kernel);
					Quantize(up, 8);
					return up;
				}, MakeRect(0, 0, kFrameW, kFrameH));
				for (int axis = 0; axis < 2; ++axis)
				{
					const LineSet& ls = axis == 0 ? a.h : a.v;
					DescaleVerifier verifier;
					const AxisRun run = Analyse(ls, std::vector<int>(), verifier);
					ChainEvidence ev;
					EvidenceUpdate u;
					int reached = 0;
					for (int e = 1; e <= 15 && reached == 0; ++e)
					{
						AxisObservation o;
						o.verify = &run.vr;
						o.axisLen = ls.axisLen;
						o.floorCodes = floorCodes;
						o.shotId = 1u + static_cast<uint32_t>((e - 1) / 2);   // a new shot every 2 evaluations
						ev.Submit(axis, o, u);
						if (ev.Summary(axis).aboveC1)
							reached = e;
					}
					std::ostringstream m;
					m << "loop night, kernel " << Kernel(kernel).name << ", axis " << axis << ": c1 reached after " << reached << " evaluations";
					Logger::WriteMessage(m.str().c_str());
					Assert::IsTrue(reached > 0 && reached <= 15, L"a textured 8-bit half-size upscale reaches c1 within 15 evaluations");
					const AxisSummary sm = ev.Summary(axis);
					Assert::IsTrue(sm.hasBest && sm.n == ls.axisLen / 2, L"at the true size");
					// Regression pin: the old 3 x floor gate abstains on exactly these lines.
					EvidenceSettings strict;
					strict.lineGateFactor = 3.0;
					ChainEvidence ev3(strict);
					AxisObservation o3;
					o3.verify = &run.vr;
					o3.axisLen = ls.axisLen;
					o3.floorCodes = floorCodes;
					o3.shotId = 1;
					ev3.Submit(axis, o3, u);
					Assert::IsFalse(u.informative, L"the 3x gate abstains on 8-bit lines of this detail");
					Assert::IsTrue((u.reason & kReasonLowDetail) != 0);
				}
			}
		}

		TEST_METHOD(SizesWithinOnePixelShareOneHypothesis)
		{
			using namespace ChainSynth;
			ChainEvidence ev;
			EvidenceUpdate u;
			const NullTables t = NullTables::Placeholder();
			const double one = ClampD(t.LogLikelihoodRatio(ClassifyLatent(450, 1080), -0.2), -3.0, 5.0);
			Assert::IsTrue(one > 1.0 && one < 4.0, L"a moderate dip: not clamped");
			// Within one evaluation: 450 and 451 are one cluster, counted once (the better one).
			VerifyResult both;
			both.candidates.push_back(MakeCandidate(450, -0.12, 5.0));
			both.candidates.push_back(MakeCandidate(451, -0.2, 5.0));
			Assert::IsTrue(ev.Submit(1, Observe(both, 1080, 1, false), u));
			Assert::IsTrue(u.cand[0].clustered && !u.cand[0].informative && u.cand[1].informative, L"the weaker neighbour is clustered away");
			Assert::AreEqual(one, ev.Summary(1).llr, 1e-9, L"counted once");
			Assert::IsTrue(ev.Summary(1).n == 451);
			// Across shots: the refined size jitters 451 -> 450 -> 451: still one hypothesis, the value follows.
			VerifyResult a450;
			a450.candidates.push_back(MakeCandidate(450, -0.2, 5.0));
			VerifyResult a451;
			a451.candidates.push_back(MakeCandidate(451, -0.2, 5.0));
			ev.Submit(1, Observe(a450, 1080, 2, false), u);
			ev.Submit(1, Observe(a451, 1080, 3, false), u);
			const AxisSummary s = ev.Summary(1);
			Assert::AreEqual(3.0 * one, s.llr, 1e-9, L"the jitter does not split the evidence");
			Assert::IsTrue(s.n == 451, L"the hypothesis value is the latest best exact size");
			// Two apart are two hypotheses.
			ChainEvidence ev2;
			VerifyResult far1;
			far1.candidates.push_back(MakeCandidate(450, -0.2, 5.0));
			VerifyResult far2;
			far2.candidates.push_back(MakeCandidate(452, -0.2, 5.0));
			ev2.Submit(1, Observe(far1, 1080, 1, false), u);
			ev2.Submit(1, Observe(far2, 1080, 2, false), u);
			Assert::AreEqual(one, ev2.Summary(1).llr, 1e-9, L"2 px apart: separate hypotheses, no sharing");
		}

		TEST_METHOD(OnlyTheTopHypothesisCanHoldTheEvaluation)
		{
			using namespace ChainSynth;
			VerifyResult vr;
			vr.candidates.push_back(MakeCandidate(720, -1.0, 5.0));     // the true one: clean, deepest
			vr.candidates.push_back(MakeCandidate(360, 0.0, 5.0));      // a wrong one: most lines flat, a quarter of them dip
			for (int j = 0; j < 8; ++j)
				vr.candidates[1].lineStat[static_cast<size_t>(j * 4)] = -0.4;
			ChainEvidence ev;
			EvidenceUpdate u;
			Assert::IsTrue(ev.Submit(1, Observe(vr, 1080, 1, false), u));
			Assert::IsTrue(u.cand[1].mixed, L"the wrong candidate is mixed");
			Assert::IsFalse(u.hold, L"but it never holds the evaluation");
			Assert::IsTrue((u.reason & kReasonMixed) == 0);
			Assert::IsTrue(u.informative && u.cand[0].informative && !u.cand[1].informative);
			Assert::IsTrue(ev.Summary(1).hasBest && ev.Summary(1).n == 720);
			// The same mixed lines on the top hypothesis do hold.
			VerifyResult top;
			top.candidates.push_back(MakeCandidate(720, -1.0, 5.0));
			for (int j = 0; j < 10; ++j)
				top.candidates[0].lineStat[static_cast<size_t>(j)] = 0.0;
			top.candidates.push_back(MakeCandidate(360, 0.0, 5.0));
			ChainEvidence ev2;
			Assert::IsTrue(ev2.Submit(1, Observe(top, 1080, 1, false), u));
			Assert::IsTrue(u.hold && (u.reason & kReasonMixed) != 0);
		}

		TEST_METHOD(TwoAxisAgreementAddsAPriorAndDisagreementSubtractsIt)
		{
			using namespace ChainSynth;
			VerifyResult v1;
			VerifyResult h1;
			VerifyResult hOther;
			v1.candidates.push_back(MakeCandidate(720, -1.0, 5.0));
			h1.candidates.push_back(MakeCandidate(1280, -1.0, 5.0));        // 1280/1920 = 720/1080
			hOther.candidates.push_back(MakeCandidate(960, -1.0, 5.0));     // 1/2
			EvidenceUpdate u;
			ChainEvidence agree;
			ChainEvidence disagree;
			agree.Submit(1, Observe(v1, 1080, 1, false), u);
			agree.Submit(0, Observe(h1, 1920, 1, false), u);
			disagree.Submit(1, Observe(v1, 1080, 1, false), u);
			disagree.Submit(0, Observe(hOther, 1920, 1, false), u);
			const AxisSummary a = agree.Summary(1);
			const AxisSummary d = disagree.Summary(1);
			Assert::AreEqual(2.0, a.prior, 1e-12);
			Assert::AreEqual(-2.0, d.prior, 1e-12);
			Assert::IsFalse(a.otherAxisAbstains);
			Assert::AreEqual(a.llr + 2.0, a.llrWithPrior, 1e-12);
			// Order of submission never matters.
			ChainEvidence rev;
			rev.Submit(0, Observe(h1, 1920, 1, false), u);
			rev.Submit(1, Observe(v1, 1080, 1, false), u);
			const AxisSummary r = rev.Summary(1);
			Assert::IsTrue(std::memcmp(&r.llrWithPrior, &a.llrWithPrior, sizeof(double)) == 0 && r.n == a.n);
		}

		TEST_METHOD(NativePicturesNeverCrossC1OnThePlaceholderNulls)
		{
			using namespace ChainSynth;
			DescaleVerifier verifier;
			ChainEvidence ev;
			struct Frame { double hf; uint32_t seed; int bits; double blocky; };
			const Frame frames[7] = {
				{ 10.0, 901u, 10, 0.0 }, { 5.0, 902u, 10, 0.0 }, { 2.0, 903u, 10, 0.0 }, { 10.0, 904u, 8, 0.0 },
				{ 5.0, 905u, 8, 0.0 }, { kHf, 906u, 10, 0.7 }, { kHf, 907u, 8, 0.7 } };
			uint32_t shot = 0;
			bool nativeEarned = false;
			for (int f = 0; f < 7; ++f)
			{
				++shot;
				const Axes& a = Native(frames[f].hf, frames[f].seed, frames[f].bits, frames[f].blocky);
				const double floorCodes = frames[f].bits == 8 ? 4.0 / std::sqrt(12.0) : 1.0 / std::sqrt(12.0);
				const double step = frames[f].bits == 8 ? 4.0 : 1.0;
				for (int axis = 0; axis < 2; ++axis)
				{
					const LineSet& ls = axis == 0 ? a.h : a.v;
					std::vector<int> caller;
					const int N = ls.axisLen;
					const int num[7] = { 1, 2, 1, 5, 3, 7, 5 };
					const int den[7] = { 2, 3, 3, 12, 4, 8, 8 };
					for (int k = 0; k < 7; ++k)
						caller.push_back(ChainSynth::RoundToInt(static_cast<double>(N) * num[k] / den[k]));
					const AxisRun run = Analyse(ls, caller, verifier);
					ProbeResult pr;
					PowerProbe::Run(verifier, ls, floorCodes, step, ProbeSettings(), pr);
					AxisObservation o;
					o.verify = &run.vr;
					o.axisLen = N;
					o.floorCodes = floorCodes;
					o.probeRan = pr.ran;
					o.probeSeen = pr.seen;
					o.probeReason = pr.reason;
					o.shotId = shot;
					EvidenceUpdate u;
					for (int e = 0; e < 3; ++e)
						ev.Submit(axis, o, u);
					if (pr.seen)
						nativeEarned = true;
				}
			}
			for (int axis = 0; axis < 2; ++axis)
			{
				const AxisSummary s = ev.Summary(axis);
				std::ostringstream m;
				m << "native axis " << axis << ": best n=" << s.n << " llr=" << s.llr << " c1=" << ev.GetThresholds().c1 << " native=" << s.nativeLlr;
				Logger::WriteMessage(m.str().c_str());
				Assert::IsFalse(s.aboveC1, L"a native picture never reaches the upscale threshold");
				Assert::IsTrue(s.llr < ev.GetThresholds().c1);
				if (s.hasBest)
					Assert::IsTrue(s.llr < 0.5 * ev.GetThresholds().c1, L"not even half way");
			}
			Assert::IsTrue(nativeEarned, L"at least the detailed 10-bit frames let the probe see its injection");
			Assert::IsTrue(ev.Summary(1).nativeLlr > 0.0);
		}

		TEST_METHOD(FlatFramesAbstainAndTrueChainsEarnTheirEvidence)
		{
			using namespace ChainSynth;
			DescaleVerifier verifier;
			// Flat: a constant picture with a trace of noise, built directly as lines.
			LineSet flat;
			flat.axis = 1;
			flat.axisLen = 1080;
			flat.origin = 48;
			flat.Resize(32, 984);
			ChainSynth::Lcg g(3u);
			for (int j = 0; j < 32; ++j)
				for (int i = 0; i < 984; ++i)
					flat.Line(j)[i] = std::floor(500.0 + 0.3 * g.Normal() + 0.5);
			const AxisRun run = Analyse(flat, std::vector<int>(1, 540), verifier);
			ProbeResult pr;
			Assert::IsTrue(PowerProbe::Run(verifier, flat, 1.0 / std::sqrt(12.0), 1.0, ProbeSettings(), pr));
			Assert::IsFalse(pr.seen);
			Assert::IsTrue((pr.reason & kReasonFlat) != 0 && (pr.reason & kReasonNoPower) != 0);
			ChainEvidence ev;
			AxisObservation o;
			o.verify = &run.vr;
			o.axisLen = 1080;
			o.floorCodes = 1.0 / std::sqrt(12.0);
			o.probeRan = pr.ran;
			o.probeSeen = pr.seen;
			o.probeReason = pr.reason;
			o.shotId = 1;
			EvidenceUpdate u;
			Assert::IsTrue(ev.Submit(1, o, u));
			Assert::IsFalse(u.informative, L"a flat frame abstains");
			Assert::IsFalse(ev.Summary(1).hasBest);
			// A real 10-bit chain: the evidence crosses c1 over several shots.
			const Axes& a = FullChain(540, 960, kLanczos3, 101u + 2, 10);
			const AxisRun cr = Analyse(a.v, std::vector<int>(), verifier);
			ChainEvidence ev2;
			for (uint32_t shot = 1; shot <= 4; ++shot)
			{
				AxisObservation oc;
				oc.verify = &cr.vr;
				oc.axisLen = 1080;
				oc.floorCodes = 1.0 / std::sqrt(12.0);
				oc.shotId = shot;
				for (int e = 0; e < 3; ++e)
					ev2.Submit(1, oc, u);
			}
			const AxisSummary s = ev2.Summary(1);
			Assert::IsTrue(s.hasBest && s.n == 540 && s.aboveC1, L"a decisive 10-bit chain latches its size evidence");
		}
	};

	TEST_CLASS(ChainProbeTests)
	{
	public:
		TEST_METHOD(ProbeSeesItsInjectionOnTexturedPicturesAndNamesWhyNotOtherwise)
		{
			using namespace ChainSynth;
			DescaleVerifier verifier;
			const Axes& strong10 = Native(10.0, 1001u, 10);
			ProbeResult pr;
			Assert::IsTrue(PowerProbe::Run(verifier, strong10.v, 1.0 / std::sqrt(12.0), 1.0, ProbeSettings(), pr));
			Assert::IsTrue(pr.ran && pr.seen && pr.stat < -0.15 && pr.reason == kReasonNone, L"textured 10-bit: seen");
			Assert::IsTrue(PowerProbe::Run(verifier, strong10.h, 1.0 / std::sqrt(12.0), 1.0, ProbeSettings(), pr));
			Assert::IsTrue(pr.seen, L"textured 10-bit, other axis: seen");
			const Axes& strong8 = Native(14.0, 1002u, 8);
			Assert::IsTrue(PowerProbe::Run(verifier, strong8.v, 4.0 / std::sqrt(12.0), 4.0, ProbeSettings(), pr));
			Assert::IsTrue(pr.seen, L"detailed 8-bit: seen");
			// Soft: structure, but nothing above the floor.
			LineSet soft;
			soft.axis = 1;
			soft.axisLen = 1080;
			soft.origin = 48;
			soft.Resize(32, 984);
			for (int j = 0; j < 32; ++j)
				for (int i = 0; i < 984; ++i)
					soft.Line(j)[i] = std::floor(500.0 + 100.0 * std::sin((i + 48) / 37.0) * std::cos((j * 31 + 17) / 53.0) + 0.5);
			Assert::IsTrue(PowerProbe::Run(verifier, soft, 1.0 / std::sqrt(12.0), 1.0, ProbeSettings(), pr));
			Assert::IsFalse(pr.seen);
			Assert::IsTrue((pr.reason & kReasonSoft) != 0 && (pr.reason & kReasonNoPower) != 0, L"smooth picture: soft");
			// Dark: the same smooth structure at a low level.
			LineSet dark = soft;
			for (size_t i = 0; i < dark.data.size(); ++i)
				dark.data[i] -= 440.0;
			Assert::IsTrue(PowerProbe::Run(verifier, dark, 1.0 / std::sqrt(12.0), 1.0, ProbeSettings(), pr));
			Assert::IsFalse(pr.seen);
			Assert::IsTrue((pr.reason & kReasonDark) != 0);
			// Too short for the probe: reported, never "native".
			LineSet shortLines;
			shortLines.axis = 1;
			shortLines.axisLen = 1080;
			shortLines.origin = 48;
			shortLines.Resize(8, 110);
			Assert::IsFalse(PowerProbe::Run(verifier, shortLines, 0.29, 1.0, ProbeSettings(), pr));
			Assert::IsTrue((pr.reason & kReasonNoPower) != 0 && !pr.seen);
		}

		TEST_METHOD(ProbeIsDeterministic)
		{
			using namespace ChainSynth;
			const Axes& a = Native(10.0, 1001u, 10);
			DescaleVerifier v1;
			DescaleVerifier v2;
			ProbeResult p1, p2, p3;
			Assert::IsTrue(PowerProbe::Run(v1, a.v, 0.29, 1.0, ProbeSettings(), p1), L"first cold probe must succeed");
			Assert::IsTrue(PowerProbe::Run(v2, a.v, 0.29, 1.0, ProbeSettings(), p2), L"second cold probe must succeed");
			Assert::IsTrue(PowerProbe::Run(v1, a.v, 0.29, 1.0, ProbeSettings(), p3), L"warm cache probe must succeed");
			Assert::IsTrue(p1.ran && p2.ran && p3.ran, L"all three probes must have run");
			Assert::IsTrue(std::memcmp(&p1.stat, &p2.stat, sizeof(double)) == 0 && p1.gatedLines == p2.gatedLines && p1.seen == p2.seen,
				L"cold vs cold probes must match identically");
			Assert::IsTrue(std::memcmp(&p1.stat, &p3.stat, sizeof(double)) == 0 && p1.gatedLines == p3.gatedLines && p1.seen == p3.seen,
				L"cold vs warm cache probes must match identically");
		}
	};

	namespace ChainSynth
	{
		inline double NowMs(void*)
		{
			using Clock = std::chrono::steady_clock;
			return std::chrono::duration<double, std::milli>(Clock::now().time_since_epoch()).count();
		}
	}

	TEST_CLASS(ChainTimingTests)
	{
	public:
		// IN-19: opt-in Bench-only UHD evaluation cost measurement (1 and 3 candidates per axis, cold and warm).
		BEGIN_TEST_METHOD_ATTRIBUTE(LogsTheCostOfOneEvaluationAtUltraHd)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LogsTheCostOfOneEvaluationAtUltraHd)
		{
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Bench,
				"LogsTheCostOfOneEvaluationAtUltraHd",
				HardwarePrerequisites::BenchOptedIn(),
				"set VP_TEST_BENCH=1 to run the UHD chain evaluation benchmark"))
				return;
			using namespace ChainSynth;
			using Clock = std::chrono::steady_clock;
			Image latent = Scene(1080, 1920, kHf, 1101u, kGrain, 5);
			Image up = ResizeAxis(ResizeAxis(latent, 0, 2160, kLanczos3), 1, 3840, kLanczos3);
			Quantize(up, 10);
			Axes ax = MakeAxes(up, MakeRect(0, 0, 3840, 2160), 1);
			Assert::IsTrue(ax.ok);
			auto ms = [](Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
			const int counts[2] = { 1, 3 };
			for (int ci = 0; ci < 2; ++ci)
			{
				VerifierSettings vsettings;
				vsettings.nowMs = &NowMs;   // the cost the result reports, for the CPU-share governor
				DescaleVerifier verifier(vsettings);
				DescaleVerifier probeVerifier(vsettings);   // the probe has its own cache
				PolyphaseProposer prop[2];
				ChainEvidence ev;
				std::ostringstream m;
				m << counts[ci] << " candidate(s) per axis:";
				for (int pass = 0; pass < 2; ++pass)
				{
					double total = 0.0;
					m << (pass == 0 ? " [cold" : " [warm");
					for (int axis = 0; axis < 2; ++axis)
					{
						const LineSet& ls = axis == 0 ? ax.h : ax.v;
						const Clock::time_point t0 = Clock::now();
						prop[axis].AddEvaluation(ls);
						const Clock::time_point t1 = Clock::now();
						std::vector<int> cand;
						cand.push_back(ls.axisLen / 2);
						if (counts[ci] == 3)
						{
							cand.push_back(ls.axisLen * 2 / 3);
							cand.push_back(ls.axisLen * 3 / 4);
						}
						VerifyOptions opt;
						opt.forceExactN = ls.axisLen / 2;
						VerifyResult vr;
						Assert::IsTrue(verifier.Evaluate(ls, cand.data(), static_cast<int>(cand.size()), opt, vr), L"Evaluate must succeed");
						Assert::IsTrue(vr.solves > 0, L"Evaluate must perform at least one solve");
						if (pass == 1)
							Assert::AreEqual(0, vr.operatorBuilds, L"warm pass must reuse cached operators");
						const Clock::time_point t2 = Clock::now();
						ProbeResult pr;
						Assert::IsTrue(PowerProbe::Run(probeVerifier, ls, 0.29, 1.0, ProbeSettings(), pr), L"PowerProbe::Run must succeed");
						const Clock::time_point t3 = Clock::now();
						AxisObservation o;
						o.verify = &vr;
						o.axisLen = ls.axisLen;
						o.floorCodes = 0.29;
						o.probeRan = pr.ran;
						o.probeSeen = pr.seen;
						o.shotId = 1;
						EvidenceUpdate u;
						Assert::IsTrue(ev.Submit(axis, o, u), L"ChainEvidence::Submit must succeed");
						const Clock::time_point t4 = Clock::now();
						m << " axis" << axis << "(proposer " << ms(t0, t1) << ", verifier " << ms(t1, t2) << " [reported " << vr.costMs
							<< (vr.cold ? " cold, " : " warm, ") << vr.solves << " solves, " << vr.operatorBuilds << " builds], probe " << ms(t2, t3)
							<< " [reported " << pr.costMs << (pr.cold ? " cold" : " warm") << "], evidence " << ms(t3, t4) << ")";
						total += ms(t0, t4);
					}
					m << " total " << total << " ms]";
				}
				m << " cached operators " << verifier.CachedOperators();
				Logger::WriteMessage(m.str().c_str());
			}
		}

		// IN-19 / SID-OPT: opt-in Bench-only 20-evaluation UHD multi-candidate cost measurement.
		BEGIN_TEST_METHOD_ATTRIBUTE(LogsMedianAndP95OfTwentyMultiCandidateEvaluationsAtUltraHd)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LogsMedianAndP95OfTwentyMultiCandidateEvaluationsAtUltraHd)
		{
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Bench,
				"LogsMedianAndP95OfTwentyMultiCandidateEvaluationsAtUltraHd",
				HardwarePrerequisites::BenchOptedIn(),
				"set VP_TEST_BENCH=1 to run the 20-eval UHD chain benchmark"))
				return;
			using namespace ChainSynth;
			using Clock = std::chrono::steady_clock;
			Image latent = Scene(1080, 1920, kHf, 1101u, kGrain, 5);
			Image up = ResizeAxis(ResizeAxis(latent, 0, 2160, kLanczos3), 1, 3840, kLanczos3);
			Quantize(up, 10);
			Axes ax = MakeAxes(up, MakeRect(0, 0, 3840, 2160), 1);
			Assert::IsTrue(ax.ok);
			const int evals = 20;
			auto pick = [](std::vector<double> v, double q) {
				std::sort(v.begin(), v.end());
				const size_t i = static_cast<size_t>(std::ceil(q * static_cast<double>(v.size()))) - 1u;
				return v[i < v.size() ? i : v.size() - 1];
			};
			for (int pass = 0; pass < 2; ++pass)
			{
				VerifierSettings vsettings;
				vsettings.nowMs = &NowMs;
				std::unique_ptr<DescaleVerifier> verifier(new DescaleVerifier(vsettings));
				std::unique_ptr<DescaleVerifier> probe(new DescaleVerifier(vsettings));
				std::vector<double> wall;
				std::vector<double> reported;
				int builds = 0;
				int solves = 0;
				int reused = 0;
				for (int e = 0; e < evals; ++e)
				{
					if (pass == 0)
					{
						verifier.reset(new DescaleVerifier(vsettings));
						probe.reset(new DescaleVerifier(vsettings));
					}
					double rep = 0.0;
					builds = 0;
					solves = 0;
					reused = 0;
					const Clock::time_point t0 = Clock::now();
					for (int axis = 0; axis < 2; ++axis)
					{
						const LineSet& ls = axis == 0 ? ax.h : ax.v;
						const int N = ls.axisLen;
						const int cand[8] = { N / 2, N * 2 / 3, N * 3 / 4, N * 5 / 12, N / 3, N / 4, N * 3 / 8, N * 7 / 12 };
						VerifyOptions opt;
						opt.forceExactN = N / 2;
						VerifyResult vr;
						Assert::IsTrue(verifier->Evaluate(ls, cand, 8, opt, vr));
						ProbeResult pr;
						PowerProbe::Run(*probe, ls, 0.29, 1.0, ProbeSettings(), pr);
						rep += vr.costMs + pr.costMs;
						builds += vr.operatorBuilds;
						solves += vr.solves;
						reused += vr.solvesReused;
					}
					wall.push_back(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
					reported.push_back(rep);
				}
				std::ostringstream m;
				m << "8 candidates per axis, UHD, " << evals << " evaluations, " << (pass == 0 ? "COLD" : "WARM") << ": wall median " << pick(wall, 0.5)
					<< " ms p95 " << pick(wall, 0.95) << " ms; governor timer median " << pick(reported, 0.5) << " ms p95 " << pick(reported, 0.95)
					<< " ms; last evaluation: " << builds << " builds, " << solves << " solves executed, " << reused << " reused; cached operators "
					<< verifier->CachedOperators() << ", cached MB " << static_cast<double>(verifier->CachedBytes()) / 1048576.0;
				Logger::WriteMessage(m.str().c_str());
			}
		}
	};

	// ---- S1 (SID train r2, round 1): how long N2 can keep a source that became native on the old reading, measured end to end ------------
	// The real monitor (consensus On, N2) and the real chain estimator (injected manual clock, synchronous) driven like the live loop:
	// every 0.5 s a monitor frame of textured native-looking tiles; the estimator evaluates when ITS OWN due predicate (Wants) says so, on
	// the lines of a confident 2x upscale, then (the switch) on the lines of a genuinely native picture. The monitor holds the native-looking
	// frames while the record reads the upscale confidently and tells the estimator (NoteNativeHeld), so the estimator runs at its acquiring
	// cadence; the chain evidence window follows the measured interval (N3). The bound derived from those two:
	//   W = windowMargin x (c1 / windowYieldNats) x acquiring interval          (15.9 s with the shipped settings; 31.9 s with the former margin 3.0)
	//   revert <= (one evaluation interval before the first native evaluation) + W + (one evaluation to read the expiry) + (one frame)
	// i.e. W + 2 x acquiring interval + one frame interval. Nothing here is a frame count.
	TEST_CLASS(ChainRevertBoundTests)
	{
	public:
		typedef SourceResolutionMonitor::Monitor Mon;

		static void MonitorFrame(Mon& m, double seconds, uint64_t seq)
		{
			const int T = 128, tiles = 8;
			std::vector<float> data(static_cast<size_t>(T) * T * tiles);
			uint32_t x = 12345u + static_cast<uint32_t>(seq);
			for (size_t i = 0; i < data.size(); ++i)
			{
				x = x * 1664525u + 1013904223u;
				data[i] = static_cast<float>(0.3 + 0.4 * (static_cast<double>(x >> 8) / 16777216.0));
			}
			const std::vector<float> none;
			m.AnalyseTilesForTest(data, tiles, seconds, 3840, 2160, none, none, tiles, T, 64.0 / 1023.0, seq);
		}

		static bool SubmitEvaluation(SourceIdentity::Chain::ChainEstimator& est, const ChainSynth::Image& img, uint64_t seq, double seconds, bool cut)
		{
			using namespace SourceIdentity::Chain;
			const LinePlan plan = LineSampler::Plan(ChainSynth::MakeRect(0, 0, img.w, img.h), seq);
			LineSnapshot snap;
			if (!CaptureLines<double>(plan, img.v.data(), img.w, 1.0, snap))
				return false;
			snap.seq = seq;
			snap.timeUs = static_cast<int64_t>(std::llround(seconds * 1e6));
			if (cut)
			{
				snap.flags = kEvCut;
				snap.cuts = 1;
				snap.eventTimeUs = snap.timeUs;
			}
			return est.SubmitLines(snap);
		}

		static void MonitorBlackFrame(Mon& m, double seconds, uint64_t seq)
		{
			const int T = 128, tiles = 8;
			const std::vector<float> data(static_cast<size_t>(T) * T * tiles, static_cast<float>(64.0 / 1023.0));   // flat at black: not informative
			const std::vector<float> none;
			m.AnalyseTilesForTest(data, tiles, seconds, 3840, 2160, none, none, tiles, T, 64.0 / 1023.0, seq);
		}

		struct RevertRun
		{
			double tAdopt = -1.0, tChainFlip = -1.0, tRevert = -1.0;
			double tLetGo = -1.0;            // the first moment after the adoption that the consensus reads native, whatever the source is
			int evaluations = 0, nativeEvaluations = 0;
			double lastIntervalBeforeSwitch = 0.0;
			unsigned long long held = 0;
			std::vector<double> intervals;   // est.IntervalSec() after every monitor frame (the estimator's planned cadence, frame by frame)
			// Revert window scenarios:
			bool chainConfidentBeforeSwitch = false;   // the record read the upscale confidently on the last frame before the source became native
			int blackEvaluations = 0;                  // evaluations that ran on the black picture
			int chainAfterBlack = -1;                  // the record on the first evaluation after the black picture: 1 confident, 0 not, -1 never
			unsigned long long clears = 0;             // EstimatorCounters::windowClears
			unsigned long long discontinuities = 0;    // EstimatorCounters::discontinuities
			// SID r2 (safety rules on): the latch counters at the end, and whether a latch was held inside the menu after the hold bound.
			SourceIdentity::Chain::LatchCounters latch;
			bool latchedInMenu = false;
			bool latchedBeforeMenu = false;
		};

		static double SwitchSeconds() { return 60.0; }
		static double FrameInterval() { return 0.5; }

		// What happens when: the source is the 2x upscale until `switchAt`, then genuinely native; the monitor sees native-looking frames throughout.
		struct Scenario
		{
			Mon::SourceIdMode mode = Mon::SourceIdMode::On;
			double switchAt = 60.0;         // the source is genuinely native from here (< 0: never)
			double endAt = 140.0;
			double menuStart = -1.0, menuEnd = -1.0;   // a mixed (menu / overlay) episode as the monitor reads it: [menuStart, menuEnd)
			double flickerStart = -1.0, flickerEnd = -1.0;   // a flickering menu: mixed on every second monitor frame in [flickerStart, flickerEnd)
			double cutAt = -1.0;            // the monitor reports a cut on the first frame at or after this time
			double blackAt = -1.0;          // one second of black (picture lines and monitor frames) from here
			double formatChangeAt = -1.0;   // Monitor::Discontinuity("source format change") before the frame at or after this time
			int confidentAxisLines = 0;     // EstimatorSettings::confidentAxisExactLines (0 = the shipped, off)
			bool safetyRules = false;       // EstimatorSettings::safetyRules (SID r2, default off)
		};

		static RevertRun Drive(Mon::SourceIdMode mode)
		{
			Scenario sc;
			sc.mode = mode;
			return Drive(sc);
		}

		// The loop above, in `sc.mode` (On: the monitor holds; Shadow: it holds nothing and decides like Off, but computes the would-be).
		static RevertRun Drive(const Scenario& sc)
		{
			using namespace ChainSynth;
			namespace C = SourceIdentity::Chain;
			// The two sources: the loop-night 540 -> 1080 bilinear upscale at 8 bits (reaches c1 in the unit tests), and a native 8-bit picture.
			const Image up = ChainScene(540, 960, kFrameH, kFrameW, kBilinear, 1201u, 8, 0.0, 10.0);
			Image nat = Scene(kFrameH, kFrameW, 10.0, 906u, 0.5 + 0.15 * 10.0);
			Quantize(nat, 8);
			Image blk;                                   // black: flat at the black code, no detail
			blk.h = kFrameH;
			blk.w = kFrameW;
			blk.v.assign(static_cast<size_t>(kFrameH) * static_cast<size_t>(kFrameW), 64.0);

			Tests::ChainFx::ManualClock clk;
			C::EstimatorSettings es;
			es.confidentAxisExactLines = sc.confidentAxisLines;
			es.safetyRules = sc.safetyRules;
			std::unique_ptr<C::ChainEstimator> owner(new C::ChainEstimator(es, clk.Fn()));
			C::ChainEstimator& est = *owner;
			Mon m;
			m.SetChainEstimatorForTest(std::move(owner));
			m.SetSourceIdMode(sc.mode);
			m.SetChainEnabled(true);
			est.SetSynchronous(true);
			Assert::IsTrue(est.Running(), L"fixture: the estimator runs");

			RevertRun r;
			const double t0 = 10.0, tEnd = sc.endAt, dt = FrameInterval();
			uint64_t seq = 2;
			bool formatDone = false, cutDone = false;
			for (int i = 0; t0 + dt * i <= tEnd; ++i, ++seq)
			{
				const double t = t0 + dt * i;
				const bool native = sc.switchAt >= 0.0 && t >= sc.switchAt;
				const bool black = sc.blackAt >= 0.0 && t >= sc.blackAt && t < sc.blackAt + 1.0;
				bool postBlackEvaluation = false;
				clk.Set(t * 1000.0);                     // the wall clock of the estimator follows the source clock (1x playback)
				if (sc.formatChangeAt >= 0.0 && !formatDone && t >= sc.formatChangeAt)
				{
					m.Discontinuity("source format change");   // as Frame() does when the format signature changes
					formatDone = true;
				}
				if (est.Wants())
				{
					const Image& lines = black ? blk : (native ? nat : up);
					// SID-E2 fixture: cut every 6th evaluation (~6 s shots at 1 s cadence) so the E2 3 s minimum shot dwell accepts evidence.
					Assert::IsTrue(SubmitEvaluation(est, lines, seq, t, r.evaluations % 6 == 0), L"fixture: the lines were captured");
					++r.evaluations;
					if (native) ++r.nativeEvaluations;
					if (black) ++r.blackEvaluations;
					else if (r.blackEvaluations > 0 && r.chainAfterBlack < 0) postBlackEvaluation = true;
				}
				bool mixedNow = sc.menuStart >= 0.0 && t >= sc.menuStart && t < sc.menuEnd;
				if (sc.flickerStart >= 0.0 && t >= sc.flickerStart && t < sc.flickerEnd)
					mixedNow = (i % 2 == 0);
				m.SetMixedForTest(mixedNow);
				if (sc.cutAt >= 0.0 && !cutDone && t >= sc.cutAt)
				{
					m.ForceCutForTest();
					cutDone = true;
				}
				if (black) MonitorBlackFrame(m, t, seq);
				else MonitorFrame(m, t, seq);
				SourceIdentity::Geometry::Record rec;
				bool chainConfident = false;
				if (est.Held().ReadLatest(0, rec))
				{
					const SourceIdentity::Geometry::ConfidentGeometry g = SourceIdentity::Geometry::ConfidentOf(rec, SourceIdentity::Geometry::Delivered());
					chainConfident = (g.axis[0].confident && g.axis[0].ratio < 0.99) || (g.axis[1].confident && g.axis[1].ratio < 0.99);
				}
				SourceIdentity::Record p14;
				const bool have = m.SourceIdRecord(p14);   // On: the consensus; Shadow: the would-be
				const bool consensusUp = have && p14.ratioH < 0.99f && p14.ratioV < 0.99f;
				const bool consensusNative = have && p14.ratioH >= 0.99f && p14.ratioV >= 0.99f;
				r.intervals.push_back(est.IntervalSec());
				if (!native && consensusUp && r.tAdopt < 0.0) r.tAdopt = t;
				if (!native) r.lastIntervalBeforeSwitch = est.IntervalSec();
				if (!native) r.chainConfidentBeforeSwitch = chainConfident;
				if (postBlackEvaluation) r.chainAfterBlack = chainConfident ? 1 : 0;
				if (native && !chainConfident && r.tChainFlip < 0.0) r.tChainFlip = t;
				if (native && consensusNative && r.tRevert < 0.0) r.tRevert = t;
				if (r.tAdopt >= 0.0 && t > r.tAdopt && consensusNative && r.tLetGo < 0.0) r.tLetGo = t;
				if (sc.safetyRules && sc.menuStart >= 0.0)
				{
					// The hold bound inside the menu: the episode counts after one acquiring interval, the event reaches the next evaluation
					// (at most one latched interval), plus two frames.
					const C::GovernorSettings gs;
					const bool latchedNow = est.StatusInput().latchNx > 0;
					if (t < sc.menuStart && latchedNow) r.latchedBeforeMenu = true;
					if (t >= sc.menuStart + gs.acquiringIntervalSec + gs.latchedIntervalSec + 2.0 * dt && t < sc.menuEnd && latchedNow) r.latchedInMenu = true;
				}
			}
			r.held = m.NativeFramesHeldByChain();
			r.latch = est.GetCounters().latch;
			r.clears = est.GetCounters().windowClears;
			r.discontinuities = est.GetCounters().discontinuities;
			return r;
		}

		// The bound of the clear triggers (menu end, the first cut after a menu, a format change): the trigger is seen by the monitor on the
		// frame it happens; the estimator consumes the event at its next evaluation (at most one acquiring interval later; the loop evaluates
		// BEFORE it analyses the frame, so up to one more frame interval), that evaluation re-makes the reading from fresh evidence (UNSURE), and
		// the monitor reads it on its next analysed frame (one more frame interval). A due slot just missed costs one more interval:
		//   clear bound = 2 x acquiring interval + 2 x frame interval        (3.0 s with the shipped settings)
		static double ClearBoundSeconds(double& acq, double& frame)
		{
			namespace C = SourceIdentity::Chain;
			acq = C::EstimatorSettings().governor.acquiringIntervalSec;
			frame = FrameInterval();
			return 2.0 * acq + 2.0 * frame;
		}

		static double BoundSeconds(double& window, double& acq)
		{
			namespace C = SourceIdentity::Chain;
			acq = C::EstimatorSettings().governor.acquiringIntervalSec;
			const C::EvidenceSettings es;
			const double c1 = C::ComputeThresholds(es).c1;
			window = (std::min)((std::max)(es.windowMargin * (c1 / es.windowYieldNats) * acq, es.windowMinSec), es.windowMaxSec);
			return window + 2.0 * acq + 0.5;
		}

		TEST_METHOD(AConfidentUpscaleThatBecomesGenuineNativeRevertsWithinTheWindowAtTheAcquiringCadence)
		{
			const RevertRun r = Drive(Mon::SourceIdMode::On);
			double window = 0.0, acq = 0.0;
			const double bound = BoundSeconds(window, acq);
			char line[400];
			snprintf(line, sizeof(line), "N2 revert (On): adopted at %.1f s, source switched to native at %.1f s, the chain reading flipped at %.1f s (+%.1f s), "
				"the consensus reverted at %.1f s (+%.1f s after the switch); bound = window %.1f s + 2 x %.1f s + 0.5 s = %.1f s; "
				"evaluations %d (%d on native), cadence before the switch %.2f s, frames held %llu",
				r.tAdopt, SwitchSeconds(), r.tChainFlip, r.tChainFlip - SwitchSeconds(), r.tRevert, r.tRevert - SwitchSeconds(), window, acq, bound, r.evaluations,
				r.nativeEvaluations, r.lastIntervalBeforeSwitch, r.held);
			Logger::WriteMessage(line);

			Assert::IsTrue(r.tAdopt > 0.0 && r.tAdopt < SwitchSeconds() - 3.0, L"fixture: the consensus adopted the confident upscale well before the switch");
			Assert::IsTrue(r.held > 0, L"N2 held the native-looking frames while the chain read the upscale");
			Assert::AreEqual(acq, r.lastIntervalBeforeSwitch, 1e-9, L"while holding, the estimator runs at its acquiring cadence (not the confident one)");
			Assert::IsTrue(r.tRevert >= 0.0, L"the consensus reverted after the source became native");
			Assert::IsTrue(r.tRevert > SwitchSeconds(), L"and not before (the old reading was held until then)");
			Assert::IsTrue(r.tRevert - SwitchSeconds() <= bound, L"within the window at the acquiring cadence (plus the evaluation and frame granularity)");
			Assert::IsTrue(r.tChainFlip >= 0.0 && r.tChainFlip <= r.tRevert, L"the revert follows the chain's own reading");
		}

		// MF1 (round 2): Shadow holds nothing and decides like Off, but its would-be must be what On decides: the estimator reaches the same
		// acquiring cadence on the same frames (the notes are sent for the frames On WOULD hold), so the chain flips and the would-be reverts
		// at the same moments, not at the confident cadence's ~5x longer window.
		TEST_METHOD(ShadowReachesTheSameCadenceOnTheSameFramesAndTheSameRevertAsOn)
		{
			const RevertRun on = Drive(Mon::SourceIdMode::On);
			const RevertRun shadow = Drive(Mon::SourceIdMode::Shadow);
			char line[400];
			snprintf(line, sizeof(line), "N2 shadow vs on: chain flip %.1f s / %.1f s, would-be revert %.1f s / %.1f s, evaluations %d / %d, cadence before the switch %.2f s / %.2f s, frames held %llu / %llu",
				shadow.tChainFlip, on.tChainFlip, shadow.tRevert, on.tRevert, shadow.evaluations, on.evaluations, shadow.lastIntervalBeforeSwitch,
				on.lastIntervalBeforeSwitch, shadow.held, on.held);
			Logger::WriteMessage(line);
			Assert::IsTrue(shadow.held == 0, L"Shadow holds nothing: the trackers decide as in Off");
			Assert::IsTrue(on.held > 0, L"fixture: On held frames");
			Assert::IsTrue(shadow.intervals.size() == on.intervals.size(), L"fixture: the same frames");
			bool same = true;
			for (size_t i = 0; i < on.intervals.size(); ++i)
				if (shadow.intervals[i] != on.intervals[i]) { same = false; break; }
			Assert::IsTrue(same, L"the estimator's planned cadence is the same frame by frame in both modes");
			Assert::AreEqual(on.evaluations, shadow.evaluations);
			Assert::AreEqual(on.tChainFlip, shadow.tChainFlip, 1e-9, L"the chain flips at the same moment");
			Assert::AreEqual(on.tRevert, shadow.tRevert, 1e-9, L"and the would-be reverts when On's consensus does");
		}
		// ---- Revert window (owner-approved): the triggers that clear the evidence window, measured end to end ---------------------------------
		// Same loop and fixtures; a genuine switch to native at the moment of the trigger. The window is cleared by the trigger, the estimator
		// reads UNSURE on its next evaluation, the monitor stops holding the native-looking frames and the consensus lets go within the clear bound
		// (printed): a few seconds, against the W case of the plain switch (AConfidentUpscale...). The tests print the measured times.
		static void PrintClear(const char* what, const Scenario& sc, const RevertRun& r, double bound)
		{
			char line[500];
			snprintf(line, sizeof(line), "%s: switched to native at %.1f s; adopted at %.1f s; chain reading flipped at %.1f s (+%.1f s); consensus let go at %.1f s (+%.1f s); "
				"bound 2 x %.1f s + 2 x %.1f s = %.1f s; clears %llu, discontinuities %llu, chain confident just before: %s",
				what, sc.switchAt, r.tAdopt, r.tChainFlip, r.tChainFlip - sc.switchAt, r.tRevert, r.tRevert - sc.switchAt,
				SourceIdentity::Chain::EstimatorSettings().governor.acquiringIntervalSec, FrameInterval(), bound, r.clears, r.discontinuities,
				r.chainConfidentBeforeSwitch ? "yes" : "no");
			Logger::WriteMessage(line);
		}

		TEST_METHOD(AGenuineSwitchToNativeRightAfterAMenuEndLetsGoWithinAFewSeconds)
		{
			Scenario sc;
			sc.menuStart = 45.0;
			sc.menuEnd = 55.0;
			sc.switchAt = 55.0;           // the menu closes onto a native picture
			sc.endAt = 80.0;
			const RevertRun r = Drive(sc);
			double acq = 0.0, frame = 0.0;
			const double bound = ClearBoundSeconds(acq, frame);
			PrintClear("menu end", sc, r, bound);
			Assert::IsTrue(r.tAdopt > 0.0 && r.tAdopt < sc.menuStart, L"fixture: the consensus adopted the upscale before the menu");
			Assert::IsTrue(r.chainConfidentBeforeSwitch, L"fixture: the chain read the upscale confidently up to the end of the menu");
			Assert::IsTrue(r.clears >= 1, L"the end of the mixed episode cleared the evidence window");
			Assert::IsTrue(r.tChainFlip >= sc.switchAt && r.tChainFlip - sc.switchAt <= bound, L"the chain stopped reading the upscale within the clear bound");
			Assert::IsTrue(r.tRevert >= sc.switchAt, L"the old reading was held until the source changed");
			Assert::IsTrue(r.tRevert - sc.switchAt <= bound, L"the consensus let go within the clear bound, not after the window");
		}

		// SID-OPT step 3 lever (EstimatorSettings::confidentAxisExactLines, Narrowing::kConfidentAxisExactLines): OFF by default. The line
		// selection is one pure function (ExactLinesFor): latched = latchedExactLines on both axes; the lever only for a confident axis whose
		// other axis is not; both confident WITHOUT latched mode (N2: natives held out) and every other case = all lines (0).
		TEST_METHOD(TheConfidentAxisLinesLeverIsOffByDefaultAndSelectsLinesPerAxis)
		{
			namespace C = SourceIdentity::Chain;
			C::EstimatorSettings off;
			Assert::AreEqual(0, off.confidentAxisExactLines, L"shipped: off");
			Assert::AreEqual(16, off.latchedExactLines);
			C::EstimatorSettings on;
			on.confidentAxisExactLines = 16;
			for (int thisC = 0; thisC < 2; ++thisC)
				for (int otherC = 0; otherC < 2; ++otherC)
				{
					Assert::AreEqual(off.latchedExactLines, C::ExactLinesFor(off, true, thisC != 0, otherC != 0), L"latched mode wins, lever off");
					Assert::AreEqual(on.latchedExactLines, C::ExactLinesFor(on, true, thisC != 0, otherC != 0), L"latched mode wins, lever on");
					Assert::AreEqual(0, C::ExactLinesFor(off, false, thisC != 0, otherC != 0), L"lever off: all lines in every other state");
					const int expectOn = (thisC != 0 && otherC == 0) ? 16 : 0;
					Assert::AreEqual(expectOn, C::ExactLinesFor(on, false, thisC != 0, otherC != 0), L"lever on: only a confident axis beside an unsettled one");
				}
			Assert::AreEqual(0, C::ExactLinesFor(on, false, true, true), L"both confident but not latched (N2 hold): all lines re-test");
		}

		// With the lever ON the N2 hold and the N3 window must behave as without it: the same end-to-end scenarios and the same asserts as the
		// two tests above (this fixture is a 2x upscale on both axes, so the lever can only act while one axis is confident before the other).
		TEST_METHOD(WithTheConfidentAxisLinesLeverOnN2StillHoldsAndTheRevertStaysInsideTheWindowBound)
		{
			Scenario sc;
			sc.confidentAxisLines = 16;
			const RevertRun r = Drive(sc);
			double window = 0.0, acq = 0.0;
			const double bound = BoundSeconds(window, acq);
			char line[300];
			snprintf(line, sizeof(line), "N2 revert, lever on: adopted at %.1f s, chain flip +%.1f s, consensus reverted +%.1f s (bound %.1f s), frames held %llu",
				r.tAdopt, r.tChainFlip - SwitchSeconds(), r.tRevert - SwitchSeconds(), bound, r.held);
			Logger::WriteMessage(line);
			Assert::IsTrue(r.tAdopt > 0.0 && r.tAdopt < SwitchSeconds() - 3.0, L"fixture: adopted well before the switch");
			Assert::IsTrue(r.held > 0, L"N2 still holds the native-looking frames while the chain reads the upscale");
			Assert::AreEqual(acq, r.lastIntervalBeforeSwitch, 1e-9, L"and the estimator runs at the acquiring cadence while holding");
			Assert::IsTrue(r.tRevert > SwitchSeconds() && r.tRevert - SwitchSeconds() <= bound, L"N3: the revert comes inside the window bound");
			Assert::IsTrue(r.tChainFlip >= 0.0 && r.tChainFlip <= r.tRevert, L"the revert follows the chain's own reading");
		}

		TEST_METHOD(WithTheConfidentAxisLinesLeverOnAMenuEndOntoNativeStillLetsGoWithinTheClearBound)
		{
			Scenario sc;
			sc.confidentAxisLines = 16;
			sc.menuStart = 45.0;
			sc.menuEnd = 55.0;
			sc.switchAt = 55.0;
			sc.endAt = 80.0;
			const RevertRun r = Drive(sc);
			double acq = 0.0, frame = 0.0;
			const double bound = ClearBoundSeconds(acq, frame);
			PrintClear("menu end, lever on", sc, r, bound);
			Assert::IsTrue(r.tAdopt > 0.0 && r.tAdopt < sc.menuStart, L"fixture: adopted before the menu");
			Assert::IsTrue(r.clears >= 1, L"the end of the mixed episode still cleared the evidence window");
			Assert::IsTrue(r.tChainFlip >= sc.switchAt && r.tChainFlip - sc.switchAt <= bound, L"the chain stopped reading the upscale within the clear bound");
			Assert::IsTrue(r.tRevert >= sc.switchAt && r.tRevert - sc.switchAt <= bound, L"the consensus let go within the clear bound");
		}

		// Debounce (audit M2): a mixed episode counts only once it has lasted one acquiring interval of source time. The 10 s menu of the test
		// above is a genuine one (it lets go within the 3.0 s bound); these two are not.
		TEST_METHOD(AOneFrameMixedBlipMidSceneClearsNothingAndNativeLookingFramesStillAreHeld)
		{
			Scenario sc;
			sc.menuStart = 60.0;
			sc.menuEnd = 60.5;            // exactly one monitor frame reads mixed
			sc.switchAt = -1.0;           // the source stays the upscale
			sc.endAt = 90.0;
			const RevertRun r = Drive(sc);
			char line[300];
			snprintf(line, sizeof(line), "one-frame mixed blip mid-scene: adopted at %.1f s, consensus let go at %.1f s (-1 = never), native-looking frames held %llu, clears %llu",
				r.tAdopt, r.tLetGo, r.held, r.clears);
			Logger::WriteMessage(line);
			Assert::IsTrue(r.tAdopt > 0.0 && r.tAdopt < sc.menuStart, L"fixture: the consensus adopted the upscale before the blip");
			Assert::AreEqual<unsigned long long>(0ull, r.clears, L"a one-frame mixed blip clears nothing (and arms no cut)");
			Assert::IsTrue(r.held > 0, L"N2 held the native-looking frames");
			Assert::IsTrue(r.tLetGo < 0.0, L"N2 still holds: the lock is not let go");
		}

		TEST_METHOD(AFlickeringMenuClearsAtMostOnce)
		{
			Scenario sc;
			sc.flickerStart = 60.0;
			sc.flickerEnd = 66.0;         // mixed on / off on every frame for 6 s, then ordinary frames
			sc.switchAt = -1.0;
			sc.endAt = 90.0;
			const RevertRun r = Drive(sc);
			char line[300];
			snprintf(line, sizeof(line), "flickering menu (6 s): clears %llu (at most 1 expected), consensus let go at %.1f s (-1 = never)", r.clears, r.tLetGo);
			Logger::WriteMessage(line);
			Assert::IsTrue(r.tAdopt > 0.0 && r.tAdopt < sc.flickerStart, L"fixture: the consensus adopted the upscale before the flicker");
			Assert::IsTrue(r.clears <= 1ull, L"one flickering episode is one clear, not one per frame");
		}

		TEST_METHOD(AGenuineSwitchToNativeAtTheFirstCutAfterAMenuEpisodeLetsGoWithinAFewSeconds)
		{
			Scenario sc;
			sc.menuStart = 30.0;
			sc.menuEnd = 35.0;            // the menu closes onto the same upscale; the chain re-gathers its evidence
			sc.cutAt = 80.0;              // the first cut after the episode ...
			sc.switchAt = 80.0;           // ... is the switch to a native picture
			sc.endAt = 100.0;
			const RevertRun r = Drive(sc);
			double acq = 0.0, frame = 0.0;
			const double bound = ClearBoundSeconds(acq, frame);
			PrintClear("first cut after a menu episode", sc, r, bound);
			Assert::IsTrue(r.chainConfidentBeforeSwitch, L"fixture: the chain gathered its evidence again after the menu (it was confident at the cut)");
			Assert::IsTrue(r.clears >= 2, L"two clears: the end of the episode and the first cut after it");
			Assert::IsTrue(r.tChainFlip >= sc.switchAt && r.tChainFlip - sc.switchAt <= bound, L"the chain stopped reading the upscale within the clear bound");
			Assert::IsTrue(r.tRevert >= sc.switchAt && r.tRevert - sc.switchAt <= bound, L"the consensus let go within the clear bound, not after the window");
		}

		TEST_METHOD(AGenuineSwitchToNativeAtASourceFormatChangeLetsGoAtOnce)
		{
			Scenario sc;
			sc.formatChangeAt = 55.0;     // Monitor::Discontinuity("source format change"): the existing reset path
			sc.switchAt = 55.0;
			sc.endAt = 80.0;
			const RevertRun r = Drive(sc);
			double acq = 0.0, frame = 0.0;
			const double bound = ClearBoundSeconds(acq, frame);
			PrintClear("source format change", sc, r, bound);
			Assert::IsTrue(r.chainConfidentBeforeSwitch, L"fixture: the chain read the upscale confidently before the change");
			Assert::IsTrue(r.discontinuities >= 1, L"the format change reached the estimator as a discontinuity (the existing path)");
			Assert::IsTrue(r.clears == 0, L"it did not need the window clear: a reset clears everything");
			Assert::IsTrue(r.tChainFlip >= sc.switchAt && r.tChainFlip - sc.switchAt <= FrameInterval(), L"the chain reading was reset on the frame of the change");
			Assert::IsTrue(r.tRevert >= sc.switchAt && r.tRevert - sc.switchAt <= bound, L"the consensus let go within the clear bound");
		}

		TEST_METHOD(ABlackFrameDoesNotClearTheWindowSoTheUpscaleIsReadAgainAtOnce)
		{
			Scenario sc;
			sc.blackAt = 60.0;            // one second of black in the middle of the scene
			sc.switchAt = -1.0;           // the source stays the upscale
			sc.endAt = 80.0;
			const RevertRun r = Drive(sc);
			char line[300];
			snprintf(line, sizeof(line), "black frame: %d evaluation(s) on the black picture; the first evaluation after it read the upscale %s; clears %llu; consensus let go at %.1f s",
				r.blackEvaluations, r.chainAfterBlack == 1 ? "confidently AT ONCE (the window survived)" : "NOT confidently", r.clears, r.tLetGo);
			Logger::WriteMessage(line);
			Assert::IsTrue(r.tAdopt > 0.0 && r.tAdopt < sc.blackAt, L"fixture: the consensus adopted the upscale before the black frame");
			Assert::IsTrue(r.blackEvaluations >= 1, L"fixture: the estimator evaluated the black picture");
			Assert::AreEqual<unsigned long long>(0ull, r.clears, L"a black frame (a Blank event) never clears the window");
			Assert::AreEqual(1, r.chainAfterBlack, L"the window survived: the first evaluation after the black frame reads the upscale confidently again at once");
		}

		TEST_METHOD(ASwitchToNativeAfterABlackFrameTakesTheWindowCaseNotTheClearCase)
		{
			Scenario sc;
			sc.blackAt = 60.0;
			sc.switchAt = 61.0;           // native right after the black frame
			sc.endAt = 100.0;
			const RevertRun r = Drive(sc);
			double window = 0.0, acq = 0.0;
			const double bound = BoundSeconds(window, acq);
			char line[500];
			snprintf(line, sizeof(line), "black frame then native: switched at %.1f s; chain flipped at %.1f s (+%.1f s); consensus let go at %.1f s (+%.1f s); the W case: "
				"window %.1f s + 2 x %.1f s + 0.5 s = %.1f s; clears %llu",
				sc.switchAt, r.tChainFlip, r.tChainFlip - sc.switchAt, r.tRevert, r.tRevert - sc.switchAt, window, acq, bound, r.clears);
			Logger::WriteMessage(line);
			Assert::IsTrue(r.tAdopt > 0.0 && r.tAdopt < sc.blackAt, L"fixture: the consensus adopted the upscale before the black frame");
			Assert::AreEqual<unsigned long long>(0ull, r.clears, L"the black frame cleared nothing: the old evidence leaves by expiry and by the new contrary evidence");
			Assert::IsTrue(r.tRevert >= sc.switchAt, L"the old reading was held until the source changed");
			Assert::IsTrue(r.tRevert - sc.switchAt <= bound, L"within the window case bound, the same as a plain switch");
		}

		TEST_METHOD(NativeLookingFramesMidSceneNeverLetGoOfAConfidentUpscaleWithoutATrigger)
		{
			Scenario sc;
			sc.switchAt = -1.0;           // the source stays the upscale for the whole run; every monitor frame looks native (N2 holds them)
			sc.endAt = 100.0;
			const RevertRun r = Drive(sc);
			char line[300];
			snprintf(line, sizeof(line), "mid-scene native-looking frames, no trigger: adopted at %.1f s, consensus let go at %.1f s (-1 = never), native-looking frames held %llu, clears %llu",
				r.tAdopt, r.tLetGo, r.held, r.clears);
			Logger::WriteMessage(line);
			Assert::IsTrue(r.tAdopt > 0.0, L"fixture: the consensus adopted the upscale");
			Assert::IsTrue(r.held > 0, L"N2 held the native-looking frames");
			Assert::IsTrue(r.tLetGo < 0.0, L"a native-looking frame mid-scene never clears the lock while the chain reads the upscale (N2 unchanged)");
			Assert::AreEqual<unsigned long long>(0ull, r.clears, L"nothing cleared the window");
		}
	};
	// ---- Revert window: WHEN the monitor asks the estimator to clear the evidence window (WindowClearPolicy.h) ----------------------------
	// ---- SID r2 safety rules at the ESTIMATOR level (fix round: H1, M2, M3, M4, off identity) ---------------------------------------
	// The real estimator (manual or tick clock, synchronous) on the synthetic upscales above; the latch, the evidence and the status are
	// the production ones. The latch alone is tested in ChainSafetyRulesTests.cpp.
	TEST_CLASS(ChainSafetyEstimatorTests)
	{
	public:
		typedef ChainRevertBoundTests::Mon Mon;

		static SourceIdentity::Chain::EstimatorSettings Safe()
		{
			SourceIdentity::Chain::EstimatorSettings es;
			es.safetyRules = true;
			return es;
		}

		static std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		// |a - b| <= 1
		static bool Near1(int a, int b) { return (a > b ? a - b : b - a) <= 1; }

		// H1: while latched only the latched size (+-1 px per axis) is ever published, whatever the readers measure; any other confident
		// upscaled size on an axis is never applied while the latch holds another. Phase 1 is the 960x540 bilinear upscale, phase 2 a
		// 1280x720 bicubic one (another listed size) on the same 1920x1080 raster.
		TEST_METHOD(WhileLatchedOnlyTheLatchedSizeIsPublished)
		{
			using namespace ChainSynth;
			namespace C = SourceIdentity::Chain;
			namespace G = SourceIdentity::Geometry;
			const Image up540 = ChainScene(540, 960, kFrameH, kFrameW, kBilinear, 1201u, 8, 0.0, 10.0);
			const Image up720 = ChainScene(720, 1280, kFrameH, kFrameW, kBicubic, 232u, 10, 0.0);
			Tests::ChainFx::ManualClock clk;
			C::ChainEstimator est(Safe(), clk.Fn());
			est.SetSynchronous(true);
			est.SetMode(C::EstimatorMode::On);
			const double tSwitch = 100.0, tEnd = 300.0, dt = 0.5;
			uint64_t seq = 2;
			int evals = 0, evalsSinceSwitch = 0;
			bool enteredBeforeSwitch = false, sawOtherWhileLatched = false, sawOtherApplied = false;
			uint64_t lastAppliedGen = 0;
			for (int i = 0; 10.0 + dt * i <= tEnd; ++i, ++seq)
			{
				const double t = 10.0 + dt * i;
				clk.Set(t * 1000.0);
				if (!est.Wants())
					continue;
				const bool second = t >= tSwitch;
				const bool cut = second ? (evalsSinceSwitch % 3 == 0) : (evals % 6 == 0);
				Assert::IsTrue(ChainRevertBoundTests::SubmitEvaluation(est, second ? up720 : up540, seq, t, cut), L"fixture: the lines were captured");
				++evals;
				if (second) ++evalsSinceSwitch;
				const C::ChainStatusInput si = est.StatusInput();
				G::Record rec;
				if (!est.Held().ReadLatest(0, rec))
					continue;
				lastAppliedGen = rec.appliedGen;
				const int L[2] = { si.latchNx, si.latchNy };
				for (int a = 0; a < 2; ++a)
				{
					const G::AxisGeom& ap = rec.applied[a];
					const bool confUp = ap.state == G::LatchState::Latched && ap.n < ap.N;
					if (confUp)
					{
						Assert::IsTrue(L[0] > 0 && L[1] > 0, (L"a confident upscaled size is published only while latched (t " + std::to_wstring(t) + L")").c_str());
						Assert::IsTrue(Near1(ap.n, L[a]), (L"H1: the published size is the latched one (axis " + std::to_wstring(a) + L", n " +
							std::to_wstring(ap.n) + L", latch " + std::to_wstring(L[a]) + L", t " + std::to_wstring(t) + L")").c_str());
					}
					const int other = a == 0 ? 1280 : 720;
					if (L[0] > 0 && Near1(L[0], 960) && Near1(rec.measured[a].n, other))
						sawOtherWhileLatched = true;
					if (confUp && Near1(ap.n, other))
						sawOtherApplied = true;
				}
				if (!second && Near1(si.latchNx, 960) && Near1(si.latchNy, 540))
					enteredBeforeSwitch = true;
			}
			const C::LatchCounters lc = est.GetCounters().latch;
			std::ostringstream os;
			os << "evals " << evals << " entries " << lc.entries << " moves " << lc.moves << " confirms " << lc.confirms << " releases " << lc.releases
			   << " (clock " << lc.releasesBound << ", hard " << lc.releasesHardBound << ") heldBack " << lc.heldBack << " sawOtherWhileLatched "
			   << sawOtherWhileLatched << " sawOtherApplied " << sawOtherApplied << " appliedGen " << lastAppliedGen;
			Logger::WriteMessage(os.str().c_str());
			Assert::IsTrue(enteredBeforeSwitch, W("fixture: the 960x540 upscale latched before the switch; " + os.str()).c_str());
			Assert::IsTrue(sawOtherWhileLatched, W("the readers measured 1280x720 while the latch held 960x540 (the H1 case); " + os.str()).c_str());
			Assert::IsTrue(!sawOtherApplied || lc.moves > 0 || lc.releases > 0,
				W("1280x720 was applied only after a move or a release and re-entry; " + os.str()).c_str());
		}

		// Off: byte identical to the default estimator, whatever is posted (MenuHold / AbrStep are dropped) and the ABR switch.
		TEST_METHOD(OffIsByteIdenticalWithEveryR2InputPosted)
		{
			namespace C = SourceIdentity::Chain;
			namespace G = SourceIdentity::Geometry;
			using namespace Tests::ChainFx;
			std::vector<Plane> planes;
			for (int i = 0; i < 6; ++i)
				planes.push_back(MakePlane(320, 240, 40 + static_cast<uint32_t>(i), 4));
			std::vector<G::Packed> runs[2];
			std::string status[2], detail[2];
			for (int run = 0; run < 2; ++run)
			{
				ManualClock clk;
				C::EstimatorSettings es;
				es.safetyRules = false;
				C::ChainEstimator est(es, clk.Fn());
				est.SetSynchronous(true);
				if (run == 1)
				{
					est.SetSafetyRules(false);
					est.SetLatchAbrStepTrigger(true);
				}
				est.SetMode(C::EstimatorMode::On);
				for (int i = 0; i < 6; ++i)
				{
					const uint64_t s = 100u + 30u * static_cast<uint64_t>(i);
					if (run == 1)
					{
						est.NoteEvent(C::EstimatorEvent::MenuHold, s - 1);
						est.NoteEvent(C::EstimatorEvent::AbrStep, s - 1);
					}
					clk.Set(1100.0 * i);
					Feed(est, planes[static_cast<size_t>(i)], s, 10.0 + 1.1 * i);
					G::Record r;
					Assert::IsTrue(est.Held().ReadLatest(0, r), L"a record was published");
					runs[run].push_back(G::Pack(r));
					Assert::AreEqual<uint32_t>(0u, est.StatusInput().last.flags & (C::kEvMenuHold | C::kEvAbrStep), L"the r2 events are not taken while off");
				}
				status[run] = est.StatusLine();
				detail[run] = est.DetailText();
				Assert::AreEqual<uint64_t>(0, est.GetCounters().latch.entries + est.GetCounters().latch.heldBack + est.GetCounters().latch.nonConventional);
				// N1: off, nothing is deferred and the monitor's crossfade cue never moves.
				Assert::AreEqual<uint64_t>(0, est.LatchCeilingReleases(), L"off: no ceiling release cue for the monitor");
				Assert::AreEqual<uint64_t>(0, est.GetCounters().latch.deferred + est.GetCounters().latch.deferCancelled);
				Assert::IsFalse(est.StatusInput().latchDeferred);
				Assert::IsFalse(est.StatusInput().safetyRules);
			}
			for (size_t i = 0; i < runs[0].size(); ++i)
				Assert::IsTrue(Tests::ChainFx::SameBytes(runs[0][i], runs[1][i]), L"off: record bytes identical to the default");
			Assert::IsTrue(status[0] == status[1], L"off: the status line is identical");
			Assert::IsTrue(detail[0] == detail[1], L"off: Ctrl+Alt+D is identical");
			Assert::IsTrue(status[0].find("upscale latch") == std::string::npos && detail[0].find("safety rules on") == std::string::npos,
				L"off: no 'safety rules on' block and no latch clause (the one-line 'SID safety rules: off' is allowed)");
			Assert::IsTrue(status[0].find("deferred") == std::string::npos && detail[0].find("deferred") == std::string::npos,
				L"off: nothing of the N1 deferral is shown");
		}

		// M3: the R4 dump runs after the cost is measured: with a tick clock (every clock read advances it) the records and the governor's
		// cost are identical with and without the dump, and the dump file is written.
		TEST_METHOD(TheR4DumpIsDecisionNeutral)
		{
			using namespace ChainSynth;
			namespace C = SourceIdentity::Chain;
			namespace G = SourceIdentity::Geometry;
			const Image up = ChainScene(540, 960, kFrameH, kFrameW, kBilinear, 1201u, 8, 0.0, 10.0);
			char tmp[512] = {};
			std::string folder;
			{
				char* v = nullptr;
				size_t len = 0;
				if (_dupenv_s(&v, &len, "TEMP") == 0 && v != nullptr)
				{
					folder = v;
					std::free(v);
				}
			}
			Assert::IsFalse(folder.empty(), L"fixture: TEMP is set");
			static std::atomic<uint64_t> r4Seq{ 0u };
			std::snprintf(tmp, sizeof(tmp), "%s\\vp-sid-r4-neutral-%lu-%llu.csv", folder.c_str(),
				static_cast<unsigned long>(GetCurrentProcessId()),
				static_cast<unsigned long long>(r4Seq.fetch_add(1u, std::memory_order_relaxed) + 1u));
			struct ScopedTempFile
			{
				std::string path;
				explicit ScopedTempFile(const std::string& p) : path(p) { std::remove(path.c_str()); }
				~ScopedTempFile() { std::remove(path.c_str()); }
			};
			struct ScopedEnvVar
			{
				const char* name_;
				std::string prev_;
				bool hadPrev_ = false;
				bool active_ = false;
				ScopedEnvVar(const char* n, const char* val, bool enable) : name_(n), active_(enable)
				{
					if (active_)
					{
						char* cur = nullptr;
						size_t len = 0;
						if (_dupenv_s(&cur, &len, name_) == 0 && cur != nullptr)
						{
							prev_ = cur;
							hadPrev_ = true;
							std::free(cur);
						}
						_putenv_s(name_, val);
					}
				}
				~ScopedEnvVar()
				{
					if (active_)
						_putenv_s(name_, hadPrev_ ? prev_.c_str() : "");
				}
				ScopedEnvVar(const ScopedEnvVar&) = delete;
				ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
			};
			ScopedTempFile tempFileGuard(tmp);
			const std::string& path = tempFileGuard.path;
			std::vector<G::Packed> recs[2];
			std::vector<double> costs[2];
			for (int run = 0; run < 2; ++run)
			{
				ScopedEnvVar envGuard("VP_SID_R4_DUMP_PATH", path.c_str(), run == 1);
				Tests::ChainFx::TickClock clk;
				C::ChainEstimator est(C::EstimatorSettings(), clk.Fn());
				est.SetSynchronous(true);
				est.SetMode(C::EstimatorMode::On);
				for (int i = 0; i < 8; ++i)
				{
					Assert::IsTrue(ChainRevertBoundTests::SubmitEvaluation(est, up, 10u + 30u * static_cast<uint64_t>(i), 10.0 + i, i % 4 == 0));
					G::Record r;
					Assert::IsTrue(est.Held().ReadLatest(0, r));
					recs[run].push_back(G::Pack(r));
					costs[run].push_back(est.GetGovernorPlan().costMs);
				}
			}
			std::string dump;
			{
				std::ifstream f(path.c_str());
				std::ostringstream os;
				os << f.rdbuf();
				dump = os.str();
			}
			const std::string header = "seq,timeUs,rasterW,rasterH,axis,N,n,valid,stat,kernel,lines\n";
			Assert::IsTrue(dump.compare(0, header.size(), header) == 0, L"the dump was written with its header");
			Assert::IsTrue(dump.size() > header.size() + 10, L"and rows");
			for (size_t i = 0; i < recs[0].size(); ++i)
			{
				Assert::IsTrue(Tests::ChainFx::SameBytes(recs[0][i], recs[1][i]), L"the dump changes no record byte");
				Assert::AreEqual(costs[0][i], costs[1][i], 1e-9, L"nor the measured cost the governor plans from");
			}
		}

		// M2: a menu posted on every frame never evicts a pending cut from the capped event queue (MenuHold is coalesced to one).
		TEST_METHOD(AMenuOnEveryFrameNeverEvictsAPendingCut)
		{
			namespace C = SourceIdentity::Chain;
			using namespace Tests::ChainFx;
			ManualClock clk;
			C::ChainEstimator est(Safe(), clk.Fn());
			est.SetSynchronous(true);
			est.SetMode(C::EstimatorMode::On);
			Assert::IsTrue(est.SafetyRules());
			const Plane plane = MakePlane(320, 240, 7, 4);
			est.NoteEvent(C::EstimatorEvent::Cut, 5);
			for (uint64_t s = 6; s <= 205; ++s)
				est.NoteEvent(C::EstimatorEvent::MenuHold, s);   // 200 > eventCap 64
			Feed(est, plane, 300, 1.0);
			Assert::AreEqual<uint32_t>(C::kEvCut | C::kEvMenuHold, est.StatusInput().last.flags & (C::kEvCut | C::kEvMenuHold),
				L"the cut survived and the menu was seen");
			clk.Set(1100.0);
			Feed(est, plane, 330, 2.1);
			Assert::AreEqual<uint32_t>(0u, est.StatusInput().last.flags & (C::kEvCut | C::kEvMenuHold), L"both consumed once");
		}

		// R7 through the monitor (the MenuHold feed of the window policy): a latched upscale is released in a menu, nothing is latched
		// inside it, and it latches again afterwards.
		TEST_METHOD(TheMonitorsMenuFeedReleasesTheLatch)
		{
			ChainRevertBoundTests::Scenario sc;
			sc.safetyRules = true;
			sc.switchAt = -1.0;
			sc.menuStart = 70.0;
			sc.menuEnd = 85.0;
			sc.endAt = 130.0;
			const ChainRevertBoundTests::RevertRun r = ChainRevertBoundTests::Drive(sc);
			std::ostringstream os;
			os << "entries " << r.latch.entries << " releases " << r.latch.releases << " menu " << r.latch.releasesMenu << " clears " << r.clears;
			Logger::WriteMessage(os.str().c_str());
			Assert::IsTrue(r.latchedBeforeMenu, W("fixture: latched before the menu; " + os.str()).c_str());
			Assert::IsTrue(r.latch.releasesMenu >= 1, W("released by the menu; " + os.str()).c_str());
			Assert::IsFalse(r.latchedInMenu, W("nothing latched inside the menu; " + os.str()).c_str());
			Assert::IsTrue(r.latch.entries >= 2, W("latched again after the menu; " + os.str()).c_str());
		}

		// M4: the latch is visible (status line, Ctrl+Alt+D with the counters) and a reset releases it visibly (counted, noticed).
		TEST_METHOD(TheLatchIsVisibleAndAResetReleasesItVisibly)
		{
			using namespace ChainSynth;
			namespace C = SourceIdentity::Chain;
			const Image up = ChainScene(540, 960, kFrameH, kFrameW, kBilinear, 1201u, 8, 0.0, 10.0);
			Tests::ChainFx::ManualClock clk;
			C::ChainEstimator est(Safe(), clk.Fn());
			est.SetSynchronous(true);
			est.SetMode(C::EstimatorMode::On);
			uint64_t seq = 2;
			int evals = 0;
			double t = 10.0;
			for (; t <= 80.0 && est.StatusInput().latchNx == 0; t += 0.5, ++seq)
			{
				clk.Set(t * 1000.0);
				if (!est.Wants())
					continue;
				Assert::IsTrue(ChainRevertBoundTests::SubmitEvaluation(est, up, seq, t, evals % 6 == 0));
				++evals;
			}
			Assert::IsTrue(est.StatusInput().latchNx == 960 && est.StatusInput().latchNy == 540, L"fixture: latched 960x540");
			const std::string line = est.StatusLine(), detail = est.DetailText();
			Assert::IsTrue(line.find("upscale latch 960x540") != std::string::npos, W("the status line names the latch: " + line).c_str());
			Assert::IsTrue(detail.find("safety rules on: latch 960x540, entries 1") != std::string::npos, W("Ctrl+Alt+D has the counters: " + detail).c_str());
			std::string notice;
			while (est.TakeNotice(notice))
			{
			}
			est.NoteDiscontinuity("test reset");
			for (int k = 0; k < 40 && est.GetCounters().latch.releasesReset == 0; ++k, t += 0.5, ++seq)
			{
				clk.Set(t * 1000.0);
				if (est.Wants())
					ChainRevertBoundTests::SubmitEvaluation(est, up, seq, t, false);
			}
			Assert::AreEqual<uint64_t>(1, est.GetCounters().latch.releasesReset, L"the reset released the latch (counted)");
			bool noticed = false;
			for (int k = 0; k < 64 && est.TakeNotice(notice); ++k)
				noticed = noticed || notice.find("released to native (reset)") != std::string::npos;
			Assert::IsTrue(noticed, L"and noticed");
			Assert::AreEqual(0, est.StatusInput().latchNx, L"NoteDiscontinuity reset must clear latchNx to 0");
			Assert::AreEqual(0, est.StatusInput().latchNy, L"NoteDiscontinuity reset must clear latchNy to 0");
			Assert::IsTrue(est.StatusLine().find("no upscale latch") != std::string::npos,
				W("the status follows: " + est.StatusLine()).c_str());
			Assert::IsTrue(est.StatusLine().find("upscale latch 960x540") == std::string::npos,
				W("the released latch must no longer appear in status line: " + est.StatusLine()).c_str());
		}

		// Latches the 960x540 upscale (cuts every 6th evaluation, as the other fixtures); returns false if it did not latch by 80 s.
		static bool LatchUp540(SourceIdentity::Chain::ChainEstimator& est, Tests::ChainFx::ManualClock& clk, const ChainSynth::Image& up, double& t, uint64_t& seq)
		{
			int evals = 0;
			for (; t <= 80.0 && est.StatusInput().latchNx == 0; t += 0.5, ++seq)
			{
				clk.Set(t * 1000.0);
				if (!est.Wants())
					continue;
				if (!ChainRevertBoundTests::SubmitEvaluation(est, up, seq, t, evals % 6 == 0))
					return false;
				++evals;
			}
			return est.StatusInput().latchNx == 960 && est.StatusInput().latchNy == 540;
		}

		// N1: a TRUE upscale in one very long cut-free shot (150 s: the capped shot adds no new evidence, so the hard bound is reached).
		// The release is deferred, visibly, and never happens mid-shot; the next cut's shot re-confirms the latch and the deferred
		// release is cancelled: the picture never changes.
		TEST_METHOD(ALongTrueUpscaleShotNeverChangesThePictureMidShot)
		{
			using namespace ChainSynth;
			namespace C = SourceIdentity::Chain;
			const Image up = ChainScene(540, 960, kFrameH, kFrameW, kBilinear, 1201u, 8, 0.0, 10.0);
			Tests::ChainFx::ManualClock clk;
			C::ChainEstimator est(Safe(), clk.Fn());
			est.SetSynchronous(true);
			est.SetMode(C::EstimatorMode::On);
			double t = 10.0;
			uint64_t seq = 2;
			Assert::IsTrue(LatchUp540(est, clk, up, t, seq), L"fixture: latched 960x540");
			const double tShot = t;
			bool sawDeferred = false;
			std::string lineDeferred, detailDeferred;
			for (; t <= tShot + 150.0; t += 0.5, ++seq)
			{
				clk.Set(t * 1000.0);
				if (!est.Wants())
					continue;
				Assert::IsTrue(ChainRevertBoundTests::SubmitEvaluation(est, up, seq, t, false));
				const C::ChainStatusInput si = est.StatusInput();
				Assert::IsTrue(si.latchNx == 960 && si.latchNy == 540, (L"never released mid-shot (t " + std::to_wstring(t) + L")").c_str());
				if (si.latchDeferred && !sawDeferred)
				{
					sawDeferred = true;
					lineDeferred = est.StatusLine();
					detailDeferred = est.DetailText();
				}
			}
			C::LatchCounters lc = est.GetCounters().latch;
			std::ostringstream os;
			os << "confirms " << lc.confirms << " releases " << lc.releases << " bounds (clock " << lc.releasesBound << ", hard " << lc.releasesHardBound
			   << ") deferred " << lc.deferred << " cancelled " << lc.deferCancelled;
			Assert::IsTrue(sawDeferred && lc.deferred >= 1, W("the starvation bound was reached inside the long shot and deferred; " + os.str()).c_str());
			Assert::IsTrue(lineDeferred.find("release deferred to the next cut") != std::string::npos, W("visible on the status line: " + lineDeferred).c_str());
			Assert::IsTrue(detailDeferred.find("(release deferred to the next cut)") != std::string::npos &&
				detailDeferred.find("deferred 1 (cancelled 0)") != std::string::npos, W("and in Ctrl+Alt+D: " + detailDeferred).c_str());
			// The next cut: a new shot of the same true upscale.
			bool first = true;
			for (const double tEnd = t + 30.0; t <= tEnd; t += 0.5, ++seq)
			{
				clk.Set(t * 1000.0);
				if (!est.Wants())
					continue;
				Assert::IsTrue(ChainRevertBoundTests::SubmitEvaluation(est, up, seq, t, first));
				first = false;
				const C::ChainStatusInput si = est.StatusInput();
				Assert::IsTrue(si.latchNx == 960 && si.latchNy == 540, (L"a true upscale never changes the picture (t " + std::to_wstring(t) + L")").c_str());
			}
			lc = est.GetCounters().latch;
			os.str("");
			os << "confirms " << lc.confirms << " releases " << lc.releases << " deferred " << lc.deferred << " cancelled " << lc.deferCancelled;
			Logger::WriteMessage(os.str().c_str());
			Assert::AreEqual<uint64_t>(0, lc.releases, W("no release at all; " + os.str()).c_str());
			Assert::IsTrue(lc.deferCancelled >= 1 && !est.StatusInput().latchDeferred, W("the new shot re-confirmed: cancelled; " + os.str()).c_str());
			Assert::AreEqual<uint64_t>(0, est.LatchCeilingReleases());
		}

		// N1: a cut-free NATIVE stream with a wrong latch (the 960x540 upscale latched, then the source is native with no cut, black or
		// fade at all) is still released: by native evidence at once, or at the latest by the no-cut ceiling (bound + 60 s, <= 180 s).
		TEST_METHOD(ACutFreeNativeStreamWithAWrongLatchReleasesByTheCeiling)
		{
			using namespace ChainSynth;
			namespace C = SourceIdentity::Chain;
			const Image up = ChainScene(540, 960, kFrameH, kFrameW, kBilinear, 1201u, 8, 0.0, 10.0);
			Image nat = Scene(kFrameH, kFrameW, 10.0, 906u, 0.5 + 0.15 * 10.0);
			Quantize(nat, 8);
			Tests::ChainFx::ManualClock clk;
			C::ChainEstimator est(Safe(), clk.Fn());
			est.SetSynchronous(true);
			est.SetMode(C::EstimatorMode::On);
			double t = 10.0;
			uint64_t seq = 2;
			Assert::IsTrue(LatchUp540(est, clk, up, t, seq), L"fixture: latched 960x540");
			const double tSwitch = t;
			double tReleased = -1.0;
			for (; t <= tSwitch + 240.0 && tReleased < 0.0; t += 0.5, ++seq)
			{
				clk.Set(t * 1000.0);
				if (!est.Wants())
					continue;
				Assert::IsTrue(ChainRevertBoundTests::SubmitEvaluation(est, nat, seq, t, false));
				if (est.StatusInput().latchNx == 0)
					tReleased = t;
			}
			const C::LatchCounters lc = est.GetCounters().latch;
			std::ostringstream os;
			os << "released after " << (tReleased - tSwitch) << " s; releases " << lc.releases << " (native " << lc.releasesNative << ", ceiling "
			   << lc.releasesCeiling << ", after a cut " << lc.releasesAtCut << ") bounds (clock " << lc.releasesBound << ", hard " << lc.releasesHardBound
			   << ") deferred " << lc.deferred;
			Logger::WriteMessage(os.str().c_str());
			Assert::IsTrue(tReleased > 0.0 && tReleased - tSwitch <= 185.0, W("released within the ceiling; " + os.str()).c_str());
			Assert::AreEqual<uint64_t>(0, lc.releasesAtCut, W("no cut was there to release at; " + os.str()).c_str());
			Assert::IsTrue(lc.releasesNative + lc.releasesCeiling >= 1, W("by native evidence or the ceiling; " + os.str()).c_str());
			Assert::AreEqual<uint64_t>(lc.releasesCeiling, est.LatchCeilingReleases(), L"the monitor's crossfade cue counts the ceiling releases");
		}

		// One evaluation carrying the event flags `flags` (no cut count unless kEvCut is among them).
		static bool SubmitFlagged(SourceIdentity::Chain::ChainEstimator& est, const ChainSynth::Image& img, uint64_t seq, double seconds, uint32_t flags)
		{
			using namespace SourceIdentity::Chain;
			const LinePlan plan = LineSampler::Plan(ChainSynth::MakeRect(0, 0, img.w, img.h), seq);
			LineSnapshot snap;
			if (!CaptureLines<double>(plan, img.v.data(), img.w, 1.0, snap))
				return false;
			snap.seq = seq;
			snap.timeUs = static_cast<int64_t>(std::llround(seconds * 1e6));
			snap.flags = flags;
			if (flags != 0u)
				snap.eventTimeUs = snap.timeUs;
			if ((flags & kEvCut) != 0u)
				snap.cuts = 1;
			return est.SubmitLines(snap);
		}

		// N2 (F1): a FADE with no cut after the deferred starvation bound of a TRUE upscale starts a new evidence shot (one per 3 s however
		// long the fade lasts): the scene after it re-confirms the latch and the deferred release is cancelled; nothing is released
		// mid-scene. With the rules off a fade starts no shot (rules-off identity).
		TEST_METHOD(AFadeWithoutACutStartsANewShotAndATrueUpscaleStaysLatched)
		{
			using namespace ChainSynth;
			namespace C = SourceIdentity::Chain;
			const Image up = ChainScene(540, 960, kFrameH, kFrameW, kBilinear, 1201u, 8, 0.0, 10.0);
			Tests::ChainFx::ManualClock clk;
			C::ChainEstimator est(Safe(), clk.Fn());
			est.SetSynchronous(true);
			est.SetMode(C::EstimatorMode::On);
			double t = 10.0;
			uint64_t seq = 2;
			Assert::IsTrue(LatchUp540(est, clk, up, t, seq), L"fixture: latched 960x540");
			// One long cut-free shot until the starvation bound is reached and the release deferred.
			for (const double tEnd = t + 200.0; t <= tEnd && !est.StatusInput().latchDeferred; t += 0.5, ++seq)
			{
				clk.Set(t * 1000.0);
				if (!est.Wants())
					continue;
				Assert::IsTrue(ChainRevertBoundTests::SubmitEvaluation(est, up, seq, t, false));
			}
			Assert::IsTrue(est.StatusInput().latchDeferred, L"fixture: the bound was reached inside the long shot and deferred");
			Assert::AreEqual<uint64_t>(0, est.GetCounters().fadeShots);
			// A 2.5 s fade from the next evaluation on (every evaluation in it flagged fade, no cut), then the scene goes on, cut-free.
			double tFade = -1.0;
			int fadeEvals = 0;
			for (const double tEnd = t + 32.0; t <= tEnd; t += 0.5, ++seq)
			{
				clk.Set(t * 1000.0);
				if (!est.Wants())
					continue;
				if (tFade < 0.0)
					tFade = t;
				const bool fading = t < tFade + 2.5;
				fadeEvals += fading ? 1 : 0;
				Assert::IsTrue(SubmitFlagged(est, up, seq, t, fading ? C::kEvFade : 0u));
				const C::ChainStatusInput si = est.StatusInput();
				Assert::IsTrue(si.latchNx == 960 && si.latchNy == 540, (L"a true upscale is never released after the fade (t " + std::to_wstring(t) + L")").c_str());
			}
			const C::EstimatorCounters c = est.GetCounters();
			std::ostringstream os;
			os << "fade evaluations " << fadeEvals << " fade shots " << c.fadeShots << " releases " << c.latch.releases << " deferred " << c.latch.deferred
			   << " cancelled " << c.latch.deferCancelled << " at a cut " << c.latch.releasesAtCut;
			Logger::WriteMessage(os.str().c_str());
			Assert::IsTrue(fadeEvals >= 2, W("fixture: the fade spans several evaluations; " + os.str()).c_str());
			Assert::AreEqual<uint64_t>(1, c.fadeShots, W("one new shot for the whole 2.5 s fade (rate-limited to one per 3 s); " + os.str()).c_str());
			Assert::AreEqual<uint64_t>(0, c.latch.releases, W("no release at all; " + os.str()).c_str());
			Assert::IsTrue(c.latch.deferCancelled >= 1 && !est.StatusInput().latchDeferred, W("the scene after the fade re-confirmed: cancelled; " + os.str()).c_str());

			// Rules off: the same fade flags start no evidence shot.
			Tests::ChainFx::ManualClock clk2;
			C::ChainEstimator off(C::EstimatorSettings(), clk2.Fn());
			off.SetSynchronous(true);
			off.SetMode(C::EstimatorMode::On);
			int offEvals = 0;
			for (double u = 10.0; u <= 30.0; u += 0.5)
			{
				clk2.Set(u * 1000.0);
				if (!off.Wants())
					continue;
				Assert::IsTrue(SubmitFlagged(off, up, 2u + static_cast<uint64_t>(offEvals), u, C::kEvFade));
				++offEvals;
			}
			Assert::IsTrue(offEvals >= 4);
			Assert::AreEqual<uint64_t>(0, off.GetCounters().fadeShots, L"rules off: a fade starts no evidence shot");
		}
	};

	TEST_CLASS(ChainWindowPolicyTests)
	{
	public:
		typedef SourceIdentity::Chain::WindowClearPolicy Policy;

		// One analysed frame every 0.5 s of source time; minSec = one acquiring interval = 1.0 s.
		static double Interval() { return SourceIdentity::Chain::EstimatorSettings().governor.acquiringIntervalSec; }
		static Policy::Result Step(Policy& p, double t, bool mixed, bool cut) { return p.Frame(mixed, cut, t, Interval()); }

		TEST_METHOD(OnlyTheEndOfACountedMixedEpisodeAndTheFirstCutAfterItClear)
		{
			Policy p;
			// Ordinary frames and an ordinary cut (no episode yet): nothing. A black frame is an ordinary frame here (it is not mixed).
			Assert::IsFalse(Step(p, 10.0, false, false).clear);
			Assert::IsFalse(Step(p, 10.5, false, false).clear);
			Assert::IsFalse(Step(p, 11.0, false, true).clear, L"an ordinary cut does not clear");
			// A mixed episode of 3 s: nothing while it lasts, not even a cut inside it.
			Assert::IsFalse(Step(p, 20.0, true, false).clear);
			Assert::IsFalse(Step(p, 21.0, true, false).clear);
			Assert::IsFalse(Step(p, 22.0, true, true).clear, L"a cut inside the episode is not after it");
			Assert::IsFalse(Step(p, 23.0, true, false).clear);
			Assert::IsTrue(p.InEpisode());
			// The end of the episode clears (once).
			const Policy::Result end = Step(p, 23.5, false, false);
			Assert::IsTrue(end.clear && end.episodeEnded && !end.cutAfterEpisode, L"the end of a counted episode clears");
			Assert::IsFalse(p.InEpisode());
			Assert::IsFalse(Step(p, 24.0, false, false).clear, L"and only once");
			// The first cut after the episode clears; the second does not.
			const Policy::Result cut = Step(p, 24.5, false, true);
			Assert::IsTrue(cut.clear && cut.cutAfterEpisode && !cut.episodeEnded, L"the first cut after the episode clears");
			Assert::IsFalse(Step(p, 25.0, false, true).clear, L"the next cut is an ordinary one again");
			Assert::IsFalse(p.CutArmed());
		}

		TEST_METHOD(AMixedBlipShorterThanAnAcquiringIntervalClearsNothingAndArmsNothing)
		{
			Policy p;
			// One mixed frame mid-scene.
			Assert::IsFalse(Step(p, 30.0, false, false).clear);
			Assert::IsFalse(Step(p, 30.5, true, false).clear);
			Assert::IsFalse(Step(p, 31.0, false, false).clear, L"the end of a one-frame blip clears nothing");
			Assert::IsFalse(Step(p, 31.5, false, true).clear, L"and a cut after it is an ordinary cut");
			Assert::IsFalse(p.CutArmed());
			// Two mixed frames spanning less than the interval (0.5 s < 1.0 s).
			Step(p, 40.0, true, false);
			Step(p, 40.5, true, false);
			Assert::IsFalse(Step(p, 41.0, false, false).clear, L"a sub-interval episode is a blip too");
			Assert::IsFalse(Step(p, 41.5, false, true).clear);
		}

		TEST_METHOD(AFlickeringMenuIsOneEpisodeThatClearsAtMostOnce)
		{
			Policy p;
			int clears = 0;
			// Mixed on / off on every frame for 6 s (the mixed frames are 1.0 s apart, at most one interval: one episode).
			for (int i = 0; i < 12; ++i)
			{
				const double t = 50.0 + 0.5 * i;
				if (Step(p, t, i % 2 == 0, false).clear)
					++clears;
			}
			// Then ordinary frames.
			for (int i = 0; i < 8; ++i)
				if (Step(p, 56.0 + 0.5 * i, false, false).clear)
					++clears;
			Assert::IsTrue(clears <= 1, L"a flickering menu clears at most once");
			Assert::IsTrue(clears == 1, L"and it does clear: the episode lasted longer than the interval");
		}

		TEST_METHOD(AnEpisodeThatEndsOnACutClearsOnceWithBothCauses)
		{
			Policy p;
			Step(p, 60.0, true, false);
			Step(p, 61.0, true, false);
			const Policy::Result r = Step(p, 61.5, false, true);
			Assert::IsTrue(r.clear && r.episodeEnded && r.cutAfterEpisode, L"one clear, both causes named");
			Assert::IsFalse(Step(p, 62.0, false, true).clear, L"the cut was consumed by that clear");
		}

		TEST_METHOD(ResetForgetsAnEpisode)
		{
			Policy p;
			Step(p, 70.0, true, false);
			Step(p, 71.0, true, false);
			p.Reset();
			Assert::IsFalse(Step(p, 71.5, false, false).clear, L"no episode end after a reset");
			Assert::IsFalse(Step(p, 72.0, false, true).clear, L"and no cut after an episode");
		}
	};
}
