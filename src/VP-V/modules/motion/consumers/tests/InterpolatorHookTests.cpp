// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V GPU hook tests (moved out of Bill's LibplaceboLutParserTests.cpp; test names unchanged).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/repair/grain_split/BandMemo.h>
#include <VP-V/modules/repair/grain_split/BandMemoFill.h>
#include <cmath>
#include <limits>
#include <sstream>

namespace VideoProcessorTest
{
	TEST_CLASS(InterpolatorHookTests)
	{
	public:


		TEST_METHOD(InterpolatorKeepsGrainRmsAtEveryPhase)
		{
			// interpolation_grain preserve: the luma and chroma grain RMS of every synthesised
			// phase within +-5 % of the source's (white and soft, 0.5 to 4 codes) on a fractional
			// pan; the luma matches the CPU reference model; blend (the legacy) carries about half;
			// blend after preserve is the never-switched object's output byte for byte.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128, margin = 24;
			const double vx = 3.3, vy = 1.7;
			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[&](int, int) { return std::array<float, 4>{ static_cast<float>(vx), static_cast<float>(vy), 1.0f, 0.0f }; }, field);
			std::string log;
			fixture.CaptureLog(&log);
			for (bool soft : { false, true })
				for (double sigma : { 0.5, 1.0, 2.0, 4.0 })
				{
					const GrainFrames gf = MakeGrainFrames(width, height, 2, vx, vy, sigma, soft, 31u + static_cast<unsigned>(sigma * 4) + (soft ? 100u : 0u));
					DejudderGpuPlanes planesA, planesB;
					UploadDejudderFrame(gpu, gf.frames[0], planesA);
					UploadDejudderFrame(gpu, gf.frames[1], planesB);
					Interpolator::FrameInterpolator legacy(fixture.Log(), gpu, true), preserve(fixture.Log(), gpu, true);
					legacy.SetGrain(InterpolationPolicy::Grain::Blend);   // the object default is Preserve since the integration
					preserve.SetGrain(InterpolationPolicy::Grain::Preserve);
					const double sourceLuma = GrainModel::Rms(gf.lumaGrain[0], margin);
					const double sourceChroma = GrainModel::Rms(ChromaGrainOf(gf.frames[0].chroma, width, height, 0), margin / 2);
					for (float t : { 0.2f, 0.4f, 0.5f, 0.6f, 0.8f })
					{
						Dejudder::Planes out;
						Assert::IsTrue(preserve.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), t,
							InterpolationPolicy::Fallback::Hold, out), InterpolatorError(preserve, log).c_str());
						const std::vector<uint16_t> luma = DownloadPlane(gpu, out.luma);
						const std::vector<uint16_t> chroma = DownloadPlane(gpu, out.chroma);
						const double rl = GrainModel::Rms(LumaGrainOf(luma, width, height, t, vx, vy), margin) / sourceLuma;
						const double rc = GrainModel::Rms(ChromaGrainOf(chroma, width, height, 0), margin / 2) / sourceChroma;
						// The CPU reference model on the same frames (16-bit codes).
						GrainModel::Image a(width, height), b(width, height);
						for (size_t i = 0; i < a.v.size(); ++i) { a.v[i] = gf.frames[0].luma[i]; b.v[i] = gf.frames[1].luma[i]; }
						const GrainModel::Image model = GrainModel::InterpolatePreserve(a, b, t, { vx, vy });
						double worst = 0.0;
						for (int y = margin; y < height - margin; ++y)
							for (int x = margin; x < width - margin; ++x)
								worst = (std::max)(worst, std::fabs(luma[static_cast<size_t>(y) * width + x] - model.at(x, y)));
						// Blend (legacy) on the never-switched object.
						Dejudder::Planes old;
						Assert::IsTrue(legacy.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), t,
							InterpolationPolicy::Fallback::Hold, old), InterpolatorError(legacy, log).c_str());
						const std::vector<uint16_t> oldLuma = DownloadPlane(gpu, old.luma);
						const std::vector<uint16_t> oldChroma = DownloadPlane(gpu, old.chroma);
						const double rb = GrainModel::Rms(LumaGrainOf(oldLuma, width, height, t, vx, vy), margin) / sourceLuma;
						char text[240];
						snprintf(text, sizeof(text), "%s sigma %.1f t %.1f: preserve luma %.3f chroma %.3f (model max diff %.1f 16-bit codes); blend luma %.3f",
							soft ? "soft" : "white", sigma, t, rl, rc, worst, rb);
						Logger::WriteMessage(text);
						const std::wstring wtext(text, text + strlen(text));
						Assert::IsTrue(rl > 0.95 && rl < 1.05, wtext.c_str());
						Assert::IsTrue(rc > 0.95 && rc < 1.05, wtext.c_str());
						Assert::IsTrue(worst <= 96.0, (L"the shader is the reference model: " + wtext).c_str());
						if (t == 0.5f) Assert::IsTrue(rb < 0.8, (L"blend averages grain away: " + wtext).c_str());
						// The legacy switch restored on the switched object: byte for byte.
						preserve.SetGrain(InterpolationPolicy::Grain::Blend);
						Dejudder::Planes back;
						Assert::IsTrue(preserve.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), t,
							InterpolationPolicy::Fallback::Hold, back), InterpolatorError(preserve, log).c_str());
						Assert::IsTrue(DownloadPlane(gpu, back.luma) == oldLuma, L"blend luma byte for byte");
						Assert::IsTrue(DownloadPlane(gpu, back.chroma) == oldChroma, L"blend chroma byte for byte");
						preserve.SetGrain(InterpolationPolicy::Grain::Preserve);
					}
					Assert::AreEqual(5ull, preserve.GrainPreservedRuns());
					Assert::AreEqual(0ull, legacy.GrainPreservedRuns());
				}
			// The fallback blend (untrusted vectors) splits the same way: the grain is kept.
			{
				const GrainFrames gf = MakeGrainFrames(width, height, 2, 0.0, 0.0, 2.0, false, 77u);
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, gf.frames[0], planesA);
				UploadDejudderFrame(gpu, gf.frames[1], planesB);
				Interpolator::FrameInterpolator preserve(fixture.Log(), gpu, true);
				preserve.SetGrain(InterpolationPolicy::Grain::Preserve);
				Dejudder::Planes out;
				Assert::IsTrue(preserve.Run(planesA.planes, planesB.planes, Interpolator::Motion(), 0.5f,
					InterpolationPolicy::Fallback::Blend, out), InterpolatorError(preserve, log).c_str());
				const double r = GrainModel::Rms(LumaGrainOf(DownloadPlane(gpu, out.luma), width, height, 0.0, 0.0, 0.0), margin) /
					GrainModel::Rms(gf.lumaGrain[0], margin);
				Assert::IsTrue(r > 0.95 && r < 1.05, (L"fallback blend keeps the grain: " + std::to_wstring(r)).c_str());
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(InterpolatorGrainNotSmearedAcrossFrames)
		{
			// 50p on 60 Hz through the shader: per cycle at most as many near-duplicate output
			// pairs (lag-1 correlation along the pan > 0.5) as a hold has repeats (one), every other
			// pair below 0.10; blend (the legacy) shares grain over several pairs.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128, margin = 24;
			const double vx = 3.3, vy = 1.7, ratio = 50.0 / 60.0;
			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[&](int, int) { return std::array<float, 4>{ static_cast<float>(vx), static_cast<float>(vy), 1.0f, 0.0f }; }, field);
			std::string log;
			fixture.CaptureLog(&log);
			for (bool soft : { false, true })
			{
				const GrainFrames gf = MakeGrainFrames(width, height, 8, vx, vy, 2.0, soft, 41u + (soft ? 100u : 0u));
				std::vector<std::unique_ptr<DejudderGpuPlanes>> planes;
				for (const DejudderFrame& f : gf.frames)
				{
					planes.push_back(std::make_unique<DejudderGpuPlanes>());
					UploadDejudderFrame(gpu, f, *planes.back());
				}
				for (bool preserveMode : { true, false })
				{
					Interpolator::FrameInterpolator interpolator(fixture.Log(), gpu, true);
					interpolator.SetGrain(preserveMode ? InterpolationPolicy::Grain::Preserve : InterpolationPolicy::Grain::Blend);
					std::vector<GrainModel::Image> grains;
					std::vector<double> positions;
					for (int n = 0; n < 7; ++n)
					{
						const double x = n * ratio;
						const int m = static_cast<int>(std::floor(x + 1e-9));
						Dejudder::Planes out;
						Assert::IsTrue(interpolator.Run(planes[m]->planes, planes[m + 1]->planes, InterpolatorMotion(field),
							static_cast<float>(x - m), InterpolationPolicy::Fallback::Hold, out), InterpolatorError(interpolator, log).c_str());
						grains.push_back(LumaGrainOf(DownloadPlane(gpu, out.luma), width, height, x, vx, vy));
						positions.push_back(x);
					}
					int shared = 0, smeared = 0;
					std::string text = std::string(soft ? "soft" : "white") + (preserveMode ? " preserve" : " blend") + " lag-1:";
					for (int n = 0; n + 1 < 7; ++n)
					{
						const double d = positions[n + 1] - positions[n];
						const double c = GrainModel::Corr(GrainModel::Warp(grains[n], d * vx, d * vy, true), grains[n + 1], margin);
						char v[32];
						snprintf(v, sizeof(v), " %.2f", c);
						text += v;
						if (c > 0.5) ++shared;
						else if (c >= 0.10) ++smeared;
					}
					Logger::WriteMessage(text.c_str());
					const std::wstring wtext(text.begin(), text.end());
					if (preserveMode)
						Assert::IsTrue(shared <= 1 && smeared == 0, wtext.c_str());
					else
						Assert::IsTrue(smeared >= 2, wtext.c_str());
				}
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(EntranceOnceInterpolatorIsExactOnStillOrInvalidVectors)
		{
			// B3 (ADR-0024 criterion 1) at its own boundary: the interpolator reading PROCESSED planes
			// (another size than the estimate: plane_scale 1.5, and 2) returns the processed A
			// byte for byte when A and B are the same picture with zero vectors, and when there are
			// no valid vectors (the hold), at every phase, in both grain modes.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 96, height = 64;
			const DejudderFrame frame = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return static_cast<uint16_t>(20000 + 7 * DejudderTexture(x + 1000 * c, y) % 20000); });
			DejudderGpuPlanes a, b;
			UploadDejudderFrame(gpu, frame, a);
			UploadDejudderFrame(gpu, frame, b);   // the same picture in other textures (B processed ahead)
			const std::vector<uint16_t> lumaA = DownloadPlane(gpu, a.planes.luma), chromaA = DownloadPlane(gpu, a.planes.chroma);
			for (double scale : { 1.5, 2.0 })
			{
				const int ew = static_cast<int>(width * scale), eh = static_cast<int>(height * scale);
				InterpolatorField still;
				MakeInterpolatorField(gpu, ew, eh, 1.0f, [](int, int) { return std::array<float, 4>{ 0.0f, 0.0f, 1.0f, 0.0f }; }, still);
				for (bool preserve : { true, false })
					for (bool vectors : { true, false })
					{
						Interpolator::FrameInterpolator interpolator(fixture.Log(), gpu, true);
						interpolator.SetGrain(preserve ? InterpolationPolicy::Grain::Preserve : InterpolationPolicy::Grain::Blend);
						for (float t : { 0.25f, 0.5f, 0.75f })
						{
							Dejudder::Planes out;
							const Interpolator::Motion motion = vectors ? InterpolatorMotion(still) : Interpolator::Motion();
							Assert::IsTrue(interpolator.Run(a.planes, b.planes, motion, t, InterpolationPolicy::Fallback::Hold, out, ew, eh),
								InterpolatorError(interpolator, log).c_str());
							char name[128];
							snprintf(name, sizeof(name), "scale %.1f %s %s t=%.2f", scale, preserve ? "preserve" : "blend",
								vectors ? "zero vectors" : "no vectors", t);
							const std::wstring wname(name, name + strlen(name));
							Assert::IsTrue(DownloadPlane(gpu, out.luma) == lumaA, (wname + L": luma is the processed A").c_str());
							Assert::IsTrue(DownloadPlane(gpu, out.chroma) == chromaA, (wname + L": chroma is the processed A").c_str());
						}
					}
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(InterpolatorT0IsAExactlyT1IsB)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 128, height = 64;
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - 16, y); },
				[](int x, int y, int c) { return DejudderTexture((x - 8) * 2, y, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[](int, int) { return std::array<float, 4>{ 16.0f, 0.0f, 1.0f, 0.0f }; }, field);
			std::string log;
			fixture.CaptureLog(&log);
			Interpolator::FrameInterpolator interpolator(fixture.Log(), gpu, true);
			interpolator.SetGrain(InterpolationPolicy::Grain::Blend);   // legacy: written before the grain path became the default
			Dejudder::Planes out;
			for (auto fallback : { InterpolationPolicy::Fallback::Hold, InterpolationPolicy::Fallback::Blend })
			{
				Assert::IsTrue(interpolator.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), 0.0f, fallback, out));
				Assert::IsTrue(out.luma == planesA.planes.luma && out.chroma == planesA.planes.chroma, L"t = 0 is A itself");
				Assert::IsTrue(interpolator.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), 1.0f, fallback, out));
				Assert::IsTrue(out.luma == planesB.planes.luma && out.chroma == planesB.planes.chroma, L"t = 1 is B itself");
				Assert::IsTrue(interpolator.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), -0.5f, fallback, out));
				Assert::IsTrue(out.luma == planesA.planes.luma, L"before A: A");
				Assert::IsTrue(interpolator.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), 1.5f, fallback, out));
				Assert::IsTrue(out.luma == planesB.planes.luma, L"after B: B");
			}
			Assert::AreEqual(0ull, interpolator.Runs(), L"nothing dispatched at the ends");
			// In between: new planes in the input formats and sizes.
			Assert::IsTrue(interpolator.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), 0.5f,
				InterpolationPolicy::Fallback::Hold, out), InterpolatorError(interpolator, log).c_str());
			Assert::IsTrue(out.luma != planesA.planes.luma && out.luma != planesB.planes.luma);
			Assert::IsTrue(out.luma->params.format == planesA.planes.luma->params.format &&
				out.chroma->params.format == planesA.planes.chroma->params.format, L"the input plane formats");
			Assert::AreEqual(width, out.luma->params.w);
			Assert::AreEqual(width / 2, out.chroma->params.w);
			// The dispatched path is exact too: with no motion between identical frames
			// any phase gives the frame back code for code.
			InterpolatorField still;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[](int, int) { return std::array<float, 4>{ 0.0f, 0.0f, 1.0f, 0.0f }; }, still);
			for (float t : { 1e-4f, 0.25f, 0.5f, 0.9999f })
			{
				Assert::IsTrue(interpolator.Run(planesA.planes, planesA.planes, InterpolatorMotion(still), t,
					InterpolationPolicy::Fallback::Hold, out), InterpolatorError(interpolator, log).c_str());
				Assert::IsTrue(DownloadPlane(gpu, out.luma) == a.luma, L"luma exact");
				Assert::IsTrue(DownloadPlane(gpu, out.chroma) == a.chroma, L"chroma exact");
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(InterpolatorPanLandsAtTheTruePhase)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			static constexpr int dx = 16, dy = 8;   // per source frame: whole pixels at t = 0.25 / 0.5 / 0.75
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[](int, int) { return std::array<float, 4>{ static_cast<float>(dx), static_cast<float>(dy), 1.0f, 0.0f }; }, field);
			std::string log;
			fixture.CaptureLog(&log);
			Interpolator::FrameInterpolator interpolator(fixture.Log(), gpu, true);
			interpolator.SetGrain(InterpolationPolicy::Grain::Blend);   // legacy: written before the grain path became the default
			for (int quarter = 1; quarter <= 3; ++quarter)
			{
				const float t = 0.25f * quarter;
				const int sx = dx * quarter / 4, sy = dy * quarter / 4;
				Dejudder::Planes out;
				Assert::IsTrue(interpolator.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), t,
					InterpolationPolicy::Fallback::Hold, out), InterpolatorError(interpolator, log).c_str());
				const std::vector<uint16_t> luma = DownloadPlane(gpu, out.luma);
				const std::vector<uint16_t> chroma = DownloadPlane(gpu, out.chroma);
				int checked = 0, exact = 0;
				for (int y = dy + 2; y < height - dy - 2; ++y)
					for (int x = dx + 2; x < width - dx - 2; ++x)
					{
						++checked;
						exact += std::abs(static_cast<int>(luma[static_cast<size_t>(y) * width + x]) -
							static_cast<int>(DejudderTexture(x - sx, y - sy))) <= 1;
					}
				Assert::AreEqual(checked, exact, (L"luma at the true phase, t = " + std::to_wstring(t)).c_str());
				int chromaChecked = 0, chromaExact = 0;
				for (int y = dy + 2; y < height - dy - 2; ++y)
					for (int x = dx / 2 + 2; x < width / 2 - dx / 2 - 2; ++x)
						for (int c = 0; c < 2; ++c)
						{
							++chromaChecked;
							chromaExact += std::abs(static_cast<int>(chroma[(static_cast<size_t>(y) * (width / 2) + x) * 2 + c]) -
								static_cast<int>(DejudderTexture((x - sx / 2) * 2, y - sy, 7 + c))) <= 1;
						}
				Assert::AreEqual(chromaChecked, chromaExact, (L"chroma at the true phase, t = " + std::to_wstring(t)).c_str());
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// The same pan through the matcher's own field (the de-judder's estimate).
		TEST_METHOD(InterpolatorPanLandsAtTheTruePhaseWithTheMatchersField)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			static constexpr int dx = 12, dy = 6;
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			std::string log;
			fixture.CaptureLog(&log);
			Dejudder::MotionWarp warp(fixture.Log(), gpu, DejudderTestSettings());
			Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes),
				std::wstring(warp.LastError().begin(), warp.LastError().end()).c_str());
			Interpolator::Motion motion;
			motion.field = warp.Field();
			motion.frameTrust = warp.FrameTrust();
			motion.minTrustedShare = warp.GetSettings().minTrustedShare;
			Interpolator::FrameInterpolator interpolator(fixture.Log(), gpu, true);
			interpolator.SetGrain(InterpolationPolicy::Grain::Blend);   // legacy: written before the grain path became the default
			Dejudder::Planes out;
			Assert::IsTrue(interpolator.Run(planesA.planes, planesB.planes, motion, 0.5f,
				InterpolationPolicy::Fallback::Hold, out), InterpolatorError(interpolator, log).c_str());
			const std::vector<uint16_t> luma = DownloadPlane(gpu, out.luma);
			int checked = 0, close = 0;
			for (int y = 24; y < height - 24; ++y)
				for (int x = 24; x < width - 24; ++x)
				{
					++checked;
					close += std::abs(static_cast<int>(luma[static_cast<size_t>(y) * width + x]) -
						static_cast<int>(DejudderTexture(x - dx / 2, y - dy / 2))) <= 64;
				}
			Assert::IsTrue(close * 100 >= checked * 95,
				(L"pixels at the true phase (6, 3): " + std::to_wstring(close) + L" of " + std::to_wstring(checked)).c_str());
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(InterpolatorOcclusionHoleHoldsNearest)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - 16, y, 3); },
				[](int x, int y, int c) { return DejudderTexture((x - 8) * 2, y, 9 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			// Blocks 6..9 x 2..5 (source px 96..159 x 32..95) untrusted: the hole.
			auto inHole = [](int bx, int by) { return bx >= 6 && bx <= 9 && by >= 2 && by <= 5; };
			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 0.8f, [&](int bx, int by) {
				return std::array<float, 4>{ 16.0f, 0.0f, inHole(bx, by) ? 0.0f : 1.0f, 0.0f }; }, field);
			std::string log;
			fixture.CaptureLog(&log);
			Interpolator::FrameInterpolator interpolator(fixture.Log(), gpu, true);
			interpolator.SetGrain(InterpolationPolicy::Grain::Blend);   // legacy: written before the grain path became the default
			for (auto fallback : { InterpolationPolicy::Fallback::Hold, InterpolationPolicy::Fallback::Blend })
				for (float t : { 0.25f, 0.75f })
				{
					Dejudder::Planes out;
					Assert::IsTrue(interpolator.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), t, fallback, out),
						InterpolatorError(interpolator, log).c_str());
					const std::vector<uint16_t> luma = DownloadPlane(gpu, out.luma);
					int checked = 0, right = 0;
					for (int y = 32; y < 96; ++y)
						for (int x = 96; x < 160; ++x)
						{
							const size_t i = static_cast<size_t>(y) * width + x;
							const double expected = fallback == InterpolationPolicy::Fallback::Hold ?
								(t < 0.5f ? a.luma[i] : b.luma[i]) : (1.0 - t) * a.luma[i] + t * b.luma[i];
							++checked;
							right += std::abs(luma[i] - expected) <= (fallback == InterpolationPolicy::Fallback::Hold ? 0.0 : 1.0);
						}
					Assert::AreEqual(checked, right, (std::wstring(fallback == InterpolationPolicy::Fallback::Hold ?
						L"hold: the nearest frame's own pixels, t = " : L"blend: the mix, t = ") + std::to_wstring(t)).c_str());
				}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(InterpolatorCutHoldsWholeFrame)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 128, height = 64;
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame b = MakeDejudderFrame(width, height,   // another scene
				[](int x, int y) { return DejudderTexture(x, y, 11); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 13 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			// A few blocks still claim trust, but the share (0.1) is below min_trusted_share.
			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 0.1f, [](int bx, int) {
				return std::array<float, 4>{ 8.0f, 4.0f, bx < 2 ? 1.0f : 0.0f, 0.0f }; }, field);
			std::string log;
			fixture.CaptureLog(&log);
			Interpolator::FrameInterpolator interpolator(fixture.Log(), gpu, true);
			interpolator.SetGrain(InterpolationPolicy::Grain::Blend);   // legacy: written before the grain path became the default
			for (auto fallback : { InterpolationPolicy::Fallback::Hold, InterpolationPolicy::Fallback::Blend })
				for (float t : { 0.1f, 0.49f, 0.51f, 0.9f })
				{
					Dejudder::Planes out;
					Assert::IsTrue(interpolator.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), t, fallback, out),
						InterpolatorError(interpolator, log).c_str());
					const DejudderFrame& nearest = t < 0.5f ? a : b;
					Assert::IsTrue(DownloadPlane(gpu, out.luma) == nearest.luma, L"a cut: the nearest frame's luma whole");
					Assert::IsTrue(DownloadPlane(gpu, out.chroma) == nearest.chroma, L"a cut: the nearest frame's chroma whole");
				}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// Occlusion (B's mask): a trusted A vector whose landing in B is content A did not have
		// takes A alone (A's content goes behind it); an untrusted position whose own block of B
		// is new (disoccluded) takes B at any phase - only B has it.
		TEST_METHOD(InterpolatorOcclusionTakesAAndDisocclusionTakesB)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y, 4); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 9 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			// Blocks x 0..9 still, x 13.. moving right by 16 px (away from the hole). Blocks
			// x 2..4: trusted, but B's content there is new (occlusion: A alone); blocks x 10..12:
			// untrusted and new in B. Block 12's neighbour 13 moves away from it (uncovered:
			// B); blocks 10 and 11 have nothing moving away (a bad match: the hold, A at t 0.25).
			// Checked over blocks 0..12 (the moving region's own warp is not the subject).
			auto occluded = [](int bx) { return bx >= 2 && bx <= 4; };
			auto disoccluded = [](int bx) { return bx >= 10 && bx <= 12; };
			auto uncovered = [](int bx) { return bx == 12; };
			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 1.0f, [&](int bx, int) {
				return std::array<float, 4>{ bx >= 13 ? 16.0f : 0.0f, 0.0f, disoccluded(bx) ? 0.0f : 1.0f, 0.0f }; }, field);
			const int bx = width / 16, by = height / 16;
			std::vector<float> mask(static_cast<size_t>(bx) * by * 4, 1.0f);
			for (int y = 0; y < by; ++y)
				for (int x = 0; x < bx; ++x)
					if (occluded(x) || disoccluded(x))
						mask[(static_cast<size_t>(y) * bx + x) * 4] = 0.0f;
			field.occlusion = MakeFloatTexture(gpu, bx, by, mask);
			std::string log;
			fixture.CaptureLog(&log);
			Interpolator::FrameInterpolator interpolator(fixture.Log(), gpu, true);
			interpolator.SetGrain(InterpolationPolicy::Grain::Blend);   // legacy: written before the grain path became the default
			const float t = 0.25f;   // nearer A: the hold would show A
			Dejudder::Planes out;
			Assert::IsTrue(interpolator.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), t,
				InterpolationPolicy::Fallback::Hold, out), InterpolatorError(interpolator, log).c_str());
			const std::vector<uint16_t> luma = DownloadPlane(gpu, out.luma);
			int checked = 0, right = 0;
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < 13 * 16; ++x)
				{
					const int blockX = x / 16;
					const size_t i = static_cast<size_t>(y) * width + x;
					double expected;
					if (occluded(blockX)) expected = a.luma[i];
					else if (uncovered(blockX)) expected = b.luma[i];
					else if (disoccluded(blockX)) expected = a.luma[i];   // no uncover: the hold (t < 0.5)
					else expected = (1.0 - t) * a.luma[i] + t * b.luma[i];
					++checked;
					right += std::abs(luma[i] - expected) <= 1.0;
				}
			Assert::AreEqual(checked, right, L"occluded: A alone; uncovered: B; new without uncover: the hold; elsewhere the time blend");
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// No valid vectors (an invalidation, no estimate for the pair): Stage B still draws
		// every refresh - hold shows the nearest frame whole, blend the time-weighted mix.
		TEST_METHOD(InterpolatorWithoutVectorsHoldsNearestOrBlends)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 128, height = 64;
			const DejudderFrame a = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame b = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - 8, y, 5); },
				[](int x, int y, int c) { return DejudderTexture((x - 4) * 2, y, 9 + c); });
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, a, planesA);
			UploadDejudderFrame(gpu, b, planesB);
			std::string log;
			fixture.CaptureLog(&log);
			Interpolator::FrameInterpolator interpolator(fixture.Log(), gpu, true);
			interpolator.SetGrain(InterpolationPolicy::Grain::Blend);   // legacy: written before the grain path became the default
			Interpolator::Motion none;   // no field, no trust
			for (float t : { 0.2f, 0.8f })
			{
				Dejudder::Planes out;
				Assert::IsTrue(interpolator.Run(planesA.planes, planesB.planes, none, t, InterpolationPolicy::Fallback::Hold, out),
					InterpolatorError(interpolator, log).c_str());
				Assert::IsTrue(DownloadPlane(gpu, out.luma) == (t < 0.5f ? a.luma : b.luma), L"hold: the nearest frame");
				Assert::IsTrue(interpolator.Run(planesA.planes, planesB.planes, none, t, InterpolationPolicy::Fallback::Blend, out),
					InterpolatorError(interpolator, log).c_str());
				const std::vector<uint16_t> luma = DownloadPlane(gpu, out.luma);
				for (size_t i = 0; i < luma.size(); ++i)
					if (std::abs(luma[i] - ((1.0 - t) * a.luma[i] + t * b.luma[i])) > 1.0)
						Assert::Fail(L"blend: the time-weighted mix");
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// HDR / 10-bit precision: a ramp over every 10-bit code (P010 layout: the code
		// in the top 10 bits), BTB and WTW included, and a PQ-coded ramp at 16 bits,
		// moved by whole pixels: the picture at the phase keeps every code exactly
		// (no 8-bit step, nothing clamped).
		TEST_METHOD(InterpolatorTenBitAndPqRampKeepPrecision)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int width = 1024 + 64, height = 32;
			static constexpr int dx = 32;
			auto tenBit = [](int x) { return static_cast<uint16_t>((std::min)((std::max)(x - 32, 0), 1023) << 6); };
			auto pq = [](int x) {
				// The PQ (SMPTE ST 2084) code of a luminance ramp 0..10000 nits, 16-bit.
				const double y = std::pow((std::min)((std::max)(x - 32, 0), 1023) / 1023.0, 3.0);
				const double m1 = 2610.0 / 16384.0, m2 = 2523.0 / 4096.0 * 128.0;
				const double c1 = 3424.0 / 4096.0, c2 = 2413.0 / 4096.0 * 32.0, c3 = 2392.0 / 4096.0 * 32.0;
				const double p = std::pow(y, m1);
				return static_cast<uint16_t>(std::lround(65535.0 * std::pow((c1 + c2 * p) / (1.0 + c3 * p), m2)));
			};
			std::string log;
			fixture.CaptureLog(&log);
			Interpolator::FrameInterpolator interpolator(fixture.Log(), gpu, true);
			interpolator.SetGrain(InterpolationPolicy::Grain::Blend);   // legacy: written before the grain path became the default
			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[](int, int) { return std::array<float, 4>{ static_cast<float>(dx), 0.0f, 1.0f, 0.0f }; }, field);
			for (int ramp = 0; ramp < 2; ++ramp)
			{
				auto code = [&](int x) { return ramp == 0 ? tenBit(x) : pq(x); };
				const DejudderFrame a = MakeDejudderFrame(width, height, [&](int x, int) { return code(x); },
					[&](int x, int, int c) { return static_cast<uint16_t>(c ? code(2 * x) : 32768); });
				const DejudderFrame b = MakeDejudderFrame(width, height, [&](int x, int) { return code(x - dx); },
					[&](int x, int, int c) { return static_cast<uint16_t>(c ? code(2 * (x - dx / 2)) : 32768); });
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, a, planesA);
				UploadDejudderFrame(gpu, b, planesB);
				for (int quarter = 1; quarter <= 3; ++quarter)
				{
					const int sx = dx * quarter / 4;
					Dejudder::Planes out;
					Assert::IsTrue(interpolator.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), 0.25f * quarter,
						InterpolationPolicy::Fallback::Hold, out), InterpolatorError(interpolator, log).c_str());
					const std::vector<uint16_t> luma = DownloadPlane(gpu, out.luma);
					for (int y = 0; y < height; ++y)
						for (int x = dx + 2; x < width - dx - 2; ++x)
						{
							const uint16_t got = luma[static_cast<size_t>(y) * width + x];
							if (got != code(x - sx))
								Assert::Fail((std::wstring(ramp == 0 ? L"10-bit" : L"PQ") + L" ramp code changed at x " +
									std::to_wstring(x) + L": " + std::to_wstring(got) + L" for " +
									std::to_wstring(code(x - sx))).c_str());
						}
					// Also verify chroma plane precision (Cb = 32768 constant, Cr = shifted ramp at half width).
					const std::vector<uint16_t> chroma = DownloadPlane(gpu, out.chroma);
					const int cw = width / 2, ch = height / 2, csx = sx / 2;
					for (int y = 0; y < ch; ++y)
						for (int x = dx / 2 + 2; x < cw - dx / 2 - 2; ++x)
						{
							const size_t idx = (static_cast<size_t>(y) * cw + x) * 2;
							Assert::AreEqual(static_cast<int>(32768), static_cast<int>(chroma[idx]),
								L"interpolated Cb must stay at 32768");
							const uint16_t gotCr = chroma[idx + 1];
							const uint16_t expCr = code(2 * (x - csx));
							if (std::abs(static_cast<int>(gotCr) - static_cast<int>(expCr)) > 1)
								Assert::Fail((std::wstring(ramp == 0 ? L"10-bit" : L"PQ") + L" chroma Cr changed at x " +
									std::to_wstring(x) + L": " + std::to_wstring(gotCr) + L" for " +
									std::to_wstring(expCr)).c_str());
						}
				}
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// W23-B3 J#6 (MC-INTERP GEM-138 residual): stillHere short-circuit returns a0 bit-for-bit on
		// stationary pixels without blanket-skipping moving regions; single cat_a/cat_b under EXACT_EQUAL
		// preserves exact equal moving samples bit-for-bit and preserves grain RMS on moving grain regions.
		BEGIN_TEST_METHOD_ATTRIBUTE(McInterpStillHereAndExactEqualBitExact)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(McInterpStillHereAndExactEqualBitExact)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();

			struct LogCaptureGuard
			{
				TargetLutGpuFixture* f = nullptr;
				LogCaptureGuard(TargetLutGpuFixture* fix, std::string* dst) : f(fix) { f->CaptureLog(dst); }
				~LogCaptureGuard() { if (f) f->CaptureLog(nullptr); }
				LogCaptureGuard(const LogCaptureGuard&) = delete;
				LogCaptureGuard& operator=(const LogCaptureGuard&) = delete;
			};

			auto hashU16 = [](const std::vector<uint16_t>& v) -> uint64_t {
				uint64_t h = 14695981039346656037ull;
				const uint8_t* p = reinterpret_cast<const uint8_t*>(v.data());
				const size_t n = v.size() * sizeof(uint16_t);
				for (size_t i = 0; i < n; ++i)
				{
					h ^= p[i];
					h *= 1099511628211ull;
				}
				return h;
			};

			const int width = 256, height = 128;
			const int dx = 4;
			auto baseSignal = [](double x, double y) -> double {
				return 32000.0 + 7000.0 * std::sin(6.283185307 * x / 31.0)
					+ 5000.0 * std::cos(6.283185307 * y / 29.0)
					+ 2500.0 * std::sin(6.283185307 * (x + y) / 13.0);
			};

			std::mt19937 rngA(13801u), rngB(13802u);
			std::normal_distribution<double> grainDist(0.0, 512.0);   // ~2.0 8-bit codes in 16-bit units

			DejudderFrame frameA, frameB;
			frameA.width = frameB.width = width;
			frameA.height = frameB.height = height;
			frameA.luma.resize(static_cast<size_t>(width) * height);
			frameB.luma.resize(static_cast<size_t>(width) * height);
			frameA.chroma.assign(static_cast<size_t>(width / 2) * height * 2, 32768u);
			frameB.chroma.assign(static_cast<size_t>(width / 2) * height * 2, 32768u);

			auto clampU16 = [](double v) -> uint16_t {
				return static_cast<uint16_t>(std::lround((std::min)(65535.0, (std::max)(0.0, v))));
			};

			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < width; ++x)
				{
					const size_t idx = static_cast<size_t>(y) * width + x;
					if (x < 128)
					{
						// Left half: stationary region with grain, bit-identical between A and B.
						const double g = grainDist(rngA);
						const uint16_t px = clampU16(baseSignal(x, y) + g);
						frameA.luma[idx] = px;
						frameB.luma[idx] = px;
					}
					else if (y < 64)
					{
						// Right-top strip: noiseless moving structure shifted by exact integer dx = 4 (exercises EXACT_EQUAL).
						frameA.luma[idx] = clampU16(baseSignal(x, y));
						frameB.luma[idx] = clampU16(baseSignal(x - dx, y));
					}
					else
					{
						// Right-bottom strip: moving structure shifted by dx = 4 + independent per-frame grain.
						const double gA = grainDist(rngA);
						const double gB = grainDist(rngB);
						frameA.luma[idx] = clampU16(baseSignal(x, y) + gA);
						frameB.luma[idx] = clampU16(baseSignal(x - dx, y) + gB);
					}
				}
			}

			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, frameA, planesA);
			UploadDejudderFrame(gpu, frameB, planesB);

			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[dx](int bx, int) -> std::array<float, 4> {
					if (bx < 4) return { 0.04f, -0.03f, 1.0f, 0.0f };   // dot(v,v) < 1/256 -> stillHere
					if (bx < 8) return { 0.30f, 0.20f, 1.0f, 0.0f };    // dot(v,v) < 0.25 && a0==b0 -> stillHere
					return { static_cast<float>(dx), 0.0f, 1.0f, 0.0f };
				}, field);

			std::string log;
			{
				LogCaptureGuard cap(&fixture, &log);
				Interpolator::FrameInterpolator preserveDefault(fixture.Log(), gpu, true);
				Interpolator::FrameInterpolator preserveExact(fixture.Log(), gpu, true);
				Interpolator::FrameInterpolator preserveExactRepeat(fixture.Log(), gpu, true);
				Interpolator::FrameInterpolator legacyBlend(fixture.Log(), gpu, true);
				preserveDefault.SetGrain(InterpolationPolicy::Grain::Preserve);
				preserveExact.SetGrain(InterpolationPolicy::Grain::Preserve);
				preserveExactRepeat.SetGrain(InterpolationPolicy::Grain::Preserve);
				legacyBlend.SetGrain(InterpolationPolicy::Grain::Blend);

				// Independent source grain RMS in the moving grain strip interior.
				auto stripGrainRms = [&](const std::vector<uint16_t>& img, double shiftX) -> double {
					double sq = 0.0;
					int n = 0;
					for (int y = 72; y < 112; ++y)
						for (int x = 148; x < 236; ++x)
						{
							const double d = static_cast<double>(img[static_cast<size_t>(y) * width + x])
								- baseSignal(static_cast<double>(x) - shiftX, static_cast<double>(y));
							sq += d * d;
							++n;
						}
					return std::sqrt(sq / static_cast<double>(n));
				};
				const double sourceGrainRms = stripGrainRms(frameA.luma, 0.0);
				Assert::IsTrue(sourceGrainRms > 350.0, L"synthetic moving strip carries real grain");

				for (float t : { 0.4f, 0.5f, 0.6f })
				{
					Dejudder::Planes outDef{}, outEx{}, outEx2{};
					Assert::IsTrue(preserveDefault.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), t,
						InterpolationPolicy::Fallback::Hold, outDef, 0, 0), InterpolatorError(preserveDefault, log).c_str());
					Assert::IsTrue(preserveExact.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), t,
						InterpolationPolicy::Fallback::Hold, outEx, width, height), InterpolatorError(preserveExact, log).c_str());
					Assert::IsTrue(preserveExactRepeat.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), t,
						InterpolationPolicy::Fallback::Hold, outEx2, width, height), InterpolatorError(preserveExactRepeat, log).c_str());

					const std::vector<uint16_t> lumaDef = DownloadPlane(gpu, outDef.luma);
					const std::vector<uint16_t> lumaEx = DownloadPlane(gpu, outEx.luma);
					const std::vector<uint16_t> lumaEx2 = DownloadPlane(gpu, outEx2.luma);

					// Deterministic capture-hash pin for EXACT_EQUAL path.
					Assert::AreEqual(hashU16(lumaEx), hashU16(lumaEx2), L"EXACT_EQUAL output hash is deterministic across runs");
					Assert::IsTrue(lumaEx == lumaEx2, L"EXACT_EQUAL output pixels are bit-identical across runs");

					// 1. Stationary stillHere interior (both sub-regions bx < 4 and 4 <= bx < 8): exact bit-for-bit a0.
					for (int y = 16; y < 112; ++y)
						for (int x = 16; x < 112; ++x)
						{
							const size_t idx = static_cast<size_t>(y) * width + x;
							Assert::AreEqual(static_cast<int>(frameA.luma[idx]), static_cast<int>(lumaDef[idx]),
								L"default mode: stationary stillHere pixel must match a0 bit-for-bit");
							Assert::AreEqual(static_cast<int>(frameA.luma[idx]), static_cast<int>(lumaEx[idx]),
								L"EXACT_EQUAL mode: stationary stillHere pixel must match a0 bit-for-bit");
						}

					// 2. Negative control: moving region genuinely moves (differs substantially from a0).
					double sumDiffDef = 0.0, sumDiffEx = 0.0;
					int maxDiffDef = 0, maxDiffEx = 0, countMove = 0;
					for (int y = 16; y < 112; ++y)
						for (int x = 144; x < 240; ++x)
						{
							const size_t idx = static_cast<size_t>(y) * width + x;
							const int dd = std::abs(static_cast<int>(lumaDef[idx]) - static_cast<int>(frameA.luma[idx]));
							const int de = std::abs(static_cast<int>(lumaEx[idx]) - static_cast<int>(frameA.luma[idx]));
							sumDiffDef += dd;
							sumDiffEx += de;
							if (dd > maxDiffDef) maxDiffDef = dd;
							if (de > maxDiffEx) maxDiffEx = de;
							++countMove;
						}
					Assert::IsTrue(sumDiffDef / countMove > 200.0 && maxDiffDef > 2000,
						L"negative control (default): moving region must differ strongly from a0");
					Assert::IsTrue(sumDiffEx / countMove > 200.0 && maxDiffEx > 2000,
						L"negative control (EXACT_EQUAL): moving region must differ strongly from a0");

					if (t == 0.5f)
					{
						// 3. EXACT_EQUAL exact sample pin on integer-shifted noiseless strip (pa = x-2, pb = x+2 -> ca == cb).
						for (int y = 16; y < 48; ++y)
							for (int x = 144; x < 240; ++x)
							{
								const uint16_t expected = frameA.luma[static_cast<size_t>(y) * width + (x - 2)];
								const uint16_t got = lumaEx[static_cast<size_t>(y) * width + x];
								Assert::AreEqual(static_cast<int>(expected), static_cast<int>(got),
									L"EXACT_EQUAL: equal moving samples ca==cb must be bit-exact");
							}

						// 4. Grain preservation on moving grain strip + Blend negative control on exact same input.
						Dejudder::Planes outBlend{};
						Assert::IsTrue(legacyBlend.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), t,
							InterpolationPolicy::Fallback::Hold, outBlend, width, height),
							InterpolatorError(legacyBlend, log).c_str());
						const std::vector<uint16_t> lumaBlend = DownloadPlane(gpu, outBlend.luma);
						const double ratioDef = stripGrainRms(lumaDef, 2.0) / sourceGrainRms;
						const double ratioEx = stripGrainRms(lumaEx, 2.0) / sourceGrainRms;
						const double ratioBlend = stripGrainRms(lumaBlend, 2.0) / sourceGrainRms;
						Assert::IsTrue(ratioDef > 0.85 && ratioDef < 1.15, L"default preserve keeps moving grain RMS");
						Assert::IsTrue(ratioEx > 0.85 && ratioEx < 1.15, L"EXACT_EQUAL preserve keeps moving grain RMS");
						Assert::IsTrue(ratioBlend < 0.80, L"negative control: Grain::Blend attenuates moving grain RMS below 0.80");
					}
				}
			}
			AssertCleanLibplaceboLog(log);
		}

		// W23-B3 J#6 / M2#1: 24p->120Hz (5 phases t = 0.0, 0.2, 0.4, 0.6, 0.8) for one source pair (seqA, seqB)
		// computes kBandMemo ONCE per source frame (fills == 2 total) and reuses cached bands across all interpolated
		// phases, with bit-exact output identity vs memo=nullptr fallback (which falls back on every interpolated phase).
		BEGIN_TEST_METHOD_ATTRIBUTE(McInterp24pTo120HzOneBandMemoComputePerFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(McInterp24pTo120HzOneBandMemoComputePerFrame)
		{
			namespace GB = Vpv::GrainBand;
			using Reg = VpSkeleton::SkeletonMemo::Registration;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();

			struct LogCaptureGuard
			{
				TargetLutGpuFixture* f = nullptr;
				LogCaptureGuard(TargetLutGpuFixture* fix, std::string* dst) : f(fix) { f->CaptureLog(dst); }
				~LogCaptureGuard() { if (f) f->CaptureLog(nullptr); }
				LogCaptureGuard(const LogCaptureGuard&) = delete;
				LogCaptureGuard& operator=(const LogCaptureGuard&) = delete;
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
			struct MemoGpuGuard
			{
				Vpv::Skeleton::OwnerGpuDevice ownerDev;
				VpSkeleton::SkeletonMemo memo;
				explicit MemoGpuGuard(pl_gpu g) : ownerDev(g) {}
				~MemoGpuGuard()
				{
					memo.ReleaseGpuSpots();
					ownerDev.Release();
				}
				MemoGpuGuard(const MemoGpuGuard&) = delete;
				MemoGpuGuard& operator=(const MemoGpuGuard&) = delete;
			};

			auto hashU16 = [](const std::vector<uint16_t>& v) -> uint64_t {
				uint64_t h = 14695981039346656037ull;
				const uint8_t* p = reinterpret_cast<const uint8_t*>(v.data());
				const size_t n = v.size() * sizeof(uint16_t);
				for (size_t i = 0; i < n; ++i)
				{
					h ^= p[i];
					h *= 1099511628211ull;
				}
				return h;
			};

			const int width = 256, height = 128;
			const int hw = (width + 1) / 2, hh = (height + 1) / 2;
			const double vx = 3.3, vy = 1.7;
			const GrainFrames gf = MakeGrainFrames(width, height, 2, vx, vy, 2.0, false, 73u);
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, gf.frames[0], planesA);
			UploadDejudderFrame(gpu, gf.frames[1], planesB);

			// Align halfA/halfB with FrameInterpolator's GPU LOW_HALF_BODY (vpu_half_luma_rgba_at on r16 luma).
			struct DispatchGuard
			{
				pl_dispatch dispatch = nullptr;
				explicit DispatchGuard(pl_dispatch d) : dispatch(d) {}
				~DispatchGuard() { if (dispatch) pl_dispatch_destroy(&dispatch); }
				DispatchGuard(const DispatchGuard&) = delete;
				DispatchGuard& operator=(const DispatchGuard&) = delete;
			} halfDisp(pl_dispatch_create(fixture.Log(), gpu));
			Assert::IsNotNull(halfDisp.dispatch, L"half-res P1 dispatch created");

			auto buildHalfR32F = [&](pl_tex fullLumaTex) {
				pl_tex_params p{};
				p.w = hw; p.h = hh; p.format = pl_find_named_fmt(gpu, "r32f"); p.sampleable = true; p.storable = true;
				pl_tex dst = pl_tex_create(gpu, &p);
				if (!dst)
					return static_cast<pl_tex>(nullptr);
				static const std::string halfHeader = VpUnit::HalfLuma::GlslRgbaAt();
				static const char* const kLowHalfBody = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y)
    imageStore(dst, q, vpu_half_luma_rgba_at(src, ivec2(0), q));
)GLSL";
				const pl_shader_desc descs[2] = { VpvGpu::Sampled("src", fullLumaTex, false), VpvGpu::Storage("dst", dst) };
				const VpvGpu::PassStatus st = VpvGpu::PassDetailed(halfDisp.dispatch, "test P1 half luma",
					halfHeader.c_str(), kLowHalfBody, descs, 2, nullptr, 0,
					VpvGpu::DispatchGroups(hw), VpvGpu::DispatchGroups(hh));
				if (st != VpvGpu::PassStatus::Ok)
				{
					pl_tex_destroy(gpu, &dst);
					return static_cast<pl_tex>(nullptr);
				}
				return dst;
			};

			TexGuard halfA(gpu, buildHalfR32F(planesA.planes.luma));
			TexGuard halfB(gpu, buildHalfR32F(planesB.planes.luma));
			Assert::IsTrue(halfA.tex && halfB.tex, L"half-res P1 textures created");

			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[vx, vy](int, int) { return std::array<float, 4>{ static_cast<float>(vx), static_cast<float>(vy), 1.0f, 0.0f }; }, field);

			MemoGpuGuard gpuMemo(gpu);
			int hostTag = 0;
			gpuMemo.memo.SetHost(&hostTag);
			gpuMemo.memo.SetRenderThread(std::this_thread::get_id());
			gpuMemo.memo.SetGpuDispatcherPresent(true);
			gpuMemo.memo.SetGpuBudget(true, uint64_t(1) << 28);
			gpuMemo.memo.SetGpuDevice(&gpuMemo.ownerDev);

			const uint64_t seqA = 200u, seqB = 201u;
			pl_tex halfAPtr = halfA.tex, halfBPtr = halfB.tex;
			VpSkeleton::OwnerFill p1Fill;
			p1Fill.view = true;
			p1Fill.frameScoped = true;
			p1Fill.fill = [halfAPtr, halfBPtr, hw, hh, seqA, seqB](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				pl_tex chosen = (req.seq == seqA) ? halfAPtr : (req.seq == seqB ? halfBPtr : nullptr);
				if (!chosen)
					return false;
				out.gpu.resource = const_cast<void*>(static_cast<const void*>(chosen));
				out.gpu.width = static_cast<uint32_t>(hw);
				out.gpu.height = static_cast<uint32_t>(hh);
				out.gpu.bytes = 0;
				return true;
			};
			Assert::IsTrue(gpuMemo.memo.RegisterOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Gpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP1HalfLuma), std::move(p1Fill)) == Reg::Registered);

			const std::shared_ptr<GB::Counters> counters = std::make_shared<GB::Counters>();
			const uint64_t reserve = GB::BandMemoReserveBytes(VpSkeleton::Dims{ static_cast<uint32_t>(width), static_cast<uint32_t>(height) });
			Assert::IsTrue(gpuMemo.memo.RegisterOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Gpu,
				GB::kBandMemoUnit, GB::MakeBandMemoOwnerFill(reserve, counters)) == Reg::Registered);

			// Luma-only local views (keep planesA/planesB intact for RAII teardown) so chroma fallback does not blur accounting.
			Dejudder::Planes aLumaOnly = planesA.planes;
			Dejudder::Planes bLumaOnly = planesB.planes;
			aLumaOnly.chroma = nullptr;
			bLumaOnly.chroma = nullptr;

			std::string log;
			{
				LogCaptureGuard cap(&fixture, &log);
				Interpolator::FrameInterpolator interpMemo(fixture.Log(), gpu, true);
				Interpolator::FrameInterpolator interpFallback(fixture.Log(), gpu, true);
				interpMemo.SetGrain(InterpolationPolicy::Grain::Preserve);
				interpFallback.SetGrain(InterpolationPolicy::Grain::Preserve);

				const float phases[5] = { 0.0f, 0.2f, 0.4f, 0.6f, 0.8f };
				std::vector<uint16_t> phaseLuma[5];
				for (int p = 0; p < 5; ++p)
				{
					Dejudder::Planes outMemo{}, outFb{};
					Assert::IsTrue(interpMemo.Run(aLumaOnly, bLumaOnly, InterpolatorMotion(field), phases[p],
						InterpolationPolicy::Fallback::Hold, outMemo, 0, 0, &gpuMemo.memo, seqA, seqB),
						InterpolatorError(interpMemo, log).c_str());
					Assert::IsTrue(interpFallback.Run(aLumaOnly, bLumaOnly, InterpolatorMotion(field), phases[p],
						InterpolationPolicy::Fallback::Hold, outFb, 0, 0, nullptr, seqA, seqB),
						InterpolatorError(interpFallback, log).c_str());

					const std::vector<uint16_t> lumaMemo = DownloadPlane(gpu, outMemo.luma);
					const std::vector<uint16_t> lumaFb = DownloadPlane(gpu, outFb.luma);
					if (!ExtendedRangeGpuProbe::OnHardwareGpu())
					{
						Assert::AreEqual(hashU16(lumaFb), hashU16(lumaMemo),
							L"24p->120Hz phase output hash with kBandMemo must match memo=nullptr fallback on WARP");
						Assert::IsTrue(lumaMemo == lumaFb,
							L"24p->120Hz phase output pixels with kBandMemo must match memo=nullptr fallback bit-for-bit on WARP");
					}
					else
					{
						Assert::AreEqual(lumaFb.size(), lumaMemo.size(), L"24p->120Hz phase output plane size mismatch");
						int maxLsbDiff = 0;
						for (size_t i = 0; i < lumaMemo.size(); ++i)
							maxLsbDiff = (std::max)(maxLsbDiff, std::abs(static_cast<int>(lumaMemo[i]) - static_cast<int>(lumaFb[i])));
						Assert::IsTrue(maxLsbDiff <= 1,
							(L"24p->120Hz phase output with kBandMemo must stay within <= 1 uint16_t LSB (1/64 of a 10-bit code) on hardware, got " +
								std::to_wstring(maxLsbDiff)).c_str());
					}
					phaseLuma[p] = lumaMemo;
				}

				// 1 compute for seqA + 1 compute for seqB across all 5 phases (phase 0.0 is passthrough; phases 0.2..0.8 reuse).
				Assert::AreEqual(uint64_t(2), counters->fills.load(),
					L"24p->120Hz must compute kBandMemo exactly ONCE for seqA and ONCE for seqB (fills == 2)");
				Assert::AreEqual(1ull, interpMemo.Passthroughs(), L"phase 0.0 is passthrough");
				Assert::AreEqual(4ull, interpMemo.GrainPreservedRuns(), L"phases 0.2, 0.4, 0.6, 0.8 run grain-preserved path");
				Assert::AreEqual(8ull, interpMemo.BandMemoHits(), L"all 4 interpolated phases hit kBandMemo for both seqA and seqB");
				Assert::AreEqual(0ull, interpMemo.BandMemoFallbacks(), L"zero BandMemo fallbacks on luma with memo registered");
				Assert::AreEqual(uint64_t(6), gpuMemo.memo.CountersOf(VpSkeleton::kBandMemo).reusedMemo,
					L"8 acquires minus 2 fills == 6 memo reuses across the 24p->120Hz cadence");

				// Negative control: without kBandMemo (memo=nullptr), every interpolated phase falls back (recomputes privately).
				Assert::AreEqual(1ull, interpFallback.Passthroughs(), L"fallback phase 0.0 is passthrough");
				Assert::AreEqual(4ull, interpFallback.GrainPreservedRuns(), L"fallback runs 4 interpolated phases");
				Assert::AreEqual(0ull, interpFallback.BandMemoHits(), L"memo=nullptr has zero BandMemo hits");
				Assert::AreEqual(8ull, interpFallback.BandMemoFallbacks(),
					L"negative control: memo=nullptr falls back on every interpolated phase (4 phases x 2 frames == 8)");
				Assert::IsFalse(interpFallback.LastBandMemoFallback().empty(),
					L"negative control: memo=nullptr records visible fallback reason");

				// Non-vacuity: interpolated phases 0.2 and 0.6 genuinely differ (not a frozen frame).
				Assert::AreNotEqual(hashU16(phaseLuma[1]), hashU16(phaseLuma[3]),
					L"phases t=0.2 and t=0.6 produce distinct interpolated frames");
				double sumDiff = 0.0;
				for (size_t i = 0; i < phaseLuma[1].size(); ++i)
					sumDiff += std::abs(static_cast<int>(phaseLuma[1][i]) - static_cast<int>(phaseLuma[3][i]));
				Assert::IsTrue(sumDiff / static_cast<double>(phaseLuma[1].size()) > 200.0,
					L"phases t=0.2 and t=0.6 differ substantially in luma");
			}
			AssertCleanLibplaceboLog(log);
		}

		// W23-Final J#7 (MC-CHURN GEM-147): FrameInterpolator stack descriptors + bitmask header cache parity across
		// distinct A!=B (Blend), identical A==B (#define src_b src_a), and Grain::Preserve (LowBand stack descriptors + PRESERVE_HEADER).
		TEST_METHOD(McChurnInterpolatorStackDescriptorsAndHeaderCacheParity)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const int width = 256, height = 128;
			const double vx = 4.0, vy = 2.0;
			const GrainFrames gf = MakeGrainFrames(width, height, 2, vx, vy, 2.0, false, 91u);
			DejudderGpuPlanes planesA, planesB;
			UploadDejudderFrame(gpu, gf.frames[0], planesA);
			UploadDejudderFrame(gpu, gf.frames[1], planesB);

			InterpolatorField field;
			MakeInterpolatorField(gpu, width, height, 1.0f,
				[vx, vy](int, int) { return std::array<float, 4>{ static_cast<float>(vx), static_cast<float>(vy), 1.0f, 0.0f }; }, field);

			Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
			auto meanAbsDiffU16 = [](const std::vector<uint16_t>& u, const std::vector<uint16_t>& v) -> double {
				Assert::AreEqual(u.size(), v.size());
				double sum = 0.0;
				for (size_t i = 0; i < u.size(); ++i)
					sum += std::abs(static_cast<int>(u[i]) - static_cast<int>(v[i]));
				return sum / static_cast<double>(u.size());
			};

			// (a) Distinct frames A != B, Blend mode (no grain bands, planeMask = 0), repeated calls bit-exact.
			interp.SetGrain(InterpolationPolicy::Grain::Blend);
			Dejudder::Planes outBlend1{}, outBlend2{};
			Assert::IsTrue(interp.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), 0.5f,
				InterpolationPolicy::Fallback::Hold, outBlend1), InterpolatorError(interp, log).c_str());
			const std::vector<uint16_t> blendLuma1 = DownloadPlane(gpu, outBlend1.luma);
			const std::vector<uint16_t> blendChroma1 = DownloadPlane(gpu, outBlend1.chroma);
			Assert::IsTrue(interp.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), 0.5f,
				InterpolationPolicy::Fallback::Hold, outBlend2), InterpolatorError(interp, log).c_str());
			const std::vector<uint16_t> blendLuma2 = DownloadPlane(gpu, outBlend2.luma);
			const std::vector<uint16_t> blendChroma2 = DownloadPlane(gpu, outBlend2.chroma);
			Assert::IsTrue(blendLuma1 == blendLuma2 && blendChroma1 == blendChroma2,
				L"Blend A!=B repeat must be bit-exact across cached header hit");

			// (b) Identical frames A == B, Blend mode (#define src_b src_a bitmask cache entry), repeated calls bit-exact.
			Dejudder::Planes outSame1{}, outSame2{};
			Assert::IsTrue(interp.Run(planesA.planes, planesA.planes, InterpolatorMotion(field), 0.5f,
				InterpolationPolicy::Fallback::Hold, outSame1), InterpolatorError(interp, log).c_str());
			const std::vector<uint16_t> sameLuma1 = DownloadPlane(gpu, outSame1.luma);
			Assert::IsTrue(interp.Run(planesA.planes, planesA.planes, InterpolatorMotion(field), 0.5f,
				InterpolationPolicy::Fallback::Hold, outSame2), InterpolatorError(interp, log).c_str());
			const std::vector<uint16_t> sameLuma2 = DownloadPlane(gpu, outSame2.luma);
			Assert::IsTrue(sameLuma1 == sameLuma2,
				L"Blend A==B (#define src_b src_a) repeat must be bit-exact");

			// Negative control: A != B at t = 0.5 genuinely interpolates between A and B (distinct from A == B identity).
			Assert::IsTrue(meanAbsDiffU16(blendLuma1, sameLuma1) > 200.0,
				L"negative control: A!=B at t=0.5 differs substantially from A==B");
			Assert::IsTrue(meanAbsDiffU16(blendLuma1, gf.frames[0].luma) > 200.0 &&
				meanAbsDiffU16(blendLuma1, gf.frames[1].luma) > 200.0,
				L"negative control: A!=B at t=0.5 genuinely interpolates between A and B (matches neither endpoint)");

			// (c) Grain::Preserve (LowBand stack descriptors + PRESERVE_HEADER cache entries for A!=B and A==B).
			interp.SetGrain(InterpolationPolicy::Grain::Preserve);
			Dejudder::Planes outPres1{}, outPres2{};
			Assert::IsTrue(interp.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), 0.5f,
				InterpolationPolicy::Fallback::Hold, outPres1), InterpolatorError(interp, log).c_str());
			const std::vector<uint16_t> presLuma1 = DownloadPlane(gpu, outPres1.luma);
			const std::vector<uint16_t> presChroma1 = DownloadPlane(gpu, outPres1.chroma);
			Assert::IsTrue(interp.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), 0.5f,
				InterpolationPolicy::Fallback::Hold, outPres2), InterpolatorError(interp, log).c_str());
			const std::vector<uint16_t> presLuma2 = DownloadPlane(gpu, outPres2.luma);
			const std::vector<uint16_t> presChroma2 = DownloadPlane(gpu, outPres2.chroma);
			Assert::IsTrue(presLuma1 == presLuma2 && presChroma1 == presChroma2,
				L"Grain::Preserve A!=B repeat must be bit-exact");
			Assert::IsTrue(interp.GrainPreservedRuns() >= 2ull, L"Grain::Preserve path actually executed");

			Dejudder::Planes outPresSame1{}, outPresSame2{};
			Assert::IsTrue(interp.Run(planesA.planes, planesA.planes, InterpolatorMotion(field), 0.5f,
				InterpolationPolicy::Fallback::Hold, outPresSame1), InterpolatorError(interp, log).c_str());
			const std::vector<uint16_t> presSame1 = DownloadPlane(gpu, outPresSame1.luma);
			Assert::IsTrue(interp.Run(planesA.planes, planesA.planes, InterpolatorMotion(field), 0.5f,
				InterpolationPolicy::Fallback::Hold, outPresSame2), InterpolatorError(interp, log).c_str());
			const std::vector<uint16_t> presSame2 = DownloadPlane(gpu, outPresSame2.luma);
			Assert::IsTrue(presSame1 == presSame2,
				L"Grain::Preserve A==B (#define src_b src_a + low_b low_a) repeat must be bit-exact");

			// Negative control: Grain::Preserve A!=B differs from both A==B and plain Blend on grainy moving frames.
			Assert::IsTrue(meanAbsDiffU16(presLuma1, presSame1) > 200.0,
				L"negative control: Grain::Preserve A!=B differs substantially from A==B");
			Assert::IsTrue(presLuma1 != blendLuma1,
				L"negative control: Grain::Preserve output differs from plain Blend on grainy frames");

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// W23-Audit-Fix1 POD1-H1 / POD1-M6 / MED-3: runtime WARP & host integration test verifying
		// Vpv::MotionHost::RunVpPhaseInterpolationHost wires SkeletonMemo + (seqA, seqB) + FallbackStatus::Registry,
		// FrameInterpolator::Run derives non-16px field_pitch (32x32) and occ_pitch (8x8) on WARP with disocclusion,
		// and Vpv::MotionHost::RenderedWarpSettings scales holdFeatherPx from referenceHeight.
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveCallSitesWireBandMemoStatusAndDerivedGridPitch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveCallSitesWireBandMemoStatusAndDerivedGridPitch)
		{
			namespace GB = Vpv::GrainBand;
			using Reg = VpSkeleton::SkeletonMemo::Registration;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;

			struct LogCaptureGuard
			{
				TargetLutGpuFixture* f = nullptr;
				LogCaptureGuard(TargetLutGpuFixture* fix, std::string* dst) : f(fix) { f->CaptureLog(dst); }
				~LogCaptureGuard() { if (f) f->CaptureLog(nullptr); }
				LogCaptureGuard(const LogCaptureGuard&) = delete;
				LogCaptureGuard& operator=(const LogCaptureGuard&) = delete;
			} logCap(&fixture, &log);

			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				TexGuard(const TexGuard&) = delete;
				TexGuard& operator=(const TexGuard&) = delete;
			};

			struct MemoGpuGuard
			{
				Vpv::Skeleton::OwnerGpuDevice ownerDev;
				VpSkeleton::SkeletonMemo memo;
				explicit MemoGpuGuard(pl_gpu g) : ownerDev(g) {}
				~MemoGpuGuard()
				{
					memo.ReleaseGpuSpots();
					ownerDev.Release();
				}
				MemoGpuGuard(const MemoGpuGuard&) = delete;
				MemoGpuGuard& operator=(const MemoGpuGuard&) = delete;
			};

			// 1. POD1-H1: Live Vpv::MotionHost::RunVpPhaseInterpolationHost runtime test with VectorEngine,
			// SkeletonMemo via ExtensionHub IExternalDemand, and FallbackStatus::Registry (happy path + negative controls).
			{
				struct HubScope
				{
					const void* host = nullptr;
					explicit HubScope(const void* h) : host(h)
					{
						Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
					}
					~HubScope()
					{
						if (host)
						{
							RendererExtension::LifecycleFacts lf;
							lf.host = host;
							lf.kind = RendererExtension::Lifecycle::Shutdown;
							Vpv::Hub::ExtensionHub::Instance().OnLifecycle(lf);
						}
						Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
					}
					HubScope(const HubScope&) = delete;
					HubScope& operator=(const HubScope&) = delete;
				};

				struct FakeDemandModule : Vpv::Hub::ISkeletonModule, Vpv::Skeleton::IExternalDemand
				{
					const void* expectedHost = nullptr;
					std::shared_ptr<VpSkeleton::SkeletonMemo> sharedMemo;
					bool serveMemo = false;

					const char* Name() const override { return "test.interpolator.external_demand"; }
					void* Query(const char* id) override
					{
						return (id && std::strcmp(id, Vpv::Skeleton::kExternalDemandQueryId) == 0)
							? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
					}
					void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
						const std::vector<VpSkeleton::ProductId>&) override {}
					void ClearExternalDemand(const void*, const void*) override {}
					Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
					{
						if (!serveMemo || h != expectedHost || !sharedMemo)
							return Vpv::Skeleton::FrameMemo();
						Vpv::Skeleton::FrameMemo fm;
						fm.memo = sharedMemo;
						fm.host = h;
						fm.seq = seq;
						return fm;
					}
				};

				int fakeHost = 0;
				HubScope hubScope(&fakeHost);

				const int width = 256, height = 128;
				const int hw = (width + 1) / 2, hh = (height + 1) / 2;
				const double vx = 3.5, vy = 1.5;
				const GrainFrames gf = MakeGrainFrames(width, height, 2, vx, vy, 2.0, false, 137u);
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, gf.frames[0], planesA);
				UploadDejudderFrame(gpu, gf.frames[1], planesB);

				auto uploadHalfR32F = [&](const std::vector<uint16_t>& fullLuma) {
					std::vector<float> half(static_cast<size_t>(hw) * hh, 0.0f);
					for (int qy = 0; qy < hh; ++qy)
						for (int qx = 0; qx < hw; ++qx)
						{
							const int x0 = (std::min)(2 * qx, width - 1), x1 = (std::min)(2 * qx + 1, width - 1);
							const int y0 = (std::min)(2 * qy, height - 1), y1 = (std::min)(2 * qy + 1, height - 1);
							const float a = static_cast<float>(fullLuma[static_cast<size_t>(y0) * width + x0]) / 65535.0f;
							const float b = static_cast<float>(fullLuma[static_cast<size_t>(y0) * width + x1]) / 65535.0f;
							const float c = static_cast<float>(fullLuma[static_cast<size_t>(y1) * width + x0]) / 65535.0f;
							const float d = static_cast<float>(fullLuma[static_cast<size_t>(y1) * width + x1]) / 65535.0f;
							half[static_cast<size_t>(qy) * hw + qx] = 0.25f * (a + b + c + d);
						}
					pl_tex_params p{};
					p.w = hw; p.h = hh; p.format = pl_find_named_fmt(gpu, "r32f"); p.sampleable = true; p.initial_data = half.data();
					return pl_tex_create(gpu, &p);
				};
				TexGuard halfA(gpu, uploadHalfR32F(gf.frames[0].luma));
				TexGuard halfB(gpu, uploadHalfR32F(gf.frames[1].luma));
				Assert::IsTrue(halfA.tex && halfB.tex, L"half-res P1 textures created");

				InterpolatorField field;
				MakeInterpolatorField(gpu, width, height, 1.0f,
					[vx, vy](int, int) { return std::array<float, 4>{ static_cast<float>(vx), static_cast<float>(vy), 1.0f, 0.0f }; }, field);

				MemoGpuGuard gpuMemo(gpu);
				std::shared_ptr<VpSkeleton::SkeletonMemo> memoAlias(&gpuMemo.memo, [](VpSkeleton::SkeletonMemo*) {});
				gpuMemo.memo.SetHost(&fakeHost);
				gpuMemo.memo.SetRenderThread(std::this_thread::get_id());
				gpuMemo.memo.SetGpuDispatcherPresent(true);
				gpuMemo.memo.SetGpuBudget(true, uint64_t(1) << 28);
				gpuMemo.memo.SetGpuDevice(&gpuMemo.ownerDev);

				const uint64_t seqA = 300u, seqB = 301u, seqPartialA = 302u, seqDeclinedB = 303u;
				pl_tex halfAPtr = halfA.tex, halfBPtr = halfB.tex;
				VpSkeleton::OwnerFill p1Fill;
				p1Fill.view = true;
				p1Fill.frameScoped = true;
				p1Fill.fill = [halfAPtr, halfBPtr, hw, hh, seqA, seqB, seqPartialA](
					const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					pl_tex chosen = (req.seq == seqA || req.seq == seqPartialA)
						? halfAPtr
						: (req.seq == seqB ? halfBPtr : nullptr);
					if (!chosen)
						return false;
					out.gpu.resource = const_cast<void*>(static_cast<const void*>(chosen));
					out.gpu.width = static_cast<uint32_t>(hw);
					out.gpu.height = static_cast<uint32_t>(hh);
					out.gpu.bytes = 0;
					return true;
				};
				Assert::IsTrue(gpuMemo.memo.RegisterOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP1HalfLuma), std::move(p1Fill)) == Reg::Registered);

				const std::shared_ptr<GB::Counters> counters = std::make_shared<GB::Counters>();
				const uint64_t reserve = GB::BandMemoReserveBytes(VpSkeleton::Dims{ static_cast<uint32_t>(width), static_cast<uint32_t>(height) });
				Assert::IsTrue(gpuMemo.memo.RegisterOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Gpu,
					GB::kBandMemoUnit, GB::MakeBandMemoOwnerFill(reserve, counters)) == Reg::Registered);

				auto demandPtr = std::unique_ptr<FakeDemandModule>(new FakeDemandModule());
				FakeDemandModule* demand = demandPtr.get();
				demand->expectedHost = &fakeHost;
				demand->sharedMemo = memoAlias;
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(demandPtr));

				VpMotion::VectorEngine vectorEngine(&fakeHost);
				VpvRenderer::Fields activeSettings;
				activeSettings.interpolationGrain = InterpolationPolicy::Grain::Preserve;
				activeSettings.interpolationFallback = InterpolationPolicy::Fallback::Hold;

				Vpv::Dejudder::ExtrasState extras;
				extras.vpPhaseSeqA = seqA;
				extras.vpPhaseSeqB = seqB;

				FallbackStatus::Registry fbRegistry;
				auto syncFb = [&](const FallbackCatalog::Decision& d) {
					if (d.engaged)
						fbRegistry.Engage(d.id, d.reason);
					else
						fbRegistry.Release(d.id);
				};

				// (a) Same-input negative control: SkeletonMemo absent (serveMemo = false) -> LastBandMemoFallback()
				// surfaces product.interpolator engaged in FallbackStatus::Registry.
				demand->serveMemo = false;
				std::unique_ptr<Interpolator::FrameInterpolator> hostInterp(
					new Interpolator::FrameInterpolator(fixture.Log(), gpu, true));
				Dejudder::Planes outFallback{};
				Assert::IsTrue(Vpv::MotionHost::RunVpPhaseInterpolationHost(&fakeHost, hostInterp, fixture.Log(), gpu, activeSettings,
					planesA.planes, planesB.planes, InterpolatorMotion(field), 0.5f, outFallback, vectorEngine, extras, 1000u, syncFb),
					InterpolatorError(*hostInterp, log).c_str());
				const std::vector<uint16_t> fbLuma = DownloadPlane(gpu, outFallback.luma);
				Assert::AreEqual(0ull, hostInterp->BandMemoHits(), L"negative control: absent memo has 0 kBandMemo hits");
				Assert::AreEqual(2ull, hostInterp->BandMemoFallbacks(), L"negative control: absent memo falls back on seqA + seqB luma");
				Assert::IsTrue(fbRegistry.Engaged("product.interpolator"),
					L"negative control: absent memo engages product.interpolator in FallbackStatus::Registry");

				// (b) Happy path on exact same frame pair + full YCbCr planes: SkeletonMemo active -> kBandMemo acquired
				// for seqA & seqB, chroma uses PrepareFallbackLow without clobbering luma status, and product.interpolator releases.
				demand->serveMemo = true;
				Dejudder::Planes outMemo{};
				Assert::IsTrue(Vpv::MotionHost::RunVpPhaseInterpolationHost(&fakeHost, hostInterp, fixture.Log(), gpu, activeSettings,
					planesA.planes, planesB.planes, InterpolatorMotion(field), 0.5f, outMemo, vectorEngine, extras, 1016u, syncFb),
					InterpolatorError(*hostInterp, log).c_str());
				const std::vector<uint16_t> memoLuma = DownloadPlane(gpu, outMemo.luma);
				Assert::AreEqual(2ull, hostInterp->BandMemoHits(), L"live RunVpPhaseInterpolationHost hits kBandMemo for seqA & seqB");
				Assert::AreEqual(uint64_t(2), counters->fills.load(), L"kBandMemo owner fill executed twice (seqA + seqB)");
				Assert::IsTrue(hostInterp->LastBandMemoFallback().empty(), L"chroma plane must not clobber luma BandMemo status");
				Assert::IsFalse(fbRegistry.Engaged("product.interpolator"),
					L"happy path: live kBandMemo releases product.interpolator in FallbackStatus::Registry");
				Assert::IsFalse(fbRegistry.Engaged("motion.consumers"), L"no consumer failure engaged on successful interpolation");
				Assert::IsTrue(memoLuma == fbLuma, L"kBandMemo output is bit-exact with private fallback output");

				// (c) Partial-pair declined kBandMemo owner fill on next pair (seq 302 hits kBandMemo, seq 303 declines P1 -> kBandMemo)
				// re-engages product.interpolator visibly with exact cause without seqA clobbering seqB's decline.
				extras.vpPhaseSeqA = seqPartialA;
				extras.vpPhaseSeqB = seqDeclinedB;
				Dejudder::Planes outDeclined{};
				Assert::IsTrue(Vpv::MotionHost::RunVpPhaseInterpolationHost(&fakeHost, hostInterp, fixture.Log(), gpu, activeSettings,
					planesA.planes, planesB.planes, InterpolatorMotion(field), 0.5f, outDeclined, vectorEngine, extras, 1032u, syncFb));
				Assert::AreEqual(3ull, hostInterp->BandMemoHits(), L"partial-pair decline still hits kBandMemo on seq 302");
				Assert::AreEqual(3ull, hostInterp->BandMemoFallbacks(), L"partial-pair decline increments BandMemoFallbacks on seq 303");
				Assert::IsTrue(fbRegistry.Engaged("product.interpolator"),
					L"declined kBandMemo re-engages product.interpolator visibly");
				Assert::IsTrue(fbRegistry.Heading().find("kBandMemo unavailable") != std::string::npos,
					L"FallbackStatus heading carries exact kBandMemo decline reason");

				// (d) S4 T-M1: Exercise the shared DejudderExtrasPresent raw-plane helper path
				// (MemoForHost + RunFrameInterpolationWithMemo) on both live memo recovery and absent-memo fallback.
				{
					const Vpv::Skeleton::FrameMemo fmLive = Vpv::Skeleton::MemoForHost(&fakeHost, seqA);
					Assert::IsTrue(fmLive.memo != nullptr, L"MemoForHost resolves registered FakeDemandModule memo");
					Dejudder::Planes outExtrasLive{};
					Assert::IsTrue(Vpv::MotionHost::RunFrameInterpolationWithMemo(*hostInterp, planesA.planes, planesB.planes,
						InterpolatorMotion(field), 0.5f, activeSettings.interpolationFallback, outExtrasLive,
						fmLive.memo.get(), seqA, seqB, syncFb), InterpolatorError(*hostInterp, log).c_str());
					Assert::AreEqual(5ull, hostInterp->BandMemoHits(), L"DejudderExtrasPresent shared helper hits kBandMemo for seqA & seqB");
					Assert::IsFalse(fbRegistry.Engaged("product.interpolator"),
						L"DejudderExtrasPresent shared helper releases product.interpolator when kBandMemo succeeds");

					demand->serveMemo = false;
					const Vpv::Skeleton::FrameMemo fmAbsent = Vpv::Skeleton::MemoForHost(&fakeHost, seqA);
					Assert::IsTrue(fmAbsent.memo == nullptr, L"absent memo control returns null FrameMemo");
					Dejudder::Planes outExtrasFallback{};
					Assert::IsTrue(Vpv::MotionHost::RunFrameInterpolationWithMemo(*hostInterp, planesA.planes, planesB.planes,
						InterpolatorMotion(field), 0.5f, activeSettings.interpolationFallback, outExtrasFallback,
						fmAbsent.memo.get(), seqA, seqB, syncFb), InterpolatorError(*hostInterp, log).c_str());
					Assert::IsTrue(fbRegistry.Engaged("product.interpolator"),
						L"DejudderExtrasPresent shared helper engages product.interpolator when MemoForHost is empty");
				}
			}

			// 2. POD1-M6: Real WARP GPU FrameInterpolator::Run with non-16px block & occlusion pitches
			// (32x32 field pitch = 8x4 texels, 8x8 occlusion pitch = 32x16 texels) on a sharp moving edge + disocclusion.
			{
				const int width = 256, height = 128;
				const int movePx = 16;
				// Frame A: background 10000 everywhere, foreground bright slab 50000 in x = [128, 192).
				// Frame B: foreground slab shifted +16 px to x = [144, 208); newly uncovered background 35000 in x = [96, 128).
				const DejudderFrame a = MakeDejudderFrame(width, height,
					[](int x, int) -> uint16_t { return (x >= 128 && x < 192) ? 50000u : 10000u; },
					[](int, int, int) -> uint16_t { return 32768u; });
				const DejudderFrame b = MakeDejudderFrame(width, height,
					[movePx](int x, int) -> uint16_t {
						if (x >= 128 + movePx && x < 192 + movePx) return 50000u;
						if (x >= 96 && x < 128) return 35000u;
						return 10000u;
					},
					[](int, int, int) -> uint16_t { return 32768u; });
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, a, planesA);
				UploadDejudderFrame(gpu, b, planesB);

				// Field on 32x32 px pitch (8x4 texels):
				//   bx = 0..2 (x = 0..95): trusted still (0, 0)
				//   bx = 3    (x = 96..127): untrusted disoccluded strip; neighbour bx = 4 (x = 128..159) moves +16 px right (away)
				//   bx = 4..7 (x = 128..255): trusted (+16, 0)
				const int fieldW = width / 32, fieldH = height / 32;   // 8 x 4 -> derived field_pitch = (32, 32)
				std::vector<float> fieldData(static_cast<size_t>(fieldW) * fieldH * 4, 0.0f);
				for (int fy = 0; fy < fieldH; ++fy)
					for (int fx = 0; fx < fieldW; ++fx)
					{
						float* cell = &fieldData[(static_cast<size_t>(fy) * fieldW + fx) * 4];
						cell[0] = (fx >= 4) ? static_cast<float>(movePx) : 0.0f;
						cell[1] = 0.0f;
						cell[2] = (fx == 3) ? 0.0f : 1.0f;
						cell[3] = 0.0f;
					}

				// Occlusion B mask on 8x8 px pitch (32x16 texels):
				//   ox = 12..15 (x = 96..127): 0.0 (new disoccluded content in B)
				//   elsewhere: 1.0
				const int occW = width / 8, occH = height / 8;   // 32 x 16 -> derived occ_pitch = (8, 8)
				std::vector<float> occData(static_cast<size_t>(occW) * occH * 4, 1.0f);
				for (int oy = 0; oy < occH; ++oy)
					for (int ox = 12; ox <= 15; ++ox)
						occData[(static_cast<size_t>(oy) * occW + ox) * 4] = 0.0f;

				TexGuard field32(gpu, MakeFloatTexture(gpu, fieldW, fieldH, fieldData));
				TexGuard trustTex(gpu, MakeFloatTexture(gpu, 1, 1, { 1.0f, 1.0f, 0.0f, 1.0f }));
				TexGuard occ8(gpu, MakeFloatTexture(gpu, occW, occH, occData));

				// Same-input negative control simulating hardcoded-16px indexing on the exact same 8x4 field & 32x16 occ_b:
				// build 16x8 textures (pitch = 16 px) holding `texelFetch(field32, clamp(bx16, 0, 7))` and
				// `texelFetch(occ8, clamp(bx16, 0, 31))` — the exact texels a hardcoded `/ 16.0` shader reads!
				const int grid16W = width / 16, grid16H = height / 16;
				std::vector<float> misField16(static_cast<size_t>(grid16W) * grid16H * 4, 0.0f);
				std::vector<float> misOcc16(static_cast<size_t>(grid16W) * grid16H * 4, 1.0f);
				for (int gy = 0; gy < grid16H; ++gy)
					for (int gx = 0; gx < grid16W; ++gx)
					{
						const int clampedFx = (std::min)(gx, fieldW - 1);
						const int clampedFy = (std::min)(gy, fieldH - 1);
						std::copy_n(&fieldData[(static_cast<size_t>(clampedFy) * fieldW + clampedFx) * 4], 4,
							&misField16[(static_cast<size_t>(gy) * grid16W + gx) * 4]);
						misOcc16[(static_cast<size_t>(gy) * grid16W + gx) * 4] =
							occData[(static_cast<size_t>(gy) * occW + gx) * 4];
					}
				TexGuard badField(gpu, MakeFloatTexture(gpu, grid16W, grid16H, misField16));
				TexGuard badOcc(gpu, MakeFloatTexture(gpu, grid16W, grid16H, misOcc16));

				Interpolator::Motion goodMotion{};
				goodMotion.field = field32.tex;
				goodMotion.frameTrust = trustTex.tex;
				goodMotion.occlusionB = occ8.tex;
				goodMotion.minTrustedShare = 0.25f;

				Interpolator::Motion hardcoded16Motion{};
				hardcoded16Motion.field = badField.tex;
				hardcoded16Motion.frameTrust = trustTex.tex;
				hardcoded16Motion.occlusionB = badOcc.tex;
				hardcoded16Motion.minTrustedShare = 0.25f;

				const float t = 0.25f;   // t * 16 = +4 px shift; Hold fallback without uncover would pick A (10000), uncover picks B (35000)
				for (auto grainMode : { InterpolationPolicy::Grain::Blend, InterpolationPolicy::Grain::Preserve })
				{
					Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
					interp.SetGrain(grainMode);
					Dejudder::Planes outGood{}, outBad{};
					Assert::IsTrue(interp.Run(planesA.planes, planesB.planes, goodMotion, t,
						InterpolationPolicy::Fallback::Hold, outGood), InterpolatorError(interp, log).c_str());
					const std::vector<uint16_t> lumaGood = DownloadPlane(gpu, outGood.luma);

					Assert::IsTrue(interp.Run(planesA.planes, planesB.planes, hardcoded16Motion, t,
						InterpolationPolicy::Fallback::Hold, outBad), InterpolatorError(interp, log).c_str());
					const std::vector<uint16_t> lumaBad = DownloadPlane(gpu, outBad.luma);

					// Disoccluded zone x in [100, 124) (interior of bx=3 at 32px pitch, ox=12..15 at 8px pitch):
					// derived pitch uncovers B (35000); hardcoded-16px reads bx=6..7 (+16 trusted) & ox=7..8 (1.0),
					// warping with wb=0.25 from A[x-4]=10000 and B[x+12] (35000 on x in [100,115] -> 16250; 10000 on x in [116,124) -> 10000,
					// plus half-res 18-px low-band tail in Grain::Preserve), failing to uncover B=35000 by > 18000 codes!
					for (int y = 16; y < height - 16; ++y)
					{
						for (int x = 100; x < 124; ++x)
						{
							const size_t idx = static_cast<size_t>(y) * width + x;
							Assert::IsTrue(std::abs(static_cast<int>(lumaGood[idx]) - 35000) <= 2,
								L"non-16px derived pitch (32px field + 8px occ) must uncover B=35000 in disoccluded strip");
							Assert::IsTrue(static_cast<int>(lumaBad[idx]) < 17000,
								L"negative control: hardcoded-16px coordinate mapping fails to uncover B=35000 in disoccluded strip");
							if (grainMode == InterpolationPolicy::Grain::Blend)
							{
								const int expectedBadBlend = (x <= 115) ? 16250 : 10000;
								Assert::IsTrue(std::abs(static_cast<int>(lumaBad[idx]) - expectedBadBlend) <= 2,
									L"negative control (Grain::Blend): hardcoded-16px yields mix(10000, B[x+12], 0.25)");
							}
						}
						// Shifted foreground slab interior at t = 0.25 (+4 px):
						// - Grain::Blend (Catmull-Rom radius 2 px): clean across x in [136, 192);
						// - Grain::Preserve (half-res LowRadius(3.0) = 18 full-px Gaussian + 16x16 workgroup gain):
						//   clean interior workgroup x in [160, 176) stays >= 20 px inside both A [128,192) and B [144,208) slabs.
						const int slabX0 = (grainMode == InterpolationPolicy::Grain::Preserve) ? 160 : 136;
						const int slabX1 = (grainMode == InterpolationPolicy::Grain::Preserve) ? 176 : 192;
						for (int x = slabX0; x < slabX1; ++x)
						{
							const size_t idx = static_cast<size_t>(y) * width + x;
							Assert::IsTrue(std::abs(static_cast<int>(lumaGood[idx]) - 50000) <= 2,
								L"non-16px 32x32 field warps foreground slab to x + 4 cleanly");
						}
					}
					// Across x in [116, 128), lb = x + 12 in [128, 140) lands in B=10000 so lumaBad stays ~10000 vs lumaGood=35000 (> 20000 diff).
					int misWarpedStill = 0;
					for (int x = 116; x < 128; ++x)
					{
						const size_t idx = static_cast<size_t>(height / 2) * width + x;
						if (std::abs(static_cast<int>(lumaBad[idx]) - static_cast<int>(lumaGood[idx])) > 20000)
							++misWarpedStill;
					}
					Assert::IsTrue(misWarpedStill == 12,
						L"negative control: hardcoded-16px mapping diverges across every pixel of the disoccluded strip");
				}
			}

			// 3. MED-3: Direct runtime verification of Vpv::MotionHost::RenderedWarpSettings holdFeatherPx scaling.
			{
				Dejudder::Settings ds1080 = DejudderTestSettings();
				ds1080.holdFeatherPx = 6.0f;
				ds1080.referenceHeight = 1080.0f;
				Dejudder::MotionWarp warp1080(fixture.Log(), gpu, ds1080);
				const Dejudder::Settings out2160From1080 = Vpv::MotionHost::RenderedWarpSettings(warp1080, 2160);
				Assert::AreEqual(12.0f, out2160From1080.holdFeatherPx, 1e-5f,
					L"MED-3: referenceHeight=1080 at outputHeight=2160 scales holdFeatherPx by 2160/1080 = 2.0x");
				const Dejudder::Settings out1440From1080 = Vpv::MotionHost::RenderedWarpSettings(warp1080, 1440);
				Assert::AreEqual(8.0f, out1440From1080.holdFeatherPx, 1e-5f,
					L"MED-3: referenceHeight=1080 at outputHeight=1440 scales holdFeatherPx by 1440/1080 = 4/3");

				Dejudder::Settings ds2160 = ds1080;
				ds2160.referenceHeight = 2160.0f;
				Dejudder::MotionWarp warp2160(fixture.Log(), gpu, ds2160);
				const Dejudder::Settings out2160From2160 = Vpv::MotionHost::RenderedWarpSettings(warp2160, 2160);
				Assert::AreEqual(6.0f, out2160From2160.holdFeatherPx, 1e-5f,
					L"MED-3: referenceHeight=2160 at outputHeight=2160 keeps holdFeatherPx 1.0x");
				Assert::AreNotEqual(out2160From1080.holdFeatherPx, out2160From2160.holdFeatherPx,
					L"negative control: hardcoded 2160.0f would collapse referenceHeight=1080 onto 1.0x");

				const Dejudder::Settings outZeroH = Vpv::MotionHost::RenderedWarpSettings(warp1080, 0);
				Assert::AreEqual(6.0f, outZeroH.holdFeatherPx, 1e-5f,
					L"outputHeight=0 guard preserves unscaled holdFeatherPx");
			}

			AssertCleanLibplaceboLog(log);
		}

		// W4-6.2 (T1#2):
		// 1. Panning low-texture sky gradient with untrusted block field + valid P7 homography (+ P8 Camera vs Object labels)
		//    tracks exact phase t=0.5 (RMSE < 0.5 10-bit code) vs hasHomography=false negative control (Hold position error).
		// 2. Foreground moving over panning textured background warps revealed disoccluded background by v_bg in BOTH
		//    Grain::Blend and Grain::Preserve modes vs unwarped b0 negative control.
		// 3. Soft bilinear + grain-invariant photometric occlusion eliminates hard 16x16 seam jumps and sub-block ghosting
		//    vs softOcclusion=false negative control.
		// 4. stillHere & EXACT_EQUAL remain 100% bit-exact (maxDiff == 0) and BTB/WTW float values pass unclamped.
		TEST_METHOD(T12HomographyFallbackDisocclusionBgWarpSoftOcclusionAndStillExact)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				TexGuard(const TexGuard&) = delete;
				TexGuard& operator=(const TexGuard&) = delete;
			};

			const int width = 256, height = 128;
			const int bxCount = width / 16, byCount = height / 16;   // 16 x 8

			// 1. Panning sky gradient (dx = 8, dy = 4 px/frame): central blocks [4..11] x [2..5] untrusted in P3;
			//    P8 marks blocks [4..9] as Camera (1) and blocks [10..11] as Object (2).
			{
				const int dx = 8, dy = 4;
				auto skyCode = [](double x, double y) -> uint16_t {
					const double v = 16384.0 + 180.0 * x + 120.0 * y;
					return static_cast<uint16_t>((std::min)(65535.0, (std::max)(0.0, std::floor(v + 0.5))));
				};
				const DejudderFrame a = MakeDejudderFrame(width, height,
					[&](int x, int y) { return skyCode(x, y); },
					[](int, int, int) -> uint16_t { return 32768u; });
				const DejudderFrame b = MakeDejudderFrame(width, height,
					[&](int x, int y) { return skyCode(x - dx, y - dy); },
					[](int, int, int) -> uint16_t { return 32768u; });
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, a, planesA);
				UploadDejudderFrame(gpu, b, planesB);

				auto untrustedSky = [](int bx, int by) { return bx >= 4 && bx <= 11 && by >= 2 && by <= 5; };
				InterpolatorField field;
				MakeInterpolatorField(gpu, width, height, 0.65f, [&](int bx, int by) {
					return std::array<float, 4>{ static_cast<float>(dx), static_cast<float>(dy),
						untrustedSky(bx, by) ? 0.0f : 1.0f, 0.0f };
				}, field);

				std::vector<float> p8Data(size_t(bxCount) * size_t(byCount) * 4u, 0.0f);
				for (int by = 0; by < byCount; ++by)
					for (int bx = 0; bx < bxCount; ++bx)
						p8Data[(size_t(by) * size_t(bxCount) + size_t(bx)) * 4u + 3u] = (bx >= 10 && bx <= 11) ? 2.0f : 1.0f;
				TexGuard labelsTex(gpu, MakeFloatTexture(gpu, bxCount, byCount, p8Data));

				Interpolator::Motion mNaive = InterpolatorMotion(field);
				mNaive.hasHomography = false;

				Interpolator::Motion mHomog = InterpolatorMotion(field);
				mHomog.hasHomography = true;
				mHomog.homography[0] = 1.0f; mHomog.homography[1] = 0.0f; mHomog.homography[2] = static_cast<float>(dx);
				mHomog.homography[3] = 0.0f; mHomog.homography[4] = 1.0f; mHomog.homography[5] = static_cast<float>(dy);
				mHomog.homography[6] = 0.0f; mHomog.homography[7] = 0.0f; mHomog.homography[8] = 1.0f;
				mHomog.cameraLabels = labelsTex.tex;

				for (const InterpolationPolicy::Grain mode : { InterpolationPolicy::Grain::Blend, InterpolationPolicy::Grain::Preserve })
				{
					Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
					interp.SetGrain(mode);
					Dejudder::Planes outNaive{}, outHomog{};
					Assert::IsTrue(interp.Run(planesA.planes, planesB.planes, mNaive, 0.4f,
						InterpolationPolicy::Fallback::Hold, outNaive), InterpolatorError(interp, log).c_str());
					const std::vector<uint16_t> lumaNaive = DownloadPlane(gpu, outNaive.luma);

					Assert::IsTrue(interp.Run(planesA.planes, planesB.planes, mHomog, 0.4f,
						InterpolationPolicy::Fallback::Hold, outHomog), InterpolatorError(interp, log).c_str());
					const std::vector<uint16_t> lumaHomog = DownloadPlane(gpu, outHomog.luma);

					Assert::AreEqual(1ull, interp.HomographyFallbacks(), L"T1#2: hasHomography=false increments HomographyFallbacks");
					Assert::AreEqual(1ull, interp.HomographyHits(), L"T1#2: hasHomography=true increments HomographyHits");
					Assert::AreEqual(1ull, interp.CameraLabelFallbacks(), L"T1#2: null labels increments CameraLabelFallbacks");
					Assert::AreEqual(1ull, interp.CameraLabelHits(), L"T1#2: bound P8 labels increments CameraLabelHits");

					// Camera-labelled untrusted sky interior x in [72, 152), y in [40, 88):
					double sqHomog10 = 0.0, sqNaive10 = 0.0;
					int skyN = 0;
					for (int y = 40; y < 88; ++y)
						for (int x = 72; x < 152; ++x)
						{
							const double truth16 = skyCode(x - 0.4 * dx, y - 0.4 * dy);
							const size_t i = size_t(y) * size_t(width) + size_t(x);
							const double eh10 = (double(lumaHomog[i]) - truth16) / 64.0;
							const double en10 = (double(lumaNaive[i]) - truth16) / 64.0;
							sqHomog10 += eh10 * eh10;
							sqNaive10 += en10 * en10;
							++skyN;
						}
					const double rmseHomog10 = std::sqrt(sqHomog10 / double(skyN));
					const double rmseNaive10 = std::sqrt(sqNaive10 / double(skyN));
					Assert::IsTrue(rmseNaive10 > 10.0,
						L"T1#2 negative control: without P7 homography, untrusted sky holds A with > 10 10-bit code RMSE");
					Assert::IsTrue(rmseHomog10 < 0.5,
						(L"T1#2: P7 homography fallback tracks panning sky within < 0.5 10-bit code; RMSE=" + std::to_wstring(rmseHomog10)).c_str());

					// P8 == Object untrusted block (bx=10..11 -> x in [164, 188)) is NOT overwritten by camera homography (holds a0 at t=0.4).
					for (int y = 40; y < 88; ++y)
						for (int x = 164; x < 188; ++x)
						{
							const size_t i = size_t(y) * size_t(width) + size_t(x);
							Assert::AreEqual(a.luma[i], lumaHomog[i],
								L"T1#2: untrusted P8==Object block is not overwritten by camera homography");
						}
				}
			}

			// 2. Disocclusion v_bg warp (foreground moving +16 px right over textured background panning +4 px right):
			//    revealed strip bx = 6 (x in [96, 112)) warps B at pb = lp + (1 - phase) * v_bg instead of stamping unwarped b0!
			{
				const double bgVx = 4.0, fgVx = 16.0;
				auto bgPattern = [](double x, double y) -> uint16_t {
					const double v = 30000.0 + 12000.0 * std::sin(2.0 * 3.14159265358979323846 * x / 20.0)
						+ 4000.0 * std::cos(2.0 * 3.14159265358979323846 * y / 24.0);
					return static_cast<uint16_t>((std::min)(65535.0, (std::max)(0.0, std::floor(v + 0.5))));
				};
				// Frame A: foreground bright slab 58000 at x in [96, 160), panning background elsewhere.
				// Frame B: foreground slab moved +16 px to x in [112, 176), revealing panned background bgPattern(x - 4, y) in [96, 112).
				const DejudderFrame a = MakeDejudderFrame(width, height,
					[&](int x, int y) -> uint16_t { return (x >= 96 && x < 160) ? 58000u : bgPattern(x, y); },
					[](int, int, int) -> uint16_t { return 32768u; });
				const DejudderFrame b = MakeDejudderFrame(width, height,
					[&](int x, int y) -> uint16_t { return (x >= 112 && x < 176) ? 58000u : bgPattern(x - bgVx, y); },
					[](int, int, int) -> uint16_t { return 32768u; });
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, a, planesA);
				UploadDejudderFrame(gpu, b, planesB);

				// Field: bx = 0..5 trusted (+4, 0) panning bg; bx = 6 untrusted disoccluded strip; bx = 7..9 trusted (+16, 0) fg; bx = 10..15 (+4, 0).
				InterpolatorField field;
				MakeInterpolatorField(gpu, width, height, 0.90f, [&](int bx, int) {
					if (bx == 6) return std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 0.0f };
					if (bx >= 7 && bx <= 9) return std::array<float, 4>{ static_cast<float>(fgVx), 0.0f, 1.0f, 0.0f };
					return std::array<float, 4>{ static_cast<float>(bgVx), 0.0f, 1.0f, 0.0f };
				}, field);
				std::vector<float> occData(size_t(bxCount) * size_t(byCount) * 4u, 1.0f);
				for (int by = 0; by < byCount; ++by)
					occData[(size_t(by) * size_t(bxCount) + 6u) * 4u] = 0.0f;
				field.occlusion = MakeFloatTexture(gpu, bxCount, byCount, occData);

				for (const InterpolationPolicy::Grain mode : { InterpolationPolicy::Grain::Blend, InterpolationPolicy::Grain::Preserve })
				{
					Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
					interp.SetGrain(mode);
					Dejudder::Planes out{};
					Assert::IsTrue(interp.Run(planesA.planes, planesB.planes, InterpolatorMotion(field), 0.5f,
						InterpolationPolicy::Fallback::Hold, out), InterpolatorError(interp, log).c_str());
					const std::vector<uint16_t> luma = DownloadPlane(gpu, out.luma);

					// At t = 0.5, true background at x is bgPattern(x - 2, y); naive unwarped b0 is bgPattern(x - 4, y) (2 px off!).
					double sqWarped = 0.0, sqUnwarpedB0 = 0.0;
					int n = 0;
					const int xLo = (mode == InterpolationPolicy::Grain::Preserve) ? 98 : 98;
					const int xHi = (mode == InterpolationPolicy::Grain::Preserve) ? 106 : 110;
					for (int y = 24; y < height - 24; ++y)
						for (int x = xLo; x < xHi; ++x)
						{
							const size_t i = size_t(y) * size_t(width) + size_t(x);
							const double truth = bgPattern(x - 0.5 * bgVx, y);
							const double ew = double(luma[i]) - truth;
							const double eb0 = double(b.luma[i]) - truth;
							sqWarped += ew * ew;
							sqUnwarpedB0 += eb0 * eb0;
							++n;
						}
					const double rmseWarped = std::sqrt(sqWarped / double(n));
					const double rmseB0 = std::sqrt(sqUnwarpedB0 / double(n));
					Assert::IsTrue(rmseB0 > 4000.0, L"T1#2 negative control: unwarped b0 has large 2-px misalignment error");
					Assert::IsTrue(rmseWarped < 0.15 * rmseB0,
						(L"T1#2: v_bg disocclusion warp aligns revealed background (warped=" + std::to_wstring(rmseWarped) +
							L" vs unwarped b0=" + std::to_wstring(rmseB0) + L")").c_str());
				}
			}

			// 3. Soft bilinear + photometric occlusion vs hard occlusion negative control:
			//    (a) Smooth transition across occ_b 0 -> 1 block seam (no 1-px step cliff at x = 127 -> 128);
			//    (b) Sub-block photometric mismatch (occ_b = 1, |sa - sb| = 24000 at t = 0.25) avoids ghosting in soft mode.
			{
				const DejudderFrame a = MakeDejudderFrame(width, height,
					[](int, int) -> uint16_t { return 12000u; },
					[](int, int, int) -> uint16_t { return 32768u; });
				const DejudderFrame b = MakeDejudderFrame(width, height,
					[](int x, int) -> uint16_t { return x < 160 ? 15200u : 36000u; },   // mild diff 3200 (< sigma_p) on left, huge 24000 on right
					[](int, int, int) -> uint16_t { return 32768u; });
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, a, planesA);
				UploadDejudderFrame(gpu, b, planesB);

				// Zero-motion trusted field everywhere; occ_b = 0 for bx < 8 (x < 128), occ_b = 1 for bx >= 8 (x >= 128).
				InterpolatorField field;
				MakeInterpolatorField(gpu, width, height, 1.0f, [](int, int) {
					return std::array<float, 4>{ 1.0f, 0.0f, 1.0f, 0.0f };   // 1 px > 1/16 px so not stillHere
				}, field);
				std::vector<float> occSeam(size_t(bxCount) * size_t(byCount) * 4u, 1.0f);
				for (int by = 0; by < byCount; ++by)
					for (int bx = 0; bx < 8; ++bx)
						occSeam[(size_t(by) * size_t(bxCount) + size_t(bx)) * 4u] = 0.0f;
				field.occlusion = MakeFloatTexture(gpu, bxCount, byCount, occSeam);

				Interpolator::Motion mHard = InterpolatorMotion(field);
				mHard.softOcclusion = false;
				Interpolator::Motion mSoft = InterpolatorMotion(field);
				mSoft.softOcclusion = true;

				Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
				interp.SetGrain(InterpolationPolicy::Grain::Blend);
				Dejudder::Planes outHard{}, outSoft{};
				Assert::IsTrue(interp.Run(planesA.planes, planesB.planes, mHard, 0.25f, InterpolationPolicy::Fallback::Hold, outHard));
				const std::vector<uint16_t> lumaHard = DownloadPlane(gpu, outHard.luma);
				Assert::IsTrue(interp.Run(planesA.planes, planesB.planes, mSoft, 0.25f, InterpolationPolicy::Fallback::Hold, outSoft));
				const std::vector<uint16_t> lumaSoft = DownloadPlane(gpu, outSoft.luma);

				// Across occ_b boundary (lb = x + 0.5 + 0.75 -> crosses 128 between x=126 and x=127):
				const int yMid = height / 2;
				int maxHardStep = 0, maxSoftStep = 0;
				for (int x = 116; x < 140; ++x)
				{
					const size_t i0 = size_t(yMid) * size_t(width) + size_t(x);
					maxHardStep = (std::max)(maxHardStep, std::abs(int(lumaHard[i0 + 1]) - int(lumaHard[i0])));
					maxSoftStep = (std::max)(maxSoftStep, std::abs(int(lumaSoft[i0 + 1]) - int(lumaSoft[i0])));
				}
				Assert::IsTrue(maxHardStep >= 700,
					L"T1#2 negative control: hard binary occ_b produces >= 700-unit step jump at 16x16 block seam");
				Assert::IsTrue(maxSoftStep <= 120,
					L"T1#2: bilinear soft occlusion smooths the 16x16 occ_b boundary without a step cliff");

				// Right zone x = 200 (occ_b = 1, |sa - sb| = 24000 >> sigma_p at t = 0.25):
				// hard mode ghosts 0.75 * 12000 + 0.25 * 36000 = 18000; soft mode drops c_photo -> 0 and holds nearer A = 12000!
				const size_t idxSubOcc = size_t(yMid) * size_t(width) + 200u;
				Assert::IsTrue(std::abs(int(lumaHard[idxSubOcc]) - 18000) <= 5,
					L"T1#2 negative control: hard occlusion ghosts 25% of unmasked occluder B onto A");
				Assert::IsTrue(std::abs(int(lumaSoft[idxSubOcc]) - 12000) <= 10,
					L"T1#2: photometric soft occlusion suppresses unmasked ghosting and holds nearer A");
			}

			// 4. stillHere + EXACT_EQUAL bit-exactness pin (maxDiff == 0) + float BTB/WTW unclamped carry.
			{
				const DejudderFrame stillFrame = MakeDejudderFrame(width, height,
					[](int x, int y) { return DejudderTexture(x, y); },
					[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, stillFrame, planesA);
				UploadDejudderFrame(gpu, stillFrame, planesB);

				InterpolatorField stillField;
				MakeInterpolatorField(gpu, width, height, 1.0f, [](int, int) {
					return std::array<float, 4>{ 0.0f, 0.0f, 1.0f, 0.0f };
				}, stillField);
				Interpolator::Motion m = InterpolatorMotion(stillField);
				m.softOcclusion = true;
				m.hasHomography = true;   // identity homography

				for (const InterpolationPolicy::Grain mode : { InterpolationPolicy::Grain::Blend, InterpolationPolicy::Grain::Preserve })
				{
					Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
					interp.SetGrain(mode);
					Dejudder::Planes out{};
					Assert::IsTrue(interp.Run(planesA.planes, planesB.planes, m, 0.5f,
						InterpolationPolicy::Fallback::Hold, out, width, height), InterpolatorError(interp, log).c_str());
					Assert::IsTrue(DownloadPlane(gpu, out.luma) == stillFrame.luma,
						L"T1#2: stillHere + EXACT_EQUAL stays 100% bit-exact on luma with softOcclusion + homography");
					Assert::IsTrue(DownloadPlane(gpu, out.chroma) == stillFrame.chroma,
						L"T1#2: stillHere + EXACT_EQUAL stays 100% bit-exact on chroma with softOcclusion + homography");
				}

				// Extended-range float BTB (-0.15f) and WTW (+1.25f) planes panned +4 px pass through unclamped.
				pl_fmt f32Fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE | PL_FMT_CAP_LINEAR));
				if (f32Fmt)
				{
					std::vector<float> fltA(size_t(width) * size_t(height), 0.5f), fltB(size_t(width) * size_t(height), 0.5f);
					for (int y = 0; y < height; ++y)
						for (int x = 0; x < width; ++x)
						{
							fltA[size_t(y) * size_t(width) + size_t(x)] = (x < 128) ? -0.15f : 1.25f;
							fltB[size_t(y) * size_t(width) + size_t(x)] = (x < 132) ? -0.15f : 1.25f;
						}
					auto makeFlt = [&](const std::vector<float>& src) -> pl_tex {
						pl_tex_params p{};
						p.w = width; p.h = height; p.format = f32Fmt;
						p.sampleable = true; p.storable = true; p.host_readable = true; p.initial_data = src.data();
						return pl_tex_create(gpu, &p);
					};
					TexGuard fa(gpu, makeFlt(fltA)), fb(gpu, makeFlt(fltB));
					InterpolatorField pan4Field;
					MakeInterpolatorField(gpu, width, height, 0.5f, [](int bx, int) {
						return std::array<float, 4>{ 4.0f, 0.0f, bx < 8 ? 0.0f : 1.0f, 0.0f };   // left half uses homography!
					}, pan4Field);
					Interpolator::Motion mf = InterpolatorMotion(pan4Field);
					mf.softOcclusion = true;
					mf.hasHomography = true;
					mf.homography[2] = 4.0f;
					Dejudder::Planes pa{}, pb{}, pout{};
					pa.luma = fa.tex; pb.luma = fb.tex;
					for (const InterpolationPolicy::Grain mode : { InterpolationPolicy::Grain::Blend, InterpolationPolicy::Grain::Preserve })
					{
						Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
						interp.SetGrain(mode);
						Assert::IsTrue(interp.Run(pa, pb, mf, 0.5f, InterpolationPolicy::Fallback::Hold, pout),
							InterpolatorError(interp, log).c_str());
						std::vector<float> got(size_t(width) * size_t(height), 0.0f);
						pl_tex_transfer_params d{}; d.tex = pout.luma; d.ptr = got.data();
						Assert::IsTrue(pl_tex_download(gpu, &d));
						Assert::AreEqual(-0.15f, got[size_t(64) * size_t(width) + 64u], 1e-5f, L"T1#2: BTB < 0 unclamped");
						Assert::AreEqual(1.25f, got[size_t(64) * size_t(width) + 192u], 1e-5f, L"T1#2: WTW > 1 unclamped");
					}
				}
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Step5BFastObjectOrientedShutterCapsuleAndTwoLegBounceDisocclusionGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step5BFastObjectOrientedShutterCapsuleAndTwoLegBounceDisocclusionGpu)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const int width = 256, height = 144;
			const pl_fmt f32Fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(f32Fmt);

			// Background is static (0.20f) with a subtle horizontal gradient; an elongated shutter-blurred ball bounces off the court:
			// p0 = (80, 60) -> bounce apex p*(0.5) = (128, 104) -> p1 = (176, 60).
			// Also place a bright stationary marker at the straight-chord midpoint (128, 60) in BOTH frames so a 1-leg straight chord
			// mistakenly treats (128, 60) as ball trail while missing the true bounce apex (128, 104)!
			auto paintCapsule = [](std::vector<float>& img, int w, int h, float cx, float cy, float hx, float hy, float r, float val)
			{
				const float len2 = hx * hx + hy * hy;
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const float dx = (static_cast<float>(x) + 0.5f) - cx;
						const float dy = (static_cast<float>(y) + 0.5f) - cy;
						const float t = len2 > 1e-4f ? (std::max)(-1.0f, (std::min)(1.0f, (dx * hx + dy * hy) / len2)) : 0.0f;
						const float d = std::hypot(dx - t * hx, dy - t * hy);
						if (d <= r)
							img[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = val;
					}
				}
			};

			std::vector<float> imgA(static_cast<size_t>(width * height), 0.20f);
			std::vector<float> imgB(static_cast<size_t>(width * height), 0.20f);
			// Oriented shutter blur wings (hx = 11 px, hy = 0 px, minor radius = 4 px, bright luma = 0.92f).
			paintCapsule(imgA, width, height, 80.0f, 60.0f, 11.0f, 0.0f, 4.0f, 0.92f);
			paintCapsule(imgB, width, height, 176.0f, 60.0f, 11.0f, 0.0f, 4.0f, 0.92f);

			auto uploadF32 = [&](const std::vector<float>& src) -> pl_tex
			{
				pl_tex_params tp{};
				tp.w = width; tp.h = height; tp.format = f32Fmt;
				tp.sampleable = true; tp.storable = true; tp.host_readable = true; tp.initial_data = src.data();
				return pl_tex_create(gpu, &tp);
			};
			struct LocalTexGuard
			{
				pl_gpu g = nullptr;
				pl_tex tex = nullptr;
				LocalTexGuard(pl_gpu gpuIn, pl_tex t) : g(gpuIn), tex(t) {}
				~LocalTexGuard() { if (g && tex) pl_tex_destroy(g, &tex); }
				LocalTexGuard(const LocalTexGuard&) = delete;
				LocalTexGuard& operator=(const LocalTexGuard&) = delete;
			};
			LocalTexGuard texA(gpu, uploadF32(imgA)), texB(gpu, uploadF32(imgB));

			InterpolatorField zeroField;
			MakeInterpolatorField(gpu, width, height, 1.0f, [](int, int) {
				return std::array<float, 4>{ 0.0f, 0.0f, 1.0f, 0.0f };
			}, zeroField);

			Dejudder::Planes pa{}, pb{};
			pa.luma = texA.tex;
			pb.luma = texB.tex;

			auto runWithMotion = [&](const Interpolator::Motion& m) -> std::vector<float>
			{
				Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
				interp.SetGrain(InterpolationPolicy::Grain::Blend);
				Dejudder::Planes pout{};
				Assert::IsTrue(interp.Run(pa, pb, m, 0.5f, InterpolationPolicy::Fallback::Hold, pout),
					InterpolatorError(interp, log).c_str());
				std::vector<float> out(static_cast<size_t>(width * height), 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = pout.luma;
				dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				return out;
			};

			// 1) Negative control A (no fastObject region): leaves ghosted 0.56f half-amplitude double balls at p0=(80,60) & p1=(176,60),
			//    and 0.20f empty background at bounce apex (128, 104)!
			Interpolator::Motion mNoFo = InterpolatorMotion(zeroField);
			const std::vector<float> outNoFo = runWithMotion(mNoFo);
			Assert::IsTrue(outNoFo[60u * width + 80u] > 0.50f && outNoFo[60u * width + 176u] > 0.50f,
				L"Negative control A: without FastObjectRegion, p0 and p1 suffer ghosted double-ball persistence");
			Assert::AreEqual(0.20f, outNoFo[104u * width + 128u], 1e-3f,
				L"Negative control A: without FastObjectRegion, bounce apex (128,104) has no ball");

			// 2) Negative control B (disc-only radius=4 without oriented shutter halfAxis): clips the blur wing at x = 128 + 9 = 137!
			Interpolator::Motion mDiscOnly = InterpolatorMotion(zeroField);
			mDiscOnly.fastObjectCount = 1;
			{
				Interpolator::Motion::FastObjectRegion& r = mDiscOnly.fastObjects[0];
				r.posX = 128.0f; r.posY = 104.0f;
				r.radiusPx = 4.0f;
				r.toPrevX = -48.0f; r.toPrevY = -44.0f;
				r.toNextX = 48.0f; r.toNextY = -44.0f;
				r.p0X = 80.0f; r.p0Y = 60.0f;
				r.p1X = 176.0f; r.p1Y = 60.0f;
				r.capRadiusPx = 6.0f;
			}
			const std::vector<float> outDisc = runWithMotion(mDiscOnly);
			Assert::AreEqual(0.20f, outDisc[104u * width + 137u], 1e-2f,
				L"Negative control B: unoriented disc mask clips shutter blur wing at +9 px from center");

			// 3) Step 5B oriented shutter capsule + 2-leg bounce hull: reconstructs BOTH center (128,104) AND blur wing (137,104)
			//    while cleanly disoccluding vacated p0 (80,60) and p0 blur wing (90,60) back to clean 0.20f background!
			Interpolator::Motion mStep5B = mDiscOnly;
			{
				Interpolator::Motion::FastObjectRegion& r = mStep5B.fastObjects[0];
				r.halfAxisAlphaX = 11.0f; r.halfAxisAlphaY = 0.0f;
				r.halfAxisEndX = 11.0f; r.halfAxisEndY = 0.0f;
				r.hasImpulse = true;
				r.impulseX = 128.0f; r.impulseY = 104.0f;
			}
			const std::vector<float> outStep5B = runWithMotion(mStep5B);
			Assert::IsTrue(outStep5B[104u * width + 128u] > 0.88f, L"Step 5B must place ball cleanly at bounce apex (128,104)");
			Assert::IsTrue(outStep5B[104u * width + 137u] > 0.85f, L"Step 5B oriented shutter capsule must preserve +9 px blur wing");
			Assert::AreEqual(0.20f, outStep5B[60u * width + 80u], 1e-3f, L"Step 5B must disocclude vacated p0 center cleanly from frame B");
			Assert::AreEqual(0.20f, outStep5B[60u * width + 90u], 1e-3f, L"Step 5B endpoint shutter extension must disocclude p0 blur wing cleanly");
			Assert::AreEqual(0.20f, outStep5B[60u * width + 176u], 1e-3f, L"Step 5B must disocclude vacated p1 center cleanly from frame A");

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}
		// GAP-10 (WARP GPU from b5bace9f):
		//   1a. fo_endpoint_mask (foHit == 0 outside swept capsule hull): vertical background pan fv = (0, -32) pulls pA
		//       at (48, 32) onto ball 0's p0 = (48, 48) (eMask |= 1 -> B-only 0.20f) and pulls pB at (112, 64) onto
		//       ball 0's p1 = (112, 48) (eMask |= 2 -> A-only 0.20f), whereas fastObjectCount=0 leaks >0.50f ghosts at both.
		//   1b. fo_avoid_endpoint (foHit == 2 at disoccluded p0 = (48, 48)): horizontal pan fv = (+16, 0) pulls pB onto
		//       ball 1's p1 = (56, 48); fo_avoid_endpoint shifts the sample to clean 0.20f background, whereas omitting
		//       ball 1 from fastObjects leaks >0.80f ball ghost at (48, 48).
		//   2.  finiteSynth NaN guard in Grain::Preserve: fractional motion fv = (2.5, 1.5) (stillHere == false, synth == true)
		//       at phase = 0.25 over checkerboard HF grain with finite kBandMemo low-bands and quiet_NaN() at (20, 20) in A
		//       keeps same-workgroup pixels [26..30]x[26..30] 100% finite AND boosts HF grain variance above Grain::Blend.
		//   3.  fromCam HF grain gain: untrusted P3 blocks (field.z == 0, frameTrust == 1) + fractional camera homography
		//       (tx = 2.5, ty = 1.5) at cameraWeight = 0.5 sets fromCam = true and preserves >= 0.90x grain RMS under
		//       Grain::Preserve vs <= 0.80x under Grain::Blend negative control.
		BEGIN_TEST_METHOD_ATTRIBUTE(Gap10FastObjectEndpointAvoidanceNaNSynthGuardAndCamHfGrain)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap10FastObjectEndpointAvoidanceNaNSynthGuardAndCamHfGrain)
		{
			namespace GB = Vpv::GrainBand;
			using Reg = VpSkeleton::SkeletonMemo::Registration;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			struct ScopedLog
			{
				TargetLutGpuFixture& f;
				bool active = true;
				ScopedLog(TargetLutGpuFixture& fx, std::string& l) : f(fx) { f.CaptureLog(&l); }
				void Stop() { if (active) { f.CaptureLog(nullptr); active = false; } }
				~ScopedLog() { Stop(); }
			} logGuard(fixture, log);
			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			};
			struct MemoGpuGuard
			{
				Vpv::Skeleton::OwnerGpuDevice ownerDev;
				VpSkeleton::SkeletonMemo memo;
				explicit MemoGpuGuard(pl_gpu g) : ownerDev(g) {}
				~MemoGpuGuard()
				{
					memo.ReleaseGpuSpots();
					ownerDev.Release();
				}
			};

			pl_gpu gpu = fixture.Gpu();
			const pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(r32f, L"R32F texture format required on WARP");

			// Part 1a: fo_endpoint_mask (foHit == 0 outside swept capsule hull!)
			{
				const int w = 160, h = 96;
				std::vector<float> aPx(static_cast<size_t>(w) * h, 0.20f);
				std::vector<float> bPx(static_cast<size_t>(w) * h, 0.20f);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						if (std::hypot(float(x) - 48.0f, float(y) - 48.0f) <= 6.0f)
							aPx[static_cast<size_t>(y) * w + x] = 0.95f;
						if (std::hypot(float(x) - 112.0f, float(y) - 48.0f) <= 6.0f)
							bPx[static_cast<size_t>(y) * w + x] = 0.95f;
					}
				pl_tex_params tp{};
				tp.w = w; tp.h = h; tp.format = r32f; tp.sampleable = true; tp.host_readable = true;
				tp.initial_data = aPx.data();
				TexGuard texA{ gpu, pl_tex_create(gpu, &tp) };
				tp.initial_data = bPx.data();
				TexGuard texB{ gpu, pl_tex_create(gpu, &tp) };
				Assert::IsTrue(texA.tex && texB.tex);

				// Vertical background pan fv = (0, -32):
				//   - lp = (48.5, 32.5) is OUTSIDE capsule hull y in [42, 54] (foHit == 0!), and pA = (48.5, 48.5) hits p0!
				//   - lp = (112.5, 64.5) is OUTSIDE capsule hull y in [42, 54] (foHit == 0!), and pB = (112.5, 48.5) hits p1!
				InterpolatorField vertField;
				MakeInterpolatorField(gpu, w, h, 1.0f, [](int, int) {
					return std::array<float, 4>{ 0.0f, -32.0f, 1.0f, 0.0f };
				}, vertField);

				Dejudder::Planes pa{}, pb{};
				pa.luma = texA.tex;
				pb.luma = texB.tex;

				auto runBlend = [&](const Interpolator::Motion& m) -> std::vector<float>
				{
					Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
					interp.SetGrain(InterpolationPolicy::Grain::Blend);
					Dejudder::Planes pout{};
					Assert::IsTrue(interp.Run(pa, pb, m, 0.5f, InterpolationPolicy::Fallback::Hold, pout),
						InterpolatorError(interp, log).c_str());
					std::vector<float> out(static_cast<size_t>(w) * h, 0.0f);
					pl_tex_transfer_params dl{}; dl.tex = pout.luma; dl.ptr = out.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					return out;
				};

				Interpolator::Motion mNoFo = InterpolatorMotion(vertField);
				const std::vector<float> outNoFo = runBlend(mNoFo);
				Assert::IsTrue(outNoFo[32u * w + 48u] > 0.50f,
					L"GAP-10 negative control (eMask=1): fastObjectCount=0 leaks p0 ghost into outside-hull (48,32)");
				Assert::IsTrue(outNoFo[64u * w + 112u] > 0.50f,
					L"GAP-10 negative control (eMask=2): fastObjectCount=0 leaks p1 ghost into outside-hull (112,64)");

				Interpolator::Motion mFo = mNoFo;
				mFo.fastObjectCount = 1;
				auto& r0 = mFo.fastObjects[0];
				r0.posX = 80.0f; r0.posY = 48.0f;
				r0.radiusPx = 6.0f;
				r0.toPrevX = -32.0f; r0.toPrevY = 0.0f;
				r0.toNextX = 32.0f; r0.toNextY = 0.0f;
				r0.p0X = 48.0f; r0.p0Y = 48.0f;
				r0.p1X = 112.0f; r0.p1Y = 48.0f;
				r0.capRadiusPx = 6.0f;
				const std::vector<float> outFo = runBlend(mFo);
				Assert::AreEqual(0.20f, outFo[32u * w + 48u], 0.03f,
					L"GAP-10 (fo_endpoint_mask eMask=1): outside-hull pixel (48,32) rejects p0 ghost and uses B-only 0.20");
				Assert::AreEqual(0.20f, outFo[64u * w + 112u], 0.03f,
					L"GAP-10 (fo_endpoint_mask eMask=2): outside-hull pixel (112,64) rejects p1 ghost and uses A-only 0.20");
			}

			// Part 1b: fo_avoid_endpoint inside foHit == 2 (disoccluded p0 whose background B sample lands on ball 1's p1)
			{
				const int w = 160, h = 96;
				std::vector<float> aPx(static_cast<size_t>(w) * h, 0.20f);
				std::vector<float> bPx(static_cast<size_t>(w) * h, 0.20f);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						if (std::hypot(float(x) - 48.0f, float(y) - 48.0f) <= 5.0f ||
							std::hypot(float(x) - 16.0f, float(y) - 48.0f) <= 5.0f)
							aPx[static_cast<size_t>(y) * w + x] = 0.95f;
						// Frame B has ball 0 at (112, 48) AND ball 1 at p1 = (56, 48)!
						if (std::hypot(float(x) - 112.0f, float(y) - 48.0f) <= 5.0f ||
							std::hypot(float(x) - 56.0f, float(y) - 48.0f) <= 5.0f)
							bPx[static_cast<size_t>(y) * w + x] = 0.95f;
					}
				pl_tex_params tp{};
				tp.w = w; tp.h = h; tp.format = r32f; tp.sampleable = true; tp.host_readable = true;
				tp.initial_data = aPx.data();
				TexGuard texA{ gpu, pl_tex_create(gpu, &tp) };
				tp.initial_data = bPx.data();
				TexGuard texB{ gpu, pl_tex_create(gpu, &tp) };
				Assert::IsTrue(texA.tex && texB.tex);

				// Horizontal pan fv = (+16, 0): at disoccluded ball 0 origin (48, 48) (foHit == 2),
				// lp + 0.5 * fv = (56.5, 48.5) lands directly on ball 1's Frame-B endpoint (56, 48)!
				InterpolatorField horizField;
				MakeInterpolatorField(gpu, w, h, 1.0f, [](int, int) {
					return std::array<float, 4>{ 16.0f, 0.0f, 1.0f, 0.0f };
				}, horizField);

				Dejudder::Planes pa{}, pb{};
				pa.luma = texA.tex;
				pb.luma = texB.tex;

				auto runAvoid = [&](const Interpolator::Motion& m) -> std::vector<float>
				{
					Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
					interp.SetGrain(InterpolationPolicy::Grain::Blend);
					Dejudder::Planes pout{};
					Assert::IsTrue(interp.Run(pa, pb, m, 0.5f, InterpolationPolicy::Fallback::Hold, pout),
						InterpolatorError(interp, log).c_str());
					std::vector<float> out(static_cast<size_t>(w) * h, 0.0f);
					pl_tex_transfer_params dl{}; dl.tex = pout.luma; dl.ptr = out.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					return out;
				};

				Interpolator::Motion mOnlyBall0 = InterpolatorMotion(horizField);
				mOnlyBall0.fastObjectCount = 1;
				{
					auto& b0 = mOnlyBall0.fastObjects[0];
					b0.posX = 80.0f; b0.posY = 48.0f; b0.radiusPx = 5.0f;
					b0.toPrevX = -32.0f; b0.toNextX = 32.0f;
					b0.p0X = 48.0f; b0.p0Y = 48.0f; b0.p1X = 112.0f; b0.p1Y = 48.0f;
					b0.capRadiusPx = 6.0f;
				}
				// Negative control: without ball 1 registered, foHit==2 at (48,48) samples B at (56.5, 48.5) -> >0.80f ghost!
				const std::vector<float> outUnprotected = runAvoid(mOnlyBall0);
				Assert::IsTrue(outUnprotected[48u * w + 48u] > 0.80f,
					L"GAP-10 negative control (fo_avoid_endpoint): unregistered ball 1 p1=(56,48) leaks >0.80 ghost into (48,48)");

				// Protected: registering ball 1 activates fo_avoid_endpoint(checkB=true) to step off (56, 48) onto clean 0.20f!
				Interpolator::Motion mBothBalls = mOnlyBall0;
				mBothBalls.fastObjectCount = 2;
				{
					auto& b1 = mBothBalls.fastObjects[1];
					b1.posX = 36.0f; b1.posY = 48.0f; b1.radiusPx = 5.0f;
					b1.toPrevX = -20.0f; b1.toNextX = 20.0f;
					b1.p0X = 16.0f; b1.p0Y = 48.0f; b1.p1X = 56.0f; b1.p1Y = 48.0f;
					b1.capRadiusPx = 5.5f;
				}
				const std::vector<float> outProtected = runAvoid(mBothBalls);
				Assert::AreEqual(0.20f, outProtected[48u * w + 48u], 0.03f,
					L"GAP-10 (fo_avoid_endpoint): foHit==2 at (48,48) steps off ball 1 p1=(56,48) to clean 0.20 background");
			}

			// Part 2: finiteSynth NaN guard in Grain::Preserve (fractional motion fv=(2.5, 1.5) so stillHere==false & synth==true,
			// phase=0.25 so cat_a & HF2_AT sample src_a directly, finite kBandMemo low-bands, quiet_NaN() at (20, 20) in src_a).
			{
				const int w = 64, h = 64;
				const int hw = w / 2, hh = h / 2;
				std::vector<float> aPx(static_cast<size_t>(w) * h, 0.40f);
				std::vector<float> bPx(static_cast<size_t>(w) * h, 0.40f);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						const float hf = (((x ^ y) & 1) != 0) ? 0.08f : -0.08f;
						aPx[static_cast<size_t>(y) * w + x] = 0.40f + hf;
						bPx[static_cast<size_t>(y) * w + x] = 0.40f + (((((x + 1) ^ y) & 1) != 0) ? 0.08f : -0.08f);
					}
				aPx[20u * w + 20u] = std::numeric_limits<float>::quiet_NaN();

				pl_tex_params tp{};
				tp.w = w; tp.h = h; tp.format = r32f; tp.sampleable = true; tp.host_readable = true;
				tp.initial_data = aPx.data();
				TexGuard texA{ gpu, pl_tex_create(gpu, &tp) };
				tp.initial_data = bPx.data();
				TexGuard texB{ gpu, pl_tex_create(gpu, &tp) };
				Assert::IsTrue(texA.tex && texB.tex);

				// Finite half-res P1 textures (0.40f) feeding kBandMemo so LOW_A/LOW_B stay finite across the 64x64 plane.
				const std::vector<float> halfClean(static_cast<size_t>(hw) * hh, 0.40f);
				pl_tex_params hp{};
				hp.w = hw; hp.h = hh; hp.format = r32f; hp.sampleable = true; hp.storable = true; hp.initial_data = halfClean.data();
				TexGuard halfA{ gpu, pl_tex_create(gpu, &hp) };
				TexGuard halfB{ gpu, pl_tex_create(gpu, &hp) };
				Assert::IsTrue(halfA.tex && halfB.tex);

				MemoGpuGuard gpuMemo(gpu);
				int hostTag = 0;
				gpuMemo.memo.SetHost(&hostTag);
				gpuMemo.memo.SetRenderThread(std::this_thread::get_id());
				gpuMemo.memo.SetGpuDispatcherPresent(true);
				gpuMemo.memo.SetGpuBudget(true, uint64_t(1) << 26);
				gpuMemo.memo.SetGpuDevice(&gpuMemo.ownerDev);
				const uint64_t seqA = 300u, seqB = 301u;
				pl_tex halfAPtr = halfA.tex, halfBPtr = halfB.tex;
				VpSkeleton::OwnerFill p1Fill;
				p1Fill.view = true;
				p1Fill.frameScoped = true;
				p1Fill.fill = [halfAPtr, halfBPtr, hw, hh, seqA, seqB](
					const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					pl_tex chosen = (req.seq == seqA) ? halfAPtr : (req.seq == seqB ? halfBPtr : nullptr);
					if (!chosen) return false;
					out.gpu.resource = const_cast<void*>(static_cast<const void*>(chosen));
					out.gpu.width = static_cast<uint32_t>(hw);
					out.gpu.height = static_cast<uint32_t>(hh);
					out.gpu.bytes = 0;
					return true;
				};
				Assert::IsTrue(gpuMemo.memo.RegisterOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP1HalfLuma), std::move(p1Fill)) == Reg::Registered);
				const auto counters = std::make_shared<GB::Counters>();
				const uint64_t reserve = GB::BandMemoReserveBytes(VpSkeleton::Dims{ static_cast<uint32_t>(w), static_cast<uint32_t>(h) });
				Assert::IsTrue(gpuMemo.memo.RegisterOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Gpu,
					GB::kBandMemoUnit, GB::MakeBandMemoOwnerFill(reserve, counters)) == Reg::Registered);

				InterpolatorField fracField;
				MakeInterpolatorField(gpu, w, h, 1.0f, [](int, int) {
					return std::array<float, 4>{ 2.5f, 1.5f, 1.0f, 0.0f };
				}, fracField);

				Dejudder::Planes pa{}, pb{};
				pa.luma = texA.tex;
				pb.luma = texB.tex;

				auto runPatchVariance = [&](InterpolationPolicy::Grain mode) -> double
				{
					Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
					interp.SetGrain(mode);
					Dejudder::Planes pout{};
					Assert::IsTrue(interp.Run(pa, pb, InterpolatorMotion(fracField), 0.25f,
						InterpolationPolicy::Fallback::Hold, pout, 0, 0, &gpuMemo.memo, seqA, seqB),
						InterpolatorError(interp, log).c_str());
					std::vector<float> out(static_cast<size_t>(w) * h, 0.0f);
					pl_tex_transfer_params dl{}; dl.tex = pout.luma; dl.ptr = out.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					double sum = 0.0, sum2 = 0.0;
					int cnt = 0;
					// Patch [26..30]x[26..30] lies inside the same [16..31]x[16..31] workgroup as (20,20)
					// while outside the 4x4 Catmull-Rom tap footprint of (20,20).
					for (int y = 26; y <= 30; ++y)
						for (int x = 26; x <= 30; ++x)
						{
							const float v = out[static_cast<size_t>(y) * w + x];
							Assert::IsTrue(std::isfinite(v),
								L"GAP-10 (finiteSynth): same-workgroup pixel outside bicubic footprint must remain finite");
							sum += static_cast<double>(v);
							sum2 += static_cast<double>(v) * static_cast<double>(v);
							++cnt;
						}
					const double mean = sum / cnt;
					return (sum2 / cnt) - mean * mean;
				};

				const double varPreserve = runPatchVariance(InterpolationPolicy::Grain::Preserve);
				const double varBlend = runPatchVariance(InterpolationPolicy::Grain::Blend);
				Assert::IsTrue(varPreserve > varBlend * 1.15,
					(L"GAP-10 (finiteSynth): workgroup grain gain g > 1.0 must survive NaN texel (varPreserve=" +
						std::to_wstring(varPreserve) + L", varBlend=" + std::to_wstring(varBlend) + L")").c_str());
			}

			// Part 3: fromCam HF grain gain at cameraWeight = 0.5f with untrusted P3 blocks (field.z == 0.0f -> haveV == false,
			// frameTrust == 1.0f >= minTrustedShare, fractional camera pan homography tx=2.5, ty=1.5 -> fromCam = true!).
			{
				const int w = 256, h = 128, margin = 24;
				const double vx = 2.5, vy = 1.5;
				const GrainFrames gf = MakeGrainFrames(w, h, 2, vx, vy, 3.0, true, 73u);
				DejudderGpuPlanes pa, pb;
				UploadDejudderFrame(gpu, gf.frames[0], pa);
				UploadDejudderFrame(gpu, gf.frames[1], pb);

				// P3 field blocks are UNTRUSTED (.z = 0.0f) while 1x1 frameTrust = 1.0f, forcing field_vector() == false
				// and entering the `!haveV && !uncovered` camera-homography branch (`fromCam = true`)!
				InterpolatorField untrustedP3;
				MakeInterpolatorField(gpu, w, h, 1.0f, [](int, int) {
					return std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 0.0f };
				}, untrustedP3);

				const int bw = w / 16, bh = h / 16;
				std::vector<float> labelData(static_cast<size_t>(bw) * bh * 4u, 0.0f);
				for (size_t i = 0; i < labelData.size(); i += 4u)
					labelData[i + 3] = 1.0f; // Camera
				TexGuard labelsTex{ gpu, MakeFloatTexture(gpu, bw, bh, labelData) };
				Assert::IsNotNull(labelsTex.tex);

				Interpolator::Motion mot = InterpolatorMotion(untrustedP3);
				mot.hasHomography = true;
				const float H[9] = { 1.0f, 0.0f, static_cast<float>(vx), 0.0f, 1.0f, static_cast<float>(vy), 0.0f, 0.0f, 1.0f };
				for (int i = 0; i < 9; ++i) mot.homography[i] = H[i];
				mot.cameraLabels = labelsTex.tex;
				mot.cameraWeight = 0.5f;
				mot.occlusionB = nullptr; // !uncovered so fromCam = true executes!
				mot.softOcclusion = false;

				const double sourceGrainRms = GrainModel::Rms(gf.lumaGrain[0], margin);
				auto runRmsRatio = [&](InterpolationPolicy::Grain gMode) -> double
				{
					Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
					interp.SetGrain(gMode);
					Dejudder::Planes pout{};
					Assert::IsTrue(interp.Run(pa.planes, pb.planes, mot, 0.5f, InterpolationPolicy::Fallback::Hold, pout),
						InterpolatorError(interp, log).c_str());
					const std::vector<uint16_t> outLuma = DownloadPlane(gpu, pout.luma);
					GrainModel::Image outGrain(w, h);
					for (int y = 0; y < h; ++y)
					{
						for (int x = 0; x < w; ++x)
						{
							// At phase=0.5, Fallback::Hold selects B (shift=1.0) and blends 50/50 with camera-warped picture (shift=0.5).
							const double pic16 =
								0.5 * GrainTexture16(x + 0.5 - vx, y + 0.5 - vy) +
								0.5 * GrainTexture16(x + 0.5 - 0.5 * vx, y + 0.5 - 0.5 * vy);
							outGrain.at(x, y) = (static_cast<double>(outLuma[static_cast<size_t>(y) * w + x]) - pic16) / kGrainCode16;
						}
					}
					return GrainModel::Rms(outGrain, margin) / sourceGrainRms;
				};

				const double preserveRatio = runRmsRatio(InterpolationPolicy::Grain::Preserve);
				const double blendRatio = runRmsRatio(InterpolationPolicy::Grain::Blend);
				Assert::IsTrue(preserveRatio >= 0.90,
					(L"GAP-10 (fromCam=true): Grain::Preserve at cameraWeight=0.5 must keep >= 0.90x grain RMS, got " +
						std::to_wstring(preserveRatio)).c_str());
				Assert::IsTrue(blendRatio <= 0.80,
					(L"GAP-10 negative control (fromCam=true): Grain::Blend drops grain RMS <= 0.80x, got " +
						std::to_wstring(blendRatio)).c_str());
			}

			logGuard.Stop();
			AssertCleanLibplaceboLog(log);
		}

		// M7 verification: FrameInterpolator::sample_trusted_motion must keep trusted static overlays (0,0)
		// un-smeared right up to a moving textured boundary (+16,0) and keep the moving side moving cleanly.
		BEGIN_TEST_METHOD_ATTRIBUTE(M7_MovingBackgroundNextToStaticOverlay_NoSmearAcrossStillBoundary)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M7_MovingBackgroundNextToStaticOverlay_NoSmearAcrossStillBoundary)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			struct ScopedLog
			{
				TargetLutGpuFixture& f;
				bool active = true;
				ScopedLog(TargetLutGpuFixture& fx, std::string& l) : f(fx) { f.CaptureLog(&l); }
				void Stop() { if (active) { f.CaptureLog(nullptr); active = false; } }
				~ScopedLog() { Stop(); }
			} logGuard(fixture, log);

			const int w = 256, h = 128;
			const int splitX = 128;
			const int dx = 16;
			auto makeImg = [&](int shiftX) -> DejudderFrame {
				return MakeDejudderFrame(w, h,
					[&](int x, int y) -> uint16_t {
						if (x < splitX)
						{
							// Static left half: sharp vertical bright stripe at x = 116..124 (right next to moving boundary).
							const uint16_t code = (x >= splitX - 12 && x < splitX - 4) ? 860u : 180u;
							return static_cast<uint16_t>(code << 6);
						}
						// Moving right half (moving right +dx away from static overlay): bright stripe moving cleanly.
						const int sx = x - shiftX;
						const uint16_t code = (sx >= splitX + 12 && sx < splitX + 36) ? 820u : 220u;
						return static_cast<uint16_t>(code << 6);
					},
					[](int, int, int) -> uint16_t { return 32768u; });
			};

			DejudderGpuPlanes pa, pb;
			UploadDejudderFrame(gpu, makeImg(0), pa);
			UploadDejudderFrame(gpu, makeImg(dx), pb);

			InterpolatorField field;
			MakeInterpolatorField(gpu, w, h, 1.0f, [&](int bx, int) {
				if (bx * 16 < splitX)
					return std::array<float, 4>{ 0.0f, 0.0f, 1.0f, 1.0f };
				return std::array<float, 4>{ static_cast<float>(dx), 0.0f, 1.0f, 1.0f };
			}, field);

			Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
			Dejudder::Planes pout{};
			Interpolator::Motion mot = InterpolatorMotion(field);
			Assert::IsTrue(interp.Run(pa.planes, pb.planes, mot, 0.5f, InterpolationPolicy::Fallback::Hold, pout),
				InterpolatorError(interp, log).c_str());

			const std::vector<uint16_t> outLuma = DownloadPlane(gpu, pout.luma);
			// Static stripe at x=116..123 (y=64) must remain bright (un-smeared by right moving blocks).
			double staticStripeSum = 0.0;
			for (int x = splitX - 11; x < splitX - 5; ++x)
				staticStripeSum += static_cast<double>(outLuma[static_cast<size_t>(64) * w + x]) / 64.0;
			const double staticStripeMean = staticStripeSum / 6.0;
			Assert::IsTrue(staticStripeMean >= 780.0,
				(L"M7: static stripe adjacent to moving boundary was smeared, mean10=" + std::to_wstring(staticStripeMean)).c_str());

			// Moving stripe (A: 140..163, B: 156..179 -> midpoint at phase=0.5: 148..171) must land cleanly at 148..171.
			double movingMidSum = 0.0;
			for (int x = splitX + 24; x < splitX + 40; ++x)
				movingMidSum += static_cast<double>(outLuma[static_cast<size_t>(64) * w + x]) / 64.0;
			const double movingMidMean = movingMidSum / 16.0;
			Assert::IsTrue(movingMidMean >= 760.0,
				(L"M7: moving stripe failed to land cleanly at midpoint, mean10=" + std::to_wstring(movingMidMean)).c_str());

			logGuard.Stop();
			AssertCleanLibplaceboLog(log);
		}

		// M7b regression (HIGH-1 + 8 fps moving-bar pullback):
		// 1) Moving background traveling TOWARD (-16, 0) a static overlay must never smear into ownStillZero cells.
		// 2) An untrusted cell on a fast moving vertical bar whose pullback lands on a StillZero border cell
		//    must retain the trusted moving neighbor's velocity (negative control: without moving neighbors it breaks).
		BEGIN_TEST_METHOD_ATTRIBUTE(M7b_MovingTowardStaticOverlayNoSmear_AndUntrustedBarPullbackRetainsMotion)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M7b_MovingTowardStaticOverlayNoSmear_AndUntrustedBarPullbackRetainsMotion)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			struct ScopedLog
			{
				TargetLutGpuFixture& f;
				bool active = true;
				ScopedLog(TargetLutGpuFixture& fx, std::string& l) : f(fx) { f.CaptureLog(&l); }
				void Stop() { if (active) { f.CaptureLog(nullptr); active = false; } }
				~ScopedLog() { Stop(); }
			} logGuard(fixture, log);

			const int w = 256, h = 128;
			const int splitX = 128;
			const int dxToward = -16;
			auto makeTowardImg = [&](int shiftX) -> DejudderFrame {
				return MakeDejudderFrame(w, h,
					[&](int x, int) -> uint16_t {
						if (x < splitX)
						{
							const uint16_t code = (x >= splitX - 12 && x < splitX - 4) ? 860u : 180u;
							return static_cast<uint16_t>(code << 6);
						}
						const int sx = x - shiftX;
						const uint16_t code = (sx >= splitX + 20 && sx < splitX + 44) ? 820u : 220u;
						return static_cast<uint16_t>(code << 6);
					},
					[](int, int, int) -> uint16_t { return 32768u; });
			};

			DejudderGpuPlanes pa1, pb1;
			UploadDejudderFrame(gpu, makeTowardImg(0), pa1);
			UploadDejudderFrame(gpu, makeTowardImg(dxToward), pb1);

			InterpolatorField field1;
			MakeInterpolatorField(gpu, w, h, 1.0f, [&](int bx, int) {
				if (bx * 16 < splitX)
					return std::array<float, 4>{ 0.0f, 0.0f, 1.0f, 1.0f };
				return std::array<float, 4>{ static_cast<float>(dxToward), 0.0f, 1.0f, 1.0f };
			}, field1);

			Interpolator::FrameInterpolator interp(fixture.Log(), gpu, true);
			Dejudder::Planes pout1{};
			Assert::IsTrue(interp.Run(pa1.planes, pb1.planes, InterpolatorMotion(field1), 0.5f, InterpolationPolicy::Fallback::Hold, pout1),
				InterpolatorError(interp, log).c_str());

			const std::vector<uint16_t> outToward = DownloadPlane(gpu, pout1.luma);
			double staticTowardSum = 0.0;
			for (int x = splitX - 11; x < splitX - 5; ++x)
				staticTowardSum += static_cast<double>(outToward[static_cast<size_t>(64) * w + x]) / 64.0;
			const double staticTowardMean = staticTowardSum / 6.0;
			Assert::IsTrue(staticTowardMean >= 780.0,
				(L"M7b: moving-toward background smeared static overlay, mean10=" + std::to_wstring(staticTowardMean)).c_str());

			// Part 2: Untrusted cell on swept moving vertical bar (dx = +32; phase 0.5 -> +16 px) whose
			// pullback lands on a StillZero cell (bx == 5, x=80..95) while trusted moving neighbor sits at bx == 6 (x=96..111).
			const int barDx = 32;
			auto makeBarImg = [&](int shiftX) -> DejudderFrame {
				return MakeDejudderFrame(w, h,
					[&](int x, int) -> uint16_t {
						const int sx = x - shiftX;
						const uint16_t code = (sx >= 96 && sx < 112) ? 840u : 160u;
						return static_cast<uint16_t>(code << 6);
					},
					[](int, int, int) -> uint16_t { return 32768u; });
			};
			DejudderGpuPlanes pa2, pb2;
			UploadDejudderFrame(gpu, makeBarImg(0), pa2);
			UploadDejudderFrame(gpu, makeBarImg(barDx), pb2);

			// Subject: bx == 6 trusted moving (+32, 0), bx == 7 untrusted (where swept midpoint x=112..127 lands),
			// pullback from bx == 7 by -16 lands at bx == 6 / border bx == 5 StillZero (0, 0, 1, 1).
			InterpolatorField fieldSubject;
			MakeInterpolatorField(gpu, w, h, 1.0f, [&](int bx, int) {
				if (bx == 6)
					return std::array<float, 4>{ static_cast<float>(barDx), 0.0f, 1.0f, 1.0f };
				if (bx == 7)
					return std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 0.0f };
				return std::array<float, 4>{ 0.0f, 0.0f, 1.0f, 1.0f };
			}, fieldSubject);

			// Negative control (same images): no trusted moving neighbor at bx == 6 (all untrusted at bx == 6, 7) -> breaks to dark hold.
			InterpolatorField fieldNeg;
			MakeInterpolatorField(gpu, w, h, 1.0f, [&](int bx, int) {
				if (bx == 6 || bx == 7)
					return std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 0.0f };
				return std::array<float, 4>{ 0.0f, 0.0f, 1.0f, 1.0f };
			}, fieldNeg);

			Dejudder::Planes poutSub{}, poutNeg{};
			Assert::IsTrue(interp.Run(pa2.planes, pb2.planes, InterpolatorMotion(fieldSubject), 0.5f, InterpolationPolicy::Fallback::Hold, poutSub),
				InterpolatorError(interp, log).c_str());
			const std::vector<uint16_t> subLuma = DownloadPlane(gpu, poutSub.luma);
			Assert::IsTrue(interp.Run(pa2.planes, pb2.planes, InterpolatorMotion(fieldNeg), 0.5f, InterpolationPolicy::Fallback::Hold, poutNeg),
				InterpolatorError(interp, log).c_str());
			const std::vector<uint16_t> negLuma = DownloadPlane(gpu, poutNeg.luma);
			double subBarSum = 0.0, negBarSum = 0.0;
			for (int x = 114; x < 126; ++x)
			{
				subBarSum += static_cast<double>(subLuma[static_cast<size_t>(64) * w + x]) / 64.0;
				negBarSum += static_cast<double>(negLuma[static_cast<size_t>(64) * w + x]) / 64.0;
			}
			const double subBarMean = subBarSum / 12.0;
			const double negBarMean = negBarSum / 12.0;
			Assert::IsTrue(subBarMean >= 740.0,
				(L"M7b: untrusted swept bar cell failed to retain trusted moving neighbor, mean10=" + std::to_wstring(subBarMean)).c_str());
			Assert::IsTrue(negBarMean <= 260.0,
				(L"M7b negative control: unguided untrusted cell should fall back to dark background, mean10=" + std::to_wstring(negBarMean)).c_str());

			logGuard.Stop();
			AssertCleanLibplaceboLog(log);
		}
	};
}
