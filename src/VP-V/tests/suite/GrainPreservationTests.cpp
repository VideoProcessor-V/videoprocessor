#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/tests/support/GrainReferenceModel.h>

#include <VP-V/core/vprenderer/GrainPreserve.h>
#include <VP-V/modules/motion/consumers/InterpolationPolicy.h>
#include <VP-V/modules/colour/VpvRenderParameters.h>
#include <vprenderer/LibplaceboRenderParameters.h>
#include <ConfigFile.h>
#include <RendererProfileConfig.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/support/DebandSharedProductsRig.h>
#include <libplacebo/dispatch.h>
#include <limits>
#include <sstream>

#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// Film grain (owner 2026-10-17: never averaged or interpolated away; the goal is a
// faithful image with detail as if it were max-bitrate RGB). CPU reference-model
// tests of each fixed stage (GrainReferenceModel.h mirrors the shaders): a panning
// texture at fractional motion with fresh grain on every frame, sigma 0.5 / 1 / 2 / 4
// codes, white and soft. Pass: grain RMS within +-5 % of the source at every output
// frame, and no more frame-to-frame grain sharing than a hold (docs/audit/
// grain-audit-2026-10-17.md). The legacy switches reproduce the old maths.
namespace GrainPreservationTest
{
	using namespace GrainModel;

	constexpr int kW = 160, kH = 128, kMargin = 24;
	constexpr double kSigmas[] = { 0.5, 1.0, 2.0, 4.0 };
	const Motion kPan = { 3.3, 1.7 };   // fractional source pixels per source frame

	// A gentle picture (10-bit codes) whose own high band is small next to the grain:
	// the block gain matches the high band's total energy, so a strongly textured
	// block keeps its texture and the grain in it nearer Catmull-Rom's level (the
	// texture is not over-sharpened to make up for it).
	inline double Texture(double x, double y)
	{
		return 512.0 + 32.0 * std::sin(6.283185307 * x / 211.0) + 32.0 * std::sin(6.283185307 * y / 241.0 + 1.0);
	}

	inline Image TextureAt(double shift)
	{
		Image t(kW, kH);
		for (int y = 0; y < kH; ++y)
			for (int x = 0; x < kW; ++x)
				t.at(x, y) = Texture(x + 0.5 - shift * kPan.vx, y + 0.5 - shift * kPan.vy);
		return t;
	}

	struct Sequence
	{
		std::vector<Image> frames, grains;
	};

	inline Sequence MakeSequence(int count, double sigma, bool soft, unsigned seed)
	{
		std::mt19937 rng(seed);
		Sequence s;
		for (int k = 0; k < count; ++k)
		{
			s.grains.push_back(Grain(kW, kH, sigma, soft, rng));
			s.frames.push_back(TextureAt(k) + s.grains.back());
		}
		return s;
	}

	// Output n of a source at sourceHz on a display at displayHz: position n * ratio.
	struct Output
	{
		Image grain;      // the output minus the true picture at its position
		double position;  // in source frames
	};

	inline std::vector<Output> Run(const Sequence& s, double ratio, int outputs, bool preserve)
	{
		std::vector<Output> out;
		for (int n = 0; n < outputs; ++n)
		{
			const double x = n * ratio;
			const int m = static_cast<int>(std::floor(x + 1e-9));
			const double t = x - m;
			Image o = t < 1e-6 ? s.frames[m] :
				(preserve ? InterpolatePreserve(s.frames[m], s.frames[m + 1], t, kPan) : InterpolateBlend(s.frames[m], s.frames[m + 1], t, kPan));
			out.push_back({ o - TextureAt(x), x });
		}
		return out;
	}

	// Lag-1 correlation of consecutive outputs' grain, the earlier one carried to the
	// later one's position (Catmull-Rom along the pan).
	inline std::vector<double> Lag1(const std::vector<Output>& outputs)
	{
		std::vector<double> c;
		for (size_t n = 0; n + 1 < outputs.size(); ++n)
		{
			const double d = outputs[n + 1].position - outputs[n].position;
			c.push_back(Corr(Warp(outputs[n].grain, d * kPan.vx, d * kPan.vy, true), outputs[n + 1].grain, kMargin));
		}
		return c;
	}

	// A hold at the same cadence: consecutive outputs showing the same source frame.
	inline int HoldRepeats(double ratio, int outputs)
	{
		int repeats = 0;
		for (int n = 0; n + 1 < outputs; ++n)
			repeats += static_cast<int>(std::floor(n * ratio + 1e-9)) == static_cast<int>(std::floor((n + 1) * ratio + 1e-9));
		return repeats;
	}

	inline std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	inline Image Blur(const Image& img, double sigma)
	{
		const int r = static_cast<int>(std::ceil(3.0 * sigma));
		std::vector<double> k(2 * r + 1);
		double sum = 0.0;
		for (int i = -r; i <= r; ++i) sum += k[i + r] = std::exp(-0.5 * i * i / (sigma * sigma));
		Image t(img.w, img.h), o(img.w, img.h);
		for (int y = 0; y < img.h; ++y)
			for (int x = 0; x < img.w; ++x)
			{
				double acc = 0.0;
				for (int i = -r; i <= r; ++i) acc += k[i + r] / sum * img.get(x + i, y);
				t.at(x, y) = acc;
			}
		for (int y = 0; y < img.h; ++y)
			for (int x = 0; x < img.w; ++x)
			{
				double acc = 0.0;
				for (int i = -r; i <= r; ++i) acc += k[i + r] / sum * t.get(x, y + i);
				o.at(x, y) = acc;
			}
		return o;
	}

	TEST_CLASS(GrainPreservationTests)
	{
	public:
		// interpolation_grain preserve: every synthesised frame of a 50p-on-60 Hz and a
		// 24p-on-60 Hz cadence carries the source's grain RMS within +-5 %; blend (the
		// legacy path) carries about half at mid phases (the audit's finding).
		TEST_METHOD(InterpolatorPreserveKeepsGrainRmsAtEveryPhase)
		{
			for (bool soft : { false, true })
				for (double sigma : kSigmas)
				{
					const Sequence s = MakeSequence(8, sigma, soft, 101u + static_cast<unsigned>(sigma * 8) + (soft ? 1000u : 0u));
					for (double ratio : { 50.0 / 60.0, 24.0 / 60.0 })
					{
						const int outputs = ratio > 0.5 ? 7 : 11;
						const std::vector<Output> preserve = Run(s, ratio, outputs, true);
						const std::vector<Output> blend = Run(s, ratio, outputs, false);
						double worstBlend = 1.0;
						for (int n = 0; n < outputs; ++n)
						{
							const int m = static_cast<int>(std::floor(preserve[n].position + 1e-9));
							const double source = Rms(s.grains[m], kMargin);
							const double r = Rms(preserve[n].grain, kMargin) / source;
							char text[200];
							snprintf(text, sizeof(text), "%s sigma %.1f ratio %.3f output %d (t %.3f): preserve %.3f blend %.3f",
								soft ? "soft" : "white", sigma, ratio, n, preserve[n].position - m, r,
								Rms(blend[n].grain, kMargin) / source);
							Logger::WriteMessage(text);
							Assert::IsTrue(r > 0.95 && r < 1.05, W(text).c_str());
							worstBlend = (std::min)(worstBlend, Rms(blend[n].grain, kMargin) / source);
						}
						Assert::IsTrue(worstBlend < 0.75, L"the legacy blend averages grain away (audit: about 0.5x)");
					}
				}
		}

		// No more frame-to-frame grain sharing than a hold: per 50p-on-60 Hz cycle at most as
		// many near-duplicate pairs (correlation > 0.5) as the hold has repeats, and every
		// other pair below 0.10 (the legacy blend smears grain over consecutive outputs: up
		// to 0.55 on several pairs).
		TEST_METHOD(InterpolatorPreserveGrainNotSmearedAcrossFrames)
		{
			const double ratio = 50.0 / 60.0;
			const int outputs = 7;
			const int holdRepeats = HoldRepeats(ratio, outputs);
			Assert::AreEqual(1, holdRepeats, L"one repeat per 5:6 cycle");
			for (bool soft : { false, true })
				for (double sigma : kSigmas)
				{
					const Sequence s = MakeSequence(8, sigma, soft, 202u + static_cast<unsigned>(sigma * 8) + (soft ? 1000u : 0u));
					const std::vector<double> preserve = Lag1(Run(s, ratio, outputs, true));
					const std::vector<double> blend = Lag1(Run(s, ratio, outputs, false));
					int shared = 0, blendSmeared = 0;
					std::string text = std::string(soft ? "soft" : "white") + " sigma " + std::to_string(sigma) + " lag-1:";
					for (size_t i = 0; i < preserve.size(); ++i)
					{
						char v[64];
						snprintf(v, sizeof(v), " %.2f/%.2f", preserve[i], blend[i]);
						text += v;
						if (preserve[i] > 0.5) ++shared;
						else Assert::IsTrue(preserve[i] < 0.10, W(text).c_str());
						blendSmeared += blend[i] > 0.3 ? 1 : 0;
					}
					Logger::WriteMessage(text.c_str());
					Assert::IsTrue(shared <= holdRepeats, W(text).c_str());
					Assert::IsTrue(blendSmeared >= 2, L"the legacy blend shares grain over several pairs");
				}
		}

		// Where the occlusion forces the A sample alone (wb 0) the grain keeps the same
		// strength as next to it (the legacy blend: one frame's bilinear sample beside a
		// blend of two - patchy).
		TEST_METHOD(InterpolatorPreserveOcclusionKeepsGrainUniform)
		{
			for (bool soft : { false, true })
				for (double sigma : kSigmas)
				{
					const Sequence s = MakeSequence(2, sigma, soft, 303u + static_cast<unsigned>(sigma * 8) + (soft ? 1000u : 0u));
					const std::function<bool(double, double)> leftOccluded = [](double lbx, double) { return lbx < kW / 2.0; };
					for (double t : { 0.3, 0.5, 0.75 })
					{
						const Image g = InterpolatePreserve(s.frames[0], s.frames[1], t, kPan, leftOccluded) - TextureAt(t);
						// Each half less 16 px at the frame edges and 8 px at the occlusion edge.
						const int half = kW / 2 - 24;
						Image left(half, kH - 32), right(half, kH - 32);
						for (int y = 0; y < kH - 32; ++y)
							for (int x = 0; x < half; ++x)
							{
								left.at(x, y) = g.at(x + 16, y + 16);
								right.at(x, y) = g.at(x + kW / 2 + 8, y + 16);
							}
						const double source = Rms(s.grains[0], kMargin);
						const double l = Rms(left, 0) / source, r = Rms(right, 0) / source;
						char text[160];
						snprintf(text, sizeof(text), "%s sigma %.1f t %.2f: occluded half %.3f, other half %.3f", soft ? "soft" : "white", sigma, t, l, r);
						Logger::WriteMessage(text);
						Assert::IsTrue(l > 0.95 && l < 1.05 && r > 0.95 && r < 1.05, W(text).c_str());
						Assert::IsTrue(std::fabs(l - r) < 0.05, W(text).c_str());
						if (std::fabs(t - 0.5) < 1e-9)
						{
							auto occludedBlendLocal = [&](const Image& a, const Image& b) {
								Image out(a.w, a.h);
								for (int py = 0; py < a.h; ++py)
									for (int px = 0; px < a.w; ++px)
									{
										const double cx = px + 0.5, cy = py + 0.5;
										const double lax = cx - t * kPan.vx, lay = cy - t * kPan.vy;
										const double lbx = cx + (1.0 - t) * kPan.vx, lby = cy + (1.0 - t) * kPan.vy;
										const double wb = leftOccluded(lbx, lby) ? 0.0 : t;
										out.at(px, py) = Bilinear(a, lax, lay) * (1.0 - wb) + Bilinear(b, lbx, lby) * wb;
									}
								return out;
							};
							const Image gb = occludedBlendLocal(s.frames[0], s.frames[1]) - TextureAt(t);
							Image lbImg(half, kH - 32), rbImg(half, kH - 32);
							for (int y = 0; y < kH - 32; ++y)
								for (int x = 0; x < half; ++x)
								{
									lbImg.at(x, y) = gb.at(x + 16, y + 16);
									rbImg.at(x, y) = gb.at(x + kW / 2 + 8, y + 16);
								}
							const double lBlend = Rms(lbImg, 0) / source;
							const double rBlend = Rms(rbImg, 0) / source;
							Assert::IsTrue(rBlend < 0.72 && (lBlend - rBlend) > 0.15,
								L"Negative control: naive linear midpoint blend drops grain RMS and creates a patchy occlusion seam");
						}
					}
				}
		}

		// A whole-pixel position with the same content in A and B (B = A moved by the
		// vector) gives A back exactly: the energy target and the high band are the same
		// numbers, the gain exactly 1.
		TEST_METHOD(InterpolatorPreserveIsExactAtWholePixelPositions)
		{
			std::mt19937 rng(404u);
			const Image grain = Grain(kW + 64, kH + 64, 2.0, false, rng);
			const Motion v = { 16.0, 8.0 };
			Image a(kW, kH), b(kW, kH);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					a.at(x, y) = Texture(x + 0.5, y + 0.5) + grain.at(x + 32, y + 32);
					b.at(x, y) = Texture(x + 0.5 - v.vx, y + 0.5 - v.vy) + grain.at(x + 32 - 16, y + 32 - 8);
				}
			for (double t : { 0.25, 0.5, 0.75 })
			{
				Image gain;
				const Image o = InterpolatePreserve(a, b, t, v, nullptr, &gain);
				const int sx = static_cast<int>(v.vx * t), sy = static_cast<int>(v.vy * t);
				// Blocks clear of the frame edges by the low band's radius (there A's and B's
				// clamped low bands differ, and the block's gain with them).
				double worst = 0.0;
				for (int y = 32; y < kH - 32; ++y)
					for (int x = 32; x < kW - 48; ++x)
						worst = (std::max)(worst, std::fabs(o.at(x, y) - a.get(x - sx, y - sy)));
				Assert::IsTrue(worst < 1e-6, (L"exact at t = " + std::to_wstring(t) + L": " + std::to_wstring(worst)).c_str());
			}
		}

		// interpolation_grain blend is the established maths: (1 - t) A(p - t v) + t B(p + (1 - t) v),
		// bilinear; on fresh white grain at a whole-pixel shift sqrt((1 - t)^2 + t^2) of the grain.
		TEST_METHOD(InterpolatorBlendIsTheLegacyMaths)
		{
			std::mt19937 rng(505u);
			const Image a = Grain(kW, kH, 1.0, false, rng), b = Grain(kW, kH, 1.0, false, rng);
			for (double t : { 0.25, 0.5 })
			{
				const Motion v = { 4.0 / t, 0.0 };   // whole-pixel shifts at this t
				const Image o = InterpolateBlend(a, b, t, v);
				for (int y = 30; y < 40; ++y)
					for (int x = 40; x < 60; ++x)
					{
						const double expected = (1.0 - t) * a.get(x - 4, y) + t * b.get(x + static_cast<int>(std::lround((1.0 - t) * v.vx)), y);
						Assert::AreEqual(expected, o.at(x, y), 1e-9);
					}
				const double r = Rms(o, kMargin);
				Assert::AreEqual(std::sqrt((1.0 - t) * (1.0 - t) + t * t), r, 0.03);
			}
			Assert::IsTrue(InterpolationPolicy::ParseGrain("blend") == InterpolationPolicy::Grain::Blend);
			Assert::IsTrue(InterpolationPolicy::ParseGrain("preserve") == InterpolationPolicy::Grain::Preserve);
			Assert::IsTrue(InterpolationPolicy::ParseGrain("") == InterpolationPolicy::Grain::Preserve, L"the faithful default");
			Assert::AreEqual("preserve", InterpolationPolicy::Name(InterpolationPolicy::Grain::Preserve));
		}

		// dejudder_source_warp_filter catmull: more of the grain than the hardware's bilinear at
		// every fractional shift; soft (film-like) grain >= 0.92x, white >= 0.68x (Catmull-Rom's
		// own response at Nyquist; the +-5 % target needs the interpolator's energy-matched high
		// band - not part of this switch). bilinear is the established maths. A warp of one
		// frame shares that frame's grain with its neighbours exactly as a hold does.
		TEST_METHOD(SourceWarpCatmullKeepsMoreGrainThanBilinear)
		{
			for (bool soft : { false, true })
				for (double sigma : kSigmas)
				{
					std::mt19937 rng(606u + static_cast<unsigned>(sigma * 8) + (soft ? 1000u : 0u));
					const Image g = Grain(kW, kH, sigma, soft, rng);
					const double source = Rms(g, kMargin);
					for (double shift : { 0.25, 0.5, 0.75, 1.3 })
					{
						const double c = Rms(Warp(g, shift, 0.6 * shift, true), kMargin) / source;
						const double b = Rms(Warp(g, shift, 0.6 * shift, false), kMargin) / source;
						char text[160];
						snprintf(text, sizeof(text), "%s sigma %.1f shift %.2f: catmull %.3f bilinear %.3f", soft ? "soft" : "white", sigma, shift, c, b);
						Logger::WriteMessage(text);
						Assert::IsTrue(c > b + 0.05, W(text).c_str());
						Assert::IsTrue(c >= (soft ? 0.92 : 0.68) && c < 1.05, W(text).c_str());
					}
					// Whole pixels: both filters give the source back.
					const Image whole = Warp(g, 2.0, 1.0, true), wholeB = Warp(g, 2.0, 1.0, false);
					for (int y = 10; y < 20; ++y)
						for (int x = 10; x < 20; ++x)
						{
							Assert::AreEqual(g.at(x - 2, y - 1), whole.at(x, y), 1e-9);
							Assert::AreEqual(g.at(x - 2, y - 1), wholeB.at(x, y), 1e-9);
						}
				}
		}

		// residual_stabilise_grain_guard: blocks the grain term marks as grain pass this
		// frame's residual through - the output's grain is the source's plus its own CNN /
		// SSIM boost, every frame, no frame-to-frame sharing; the legacy one-pole (alpha
		// 1/3, bilinear previous residual) keeps 0.83-0.90x and correlates frames.
		TEST_METHOD(ResidualStabiliseGuardLeavesGrainBlocks)
		{
			for (bool soft : { false, true })
				for (double sigma : kSigmas)
					for (double share : { 0.2, 0.4 })
					{
						std::mt19937 rng(707u + static_cast<unsigned>(sigma * 8) + (soft ? 1000u : 0u));
						Image prevLegacy, prevGuard, lastLegacyOut, lastGuardOut, lastOff;
						double offSum = 0.0, legacySum = 0.0, guardSum = 0.0, legacyCorr = 0.0, guardCorr = 0.0;
						double resLegacyCorrSum = 0.0, resGuardCorrSum = 0.0;
						int counted = 0;
						for (int f = 0; f < 16; ++f)
						{
							const Image g = Grain(kW, kH, sigma, soft, rng);
							Image r = g - Blur(g, 1.0);
							for (double& x : r.v) x *= share;   // the residual: this frame's own high-band boost
							const Motion v = kPan;
							const Image legacy = f == 0 ? r : StabiliseLegacy(r, prevLegacy, v);
							const Image guard = f == 0 ? r : StabiliseGuard(r, prevGuard, v, 0.4, 0.4, 0.0);   // g at the grain floor
							if (f >= 6)
							{
								resLegacyCorrSum += Corr(Warp(prevLegacy, v.vx, v.vy, false), legacy, kMargin);
								resGuardCorrSum += Corr(Warp(prevGuard, v.vx, v.vy, false), guard, kMargin);
							}
							prevLegacy = legacy;
							prevGuard = guard;
							const Image off = g + r, outLegacy = g + legacy, outGuard = g + guard;
							if (f >= 6)
							{
								offSum += Rms(off, kMargin);
								legacySum += Rms(outLegacy, kMargin);
								guardSum += Rms(outGuard, kMargin);
								legacyCorr += Corr(Warp(lastLegacyOut, v.vx, v.vy, true), outLegacy, kMargin);
								guardCorr += Corr(Warp(lastGuardOut, v.vx, v.vy, true), outGuard, kMargin);
								++counted;
							}
							lastLegacyOut = outLegacy;
							lastGuardOut = outGuard;
						}
						const double legacy = legacySum / offSum, guard = guardSum / offSum;
						char text[200];
						snprintf(text, sizeof(text), "%s sigma %.1f share %.1f: legacy %.3f (lag-1 %.2f), guard %.3f (lag-1 %.2f)",
							soft ? "soft" : "white", sigma, share, legacy, legacyCorr / counted, guard, guardCorr / counted);
						Logger::WriteMessage(text);
						Assert::IsTrue(guard > 0.995 && guard < 1.005, W(text).c_str());
						Assert::IsTrue(guardCorr / counted < 0.05, W(text).c_str());
						Assert::IsTrue(legacy < 0.97, L"the legacy hold averages part of the grain (audit: 0.83-0.90x)");
						Assert::IsTrue(legacyCorr / counted > guardCorr / counted + 0.01, W(text).c_str());
						const double resLegacyCorr = resLegacyCorrSum / counted;
						const double resGuardCorr = resGuardCorrSum / counted;
						Assert::IsTrue(std::fabs(resLegacyCorr) > 0.32 && std::fabs(resLegacyCorr) > std::fabs(resGuardCorr) + 0.25, W(text).c_str());
					}
		}

		// The guard's other two parts: a clean block (grain term 1) is still held, with the
		// held change at most the coding-noise limit; the previous residual is read by
		// texel, not bilinear; and the legacy formula is mix(bilinear prev, r, 1/3).
		TEST_METHOD(ResidualStabiliseGuardClampsToTheCodingNoise)
		{
			std::mt19937 rng(808u);
			const Image prev = Grain(kW, kH, 3.0, false, rng), r = Grain(kW, kH, 3.0, false, rng);
			const Motion v = { 2.4, 1.6 };
			const double limit = GrainPreserve::CodingNoiseCodes(0.5);
			const Image guard = StabiliseGuard(r, prev, v, 1.0, 0.4, limit);
			const Image unclamped = StabiliseGuard(r, prev, v, 1.0, 0.4, 0.0);
			const Image legacy = StabiliseLegacy(r, prev, v);
			int clamped = 0;
			for (int y = 8; y < kH - 8; ++y)
				for (int x = 8; x < kW - 8; ++x)
				{
					Assert::IsTrue(std::fabs(guard.at(x, y) - r.at(x, y)) <= limit + 1e-12);
					clamped += std::fabs(unclamped.at(x, y) - r.at(x, y)) > limit;
					const double rp = prev.get(static_cast<int>(std::floor(x + 0.5 - v.vx)), static_cast<int>(std::floor(y + 0.5 - v.vy)));
					Assert::AreEqual(rp + (r.at(x, y) - rp) / 3.0, unclamped.at(x, y), 1e-9, L"texel fetch, alpha 1/3");
					const double rb = Bilinear(prev, x + 0.5 - v.vx, y + 0.5 - v.vy);
					Assert::AreEqual(rb + (r.at(x, y) - rb) / 3.0, legacy.at(x, y), 1e-9, L"the legacy one-pole");
				}
			Assert::IsTrue(clamped > 100, L"the limit binds on large held changes");
			Assert::AreEqual(0.5, GrainPreserve::CodingNoiseCodes(1.0), 1e-12);
			Assert::AreEqual(3.0, GrainPreserve::CodingNoiseCodes(0.0), 1e-12);
			Assert::AreEqual(3.0, GrainPreserve::CodingNoiseCodes(-1.0), 1e-12);
		}

		// deband_vp_grain_guard: VpDebander without vectors keeps grain of 0.5 code and more
		// (white and soft) at 0.95x or more at the default threshold (1.5 codes) and at the
		// low-bitrate maximum (3 codes), in 8-bit content and in the GPU test's 10-bit
		// picture (8-bit-in-10 thresholds 6 and 12 codes; soft 0.5-code grain kept 0.91x
		// on the GPU before the 2026-10-17 extremum test); banded gradients - 8-bit and
		// 10-bit steps, gentle, steep and diagonal, linear and radial - are debanded
		// exactly as by the Laplacian-only guard and as without a guard; off is the
		// established debander (0.5-0.6x of 0.5-code grain).
		TEST_METHOD(VpDebanderGuardKeepsGrainWithoutVectors)
		{
			auto check = [](const char* label, const Image& img, const Image& ramp, int margin, double thr, double radius, int depth, bool halfCode) {
				const double source = Rms(img - ramp, margin);
				const double lapMin = GrainPreserve::GuardLaplacianCodes(thr, depth);
				const double extMin = GrainPreserve::GuardExtremumCodes(thr, depth);
				const double guard = Rms(Deband(img, thr, radius, lapMin, extMin) - ramp, margin) / source;
				const double legacy = Rms(Deband(img, thr, radius, 0.0, 0.0) - ramp, margin) / source;
				char text[160];
				snprintf(text, sizeof(text), "%s threshold %.1f: guard %.3f legacy %.3f", label, thr, guard, legacy);
				Logger::WriteMessage(text);
				Assert::IsTrue(guard > 0.95 && guard < 1.05, W(text).c_str());
				if (halfCode) Assert::IsTrue(legacy < 0.8, W(text).c_str());
			};
			for (bool soft : { false, true })
				for (double sigma : kSigmas)
					for (double thr : { 1.5, 3.0 })
					{
						std::mt19937 rng(909u + static_cast<unsigned>(sigma * 8) + (soft ? 1000u : 0u));
						const Image g = Grain(kW, kH, sigma, soft, rng);
						Image img(kW, kH), ramp(kW, kH);
						for (int y = 0; y < kH; ++y)
							for (int x = 0; x < kW; ++x)
							{
								ramp.at(x, y) = 100.0 + 0.07 * x + 0.03 * y;
								img.at(x, y) = std::round(ramp.at(x, y) + g.at(x, y));   // 8-bit content
							}
						char label[64];
						snprintf(label, sizeof(label), "8-bit %s sigma %.1f", soft ? "soft" : "white", sigma);
						check(label, img, ramp, kMargin, thr, 16.0, 8, sigma == 0.5);
					}
			// LibplaceboLutParserTests VpDebanderKeepsGrainWithoutVectors' picture: 10-bit codes,
			// grain sigma8 x 4, the same seeds, radius 64 (1080 / 128 x 16, clamped).
			{
				const int w = 256, h = 128, margin = 24;
				Image ramp(w, h);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
						ramp.at(x, y) = 400.0 + 0.28 * x + 0.12 * y;
				for (double thr : { 6.0, 12.0 })
					for (bool soft : { false, true })
						for (double sigma8 : kSigmas)
						{
							std::mt19937 rng(61u + static_cast<unsigned>(sigma8 * 4) + (soft ? 100u : 0u));
							const Image g = Grain(w, h, sigma8 * 4.0, soft, rng);
							Image img(w, h);
							for (size_t i = 0; i < img.v.size(); ++i) img.v[i] = static_cast<double>(std::lround(ramp.v[i] + g.v[i]));
							char label[64];
							snprintf(label, sizeof(label), "10-bit %s grain %.1f 8-bit codes", soft ? "soft" : "white", sigma8);
							check(label, img, ramp, margin, thr, 64.0, 10, sigma8 == 0.5);
						}
			}
			// Bands: a quantised gradient loses the same error with and without the guard, and
			// the extremum test adds nothing to it (a quantised smooth gradient is monotone along
			// every line through a pixel): the output is the Laplacian-only guard's, exactly.
			auto bands = [](const char* label, const Image& ramp, const Image& banded, double thr, int depth, double radius, bool expectDebanded, bool sameAsLegacy) {
				const double before = Rms(banded - ramp, kMargin);
				const double lapMin = GrainPreserve::GuardLaplacianCodes(thr, depth);
				const Image legacyOut = Deband(banded, thr, radius, 0.0, 0.0);
				const Image lapOnly = Deband(banded, thr, radius, lapMin, 1e300);
				const Image guardOut = Deband(banded, thr, radius, lapMin, GrainPreserve::GuardExtremumCodes(thr, depth));
				const double legacy = Rms(legacyOut - ramp, kMargin), guard = Rms(guardOut - ramp, kMargin);
				char text[200];
				snprintf(text, sizeof(text), "%s: error %.3f -> legacy %.3f, guard %.3f", label, before, legacy, guard);
				Logger::WriteMessage(text);
				Assert::IsTrue(guardOut.v == lapOnly.v, (L"the extremum test leaves bands alone; " + W(text)).c_str());
				if (expectDebanded) Assert::IsTrue(legacy < 0.75 * before, W(text).c_str());
				if (sameAsLegacy) Assert::AreEqual(legacy, guard, 0.01 * before, W(text).c_str());
			};
			for (double slope : { 1.0 / 32.0, 1.0 / 16.0, 1.0 / 8.0 })
			{
				Image ramp(kW, kH), banded(kW, kH);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
					{
						ramp.at(x, y) = 100.0 + slope * x;
						banded.at(x, y) = std::round(ramp.at(x, y));
					}
				char label[64];
				snprintf(label, sizeof(label), "8-bit band slope %.4f", slope);
				bands(label, ramp, banded, 1.5, 8, 16.0, true, true);
			}
			// 10-bit pictures at the 8-bit-in-10 threshold: 4-code (8-bit) and 1-code (10-bit)
			// steps, gentle to steep, along x and diagonal (1-code diagonal staircases have
			// Laplacians of 2 codes on most pixels: the level stays above them). 8-bit bands
			// narrower than 8 px are partly vetoed by the Laplacian share, as before the tune.
			for (int step : { 4, 1 })
				for (double slope : { 0.05, 0.125, 0.25, 0.5, 0.8 })
					for (double ySlope : { 0.0, 0.3, 1.0 })
					{
						Image ramp(kW, kH), banded(kW, kH);
						for (int y = 0; y < kH; ++y)
							for (int x = 0; x < kW; ++x)
							{
								ramp.at(x, y) = 400.0 + slope * x + ySlope * slope * y;
								banded.at(x, y) = step * std::round(ramp.at(x, y) / step);
							}
						char label[96];
						snprintf(label, sizeof(label), "10-bit band step %d slope %.3f x %.1f", step, slope, ySlope);
						bands(label, ramp, banded, 6.0, 10, 64.0, false, step == 1 || step / (slope * (1.0 + ySlope)) >= 8.0);
					}
			// A radial gradient (a vignette) in 8-bit steps: extrema only on its ridge lines.
			{
				Image ramp(kW, kH), banded(kW, kH);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
					{
						const double r = std::hypot(x - 0.37 * kW, y - 0.61 * kH);
						ramp.at(x, y) = 400.0 + 0.004 * r * r;
						banded.at(x, y) = 4.0 * std::round(ramp.at(x, y) / 4.0);
					}
				bands("10-bit radial band", ramp, banded, 6.0, 10, 64.0, false, true);
			}
			Assert::AreEqual(0.5, GrainPreserve::GuardLaplacianCodes(1.5, 8), 1e-12);
			Assert::AreEqual(0.5, GrainPreserve::GuardLaplacianCodes(3.0, 8), 1e-12, L"the bitrate allowance does not raise it");
			Assert::AreEqual(2.5, GrainPreserve::GuardLaplacianCodes(6.0, 10), 1e-12, L"10-bit codes: busy from 3 codes, off the integer");
			Assert::AreEqual(2.5, GrainPreserve::GuardLaplacianCodes(12.0, 10), 1e-12);
			Assert::AreEqual(0.5, GrainPreserve::GuardExtremumCodes(6.0, 10), 1e-12, L"half a 10-bit code");
			Assert::AreEqual(0.5, GrainPreserve::GuardExtremumCodes(12.0, 10), 1e-12, L"the bitrate allowance does not raise it");
			Assert::AreEqual(0.125, GrainPreserve::GuardExtremumCodes(1.5, 8), 1e-12);
		}

		// deband_vp_grain_guard on = the grain split (hunt 2 07-scaling H1): VpDebander without
		// vectors keeps grain of 0.5-4 8-bit codes, white and soft, within +-5 % at the default
		// threshold and at the low-bitrate maximum, in 8-bit content and in the GPU test's 10-bit
		// picture, with no veto at all (the residual passes, the low band is debanded).
		TEST_METHOD(VpDebanderSplitKeepsGrain)
		{
			auto check = [](const char* label, const Image& img, const Image& ramp, int margin, double thr, double radius, bool subThresholdGrain) {
				const double source = Rms(img - ramp, margin);
				const double split = Rms(DebandSplit(img, thr, radius) - ramp, margin) / source;
				const double legacy = Rms(Deband(img, thr, radius, 0.0, 0.0) - ramp, margin) / source;
				char text[160];
				snprintf(text, sizeof(text), "%s threshold %.1f: split %.3f legacy %.3f", label, thr, split, legacy);
				Logger::WriteMessage(text);
				Assert::IsTrue(split > 0.95 && split < 1.05, W(text).c_str());
				if (subThresholdGrain)
					Assert::IsTrue(split > legacy * 1.15 && legacy < 0.85, W(text).c_str());
			};
			for (bool soft : { false, true })
				for (double sigma : kSigmas)
					for (double thr : { 1.5, 3.0 })
					{
						std::mt19937 rng(909u + static_cast<unsigned>(sigma * 8) + (soft ? 1000u : 0u));
						const Image g = Grain(kW, kH, sigma, soft, rng);
						Image img(kW, kH), ramp(kW, kH);
						for (int y = 0; y < kH; ++y)
							for (int x = 0; x < kW; ++x)
							{
								ramp.at(x, y) = 100.0 + 0.07 * x + 0.03 * y;
								img.at(x, y) = std::round(ramp.at(x, y) + g.at(x, y));   // 8-bit content
							}
						char label[64];
						snprintf(label, sizeof(label), "8-bit %s sigma %.1f", soft ? "soft" : "white", sigma);
						check(label, img, ramp, kMargin, thr, 16.0, sigma == 0.5 || (sigma <= 1.0 && thr >= 3.0));
					}
			const int w = 256, h = 128, margin = 24;
			Image ramp(w, h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					ramp.at(x, y) = 400.0 + 0.28 * x + 0.12 * y;
			for (double thr : { 6.0, 12.0 })
				for (bool soft : { false, true })
					for (double sigma8 : kSigmas)
					{
						std::mt19937 rng(61u + static_cast<unsigned>(sigma8 * 4) + (soft ? 100u : 0u));
						const Image g = Grain(w, h, sigma8 * 4.0, soft, rng);
						Image img(w, h);
						for (size_t i = 0; i < img.v.size(); ++i) img.v[i] = static_cast<double>(std::lround(ramp.v[i] + g.v[i]));
						char label[64];
						snprintf(label, sizeof(label), "10-bit %s grain %.1f 8-bit codes", soft ? "soft" : "white", sigma8);
						check(label, img, ramp, margin, thr, 64.0, sigma8 == 0.5 || (sigma8 <= 1.0 && thr >= 12.0));
					}
		}

		// The H1 scenario: coded banding that kept some noise (a dithered master at a low
		// bitrate). 8-bit steps in a 10-bit signal, bands 16 and 32 px wide, along x and
		// diagonal, with 1-2 codes RMS of noise (white, soft) or +/-1-step toggles on 10-20 %
		// of the pixels. The split removes 70 % or more of the band fundamental (clean bands
		// 90 %) and passes the noise at 0.95x or more (the output's change from the clean
		// bands' output, against the noise); the spatial-share veto (deband_vp_grain_guard
		// veto) leaves 70 % or more of the bands at 2 codes of noise (the finding).
		TEST_METHOD(VpDebanderSplitDebandsNoisyBands)
		{
			const int w = 256, h = 128, margin = 24;
			const double thr = 12.0, radius = 64.0;
			auto fundamental = [&](const Image& err, double dx, double dy, double period) {
				double re = 0.0, im = 0.0;
				int n = 0;
				for (int y = margin; y < h - margin; ++y)
					for (int x = margin; x < w - margin; ++x)
					{
						const double u = (x * dx + y * dy) * 6.283185307179586 / period;
						re += err.at(x, y) * std::cos(u);
						im -= err.at(x, y) * std::sin(u);
						++n;
					}
				return 2.0 * std::hypot(re, im) / n;
			};
			for (double width : { 16.0, 32.0 })
				for (double diag : { 0.0, 0.5 })
				{
					const double norm = std::sqrt(1.0 + diag * diag), dx = 1.0 / norm, dy = diag / norm;
					Image ramp(w, h), bands(w, h);
					for (int y = 0; y < h; ++y)
						for (int x = 0; x < w; ++x)
						{
							ramp.at(x, y) = 400.0 + 4.0 * (x * dx + y * dy) / width;
							bands.at(x, y) = 4.0 * std::round(ramp.at(x, y) / 4.0);
						}
					const Image clean = DebandSplit(bands, thr, radius);
					const double before = fundamental(bands - ramp, dx, dy, width);
					{
						const double after = fundamental(clean - ramp, dx, dy, width) / before;
						char text[160];
						snprintf(text, sizeof(text), "clean bands %.0f px, diagonal %.1f: fundamental kept %.3f", width, diag, after);
						Logger::WriteMessage(text);
						Assert::IsTrue(after < 0.1, W(text).c_str());
					}
					struct Noise { const char* name; bool soft; double sigma; double toggles; };
					for (const Noise& noise : { Noise{ "white 1", false, 1.0, 0.0 }, Noise{ "white 2", false, 2.0, 0.0 },
						Noise{ "soft 1", true, 1.0, 0.0 }, Noise{ "soft 2", true, 2.0, 0.0 },
						Noise{ "toggles 10 %", false, 0.0, 0.10 }, Noise{ "toggles 20 %", false, 0.0, 0.20 } })
					{
						std::mt19937 rng(11u + static_cast<unsigned>(width) + static_cast<unsigned>(diag * 10.0) + static_cast<unsigned>(noise.sigma * 7.0 + noise.toggles * 100.0) + (noise.soft ? 1000u : 0u));
						Image n(w, h);
						if (noise.toggles > 0.0)
						{
							std::uniform_real_distribution<double> u01(0.0, 1.0);
							for (double& v : n.v)
							{
								const bool hit = u01(rng) < noise.toggles;
								const double sign = u01(rng) < 0.5 ? 1.0 : -1.0;
								v = hit ? 4.0 * sign : 0.0;
							}
						}
						else
						{
							const Image g = Grain(w, h, noise.sigma, noise.soft, rng);
							for (size_t i = 0; i < n.v.size(); ++i) n.v[i] = std::round(g.v[i]);
						}
						const Image img = bands + n;
						const Image split = DebandSplit(img, thr, radius);
						const double lapMin = GrainPreserve::GuardLaplacianCodes(thr, 10), extMin = GrainPreserve::GuardExtremumCodes(thr, 10);
						const Image veto = Deband(img, thr, radius, lapMin, extMin);
						const double noisyBefore = fundamental(img - ramp, dx, dy, width);
						const double kept = fundamental(split - ramp, dx, dy, width) / noisyBefore;
						const double vetoKept = fundamental(veto - ramp, dx, dy, width) / noisyBefore;
						const double pass = Rms(split - clean, margin) / Rms(n, margin);
						char text[220];
						snprintf(text, sizeof(text), "bands %.0f px, diagonal %.1f, %s: fundamental kept split %.3f veto %.3f; noise passed %.3f",
							width, diag, noise.name, kept, vetoKept, pass);
						Logger::WriteMessage(text);
						Assert::IsTrue(kept < 0.3, W(text).c_str());
						Assert::IsTrue(pass > 0.95 && pass < 1.05, W(text).c_str());
						if (noise.sigma == 2.0 && width == 16.0)
							Assert::IsTrue(vetoKept > 0.7, (L"the veto leaves noisy bands alone (H1); " + W(text)).c_str());
					}
				}
		}

		// The split leaves picture structure above the threshold as the established debander
		// does (a one-pixel line of 16 or 40 codes keeps 0.95x or more of its contrast) and
		// debands clean banded gradients at least as well (8-bit steps at three slopes).
		TEST_METHOD(VpDebanderSplitKeepsStructureAndDebandsCleanBands)
		{
			const int w = 256, h = 128, margin = 24;
			for (double contrast : { 16.0, 40.0 })
			{
				Image ramp(w, h), img(w, h);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						ramp.at(x, y) = 400.0 + 0.28 * x;
						img.at(x, y) = std::round(ramp.at(x, y) + (x == 128 ? contrast : 0.0));
					}
				const Image out = DebandSplit(img, 12.0, 64.0);
				double line = 0.0;
				for (int y = margin; y < h - margin; ++y)
					line += out.at(128, y) - 0.5 * (out.at(124, y) + out.at(132, y));
				line /= h - 2 * margin;
				char text[120];
				snprintf(text, sizeof(text), "line of %.0f codes: %.2f after", contrast, line);
				Logger::WriteMessage(text);
				Assert::IsTrue(line > 0.95 * contrast, W(text).c_str());
			}
			for (double slope : { 1.0 / 32.0, 1.0 / 16.0, 1.0 / 8.0 })
			{
				Image ramp(kW, kH), banded(kW, kH);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
					{
						ramp.at(x, y) = 100.0 + slope * x;
						banded.at(x, y) = std::round(ramp.at(x, y));
					}
				const double before = Rms(banded - ramp, kMargin);
				const double legacy = Rms(Deband(banded, 1.5, 16.0, 0.0, 0.0) - ramp, kMargin);
				const double split = Rms(DebandSplit(banded, 1.5, 16.0) - ramp, kMargin);
				char text[160];
				snprintf(text, sizeof(text), "8-bit band slope %.4f: error %.3f -> legacy %.3f, split %.3f", slope, before, legacy, split);
				Logger::WriteMessage(text);
				Assert::IsTrue(split < 0.75 * before && split <= legacy + 0.01 * before, W(text).c_str());
			}
		}

		// Fixed pixel constants follow the picture (07-scaling L7, 15-intent C15): grain-scale
		// distances stay at and below the 2160-line reference and grow above it; the
		// interpolator's split and its GLSL weights are unchanged at the reference.
		TEST_METHOD(GrainSplitConstantsScaleWithHeight)
		{
			Assert::AreEqual(1.0, GrainPreserve::GrainScale(540.0), 1e-12);
			Assert::AreEqual(1.0, GrainPreserve::GrainScale(1080.0), 1e-12);
			Assert::AreEqual(1.0, GrainPreserve::GrainScale(2160.0), 1e-12);
			Assert::AreEqual(2.0, GrainPreserve::GrainScale(4320.0), 1e-12);
			Assert::AreEqual(GrainPreserve::kLowSigma, GrainPreserve::LowSigmaFor(2160.0), 1e-12);
			Assert::AreEqual(2.0 * GrainPreserve::kLowSigma, GrainPreserve::LowSigmaFor(4320.0), 1e-12);
			Assert::AreEqual(GrainPreserve::kLowRadius, GrainPreserve::LowRadius(GrainPreserve::kLowSigma));
			Assert::IsTrue(GrainPreserve::LowRadius(2.0 * GrainPreserve::kLowSigma) >= 2 * GrainPreserve::kLowRadius, L"the taps reach as far in sigmas");
			for (double sigma : { GrainPreserve::kLowSigma, GrainPreserve::kSplitSigma, 2.0 * GrainPreserve::kSplitSigma })
			{
				double sum = 0.0;
				const int r = GrainPreserve::LowRadius(sigma);
				for (int i = -r; i <= r; ++i) sum += GrainPreserve::LowWeight(i, sigma);
				Assert::AreEqual(1.0, sum, 1e-12);
			}
			// The interpolator's weights at the reference: the pre-hunt-2 text.
			std::string expected = "#define GP_R 5\nfloat gp_w(int i)\n{\n    float w[11] = float[11](";
			for (int i = -5; i <= 5; ++i)
			{
				const double s = std::sqrt(9.0 - 0.25) / 2.0;
				double norm = 0.0;
				for (int k = -5; k <= 5; ++k) norm += std::exp(-0.5 * k * k / (s * s));
				char number[32];
				snprintf(number, sizeof(number), "%.9g", std::exp(-0.5 * i * i / (s * s)) / norm);
				expected += number;
				if (i < 5) expected += ", ";
			}
			expected += ");\n    return w[i + GP_R];\n}\n";
			Assert::AreEqual(expected, GrainPreserve::LowWeightsGlsl(GrainPreserve::LowSigmaFor(1080.0)));
			for (double testHeight : { 1080.0, 2160.0, 4320.0 })
			{
				const double sig = GrainPreserve::LowSigmaFor(testHeight);
				const double halfSig = GrainPreserve::LowHalfSigma(sig);
				const std::string glslText = GrainPreserve::LowWeightsGlsl(sig);
				const size_t closeP = glslText.find(");");
				Assert::IsTrue(closeP != std::string::npos);
				const size_t openP = glslText.rfind('(', closeP);
				Assert::IsTrue(openP != std::string::npos && openP < closeP);
				std::stringstream parser(glslText.substr(openP + 1, closeP - openP - 1));
				std::vector<double> parsed;
				std::string item;
				while (std::getline(parser, item, ','))
					parsed.push_back(std::stod(item));
				const int rad = GrainPreserve::LowRadius(sig);
				Assert::AreEqual(static_cast<size_t>(2 * rad + 1), parsed.size());
				double sum1d = 0.0;
				for (double v : parsed) sum1d += v;
				Assert::AreEqual(1.0, sum1d, 1e-5);
				double mass1Sigma = 0.0, mass2Sigma = 0.0;
				for (int iy = -rad; iy <= rad; ++iy)
					for (int ix = -rad; ix <= rad; ++ix)
					{
						const double r2 = (ix * ix + iy * iy) / (halfSig * halfSig);
						const double w2 = parsed[static_cast<size_t>(ix + rad)] * parsed[static_cast<size_t>(iy + rad)];
						if (r2 <= 1.0) mass1Sigma += w2;
						if (r2 <= 4.0) mass2Sigma += w2;
					}
				Assert::AreEqual(1.0 - std::exp(-0.5), mass1Sigma, 0.15);
				Assert::AreEqual(1.0 - std::exp(-2.0), mass2Sigma, 0.15);
			}
			Assert::AreEqual(4, GrainPreserve::SplitTensorHalfBlock(1.0));
			Assert::AreEqual(8, GrainPreserve::SplitTensorHalfBlock(2.0));
			double along = 0.0;
			for (int k = -GrainPreserve::kSplitAlongTaps; k <= GrainPreserve::kSplitAlongTaps; ++k) along += GrainPreserve::SplitAlongWeight(k);
			Assert::AreEqual(1.0, along, 1e-12);
			// A twice-taller picture with twice-larger features debands like the reference.
			const int w = 192, h = 96;
			Image ramp(w, h), banded(w, h), ramp2(2 * w, 2 * h), banded2(2 * w, 2 * h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					ramp.at(x, y) = 400.0 + 4.0 * x / 16.0;
					banded.at(x, y) = 4.0 * std::round(ramp.at(x, y) / 4.0);
				}
			for (int y = 0; y < 2 * h; ++y)
				for (int x = 0; x < 2 * w; ++x)
				{
					ramp2.at(x, y) = 400.0 + 4.0 * x / 32.0;
					banded2.at(x, y) = 4.0 * std::round(ramp2.at(x, y) / 4.0);
				}
			const double e1 = Rms(DebandSplit(banded, 12.0, 32.0, 1.0) - ramp, 24) / Rms(banded - ramp, 24);
			const double e2 = Rms(DebandSplit(banded2, 12.0, 64.0, 2.0) - ramp2, 48) / Rms(banded2 - ramp2, 48);
			char text[120];
			snprintf(text, sizeof(text), "band error kept: reference %.3f, twice the height %.3f", e1, e2);
			Logger::WriteMessage(text);
			Assert::IsTrue(e1 < 0.5 && e2 < 0.5, W(text).c_str());
			Assert::IsTrue(e1 <= 0.15 && e2 <= 0.15 && std::fabs(e1 - e2) < 0.03, W(text).c_str());
			const double eUnscaled = Rms(DebandSplit(banded2, 12.0, 32.0, 1.0) - ramp2, 48) / Rms(banded2 - ramp2, 48);
			Assert::IsTrue(eUnscaled > e2 + 0.15, L"Negative control: unscaled split radius/sigma leaves higher band error on 2x height");
		}

		// deband_grain off: libplacebo's deband adds no grain; threshold, radius and
		// iterations stay as selected for every strength; on restores its parameters.
		TEST_METHOD(LibplaceboDebandGrainOffZeroesOnlyTheGrain)
		{
			using namespace LibplaceboRenderParameters;
			int checked = 0;
			for (const char* strength : { "auto", "default", "light" })
				for (Toggle toggle : { Toggle::Auto, Toggle::On })
				{
					Settings on;
					on.debandStrength = strength;
					on.deband = toggle;
					Settings off = on;
					Projection pOn, pOff;
					std::string error;
					{
						Vpv::RenderParameters::Overrides ov;
						ov.active = true;
						ov.debandGrain = true;
						Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(on, false, ov, pOn, error), W(error).c_str());
					}
					{
						Vpv::RenderParameters::Overrides ov;
						ov.active = true;
						ov.debandGrain = false;
						Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(off, false, ov, pOff, error), W(error).c_str());
					}
					Assert::AreEqual(pOn.renderParams.deband_params == nullptr, pOff.renderParams.deband_params == nullptr);
					if (!pOff.renderParams.deband_params)
						continue;
					++checked;
					Assert::AreEqual(0.0f, pOff.renderParams.deband_params->grain);
					Assert::IsTrue(pOn.renderParams.deband_params->grain > 0.0f, L"on: libplacebo's grain");
					Assert::AreEqual(pOn.renderParams.deband_params->threshold, pOff.renderParams.deband_params->threshold);
					Assert::AreEqual(pOn.renderParams.deband_params->radius, pOff.renderParams.deband_params->radius);
					Assert::AreEqual(pOn.renderParams.deband_params->iterations, pOff.renderParams.deband_params->iterations);
				}
			Assert::IsTrue(checked > 0, L"expected at least one strength/toggle pair with active deband_params");
			Vpv::RenderParameters::Overrides defaults;
			Assert::IsFalse(defaults.debandGrain, L"the faithful default: no added grain");
			Settings none;
			none.debandStrength = "off";
			Projection p;
			std::string error;
			Assert::IsTrue(Build(none, false, p, error));
			Assert::IsTrue(p.renderParams.deband_params == nullptr, L"debanding off stays off");
		}

		// AUD04-G07: extreme and non-finite frame heights clamp cleanly to >= 1x reference scale
		// and produce finite, symmetric, partition-of-unity GLSL Gaussian weights.
		// Note: LowHalfSigma(sigma <= 0.5) in GrainPreserve.h:83-88 evaluates sqrt(sigma^2 - 0.25)
		// without clamping sigma first (yielding NaN or 0 and LowRadius C++ UB), so direct calls
		// with sigma <= 0.5 require a paired production header guard; LowSigmaFor(h) is always >= 3.0.
		TEST_METHOD(GrainScaleAndLowWeightsGlslHandleExtremeAndNonFiniteHeights)
		{
			const double nanVal = std::numeric_limits<double>::quiet_NaN();
			const double heights[] = { -100.0, 0.0, 1.0, 1080.0, 2160.0, 4320.0, 8640.0, nanVal };
			for (double h : heights)
			{
				const double scale = GrainPreserve::GrainScale(h);
				Assert::IsTrue(std::isfinite(scale) && scale >= 1.0);
				if (std::isnan(h) || h <= 2160.0)
					Assert::AreEqual(1.0, scale, 1e-12);
				else
					Assert::AreEqual(h / 2160.0, scale, 1e-12);

				const double sigma = GrainPreserve::LowSigmaFor(h);
				Assert::IsTrue(std::isfinite(sigma) && sigma >= 3.0);
				Assert::AreEqual(GrainPreserve::kLowSigma * scale, sigma, 1e-12);

				const int expectedRadius = GrainPreserve::LowRadius(sigma);
				Assert::IsTrue(expectedRadius >= GrainPreserve::kLowRadius);

				const std::string glsl = GrainPreserve::LowWeightsGlsl(sigma);
				const std::string defPrefix = "#define GP_R ";
				const size_t defPos = glsl.find(defPrefix);
				Assert::IsTrue(defPos != std::string::npos);
				const size_t nlPos = glsl.find('\n', defPos);
				Assert::IsTrue(nlPos != std::string::npos);
				const int parsedRadius = std::stoi(glsl.substr(defPos + defPrefix.size(), nlPos - (defPos + defPrefix.size())));
				Assert::AreEqual(expectedRadius, parsedRadius);

				const size_t closeParen = glsl.find(");");
				Assert::IsTrue(closeParen != std::string::npos);
				const size_t openParen = glsl.rfind('(', closeParen);
				Assert::IsTrue(openParen != std::string::npos && openParen < closeParen);
				std::stringstream ss(glsl.substr(openParen + 1, closeParen - openParen - 1));
				std::vector<double> weights;
				std::string token;
				while (std::getline(ss, token, ','))
					weights.push_back(std::stod(token));

				Assert::AreEqual(static_cast<size_t>(2 * expectedRadius + 1), weights.size());
				double sum = 0.0;
				for (int i = -expectedRadius; i <= expectedRadius; ++i)
				{
					const double w = weights[static_cast<size_t>(i + expectedRadius)];
					Assert::IsTrue(std::isfinite(w) && w > 0.0);
					Assert::AreEqual(GrainPreserve::LowWeight(i, sigma), w, 1e-7);
					sum += w;
				}
				Assert::AreEqual(1.0, sum, 1e-5);
				for (int k = 1; k <= expectedRadius; ++k)
				{
					const double wl = weights[static_cast<size_t>(expectedRadius - k)];
					const double wr = weights[static_cast<size_t>(expectedRadius + k)];
					const double wPrev = weights[static_cast<size_t>(expectedRadius + k - 1)];
					Assert::AreEqual(wl, wr, 1e-8);
					Assert::IsTrue(wr < wPrev);
				}
			}
		}

		// The new profile keys validate with exactly their values.
		TEST_METHOD(GrainKeysValidate)
		{
			auto validVpv = [](const char* group, const char* key, const char* val) {
				return RendererProfileConfig::ProfileSchemaHooks::Validate(group, key, val) ==
					RendererProfileConfig::ProfileSchemaHooks::Verdict::Valid;
			};
			Assert::IsTrue(validVpv("input", "interpolation_grain", "preserve"));
			Assert::IsTrue(validVpv("input", "interpolation_grain", "blend"));
			Assert::IsFalse(validVpv("input", "interpolation_grain", "hold"));
			Assert::IsTrue(validVpv("input", "dejudder_source_warp_filter", "catmull"));
			Assert::IsTrue(validVpv("input", "dejudder_source_warp_filter", "bilinear"));
			Assert::IsFalse(validVpv("input", "dejudder_source_warp_filter", "lanczos"));
			for (const char* key : { "residual_stabilise_grain_guard", "deband_vp_grain_guard", "deband_vp_exclusive" })
			{
				Assert::IsTrue(validVpv("input", key, "on"));
				Assert::IsTrue(validVpv("input", key, "off"));
				Assert::IsFalse(validVpv("input", key, "auto"));
			}
			// deband_vp_grain_guard veto: the 2026-10-17 spatial-share veto (on = the grain split).
			Assert::IsTrue(validVpv("input", "deband_vp_grain_guard", "veto"));
			Assert::IsFalse(validVpv("input", "residual_stabilise_grain_guard", "veto"));
			Assert::IsFalse(validVpv("input", "deband_vp_grain_guard", "split"));
			Assert::IsTrue(validVpv("scaling", "deband_grain", "on"));
			Assert::IsTrue(validVpv("scaling", "deband_grain", "off"));
			Assert::IsFalse(validVpv("scaling", "deband_grain", "light"));
			// Bill-purity negative controls: untouched Bill profile validators reject VP-V grain keys.
			std::string billExpected;
			Assert::IsFalse(RendererProfileConfig::ValidateProfileSetting("input", "interpolation_grain", "preserve", billExpected),
				L"Bill purity: Bill's input validator must not accept VP-V interpolation_grain");
			Assert::IsFalse(RendererProfileConfig::ValidateProfileSetting("scaling", "deband_grain", "on", billExpected),
				L"Bill purity: Bill's scaling validator must not accept VP-V deband_grain");
		}
	};

	TEST_CLASS(GrainPreservationGpuTests)
	{
	private:
		struct LogGuard
		{
			pl_log log = nullptr;
			~LogGuard() { if (log) pl_log_destroy(&log); }
		};

		struct DispatchGuard
		{
			pl_dispatch dp = nullptr;
			~DispatchGuard() { if (dp) pl_dispatch_destroy(&dp); }
		};

		struct AdaptiveStageReleaseGuard
		{
			AdaptiveDownscale::Module& stage;
			~AdaptiveStageReleaseGuard() { stage.Release(); }
		};

		struct DebandStageReleaseGuard
		{
			pl_gpu gpu = nullptr;
			VpDebander::Module& stage;
			~DebandStageReleaseGuard() { if (gpu) stage.Release(gpu); }
		};

		struct TexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			TexGuard(const TexGuard&) = delete;
			TexGuard& operator=(const TexGuard&) = delete;
		};

		struct UserHookGuard
		{
			const pl_hook* hook = nullptr;
			explicit UserHookGuard(const pl_hook* h = nullptr) : hook(h) {}
			~UserHookGuard() { if (hook) pl_mpv_user_shader_destroy(&hook); }
			UserHookGuard(const UserHookGuard&) = delete;
			UserHookGuard& operator=(const UserHookGuard&) = delete;
		};

		static double HalfToDouble(uint16_t h)
		{
			const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
			const uint32_t exp = (h >> 10) & 0x1Fu;
			const uint32_t mant = h & 0x03FFu;
			uint32_t bits = 0;
			if (exp == 0)
			{
				if (mant == 0)
					bits = sign;
				else
				{
					uint32_t m = mant;
					uint32_t e = 127 - 15 + 1;
					while ((m & 0x0400u) == 0) { m <<= 1; --e; }
					m &= 0x03FFu;
					bits = sign | (e << 23) | (m << 13);
				}
			}
			else if (exp == 31)
			{
				bits = sign | 0x7F800000u | (mant << 13);
			}
			else
			{
				bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
			}
			float f = 0.0f;
			std::memcpy(&f, &bits, sizeof(f));
			return static_cast<double>(f);
		}

	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(AdaptiveDownscaleStabiliseGuardBlendsBilinearToNearestOnGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AdaptiveDownscaleStabiliseGuardBlendsBilinearToNearestOnGpu)
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_NONE;
			LogGuard outerLog{ pl_log_create(PL_API_VER, &lp) };
			TargetLutGpuFixture fixture;
			const bool gpuReady = outerLog.log != nullptr && fixture.Create();
			if (!HardwarePrerequisites::RequireOrSkip(
					HardwarePrerequisites::Kind::Gpu,
					"AdaptiveDownscaleStabiliseGuardBlendsBilinearToNearestOnGpu",
					gpuReady,
					"D3D11/WARP libplacebo test device unavailable"))
				return;

			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu);
			static constexpr int width = 64, height = 64, ow = 128, oh = 128;

			pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt dstFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			pl_fmt rgba32f = pl_find_named_fmt(gpu, "rgba32f");
			Assert::IsTrue(srcFmt != nullptr && dstFmt != nullptr && rgba32f != nullptr);

			static const char stripeShader[] =
				"//!HOOK POSTKERNEL\n"
				"//!BIND HOOKED\n"
				"//!DESC test alternating stripe residual\n"
				"vec4 hook() {\n"
				"    vec4 c = HOOKED_tex(HOOKED_pos);\n"
				"    int px = int(floor(HOOKED_pos.x * HOOKED_size.x));\n"
				"    float d = ((px & 1) == 0) ? 0.15 : -0.15;\n"
				"    return vec4(c.rgb + vec3(d), c.a);\n"
				"}\n";
			static const char passthroughShader[] =
				"//!HOOK POSTKERNEL\n"
				"//!BIND HOOKED\n"
				"//!DESC test zero current residual\n"
				"vec4 hook() { return HOOKED_tex(HOOKED_pos); }\n";

			UserHookGuard stripeHook(pl_mpv_user_shader_parse(gpu, stripeShader, sizeof(stripeShader) - 1));
			UserHookGuard flatHook(pl_mpv_user_shader_parse(gpu, passthroughShader, sizeof(passthroughShader) - 1));
			Assert::IsTrue(stripeHook.hook != nullptr && flatHook.hook != nullptr);

			std::vector<uint16_t> midGrey(static_cast<size_t>(width) * height * 4, 32768u);
			for (size_t i = 3; i < midGrey.size(); i += 4)
				midGrey[i] = 65535u;
			pl_tex_params sp{};
			sp.w = width; sp.h = height; sp.format = srcFmt; sp.sampleable = true; sp.initial_data = midGrey.data();
			TexGuard srcTex(gpu, pl_tex_create(gpu, &sp));
			Assert::IsNotNull(srcTex.tex);

			const int bw = width / 16, bh = height / 16;
			std::vector<float> fieldData(static_cast<size_t>(bw) * bh * 4, 0.0f);
			for (size_t i = 0; i < fieldData.size(); i += 4)
			{
				fieldData[i + 0] = 0.24f;
				fieldData[i + 1] = 0.0f;
				fieldData[i + 2] = 1.0f;
				fieldData[i + 3] = 0.0f;
			}
			pl_tex_params fp{};
			fp.w = bw; fp.h = bh; fp.format = rgba32f; fp.sampleable = true; fp.initial_data = fieldData.data();
			TexGuard fieldTex(gpu, pl_tex_create(gpu, &fp));
			const float trustData[4] = { 1.0f, 1.0f, 0.0f, 1.0f };
			pl_tex_params trp{};
			trp.w = 1; trp.h = 1; trp.format = rgba32f; trp.sampleable = true; trp.initial_data = trustData;
			TexGuard trustTex(gpu, pl_tex_create(gpu, &trp));
			Assert::IsTrue(fieldTex.tex != nullptr && trustTex.tex != nullptr);

			auto runCase = [&](float nbValue, uint64_t baseSeq) -> double {
				AdaptiveDownscale::Module stage;
				AdaptiveStageReleaseGuard stageGuard{ stage };

				std::vector<float> glData(static_cast<size_t>(bw) * bh * 4, 0.0f);
				for (size_t i = 0; i < glData.size(); i += 4)
				{
					glData[i + 0] = nbValue;
					glData[i + 3] = 1.0f;
				}
				pl_tex_params glp{};
				glp.w = bw; glp.h = bh; glp.format = rgba32f; glp.sampleable = true; glp.initial_data = glData.data();
				TexGuard grainTex(gpu, pl_tex_create(gpu, &glp));
				Assert::IsNotNull(grainTex.tex);

				pl_tex_params dtp{};
				dtp.w = ow; dtp.h = oh; dtp.format = dstFmt; dtp.renderable = true; dtp.host_readable = true;
				TexGuard dstTex(gpu, pl_tex_create(gpu, &dtp));
				Assert::IsNotNull(dstTex.tex);

				AdaptiveDownscale::Settings st;
				st.wBase = 1.0f;
				st.grainSmoothMs = 0.0f;
				st.cnnResidualStabilise = true;
				st.residualGrainGuard = true;
				st.residualCodingNoiseCodes = 0.0f;

				std::vector<uint16_t> outPx(static_cast<size_t>(ow) * oh * 4, 0u);
				for (int f = 0; f < 2; ++f)
				{
					stage.SetFrame(st, baseSeq + static_cast<uint64_t>(f), 1.0f / 24.0f);
					AdaptiveDownscale::Upscale up;
					up.on = true;
					up.wBase = 1.0f;
					up.nativeWidth = static_cast<float>(width);
					up.nativeHeight = static_cast<float>(height);
					stage.SetUpscale(up);

					AdaptiveDownscale::GrainLevelSource gl{};
					gl.level = grainTex.tex;
					gl.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
					gl.blockPx = 16;
					gl.codeToEightBit = 255.0f / 1023.0f;
					stage.SetGrainLevel(gl);

					AdaptiveDownscale::Motion mot{};
					mot.field = fieldTex.tex;
					mot.frameTrust = trustTex.tex;
					mot.minTrustedShare = 0.25f;
					mot.fieldBlockPx = 16;
					mot.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
					stage.SetMotion(mot);

					pl_frame srcFrame = TargetLutGpuFixture::MakeRgbFrame(srcTex.tex);
					pl_frame dstFrame = TargetLutGpuFixture::MakeRgbFrame(dstTex.tex);
					srcFrame.color.transfer = PL_COLOR_TRC_GAMMA22;
					dstFrame.color.transfer = PL_COLOR_TRC_GAMMA22;

					pl_render_params rp = pl_render_fast_params;
					rp.dither_params = nullptr;
					rp.error_diffusion = nullptr;
					rp.sigmoid_params = nullptr;
					rp.disable_linear_scaling = true;
					rp.upscaler = &pl_filter_bilinear;
					const pl_hook* hooks[3] = { stage.Measure(), f == 0 ? stripeHook.hook : flatHook.hook, stage.Blend() };
					rp.hooks = hooks;
					rp.num_hooks = 3;
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &srcFrame, &dstFrame, &rp));
					Assert::IsTrue(stage.PublishedGrainUsed());
					pl_gpu_finish(gpu);

					pl_tex_transfer_params dl{};
					dl.tex = dstTex.tex;
					dl.ptr = outPx.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
				}
				Assert::IsTrue(stage.StabilisedFrames() >= 1ull);

				double acc = 0.0;
				int count = 0;
				for (int y = 16; y < oh - 16; ++y)
					for (int x = 16; x < ow - 16; ++x)
					{
						const double val = static_cast<double>(outPx[(static_cast<size_t>(y) * ow + x) * 4]) / 65535.0;
						acc += std::fabs(val - 0.5);
						++count;
					}
				return acc / (std::max)(1, count);
			};

			const double cleanHoldMean = runCase(0.0f, 100ull);
			const float energyScale = AdaptiveDownscale::GrainLevelEnergyScale(255.0f / 1023.0f);
			const float nbGrainy = (4.6f / energyScale) * (4.6f / energyScale);
			const double grainyHoldMean = runCase(nbGrainy, 200ull);

			const double grainy = GrainPreserve::Smoothstep(2.0, 8.0, 4.6);
			const double gTerm = 0.4 + 0.6 * (1.0 - grainy);
			const double pass = GrainPreserve::Smoothstep(0.25, 0.75, grainy);
			const double expectedNear = (1.0 - pass) * (2.0 / 3.0) * (gTerm * 0.15);
			const double expectedLin = (2.0 / 3.0) * (0.04 * 0.15);

			Assert::IsTrue(cleanHoldMean > 0.001, L"POSTKERNEL stripe hook must execute and produce non-zero bilinear residual hold");
			Assert::IsTrue(cleanHoldMean < 0.015, L"grainy <= 0.05 must fetch bilinear rp_lin at half-texel shift");
			Assert::AreEqual(expectedLin, cleanHoldMean, 0.002);
			Assert::AreEqual(expectedNear, grainyHoldMean, 0.015, L"grainy >= 0.35 must fetch nearest rp_near on GPU");
			Assert::IsTrue(grainyHoldMean > 5.0 * cleanHoldMean);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VpDebanderPreservesGrainyStepsAndSmoothsShallowBandsOnGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpDebanderPreservesGrainyStepsAndSmoothsShallowBandsOnGpu)
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_NONE;
			LogGuard outerLog{ pl_log_create(PL_API_VER, &lp) };
			TargetLutGpuFixture fixture;
			const bool gpuReady = outerLog.log != nullptr && fixture.Create();
			if (!HardwarePrerequisites::RequireOrSkip(
					HardwarePrerequisites::Kind::Gpu,
					"VpDebanderPreservesGrainyStepsAndSmoothsShallowBandsOnGpu",
					gpuReady,
					"D3D11/WARP libplacebo test device unavailable"))
				return;

			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu);
			DispatchGuard dispatch{ pl_dispatch_create(fixture.Log(), gpu) };
			Assert::IsNotNull(dispatch.dp);

			VpDebander::Module deband;
			DebandStageReleaseGuard debandGuard{ gpu, deband };

			static constexpr int W = 256, H = 128;
			pl_fmt r16Fmt = pl_find_named_fmt(gpu, "r16");
			Assert::IsNotNull(r16Fmt);

			auto uploadCodes10 = [&](const std::vector<int>& codes) -> pl_tex {
				std::vector<uint16_t> raw(codes.size());
				for (size_t i = 0; i < codes.size(); ++i)
					raw[i] = static_cast<uint16_t>((std::min)(1023, (std::max)(0, codes[i])) << 6);
				pl_tex_params p{};
				p.w = W; p.h = H; p.format = r16Fmt; p.sampleable = true; p.initial_data = raw.data();
				return pl_tex_create(gpu, &p);
			};

			auto readbackCodes10 = [&](pl_tex tex) -> std::vector<double> {
				Assert::IsNotNull(tex);
				pl_tex_params rp{};
				rp.w = W; rp.h = H; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				TexGuard readable(gpu, pl_tex_create(gpu, &rp));
				Assert::IsNotNull(readable.tex);
				pl_tex_blit_params bp{};
				bp.src = tex; bp.dst = readable.tex;
				Assert::IsTrue(tex->params.blit_src && readable.tex->params.blit_dst, L"pl_tex_blit requires blit_src/blit_dst");
				pl_tex_blit(gpu, &bp);
				pl_gpu_finish(gpu);

				std::vector<double> out(static_cast<size_t>(W) * H, 0.0);
				if (readable.tex->params.format->type == PL_FMT_FLOAT && readable.tex->params.format->component_depth[0] == 32)
				{
					std::vector<float> flt(out.size());
					pl_tex_transfer_params dl{}; dl.tex = readable.tex; dl.ptr = flt.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					for (size_t i = 0; i < out.size(); ++i)
						out[i] = static_cast<double>(flt[i]) * 65535.0 / 64.0;
				}
				else if (readable.tex->params.format->type == PL_FMT_FLOAT)
				{
					std::vector<uint16_t> half(out.size());
					pl_tex_transfer_params dl{}; dl.tex = readable.tex; dl.ptr = half.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					for (size_t i = 0; i < out.size(); ++i)
						out[i] = HalfToDouble(half[i]) * 65535.0 / 64.0;
				}
				else
				{
					std::vector<uint16_t> raw(out.size());
					pl_tex_transfer_params dl{}; dl.tex = readable.tex; dl.ptr = raw.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					for (size_t i = 0; i < out.size(); ++i)
						out[i] = static_cast<double>(raw[i]) / 64.0;
				}
				return out;
			};

			auto makeFrame = [](pl_tex tex) -> pl_frame {
				pl_frame f{};
				f.num_planes = 1;
				f.planes[0].texture = tex;
				f.planes[0].components = 1;
				f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16;
				f.repr.bits.color_depth = 10;
				f.repr.bits.bit_shift = 6;
				f.color = pl_color_space_bt709;
				return f;
			};

			std::mt19937 rng(1717u);
			const Image grainImg = Grain(W, H, 6.0, false, rng);
			std::vector<int> grainyStep(static_cast<size_t>(W) * H, 0);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					const int base = (x < W / 2) ? 480 : 512;
					grainyStep[static_cast<size_t>(y) * W + x] = static_cast<int>(std::lround(base + grainImg.at(x, y)));
				}
			TexGuard grainyTex(gpu, uploadCodes10(grainyStep));
			Assert::IsNotNull(grainyTex.tex);

			VpDebander::Params params;
			params.thresholdCodes = VpDebander::Strength(8.0, 10, 1.0, true);
			params.colorDepth = 10;
			params.radiusScale = 1080.0 / H;
			params.grainGuard = true;
			params.grainSplit = false;

			pl_frame outGrainy{};
			Assert::IsTrue(deband.Apply(gpu, dispatch.dp, makeFrame(grainyTex.tex), params, outGrainy, 0));
			const std::vector<double> gotGrainy = readbackCodes10(outGrainy.planes[0].texture);

			double inVar = 0.0, outVar = 0.0;
			int grainCount = 0;
			for (int y = 24; y < H - 24; ++y)
				for (int x = 24; x < W / 2 - 24; ++x)
				{
					const size_t idx = static_cast<size_t>(y) * W + x;
					const double di = static_cast<double>(grainyStep[idx]) - 480.0;
					const double doVal = gotGrainy[idx] - 480.0;
					inVar += di * di;
					outVar += doVal * doVal;
					++grainCount;
				}
			const double grainRatio = std::sqrt(outVar / (std::max)(1, grainCount)) / std::sqrt(inVar / (std::max)(1, grainCount));
			Assert::IsTrue(grainRatio > 0.92 && grainRatio < 1.05, L"GPU VpDebander guard must preserve grain RMS");

			double stepIn = 0.0, stepOut = 0.0;
			for (int y = 24; y < H - 24; ++y)
			{
				stepIn += static_cast<double>(grainyStep[static_cast<size_t>(y) * W + (W / 2 + 2)] - grainyStep[static_cast<size_t>(y) * W + (W / 2 - 3)]);
				stepOut += gotGrainy[static_cast<size_t>(y) * W + (W / 2 + 2)] - gotGrainy[static_cast<size_t>(y) * W + (W / 2 - 3)];
			}
			Assert::IsTrue(stepOut > 0.90 * stepIn, L"BBAND opposite-pair cross-checks must preserve sharp step edge");

			std::vector<int> shallowBands(static_cast<size_t>(W) * H, 0);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					shallowBands[static_cast<size_t>(y) * W + x] = 4 * (100 + x / 24);
			TexGuard bandTex(gpu, uploadCodes10(shallowBands));
			Assert::IsNotNull(bandTex.tex);

			pl_frame outBand{};
			Assert::IsTrue(deband.Apply(gpu, dispatch.dp, makeFrame(bandTex.tex), params, outBand, 1));
			const std::vector<double> gotBand = readbackCodes10(outBand.planes[0].texture);

			auto bandRmsOffLine = [&](auto sampleAt) -> double {
				std::vector<double> colMeans;
				for (int x = 48; x < W - 48; ++x)
				{
					double s = 0.0;
					for (int y = 24; y < H - 24; ++y)
						s += sampleAt(static_cast<size_t>(y) * W + x);
					colMeans.push_back(s / (H - 48));
				}
				const double k = static_cast<double>(colMeans.size());
				double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
				for (size_t i = 0; i < colMeans.size(); ++i)
				{
					sx += static_cast<double>(i);
					sy += colMeans[i];
					sxx += static_cast<double>(i) * static_cast<double>(i);
					sxy += static_cast<double>(i) * colMeans[i];
				}
				const double slope = (k * sxy - sx * sy) / (k * sxx - sx * sx);
				const double intercept = (sy - slope * sx) / k;
				double err2 = 0.0;
				for (size_t i = 0; i < colMeans.size(); ++i)
				{
					const double d = colMeans[i] - (intercept + slope * static_cast<double>(i));
					err2 += d * d;
				}
				return std::sqrt(err2 / k);
			};

			const double bandBefore = bandRmsOffLine([&](size_t idx) { return static_cast<double>(shallowBands[idx]); });
			const double bandAfter = bandRmsOffLine([&](size_t idx) { return gotBand[idx]; });
			Assert::IsTrue(bandBefore > 0.8 && bandAfter < 0.60 * bandBefore,
				L"Negative control: grain-free shallow 4-code bands must be smoothed on GPU");
		}
    };
}
