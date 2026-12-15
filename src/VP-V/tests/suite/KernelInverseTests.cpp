#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <VP-V/modules/scaling/rebase/KernelInverse.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// docs/VP-stage12-build-plan.md, kernel-matched re-base (owner 2026-10-16: optimise 1080p).
namespace KernelInverseTest
{
	namespace
	{
		std::string Env(const char* name)
		{
			char* v = nullptr;
			size_t n = 0;
			std::string out = _dupenv_s(&v, &n, name) == 0 && v ? v : "";
			std::free(v);
			return out;
		}
		// A textured 1080 picture (smoothed noise), values 0.2..0.8.
		std::vector<float> Texture(int n, unsigned seed)
		{
			std::mt19937 rng(seed);
			std::uniform_real_distribution<float> u(0.0f, 1.0f);
			std::vector<float> noise(static_cast<size_t>(n) * n), out(noise.size());
			for (float& v : noise) v = u(rng);
			for (int y = 0; y < n; ++y)
				for (int x = 0; x < n; ++x)
				{
					float s = 0.0f;
					for (int k = -1; k <= 1; ++k)
						for (int j = -1; j <= 1; ++j)
							s += noise[static_cast<size_t>((std::min)(n - 1, (std::max)(0, y + k))) * n + (std::min)(n - 1, (std::max)(0, x + j))];
					out[static_cast<size_t>(y) * n + x] = 0.2f + 0.6f * s / 9.0f;
				}
			return out;
		}
		// Separable 2x upscale with a candidate.
		std::vector<float> Upscale(const KernelInverse::Candidate& c, const std::vector<float>& x, int m)
		{
			const int n = 2 * m;
			std::vector<float> rows(static_cast<size_t>(m) * n), out(static_cast<size_t>(n) * n), in(static_cast<size_t>(m)), o(static_cast<size_t>(n));
			for (int y = 0; y < m; ++y) KernelInverse::UpscaleLine(c, &x[static_cast<size_t>(y) * m], m, &rows[static_cast<size_t>(y) * n]);
			for (int col = 0; col < n; ++col)
			{
				for (int y = 0; y < m; ++y) in[static_cast<size_t>(y)] = rows[static_cast<size_t>(y) * n + col];
				KernelInverse::UpscaleLine(c, in.data(), m, o.data());
				for (int y = 0; y < n; ++y) out[static_cast<size_t>(y) * n + col] = o[static_cast<size_t>(y)];
			}
			return out;
		}

		// AUD04-T18: independent closed-form analytical 2x upscaler (Keys cubic & sin(pi*x)/(pi*x) Lanczos).
		double ClosedFormKeysCubic(double B, double C, double x)
		{
			x = std::fabs(x);
			if (x < 1.0)
				return ((12.0 - 9.0 * B - 6.0 * C) * x * x * x + (-18.0 + 12.0 * B + 6.0 * C) * x * x + (6.0 - 2.0 * B)) / 6.0;
			if (x < 2.0)
				return ((-B - 6.0 * C) * x * x * x + (6.0 * B + 30.0 * C) * x * x + (-12.0 * B - 48.0 * C) * x + (8.0 * B + 24.0 * C)) / 6.0;
			return 0.0;
		}

		double ClosedFormLanczos(int lobes, double x)
		{
			constexpr double kPi = 3.14159265358979323846;
			x = std::fabs(x);
			if (x < 1e-12)
				return 1.0;
			if (x >= static_cast<double>(lobes))
				return 0.0;
			const double px = kPi * x;
			const double pxa = px / static_cast<double>(lobes);
			return (std::sin(px) / px) * (std::sin(pxa) / pxa);
		}

		double AnalyticalCandidateWeight(size_t k, double x)
		{
			switch (k)
			{
			case 0: return ClosedFormKeysCubic(0.0, 0.5, x);
			case 1: return ClosedFormKeysCubic(0.0, 0.6, x);
			case 2: return ClosedFormKeysCubic(0.0, 0.75, x);
			case 3: return ClosedFormLanczos(2, x);
			case 4: return ClosedFormLanczos(3, x);
			case 5: return ClosedFormLanczos(4, x);
			case 6: return (std::max)(0.0, 1.0 - std::fabs(x));
			default: return 0.0;
			}
		}

		int AnalyticalCandidateRadius(size_t k)
		{
			if (k == 6) return 1;
			if (k == 4) return 3;
			if (k == 5) return 4;
			return 2;
		}

		std::vector<float> AnalyticalUpscaleTile(size_t k, const std::vector<float>& src, int m, double* maxTapDiffOut = nullptr)
		{
			const int n = 2 * m;
			const int radius = AnalyticalCandidateRadius(k);
			const int first = -radius - 1;
			const int taps = 2 * radius + 3;
			std::vector<float> phase[2];
			double maxTapDiff = 0.0;
			const auto& cand = KernelInverse::Candidates()[k];
			for (int p = 0; p < 2; ++p)
			{
				const double s = (p == 0) ? -0.25 : 0.25;
				std::vector<double> raw(static_cast<size_t>(taps));
				double sum = 0.0;
				for (int t = 0; t < taps; ++t)
				{
					raw[static_cast<size_t>(t)] = AnalyticalCandidateWeight(k, s - (first + t));
					sum += raw[static_cast<size_t>(t)];
				}
				phase[p].resize(static_cast<size_t>(taps));
				for (int t = 0; t < taps; ++t)
				{
					phase[p][static_cast<size_t>(t)] = static_cast<float>(raw[static_cast<size_t>(t)] / sum);
					maxTapDiff = (std::max)(maxTapDiff,
						std::fabs(static_cast<double>(phase[p][static_cast<size_t>(t)]) - static_cast<double>(cand.phase[p][static_cast<size_t>(t)])));
				}
			}
			if (maxTapDiffOut)
				*maxTapDiffOut = maxTapDiff;
			auto upLine = [&](const float* in, float* out) {
				for (int i = 0; i < m; ++i)
					for (int p = 0; p < 2; ++p)
					{
						double acc = 0.0;
						for (int t = 0; t < taps; ++t)
						{
							const int idx = (std::min)(m - 1, (std::max)(0, i + first + t));
							acc += phase[p][static_cast<size_t>(t)] * in[idx];
						}
						out[2 * i + p] = static_cast<float>(acc);
					}
			};
			std::vector<float> rows(static_cast<size_t>(m) * n), out(static_cast<size_t>(n) * n);
			std::vector<float> colIn(static_cast<size_t>(m)), colOut(static_cast<size_t>(n));
			for (int y = 0; y < m; ++y)
				upLine(&src[static_cast<size_t>(y) * m], &rows[static_cast<size_t>(y) * n]);
			for (int x = 0; x < n; ++x)
			{
				for (int y = 0; y < m; ++y) colIn[static_cast<size_t>(y)] = rows[static_cast<size_t>(y) * n + x];
				upLine(colIn.data(), colOut.data());
				for (int y = 0; y < n; ++y) out[static_cast<size_t>(y) * n + x] = colOut[static_cast<size_t>(y)];
			}
			return out;
		}
	}

	TEST_CLASS(KernelInverseTests)
	{
	public:
		TEST_METHOD(EachInverseRecoversItsUpscaleExactly)
		{
			std::mt19937 rng(5);
			std::uniform_real_distribution<float> u(0.1f, 0.9f);
			std::vector<float> x(400), y(800), back(400);
			for (float& v : x) v = u(rng);
			for (const auto& c : KernelInverse::Candidates())
			{
				KernelInverse::UpscaleLine(c, x.data(), 400, y.data());
				KernelInverse::InverseLine(c, y.data(), 800, back.data());
				double worst = 0.0;
				for (int i = 40; i < 360; ++i) worst = (std::max)(worst, static_cast<double>(std::fabs(back[static_cast<size_t>(i)] - x[static_cast<size_t>(i)])));
				char line[120];
				snprintf(line, sizeof(line), "%-28s %zu taps: worst error %.2e (codes %.4f)\n", c.name.c_str(), c.weights.size(), worst, worst * 1023);
				Logger::WriteMessage(line);
				Assert::IsTrue(worst * 1023 < 0.05, L"the inverse recovers the 1080 samples (well under a code)");
			}
		}

		TEST_METHOD(ATileIdentifiesItsKernelAndNativeIsNeverAccepted)
		{
			const int m = 96, n = 2 * m;
			const double floor10 = KernelInverse::FloorCodes(10.0, 10);
			const auto& list = KernelInverse::Candidates();
			int acceptedCount = 0;
			for (size_t k = 0; k < list.size(); ++k)
			{
				double maxTapDiff = 1.0;
				std::vector<float> up = AnalyticalUpscaleTile(k, Texture(m, 11 + static_cast<unsigned>(k)), m, &maxTapDiff);
				Assert::IsTrue(maxTapDiff < 1e-12, L"analytical closed-form phase taps must match candidate taps");
				for (float& v : up) v = std::round(v * 1023.0f) / 1023.0f;   // a 10-bit signal
				const KernelInverse::TileFit fit = KernelInverse::FitTile(up.data(), n, n);
				char line[160];
				snprintf(line, sizeof(line), "%-28s -> %-28s residual %.3f next %.3f floor %.3f %s\n", list[k].name.c_str(),
					list[static_cast<size_t>(fit.best)].name.c_str(), fit.bestResidual, fit.secondResidual, floor10,
					KernelInverse::Accept(fit, floor10) ? "accepted" : "not accepted");
				Logger::WriteMessage(line);
				// [0] Catmull-Rom and [6] bilinear span identical 2x column spaces (exact residual tie within float32 precision).
				Assert::IsTrue(std::fabs(fit.residuals[0] - fit.residuals[6]) / 1023.0 < 1e-9,
					L"[0] Catmull-Rom and [6] bilinear must tie in 2x column space");
				if (k == 0 || k == 6)
				{
					Assert::IsFalse(KernelInverse::Accept(fit, floor10), L"Catmull-Rom/bilinear 2x subspace tie must not be accepted");
				}
				else
				{
					Assert::IsTrue(KernelInverse::Accept(fit, floor10), L"each uniquely identifiable kernel [1..5] must be accepted");
					++acceptedCount;
					Assert::AreEqual(static_cast<int>(k), fit.best, L"accepted only for the right kernel");
				}

				// Padded stride = n + 19 with NaN/sentinel padding must match stride = n bit-for-bit.
				const int paddedStride = n + 19;
				std::vector<float> padded(static_cast<size_t>(n) * paddedStride, std::numeric_limits<float>::quiet_NaN());
				for (int y = 0; y < n; ++y)
					for (int x = 0; x < n; ++x)
						padded[static_cast<size_t>(y) * paddedStride + x] = up[static_cast<size_t>(y) * n + x];
				const KernelInverse::TileFit paddedFit = KernelInverse::FitTile(padded.data(), n, paddedStride);
				Assert::AreEqual(fit.best, paddedFit.best);
				Assert::AreEqual(fit.bestResidual, paddedFit.bestResidual);
				Assert::AreEqual(fit.secondResidual, paddedFit.secondResidual);
				Assert::IsTrue(fit.residuals == paddedFit.residuals, L"stride = n + 19 must match stride = n bit-for-bit");
			}
			Assert::AreEqual(5, acceptedCount, L"all 5 uniquely identifiable kernels [1..5] must be accepted");

			// 2x box-filter ([1, 1] nearest-neighbor pixel duplication) negative control.
			{
				const std::vector<float> boxSrc = Texture(m, 77u);
				std::vector<float> boxTile(static_cast<size_t>(n) * n);
				for (int y = 0; y < n; ++y)
					for (int x = 0; x < n; ++x)
						boxTile[static_cast<size_t>(y) * n + x] =
							std::round(boxSrc[static_cast<size_t>(y / 2) * m + (x / 2)] * 1023.0f) / 1023.0f;
				const KernelInverse::TileFit boxFit = KernelInverse::FitTile(boxTile.data(), n, n);
				Assert::IsFalse(KernelInverse::Accept(boxFit, floor10), L"2x box-filter [1, 1] upscale must never be accepted");
			}
			// Native 4K-class texture (not an upscale): never accepted.
			const std::vector<float> native = Texture(n, 99);
			const KernelInverse::TileFit fit = KernelInverse::FitTile(native.data(), n, n);
			Assert::IsFalse(KernelInverse::Accept(fit, floor10), L"native: no kernel fits");

			// F-22 / T-04 negative controls: flat tile (0 == 0 tie), linear ramp (0 == 0 tie),
			// NaN-corrupted tile, nullptr, and small n <= 64 must never be accepted.
			{
				const std::vector<float> flat(static_cast<size_t>(n) * n, 0.5f);
				const KernelInverse::TileFit flatFit = KernelInverse::FitTile(flat.data(), n, n);
				Assert::IsFalse(KernelInverse::Accept(flatFit, floor10),
					L"F-22: flat tile (0 == 0 residual tie) must never be accepted");
			}
			{
				std::vector<float> ramp(static_cast<size_t>(n) * n);
				for (int y = 0; y < n; ++y)
					for (int x = 0; x < n; ++x)
						ramp[static_cast<size_t>(y) * n + x] = 0.1f + 0.8f * static_cast<float>(x + y) / static_cast<float>(2 * n);
				const KernelInverse::TileFit rampFit = KernelInverse::FitTile(ramp.data(), n, n);
				Assert::IsFalse(KernelInverse::Accept(rampFit, floor10),
					L"F-22: linear ramp (0 == 0 residual tie) must never be accepted");
			}
			{
				std::vector<float> withNan = native;
				withNan[static_cast<size_t>(n / 2) * n + (n / 2)] = std::numeric_limits<float>::quiet_NaN();
				const KernelInverse::TileFit nanFit = KernelInverse::FitTile(withNan.data(), n, n);
				Assert::IsFalse(KernelInverse::Accept(nanFit, floor10),
					L"F-22: NaN tile must not crash std::sort and must never be accepted");
			}
			{
				const std::vector<float> smallTile(64u * 64u, 0.5f);
				const KernelInverse::TileFit smallFit = KernelInverse::FitTile(smallTile.data(), 64, 64);
				Assert::AreEqual(-1, smallFit.best, L"F-22: n <= 64 must return best == -1");
				Assert::IsFalse(KernelInverse::Accept(smallFit, floor10),
					L"F-22: n <= 64 must never be accepted");
				const KernelInverse::TileFit nullFit = KernelInverse::FitTile(nullptr, n, n);
				Assert::AreEqual(-1, nullFit.best, L"F-22: nullptr tile must return best == -1");
				Assert::IsFalse(KernelInverse::Accept(nullFit, floor10),
					L"F-22: nullptr tile must never be accepted");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RealUpscalesAreIdentifiedAndRecovered)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RealUpscalesAreIdentifiedAndRecovered)
		{
			// tools: ffmpeg x265 1080p decodes upscaled 2x by ffmpeg (VP_TEST_KERNELID_DIR, e.g.
			// D:\hfr\kernelid: <clip>_1080_dec.yuv and <clip>_4k_<kernel>.yuv, 10-bit 4:2:0).
			const std::string folder = Env("VP_TEST_KERNELID_DIR");
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, "RealUpscalesAreIdentifiedAndRecovered", !folder.empty(), "VP_TEST_KERNELID_DIR not set")) return;
			struct FileGuard
			{
				FILE* f = nullptr;
				~FileGuard() { if (f) std::fclose(f); }
			};
			auto luma = [](const std::string& path, int w, int h) {
				std::vector<float> v;
				FileGuard fg;
				if (fopen_s(&fg.f, path.c_str(), "rb") != 0 || !fg.f) return v;
				std::vector<uint16_t> raw(static_cast<size_t>(w) * h);
				if (fread(raw.data(), 2, raw.size(), fg.f) == raw.size())
				{
					v.resize(raw.size());
					for (size_t i = 0; i < raw.size(); ++i) v[i] = raw[i] / 1023.0f;
				}
				return v;
			};
			const double floor10 = KernelInverse::FloorCodes(10.0, 10);
			const char* const kClips[] = { "Bosphorus", "ReadySetGo" };
			const std::pair<const char*, const char*> cases[] = { { "bicubic", "bicubic C0.6" }, { "lanczos", "lanczos3" } };
			const int expectedChecked = static_cast<int>((sizeof(kClips) / sizeof(kClips[0])) * (sizeof(cases) / sizeof(cases[0])));
			int checked = 0;
			for (const char* clip : kClips)
			{
				const std::string decPath = folder + "\\" + clip + "_1080_dec.yuv";
				const std::vector<float> dec = luma(decPath, 1920, 1080);
				Assert::IsFalse(dec.empty(), std::wstring(decPath.begin(), decPath.end()).c_str());
				for (int t = 0; t < 4; ++t)
				{
					const int x1 = 300 + t * 380, y1 = 200 + t * 160, n = 256;
					const KernelInverse::TileFit nativeDecFit = KernelInverse::FitTile(&dec[static_cast<size_t>(y1) * 1920 + x1], n, 1920);
					Assert::IsFalse(KernelInverse::Accept(nativeDecFit, floor10), L"native decoded clip tile must not be accepted as 2x upscale");
				}
				for (const auto& entry : cases)
				{
					const char* file = entry.first;
					const std::string expect = entry.second;
					const std::string upPath = folder + "\\" + clip + "_4k_" + file + ".yuv";
					const std::vector<float> up = luma(upPath, 3840, 2160);
					Assert::IsFalse(up.empty(), std::wstring(upPath.begin(), upPath.end()).c_str());
					int right = 0, accepted = 0;
					double gainSum = 0.0;
					for (int t = 0; t < 4; ++t)
					{
						const int x1 = 300 + t * 380, y1 = 200 + t * 160, n = 256;
						const KernelInverse::TileFit fit = KernelInverse::FitTile(&up[static_cast<size_t>(2 * y1) * 3840 + 2 * x1], n, 3840);
						if (!KernelInverse::Accept(fit, floor10)) continue;
						++accepted;
						const auto& c = KernelInverse::Candidates()[static_cast<size_t>(fit.best)];
						right += c.name == expect ? 1 : 0;
						// The recovered 1080 against the decode, and a 2x2 average against it.
						double eInv = 0.0, eBox = 0.0;
						long count = 0;
						const long expectedCount = static_cast<long>(n / 2 - 32) * static_cast<long>(n / 2 - 32);
						std::vector<float> row(static_cast<size_t>(n)), half(static_cast<size_t>(n / 2));
						std::vector<float> rows(static_cast<size_t>(n) * (n / 2));
						for (int y = 0; y < n; ++y)
							KernelInverse::InverseLine(c, &up[static_cast<size_t>(2 * y1 + y) * 3840 + 2 * x1], n, &rows[static_cast<size_t>(y) * (n / 2)]);
						for (int x = 0; x < n / 2; ++x)
						{
							for (int y = 0; y < n; ++y) row[static_cast<size_t>(y)] = rows[static_cast<size_t>(y) * (n / 2) + x];
							KernelInverse::InverseLine(c, row.data(), n, half.data());
							for (int y = 16; y < n / 2 - 16; ++y)
							{
								if (x < 16 || x >= n / 2 - 16) continue;
								const float truth = dec[static_cast<size_t>(y1 + y) * 1920 + x1 + x];
								const size_t b = static_cast<size_t>(2 * y1 + 2 * y) * 3840 + 2 * x1 + 2 * x;
								const float box = (up[b] + up[b + 1] + up[b + 3840] + up[b + 3841]) / 4.0f;
								eInv += (half[static_cast<size_t>(y)] - truth) * (half[static_cast<size_t>(y)] - truth);
								eBox += (box - truth) * (box - truth);
								++count;
							}
						}
						Assert::AreEqual(expectedCount, count, L"interior comparison sample count must match tile interior");
						gainSum += 10.0 * std::log10(eBox / (std::max)(1e-20, eInv));
					}
					char line[160];
					snprintf(line, sizeof(line), "%s %s: accepted %d of 4 tiles, right kernel %d, gain over a 2x2 average %.1f dB\n",
						clip, file, accepted, right, accepted ? gainSum / accepted : 0.0);
					Logger::WriteMessage(line);
					Assert::AreEqual(accepted, right, L"every accepted tile names the right kernel");
					Assert::IsTrue(accepted >= 2, L"most tiles decide");
					Assert::IsTrue(gainSum / (std::max)(1, accepted) > 6.0, L"the inverse is much closer to the decode");
					++checked;
				}
			}
			Assert::IsTrue(checked > 0, L"material found");
			Assert::AreEqual(expectedChecked, checked, L"every clip and kernel case in kClips must be decoded and verified");
		}

		TEST_METHOD(FloorCodesFromStepAndFindEnforcePublicApiContracts)
		{
			const double fNeg = KernelInverse::FloorCodesFromStep(-5.0, 10);
			const double fZero = KernelInverse::FloorCodesFromStep(0.0, 10);
			const double fHalf = KernelInverse::FloorCodesFromStep(0.5, 10);
			const double fOne = KernelInverse::FloorCodesFromStep(1.0, 10);
			const double fFour = KernelInverse::FloorCodesFromStep(4.0, 10);
			const double fSixteen = KernelInverse::FloorCodesFromStep(16.0, 10);
			const double fNan = KernelInverse::FloorCodesFromStep(std::numeric_limits<double>::quiet_NaN(), 10);

			const double unitFloor = 1.2 * 1.0 / std::sqrt(12.0) + 0.05;
			Assert::AreEqual(unitFloor, fNeg, 1e-12);
			Assert::AreEqual(unitFloor, fZero, 1e-12);
			Assert::AreEqual(unitFloor, fHalf, 1e-12);
			Assert::AreEqual(unitFloor, fOne, 1e-12);
			Assert::AreEqual(unitFloor, fNan, 1e-12);
			Assert::AreEqual(1.2 * 4.0 / std::sqrt(12.0) + 0.05, fFour, 1e-12);
			Assert::AreEqual(1.2 * 16.0 / std::sqrt(12.0) + 0.05, fSixteen, 1e-12);
			Assert::IsTrue(fOne < fFour && fFour < fSixteen);
			Assert::AreEqual(KernelInverse::FloorCodes(8.0, 10), fFour, 1e-12);

			const char* const expectedNames[7] = {
				"bicubic C0.5 (Catmull-Rom)",
				"bicubic C0.6",
				"bicubic C0.75",
				"lanczos2",
				"lanczos3",
				"lanczos4",
				"bilinear"
			};
			Assert::AreEqual(static_cast<size_t>(7), KernelInverse::Candidates().size());
			for (int i = 0; i < 7; ++i)
				Assert::AreEqual(i, KernelInverse::Find(expectedNames[i]));

			Assert::AreEqual(-1, KernelInverse::Find(std::string()));
			Assert::AreEqual(-1, KernelInverse::Find("Bicubic C0.6"));
			Assert::AreEqual(-1, KernelInverse::Find("mitchell"));
			Assert::AreEqual(-1, KernelInverse::Find("b-spline"));
			Assert::AreEqual(-1, KernelInverse::Find("hermite"));
		}

		TEST_METHOD(FitTileAndAcceptEnforceEdgeGuardsAndEightBitCodeScaling)
		{
			const int m = 96, n = 2 * m;
			const double floor10 = KernelInverse::FloorCodes(10.0, 10);
			const double floor8 = KernelInverse::FloorCodes(8.0, 8);

			const std::vector<float> sampleTile(static_cast<size_t>(n) * n, 0.4f);
			const KernelInverse::TileFit nullFit = KernelInverse::FitTile(nullptr, n, n, 1023);
			Assert::AreEqual(-1, nullFit.best);
			Assert::IsFalse(KernelInverse::Accept(nullFit, floor10));

			const std::vector<float> tinyTile(15u * 15u, 0.4f);
			const KernelInverse::TileFit tinyFit = KernelInverse::FitTile(tinyTile.data(), 15, 15, 1023);
			Assert::AreEqual(-1, tinyFit.best);
			Assert::IsFalse(KernelInverse::Accept(tinyFit, floor10));

			const KernelInverse::TileFit badStride = KernelInverse::FitTile(sampleTile.data(), n, n - 1, 1023);
			Assert::AreEqual(-1, badStride.best);
			Assert::IsFalse(KernelInverse::Accept(badStride, floor10));

			const KernelInverse::TileFit zeroMax = KernelInverse::FitTile(sampleTile.data(), n, n, 0);
			Assert::AreEqual(-1, zeroMax.best);
			Assert::IsFalse(KernelInverse::Accept(zeroMax, floor10));

			const int l3Idx = KernelInverse::Find("lanczos3");
			Assert::IsTrue(l3Idx >= 0);
			std::vector<float> up8 = Upscale(KernelInverse::Candidates()[static_cast<size_t>(l3Idx)], Texture(m, 313u), m);
			for (float& v : up8)
				v = std::round(v * 255.0f) / 255.0f;
			const KernelInverse::TileFit fit8 = KernelInverse::FitTile(up8.data(), n, n, 255);
			Assert::AreEqual(l3Idx, fit8.best);
			Assert::IsTrue(KernelInverse::Accept(fit8, floor8));

			// Accept boundary and invalid-parameter guards.
			KernelInverse::TileFit synth;
			synth.best = -1;
			synth.bestResidual = 0.20;
			synth.secondResidual = 0.80;
			Assert::IsFalse(KernelInverse::Accept(synth, 0.40, 1.1));

			synth.best = 4;
			Assert::IsFalse(KernelInverse::Accept(synth, 0.0, 1.1));
			Assert::IsFalse(KernelInverse::Accept(synth, -0.5, 1.1));
			Assert::IsFalse(KernelInverse::Accept(synth, std::numeric_limits<double>::quiet_NaN(), 1.1));
			Assert::IsFalse(KernelInverse::Accept(synth, 0.40, 1.0));

			KernelInverse::TileFit zeroTie;
			zeroTie.best = 0;
			zeroTie.bestResidual = 0.0;
			zeroTie.secondResidual = 0.0;
			Assert::IsFalse(KernelInverse::Accept(zeroTie, 0.40, 1.1));

			KernelInverse::TileFit marginEdge;
			marginEdge.best = 4;
			marginEdge.bestResidual = 0.38;
			marginEdge.secondResidual = 0.38 * 1.099;
			Assert::IsFalse(KernelInverse::Accept(marginEdge, 0.40, 1.1), L"below 1.1x margin must be rejected");

			marginEdge.secondResidual = 0.38 * 1.101;
			Assert::IsTrue(KernelInverse::Accept(marginEdge, 0.40, 1.1), L"above 1.1x margin and above floor must be accepted");
		}

		TEST_METHOD(AdversarialNonCandidateAndMisalignedUpscalesAreRejected)
		{
			const int m = 96, n = 2 * m;
			const double floor10 = KernelInverse::FloorCodes(10.0, 10);
			const double pi = 3.14159265358979323846;

			auto cubicWeight = [](double B, double C, double x) -> double {
				x = std::fabs(x);
				if (x < 1.0)
					return ((12.0 - 9.0 * B - 6.0 * C) * x * x * x + (-18.0 + 12.0 * B + 6.0 * C) * x * x + (6.0 - 2.0 * B)) / 6.0;
				if (x < 2.0)
					return ((-B - 6.0 * C) * x * x * x + (6.0 * B + 30.0 * C) * x * x + (-12.0 * B - 48.0 * C) * x + (8.0 * B + 24.0 * C)) / 6.0;
				return 0.0;
			};
			auto lanczos3Weight = [pi](double x) -> double {
				x = std::fabs(x);
				if (x < 1e-12)
					return 1.0;
				if (x >= 3.0)
					return 0.0;
				return (std::sin(pi * x) / (pi * x)) * (std::sin(pi * x / 3.0) / (pi * x / 3.0));
			};
			auto upscaleWith = [](const std::vector<float>& src, int dimM, int radius, auto fn) -> std::vector<float> {
				const int dimN = 2 * dimM;
				const int first = -radius - 1;
				const int taps = 2 * radius + 3;
				std::vector<float> phase[2];
				for (int p = 0; p < 2; ++p)
				{
					const double s = (p == 0) ? -0.25 : 0.25;
					std::vector<double> w(static_cast<size_t>(taps));
					double sum = 0.0;
					for (int t = 0; t < taps; ++t)
					{
						w[static_cast<size_t>(t)] = fn(s - (first + t));
						sum += w[static_cast<size_t>(t)];
					}
					phase[p].resize(static_cast<size_t>(taps));
					for (int t = 0; t < taps; ++t)
						phase[p][static_cast<size_t>(t)] = static_cast<float>(w[static_cast<size_t>(t)] / sum);
				}
				auto line = [&](const float* in, float* out) {
					for (int i = 0; i < dimM; ++i)
						for (int p = 0; p < 2; ++p)
						{
							double acc = 0.0;
							for (int t = 0; t < taps; ++t)
							{
								const int k = (std::min)(dimM - 1, (std::max)(0, i + first + t));
								acc += phase[p][static_cast<size_t>(t)] * in[k];
							}
							out[2 * i + p] = static_cast<float>(acc);
						}
				};
				std::vector<float> rows(static_cast<size_t>(dimM) * dimN), out(static_cast<size_t>(dimN) * dimN);
				std::vector<float> colIn(static_cast<size_t>(dimM)), colOut(static_cast<size_t>(dimN));
				for (int y = 0; y < dimM; ++y)
					line(&src[static_cast<size_t>(y) * dimM], &rows[static_cast<size_t>(y) * dimN]);
				for (int x = 0; x < dimN; ++x)
				{
					for (int y = 0; y < dimM; ++y) colIn[static_cast<size_t>(y)] = rows[static_cast<size_t>(y) * dimN + x];
					line(colIn.data(), colOut.data());
					for (int y = 0; y < dimN; ++y) out[static_cast<size_t>(y) * dimN + x] = colOut[static_cast<size_t>(y)];
				}
				for (float& v : out)
					v = std::round(v * 1023.0f) / 1023.0f;
				return out;
			};

			const std::vector<float> src = Texture(m, 515u);
			const std::vector<float> bspline = upscaleWith(src, m, 2, [&](double x) { return cubicWeight(1.0, 0.0, x); });
			const std::vector<float> mitchell = upscaleWith(src, m, 2, [&](double x) { return cubicWeight(1.0 / 3.0, 1.0 / 3.0, x); });
			const std::vector<float> hermite = upscaleWith(src, m, 2, [&](double x) { return cubicWeight(0.0, 0.0, x); });
			const std::vector<float> l3Control = upscaleWith(src, m, 3, lanczos3Weight);

			// 1-px odd-shifted Lanczos-3 (breaks 2x even/odd phase alignment).
			std::vector<float> l3OddShift(static_cast<size_t>(n) * n);
			for (int y = 0; y < n; ++y)
				for (int x = 0; x < n; ++x)
					l3OddShift[static_cast<size_t>(y) * n + x] =
						l3Control[static_cast<size_t>((std::min)(n - 1, y + 1)) * n + (std::min)(n - 1, x + 1)];

			// 64-px black letterbox bar straddling top of Lanczos-3 active picture.
			std::vector<float> l3Letterbox = l3Control;
			for (int y = 0; y < 64; ++y)
				for (int x = 0; x < n; ++x)
					l3Letterbox[static_cast<size_t>(y) * n + x] = 0.0f;

			Assert::IsFalse(KernelInverse::Accept(KernelInverse::FitTile(bspline.data(), n, n), floor10), L"B-spline (1,0) must be rejected");
			Assert::IsFalse(KernelInverse::Accept(KernelInverse::FitTile(mitchell.data(), n, n), floor10), L"Mitchell (1/3,1/3) must be rejected");
			Assert::IsFalse(KernelInverse::Accept(KernelInverse::FitTile(hermite.data(), n, n), floor10), L"Hermite (0,0) must be rejected");
			Assert::IsFalse(KernelInverse::Accept(KernelInverse::FitTile(l3OddShift.data(), n, n), floor10), L"1-px odd-shifted Lanczos-3 must be rejected");
			Assert::IsFalse(KernelInverse::Accept(KernelInverse::FitTile(l3Letterbox.data(), n, n), floor10), L"64-px letterbox + Lanczos-3 must be rejected");

			// Paired positive control: centered active-picture Lanczos-3 is accepted and identified.
			const KernelInverse::TileFit controlFit = KernelInverse::FitTile(l3Control.data(), n, n);
			Assert::IsTrue(KernelInverse::Accept(controlFit, floor10), L"centered active-picture Lanczos-3 positive control must be accepted");
			Assert::AreEqual(KernelInverse::Find("lanczos3"), controlFit.best);
		}
	};
}
