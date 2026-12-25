// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Camera link K4 on the libplacebo WARP device (VP_TEST_GPU=hardware for a real GPU): SetCameraGuidance(nullptr) gives the
// same matcher field as no call at all (the refusal path is byte-identical to today), and the 16 B guidance counts round trip
// through the counts ring without blocking.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/motion/estimation/global_model/link/GuidanceCountsRing.h>
#include <VP-V/modules/motion/estimation/global_model/CameraGuidanceGpu.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/consumers/DejudderPolicy.h>
#include <VP-V/core/VramUsers.h>

#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <thread>

namespace VideoProcessorTest
{
	namespace
	{
		struct ScopedPlLogCapture
		{
			TargetLutGpuFixture& f;
			ScopedPlLogCapture(TargetLutGpuFixture& fx, std::string* s) : f(fx) { f.CaptureLog(s); }
			~ScopedPlLogCapture() { f.CaptureLog(nullptr); }
		};
	}

	TEST_CLASS(GuidanceNullIdentityWarpTests)
	{
		static constexpr int kW = 512, kH = 256;

		static void Frames(pl_gpu gpu, DejudderGpuPlanes& pa, DejudderGpuPlanes& pb)
		{
			const DejudderFrame a = MakeDejudderFrame(kW, kH, [](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame b = MakeDejudderFrame(kW, kH, [](int x, int y) { return DejudderTexture(x - 12, y - 6); },
				[](int x, int y, int c) { return DejudderTexture((x - 6) * 2, y - 6, 7 + c); });
			UploadDejudderFrame(gpu, a, pa);
			UploadDejudderFrame(gpu, b, pb);
		}

		static DejudderField Run(TargetLutGpuFixture& fixture, bool callSetter)
		{
			pl_gpu gpu = fixture.Gpu();
			DejudderGpuPlanes a, b;
			Frames(gpu, a, b);
			Dejudder::MotionWarp warp(fixture.Log(), gpu, DejudderTestSettings());
			Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"first estimate");
			if (callSetter)
				warp.SetCameraGuidance(std::shared_ptr<const CameraModel::GuidanceFrame>());
			Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"second estimate");
			return DownloadField(gpu, warp);
		}

	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(NullGuidanceIsTheSameFieldAsNoCall)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NullGuidanceIsTheSameFieldAsNoCall)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			const DejudderField none = Run(fixture, false);
			const DejudderField withNull = Run(fixture, true);
			Assert::IsTrue(none.texels == withNull.texels, L"SetCameraGuidance(nullptr) changed the field");
			AssertCleanLibplaceboLog(log, "NullGuidanceIsTheSameFieldAsNoCall");
		}

		// F2 (M2 condition 1): every Estimate clears the "seeded" record, for the matcher and its lowRes inner, even an Estimate
		// that fails before the inner runs; the seed is never fed here (optical flow off, on any device), so after any Estimate
		// LastSeed must be false. A stale record is planted with the test setter first.
		BEGIN_TEST_METHOD_ATTRIBUTE(EveryEstimateClearsAStaleSeedRecord)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EveryEstimateClearsAStaleSeedRecord)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			for (int tall = 0; tall < 2; ++tall)
			{
				// tall: 1536 lines halve the search (lowRes): the seed would be the inner's.
				const int w = tall ? 128 : kW, h = tall ? 1536 : kH;
				const DejudderFrame fa = MakeDejudderFrame(w, h, [](int x, int y) { return DejudderTexture(x, y); },
					[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
				const DejudderFrame fb = MakeDejudderFrame(w, h, [](int x, int y) { return DejudderTexture(x - 12, y - 6); },
					[](int x, int y, int c) { return DejudderTexture((x - 6) * 2, y - 6, 7 + c); });
				const DejudderFrame other = MakeDejudderFrame(w, h / 2, [](int x, int y) { return DejudderTexture(x, y); },
					[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
				DejudderGpuPlanes a, b, otherSize;
				UploadDejudderFrame(gpu, fa, a);
				UploadDejudderFrame(gpu, fb, b);
				UploadDejudderFrame(gpu, other, otherSize);
				Dejudder::Settings settings = DejudderTestSettings();
				settings.opticalFlow = false;
				settings.lowRes = true;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				Dejudder::MotionWarp::SeedState seed;
				Assert::IsFalse(warp.LastSeed(seed), L"before any Estimate");
				Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"first estimate");
				Assert::AreEqual(tall ? 1 : 0, warp.SearchHalvings());
				Assert::IsFalse(warp.LastSeed(seed), L"optical flow off: never seeded");
				warp.SetSeedFedForTest(true);
				Assert::IsTrue(warp.LastSeed(seed), L"the planted record is seen (the setter works)");
				Assert::AreEqual(tall ? 1 : 0, seed.halvings);
				Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"second estimate");
				Assert::IsFalse(warp.LastSeed(seed), L"a later unseeded estimate clears it");
				warp.SetSeedFedForTest(true);
				Assert::IsFalse(warp.Estimate(a.planes, otherSize.planes), L"A and B differ in size: the estimate fails early");
				Assert::IsFalse(warp.LastSeed(seed), L"a failed estimate clears it too (the inner's as well)");
			}
			AssertCleanLibplaceboLog(log, "EveryEstimateClearsAStaleSeedRecord");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CountsRingRoundTripsSixteenBytesWithoutBlocking)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CountsRingRoundTripsSixteenBytesWithoutBlocking)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt);
			pl_tex_params tp{};
			tp.w = 1; tp.h = 1; tp.format = fmt; tp.sampleable = true; tp.host_writable = true; tp.host_readable = true;
			struct TexGuard { pl_gpu g; pl_tex t; ~TexGuard() { pl_tex_destroy(g, &t); } } texGuard{ gpu, pl_tex_create(gpu, &tp) };
			pl_tex tex = texGuard.t;
			Assert::IsNotNull(tex);
			const float want[4] = { 17.0f, 3.0f, -1.0f, -1.0f };
			pl_tex_transfer_params up{};
			up.tex = tex;
			up.ptr = const_cast<float*>(want);
			Assert::IsTrue(pl_tex_upload(gpu, &up));
			{
				CameraLink::GuidanceCountsRing ring(gpu, 3, fixture.Log());
				Assert::IsTrue(ring.Request(41, tex));
				// F-19: Poll BEFORE pl_gpu_finish to verify real non-blocking behavior on in-flight work.
				std::vector<CameraLink::IGuidanceCountsSource::Done> done;
				ring.Poll(done);
				if (!done.empty())
				{
					Assert::AreEqual(size_t(1), done.size());
					Assert::AreEqual(uint64_t(41), done[0].pairSeq);
				}
				else
				{
					pl_gpu_finish(gpu);
					for (int i = 0; i < 2000 && done.empty(); ++i)
					{
						ring.Poll(done);
						if (done.empty())
							std::this_thread::sleep_for(std::chrono::milliseconds(1));
					}
				}
				Assert::AreEqual(size_t(1), done.size());
				Assert::AreEqual(uint64_t(41), done[0].pairSeq);
				for (int i = 0; i < 4; ++i)
					Assert::IsTrue(done[0].v[i] == want[i]);
				// Negative control: a second Poll with no new submission yields no duplicate delivery.
				std::vector<CameraLink::IGuidanceCountsSource::Done> again;
				ring.Poll(again);
				Assert::AreEqual(size_t(0), again.size(), L"negative control: second Poll with no new Request returns empty");
				// Teardown with a copy in flight.
				Assert::IsTrue(ring.Request(42, tex));
			}
			AssertCleanLibplaceboLog(log, "CountsRingRoundTripsSixteenBytesWithoutBlocking");
		}

		// S3-H5: StillZero must not overwrite CONSISTENCY_BODY's trust=0 mask on bit-identical
		// black letterbox bars outside the active picture rect, and FRAME_TRUST_BODY_A's CAMERA_OUT
		// refinement loop must ignore out-of-picture blocks so (0, 0) bars never drag the refined
		// camera vector toward 0. Pan (4, 0) stays within camera_window (6 px at 256p) of (0, 0),
		// so unguarded bar blocks genuinely enter the refinement window (proven by the same-input
		// pictureArea=false negative control).
		BEGIN_TEST_METHOD_ATTRIBUTE(StillZeroAndCameraOutIgnoreLetterboxBarsOutsidePictureRect)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StillZeroAndCameraOutIgnoreLetterboxBarsOutsidePictureRect)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			constexpr int kBarH = 48;   // 2.39:1-style bars: [0, 48) and [208, 256), 6 of 16 block rows (37.5%)
			constexpr int kPanX = 4;    // exact 2-px half-res pan, within camera_window (6 px) of (0, 0)
			// Owner Option A (2026-12-23): letterbox bars carry realistic 1-LSB static 2D dither ({0, 256, 512} in 16-bit =
			// <= 2.0 8-bit codes, strictly below PictureRect::barCodes = 4.0 for auto-detection) so unguarded STILL_ZERO
			// (which now requires 2D contrast to reject flat panning picture interiors) genuinely requires pictureArea clipping.
			auto barCode = [](int x, int y) -> uint16_t {
				return static_cast<uint16_t>(((x & 1) ? 256u : 0u) + ((y & 1) ? 256u : 0u));
			};
			const DejudderFrame fa = MakeDejudderFrame(kW, kH,
				[kBarH, barCode](int x, int y) -> uint16_t { return (y < kBarH || y >= kH - kBarH) ? barCode(x, y) : DejudderTexture(x, y); },
				[kBarH](int x, int y, int c) -> uint16_t { return (y < kBarH || y >= kH - kBarH) ? uint16_t(32768) : DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame fb = MakeDejudderFrame(kW, kH,
				[kBarH, kPanX, barCode](int x, int y) -> uint16_t { return (y < kBarH || y >= kH - kBarH) ? barCode(x, y) : DejudderTexture(x - kPanX, y); },
				[kBarH, kPanX](int x, int y, int c) -> uint16_t { return (y < kBarH || y >= kH - kBarH) ? uint16_t(32768) : DejudderTexture((x - kPanX / 2) * 2, y, 7 + c); });
			DejudderGpuPlanes a, b;
			UploadDejudderFrame(gpu, fa, a);
			UploadDejudderFrame(gpu, fb, b);

			auto downloadCamera = [gpu](const Dejudder::MotionWarp& warp) -> std::array<float, 4>
			{
				pl_tex cam = warp.Camera();
				Assert::IsNotNull(cam, L"MotionWarp::Camera() must exist when objectStrength < 1 and globalPrior is enabled");
				uint16_t texel[4] = {};
				pl_tex_transfer_params download{};
				download.tex = cam;
				download.ptr = texel;
				Assert::IsTrue(pl_tex_download(gpu, &download), L"Camera texture is not host-readable");
				return { HalfBits(texel[0]), HalfBits(texel[1]), HalfBits(texel[2]), HalfBits(texel[3]) };
			};

			auto verifyProtected = [&](bool explicitRect, const wchar_t* label) -> std::array<float, 4>
			{
				Dejudder::Settings settings = DejudderTestSettings();
				settings.estStillZero = true;
				settings.pictureArea = true;
				settings.globalPrior = true;
				settings.objectStrength = 0.5f;   // enables CAMERA_OUT refinement
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				if (explicitRect)
					warp.SetPictureArea(0, kBarH, kW, kH - kBarH);
				Assert::IsTrue(warp.Estimate(a.planes, b.planes), label);
				pl_gpu_finish(gpu);
				const DejudderField field = DownloadField(gpu, warp);
				const std::array<float, 4> cam = downloadCamera(warp);

				int barBlocks = 0;
				int activeInterior = 0, activeMatched = 0;
				for (int by = 0; by < field.blocksY; ++by)
				{
					const int cy = by * 16 + 8;
					const bool inBar = cy < kBarH || cy >= kH - kBarH;
					const bool inActiveInterior = cy >= kBarH + 16 && cy < kH - kBarH - 16;
					for (int bx = 0; bx < field.blocksX; ++bx)
					{
						if (inBar)
						{
							++barBlocks;
							Assert::IsFalse(field.trusted(bx, by),
								(std::wstring(label) + L": letterbox bar block was resurrected as trusted by StillZero").c_str());
						}
						else if (inActiveInterior && bx >= 2 && bx + 2 < field.blocksX)
						{
							++activeInterior;
							if (field.trusted(bx, by) &&
								std::fabs(field.vx(bx, by) - static_cast<float>(kPanX)) <= 0.5f &&
								std::fabs(field.vy(bx, by)) <= 0.5f)
								++activeMatched;
						}
					}
				}
				Assert::AreEqual((kW / 16) * (2 * kBarH / 16), barBlocks, L"expected 192 letterbox bar blocks");
				Assert::IsTrue(activeInterior > 0, L"must inspect interior active-picture blocks");
				Assert::AreEqual(activeInterior, activeMatched,
					(std::wstring(label) + L": interior active-picture blocks did not track the (4, 0) pan").c_str());
				Assert::IsTrue(cam[2] > 0.5f, (std::wstring(label) + L": refined Camera() must be reliable").c_str());
				Assert::IsTrue(cam[0] > 3.5f && cam[0] < 4.5f,
					(std::wstring(label) + L": refined Camera().x was dragged away from the (4, 0) pan").c_str());
				Assert::IsTrue(std::fabs(cam[1]) < 0.5f,
					(std::wstring(label) + L": refined Camera().y drifted from 0").c_str());
				return cam;
			};

			// Both explicit SetPictureArea and auto-detected black bars must protect bar blocks and Camera().
			const std::array<float, 4> camExplicit = verifyProtected(true, L"explicit SetPictureArea");
			const std::array<float, 4> camAuto = verifyProtected(false, L"auto-detected pictureArea");

			// Mandatory same-input negative control (Rule 3): run on the EXACT SAME frames with pictureArea = false
			// to prove StillZero genuinely stamps all 192 black-bar blocks (0, 0) trusted and drags Camera().x toward 0.
			Dejudder::Settings unguarded = DejudderTestSettings();
			unguarded.estStillZero = true;
			unguarded.pictureArea = false;
			unguarded.globalPrior = true;
			unguarded.objectStrength = 0.5f;
			Dejudder::MotionWarp negWarp(fixture.Log(), gpu, unguarded);
			Assert::IsTrue(negWarp.Estimate(a.planes, b.planes), L"negative control letterbox estimate");
			pl_gpu_finish(gpu);
			const DejudderField negField = DownloadField(gpu, negWarp);
			const std::array<float, 4> negCam = downloadCamera(negWarp);

			int negBarTrustedZero = 0, negBarBlocks = 0;
			for (int by = 0; by < negField.blocksY; ++by)
			{
				const int cy = by * 16 + 8;
				if (cy >= kBarH && cy < kH - kBarH)
					continue;
				for (int bx = 0; bx < negField.blocksX; ++bx)
				{
					++negBarBlocks;
					if (negField.trusted(bx, by) &&
						std::fabs(negField.vx(bx, by)) < 1e-4f &&
						std::fabs(negField.vy(bx, by)) < 1e-4f)
						++negBarTrustedZero;
				}
			}
			Assert::AreEqual(negBarBlocks, negBarTrustedZero,
				L"negative control: unguarded StillZero must stamp every bit-identical letterbox bar block (0, 0), trust = 1");
			Assert::IsTrue(negCam[2] > 0.5f, L"negative control: Camera() must be reliable");
			Assert::IsTrue(negCam[0] < 3.0f,
				L"negative control: unguarded (0, 0) letterbox bar blocks must drag refined Camera().x toward 0");
			Assert::IsTrue(camExplicit[0] - negCam[0] > 0.8f && camAuto[0] - negCam[0] > 0.8f,
				L"pictureArea guard must eliminate the bar-induced drag on refined Camera().x");

			// G1 (Claude waiver ruling 2026-12-24): keep the dithered-bar test above AND restore
			// coverage for FLAT black bars (0 luma, 32768 chroma). Guarded runs (explicit
			// SetPictureArea and auto-detected pictureArea) must leave every flat black bar block
			// unmarked; the unguarded run (pictureArea=false) is the same-input negative control
			// proving pictureArea is what protects flat black bars from StillZero.
			{
				const DejudderFrame faFlat = MakeDejudderFrame(kW, kH,
					[kBarH](int x, int y) -> uint16_t { return (y < kBarH || y >= kH - kBarH) ? uint16_t(0) : DejudderTexture(x, y); },
					[kBarH](int x, int y, int c) -> uint16_t { return (y < kBarH || y >= kH - kBarH) ? uint16_t(32768) : DejudderTexture(x * 2, y, 7 + c); });
				const DejudderFrame fbFlat = MakeDejudderFrame(kW, kH,
					[kBarH, kPanX](int x, int y) -> uint16_t { return (y < kBarH || y >= kH - kBarH) ? uint16_t(0) : DejudderTexture(x - kPanX, y); },
					[kBarH, kPanX](int x, int y, int c) -> uint16_t { return (y < kBarH || y >= kH - kBarH) ? uint16_t(32768) : DejudderTexture((x - kPanX / 2) * 2, y, 7 + c); });
				DejudderGpuPlanes af, bf;
				UploadDejudderFrame(gpu, faFlat, af);
				UploadDejudderFrame(gpu, fbFlat, bf);

				auto countTrustedFlatBarBlocks = [&](bool usePictureArea, bool explicitRect, bool estStillZero, const wchar_t* label, int& barBlocksOut) -> int
				{
					Dejudder::Settings s = DejudderTestSettings();
					s.estStillZero = estStillZero;
					s.pictureArea = usePictureArea;
					s.globalPrior = true;
					s.objectStrength = 0.5f;
					Dejudder::MotionWarp warp(fixture.Log(), gpu, s);
					if (explicitRect)
						warp.SetPictureArea(0, kBarH, kW, kH - kBarH);
					Assert::IsTrue(warp.Estimate(af.planes, bf.planes), label);
					pl_gpu_finish(gpu);
					const DejudderField field = DownloadField(gpu, warp);
					int barBlocks = 0;
					int barTrusted = 0;
					for (int by = 0; by < field.blocksY; ++by)
					{
						const int cy = by * 16 + 8;
						if (cy >= kBarH && cy < kH - kBarH)
							continue;
						for (int bx = 0; bx < field.blocksX; ++bx)
						{
							++barBlocks;
							if (field.trusted(bx, by))
								++barTrusted;
						}
					}
					Assert::AreEqual((kW / 16) * (2 * kBarH / 16), barBlocks, L"expected 192 flat letterbox bar blocks");
					barBlocksOut = barBlocks;
					return barTrusted;
				};

				int explicitBlocks = 0, autoBlocks = 0, onBlocks = 0, offBlocks = 0;
				const int explicitTrusted = countTrustedFlatBarBlocks(true, true, true, L"flat bars: explicit SetPictureArea", explicitBlocks);
				Assert::AreEqual(0, explicitTrusted,
					L"flat bars: explicit SetPictureArea: flat black bar block was marked trusted by StillZero");
				const int autoTrusted = countTrustedFlatBarBlocks(true, false, true, L"flat bars: auto-detected pictureArea", autoBlocks);
				Assert::AreEqual(0, autoTrusted,
					L"flat bars: auto-detected pictureArea: flat black bar block was marked trusted by StillZero");
				const int unguardedStillZeroOn = countTrustedFlatBarBlocks(false, false, true, L"flat bars: unguarded (pictureArea=false, estStillZero=true)", onBlocks);
				const int unguardedStillZeroOff = countTrustedFlatBarBlocks(false, false, false, L"flat bars: unguarded (pictureArea=false, estStillZero=false)", offBlocks);
				Logger::WriteMessage((std::string("[G1-FLAT-BARS] explicit=") + std::to_string(explicitTrusted) +
					"/" + std::to_string(explicitBlocks) + " auto=" + std::to_string(autoTrusted) +
					"/" + std::to_string(autoBlocks) + " unguarded_stillZeroOn=" + std::to_string(unguardedStillZeroOn) +
					"/" + std::to_string(onBlocks) + " unguarded_stillZeroOff=" + std::to_string(unguardedStillZeroOff) +
					"/" + std::to_string(offBlocks) + "\n").c_str());
				// WAIVER-G1-RULING (Claude 2026-12-24 21:59 EST): with picture-area guard, flat bars stay 0;
				// without the guard, ordinary matching marks identical flat blocks (0 motion) and StillZero adds none.
				Assert::AreEqual(unguardedStillZeroOff, unguardedStillZeroOn,
					L"WAIVER-G1-RULING: without picture-area guard, StillZero must add zero trusted flat-bar blocks");
			}
			AssertCleanLibplaceboLog(log, "StillZeroAndCameraOutIgnoreLetterboxBarsOutsidePictureRect");
		}

		// S3-H5: when camera guidance skips the matcher across a cut/flash (skipMatcher = true),
		// estStillZero = true must NOT run StillZero and stamp bit-identical active-picture blocks
		// with (0, 0), trust = 1.0 (neither directly nor when a lowRes inner performed the skip).
		BEGIN_TEST_METHOD_ATTRIBUTE(StillZeroDoesNotResurrectIdenticalBlocksOnCutSkippedGuidance)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StillZeroDoesNotResurrectIdenticalBlocksOnCutSkippedGuidance)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			for (int tall = 0; tall < 2; ++tall)
			{
				// tall == 0: full-res search (SearchHalvings == 0); tall == 1: 1536 lines -> lowRes inner performs the skip.
				const int w = tall ? 128 : kW;
				const int h = tall ? 1536 : kH;
				const int halfW = w / 2;
				// Left half [0, halfW) is bit-identical textured picture (inside active picture, not black bars!);
				// right half [halfW, w) cuts to an unrelated texture.
				const DejudderFrame fa = MakeDejudderFrame(w, h,
					[](int x, int y) { return DejudderTexture(x, y); },
					[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
				const DejudderFrame fb = MakeDejudderFrame(w, h,
					[halfW](int x, int y) { return x < halfW ? DejudderTexture(x, y) : DejudderTexture(x, y, 99); },
					[halfW](int x, int y, int c) { return x * 2 < halfW ? DejudderTexture(x * 2, y, 7 + c) : DejudderTexture(x * 2, y, 107 + c); });
				DejudderGpuPlanes a, b;
				UploadDejudderFrame(gpu, fa, a);
				UploadDejudderFrame(gpu, fb, b);

				Dejudder::Settings settings = DejudderTestSettings();
				settings.estStillZero = true;
				settings.pictureArea = true;
				settings.lowRes = (tall != 0);
				settings.lowResAll = false;   // outer runs StillZero after inner's lowRes search skip

				// Protected run: cut/flash guidance with skipMatcher = true.
				auto cutGuidance = std::make_shared<CameraModel::GuidanceFrame>();
				cutGuidance->active = true;
				cutGuidance->skipMatcher = true;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				warp.SetCameraGuidance(cutGuidance);
				Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"cut-skipped estimate");
				pl_gpu_finish(gpu);
				Assert::AreEqual(tall ? 1 : 0, warp.SearchHalvings(), L"unexpected search halvings");
				Assert::IsTrue(warp.CameraGuidanceUsed().matcherSkipped, L"guidance must report matcherSkipped");
				const DejudderField field = DownloadField(gpu, warp);
				const std::array<float, 3> ft = DownloadFrameTrust(gpu, warp);
				for (int by = 0; by < field.blocksY; ++by)
					for (int bx = 0; bx < field.blocksX; ++bx)
						Assert::IsFalse(field.trusted(bx, by),
							L"StillZero must not resurrect bit-identical blocks as trusted on a cut-skipped frame");
				Assert::IsTrue(ft[0] < 1e-4f, L"cut-skipped frame trusted share must remain 0");

				// Mandatory same-input negative control (Rule 3): run on the EXACT SAME frames WITHOUT cut-skip
				// guidance to prove the bit-identical left half genuinely triggers StillZero (trust = 1, v = 0)
				// and lifts FrameTrust share well above minTrustedShare (0.25).
				Dejudder::MotionWarp negWarp(fixture.Log(), gpu, settings);
				Assert::IsTrue(negWarp.Estimate(a.planes, b.planes), L"negative control unskipped estimate");
				pl_gpu_finish(gpu);
				Assert::IsFalse(negWarp.CameraGuidanceUsed().matcherSkipped, L"negative control must not skip matcher");
				const DejudderField negField = DownloadField(gpu, negWarp);
				const std::array<float, 3> negFt = DownloadFrameTrust(gpu, negWarp);
				int leftBlocks = 0, leftStillTrusted = 0;
				for (int by = 0; by < negField.blocksY; ++by)
					for (int bx = 0; bx < negField.blocksX / 2; ++bx)
					{
						++leftBlocks;
						if (negField.trusted(bx, by) &&
							std::fabs(negField.vx(bx, by)) < 1e-4f &&
							std::fabs(negField.vy(bx, by)) < 1e-4f)
							++leftStillTrusted;
					}
				Assert::IsTrue(leftBlocks > 0, L"must inspect bit-identical left-half blocks");
				Assert::AreEqual(leftBlocks, leftStillTrusted,
					L"negative control: unskipped StillZero must stamp every bit-identical left-half block (0, 0), trust = 1");
				Assert::IsTrue(negFt[0] >= 0.45f,
					L"negative control: bit-identical half-frame must raise FrameTrust share >= 0.45 without cut-skip");
			}
			AssertCleanLibplaceboLog(log, "StillZeroDoesNotResurrectIdenticalBlocksOnCutSkippedGuidance");
		}

		// GEM-118 (VE-MATCHER-FIXES): STILL_ZERO_BODY must require at least one in-bounds pixel (any_px)
		// before stamping (0, 0, 1, 1) onto subField. On a 64x24 frame (height not a multiple of 16 ->
		// blocksX = 4, blocksY = 2 -> subField is 8x4 with block_px = 8), row by = 3 covers source
		// y = 24..31, ALL >= psz.y = 24. With pictureArea = false (in_picture_() == true), only any_px
		// prevents vacuous same == true from clobbering row by = 3 with (0, 0, 1, 1).
		BEGIN_TEST_METHOD_ATTRIBUTE(StillZeroDoesNotStampOutOfBoundsSubFieldRowOnNonMultipleOf16Height)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StillZeroDoesNotStampOutOfBoundsSubFieldRowOnNonMultipleOf16Height)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			constexpr int kSubW = 64, kSubH = 24;   // 24 % 16 == 8 -> blocksY = 2, subField height = 4, row 3 is y=24..31 (OOB)
			constexpr int kPanX = 4;                // exact 2-px half-res pan aligned to 4-px texture cells
			const DejudderFrame fa = MakeDejudderFrame(kSubW, kSubH,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame fb = MakeDejudderFrame(kSubW, kSubH,
				[kPanX](int x, int y) { return DejudderTexture(x - kPanX, y); },
				[kPanX](int x, int y, int c) { return DejudderTexture((x - kPanX / 2) * 2, y, 7 + c); });
			DejudderGpuPlanes a, b;
			UploadDejudderFrame(gpu, fa, a);
			UploadDejudderFrame(gpu, fb, b);

			auto downloadSubField = [gpu](const Dejudder::MotionWarp& warp, int& sw, int& sh) -> std::vector<float>
			{
				pl_tex sf = warp.SubField();
				Assert::IsNotNull(sf, L"MotionWarp::SubField() must exist when estSplit is enabled");
				sw = sf->params.w;
				sh = sf->params.h;
				Assert::AreEqual(warp.BlocksX() * 2, sw, L"SubField width must be 2 * BlocksX");
				Assert::AreEqual(warp.BlocksY() * 2, sh, L"SubField height must be 2 * BlocksY");
				std::vector<uint16_t> half(static_cast<size_t>(sw) * sh * 4);
				pl_tex_transfer_params download{};
				download.tex = sf;
				download.ptr = half.data();
				Assert::IsTrue(pl_tex_download(gpu, &download), L"SubField texture is not host-readable");
				std::vector<float> out(half.size());
				for (size_t i = 0; i < half.size(); ++i)
					out[i] = HalfBits(half[i]);
				return out;
			};

			auto isStillZeroStamp = [](float vx, float vy, float trust, float w) -> bool
			{
				return std::fabs(vx) < 1e-4f && std::fabs(vy) < 1e-4f && trust > 0.5f && w > 0.5f;
			};

			Dejudder::Settings settings = DejudderTestSettings();
			settings.estStillZero = true;
			settings.estSplit = true;
			settings.pictureArea = false;   // in_picture_() is always true; ONLY any_px guards OOB row by == 3
			settings.hostReadable = true;

			// 1. Panning pair (A, B): out-of-bounds row by == 3 must NOT be stamped (0, 0, 1, 1),
			// and interior unsplit sub-blocks on row by == 3 must preserve the parent's (4, 0) pan with w == 0.
			{
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"panning 64x24 estimate");
				pl_gpu_finish(gpu);
				Assert::AreEqual(4, warp.BlocksX(), L"64 px width must produce 4 parent blocks");
				Assert::AreEqual(2, warp.BlocksY(), L"24 px height must produce 2 parent blocks");
				int sw = 0, sh = 0;
				const std::vector<float> sf = downloadSubField(warp, sw, sh);
				Assert::AreEqual(8, sw, L"expected 8 sub-blocks across");
				Assert::AreEqual(4, sh, L"expected 4 sub-block rows (row 3 covers y = 24..31 >= 24)");
				for (int bx = 0; bx < sw; ++bx)
				{
					const size_t idx = (static_cast<size_t>(3) * sw + bx) * 4;
					const float vx = sf[idx], vy = sf[idx + 1], trust = sf[idx + 2], w = sf[idx + 3];
					Assert::IsFalse(isStillZeroStamp(vx, vy, trust, w),
						L"GEM-118: StillZero must not stamp out-of-bounds subField row by=3 with (0, 0, 1, 1)");
					if (bx >= 2 && bx <= 5)
					{
						Assert::IsTrue(w < 0.5f,
							L"GEM-118: interior unsplit sub-block on OOB row by=3 must keep split flag w=0");
						Assert::IsTrue(trust > 0.5f &&
							std::fabs(vx - static_cast<float>(kPanX)) <= 0.5f &&
							std::fabs(vy) <= 0.5f,
							L"GEM-118: interior sub-block on OOB row by=3 must preserve parent pan (4, 0)");
					}
				}
			}

			// 2. Mandatory same-input negative control (Rule 3): identical frames (A == A, exact same 64x24
			// size and settings) prove StillZero genuinely runs on subField and stamps every in-bounds
			// sub-block (by in 0..2) with (0, 0, 1, 1), while OOB row by == 3 still is NOT stamped.
			{
				Dejudder::MotionWarp stillWarp(fixture.Log(), gpu, settings);
				Assert::IsTrue(stillWarp.Estimate(a.planes, a.planes), L"identical 64x24 estimate (negative control)");
				pl_gpu_finish(gpu);
				int sw = 0, sh = 0;
				const std::vector<float> sf = downloadSubField(stillWarp, sw, sh);
				Assert::AreEqual(8, sw);
				Assert::AreEqual(4, sh);
				for (int by = 0; by < 3; ++by)
					for (int bx = 0; bx < sw; ++bx)
					{
						const size_t idx = (static_cast<size_t>(by) * sw + bx) * 4;
						Assert::IsTrue(isStillZeroStamp(sf[idx], sf[idx + 1], sf[idx + 2], sf[idx + 3]),
							L"negative control: StillZero must stamp every in-bounds sub-block (by=0..2) on A==A with (0, 0, 1, 1)");
					}
				for (int bx = 0; bx < sw; ++bx)
				{
					const size_t idx = (static_cast<size_t>(3) * sw + bx) * 4;
					Assert::IsFalse(isStillZeroStamp(sf[idx], sf[idx + 1], sf[idx + 2], sf[idx + 3]),
						L"GEM-118: even on identical A==A, StillZero must not stamp out-of-bounds row by=3 with (0, 0, 1, 1)");
					Assert::IsTrue(sf[idx + 3] < 0.5f,
						L"GEM-118: out-of-bounds row by=3 on identical A==A must keep incoming w=0");
				}
			}
			AssertCleanLibplaceboLog(log, "StillZeroDoesNotStampOutOfBoundsSubFieldRowOnNonMultipleOf16Height");
		}

		// GEM-115 (VE-MATCHER-FIXES): OpticalFlowSearch must verify ahead->forward.size() and
		// ahead->backward.size() cover gridW * gridH * 2 int16s before calling UpdateSubresource.
		// A truncated or empty vector buffer with matching halfW/halfH/gridW/gridH must be rejected
		// cleanly with NoPairAhead() == true and PairSizeMismatch() == true (falling back to block
		// search), whereas a nullptr ahead pair reports NoPairAhead() == true and PairSizeMismatch() == false.
		BEGIN_TEST_METHOD_ATTRIBUTE(OpticalFlowSearchRejectsTruncatedBackwardVectorsWithVisibleDiagnostics)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OpticalFlowSearchRejectsTruncatedBackwardVectorsWithVisibleDiagnostics)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			constexpr int kOfW = 128, kOfH = 64;
			constexpr int kPanX = 4;
			const DejudderFrame fa = MakeDejudderFrame(kOfW, kOfH,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame fb = MakeDejudderFrame(kOfW, kOfH,
				[kPanX](int x, int y) { return DejudderTexture(x - kPanX, y); },
				[kPanX](int x, int y, int c) { return DejudderTexture((x - kPanX / 2) * 2, y, 7 + c); });
			DejudderGpuPlanes a, b;
			UploadDejudderFrame(gpu, fa, a);
			UploadDejudderFrame(gpu, fb, b);

			const std::shared_ptr<MotionAhead::Flow> completeFlow =
				SyntheticAheadFlow(kOfW, kOfH, kPanX / 2, 10, 0, 0, 0, 0);
			const size_t expectedInts = static_cast<size_t>(completeFlow->gridW) *
				static_cast<size_t>(completeFlow->gridH) * 2u;
			Assert::IsTrue(expectedInts >= 4u, L"synthetic flow grid must be non-empty");
			Assert::AreEqual(expectedInts, completeFlow->forward.size(), L"complete forward vector count");
			Assert::AreEqual(expectedInts, completeFlow->backward.size(), L"complete backward vector count");

			Dejudder::Settings settings = DejudderTestSettings();
			settings.opticalFlow = true;
			Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);

			// 1. Complete flow baseline on exact same inputs: proves dimsOk and D3D11 upload succeed
			// when both forward and backward arrays hold gridW * gridH * 2 elements.
			warp.SetExternalFlow(completeFlow);
			Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"complete external flow estimate");
			Assert::IsFalse(warp.NoPairAhead(), L"complete matching flow must not report NoPairAhead");
			Assert::IsFalse(warp.PairSizeMismatch(), L"complete matching flow must not report PairSizeMismatch");
			Assert::IsTrue(warp.ExternalFlowUsed(), L"complete matching flow must be accepted and uploaded");
			Assert::IsTrue(warp.OpticalFlowUsed(), L"complete matching flow must mark OpticalFlowUsed");

			// 2. Truncated backward (one vector short: expectedInts - 2) with matching metadata and full forward.
			auto truncBackward = std::make_shared<MotionAhead::Flow>(*completeFlow);
			truncBackward->backward.resize(expectedInts - 2u);
			warp.SetExternalFlow(truncBackward);
			Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"truncated backward flow must fall back cleanly");
			Assert::IsTrue(warp.NoPairAhead(), L"GEM-115: truncated backward flow must report NoPairAhead");
			Assert::IsTrue(warp.PairSizeMismatch(), L"GEM-115: truncated backward flow must report PairSizeMismatch");
			Assert::IsFalse(warp.ExternalFlowUsed(), L"GEM-115: truncated backward flow must not be uploaded");
			Assert::IsFalse(warp.OpticalFlowUsed(), L"GEM-115: truncated backward flow must fall back to block search");

			// 3. Empty backward with matching metadata and full forward (pre-fix passed nullptr/empty to UpdateSubresource).
			auto emptyBackward = std::make_shared<MotionAhead::Flow>(*completeFlow);
			emptyBackward->backward.clear();
			warp.SetExternalFlow(emptyBackward);
			Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"empty backward flow must fall back cleanly without OOB read");
			Assert::IsTrue(warp.NoPairAhead(), L"GEM-115: empty backward flow must report NoPairAhead");
			Assert::IsTrue(warp.PairSizeMismatch(), L"GEM-115: empty backward flow must report PairSizeMismatch");
			Assert::IsFalse(warp.ExternalFlowUsed(), L"GEM-115: empty backward flow must not be uploaded");
			Assert::IsFalse(warp.OpticalFlowUsed(), L"GEM-115: empty backward flow must fall back to block search");

			// 4. Symmetric guard check: truncated forward (one vector short: expectedInts - 2) with full backward.
			auto truncForward = std::make_shared<MotionAhead::Flow>(*completeFlow);
			truncForward->forward.resize(expectedInts - 2u);
			warp.SetExternalFlow(truncForward);
			Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"truncated forward flow must fall back cleanly");
			Assert::IsTrue(warp.NoPairAhead(), L"GEM-115: truncated forward flow must report NoPairAhead");
			Assert::IsTrue(warp.PairSizeMismatch(), L"GEM-115: truncated forward flow must report PairSizeMismatch");
			Assert::IsFalse(warp.ExternalFlowUsed(), L"GEM-115: truncated forward flow must not be uploaded");
			Assert::IsFalse(warp.OpticalFlowUsed(), L"GEM-115: truncated forward flow must fall back to block search");

			// 5. Mandatory same-input negative control (Rule 3): nullptr ahead pair on the exact same frames
			// must report NoPairAhead() == true AND PairSizeMismatch() == false (distinguishing a missing pair
			// from a truncated/mismatched pair, and proving PairSizeMismatch resets cleanly).
			warp.SetExternalFlow(nullptr);
			Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"null external flow estimate (negative control)");
			Assert::IsTrue(warp.NoPairAhead(), L"negative control: null ahead pair must report NoPairAhead");
			Assert::IsFalse(warp.PairSizeMismatch(),
				L"negative control: null ahead pair must report PairSizeMismatch == false");
			Assert::IsFalse(warp.ExternalFlowUsed(), L"negative control: null ahead pair must not mark ExternalFlowUsed");
			Assert::IsFalse(warp.OpticalFlowUsed(), L"negative control: null ahead pair must not mark OpticalFlowUsed");
			pl_gpu_finish(gpu);
			AssertCleanLibplaceboLog(log, "OpticalFlowSearchRejectsTruncatedBackwardVectorsWithVisibleDiagnostics");
		}

		// GEM-114 (I#3 VE-MATCHER-FIXES + Pass-A MED-2 0315bb8d1): on lowRes frames (SearchHalvings() == 1,
		// lowResAll == false), FadeMatch runs inside `inner` while FRAME_TRUST runs on the outer MotionWarp.
		// Outer FRAME_TRUST must bind inner->FadeStateTexture() both on a fresh tall instance (where outer
		// fadeState is nullptr) and after an in-place non-halved -> lowRes resize (where outer fadeState
		// remains allocated with stale non-fading z == 0 from the 256p estimate).
		BEGIN_TEST_METHOD_ATTRIBUTE(LowResFadePropagatesInnerFadeStateToOuterFrameTrustAndAfterResize)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LowResFadePropagatesInnerFadeStateToOuterFrameTrustAndAfterResize)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			struct LogScope
			{
				TargetLutGpuFixture& f;
				LogScope(TargetLutGpuFixture& fx, std::string* s) : f(fx) { f.CaptureLog(s); }
				~LogScope() { f.CaptureLog(nullptr); }
			} logScope(fixture, &log);

			constexpr int kFadeW = 128;
			constexpr int kSmallH = 256;    // 256^2 < 2 * 1080^2 -> SearchHalvings() == 0
			constexpr int kTallH = 1536;    // 1536^2 >= 2 * 1080^2 -> SearchHalvings() == 1
			constexpr float kFadeFloor = 0.25f;

			// Uniform multiplicative dimming about limited-range black (16 codes = 4096 in 16-bit):
			// -6% per frame keeps |d| ~ 6.5 codes in (0.75, 24), |1 - g| ~ 0.06 > 0.01, and implied black ~ 16 in (-12, 48).
			auto makeDimFrame = [](int w, int h, double level) -> DejudderFrame
			{
				return MakeDejudderFrame(w, h,
					[level](int x, int y) -> uint16_t {
						const double v = 4096.0 + (static_cast<double>(DejudderTexture(x, y, 13)) - 4096.0) * level;
						return static_cast<uint16_t>(std::lround((std::min)(65535.0, (std::max)(0.0, v))));
					},
					[](int, int, int c) -> uint16_t { return static_cast<uint16_t>(32768 + c); });
			};

			DejudderGpuPlanes tall0, tall1, tall2, smallA, smallB;
			UploadDejudderFrame(gpu, makeDimFrame(kFadeW, kTallH, 1.00), tall0);
			UploadDejudderFrame(gpu, makeDimFrame(kFadeW, kTallH, 0.94), tall1);
			UploadDejudderFrame(gpu, makeDimFrame(kFadeW, kTallH, 0.88), tall2);
			UploadDejudderFrame(gpu, makeDimFrame(kFadeW, kSmallH, 1.00), smallA);
			UploadDejudderFrame(gpu, makeDimFrame(kFadeW, kSmallH, 1.00), smallB);

			auto makeSettings = [kFadeFloor](bool fadeMatch) -> Dejudder::Settings
			{
				Dejudder::Settings s = DejudderTestSettings();
				s.lowRes = true;
				s.lowResAll = false;        // FadeMatch runs on inner; FRAME_TRUST runs on outer
				s.fadeMatch = fadeMatch;
				s.fadeFloor = kFadeFloor;
				s.strengthRate = 1.0f;      // settle to fadeFloor on the first confirmed fade pair
				s.motionScaleHi = 0.0f;     // disable D2 ramp so ONLY fade_floor drives FrameTrust().g
				s.trustScaleFull = 0.0f;    // disable D4 ramp so ONLY fade_floor drives FrameTrust().g
				s.motionRolloff = false;    // disable R-A roll-off so ONLY fade_floor drives FrameTrust().g
				s.hostReadable = true;
				return s;
			};

			// 1. Fresh lowRes MotionWarp (outer fadeState == nullptr): inner FadeMatch must propagate to outer FRAME_TRUST.
			{
				Dejudder::MotionWarp warp(fixture.Log(), gpu, makeSettings(true));
				Assert::IsTrue(warp.Estimate(tall0.planes, tall1.planes), L"fresh lowRes dimming pair 0->1");
				Assert::AreEqual(1, warp.SearchHalvings(), L"128x1536 lowRes must run with SearchHalvings() == 1");
				Assert::IsTrue(warp.Estimate(tall1.planes, tall2.planes), L"fresh lowRes dimming pair 1->2");
				pl_gpu_finish(gpu);
				Assert::AreEqual(1, warp.SearchHalvings(), L"128x1536 lowRes must stay at SearchHalvings() == 1");
				Assert::IsNotNull(warp.FadeStateForTest(),
					L"GEM-114 fresh lowRes: FadeStateForTest() must expose inner->FadeStateTexture()");
				const std::array<float, 3> ft = DownloadFrameTrust(gpu, warp);
				Assert::IsTrue(ft[0] >= 0.9f,
					(L"GEM-114 fresh lowRes: fade-corrected pair 1->2 must not hold as a cut (share=" +
						std::to_wstring(ft[0]) + L")").c_str());
				Assert::IsTrue(ft[1] >= kFadeFloor - 0.05f && ft[1] <= kFadeFloor + 0.05f,
					(L"GEM-114 fresh lowRes: outer FrameTrust().g must be attenuated to fadeFloor=0.25 (got " +
						std::to_wstring(ft[1]) + L")").c_str());
			}

			// 2. In-place resize from 128x256 (SearchHalvings() == 0, allocates outer fadeState with z == 0)
			// to 128x1536 (SearchHalvings() == 1): outer FRAME_TRUST must prefer inner->FadeStateTexture()
			// over the stale outer fadeState (Pass-A MED-2 fix 0315bb8d1).
			{
				Dejudder::MotionWarp warp(fixture.Log(), gpu, makeSettings(true));
				Assert::IsTrue(warp.Estimate(smallA.planes, smallB.planes), L"256p non-fading pre-resize estimate");
				pl_gpu_finish(gpu);
				Assert::AreEqual(0, warp.SearchHalvings(), L"128x256 pre-resize must run with SearchHalvings() == 0");
				const pl_tex preResizeFade = warp.FadeStateForTest();
				Assert::IsNotNull(preResizeFade, L"256p pre-resize fadeMatch=true must allocate outer fadeState");
				const std::array<float, 3> ftSmall = DownloadFrameTrust(gpu, warp);
				Assert::IsTrue(ftSmall[0] >= 0.9f, L"256p identical pair must have high trusted share");
				Assert::IsTrue(ftSmall[1] > 0.9f,
					(L"256p non-fading pair must keep unattenuated FrameTrust().g > 0.9 (got " +
						std::to_wstring(ftSmall[1]) + L")").c_str());

				Assert::IsTrue(warp.Estimate(tall0.planes, tall1.planes), L"post-resize lowRes dimming pair 0->1");
				Assert::AreEqual(1, warp.SearchHalvings(), L"post-resize 128x1536 must switch to SearchHalvings() == 1");
				Assert::IsTrue(warp.Estimate(tall1.planes, tall2.planes), L"post-resize lowRes dimming pair 1->2");
				pl_gpu_finish(gpu);
				Assert::AreEqual(1, warp.SearchHalvings(), L"post-resize 128x1536 must remain at SearchHalvings() == 1");
				const pl_tex postResizeFade = warp.FadeStateForTest();
				Assert::IsNotNull(postResizeFade,
					L"GEM-114 post-resize lowRes: FadeStateForTest() must remain non-null after in-place resize");
				Assert::IsTrue(postResizeFade != preResizeFade,
					L"GEM-114 post-resize lowRes: FadeStateForTest() must switch from stale outer fadeState to inner->FadeStateTexture()");
				const std::array<float, 3> ftTall = DownloadFrameTrust(gpu, warp);
				Assert::IsTrue(ftTall[0] >= 0.9f,
					(L"GEM-114 post-resize lowRes: fade-corrected pair 1->2 must not hold as a cut (share=" +
						std::to_wstring(ftTall[0]) + L")").c_str());
				Assert::IsTrue(ftTall[1] >= kFadeFloor - 0.05f && ftTall[1] <= kFadeFloor + 0.05f,
					(L"GEM-114 post-resize lowRes: stale outer fadeState shadowed inner->FadeStateTexture() (FrameTrust().g=" +
						std::to_wstring(ftTall[1]) + L")").c_str());
			}

			// 3. Mandatory same-input negative control (Rule 3): run the EXACT SAME 3-frame 128x1536 dimming
			// sequence with fadeMatch = false. Verifies (a) plain matching genuinely breaks under -6%/frame
			// dimming (ftNeg[0] < 0.25 vs ft[0] >= 0.9 with fadeMatch = true), proving the hazard is real on
			// these planes, and (b) FrameTrust().g stays > 0.9 without fadeMatch.
			{
				Dejudder::MotionWarp negWarp(fixture.Log(), gpu, makeSettings(false));
				Assert::IsTrue(negWarp.Estimate(tall0.planes, tall1.planes), L"negative control dimming pair 0->1");
				Assert::IsTrue(negWarp.Estimate(tall1.planes, tall2.planes), L"negative control dimming pair 1->2");
				pl_gpu_finish(gpu);
				Assert::AreEqual(1, negWarp.SearchHalvings(), L"negative control must also run at SearchHalvings() == 1");
				const std::array<float, 3> ftNeg = DownloadFrameTrust(gpu, negWarp);
				Assert::IsTrue(ftNeg[0] < 0.25f,
					(L"negative control (fadeMatch=false): -6%/frame dimming must break plain matching below minTrustedShare=0.25 (share=" +
						std::to_wstring(ftNeg[0]) + L")").c_str());
				Assert::IsTrue(ftNeg[1] > 0.9f,
					(L"negative control (fadeMatch=false): FrameTrust().g must remain > 0.9 (got " +
						std::to_wstring(ftNeg[1]) + L")").c_str());
			}

			// 4. Mandatory lowRes non-fading control with fadeMatch = true (exact same makeSettings(true), so
			// #define FADE 1 is compiled into outer FRAME_TRUST and reads inner->FadeStateTexture()): verifies
			// fadeFloor = 0.25 is genuinely gated on inner->FadeStateTexture().z > 0.5 and does not attenuate
			// a non-fading 128x1536 (SearchHalvings() == 1) pair.
			{
				Dejudder::MotionWarp plainWarp(fixture.Log(), gpu, makeSettings(true));
				Assert::IsTrue(plainWarp.Estimate(tall0.planes, tall0.planes), L"non-fading lowRes control pair 1");
				Assert::AreEqual(1, plainWarp.SearchHalvings(), L"non-fading lowRes control must run at SearchHalvings() == 1");
				Assert::IsTrue(plainWarp.Estimate(tall0.planes, tall0.planes), L"non-fading lowRes control pair 2");
				pl_gpu_finish(gpu);
				Assert::AreEqual(1, plainWarp.SearchHalvings(), L"non-fading lowRes control must remain at SearchHalvings() == 1");
				Assert::IsNotNull(plainWarp.FadeStateForTest(),
					L"non-fading lowRes control (fadeMatch=true): FadeStateForTest() must expose inner->FadeStateTexture()");
				const std::array<float, 3> ftPlain = DownloadFrameTrust(gpu, plainWarp);
				Assert::IsTrue(ftPlain[0] >= 0.9f,
					(L"non-fading lowRes control (fadeMatch=true): trusted share must be >= 0.9 (got " +
						std::to_wstring(ftPlain[0]) + L")").c_str());
				Assert::IsTrue(ftPlain[1] > 0.9f,
					(L"non-fading lowRes control (fadeMatch=true): non-fading FrameTrust().g must remain > 0.9 (got " +
						std::to_wstring(ftPlain[1]) + L")").c_str());
			}

			AssertCleanLibplaceboLog(log, "LowResFadePropagatesInnerFadeStateToOuterFrameTrustAndAfterResize");
		}

		// GEM-121 (I#6 VE-MATCHER-PERF): when both occlusionFill and dither occlusionSlot (0/1) are active
		// with matching SPLIT defines (subOk == settings.estSplit), Estimate dispatches OCCLUSION_BODY once
		// into occlusion[occlusionSlot] and aliases activeFillOcclusion to it. Verifies single-dispatch reuse,
		// bit-for-bit parity against standalone dither occlusion (occlusionFill=false) and standalone fillOcclusion
		// Warp (occlusionSlot=-1) across both alternating slots, preservation of Occlusion(0) when writing
		// Occlusion(1), and same-input negative controls proving non-trivial occlusion and active D5 fill.
		BEGIN_TEST_METHOD_ATTRIBUTE(OcclusionFillSingleDispatchReuseMatchesSeparateDispatchAndPreservesAlternatingSlot)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OcclusionFillSingleDispatchReuseMatchesSeparateDispatchAndPreservesAlternatingSlot)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			struct LogScope
			{
				TargetLutGpuFixture& f;
				LogScope(TargetLutGpuFixture& fx, std::string* s) : f(fx) { f.CaptureLog(s); }
				~LogScope() { f.CaptureLog(nullptr); }
			} logScope(fixture, &log);

			constexpr int kOccW = 256, kOccH = 128;
			constexpr int kDx1 = 8;
			constexpr int kDx2 = -8;
			auto inObj1 = [](int x, int y) { return x >= 96 && x < 144 && y >= 32 && y < 80; };
			auto inObj2 = [](int x, int y) { return x >= 32 && x < 80 && y >= 48 && y < 96; };

			// Pair 1 (slot 0): dx = +8, dy = 0 pan with a 48x48 occluding object removed in B -> genuine occluded
			// blocks in Occlusion(0) and genuine D5 fill pixels in Warp(a1, 0.5f, out).
			const DejudderFrame fa1 = MakeDejudderFrame(kOccW, kOccH,
				[&](int x, int y) { return inObj1(x, y) ? DejudderTexture(x, y, 55) : DejudderTexture(x, y); },
				[&](int x, int y, int c) { return inObj1(x * 2, y) ? DejudderTexture(x * 2, y, 57 + c) : DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame fb1 = MakeDejudderFrame(kOccW, kOccH,
				[kDx1](int x, int y) { return DejudderTexture(x - kDx1, y); },
				[kDx1](int x, int y, int c) { return DejudderTexture((x - kDx1 / 2) * 2, y, 7 + c); });

			// Pair 2 (slot 1): opposite pan dx = -8, dy = 0 and a disjoint 48x48 occluded region so Occlusion(1)
			// is strictly distinct from Occlusion(0).
			const DejudderFrame fa2 = MakeDejudderFrame(kOccW, kOccH,
				[&](int x, int y) { return inObj2(x, y) ? DejudderTexture(x, y, 77) : DejudderTexture(x, y, 21); },
				[&](int x, int y, int c) { return inObj2(x * 2, y) ? DejudderTexture(x * 2, y, 79 + c) : DejudderTexture(x * 2, y, 27 + c); });
			const DejudderFrame fb2 = MakeDejudderFrame(kOccW, kOccH,
				[kDx2](int x, int y) { return DejudderTexture(x - kDx2, y, 21); },
				[kDx2](int x, int y, int c) { return DejudderTexture((x - kDx2 / 2) * 2, y, 27 + c); });

			DejudderGpuPlanes a1, b1, a2, b2;
			UploadDejudderFrame(gpu, fa1, a1);
			UploadDejudderFrame(gpu, fb1, b1);
			UploadDejudderFrame(gpu, fa2, a2);
			UploadDejudderFrame(gpu, fb2, b2);

			auto downloadOcclusionRaw = [gpu](const Dejudder::MotionWarp& warp, int slot) -> std::vector<uint16_t>
			{
				pl_tex occ = warp.Occlusion(slot);
				Assert::IsNotNull(occ, L"MotionWarp::Occlusion(slot) must be allocated");
				Assert::AreEqual(warp.BlocksX(), occ->params.w, L"Occlusion width must match BlocksX");
				Assert::AreEqual(warp.BlocksY(), occ->params.h, L"Occlusion height must match BlocksY");
				std::vector<uint16_t> raw(static_cast<size_t>(occ->params.w) * occ->params.h * 4u);
				pl_tex_transfer_params download{};
				download.tex = occ;
				download.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &download), L"Occlusion texture is not host-readable");
				return raw;
			};

			auto countOcclusion = [](const std::vector<uint16_t>& raw, int& occluded, int& visible)
			{
				occluded = 0;
				visible = 0;
				for (size_t i = 0; i + 3 < raw.size(); i += 4)
				{
					if (HalfBits(raw[i]) < 0.5f)
						++occluded;
					else
						++visible;
				}
			};

			auto makeSettings = [](bool occlusionFill) -> Dejudder::Settings
			{
				Dejudder::Settings s = DejudderTestSettings();
				s.occlusionFill = occlusionFill;
				s.estSplit = true;
				s.hostReadable = true;
				return s;
			};

			// 1. Shared single-dispatch path (occlusionFill = true, estSplit = true, alternating slots 0 -> 1).
			Dejudder::MotionWarp sharedWarp(fixture.Log(), gpu, makeSettings(true));
			sharedWarp.SetPassTiming(true, true);
			Assert::IsTrue(sharedWarp.Estimate(a1.planes, b1.planes, 0), L"GEM-121 shared Estimate #1 (slot 0)");
			Assert::AreEqual(size_t(1), sharedWarp.PassMs().count("VideoProcessor de-judder: occlusion for the dither"),
				L"GEM-121: shared Estimate #1 must dispatch the unified occlusion pass once");
			Assert::AreEqual(size_t(0), sharedWarp.PassMs().count("VideoProcessor de-judder: occlusion for the fill (D5)"),
				L"GEM-121: shared Estimate #1 must not dispatch a redundant standalone fill occlusion pass");
			pl_gpu_finish(gpu);

			const std::vector<uint16_t> sharedOcc0Before = downloadOcclusionRaw(sharedWarp, 0);
			int occ0Occluded = 0, occ0Visible = 0;
			countOcclusion(sharedOcc0Before, occ0Occluded, occ0Visible);
			Assert::IsTrue(occ0Occluded > 0 && occ0Visible > 0,
				(L"negative control: Occlusion(0) must be non-trivial (occluded=" + std::to_wstring(occ0Occluded) +
					L", visible=" + std::to_wstring(occ0Visible) + L")").c_str());

			Dejudder::Planes sharedWarped1;
			Assert::IsTrue(sharedWarp.Warp(a1.planes, 0.5f, sharedWarped1), L"GEM-121 shared Warp #1 (slot 0)");
			pl_gpu_finish(gpu);
			const std::vector<uint16_t> sharedLuma1 = DownloadPlane(gpu, sharedWarped1.luma);
			const std::vector<uint16_t> sharedChroma1 = DownloadPlane(gpu, sharedWarped1.chroma);

			// Estimate #2 into slot 1: must preserve Occlusion(0) bit-for-bit while writing distinct Occlusion(1).
			Assert::IsTrue(sharedWarp.Estimate(a2.planes, b2.planes, 1), L"GEM-121 shared Estimate #2 (slot 1)");
			Assert::AreEqual(size_t(0), sharedWarp.PassMs().count("VideoProcessor de-judder: occlusion for the fill (D5)"),
				L"GEM-121: shared Estimate #2 (slot 1) must not dispatch a redundant standalone fill occlusion pass");
			pl_gpu_finish(gpu);

			const std::vector<uint16_t> sharedOcc0After = downloadOcclusionRaw(sharedWarp, 0);
			const std::vector<uint16_t> sharedOcc1After = downloadOcclusionRaw(sharedWarp, 1);
			Assert::AreEqual(sharedOcc0Before.size(), sharedOcc0After.size());
			Assert::AreEqual(0, std::memcmp(sharedOcc0Before.data(), sharedOcc0After.data(),
				sharedOcc0Before.size() * sizeof(uint16_t)),
				L"GEM-121: Estimate #2 into slot 1 must preserve Occlusion(0) bit-for-bit");
			int occ1Occluded = 0, occ1Visible = 0;
			countOcclusion(sharedOcc1After, occ1Occluded, occ1Visible);
			Assert::IsTrue(occ1Occluded > 0 && occ1Visible > 0,
				(L"GEM-121: Occlusion(1) must be non-trivial (occluded=" + std::to_wstring(occ1Occluded) +
					L", visible=" + std::to_wstring(occ1Visible) + L")").c_str());
			Assert::IsTrue(std::memcmp(sharedOcc0After.data(), sharedOcc1After.data(),
				sharedOcc0After.size() * sizeof(uint16_t)) != 0,
				L"GEM-121: Occlusion(1) from distinct pair 2 must differ from preserved Occlusion(0)");

			Dejudder::Planes sharedWarped2;
			Assert::IsTrue(sharedWarp.Warp(a2.planes, 0.5f, sharedWarped2), L"GEM-121 shared Warp #2 (slot 1)");
			pl_gpu_finish(gpu);
			const std::vector<uint16_t> sharedLuma2 = DownloadPlane(gpu, sharedWarped2.luma);
			const std::vector<uint16_t> sharedChroma2 = DownloadPlane(gpu, sharedWarped2.chroma);

			// 2. Reference standalone dither occlusion (occlusionFill = false, occlusionSlot = 0):
			// Occlusion(0) must match GEM-121 bit-for-bit, and Warp without occlusionFill serves as a same-input
			// negative control proving activeFillOcclusion genuinely drove D5 fill in luma and chroma.
			Dejudder::MotionWarp ditherRef(fixture.Log(), gpu, makeSettings(false));
			Assert::IsTrue(ditherRef.Estimate(a1.planes, b1.planes, 0), L"standalone dither occlusion Estimate #1");
			pl_gpu_finish(gpu);
			const std::vector<uint16_t> refOcc0 = downloadOcclusionRaw(ditherRef, 0);
			Assert::AreEqual(refOcc0.size(), sharedOcc0Before.size());
			Assert::AreEqual(0, std::memcmp(refOcc0.data(), sharedOcc0Before.data(),
				refOcc0.size() * sizeof(uint16_t)),
				L"GEM-121: shared Occlusion(0) must match standalone occlusionFill=false Occlusion(0) bit-for-bit");

			Dejudder::Planes noFillWarped1;
			Assert::IsTrue(ditherRef.Warp(a1.planes, 0.5f, noFillWarped1), L"negative control Warp without occlusionFill");
			pl_gpu_finish(gpu);
			const std::vector<uint16_t> noFillLuma1 = DownloadPlane(gpu, noFillWarped1.luma);
			const std::vector<uint16_t> noFillChroma1 = DownloadPlane(gpu, noFillWarped1.chroma);
			Assert::IsTrue(sharedLuma1.size() == noFillLuma1.size() &&
				std::memcmp(sharedLuma1.data(), noFillLuma1.data(), sharedLuma1.size() * sizeof(uint16_t)) != 0,
				L"negative control: activeFillOcclusion D5 fill must alter warped luma vs occlusionFill=false");
			Assert::IsTrue(sharedChroma1.size() == noFillChroma1.size() &&
				std::memcmp(sharedChroma1.data(), noFillChroma1.data(), sharedChroma1.size() * sizeof(uint16_t)) != 0,
				L"negative control: activeFillOcclusion D5 fill must alter warped chroma vs occlusionFill=false");

			// 3. Reference non-reused fillOcclusion path (occlusionFill = true, occlusionSlot = -1):
			// warped luma and chroma for both pairs must match GEM-121 aliased activeFillOcclusion bit-for-bit.
			Dejudder::MotionWarp separateFillRef(fixture.Log(), gpu, makeSettings(true));
			separateFillRef.SetPassTiming(true, true);
			Assert::IsTrue(separateFillRef.Estimate(a1.planes, b1.planes, -1), L"non-reused fillOcclusion Estimate #1");
			Assert::AreEqual(size_t(1), separateFillRef.PassMs().count("VideoProcessor de-judder: occlusion for the fill (D5)"),
				L"non-dither occlusionSlot=-1 must dispatch dedicated fill occlusion pass");
			Assert::AreEqual(size_t(0), separateFillRef.PassMs().count("VideoProcessor de-judder: occlusion for the dither"),
				L"non-dither occlusionSlot=-1 must not dispatch dither occlusion pass");
			Dejudder::Planes sepWarped1;
			Assert::IsTrue(separateFillRef.Warp(a1.planes, 0.5f, sepWarped1), L"non-reused fillOcclusion Warp #1");
			pl_gpu_finish(gpu);
			const std::vector<uint16_t> sepLuma1 = DownloadPlane(gpu, sepWarped1.luma);
			const std::vector<uint16_t> sepChroma1 = DownloadPlane(gpu, sepWarped1.chroma);
			Assert::AreEqual(sepLuma1.size(), sharedLuma1.size());
			Assert::AreEqual(0, std::memcmp(sepLuma1.data(), sharedLuma1.data(),
				sepLuma1.size() * sizeof(uint16_t)),
				L"GEM-121: Warp #1 luma via aliased Occlusion(0) must match non-reused fillOcclusion bit-for-bit");
			Assert::AreEqual(sepChroma1.size(), sharedChroma1.size());
			Assert::AreEqual(0, std::memcmp(sepChroma1.data(), sharedChroma1.data(),
				sepChroma1.size() * sizeof(uint16_t)),
				L"GEM-121: Warp #1 chroma via aliased Occlusion(0) must match non-reused fillOcclusion bit-for-bit");

			Assert::IsTrue(separateFillRef.Estimate(a2.planes, b2.planes, -1), L"non-reused fillOcclusion Estimate #2");
			Dejudder::Planes sepWarped2;
			Assert::IsTrue(separateFillRef.Warp(a2.planes, 0.5f, sepWarped2), L"non-reused fillOcclusion Warp #2");
			pl_gpu_finish(gpu);
			const std::vector<uint16_t> sepLuma2 = DownloadPlane(gpu, sepWarped2.luma);
			const std::vector<uint16_t> sepChroma2 = DownloadPlane(gpu, sepWarped2.chroma);
			Assert::AreEqual(sepLuma2.size(), sharedLuma2.size());
			Assert::AreEqual(0, std::memcmp(sepLuma2.data(), sharedLuma2.data(),
				sepLuma2.size() * sizeof(uint16_t)),
				L"GEM-121: Warp #2 luma via aliased Occlusion(1) must match non-reused fillOcclusion bit-for-bit");
			Assert::AreEqual(sepChroma2.size(), sharedChroma2.size());
			Assert::AreEqual(0, std::memcmp(sepChroma2.data(), sharedChroma2.data(),
				sepChroma2.size() * sizeof(uint16_t)),
				L"GEM-121: Warp #2 chroma via aliased Occlusion(1) must match non-reused fillOcclusion bit-for-bit");

			AssertCleanLibplaceboLog(log, "OcclusionFillSingleDispatchReuseMatchesSeparateDispatchAndPreservesAlternatingSlot");
		}

		// GEM-139 (J#1 MC-SEARCH): verifies bit-exact parity of the optimized parallel SEARCH_BODY
		// (l2_from/l1_from/to_win[324], thread-local L1 reduction, parallel half-pel into l1_tab summed
		// in exact (y, x) order) and REFINE_BODY (lead-thread rf_cand/rf_med/rf_nc/rf_dup duplicate skip)
		// against the untouched SEARCH_BODY_SERIAL / REFINE_BODY_SERIAL references across:
		//   1. globalTwo = false (L1_NSTARTS = 3, ZGROUP = 6), pairs 1 (unseeded) and 2 (use_temporal != 0),
		//   2. globalTwo = true  (L1_NSTARTS = 4, ZGROUP = 7), both seeded full-field bit-exactness vs serial
		//      and unseeded active-second-global interior parity + genuine beyond-coarse-range two-global
		//      (+128 / -128) tracking with same-input globalTwo = false negative control,
		//   3. same-input non-triviality checks (pan + counter-moving object + half-pel subpixel region) and
		//      static (F0, F0) negative control proving DownloadField + texel equality detects field changes.
		BEGIN_TEST_METHOD_ATTRIBUTE(McSearchParallelMatchesSerialSearchBitIdenticallyAcrossSingleAndTwoGlobal)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(McSearchParallelMatchesSerialSearchBitIdenticallyAcrossSingleAndTwoGlobal)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			struct LogScope
			{
				TargetLutGpuFixture& f;
				LogScope(TargetLutGpuFixture& fx, std::string* s) : f(fx) { f.CaptureLog(s); }
				~LogScope() { f.CaptureLog(nullptr); }
			} logScope(fixture, &log);

			constexpr int kMcW = 288, kMcH = 144;
			constexpr int kPanX = 10, kPanY = 4;       // dominant uniform pan (+5, +2) half-res -> dense REFINE_BODY duplicates
			constexpr int kObj1Dx = -6, kObj1Dy = 6;   // distinct moving object (-3, +3) half-res
			constexpr int kObj2Dx = 5, kObj2Dy = 3;    // odd source shift (+2.5, +1.5) half-res -> genuine half-pel refinement

			auto inObj1 = [=](int x, int y, int t)
			{
				return x >= 48 + kObj1Dx * t && x < 112 + kObj1Dx * t &&
					y >= 16 + kObj1Dy * t && y < 80 + kObj1Dy * t;
			};
			auto inObj2 = [=](int x, int y, int t)
			{
				return x >= 160 + kObj2Dx * t && x < 224 + kObj2Dx * t &&
					y >= 56 + kObj2Dy * t && y < 120 + kObj2Dy * t;
			};
			// Band-limited 2D trigonometric texture for Object 2 so odd-pixel (+5, +3) shifts have
			// < 1 code bilinear half-pel error (trusted in Field()) while whole-pel offsets have >> 10 codes.
			auto smoothHalfPelTexture = [](int x, int y) -> uint16_t
			{
				const double fx = static_cast<double>(x);
				const double fy = static_cast<double>(y);
				const double v = 32768.0 +
					8000.0 * std::sin(0.21 * fx + 0.13 * fy) +
					7000.0 * std::cos(0.17 * fx - 0.23 * fy) +
					5000.0 * std::sin(0.31 * fx + 0.29 * fy);
				return static_cast<uint16_t>(std::lround((std::min)(65535.0, (std::max)(0.0, v))));
			};

			auto makeMultiMotionFrame = [&](int t) -> DejudderFrame
			{
				return MakeDejudderFrame(kMcW, kMcH,
					[&](int x, int y) -> uint16_t
					{
						if (inObj1(x, y, t))
							return DejudderTexture(x - kObj1Dx * t, y - kObj1Dy * t, 37);
						if (inObj2(x, y, t))
							return smoothHalfPelTexture(x - kObj2Dx * t, y - kObj2Dy * t);
						return DejudderTexture(x - kPanX * t, y - kPanY * t, 1);
					},
					[&](int x, int y, int c) -> uint16_t
					{
						const int sx = x * 2;
						if (inObj1(sx, y, t))
							return DejudderTexture(sx - kObj1Dx * t, y - kObj1Dy * t, 41 + c);
						if (inObj2(sx, y, t))
							return static_cast<uint16_t>(32768 + c * 64);
						return DejudderTexture(sx - kPanX * t, y - kPanY * t, 7 + c);
					});
			};

			DejudderGpuPlanes f0, f1, f2;
			UploadDejudderFrame(gpu, makeMultiMotionFrame(0), f0);
			UploadDejudderFrame(gpu, makeMultiMotionFrame(1), f1);
			UploadDejudderFrame(gpu, makeMultiMotionFrame(2), f2);

			auto assertBitExact = [](const DejudderField& par, const DejudderField& ser, const wchar_t* label)
			{
				Assert::AreEqual(ser.blocksX, par.blocksX, (std::wstring(label) + L": blocksX mismatch").c_str());
				Assert::AreEqual(ser.blocksY, par.blocksY, (std::wstring(label) + L": blocksY mismatch").c_str());
				Assert::AreEqual(ser.texels.size(), par.texels.size(), (std::wstring(label) + L": texel count mismatch").c_str());
				Assert::IsFalse(par.texels.empty(), (std::wstring(label) + L": empty field").c_str());
				float maxAbsDiff = 0.0f;
				size_t firstBad = par.texels.size();
				for (size_t i = 0; i < par.texels.size(); ++i)
				{
					const float p = par.texels[i], s = ser.texels[i];
					Assert::IsTrue(std::isfinite(p) && std::isfinite(s),
						(std::wstring(label) + L": non-finite texel at index " + std::to_wstring(i)).c_str());
					const float d = std::fabs(p - s);
					if (d > maxAbsDiff)
						maxAbsDiff = d;
					if (p != s && firstBad == par.texels.size())
						firstBad = i;
				}
				if (firstBad != par.texels.size() || maxAbsDiff != 0.0f)
				{
					const size_t blk = firstBad / 4u;
					const size_t bx = blk % static_cast<size_t>(par.blocksX);
					const size_t by = blk / static_cast<size_t>(par.blocksX);
					const size_t ch = firstBad % 4u;
					const std::wstring msg = std::wstring(label) +
						L": parallel vs serial mismatch (maxAbsDiff=" + std::to_wstring(maxAbsDiff) +
						L", first at block (" + std::to_wstring(bx) + L"," + std::to_wstring(by) +
						L") ch=" + std::to_wstring(ch) + L": par=" + std::to_wstring(par.texels[firstBad]) +
						L", ser=" + std::to_wstring(ser.texels[firstBad]) + L")";
					Assert::Fail(msg.c_str());
				}
				Assert::IsTrue(par.texels == ser.texels, (std::wstring(label) + L": texels vector inequality").c_str());
			};

			auto assertNonTrivialRegions = [&](const DejudderField& field, const wchar_t* label)
			{
				int panBlocks = 0, obj1Blocks = 0, obj2HalfPelBlocks = 0;
				for (int by = 0; by < field.blocksY; ++by)
				{
					for (int bx = 0; bx < field.blocksX; ++bx)
					{
						if (!field.trusted(bx, by))
							continue;
						const float vx = field.vx(bx, by), vy = field.vy(bx, by);
						if (std::fabs(vx - static_cast<float>(kPanX)) <= 0.5f &&
							std::fabs(vy - static_cast<float>(kPanY)) <= 0.5f)
							++panBlocks;
						if (std::fabs(vx - static_cast<float>(kObj1Dx)) <= 0.5f &&
							std::fabs(vy - static_cast<float>(kObj1Dy)) <= 0.5f)
							++obj1Blocks;
						if (std::fabs(vx - static_cast<float>(kObj2Dx)) <= 0.5f &&
							std::fabs(vy - static_cast<float>(kObj2Dy)) <= 0.5f &&
							(std::fabs(vx - std::round(vx * 0.5f) * 2.0f) >= 0.5f ||
								std::fabs(vy - std::round(vy * 0.5f) * 2.0f) >= 0.5f))
							++obj2HalfPelBlocks;
					}
				}
				Assert::IsTrue(panBlocks >= 32,
					(std::wstring(label) + L": negative control failed - expected >= 32 trusted pan (+10,+4) blocks, got " +
						std::to_wstring(panBlocks)).c_str());
				Assert::IsTrue(obj1Blocks >= 2,
					(std::wstring(label) + L": negative control failed - expected >= 2 trusted object-1 (-6,+6) blocks, got " +
						std::to_wstring(obj1Blocks)).c_str());
				Assert::IsTrue(obj2HalfPelBlocks >= 2,
					(std::wstring(label) + L": negative control failed - expected >= 2 trusted half-pel (+5,+3) blocks, got " +
						std::to_wstring(obj2HalfPelBlocks)).c_str());
			};

			auto makeSettings = [](bool globalTwo) -> Dejudder::Settings
			{
				Dejudder::Settings s = DejudderTestSettings();
				s.globalPrior = true;
				s.globalTwo = globalTwo;
				s.estCandidates = true;   // enables REFINE_BODY second sweep + temporal prior on pair 2
				s.estLambda = 0.5f;
				s.estGate = false;
				s.estQpel = false;
				s.opticalFlow = false;
				s.hostReadable = true;
				return s;
			};

			// 1. globalTwo = false (L1_NSTARTS = 3, ZGROUP = 6): bit-exact parity of parallel SEARCH_BODY +
			// REFINE_BODY vs SEARCH_BODY_SERIAL + REFINE_BODY_SERIAL across pair 1 (unseeded) and pair 2 (use_temporal != 0).
			DejudderField parPair1Field, parPair1Fwd, serPair1Field, serPair2Field;
			{
				const Dejudder::Settings s = makeSettings(false);
				Dejudder::MotionWarp parallelWarp(fixture.Log(), gpu, s);
				Dejudder::MotionWarp serialWarp(fixture.Log(), gpu, s);
				parallelWarp.SetSerialSearchForTest(false);
				serialWarp.SetSerialSearchForTest(true);
				parallelWarp.SetPassTiming(true, true);
				serialWarp.SetPassTiming(true, true);

				// Pair 1 (f0 -> f1, use_temporal == 0)
				Assert::IsTrue(parallelWarp.Estimate(f0.planes, f1.planes), L"GEM-139 single-global parallel pair 1");
				Assert::IsTrue(serialWarp.Estimate(f0.planes, f1.planes), L"GEM-139 single-global serial pair 1");
				Assert::AreEqual(size_t(1), parallelWarp.PassMs().count("VideoProcessor de-judder: block search"),
					L"parallelWarp must dispatch parallel SEARCH_BODY");
				Assert::AreEqual(size_t(1), parallelWarp.PassMs().count("VideoProcessor de-judder: second sweep (11a E1)"),
					L"parallelWarp must dispatch parallel REFINE_BODY");
				Assert::AreEqual(size_t(1), serialWarp.PassMs().count("VideoProcessor de-judder: block search (serial reference)"),
					L"serialWarp must dispatch SEARCH_BODY_SERIAL");
				Assert::AreEqual(size_t(1), serialWarp.PassMs().count("VideoProcessor de-judder: second sweep (11a E1, serial reference)"),
					L"serialWarp must dispatch REFINE_BODY_SERIAL");
				pl_gpu_finish(gpu);

				parPair1Field = DownloadField(gpu, parallelWarp);
				serPair1Field = DownloadField(gpu, serialWarp);
				parPair1Fwd = DownloadField(gpu, parallelWarp, parallelWarp.Forward());
				const DejudderField serPair1Fwd = DownloadField(gpu, serialWarp, serialWarp.Forward());
				const DejudderField parPair1Bwd = DownloadField(gpu, parallelWarp, parallelWarp.Backward());
				const DejudderField serPair1Bwd = DownloadField(gpu, serialWarp, serialWarp.Backward());

				assertBitExact(parPair1Field, serPair1Field, L"GEM-139 globalTwo=false pair 1 Field");
				assertBitExact(parPair1Fwd, serPair1Fwd, L"GEM-139 globalTwo=false pair 1 Forward");
				assertBitExact(parPair1Bwd, serPair1Bwd, L"GEM-139 globalTwo=false pair 1 Backward");
				assertNonTrivialRegions(parPair1Field, L"GEM-139 globalTwo=false pair 1");

				// Pair 2 (f1 -> f2, use_temporal != 0 in both SEARCH_BODY and REFINE_BODY)
				Assert::IsTrue(parallelWarp.Estimate(f1.planes, f2.planes), L"GEM-139 single-global parallel pair 2");
				Assert::IsTrue(serialWarp.Estimate(f1.planes, f2.planes), L"GEM-139 single-global serial pair 2");
				pl_gpu_finish(gpu);

				const DejudderField parPair2Field = DownloadField(gpu, parallelWarp);
				serPair2Field = DownloadField(gpu, serialWarp);
				const DejudderField parPair2Fwd = DownloadField(gpu, parallelWarp, parallelWarp.Forward());
				const DejudderField serPair2Fwd = DownloadField(gpu, serialWarp, serialWarp.Forward());
				const DejudderField parPair2Bwd = DownloadField(gpu, parallelWarp, parallelWarp.Backward());
				const DejudderField serPair2Bwd = DownloadField(gpu, serialWarp, serialWarp.Backward());

				assertBitExact(parPair2Field, serPair2Field, L"GEM-139 globalTwo=false pair 2 Field (temporal)");
				assertBitExact(parPair2Fwd, serPair2Fwd, L"GEM-139 globalTwo=false pair 2 Forward (temporal)");
				assertBitExact(parPair2Bwd, serPair2Bwd, L"GEM-139 globalTwo=false pair 2 Backward (temporal)");
				assertNonTrivialRegions(parPair2Field, L"GEM-139 globalTwo=false pair 2 (temporal)");
			}

			// 2a. globalTwo = true (L1_NSTARTS = 4, ZGROUP = 7) seeded full-field bit-exactness vs serial reference:
			// SEARCH_BODY_SERIAL has only one global candidate (two = settings.globalTwo && settings.globalPrior && !serialSearchForTest).
			// Supplying the matching pan seed on a clean 100%-pan 3-frame 256x128 sequence (so GapSeedHolds() deterministically
			// accepts panSeed with forwardSad, backwardSad << 0.25 * zeroSad) gives both paths the exact same globalVector while
			// parallelWarp compiles and runs the #define GLOBAL_TWO 1 (L1_NSTARTS = 4, ZGROUP = 7) shader with globalSecond = 0
			// across pairs 1 and 2. (f0, f1, f2 stay untouched for Sections 1, 2b, and 3.)
			{
				auto makePurePanFrame = [&](int t) -> DejudderFrame
				{
					return MakeDejudderFrame(kMcW, kMcH,
						[&](int x, int y) -> uint16_t { return DejudderTexture(x - kPanX * t, y - kPanY * t, 1); },
						[&](int x, int y, int c) -> uint16_t { return DejudderTexture(x * 2 - kPanX * t, y - kPanY * t, 7 + c); });
				};
				DejudderGpuPlanes seedF0, seedF1, seedF2;
				UploadDejudderFrame(gpu, makePurePanFrame(0), seedF0);
				UploadDejudderFrame(gpu, makePurePanFrame(1), seedF1);
				UploadDejudderFrame(gpu, makePurePanFrame(2), seedF2);

				const Dejudder::Settings sTwo = makeSettings(true);
				Dejudder::MotionWarp parTwoSeeded(fixture.Log(), gpu, sTwo);
				Dejudder::MotionWarp serSeeded(fixture.Log(), gpu, sTwo);
				parTwoSeeded.SetSerialSearchForTest(false);
				serSeeded.SetSerialSearchForTest(true);
				const float panSeed[2][4] = {
					{ static_cast<float>(kPanX) / 8.0f, static_cast<float>(kPanY) / 8.0f, 0.5f, 1.0f },
					{ -static_cast<float>(kPanX) / 8.0f, -static_cast<float>(kPanY) / 8.0f, 0.5f, 1.0f }
				};

				for (int pair = 0; pair < 2; ++pair)
				{
					const Dejudder::Planes& pa = pair == 0 ? seedF0.planes : seedF1.planes;
					const Dejudder::Planes& pb = pair == 0 ? seedF1.planes : seedF2.planes;
					parTwoSeeded.SetSearchSeed(panSeed);
					serSeeded.SetSearchSeed(panSeed);
					Assert::IsTrue(parTwoSeeded.Estimate(pa, pb), L"GEM-139 globalTwo=true seeded parallel estimate");
					Assert::IsTrue(serSeeded.Estimate(pa, pb), L"GEM-139 globalTwo=true seeded serial estimate");
					Assert::IsTrue(parTwoSeeded.SearchSeedUsed(), L"seeded parallel GLOBAL_TWO must accept pan seed");
					Assert::IsTrue(serSeeded.SearchSeedUsed(), L"seeded serial reference must accept pan seed");
					Assert::IsFalse(parTwoSeeded.SearchSeedRejected(), L"seeded parallel GLOBAL_TWO must not reject clean pan seed");
					Assert::IsFalse(serSeeded.SearchSeedRejected(), L"seeded serial reference must not reject clean pan seed");
					pl_gpu_finish(gpu);

					const std::wstring tag = pair == 0 ? L"GEM-139 globalTwo=true seeded pair 1" : L"GEM-139 globalTwo=true seeded pair 2 (temporal)";
					const DejudderField parField = DownloadField(gpu, parTwoSeeded);
					const DejudderField serField = DownloadField(gpu, serSeeded);
					assertBitExact(parField, serField, (tag + L" Field").c_str());
					assertBitExact(DownloadField(gpu, parTwoSeeded, parTwoSeeded.Forward()),
						DownloadField(gpu, serSeeded, serSeeded.Forward()), (tag + L" Forward").c_str());
					assertBitExact(DownloadField(gpu, parTwoSeeded, parTwoSeeded.Backward()),
						DownloadField(gpu, serSeeded, serSeeded.Backward()), (tag + L" Backward").c_str());

					int seededPanBlocks = 0;
					for (int by = 0; by < parField.blocksY; ++by)
						for (int bx = 0; bx < parField.blocksX; ++bx)
							if (parField.trusted(bx, by) &&
								std::fabs(parField.vx(bx, by) - static_cast<float>(kPanX)) <= 0.5f &&
								std::fabs(parField.vy(bx, by) - static_cast<float>(kPanY)) <= 0.5f)
								++seededPanBlocks;
					Assert::IsTrue(seededPanBlocks >= 64,
						(tag + L": expected >= 64 trusted pan (+10,+4) blocks on clean pan sequence, got " +
							std::to_wstring(seededPanBlocks)).c_str());
				}
			}

			// 2b. globalTwo = true (L1_NSTARTS = 4, ZGROUP = 7) unseeded on the exact same 3-frame sequence:
			// globalSecond is active (have_g2 == true, exercising L1 k == 3, l1_tab[3*361..], pk_s[3*NT..], ZGROUP = 7);
			// all three regions must track cleanly and interior true-match blocks must remain bit-exact with serialWarp.
			{
				const Dejudder::Settings sTwo = makeSettings(true);
				Dejudder::MotionWarp parTwoUnseeded(fixture.Log(), gpu, sTwo);
				parTwoUnseeded.SetSerialSearchForTest(false);

				const std::pair<int, int> interiorCheckBlocks[] = {
					{ 9, 1 }, { 10, 1 }, { 11, 1 }, { 12, 1 },   // background pan (+10, +4) interior
					{ 4, 3 },                                    // Object 1 (-6, +6) interior
					{ 10, 5 }                                    // Object 2 (+5, +3) half-pel interior
				};
				for (int pair = 0; pair < 2; ++pair)
				{
					const Dejudder::Planes& pa = pair == 0 ? f0.planes : f1.planes;
					const Dejudder::Planes& pb = pair == 0 ? f1.planes : f2.planes;
					Assert::IsTrue(parTwoUnseeded.Estimate(pa, pb), L"GEM-139 globalTwo=true unseeded estimate");
					pl_gpu_finish(gpu);
					const DejudderField parField = DownloadField(gpu, parTwoUnseeded);
					const DejudderField& serRef = pair == 0 ? serPair1Field : serPair2Field;
					const std::wstring tag = pair == 0 ? L"GEM-139 globalTwo=true unseeded pair 1" : L"GEM-139 globalTwo=true unseeded pair 2 (temporal)";
					assertNonTrivialRegions(parField, tag.c_str());
					for (const auto& bc : interiorCheckBlocks)
					{
						const size_t base = (static_cast<size_t>(bc.second) * parField.blocksX + bc.first) * 4u;
						for (size_t ch = 0; ch < 4u; ++ch)
						{
							Assert::IsTrue(parField.texels[base + ch] == serRef.texels[base + ch],
								(tag + L": interior block (" + std::to_wstring(bc.first) + L"," + std::to_wstring(bc.second) +
									L") ch=" + std::to_wstring(ch) + L" diverged from serial (" +
									std::to_wstring(parField.texels[base + ch]) + L" vs " +
									std::to_wstring(serRef.texels[base + ch]) + L")").c_str());
						}
					}
				}
			}

			// 2c. Genuine two-global beyond-coarse-range (512x128, top +128 px / bottom -128 px, coarseRange = 3 -> +-96 px):
			// proves GLOBAL_TWO's 4th L1 start (k == 3, l1_tab[3*361..], pk_s[3*NT..], s_centres[++nstarts], ZGROUP = 7)
			// genuinely wins in GEM-139's refactored SEARCH_BODY across pairs 1 & 2, with same-input globalTwo = false negative control.
			{
				constexpr int kTwoW = 512, kTwoH = 128, kSplitY = 64, kBigDx = 128;
				auto makeSplitFrame = [&](int t) -> DejudderFrame
				{
					return MakeDejudderFrame(kTwoW, kTwoH,
						[&](int x, int y) { return y < kSplitY ? DejudderTexture(x - kBigDx * t, y, 3) : DejudderTexture(x + kBigDx * t, y, 9); },
						[&](int x, int y, int c) { return DejudderTexture((x - (y < kSplitY ? kBigDx : -kBigDx) * t / 2) * 2, y, 7 + c); });
				};
				DejudderGpuPlanes t0, t1, t2;
				UploadDejudderFrame(gpu, makeSplitFrame(0), t0);
				UploadDejudderFrame(gpu, makeSplitFrame(1), t1);
				UploadDejudderFrame(gpu, makeSplitFrame(2), t2);

				auto countHalfMatched = [&](const DejudderField& field, bool top) -> std::pair<int, int>
				{
					int matched = 0, total = 0;
					const float want = top ? static_cast<float>(kBigDx) : -static_cast<float>(kBigDx);
					const int by0 = top ? 1 : 5;
					const int by1 = top ? 3 : 7;
					for (int by = by0; by < by1; ++by)
						for (int bx = 9; bx <= 22; ++bx)
						{
							++total;
							if (field.trusted(bx, by) &&
								std::fabs(field.vx(bx, by) - want) <= 0.5f &&
								std::fabs(field.vy(bx, by)) <= 0.5f)
								++matched;
						}
					return { matched, total };
				};

				Dejudder::Settings sTwoOn = makeSettings(true);
				sTwoOn.minTrustedShare = 0.0f;
				Dejudder::MotionWarp twoOn(fixture.Log(), gpu, sTwoOn);
				for (int pair = 0; pair < 2; ++pair)
				{
					Assert::IsTrue(twoOn.Estimate(pair == 0 ? t0.planes : t1.planes, pair == 0 ? t1.planes : t2.planes),
						L"GEM-139 beyond-coarse globalTwo=true estimate");
					pl_gpu_finish(gpu);
					const DejudderField field = DownloadField(gpu, twoOn);
					const auto top = countHalfMatched(field, true);
					const auto bot = countHalfMatched(field, false);
					Assert::IsTrue(top.first * 100 >= top.second * 90 && bot.first * 100 >= bot.second * 90,
						(L"GEM-139 globalTwo=true must track both +128/-128 halves (pair " + std::to_wstring(pair + 1) +
							L": top " + std::to_wstring(top.first) + L"/" + std::to_wstring(top.second) +
							L", bottom " + std::to_wstring(bot.first) + L"/" + std::to_wstring(bot.second) + L")").c_str());
				}

				// Mandatory same-input negative control (Rule 3): globalTwo = false on exact same planes must miss at least one half.
				Dejudder::Settings sTwoOff = makeSettings(false);
				sTwoOff.minTrustedShare = 0.0f;
				Dejudder::MotionWarp twoOff(fixture.Log(), gpu, sTwoOff);
				Assert::IsTrue(twoOff.Estimate(t0.planes, t1.planes), L"GEM-139 beyond-coarse globalTwo=false negative control");
				pl_gpu_finish(gpu);
				const DejudderField offField = DownloadField(gpu, twoOff);
				const auto offTop = countHalfMatched(offField, true);
				const auto offBot = countHalfMatched(offField, false);
				Assert::IsTrue(offTop.first * 100 < offTop.second * 50 || offBot.first * 100 < offBot.second * 50,
					(L"negative control: globalTwo=false must miss at least one beyond-coarse half (top " +
						std::to_wstring(offTop.first) + L"/" + std::to_wstring(offTop.second) +
						L", bottom " + std::to_wstring(offBot.first) + L"/" + std::to_wstring(offBot.second) + L")").c_str());
			}

			// 3. Mandatory same-input negative control (Rule 3): static (f0, f0) on the exact same f0 plane
			// must produce a strictly different Field() and Forward() from moving pair 1 (f0, f1), proving
			// DownloadField + exact texel comparison catches real field differences and is not vacuous.
			{
				Dejudder::MotionWarp staticWarp(fixture.Log(), gpu, makeSettings(false));
				Assert::IsTrue(staticWarp.Estimate(f0.planes, f0.planes), L"negative control static (f0, f0) estimate");
				pl_gpu_finish(gpu);
				const DejudderField staticField = DownloadField(gpu, staticWarp);
				const DejudderField staticFwd = DownloadField(gpu, staticWarp, staticWarp.Forward());
				Assert::IsTrue(parPair1Field.texels != staticField.texels,
					L"negative control: moving pair (f0, f1) Field() must differ from static (f0, f0) Field()");
				Assert::IsTrue(parPair1Fwd.texels != staticFwd.texels,
					L"negative control: moving pair (f0, f1) Forward() must differ from static (f0, f0) Forward()");
			}

			AssertCleanLibplaceboLog(log, "McSearchParallelMatchesSerialSearchBitIdenticallyAcrossSingleAndTwoGlobal");
		}

		// GEM-144 & GEM-151 (J#2 MC-SEARCH-2): verifies bit-exact parity and independent CPU
		// reference agreement across ALL J#2 matcher optimizations on a non-multiple-of-8
		// half-resolution frame (130x138 -> halfW=65 [65%8==1], halfH=69 [69%8==5], blocks=9x9,
		// subField=18x18):
		//   1. GLOBAL_BOTH_L1 explicit textureLod(0.0), QPEL 64-thread WG vs QPEL_BODY_SERIAL,
		//      VERIFY 10x10 vf_tile, CONSISTENCY TEXTURE_TOL & VECTOR_OK rolling 2-row from_half
		//      cache, PIXEL_MASK 18x18 from_half + 6x6 field/vok tiles (incl. 4x4 ws<=0 fallback
		//      hitting extreme corners [0][0] & [5][5]), GRAIN_ERROR 64-thread WG (estSplit=true
		//      and estSplit=false), and SPLIT_SEARCH 10x10 sp_search + sp_fq_[16] + candidate dedup.
		//   2. Bit-exact fast-vs-serial parity on Field, Forward, Backward, SubField, GrainError,
		//      PixelMask, VectorOk, and GlobalVector (xy/w exact, z within 1 fp16 ULP for L2 tree sum).
		//   3. Independent non-tautological CPU reference checks on downloaded halfA/halfB/field/subField
		//      for VECTOR_OK, CONSISTENCY TEXTURE_TOL, GRAIN_ERROR (split & non-split), and PIXEL_MASK.
		//   4. Mandatory same-input negative controls (Rule 3): QPEL on vs off, GRAIN_ERROR split vs
		//      non-split, TEXTURE_TOL on vs off, VERIFY on vs off, and VECTOR_OK threshold high vs normal.
		BEGIN_TEST_METHOD_ATTRIBUTE(McSearch2OptimizedPassesMatchSerialAndIndependentReferenceOnNonMultipleOf8Grid)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(McSearch2OptimizedPassesMatchSerialAndIndependentReferenceOnNonMultipleOf8Grid)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			struct LogScope
			{
				TargetLutGpuFixture& f;
				LogScope(TargetLutGpuFixture& fx, std::string* s) : f(fx) { f.CaptureLog(s); }
				~LogScope() { f.CaptureLog(nullptr); }
			} logScope(fixture, &log);

			constexpr int kJ2W = 142, kJ2H = 138;   // halfW=71 (71%8==7), halfH=69 (69%8==5), blocks=9x9 (non-multiple-of-8 WG1 edge on both axes)
			constexpr int kHalfW = (kJ2W + 1) / 2;
			constexpr int kHalfH = (kJ2H + 1) / 2;
			constexpr int kBlocksX = (kHalfW + 7) / 8;
			constexpr int kBlocksY = (kHalfH + 7) / 8;
			constexpr int kSplitY = 88;             // cuts middle of parent block row by=5 (y=80..95)
			constexpr double kUpDx = -6.5, kUpDy = -2.0;     // half-res (-3.25, -1.0): exact quarter-pel X, clear L2 peak, clean even splitYB=86
			constexpr double kLoDx = 4.5, kLoDy = -2.0;      // half-res (+2.25, -1.0): exact quarter-pel X, opposite X shear

			// Multi-scale continuous band-limited luma in [6768, 58768]: low frequencies survive L1/L2
			// (GlobalBoth D1), mid frequencies give sharp quarter-pel curvature (QPEL) and strong
			// neighbor differences (TEXTURE_TOL, VECTOR_OK) while keeping half-pel split SAD < 3.0.
			auto smoothMultiScale = [](double fx, double fy, double phase) -> double
			{
				return 32768.0
					+ 7500.0 * std::sin(0.055 * fx + 0.041 * fy + phase)
					+ 6500.0 * std::cos(0.047 * fx - 0.063 * fy - phase)
					+ 5000.0 * std::sin(0.19 * fx + 0.14 * fy + 1.3 * phase)
					+ 4500.0 * std::cos(0.16 * fx - 0.21 * fy + 0.7 * phase)
					+ 2500.0 * std::sin(0.37 * fx + 0.29 * fy - 0.5 * phase);
			};
			auto clampU16 = [](double v) -> uint16_t
			{
				return static_cast<uint16_t>(std::lround((std::min)(60000.0, (std::max)(4000.0, v))));
			};
			// Deterministic zero-mean temporal grain (+-1.25 8-bit codes = +-320 16-bit codes) so
			// GrainError().r is strictly positive on trusted blocks while keeping match SAD well under 3.0.
			auto grainNoise = [](int x, int y) -> double
			{
				const unsigned h = (static_cast<unsigned>(x) * 73856093u) ^ (static_cast<unsigned>(y) * 19349663u);
				return (((h * 2654435761u) >> 31) & 1u) ? 320.0 : -320.0;
			};

			const double splitYB = static_cast<double>(kSplitY) + kUpDy;   // 84.0 (even: exact half-res row 42, zero boundary mixing)
			const DejudderFrame fa = MakeDejudderFrame(kJ2W, kJ2H,
				[&](int x, int y) -> uint16_t
				{
					const double phase = y < kSplitY ? 0.0 : 2.1;
					return clampU16(smoothMultiScale(static_cast<double>(x), static_cast<double>(y), phase));
				},
				[](int x, int y, int c) -> uint16_t { return DejudderTexture(x * 2, y, 7 + c); });

			const DejudderFrame fb = MakeDejudderFrame(kJ2W, kJ2H,
				[&](int x, int y) -> uint16_t
				{
					// Occluded 2x2 block patch: where blocks (1..2, 1..2) = [16,48)x[16,48) in A land in B
					// under (-7.5, -4.0) -> [8,42)x[12,46). Forces f.z=0 and vectorOk=0 on all 4 blocks so
					// PIXEL_MASK hits ws<=0 4x4 fallback at p=(15,15) [index 5] and p=(16,16) [index 0].
					if (x >= 8 && x < 42 && y >= 12 && y < 46)
						return DejudderTexture(x, y, 77);
					double v = 0.0;
					if (static_cast<double>(y) < splitYB)
						v = smoothMultiScale(static_cast<double>(x) - kUpDx, static_cast<double>(y) - kUpDy, 0.0);
					else
						v = smoothMultiScale(static_cast<double>(x) - kLoDx, static_cast<double>(y) - kLoDy, 2.1);
					// Localized +14-code outlier on ~25% of block (6,2) [96..111, 32..47] -> lands at
					// [90..100)x[28..38) in B: passes CONSISTENCY (mean SAD < 3), fails VERIFY (>20% > 9 codes),
					// then enters VECTOR_OK rolling-cache promotion (f.z==0, f.w <= own_error).
					if (x >= 90 && x < 100 && y >= 28 && y < 38)
						v += 3584.0;
					v += grainNoise(x, y);
					return clampU16(v);
				},
				[](int x, int y, int c) -> uint16_t { return DejudderTexture(x * 2, y, 7 + c); });

			DejudderGpuPlanes a, b;
			UploadDejudderFrame(gpu, fa, a);
			UploadDejudderFrame(gpu, fb, b);

			auto downloadHalfTex = [gpu](pl_tex tex, int expectW, int expectH, int expectComps, const wchar_t* label) -> std::vector<float>
			{
				Assert::IsNotNull(tex, (std::wstring(label) + L": null texture").c_str());
				Assert::AreEqual(expectW, tex->params.w, (std::wstring(label) + L": unexpected width").c_str());
				Assert::AreEqual(expectH, tex->params.h, (std::wstring(label) + L": unexpected height").c_str());
				Assert::AreEqual(expectComps, tex->params.format->num_components, (std::wstring(label) + L": unexpected component count").c_str());
				std::vector<uint16_t> raw(static_cast<size_t>(expectW) * expectH * expectComps);
				pl_tex_transfer_params dl{};
				dl.tex = tex;
				dl.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), (std::wstring(label) + L": texture is not host-readable").c_str());
				std::vector<float> out(raw.size());
				for (size_t i = 0; i < raw.size(); ++i)
					out[i] = HalfBits(raw[i]);
				return out;
			};

			auto assertBitExactVec = [](const std::vector<float>& par, const std::vector<float>& ser, const wchar_t* label)
			{
				Assert::AreEqual(ser.size(), par.size(), (std::wstring(label) + L": size mismatch").c_str());
				Assert::IsFalse(par.empty(), (std::wstring(label) + L": empty buffer").c_str());
				float maxAbsDiff = 0.0f;
				size_t firstBad = par.size();
				for (size_t i = 0; i < par.size(); ++i)
				{
					Assert::IsTrue(std::isfinite(par[i]) && std::isfinite(ser[i]),
						(std::wstring(label) + L": non-finite element at " + std::to_wstring(i)).c_str());
					const float d = std::fabs(par[i] - ser[i]);
					if (d > maxAbsDiff)
						maxAbsDiff = d;
					if (par[i] != ser[i] && firstBad == par.size())
						firstBad = i;
				}
				if (firstBad != par.size() || maxAbsDiff != 0.0f)
				{
					Assert::Fail((std::wstring(label) + L": bit-exact mismatch (maxAbsDiff=" + std::to_wstring(maxAbsDiff) +
						L", first index=" + std::to_wstring(firstBad) + L": par=" + std::to_wstring(par[firstBad]) +
						L", ser=" + std::to_wstring(ser[firstBad]) + L")").c_str());
				}
				Assert::IsTrue(par == ser, (std::wstring(label) + L": vector inequality").c_str());
			};

			// Naive CPU bilinear sampler matching GLSL texture(to_half, (p + 0.5) / hs).r.
			auto cpuToLin = [](const std::vector<float>& halfImg, int w, int h, float px, float py) -> float
			{
				const float ux = (std::min)(static_cast<float>(w - 1), (std::max)(0.0f, px));
				const float uy = (std::min)(static_cast<float>(h - 1), (std::max)(0.0f, py));
				const int x0 = static_cast<int>(std::floor(ux));
				const int y0 = static_cast<int>(std::floor(uy));
				const int x1 = (std::min)(x0 + 1, w - 1);
				const int y1 = (std::min)(y0 + 1, h - 1);
				const float fx = ux - static_cast<float>(x0);
				const float fy = uy - static_cast<float>(y0);
				const float v00 = halfImg[static_cast<size_t>(y0) * w + x0];
				const float v10 = halfImg[static_cast<size_t>(y0) * w + x1];
				const float v01 = halfImg[static_cast<size_t>(y1) * w + x0];
				const float v11 = halfImg[static_cast<size_t>(y1) * w + x1];
				const float top = v00 + (v10 - v00) * fx;
				const float bot = v01 + (v11 - v01) * fx;
				return top + (bot - top) * fy;
			};

			auto makeFullSettings = []() -> Dejudder::Settings
			{
				Dejudder::Settings s = DejudderTestSettings();
				s.globalPrior = true;
				s.globalTwo = false;          // serialSearchForTest runs single-global reference
				s.estCandidates = true;
				s.estQpel = true;
				s.vectorSmooth = false;       // keep exact QPEL quarter-pel vectors visible into VERIFY & Field()
				s.verifyPixels = true;
				s.verifyFactor = 3.0f;
				s.verifyShare = 0.20f;
				s.textureTolerance = 0.25f;   // enables CONSISTENCY #define TEXTURE_TOL 1
				s.estSplit = true;            // enables SPLIT_SEARCH + GRAIN_ERROR #define SPLIT 1
				s.estStillZero = true;        // enables STILL_ZERO IN_PLACE
				s.pictureArea = true;
				s.pixelTrust = true;          // enables PIXEL_MASK shared tiles
				s.pixelTrustedVectors = true;
				s.pixelOwnTexture = 2.0f;     // enables VECTOR_OK rolling cache + PIXEL_OWN_VECTORS
				s.pixelOwnError = 3.0f;
				s.pixelFastFrom = 4.0f;       // enables PIXEL_FAST
				s.pixelFastFloor = 0.4f;
				s.opticalFlow = false;
				s.hostReadable = true;
				return s;
			};

			// ---- 1. Full J#2 pipeline: fast vs serial bit-exact parity + independent CPU references ----
			const Dejudder::Settings fullSettings = makeFullSettings();
			Dejudder::MotionWarp fast(fixture.Log(), gpu, fullSettings);
			Dejudder::MotionWarp serial(fixture.Log(), gpu, fullSettings);
			fast.SetSerialSearchForTest(false);
			serial.SetSerialSearchForTest(true);
			fast.SetPassTiming(true, true);
			serial.SetPassTiming(true, true);

			Assert::IsTrue(fast.Estimate(a.planes, b.planes, -1, true), L"J#2 fast Estimate failed");
			Assert::IsTrue(serial.Estimate(a.planes, b.planes, -1, true), L"J#2 serial Estimate failed");
			pl_gpu_finish(gpu);

			// Verify every J#2 pass actually dispatched on the expected path.
			Assert::AreEqual(size_t(1), fast.PassMs().count("VideoProcessor de-judder: global motion 1/8 (D1)"),
				L"fast must dispatch GLOBAL_BOTH_L1");
			Assert::AreEqual(size_t(1), fast.PassMs().count("VideoProcessor de-judder: quarter-pel (11a E3)"),
				L"fast must dispatch 64-thread QPEL_BODY");
			Assert::AreEqual(size_t(1), fast.PassMs().count("VideoProcessor de-judder: consistency"),
				L"fast must dispatch CONSISTENCY_BODY");
			Assert::AreEqual(size_t(1), fast.PassMs().count("VideoProcessor de-judder: pixel verification (M5)"),
				L"fast must dispatch VERIFY_BODY");
			Assert::AreEqual(size_t(1), fast.PassMs().count("VideoProcessor de-judder: identical blocks still"),
				L"fast must dispatch STILL_ZERO_BODY");
			Assert::AreEqual(size_t(1), fast.PassMs().count("VideoProcessor de-judder: block split (11a E2)"),
				L"fast must dispatch SPLIT_SEARCH_BODY");
			Assert::AreEqual(size_t(1), fast.PassMs().count("VideoProcessor de-judder: pixel trust vectors (M6)"),
				L"fast must dispatch VECTOR_OK_BODY");
			Assert::AreEqual(size_t(1), fast.PassMs().count("VideoProcessor de-judder: pixel trust (M6)"),
				L"fast must dispatch PIXEL_MASK_BODY");
			Assert::AreEqual(size_t(1), fast.PassMs().count("VideoProcessor de-judder: grain error (adaptive downscale)"),
				L"fast must dispatch 64-thread GRAIN_ERROR_BODY");
			if (fast.Field() && fast.Field()->params.format && (fast.Field()->params.format->caps & PL_FMT_CAP_READWRITE) != 0)
			{
				Assert::AreEqual(size_t(0), fast.PassMs().count("VideoProcessor de-judder: identical blocks still (copy back)"),
					L"STILL_ZERO must run fused IN_PLACE without copy-back when PL_FMT_CAP_READWRITE is supported");
			}
			Assert::AreEqual(size_t(1), serial.PassMs().count("VideoProcessor de-judder: global motion (D1, serial reference)"),
				L"serial must dispatch serial Global reference");
			Assert::AreEqual(size_t(1), serial.PassMs().count("VideoProcessor de-judder: quarter-pel (11a E3, serial reference)"),
				L"serial must dispatch QPEL_BODY_SERIAL");

			Assert::AreEqual(kBlocksX, fast.BlocksX(), L"130px width must produce 9 blocks (halfW=65)");
			Assert::AreEqual(kBlocksY, fast.BlocksY(), L"138px height must produce 9 blocks (halfH=69)");

			const DejudderField fastField = DownloadField(gpu, fast);
			const DejudderField serialField = DownloadField(gpu, serial);
			const DejudderField fastFwd = DownloadField(gpu, fast, fast.Forward());
			const DejudderField serialFwd = DownloadField(gpu, serial, serial.Forward());
			const DejudderField fastBwd = DownloadField(gpu, fast, fast.Backward());
			const DejudderField serialBwd = DownloadField(gpu, serial, serial.Backward());
			const std::vector<float> fastSub = downloadHalfTex(fast.SubField(), kBlocksX * 2, kBlocksY * 2, 4, L"fast SubField");
			const std::vector<float> serialSub = downloadHalfTex(serial.SubField(), kBlocksX * 2, kBlocksY * 2, 4, L"serial SubField");
			const std::vector<float> fastGrain = downloadHalfTex(fast.GrainError(), kBlocksX, kBlocksY, 4, L"fast GrainError");
			const std::vector<float> serialGrain = downloadHalfTex(serial.GrainError(), kBlocksX, kBlocksY, 4, L"serial GrainError");
			const std::vector<float> fastMask = downloadHalfTex(fast.PixelMask(), kHalfW, kHalfH, 1, L"fast PixelMask");
			const std::vector<float> serialMask = downloadHalfTex(serial.PixelMask(), kHalfW, kHalfH, 1, L"serial PixelMask");
			const std::vector<float> fastVok = downloadHalfTex(fast.VectorOk(), kBlocksX, kBlocksY, 4, L"fast VectorOk");
			const std::vector<float> serialVok = downloadHalfTex(serial.VectorOk(), kBlocksX, kBlocksY, 4, L"serial VectorOk");
			const std::vector<float> fastGlobal = downloadHalfTex(fast.GlobalVector(), 1, 1, 4, L"fast GlobalVector");
			const std::vector<float> serialGlobal = downloadHalfTex(serial.GlobalVector(), 1, 1, 4, L"serial GlobalVector");

			assertBitExactVec(fastField.texels, serialField.texels, L"J#2 Field");
			assertBitExactVec(fastFwd.texels, serialFwd.texels, L"J#2 Forward");
			assertBitExactVec(fastBwd.texels, serialBwd.texels, L"J#2 Backward");
			assertBitExactVec(fastSub, serialSub, L"J#2 SubField");
			assertBitExactVec(fastGrain, serialGrain, L"J#2 GrainError (estSplit=true)");
			assertBitExactVec(fastMask, serialMask, L"J#2 PixelMask");
			assertBitExactVec(fastVok, serialVok, L"J#2 VectorOk");

			// GlobalVector: xy (L1 winner via textureLod) and w must be exact; z (L2 ratio) within 1 fp16 ULP.
			Assert::IsTrue(fastGlobal[0] == serialGlobal[0] && fastGlobal[1] == serialGlobal[1] && fastGlobal[3] == serialGlobal[3],
				L"J#2 GlobalVector xy/w mismatch between GLOBAL_BOTH_L1 textureLod and serial Global");
			Assert::IsTrue(std::fabs(fastGlobal[2] - serialGlobal[2]) <= 1e-3f,
				L"J#2 GlobalVector confidence ratio diverged beyond 1 fp16 ULP");
			Assert::IsTrue(fastGlobal[0] < -0.25f && fastGlobal[1] < -0.25f && fastGlobal[2] < 0.9f,
				L"negative control: GlobalVector must confidently detect the non-zero dominant (-5.5, -4.0) shift");

			// Non-trivial activation & physics ground-truth checks across all regions (including WG1 edge blocks).
			int upperMatched = 0, lowerMatched = 0, qpelFractional = 0, edgeColMatched = 0, edgeRowMatched = 0;
			for (int by = 0; by < kBlocksY; ++by)
			{
				for (int bx = 0; bx < kBlocksX; ++bx)
				{
					if (!fastField.trusted(bx, by))
						continue;
					const float vx = fastField.vx(bx, by), vy = fastField.vy(bx, by);
					const bool hasQpel = std::fabs(vx - std::round(vx)) >= 0.25f || std::fabs(vy - std::round(vy)) >= 0.25f;
					if (hasQpel)
						++qpelFractional;
					if (by >= 1 && by <= 4 && std::fabs(vx - static_cast<float>(kUpDx)) <= 0.5f &&
						std::fabs(vy - static_cast<float>(kUpDy)) <= 0.5f)
					{
						++upperMatched;
						if (bx == kBlocksX - 1)
							++edgeColMatched;
					}
					if (by >= 6 && by <= 8 && std::fabs(vx - static_cast<float>(kLoDx)) <= 0.5f &&
						std::fabs(vy - static_cast<float>(kLoDy)) <= 0.5f)
					{
						++lowerMatched;
						if (bx == kBlocksX - 1)
							++edgeColMatched;
						if (by == kBlocksY - 1)
							++edgeRowMatched;
					}
				}
			}
			Assert::IsTrue(upperMatched >= 16,
				(L"negative control: expected >= 16 trusted upper (-5.5,-4.0) blocks, got " + std::to_wstring(upperMatched)).c_str());
			Assert::IsTrue(lowerMatched >= 12,
				(L"negative control: expected >= 12 trusted lower (+4.5,-4.0) blocks, got " + std::to_wstring(lowerMatched)).c_str());
			Assert::IsTrue(qpelFractional >= 16,
				(L"negative control: QPEL must produce >= 16 fractional quarter-pel vectors, got " + std::to_wstring(qpelFractional)).c_str());
			Assert::IsTrue(edgeColMatched >= 2,
				(L"edge stress (halfW%8==1): expected >= 2 trusted blocks on rightmost column bx=8, got " + std::to_wstring(edgeColMatched)).c_str());
			Assert::IsTrue(edgeRowMatched >= 4,
				(L"edge stress (halfH%8==5): expected >= 4 trusted blocks on bottom row by=8, got " + std::to_wstring(edgeRowMatched)).c_str());

			// Occluded 2x2 patch (1..2, 1..2) must be untrusted & vectorOk==0 so PIXEL_MASK triggers 4x4 fallback.
			for (int by = 1; by <= 2; ++by)
				for (int bx = 1; bx <= 2; ++bx)
				{
					Assert::IsFalse(fastField.trusted(bx, by), L"occluded 2x2 patch block must be untrusted");
					Assert::IsTrue(fastVok[(static_cast<size_t>(by) * kBlocksX + bx) * 4u] < 0.5f,
						L"occluded 2x2 patch block must have vectorOk == 0 to force PIXEL_MASK 4x4 fallback");
				}

			// SPLIT_SEARCH verification on split row by=5 (sub-block rows sby=10 upper, sby=11 lower).
			int splitUpperOk = 0, splitLowerOk = 0;
			const int subW = kBlocksX * 2;
			for (int sbx = 2; sbx < subW - 2; ++sbx)
			{
				const size_t iUp = (static_cast<size_t>(10) * subW + sbx) * 4u;
				const size_t iLo = (static_cast<size_t>(11) * subW + sbx) * 4u;
				if (fastSub[iUp + 3] > 0.5f && fastSub[iUp + 2] > 0.5f &&
					std::fabs(fastSub[iUp] - static_cast<float>(kUpDx)) <= 1.0f &&
					std::fabs(fastSub[iUp + 1] - static_cast<float>(kUpDy)) <= 1.0f)
					++splitUpperOk;
				if (fastSub[iLo + 3] > 0.5f && fastSub[iLo + 2] > 0.5f &&
					std::fabs(fastSub[iLo] - static_cast<float>(kLoDx)) <= 1.0f &&
					std::fabs(fastSub[iLo + 1] - static_cast<float>(kLoDy)) <= 1.0f)
					++splitLowerOk;
			}
			Assert::IsTrue(splitUpperOk >= 8 && splitLowerOk >= 8,
				(L"SPLIT_SEARCH must split row by=5 into upper/lower sub-blocks (up=" + std::to_wstring(splitUpperOk) +
					L", lo=" + std::to_wstring(splitLowerOk) + L")").c_str());

			// PixelMask non-triviality + GrainError positivity checks.
			int maskHigh = 0, maskLow = 0;
			for (float w : fastMask)
			{
				Assert::IsTrue(std::isfinite(w) && w >= -1e-4f && w <= 1.0001f, L"PixelMask weight out of [0, 1]");
				if (w > 0.9f) ++maskHigh;
				if (w < 0.1f) ++maskLow;
			}
			Assert::IsTrue(maskHigh >= 1500 && maskLow >= 100,
				(L"negative control: PixelMask must have both high and low weights (high=" + std::to_wstring(maskHigh) +
					L", low=" + std::to_wstring(maskLow) + L")").c_str());

			int grainPosBlocks = 0;
			for (int i = 0; i < kBlocksX * kBlocksY; ++i)
			{
				const float ge = fastGrain[static_cast<size_t>(i) * 4u];
				const float gy = fastGrain[static_cast<size_t>(i) * 4u + 1u];
				Assert::IsTrue(std::isfinite(ge) && ge >= 0.0f && std::isfinite(gy) && gy > 15.0f,
					L"GrainError must be finite with positive mean luma");
				if (ge > 0.2f)
					++grainPosBlocks;
			}
			Assert::IsTrue(grainPosBlocks >= 40,
				(L"negative control: GrainError must be strictly positive on noisy/divergent blocks, got " +
					std::to_wstring(grainPosBlocks)).c_str());

			// ---- Independent CPU reference checks on downloaded halfA & halfB (non-tautological!) ----
			const std::vector<float> halfA = downloadHalfTex(fast.Level(0, false), kHalfW, kHalfH, 1, L"halfA");
			const std::vector<float> halfB = downloadHalfTex(fast.Level(0, true), kHalfW, kHalfH, 1, L"halfB");

			// 1a. Naive 3-fetch CPU reference for VECTOR_OK_BODY (rolling 2-row cache, ALL 81 blocks incl. edges).
			const float ownError = fullSettings.pixelOwnError * fullSettings.matchTolerance;
			const float ownTexture = fullSettings.pixelOwnTexture;
			int promotedByVectorOk = 0;
			for (int by = 0; by < kBlocksY; ++by)
			{
				for (int bx = 0; bx < kBlocksX; ++bx)
				{
					const size_t bi = (static_cast<size_t>(by) * kBlocksX + bx) * 4u;
					const bool trusted = fastField.texels[bi + 2u] > 0.5f;
					const float sad = fastField.texels[bi + 3u];
					float cpuOk = trusted ? 1.0f : 0.0f;
					if (cpuOk < 0.5f && sad <= ownError)
					{
						float t = 0.0f;
						for (int y = 0; y < 8; ++y)
							for (int x = 0; x < 8; ++x)
							{
								const int px = (std::min)(kHalfW - 2, (std::max)(0, bx * 8 + x));
								const int py = (std::min)(kHalfH - 2, (std::max)(0, by * 8 + y));
								const float c0 = halfA[static_cast<size_t>(py) * kHalfW + px];
								const float cx = halfA[static_cast<size_t>(py) * kHalfW + (px + 1)];
								const float cy = halfA[static_cast<size_t>(py + 1) * kHalfW + px];
								t += std::fabs(cx - c0) + std::fabs(cy - c0);
							}
						cpuOk = (t / 128.0f >= ownTexture) ? 1.0f : 0.0f;
						if (cpuOk > 0.5f)
							++promotedByVectorOk;
					}
					const float gpuOk = fastVok[bi];
					Assert::IsTrue(std::fabs(gpuOk - cpuOk) < 1e-4f,
						(L"VECTOR_OK rolling-cache mismatch vs naive CPU ref at block (" + std::to_wstring(bx) + L"," +
							std::to_wstring(by) + L"): gpu=" + std::to_wstring(gpuOk) + L", cpu=" + std::to_wstring(cpuOk)).c_str());
				}
			}
			Assert::IsTrue(promotedByVectorOk >= 1,
				L"negative control: VECTOR_OK rolling-cache branch must promote >= 1 untrusted block (block (6,2))");

			// 1b. Naive CPU reference for GRAIN_ERROR_BODY (estSplit = true, ALL 81 blocks).
			double grainErrMeanAbsDiff = 0.0;
			for (int by = 0; by < kBlocksY; ++by)
			{
				for (int bx = 0; bx < kBlocksX; ++bx)
				{
					const size_t bi = (static_cast<size_t>(by) * kBlocksX + bx) * 4u;
					const float v0x = fastField.texels[bi] * 0.5f;
					const float v0y = fastField.texels[bi + 1u] * 0.5f;
					float qvx[4], qvy[4];
					for (int k = 0; k < 4; ++k)
					{
						const int sbx = bx * 2 + (k % 2);
						const int sby = by * 2 + (k / 2);
						const size_t si = (static_cast<size_t>(sby) * subW + sbx) * 4u;
						qvx[k] = fastSub[si + 3u] > 0.5f ? fastSub[si] * 0.5f : v0x;
						qvy[k] = fastSub[si + 3u] > 0.5f ? fastSub[si + 1u] * 0.5f : v0y;
					}
					float d[64];
					float meanD = 0.0f, meanY = 0.0f;
					for (int i = 0; i < 64; ++i)
					{
						const int px = bx * 8 + (i % 8);
						const int py = by * 8 + (i / 8);
						const int cx = (std::min)(kHalfW - 1, (std::max)(0, px));
						const int cy = (std::min)(kHalfH - 1, (std::max)(0, py));
						const float av = halfA[static_cast<size_t>(cy) * kHalfW + cx];
						const int qk = (i % 8) / 4 + 2 * ((i / 8) / 4);
						d[i] = av - cpuToLin(halfB, kHalfW, kHalfH, static_cast<float>(px) + qvx[qk], static_cast<float>(py) + qvy[qk]);
						meanD += d[i];
						meanY += av;
					}
					meanD /= 64.0f;
					float e = 0.0f;
					for (int i = 0; i < 64; ++i)
						e += std::fabs(d[i] - meanD);
					const float cpuErr = e / 64.0f;
					const float cpuMeanY = meanY / 64.0f;
					const float gpuErr = fastGrain[bi];
					const float gpuMeanY = fastGrain[bi + 1u];
					Assert::IsTrue(std::fabs(gpuMeanY - cpuMeanY) <= 0.125f,
						(L"GRAIN_ERROR mean_y mismatch at (" + std::to_wstring(bx) + L"," + std::to_wstring(by) + L")").c_str());
					Assert::IsTrue(std::fabs(gpuErr - cpuErr) <= 0.35f,
						(L"GRAIN_ERROR residual mismatch (estSplit=true) at (" + std::to_wstring(bx) + L"," + std::to_wstring(by) +
							L"): gpu=" + std::to_wstring(gpuErr) + L", cpu=" + std::to_wstring(cpuErr)).c_str());
					grainErrMeanAbsDiff += std::fabs(gpuErr - cpuErr);
				}
			}
			grainErrMeanAbsDiff /= static_cast<double>(kBlocksX * kBlocksY);
			Assert::IsTrue(grainErrMeanAbsDiff < 0.10,
				(L"GRAIN_ERROR (estSplit=true) mean abs diff vs CPU ref too large: " + std::to_wstring(grainErrMeanAbsDiff)).c_str());

			// 1c. Naive unoptimized CPU reference for PIXEL_MASK_BODY (no shared tiles, incl. 4x4 fallback).
			const float maskLo = fullSettings.pixelTrustLo * fullSettings.matchTolerance;
			const float maskHi = (std::max)(maskLo + 0.01f, fullSettings.pixelTrustHi * fullSettings.matchTolerance);
			const float fastFrom = fullSettings.pixelFastFrom;
			const float fastFloor = fullSettings.pixelFastFloor;
			auto smoothstep = [](float lo, float hi, float x) -> float
			{
				const float t = (std::min)(1.0f, (std::max)(0.0f, (x - lo) / (hi - lo)));
				return t * t * (3.0f - 2.0f * t);
			};
			int fallback4x4Pixels = 0;
			double maskMeanAbsDiff = 0.0;
			int maskEdgeChecked = 0;
			for (int py = 0; py < kHalfH; ++py)
			{
				for (int px = 0; px < kHalfW; ++px)
				{
					const float lpx = (static_cast<float>(px) + 0.5f) * 2.0f;
					const float lpy = (static_cast<float>(py) + 0.5f) * 2.0f;
					const float gx = lpx / 16.0f - 0.5f;
					const float gy = lpy / 16.0f - 0.5f;
					const int g0x = static_cast<int>(std::floor(gx));
					const int g0y = static_cast<int>(std::floor(gy));
					const float tx = gx - static_cast<float>(g0x);
					const float ty = gy - static_cast<float>(g0y);
					float vx = 0.0f, vy = 0.0f, ws = 0.0f;
					for (int dy = 0; dy <= 1; ++dy)
						for (int dx = 0; dx <= 1; ++dx)
						{
							const int fx = (std::min)(kBlocksX - 1, (std::max)(0, g0x + dx));
							const int fy = (std::min)(kBlocksY - 1, (std::max)(0, g0y + dy));
							const size_t fi = (static_cast<size_t>(fy) * kBlocksX + fx) * 4u;
							float w = (dx == 1 ? tx : 1.0f - tx) * (dy == 1 ? ty : 1.0f - ty);
							if (fastVok[fi] < 0.5f)
								w = 0.0f;
							vx += w * fastField.texels[fi];
							vy += w * fastField.texels[fi + 1u];
							ws += w;
						}
					if (ws <= 0.0f)
					{
						++fallback4x4Pixels;
						for (int dy = -1; dy <= 2; ++dy)
							for (int dx = -1; dx <= 2; ++dx)
							{
								const int fx = (std::min)(kBlocksX - 1, (std::max)(0, g0x + dx));
								const int fy = (std::min)(kBlocksY - 1, (std::max)(0, g0y + dy));
								const size_t fi = (static_cast<size_t>(fy) * kBlocksX + fx) * 4u;
								if (fastVok[fi] > 0.5f)
								{
									vx += fastField.texels[fi];
									vy += fastField.texels[fi + 1u];
									ws += 1.0f;
								}
							}
					}
					const float hvx = (ws > 0.0f ? vx / ws : 0.0f) * 0.5f;
					const float hvy = (ws > 0.0f ? vy / ws : 0.0f) * 0.5f;
					float e = 0.0f;
					for (int dy = -1; dy <= 1; ++dy)
						for (int dx = -1; dx <= 1; ++dx)
						{
							const int qx = (std::min)(kHalfW - 1, (std::max)(0, px + dx));
							const int qy = (std::min)(kHalfH - 1, (std::max)(0, py + dy));
							e += std::fabs(halfA[static_cast<size_t>(qy) * kHalfW + qx] -
								cpuToLin(halfB, kHalfW, kHalfH, static_cast<float>(qx) + hvx, static_cast<float>(qy) + hvy));
						}
					e /= 9.0f;
					const float speed = std::sqrt(hvx * hvx + hvy * hvy) * 2.0f;
					const float fastScale = 1.0f + (fastFloor - 1.0f) *
						(std::min)(1.0f, (std::max)(0.0f, (speed - fastFrom) / (std::max)(3.0f * fastFrom, 1.0f)));
					const float cpuW = 1.0f - smoothstep(maskLo * fastScale, maskHi * fastScale, e);
					const float gpuW = fastMask[static_cast<size_t>(py) * kHalfW + px];
					const float diff = std::fabs(gpuW - cpuW);
					maskMeanAbsDiff += diff;
					// Check extreme non-multiple-of-8 borders (x==64, y==68) away from split/occluded edges.
					if ((px == kHalfW - 1 && py >= 12 && py <= 36) || (py == kHalfH - 1 && px >= 12 && px <= 52))
					{
						++maskEdgeChecked;
						Assert::IsTrue(diff <= 0.08f,
							(L"PIXEL_MASK shared-tile edge mismatch at (" + std::to_wstring(px) + L"," + std::to_wstring(py) +
								L"): gpu=" + std::to_wstring(gpuW) + L", cpu=" + std::to_wstring(cpuW)).c_str());
					}
				}
			}
			maskMeanAbsDiff /= static_cast<double>(kHalfW * kHalfH);
			Assert::IsTrue(fallback4x4Pixels >= 4,
				(L"negative control: PIXEL_MASK 4x4 fallback (ws<=0) must activate inside untrusted patch, got " +
					std::to_wstring(fallback4x4Pixels)).c_str());
			Assert::IsTrue(maskEdgeChecked >= 50, L"must verify edge pixels at x=64 and y=68");
			Assert::IsTrue(maskMeanAbsDiff < 0.02,
				(L"PIXEL_MASK shared-tile mean abs diff vs naive CPU ref too large: " + std::to_wstring(maskMeanAbsDiff)).c_str());

			// ---- 2. Same-input negative controls proving each J#2 pass genuinely drives its output ----

			// 2a. GRAIN_ERROR with estSplit = false: bit-exact parity + independent CPU ref + negative control vs estSplit = true.
			{
				Dejudder::Settings sNoSplit = fullSettings;
				sNoSplit.estSplit = false;
				Dejudder::MotionWarp fastNoSplit(fixture.Log(), gpu, sNoSplit);
				Dejudder::MotionWarp serialNoSplit(fixture.Log(), gpu, sNoSplit);
				fastNoSplit.SetSerialSearchForTest(false);
				serialNoSplit.SetSerialSearchForTest(true);
				Assert::IsTrue(fastNoSplit.Estimate(a.planes, b.planes, -1, true), L"J#2 estSplit=false fast Estimate");
				Assert::IsTrue(serialNoSplit.Estimate(a.planes, b.planes, -1, true), L"J#2 estSplit=false serial Estimate");
				pl_gpu_finish(gpu);

				const std::vector<float> geFastNoSplit = downloadHalfTex(fastNoSplit.GrainError(), kBlocksX, kBlocksY, 4, L"fast GrainError noSplit");
				const std::vector<float> geSerNoSplit = downloadHalfTex(serialNoSplit.GrainError(), kBlocksX, kBlocksY, 4, L"serial GrainError noSplit");
				assertBitExactVec(geFastNoSplit, geSerNoSplit, L"J#2 GrainError (estSplit=false)");

				// Independent CPU check for estSplit=false GRAIN_ERROR_BODY (ge_v[0] = v0 path) across all 81 blocks.
				const DejudderField noSplitField = DownloadField(gpu, fastNoSplit);
				int splitRowDiffCount = 0;
				for (int by = 0; by < kBlocksY; ++by)
				{
					for (int bx = 0; bx < kBlocksX; ++bx)
					{
						const size_t bi = (static_cast<size_t>(by) * kBlocksX + bx) * 4u;
						const float vx = noSplitField.texels[bi] * 0.5f;
						const float vy = noSplitField.texels[bi + 1u] * 0.5f;
						float d[64];
						float meanD = 0.0f, meanY = 0.0f;
						for (int i = 0; i < 64; ++i)
						{
							const int px = bx * 8 + (i % 8);
							const int py = by * 8 + (i / 8);
							const int cx = (std::min)(kHalfW - 1, (std::max)(0, px));
							const int cy = (std::min)(kHalfH - 1, (std::max)(0, py));
							const float av = halfA[static_cast<size_t>(cy) * kHalfW + cx];
							d[i] = av - cpuToLin(halfB, kHalfW, kHalfH, static_cast<float>(px) + vx, static_cast<float>(py) + vy);
							meanD += d[i];
							meanY += av;
						}
						meanD /= 64.0f;
						float e = 0.0f;
						for (int i = 0; i < 64; ++i)
							e += std::fabs(d[i] - meanD);
						Assert::IsTrue(std::fabs(geFastNoSplit[bi + 1u] - meanY / 64.0f) <= 0.125f,
							L"GRAIN_ERROR (estSplit=false) mean_y mismatch vs CPU ref");
						Assert::IsTrue(std::fabs(geFastNoSplit[bi] - e / 64.0f) <= 0.35f,
							L"GRAIN_ERROR (estSplit=false) residual mismatch vs CPU ref");
						if (by == 5 && std::fabs(fastGrain[bi] - geFastNoSplit[bi]) > 0.5f)
							++splitRowDiffCount;
					}
				}
				Assert::IsTrue(splitRowDiffCount >= 4,
					(L"negative control: estSplit=true must alter GrainError on split row by=5 vs estSplit=false (changed=" +
						std::to_wstring(splitRowDiffCount) + L")").c_str());
			}

			// 2b. QPEL same-input negative control (estQpel = false): zero fractional quarter-pel vectors.
			{
				Dejudder::Settings sNoQpel = fullSettings;
				sNoQpel.estQpel = false;
				Dejudder::MotionWarp noQpel(fixture.Log(), gpu, sNoQpel);
				Assert::IsTrue(noQpel.Estimate(a.planes, b.planes), L"negative control estQpel=false");
				pl_gpu_finish(gpu);
				const DejudderField nqField = DownloadField(gpu, noQpel);
				for (int by = 0; by < kBlocksY; ++by)
					for (int bx = 0; bx < kBlocksX; ++bx)
					{
						const float vx = nqField.vx(bx, by), vy = nqField.vy(bx, by);
						Assert::IsTrue(std::fabs(vx - std::round(vx)) < 1e-4f && std::fabs(vy - std::round(vy)) < 1e-4f,
							L"negative control: estQpel=false must only emit whole source-pixel vectors");
					}
			}

			// 2c. VERIFY_BODY same-input negative control (verifyPixels = false vs true) on block (6,2).
			{
				Assert::IsFalse(fastField.trusted(6, 2),
					L"VERIFY_BODY (10x10 vf_tile) must withdraw trust from block (6,2) with 25% +14-code outlier");
				Dejudder::Settings sNoVerify = fullSettings;
				sNoVerify.verifyPixels = false;
				Dejudder::MotionWarp noVerify(fixture.Log(), gpu, sNoVerify);
				Assert::IsTrue(noVerify.Estimate(a.planes, b.planes), L"negative control verifyPixels=false");
				pl_gpu_finish(gpu);
				const DejudderField nvField = DownloadField(gpu, noVerify);
				Assert::IsTrue(nvField.trusted(6, 2),
					L"negative control: block (6,2) must pass CONSISTENCY when verifyPixels=false (proving VERIFY_BODY rejected it)");
			}

			// 2d. VECTOR_OK same-input negative control: raising pixelOwnTexture above block texture cancels promotion.
			{
				Assert::IsTrue(fastVok[(static_cast<size_t>(2) * kBlocksX + 6) * 4u] > 0.5f,
					L"VECTOR_OK rolling cache must promote untrusted detailed block (6,2)");
				Dejudder::Settings sHighTex = fullSettings;
				sHighTex.pixelOwnTexture = 1000.0f;
				Dejudder::MotionWarp highTex(fixture.Log(), gpu, sHighTex);
				Assert::IsTrue(highTex.Estimate(a.planes, b.planes), L"negative control pixelOwnTexture=1000");
				pl_gpu_finish(gpu);
				const std::vector<float> highVok = downloadHalfTex(highTex.VectorOk(), kBlocksX, kBlocksY, 4, L"highTex VectorOk");
				Assert::IsTrue(highVok[(static_cast<size_t>(2) * kBlocksX + 6) * 4u] < 0.5f,
					L"negative control: unreachable pixelOwnTexture=1000 must leave block (6,2) unpromoted (vectorOk==0)");
			}

			// 2e. CONSISTENCY TEXTURE_TOL rolling 2-row cache: independent naive 3-fetch CPU reference across
			// ALL 81 blocks (incl. edge blocks bx=8 [halfW%8==1] & by=8 [halfH%8==5]) + same-input textureTolerance=0 control.
			{
				const DejudderFrame texA = MakeDejudderFrame(kJ2W, kJ2H,
					[&](int x, int y) -> uint16_t { return clampU16(smoothMultiScale(static_cast<double>(x), static_cast<double>(y), 0.3)); },
					[](int x, int y, int c) -> uint16_t { return DejudderTexture(x * 2, y, 7 + c); });
				const DejudderFrame texB = MakeDejudderFrame(kJ2W, kJ2H,
					[&](int x, int y) -> uint16_t
					{
						// Exact (-4, -2) source shift (in-bounds at bx=8 & by=8) + 4x4-aligned +-4-code noise
						// (2x2 in half-res so neither 2x2 downsampling nor half-pel bilinear cancels it): fails
						// matchTolerance=3.0 alone, passes with TEXTURE_TOL.
						const double sign = (((x / 4) ^ (y / 4)) & 1) ? 1024.0 : -1024.0;
						return clampU16(smoothMultiScale(static_cast<double>(x + 4), static_cast<double>(y + 2), 0.3) + sign);
					},
					[](int x, int y, int c) -> uint16_t { return DejudderTexture(x * 2, y, 7 + c); });
				DejudderGpuPlanes ta, tb;
				UploadDejudderFrame(gpu, texA, ta);
				UploadDejudderFrame(gpu, texB, tb);

				Dejudder::Settings sTex = DejudderTestSettings();
				sTex.matchTolerance = 3.0f;
				sTex.textureTolerance = 0.5f;
				sTex.estQpel = false;
				sTex.vectorSmooth = false;
				sTex.verifyPixels = false;
				sTex.estStillZero = false;
				sTex.pictureArea = false;
				sTex.hostReadable = true;

				Dejudder::MotionWarp texOn(fixture.Log(), gpu, sTex);
				Assert::IsTrue(texOn.Estimate(ta.planes, tb.planes), L"TEXTURE_TOL=0.5 estimate");
				pl_gpu_finish(gpu);
				const DejudderField fOn = DownloadField(gpu, texOn);
				const DejudderField fwdOn = DownloadField(gpu, texOn, texOn.Forward());
				const DejudderField bwdOn = DownloadField(gpu, texOn, texOn.Backward());
				const std::vector<float> hA = downloadHalfTex(texOn.Level(0, false), kHalfW, kHalfH, 1, L"texOn halfA");

				int trustedOn = 0, edgeTrustedOn = 0;
				const float consPx = sTex.consistencyPixels;
				for (int by = 0; by < kBlocksY; ++by)
				{
					for (int bx = 0; bx < kBlocksX; ++bx)
					{
						const size_t bi = (static_cast<size_t>(by) * kBlocksX + bx) * 4u;
						const float fx = fwdOn.texels[bi], fy = fwdOn.texels[bi + 1u], fz = fwdOn.texels[bi + 2u];
						const int btx = (std::min)(kBlocksX - 1, (std::max)(0, static_cast<int>(std::floor((bx * 8.0f + 4.0f + fx) / 8.0f))));
						const int bty = (std::min)(kBlocksY - 1, (std::max)(0, static_cast<int>(std::floor((by * 8.0f + 4.0f + fy) / 8.0f))));
						const size_t gi = (static_cast<size_t>(bty) * kBlocksX + btx) * 4u;
						const float dx = fx + bwdOn.texels[gi], dy = fy + bwdOn.texels[gi + 1u];
						const bool consistent = std::sqrt(dx * dx + dy * dy) <= consPx;
						float tex = 0.0f;
						for (int y = 0; y < 8; ++y)
							for (int x = 0; x < 8; ++x)
							{
								const int px = (std::min)(kHalfW - 2, (std::max)(0, bx * 8 + x));
								const int py = (std::min)(kHalfH - 2, (std::max)(0, by * 8 + y));
								const float c0 = hA[static_cast<size_t>(py) * kHalfW + px];
								tex += std::fabs(hA[static_cast<size_t>(py) * kHalfW + (px + 1)] - c0) +
									std::fabs(hA[static_cast<size_t>(py + 1) * kHalfW + px] - c0);
							}
						const float extra = sTex.textureTolerance * tex / 128.0f;
						const bool cpuTrust = consistent && (fz <= sTex.matchTolerance + extra);
						Assert::AreEqual(cpuTrust, fOn.trusted(bx, by),
							(L"CONSISTENCY TEXTURE_TOL rolling-cache mismatch vs naive CPU ref at (" +
								std::to_wstring(bx) + L"," + std::to_wstring(by) + L")").c_str());
						if (fOn.trusted(bx, by))
						{
							++trustedOn;
							if (bx == kBlocksX - 1 || by == kBlocksY - 1)
								++edgeTrustedOn;
						}
					}
				}
				Assert::IsTrue(trustedOn >= 50 && edgeTrustedOn >= 8,
					(L"TEXTURE_TOL=0.5 must rescue noisy textured blocks incl. edges (trusted=" +
						std::to_wstring(trustedOn) + L", edge=" + std::to_wstring(edgeTrustedOn) + L")").c_str());

				// Same-input negative control: textureTolerance = 0.0f on exact same noisy planes.
				sTex.textureTolerance = 0.0f;
				Dejudder::MotionWarp texOff(fixture.Log(), gpu, sTex);
				Assert::IsTrue(texOff.Estimate(ta.planes, tb.planes), L"negative control TEXTURE_TOL=0");
				pl_gpu_finish(gpu);
				const DejudderField fOff = DownloadField(gpu, texOff);
				int trustedOff = 0;
				for (int by = 0; by < kBlocksY; ++by)
					for (int bx = 0; bx < kBlocksX; ++bx)
						if (fOff.trusted(bx, by))
							++trustedOff;
				Assert::IsTrue(trustedOff < 10 && trustedOn - trustedOff >= 40,
					(L"negative control: textureTolerance=0 must reject +-4-code noisy blocks (off=" +
						std::to_wstring(trustedOff) + L" vs on=" + std::to_wstring(trustedOn) + L")").c_str());
			}

			AssertCleanLibplaceboLog(log, "McSearch2OptimizedPassesMatchSerialAndIndependentReferenceOnNonMultipleOf8Grid");
		}

		// GEM-144 (J#2 MC-SEARCH-2): verifies STILL_ZERO_BODY fused single-pass IN_PLACE path
		// (PL_DESC_ACCESS_READWRITE) on a non-multiple-of-8 half-resolution frame (130x138 ->
		// blocks=9x9, subField=18x18 where column bx=17 covers x=136..143 >= 130 so any_px==false):
		//   1. Preserves Field() and SubField() texture pointer identity and eliminates copy-back dispatch
		//      when PL_FMT_CAP_READWRITE is supported.
		//   2. On A == A: stamps all in-bounds field & sub-field blocks to (0,0,1,0)/(0,0,1,1) while
		//      preserving the I#3 any_px guard on out-of-bounds subField column bx == 17.
		//   3. Same-input negative control (half-still / half-moving pair, plus estStillZero=false ref):
		//      stamps identical top-half blocks to (0,0,1) while leaving moving bottom-half blocks
		//      bit-identical to estStillZero=false (proving IN_PLACE does not wipe non-still blocks).
		//   4. Preserves S3-H5 #ifdef PICTURE guard under IN_PLACE (out-of-picture identical blocks stay untrusted).
		BEGIN_TEST_METHOD_ATTRIBUTE(StillZeroInPlacePreservesMovingHalfPictureAreaAndOobGuardOnNonMultipleOf8Grid)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StillZeroInPlacePreservesMovingHalfPictureAreaAndOobGuardOnNonMultipleOf8Grid)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			struct LogScope
			{
				TargetLutGpuFixture& f;
				LogScope(TargetLutGpuFixture& fx, std::string* s) : f(fx) { f.CaptureLog(s); }
				~LogScope() { f.CaptureLog(nullptr); }
			} logScope(fixture, &log);

			constexpr int kSzW = 130, kSzH = 138;   // blocks=9x9, subField=18x18 (col bx=17 is OOB: x=136..143 >= 130)
			constexpr int kSplitY = 64;             // by=0..3 identical, by=4..8 moving (-6, -2)
			constexpr int kMoveDx = -6, kMoveDy = -2;

			const DejudderFrame fa = MakeDejudderFrame(kSzW, kSzH,
				[kSplitY](int x, int y) { return y < kSplitY ? DejudderTexture(x, y, 3) : DejudderTexture(x, y, 19); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame fMoveAll = MakeDejudderFrame(kSzW, kSzH,
				[kSplitY, kMoveDx, kMoveDy](int x, int y)
				{
					const int sx = x - kMoveDx, sy = y - kMoveDy;
					return y < kSplitY ? DejudderTexture(sx, sy, 3) : DejudderTexture(sx, sy, 19);
				},
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame fHalfMove = MakeDejudderFrame(kSzW, kSzH,
				[kSplitY, kMoveDx, kMoveDy](int x, int y)
				{
					return y < kSplitY ? DejudderTexture(x, y, 3) : DejudderTexture(x - kMoveDx, y - kMoveDy, 19);
				},
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });

			DejudderGpuPlanes a, moveAll, halfMove;
			UploadDejudderFrame(gpu, fa, a);
			UploadDejudderFrame(gpu, fMoveAll, moveAll);
			UploadDejudderFrame(gpu, fHalfMove, halfMove);

			auto downloadSubField = [gpu](const Dejudder::MotionWarp& warp, int& sw, int& sh) -> std::vector<float>
			{
				pl_tex sf = warp.SubField();
				Assert::IsNotNull(sf, L"SubField must exist when estSplit=true");
				sw = sf->params.w;
				sh = sf->params.h;
				std::vector<uint16_t> raw(static_cast<size_t>(sw) * sh * 4u);
				pl_tex_transfer_params dl{};
				dl.tex = sf;
				dl.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"SubField is not host-readable");
				std::vector<float> out(raw.size());
				for (size_t i = 0; i < raw.size(); ++i)
					out[i] = HalfBits(raw[i]);
				return out;
			};

			auto isSubStillStamp = [](float vx, float vy, float trust, float w) -> bool
			{
				return std::fabs(vx) < 1e-4f && std::fabs(vy) < 1e-4f && trust > 0.5f && w > 0.5f;
			};

			Dejudder::Settings s = DejudderTestSettings();
			s.estStillZero = true;
			s.estSplit = true;
			s.verifyPixels = false;   // keep field pointer unswapped so pointer-identity assertion isolates StillZero
			s.pictureArea = false;
			s.hostReadable = true;

			// 1. Warm up on moving pair to allocate field & subField, then verify IN_PLACE pointer identity
			// and zero copy-back dispatch on identical A == A.
			Dejudder::MotionWarp warp(fixture.Log(), gpu, s);
			Assert::IsTrue(warp.Estimate(a.planes, moveAll.planes), L"initial moving estimate");
			pl_gpu_finish(gpu);
			const pl_tex fieldBefore = warp.Field();
			const pl_tex subBefore = warp.SubField();
			Assert::IsNotNull(fieldBefore, L"Field() must be allocated");
			Assert::IsNotNull(subBefore, L"SubField() must be allocated");

			warp.SetPassTiming(true, true);
			Assert::IsTrue(warp.Estimate(a.planes, a.planes), L"identical A == A estimate");
			pl_gpu_finish(gpu);

			Assert::IsTrue(warp.Field() == fieldBefore, L"STILL_ZERO IN_PLACE must preserve Field() texture pointer identity");
			Assert::IsTrue(warp.SubField() == subBefore, L"STILL_ZERO IN_PLACE must preserve SubField() texture pointer identity");
			Assert::AreEqual(size_t(1), warp.PassMs().count("VideoProcessor de-judder: identical blocks still"),
				L"STILL_ZERO must dispatch identical blocks still pass");
			if (fieldBefore->params.format && (fieldBefore->params.format->caps & PL_FMT_CAP_READWRITE) != 0)
			{
				Assert::AreEqual(size_t(0), warp.PassMs().count("VideoProcessor de-judder: identical blocks still (copy back)"),
					L"STILL_ZERO IN_PLACE must not dispatch copy-back pass when PL_FMT_CAP_READWRITE is set");
			}

			const DejudderField stillField = DownloadField(gpu, warp);
			Assert::AreEqual(9, stillField.blocksX);
			Assert::AreEqual(9, stillField.blocksY);
			for (int by = 0; by < stillField.blocksY; ++by)
				for (int bx = 0; bx < stillField.blocksX; ++bx)
				{
					const size_t i = (static_cast<size_t>(by) * stillField.blocksX + bx) * 4u;
					Assert::IsTrue(std::fabs(stillField.texels[i]) < 1e-4f &&
						std::fabs(stillField.texels[i + 1u]) < 1e-4f &&
						stillField.texels[i + 2u] > 0.5f &&
						std::fabs(stillField.texels[i + 3u]) < 1e-4f,
						L"STILL_ZERO IN_PLACE on A==A must stamp every Field block to (0, 0, 1, 0)");
				}

			int sw = 0, sh = 0;
			const std::vector<float> stillSub = downloadSubField(warp, sw, sh);
			Assert::AreEqual(18, sw);
			Assert::AreEqual(18, sh);
			for (int sby = 0; sby < sh; ++sby)
			{
				for (int sbx = 0; sbx < sw - 1; ++sbx)
				{
					const size_t i = (static_cast<size_t>(sby) * sw + sbx) * 4u;
					Assert::IsTrue(isSubStillStamp(stillSub[i], stillSub[i + 1u], stillSub[i + 2u], stillSub[i + 3u]),
						L"STILL_ZERO IN_PLACE on A==A must stamp every in-bounds sub-block (sbx=0..16) to (0, 0, 1, 1)");
				}
				const size_t oob = (static_cast<size_t>(sby) * sw + (sw - 1)) * 4u;
				Assert::IsFalse(isSubStillStamp(stillSub[oob], stillSub[oob + 1u], stillSub[oob + 2u], stillSub[oob + 3u]),
					L"I#3 any_px guard: STILL_ZERO IN_PLACE must not stamp OOB subField column sbx=17 (x=136..143 >= 130)");
				Assert::IsTrue(stillSub[oob + 3u] < 0.5f,
					L"I#3 any_px guard: OOB subField column sbx=17 must preserve incoming split flag w=0");
			}

			// 2. Half-still / half-moving pair (mandatory same-input negative control proving IN_PLACE
			// preserves non-still blocks without wiping the texture, and comparing against estStillZero=false).
			Assert::IsTrue(warp.Estimate(a.planes, halfMove.planes), L"half-still / half-moving estimate");
			pl_gpu_finish(gpu);
			Assert::IsTrue(warp.Field() == fieldBefore, L"half-moving estimate must keep Field() pointer identity");
			Assert::IsTrue(warp.SubField() == subBefore, L"half-moving estimate must keep SubField() pointer identity");
			const DejudderField halfField = DownloadField(gpu, warp);
			const std::vector<float> halfSub = downloadSubField(warp, sw, sh);

			for (int by = 0; by < 4; ++by)
				for (int bx = 0; bx < halfField.blocksX; ++bx)
				{
					Assert::IsTrue(halfField.trusted(bx, by) &&
						std::fabs(halfField.vx(bx, by)) < 1e-4f && std::fabs(halfField.vy(bx, by)) < 1e-4f,
						L"STILL_ZERO IN_PLACE must stamp identical top-half blocks (by=0..3) to (0, 0, 1)");
				}
			int bottomMovingMatched = 0;
			for (int by = 5; by < halfField.blocksY; ++by)
				for (int bx = 1; bx < halfField.blocksX; ++bx)
				{
					if (halfField.trusted(bx, by) &&
						std::fabs(halfField.vx(bx, by) - static_cast<float>(kMoveDx)) <= 0.5f &&
						std::fabs(halfField.vy(bx, by) - static_cast<float>(kMoveDy)) <= 0.5f)
						++bottomMovingMatched;
				}
			Assert::IsTrue(bottomMovingMatched >= 28,
				(L"negative control: STILL_ZERO IN_PLACE must preserve moving bottom-half (-6, -2) vectors (matched=" +
					std::to_wstring(bottomMovingMatched) + L")").c_str());

			// Reference without estStillZero on the exact same (a, halfMove) planes:
			// (a) moving bottom-half Field blocks (by=5..8) must match bit-for-bit (IN_PLACE left them untouched),
			// (b) identical top-half SubField blocks (sby=0..7, sbx=0..16) are stamped w=1 ONLY when estStillZero=true.
			Dejudder::Settings sNoStill = s;
			sNoStill.estStillZero = false;
			Dejudder::MotionWarp noStillWarp(fixture.Log(), gpu, sNoStill);
			Assert::IsTrue(noStillWarp.Estimate(a.planes, halfMove.planes), L"negative control estStillZero=false");
			pl_gpu_finish(gpu);
			const DejudderField noStillField = DownloadField(gpu, noStillWarp);
			const std::vector<float> noStillSub = downloadSubField(noStillWarp, sw, sh);
			for (int by = 5; by < halfField.blocksY; ++by)
				for (int bx = 0; bx < halfField.blocksX; ++bx)
				{
					const size_t base = (static_cast<size_t>(by) * halfField.blocksX + bx) * 4u;
					for (size_t ch = 0; ch < 4u; ++ch)
					{
						Assert::IsTrue(halfField.texels[base + ch] == noStillField.texels[base + ch],
							L"STILL_ZERO IN_PLACE must leave non-identical bottom-half blocks bit-identical to estStillZero=false");
					}
				}
			for (int sby = 0; sby < 8; ++sby)
				for (int sbx = 0; sbx < sw - 1; ++sbx)
				{
					const size_t i = (static_cast<size_t>(sby) * sw + sbx) * 4u;
					Assert::IsTrue(isSubStillStamp(halfSub[i], halfSub[i + 1u], halfSub[i + 2u], halfSub[i + 3u]),
						L"STILL_ZERO IN_PLACE must stamp identical top-half sub-blocks (sby=0..7, sbx=0..16) to (0,0,1,1)");
					if (sby < 6)
					{
						// Interior identical rows by=0..2 (sby=0..5) keep their 12x12 search margin strictly above y=64.
						Assert::IsTrue(noStillSub[i + 3u] < 0.5f,
							L"negative control: estStillZero=false must leave interior identical unsplit sub-blocks (sby=0..5) at w=0");
					}
				}

			// 3. S3-H5 #ifdef PICTURE guard under IN_PLACE: top 32 lines (by=0..1, sby=0..3) lie outside
			// SetPictureArea(0, 32, 130, 138) and must remain untrusted even though bit-identical.
			Dejudder::Settings sPic = s;
			sPic.pictureArea = true;
			Dejudder::MotionWarp picWarp(fixture.Log(), gpu, sPic);
			picWarp.SetPictureArea(0, 32, kSzW, kSzH);
			Assert::IsTrue(picWarp.Estimate(a.planes, halfMove.planes), L"IN_PLACE PICTURE guard estimate");
			pl_gpu_finish(gpu);
			const DejudderField picField = DownloadField(gpu, picWarp);
			const std::vector<float> picSub = downloadSubField(picWarp, sw, sh);
			for (int by = 0; by < 2; ++by)
				for (int bx = 0; bx < picField.blocksX; ++bx)
					Assert::IsFalse(picField.trusted(bx, by),
						L"S3-H5 PICTURE guard: STILL_ZERO IN_PLACE must not stamp out-of-picture identical blocks (by=0..1)");
			for (int by = 2; by < 4; ++by)
				for (int bx = 0; bx < picField.blocksX; ++bx)
				{
					const bool centerInPicture = (bx * 16 + 8) < kSzW;
					if (centerInPicture)
					{
						Assert::IsTrue(picField.trusted(bx, by) &&
							std::fabs(picField.vx(bx, by)) < 1e-4f && std::fabs(picField.vy(bx, by)) < 1e-4f,
							L"S3-H5 PICTURE guard: STILL_ZERO IN_PLACE must still stamp in-picture identical blocks (by=2..3)");
					}
					else
					{
						Assert::IsFalse(picField.trusted(bx, by),
							L"S3-H5 PICTURE guard: STILL_ZERO IN_PLACE must not stamp rightmost partial block whose center lies past picture.z");
					}
				}
			for (int sby = 0; sby < 4; ++sby)
				for (int sbx = 0; sbx < sw; ++sbx)
				{
					const size_t i = (static_cast<size_t>(sby) * sw + sbx) * 4u;
					Assert::IsFalse(isSubStillStamp(picSub[i], picSub[i + 1u], picSub[i + 2u], picSub[i + 3u]),
						L"S3-H5 PICTURE guard: STILL_ZERO IN_PLACE must not stamp out-of-picture sub-blocks (sby=0..3)");
				}
			for (int sby = 4; sby < 8; ++sby)
				for (int sbx = 0; sbx < sw - 1; ++sbx)
				{
					const size_t i = (static_cast<size_t>(sby) * sw + sbx) * 4u;
					if ((sbx * 8 + 4) < kSzW)
					{
						Assert::IsTrue(isSubStillStamp(picSub[i], picSub[i + 1u], picSub[i + 2u], picSub[i + 3u]),
							L"S3-H5 PICTURE guard: STILL_ZERO IN_PLACE must stamp in-picture identical sub-blocks (sby=4..7, center < kSzW)");
					}
				}

			AssertCleanLibplaceboLog(log, "StillZeroInPlacePreservesMovingHalfPictureAreaAndOobGuardOnNonMultipleOf8Grid");
		}

		// RA1-M4: mismatched-size or empty-forward external camera flow leaves LastCameraSeed() absent
		// and populates CameraSeedError() visibly; ReleaseCameraSeed() (via SetCameraSeedWanted(false))
		// clears CameraSeedError(). Negative control: valid matching-size camera flow populates LastCameraSeed()
		// with empty CameraSeedError().
		BEGIN_TEST_METHOD_ATTRIBUTE(MismatchedCameraFlowSetsCameraSeedErrorAndReleaseClearsIt)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MismatchedCameraFlowSetsCameraSeedErrorAndReleaseClearsIt)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			DejudderGpuPlanes a, b;
			Frames(gpu, a, b);

			auto makeFlow = [](int hw, int hh, bool emptyForward) {
				auto flow = std::make_shared<MotionAhead::Flow>();
				flow->halfW = hw;
				flow->halfH = hh;
				flow->gridW = (hw + 3) / 4;
				flow->gridH = (hh + 3) / 4;
				const size_t n = static_cast<size_t>(flow->gridW) * static_cast<size_t>(flow->gridH) * 2u;
				if (!emptyForward)
					flow->forward.assign(n, static_cast<int16_t>(32));
				flow->backward.assign(n, static_cast<int16_t>(-32));
				return flow;
			};

			Dejudder::Settings settings = DejudderTestSettings();
			settings.opticalFlow = true;
			settings.opticalFlowCandidate = true;
			settings.opticalFlowSeed = true;
			settings.estCandidates = true;
			settings.opticalFlowCostTrust = false;
			settings.opticalFlowFbCheck = false;
			Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);

			const auto shared = makeFlow(kW / 2, kH / 2, false);
			const auto validCam = makeFlow(kW / 2, kH / 2, false);
			Dejudder::MotionWarp::SeedState sharedSeed;
			Dejudder::MotionWarp::SeedState camSeed;

			// Negative control: valid matching-size camera flow populates LastCameraSeed() with empty CameraSeedError().
			warp.SetCameraSeedWanted(true);
			warp.SetExternalFlow(shared);
			warp.SetExternalCameraFlow(validCam);
			Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"negative control: valid camera flow estimate");
			Assert::IsTrue(warp.ExternalFlowUsed(), L"shared flow fed the matcher");
			Assert::IsTrue(warp.LastSeed(sharedSeed), L"shared seed populated");
			Assert::IsTrue(warp.LastCameraSeed(camSeed), L"negative control: matching camera flow populates LastCameraSeed");
			Assert::IsNotNull(camSeed.fwd);
			Assert::IsNotNull(camSeed.bwd);
			Assert::IsTrue(warp.CameraSeedError().empty(), L"negative control: matching camera flow leaves CameraSeedError empty");

			// Mismatched halfW/halfH camera flow alongside valid shared flow: LastCameraSeed absent, CameraSeedError non-empty.
			const auto wrongSizeCam = makeFlow(kW / 4, kH / 4, false);
			warp.SetCameraSeedWanted(true);
			warp.SetExternalFlow(shared);
			warp.SetExternalCameraFlow(wrongSizeCam);
			Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"mismatched-size camera flow keeps shared estimate succeeding");
			Assert::IsTrue(warp.LastSeed(sharedSeed), L"shared seed remains populated despite camera mismatch");
			Assert::IsFalse(warp.LastCameraSeed(camSeed), L"RA1-M4: mismatched-size camera flow leaves LastCameraSeed absent");
			Assert::IsFalse(warp.CameraSeedError().empty(), L"RA1-M4: mismatched-size camera flow sets CameraSeedError");
			Assert::IsTrue(warp.CameraSeedError().find("size") != std::string::npos,
				L"RA1-M4: CameraSeedError must mention size mismatch");

			// Empty-forward camera flow (matching dimensions, empty forward vector): LastCameraSeed absent, CameraSeedError set.
			const auto emptyForwardCam = makeFlow(kW / 2, kH / 2, true);
			warp.SetCameraSeedWanted(true);
			warp.SetExternalFlow(shared);
			warp.SetExternalCameraFlow(emptyForwardCam);
			Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"empty-forward camera flow keeps shared estimate succeeding");
			Assert::IsFalse(warp.LastCameraSeed(camSeed), L"RA1-M4: empty-forward camera flow leaves LastCameraSeed absent");
			Assert::IsFalse(warp.CameraSeedError().empty(), L"RA1-M4: empty-forward camera flow sets CameraSeedError");
			Assert::IsTrue(warp.CameraSeedError().find("size") != std::string::npos,
				L"RA1-M4: empty-forward CameraSeedError must mention size mismatch");

			// ReleaseCameraSeed() via SetCameraSeedWanted(false) + Estimate clears CameraSeedError().
			warp.SetCameraSeedWanted(false);
			warp.SetExternalFlow(shared);
			Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"estimate with camSeedWanted=false invokes ReleaseCameraSeed");
			Assert::IsFalse(warp.LastCameraSeed(camSeed), L"camera seed remains absent after release");
			Assert::IsTrue(warp.CameraSeedError().empty(), L"RA1-M4: ReleaseCameraSeed must clear CameraSeedError");
			AssertCleanLibplaceboLog(log, "MismatchedCameraFlowSetsCameraSeedErrorAndReleaseClearsIt");
		}

		// #1131 #3 (P-NVOF-SPLIT): when lowRes is active (HalvesForSearch() == true), the inner matcher allocates
		// the camera seed textures and declares kUserNvofCamera VRAM. Transitioning HalvesForSearch() to false
		// (e.g. tall -> non-tall source while settings.lowRes stays true so inner persists) with camSeedWanted = false
		// (or with camSeedWanted = true and no camera flow on the outer pair) must release inner's camera-seed
		// textures, withdraw kUserNvofCamera VRAM back to baseline (0 B added), and clear CameraSeedError().
		BEGIN_TEST_METHOD_ATTRIBUTE(LowResOffTransitionReleasesInnerCameraSeedVramAndClearsStaleError)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LowResOffTransitionReleasesInnerCameraSeedVramAndClearsStaleError)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();

			auto makeFlow = [](int hw, int hh) {
				auto flow = std::make_shared<MotionAhead::Flow>();
				flow->halfW = hw;
				flow->halfH = hh;
				flow->gridW = (hw + 3) / 4;
				flow->gridH = (hh + 3) / 4;
				const size_t n = static_cast<size_t>(flow->gridW) * static_cast<size_t>(flow->gridH) * 2u;
				flow->forward.assign(n, static_cast<int16_t>(32));
				flow->backward.assign(n, static_cast<int16_t>(-32));
				return flow;
			};
			auto nvofCameraVramBytes = []() -> uint64_t {
				const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
				for (const auto& kv : snap.heldById)
					if (kv.first == VpSkeleton::kUserNvofCamera)
						return kv.second;
				return 0u;
			};

			// Tall (128x1536): 1536^2 >= 2 * 1080^2 -> HalvesForSearch() == true; inner halfW = 32, halfH = 384.
			// Short (128x256): 256^2 < 2 * 1080^2 -> HalvesForSearch() == false while settings.lowRes stays true.
			constexpr int kPairW = 128;
			constexpr int kTallH = 1536;
			constexpr int kShortH = 256;
			auto lumaA = [](int x, int y) {
				return DejudderTexture(x, y);
			};
			auto chromaA = [](int x, int y, int c) {
				return DejudderTexture(x * 2, y, 7 + c);
			};
			auto lumaB = [](int x, int y) {
				return DejudderTexture(x - 12, y - 6);
			};
			auto chromaB = [](int x, int y, int c) {
				return DejudderTexture((x - 6) * 2, y - 6, 7 + c);
			};
			const DejudderFrame tallFa = MakeDejudderFrame(kPairW, kTallH, lumaA, chromaA);
			const DejudderFrame tallFb = MakeDejudderFrame(kPairW, kTallH, lumaB, chromaB);
			const DejudderFrame shortFa = MakeDejudderFrame(kPairW, kShortH, lumaA, chromaA);
			const DejudderFrame shortFb = MakeDejudderFrame(kPairW, kShortH, lumaB, chromaB);
			DejudderGpuPlanes tallA;
			DejudderGpuPlanes tallB;
			DejudderGpuPlanes shortA;
			DejudderGpuPlanes shortB;
			UploadDejudderFrame(gpu, tallFa, tallA);
			UploadDejudderFrame(gpu, tallFb, tallB);
			UploadDejudderFrame(gpu, shortFa, shortA);
			UploadDejudderFrame(gpu, shortFb, shortB);

			const auto innerShared = makeFlow(kPairW / 4, kTallH / 4);
			const auto innerValidCam = makeFlow(kPairW / 4, kTallH / 4);
			const auto innerWrongCam = makeFlow(kPairW / 8, kTallH / 8);
			const auto shortShared = makeFlow(kPairW / 2, kShortH / 2);

			Dejudder::Settings settings = DejudderTestSettings();
			settings.lowRes = true;
			settings.opticalFlow = true;
			settings.opticalFlowCandidate = true;
			settings.opticalFlowSeed = true;
			settings.estCandidates = true;
			settings.opticalFlowCostTrust = false;
			settings.opticalFlowFbCheck = false;

			const uint64_t baselineVram = nvofCameraVramBytes();
			{
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				Dejudder::MotionWarp::SeedState camSeed;

				// Negative control 1: with lowRes active (HalvesForSearch == true), inner allocates camera seed
				// textures and declares kUserNvofCamera VRAM > baseline.
				warp.SetCameraSeedWanted(true);
				warp.SetExternalFlow(innerShared);
				warp.SetExternalCameraFlow(innerValidCam);
				Assert::IsTrue(warp.Estimate(tallA.planes, tallB.planes),
					L"negative control: tall lowRes estimate with camera seed");
				Assert::AreEqual(1, warp.SearchHalvings(),
					L"negative control: tall input must halve for search (lowRes inner active)");
				Assert::IsTrue(warp.LastCameraSeed(camSeed),
					L"negative control: inner must populate LastCameraSeed");
				Assert::AreEqual(1, camSeed.halvings, L"negative control: camera seed owned by inner");
				Assert::IsTrue(warp.CameraSeedError().empty(), L"negative control: valid camera seed has no error");
				const uint64_t allocatedVram = nvofCameraVramBytes();
				Assert::IsTrue(allocatedVram > baselineVram,
					L"negative control: inner camera seed must declare kUserNvofCamera VRAM > baseline");

				// Negative control 2: plant a real CameraSeedError on inner via mismatched camera flow.
				warp.SetCameraSeedWanted(true);
				warp.SetExternalFlow(innerShared);
				warp.SetExternalCameraFlow(innerWrongCam);
				Assert::IsTrue(warp.Estimate(tallA.planes, tallB.planes),
					L"negative control: tall lowRes estimate with mismatched camera flow");
				Assert::IsFalse(warp.LastCameraSeed(camSeed),
					L"negative control: mismatched camera flow leaves LastCameraSeed absent");
				Assert::IsFalse(warp.CameraSeedError().empty(),
					L"negative control: mismatched camera flow sets inner CameraSeedError");
				Assert::IsTrue(nvofCameraVramBytes() > baselineVram,
					L"negative control: inner still holds kUserNvofCamera VRAM before transition");

				// Transition HalvesForSearch() -> false (short frame; settings.lowRes stays true so inner persists)
				// and camSeedWanted -> false: inner's camera-seed textures, VRAM, and stale error must all clear.
				warp.SetCameraSeedWanted(false);
				warp.SetExternalFlow(shortShared);
				warp.SetExternalCameraFlow(std::shared_ptr<const MotionAhead::Flow>());
				Assert::IsTrue(warp.Estimate(shortA.planes, shortB.planes),
					L"#1131 #3: transition to non-lowRes with camSeedWanted=false");
				Assert::AreEqual(0, warp.SearchHalvings(),
					L"#1131 #3: short input disables HalvesForSearch()");
				Assert::IsFalse(warp.LastCameraSeed(camSeed),
					L"#1131 #3: camera seed must be absent after transition");
				Assert::AreEqual(baselineVram, nvofCameraVramBytes(),
					L"#1131 #3: kUserNvofCamera VRAM must withdraw to baseline (0 B added)");
				Assert::IsTrue(warp.CameraSeedError().empty(),
					L"#1131 #3: stale inner CameraSeedError must clear after transition");

				// Also verify HalvesForSearch() -> false while camSeedWanted stays true (else-branch release):
				// re-allocate on inner first, then switch to short frame without camera flow.
				warp.SetCameraSeedWanted(true);
				warp.SetExternalFlow(innerShared);
				warp.SetExternalCameraFlow(innerValidCam);
				Assert::IsTrue(warp.Estimate(tallA.planes, tallB.planes),
					L"re-allocate inner camera seed for else-branch release check");
				Assert::IsTrue(nvofCameraVramBytes() > baselineVram,
					L"precondition: inner re-declared kUserNvofCamera VRAM");

				warp.SetCameraSeedWanted(true);
				warp.SetExternalFlow(shortShared);
				warp.SetExternalCameraFlow(std::shared_ptr<const MotionAhead::Flow>());
				Assert::IsTrue(warp.Estimate(shortA.planes, shortB.planes),
					L"#1131 #3: transition to non-lowRes while camSeedWanted=true");
				Assert::AreEqual(0, warp.SearchHalvings(), L"short input disables HalvesForSearch()");
				Assert::AreEqual(baselineVram, nvofCameraVramBytes(),
					L"#1131 #3: else-branch must release inner kUserNvofCamera VRAM when lowRes turns off");
				Assert::IsTrue(warp.CameraSeedError().empty(),
					L"#1131 #3: CameraSeedError must remain empty after else-branch release");
			}
			Assert::AreEqual(baselineVram, nvofCameraVramBytes(),
				L"destructor must leave kUserNvofCamera VRAM at baseline");
			AssertCleanLibplaceboLog(log, "LowResOffTransitionReleasesInnerCameraSeedVramAndClearsStaleError");
		}

		// #1131 #3 (P-NVOF-SPLIT): a camera-seed error on pair N must clear to "" on pair N+1 when pair N+1
		// has null externalCameraFlow, is unseeded (!seeded), or skips the matcher on a cut/flash, even while
		// camSeedWanted remains true. Verified on both full-res (tall=0) and lowRes inner (tall=1) paths.
		BEGIN_TEST_METHOD_ATTRIBUTE(StaleCameraSeedErrorClearsOnNextPairWithoutCameraFlowOrUnseeded)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StaleCameraSeedErrorClearsOnNextPairWithoutCameraFlowOrUnseeded)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();

			auto makeFlow = [](int hw, int hh) {
				auto flow = std::make_shared<MotionAhead::Flow>();
				flow->halfW = hw;
				flow->halfH = hh;
				flow->gridW = (hw + 3) / 4;
				flow->gridH = (hh + 3) / 4;
				const size_t n = static_cast<size_t>(flow->gridW) * static_cast<size_t>(flow->gridH) * 2u;
				flow->forward.assign(n, static_cast<int16_t>(32));
				flow->backward.assign(n, static_cast<int16_t>(-32));
				return flow;
			};

			for (int tall = 0; tall < 2; ++tall)
			{
				const int w = tall ? 128 : kW;
				const int h = tall ? 1536 : kH;
				const int searchHalfW = tall ? (w / 4) : (w / 2);
				const int searchHalfH = tall ? (h / 4) : (h / 2);
				auto lumaA = [](int x, int y) {
					return DejudderTexture(x, y);
				};
				auto chromaA = [](int x, int y, int c) {
					return DejudderTexture(x * 2, y, 7 + c);
				};
				auto lumaB = [](int x, int y) {
					return DejudderTexture(x - 12, y - 6);
				};
				auto chromaB = [](int x, int y, int c) {
					return DejudderTexture((x - 6) * 2, y - 6, 7 + c);
				};
				const DejudderFrame fa = MakeDejudderFrame(w, h, lumaA, chromaA);
				const DejudderFrame fb = MakeDejudderFrame(w, h, lumaB, chromaB);
				DejudderGpuPlanes a;
				DejudderGpuPlanes b;
				UploadDejudderFrame(gpu, fa, a);
				UploadDejudderFrame(gpu, fb, b);

				const auto shared = makeFlow(searchHalfW, searchHalfH);
				const auto wrongCam = makeFlow(searchHalfW / 2, searchHalfH / 2);

				Dejudder::Settings settings = DejudderTestSettings();
				settings.lowRes = (tall != 0);
				settings.opticalFlow = true;
				settings.opticalFlowCandidate = true;
				settings.opticalFlowSeed = true;
				settings.estCandidates = true;
				settings.opticalFlowCostTrust = false;
				settings.opticalFlowFbCheck = false;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				Dejudder::MotionWarp::SeedState sharedSeed;
				Dejudder::MotionWarp::SeedState camSeed;

				auto triggerPairNError = [&](const wchar_t* phase) {
					warp.SetCameraGuidance(std::shared_ptr<const CameraModel::GuidanceFrame>());
					warp.SetCameraSeedWanted(true);
					warp.SetExternalFlow(shared);
					warp.SetExternalCameraFlow(wrongCam);
					Assert::IsTrue(warp.Estimate(a.planes, b.planes), phase);
					Assert::AreEqual(tall ? 1 : 0, warp.SearchHalvings(), phase);
					Assert::IsTrue(warp.LastSeed(sharedSeed), phase);
					Assert::IsFalse(warp.LastCameraSeed(camSeed), phase);
					Assert::IsFalse(warp.CameraSeedError().empty(), phase);
					Assert::IsTrue(warp.CameraSeedError().find("size") != std::string::npos, phase);
				};

				// Case A: pair N triggers error (negative control), pair N+1 has null externalCameraFlow (seeded=true).
				triggerPairNError(L"negative control A: pair N mismatched camera flow sets CameraSeedError");
				warp.SetCameraSeedWanted(true);
				warp.SetExternalFlow(shared);
				warp.SetExternalCameraFlow(std::shared_ptr<const MotionAhead::Flow>());
				Assert::IsTrue(warp.Estimate(a.planes, b.planes),
					L"#1131 #3 case A: pair N+1 with null externalCameraFlow");
				Assert::IsTrue(warp.LastSeed(sharedSeed), L"case A: shared seed still active on pair N+1");
				Assert::IsFalse(warp.LastCameraSeed(camSeed), L"case A: null camera flow leaves LastCameraSeed absent");
				Assert::IsTrue(warp.CameraSeedError().empty(),
					L"#1131 #3 case A: CameraSeedError must clear to empty on pair N+1 with null externalCameraFlow");

				// Case B: pair N triggers error (negative control), pair N+1 is unseeded (null externalFlow -> !seeded).
				triggerPairNError(L"negative control B: pair N mismatched camera flow sets CameraSeedError");
				warp.SetCameraSeedWanted(true);
				warp.SetExternalFlow(std::shared_ptr<const MotionAhead::Flow>());
				warp.SetExternalCameraFlow(std::shared_ptr<const MotionAhead::Flow>());
				Assert::IsTrue(warp.Estimate(a.planes, b.planes),
					L"#1131 #3 case B: pair N+1 unseeded (!seeded)");
				Assert::IsFalse(warp.LastSeed(sharedSeed), L"case B: pair N+1 is unseeded");
				Assert::IsFalse(warp.LastCameraSeed(camSeed), L"case B: LastCameraSeed absent when unseeded");
				Assert::IsTrue(warp.CameraSeedError().empty(),
					L"#1131 #3 case B: CameraSeedError must clear to empty on unseeded pair N+1");

				// Case C: pair N triggers error (negative control), pair N+1 skips matcher on cut/flash guidance.
				triggerPairNError(L"negative control C: pair N mismatched camera flow sets CameraSeedError");
				auto cutGuidance = std::make_shared<CameraModel::GuidanceFrame>();
				cutGuidance->active = true;
				cutGuidance->skipMatcher = true;
				warp.SetCameraGuidance(cutGuidance);
				warp.SetCameraSeedWanted(true);
				warp.SetExternalFlow(shared);
				warp.SetExternalCameraFlow(std::shared_ptr<const MotionAhead::Flow>());
				Assert::IsTrue(warp.Estimate(a.planes, b.planes),
					L"#1131 #3 case C: pair N+1 cut-skip guidance");
				Assert::IsTrue(warp.CameraGuidanceUsed().matcherSkipped, L"case C: matcherSkipped reported");
				Assert::IsFalse(warp.LastCameraSeed(camSeed), L"case C: LastCameraSeed absent on cut-skip");
				Assert::IsTrue(warp.CameraSeedError().empty(),
					L"#1131 #3 case C: CameraSeedError must clear to empty on cut-skip pair N+1");
			}
			AssertCleanLibplaceboLog(log, "StaleCameraSeedErrorClearsOnNextPairWithoutCameraFlowOrUnseeded");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(PassConsolidationEliminatesSearchCopyAndFusesSubStillZero)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PassConsolidationEliminatesSearchCopyAndFusesSubStillZero)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo D3D11 GPU device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			const int width = 160, height = 128;
			const int dx = 8;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			// Left half is identical across A/B/C (still sub-blocks), right half shifts by +dx each frame (moving).
			auto lumaAt = [width, dx](int step, int x, int y) -> double {
				const bool rightHalf = x >= width / 2;
				const int sx = rightHalf ? (x - step * dx) : x;
				return DejudderTexture(sx, y);
			};
			const DejudderFrame fa = MakeDejudderFrame(width, height, [&](int x, int y) { return lumaAt(0, x, y); }, chroma);
			const DejudderFrame fb = MakeDejudderFrame(width, height, [&](int x, int y) { return lumaAt(1, x, y); }, chroma);
			const DejudderFrame fc = MakeDejudderFrame(width, height, [&](int x, int y) { return lumaAt(2, x, y); }, chroma);
			DejudderGpuPlanes pa, pb, pc;
			UploadDejudderFrame(gpu, fa, pa);
			UploadDejudderFrame(gpu, fb, pb);
			UploadDejudderFrame(gpu, fc, pc);
			pa.planes.sequence = 1;
			pb.planes.sequence = 2;
			pc.planes.sequence = 3;

			Dejudder::Settings s;
			s.hostReadable = true;
			s.opticalFlow = false;   // exercises non-NVOF software backup pathway
			s.estCandidates = true;
			s.estGate = true;
			s.estSplit = true;
			s.estStillZero = true;
			s.pixelTrust = true;
			s.pixelTrustedVectors = true;
			s.pixelOwnTexture = 0.01f;
			s.objectStrength = 0.5f;   // exercises camera texture creation + SnapshotForWarp CopyPair

			Dejudder::MotionWarp warp(fixture.Log(), gpu, s);
			warp.SetPassTiming(true, true);
			Assert::IsTrue(warp.Estimate(pa.planes, pb.planes), L"frame 1->2 Estimate");
			pl_gpu_finish(gpu);
			Assert::AreEqual(size_t(0), warp.PassMs().count("VideoProcessor de-judder: keep the searches (11a)"),
				L"Estimate must rotate previousSearch via pointer swap instead of CopyPair GPU dispatch");
			Assert::AreEqual(size_t(1), warp.PassMs().count("VideoProcessor de-judder: sub-block trust (11a E2)"),
				L"fused sub-block trust + still-zero must dispatch");

			// Frame 2->3 exercises swapped previousSearch temporal candidates + fused sub-block still-zero.
			Assert::IsTrue(warp.Estimate(pb.planes, pc.planes), L"frame 2->3 Estimate with swapped previousSearch");
			pl_gpu_finish(gpu);
			Assert::AreEqual(size_t(0), warp.PassMs().count("VideoProcessor de-judder: keep the searches (11a)"),
				L"frame 2->3 Estimate must also avoid CopyPair GPU dispatch");

			auto downloadVec4f = [gpu](pl_tex tex, int& outW, int& outH) -> std::vector<float> {
				Assert::IsNotNull(tex);
				outW = tex->params.w;
				outH = tex->params.h;
				std::vector<uint16_t> half(static_cast<size_t>(outW) * outH * 4);
				pl_tex_transfer_params dl{};
				dl.tex = tex;
				dl.ptr = half.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"sub-field texture must be host-readable");
				std::vector<float> out(half.size());
				for (size_t i = 0; i < half.size(); ++i)
				{
					const uint16_t h = half[i];
					const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
					const uint32_t exp = (h >> 10) & 0x1Fu;
					const uint32_t mant = h & 0x03FFu;
					uint32_t bits = sign;
					if (exp == 0)
					{
						if (mant != 0)
						{
							uint32_t m = mant;
							int e = -14;
							while ((m & 0x0400u) == 0) { m <<= 1; --e; }
							bits |= (static_cast<uint32_t>(e + 127) << 23) | ((m & 0x03FFu) << 13);
						}
					}
					else if (exp == 31)
						bits |= 0x7F800000u | (mant << 13);
					else
						bits |= ((exp + 112u) << 23) | (mant << 13);
					std::memcpy(&out[i], &bits, sizeof(float));
				}
				return out;
			};

			// Verify fused sub-block still-zero produced exact (0, 0, 1, 1) on interior still left-half sub-blocks
			// and non-zero moving vectors on interior moving right-half sub-blocks.
			const pl_tex sub = warp.SubField();
			Assert::IsNotNull(sub, L"subField must exist when estSplit=true");
			int subW = 0, subH = 0;
			const std::vector<float> subTexels = downloadVec4f(sub, subW, subH);
			Assert::AreEqual(warp.BlocksX() * 2, subW);
			Assert::AreEqual(warp.BlocksY() * 2, subH);
			int stillChecked = 0, movingChecked = 0;
			for (int sy = 2; sy < subH - 2; ++sy)
			{
				for (int sx = 2; sx < subW / 2 - 2; ++sx)
				{
					const size_t idx = (static_cast<size_t>(sy) * subW + sx) * 4;
					Assert::AreEqual(0.0f, subTexels[idx + 0], 1e-6f, L"still sub-block vx must be exact 0");
					Assert::AreEqual(0.0f, subTexels[idx + 1], 1e-6f, L"still sub-block vy must be exact 0");
					Assert::AreEqual(1.0f, subTexels[idx + 2], 1e-6f, L"still sub-block trust must be 1");
					Assert::AreEqual(1.0f, subTexels[idx + 3], 1e-6f, L"still sub-block split flag must be 1");
					++stillChecked;
				}
				for (int sx = subW / 2 + 2; sx < subW - 2; ++sx)
				{
					const size_t idx = (static_cast<size_t>(sy) * subW + sx) * 4;
					if (subTexels[idx + 2] > 0.5f && subTexels[idx + 0] > 4.0f)
						++movingChecked;
				}
			}
			Assert::IsTrue(stillChecked > 0, L"precondition: checked interior still sub-blocks");
			Assert::IsTrue(movingChecked > 0, L"moving right-half sub-blocks must retain positive +dx motion");

			// SnapshotForWarp must succeed using paired CopyPair dispatches and produce exact field + subField snapshots.
			const DejudderField liveField = DownloadField(gpu, warp, warp.Field());
			Assert::IsTrue(warp.SnapshotForWarp(), L"SnapshotForWarp must succeed with CopyPair consolidation");
			pl_gpu_finish(gpu);
			Assert::IsNotNull(warp.SnapField(), L"SnapField must be populated");
			Assert::IsNotNull(warp.SnapSubField(), L"SnapSubField must be populated");
			const DejudderField snapField = DownloadField(gpu, warp, warp.SnapField());
			int snapSubW = 0, snapSubH = 0;
			const std::vector<float> snapSubTexels = downloadVec4f(warp.SnapSubField(), snapSubW, snapSubH);
			Assert::AreEqual(liveField.texels.size(), snapField.texels.size());
			Assert::AreEqual(subW, snapSubW);
			Assert::AreEqual(subH, snapSubH);
			Assert::AreEqual(subTexels.size(), snapSubTexels.size());
			for (size_t i = 0; i < liveField.texels.size(); ++i)
				Assert::AreEqual(liveField.texels[i], snapField.texels[i], 0.0f, L"SnapField must be bit-identical");
			for (size_t i = 0; i < subTexels.size(); ++i)
				Assert::AreEqual(subTexels[i], snapSubTexels[i], 0.0f, L"SnapSubField must be bit-identical");
			AssertCleanLibplaceboLog(log, "PassConsolidationEliminatesSearchCopyAndFusesSubStillZero");
		}
	};

	TEST_CLASS(MatcherConsolidationShedAndCropWarpTests)
	{
		static std::vector<uint8_t> DownloadRawTex(pl_gpu gpu, pl_tex tex)
		{
			Assert::IsNotNull(tex, L"expected non-null texture for raw download");
			Assert::IsNotNull(tex->params.format);
			const size_t bytes = static_cast<size_t>(tex->params.w) *
				static_cast<size_t>(tex->params.h) *
				static_cast<size_t>(tex->params.format->texel_size);
			std::vector<uint8_t> buf(bytes, 0u);
			pl_tex_transfer_params dl{};
			dl.tex = tex;
			dl.ptr = buf.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl), L"raw texture download failed");
			return buf;
		}

		struct GovernorPlanScope
		{
			int ownerTag = 0;
			void PublishShed(uint16_t userId)
			{
				auto plan = std::make_shared<VpSkeleton::GovernorPlan>();
				VpSkeleton::UserGrant g{};
				g.id = userId;
				g.bytes = 0;
				g.reduced = true;
				g.shed = true;
				plan->grants.push_back(g);
				VpSkeleton::VramUsers::Instance().SetGovernorPlan(&ownerTag, plan);
			}
			void Clear()
			{
				VpSkeleton::VramUsers::Instance().ClearGovernorPlan(&ownerTag);
			}
			~GovernorPlanScope() { Clear(); }
		};

	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(SnapshotForWarpCopiesAllSixOutputsBitIdenticallyAndSecondSweepFlushesPendingSwap)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SnapshotForWarpCopiesAllSixOutputsBitIdenticallyAndSecondSweepFlushesPendingSwap)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			constexpr int kW = 256, kH = 128;

			const DejudderFrame f0 = MakeDejudderFrame(kW, kH,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame f1 = MakeDejudderFrame(kW, kH,
				[](int x, int y) { return DejudderTexture(x - 8, y - 4); },
				[](int x, int y, int c) { return DejudderTexture((x - 4) * 2, y - 4, 7 + c); });
			const DejudderFrame f2 = MakeDejudderFrame(kW, kH,
				[](int x, int y) { return DejudderTexture(x - 16, y - 8); },
				[](int x, int y, int c) { return DejudderTexture((x - 8) * 2, y - 8, 7 + c); });
			DejudderGpuPlanes p0, p1, p2;
			UploadDejudderFrame(gpu, f0, p0);
			UploadDejudderFrame(gpu, f1, p1);
			UploadDejudderFrame(gpu, f2, p2);
			p0.planes.sequence = 100;
			p1.planes.sequence = 101;
			p2.planes.sequence = 102;

			Dejudder::Settings settings = DejudderTestSettings();
			settings.historyFixes = true;
			settings.hostReadable = true;
			settings.estCandidates = true;
			settings.estSplit = true;
			settings.globalPrior = true;
			settings.objectStrength = 0.5f;         // enables Camera() + SnapCamera()
			settings.pixelTrust = true;             // enables PixelMask() + SnapPixelMask()
			settings.pixelTrustedVectors = true;
			settings.pixelOwnTexture = 0.5f;        // enables VectorOk() + SnapVectorOk()

			Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
			warp.SetPassTiming(true, true);
			Assert::IsTrue(warp.Estimate(p0.planes, p1.planes));
			Assert::IsTrue(warp.Estimate(p1.planes, p2.planes));
			Assert::AreEqual<uint64_t>(1ull, warp.ReusedPlanesForTest(),
				L"consecutive (100->101) then (101->102) must reuse B's pyramid as next A");

			// SnapshotForWarp must copy all 6 textures bit-identically via CopyPair + Copy.
			Assert::IsTrue(warp.SnapshotForWarp());
			pl_gpu_finish(gpu);
			Assert::IsTrue(DownloadRawTex(gpu, warp.Field()) == DownloadRawTex(gpu, warp.SnapField()));
			Assert::IsTrue(DownloadRawTex(gpu, warp.VectorOk()) == DownloadRawTex(gpu, warp.SnapVectorOk()));
			Assert::IsTrue(DownloadRawTex(gpu, warp.FrameTrust()) == DownloadRawTex(gpu, warp.SnapFrameTrust()));
			Assert::IsTrue(DownloadRawTex(gpu, warp.Camera()) == DownloadRawTex(gpu, warp.SnapCamera()));
			Assert::IsTrue(DownloadRawTex(gpu, warp.SubField()) == DownloadRawTex(gpu, warp.SnapSubField()));
			Assert::IsTrue(DownloadRawTex(gpu, warp.PixelMask()) == DownloadRawTex(gpu, warp.SnapPixelMask()));
			Assert::IsFalse(warp.PassMs().empty(), L"drained pass timing must populate PassMs()");

			// SecondSweep after Estimate must flush previousPendingSwap first so repeated SecondSweep calls
			// use the newly swapped previousSearch[0] consistently (bit-identical across call 1 and call 2).
			pl_tex_params sweepParams = warp.Forward()->params;
			sweepParams.host_writable = true;
			struct TexGuard { pl_gpu g; pl_tex t; ~TexGuard() { pl_tex_destroy(g, &t); } } firstSweepGuard{ gpu, pl_tex_create(gpu, &sweepParams) };
			pl_tex firstSweep = firstSweepGuard.t;
			Assert::IsNotNull(firstSweep);
			const std::vector<uint8_t> seedSweep = DownloadRawTex(gpu, warp.Forward());
			pl_tex_transfer_params up{};
			up.tex = firstSweep;
			up.ptr = const_cast<uint8_t*>(seedSweep.data());
			Assert::IsTrue(pl_tex_upload(gpu, &up));

			Assert::IsTrue(warp.SecondSweep(firstSweep));
			pl_gpu_finish(gpu);
			const std::vector<uint8_t> sweep1 = DownloadRawTex(gpu, warp.Forward());
			Assert::IsTrue(warp.SecondSweep(firstSweep));
			pl_gpu_finish(gpu);
			const std::vector<uint8_t> sweep2 = DownloadRawTex(gpu, warp.Forward());
			Assert::IsTrue(sweep1 == sweep2,
				L"SecondSweep must flush previousPendingSwap before Refine so call 1 and call 2 read identical previousSearch[0]");

			// Failed Estimate after a valid pair must roll back keptSequence and temporal history (never poison next pair).
			const uint64_t restartsBefore = warp.HistoryRestartsForTest();
			const uint64_t reusedBefore = warp.ReusedPlanesForTest();
			Dejudder::Planes badB = p0.planes;
			badB.luma = nullptr;
			badB.sequence = 103;
			Assert::IsFalse(warp.Estimate(p2.planes, badB));
			Assert::AreEqual(restartsBefore + 1ull, warp.HistoryRestartsForTest(),
				L"failed Estimate with live temporal history must record a history restart");

			// Subsequent Estimate starting at sequence 103 must NOT falsely reuse planes from failed badB.
			Dejudder::Planes freshA = p0.planes;
			freshA.sequence = 103;
			Dejudder::Planes freshB = p1.planes;
			freshB.sequence = 104;
			Assert::IsTrue(warp.Estimate(freshA, freshB));
			Assert::AreEqual(reusedBefore, warp.ReusedPlanesForTest(),
				L"failed Estimate must not latch keptSequence = 103");
			AssertCleanLibplaceboLog(log, "SnapshotForWarpCopiesAllSixOutputsBitIdenticallyAndSecondSweepFlushesPendingSwap");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CameraSeedHonoursGovernorShedEvenWhenFlowStopsAndPreservesDemandWithoutThrash)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraSeedHonoursGovernorShedEvenWhenFlowStopsAndPreservesDemandWithoutThrash)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			constexpr int kW = 256, kH = 128;

			const DejudderFrame fa = MakeDejudderFrame(kW, kH,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame fb = MakeDejudderFrame(kW, kH,
				[](int x, int y) { return DejudderTexture(x - 8, y - 4); },
				[](int x, int y, int c) { return DejudderTexture((x - 4) * 2, y - 4, 7 + c); });
			DejudderGpuPlanes a, b;
			UploadDejudderFrame(gpu, fa, a);
			UploadDejudderFrame(gpu, fb, b);

			auto makeFlow = [](int hw, int hh) {
				auto flow = std::make_shared<MotionAhead::Flow>();
				flow->halfW = hw;
				flow->halfH = hh;
				flow->gridW = (hw + 3) / 4;
				flow->gridH = (hh + 3) / 4;
				const size_t n = static_cast<size_t>(flow->gridW) * static_cast<size_t>(flow->gridH) * 2u;
				flow->forward.assign(n, static_cast<int16_t>(32));
				flow->backward.assign(n, static_cast<int16_t>(-32));
				return flow;
			};
			auto nvofCameraHeld = []() -> uint64_t {
				const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
				for (const auto& kv : snap.heldById)
					if (kv.first == VpSkeleton::kUserNvofCamera)
						return kv.second;
				return 0u;
			};
			auto nvofCameraDemandLevel0 = []() -> uint64_t {
				const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
				uint64_t sum = 0u;
				for (const auto& u : snap.users)
					if (u.id == VpSkeleton::kUserNvofCamera && !u.levels.empty())
						sum += u.levels[0];
				return sum;
			};

			const auto sharedFlow = makeFlow(kW / 2, kH / 2);
			const auto camFlow = makeFlow(kW / 2, kH / 2);

			Dejudder::Settings settings = DejudderTestSettings();
			settings.opticalFlow = true;
			settings.opticalFlowCandidate = true;
			settings.opticalFlowSeed = true;
			settings.estCandidates = true;
			settings.opticalFlowCostTrust = false;
			settings.opticalFlowFbCheck = false;

			const uint64_t baseHeld = nvofCameraHeld();
			const uint64_t baseDemand = nvofCameraDemandLevel0();
			GovernorPlanScope govScope;
			{
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				Dejudder::MotionWarp::SeedState camSeed;

				// 1. Precondition: allocate camera-seed textures; both held bytes and level-0 demand increase.
				warp.SetCameraSeedWanted(true);
				warp.SetExternalFlow(sharedFlow);
				warp.SetExternalCameraFlow(camFlow);
				Assert::IsTrue(warp.Estimate(a.planes, b.planes));
				Assert::IsTrue(warp.LastCameraSeed(camSeed));
				const uint64_t liveHeld = nvofCameraHeld();
				const uint64_t liveDemand = nvofCameraDemandLevel0();
				Assert::IsTrue(liveHeld > baseHeld, L"allocated camera seed must report held VRAM");
				Assert::IsTrue(liveDemand > baseDemand, L"allocated camera seed must declare level-0 demand");

				// 2. Seam 4 P0 regression: governor sheds kUserNvofCamera AND MotionAheadProducer has already stopped
				//    sending camera flow (externalCameraFlow == nullptr) while camSeedWanted remains true.
				//    MotionWarp MUST still release its own camera-seed textures (held -> baseline) while keeping
				//    level-0 demand declared so PlanVram does not oscillate in a shed/unshed thrash loop.
				govScope.PublishShed(VpSkeleton::kUserNvofCamera);
				warp.SetCameraSeedWanted(true);
				warp.SetExternalFlow(sharedFlow);
				warp.SetExternalCameraFlow(std::shared_ptr<const MotionAhead::Flow>());
				Assert::IsTrue(warp.Estimate(a.planes, b.planes));
				Assert::IsFalse(warp.LastCameraSeed(camSeed));
				Assert::AreEqual(baseHeld, nvofCameraHeld(),
					L"Seam 4 P0: shed kUserNvofCamera must release camSearch/camFlowTex even when externalCameraFlow is null");
				Assert::AreEqual(liveDemand, nvofCameraDemandLevel0(),
					L"Seam 4 P0: shed kUserNvofCamera must keep level-0 demand visible via DeclareSheddableHeld(..., 0)");

				// 3. Even if non-null camFlow is handed while shed, textures stay released and demand stays declared.
				warp.SetExternalFlow(sharedFlow);
				warp.SetExternalCameraFlow(camFlow);
				Assert::IsTrue(warp.Estimate(a.planes, b.planes));
				Assert::IsFalse(warp.LastCameraSeed(camSeed));
				Assert::AreEqual(baseHeld, nvofCameraHeld());
				Assert::AreEqual(liveDemand, nvofCameraDemandLevel0());

				// 4. Clearing the governor shed grant restores camera-seed textures cleanly on the next pair.
				govScope.Clear();
				warp.SetExternalFlow(sharedFlow);
				warp.SetExternalCameraFlow(camFlow);
				Assert::IsTrue(warp.Estimate(a.planes, b.planes));
				Assert::IsTrue(warp.LastCameraSeed(camSeed), L"clearing shed grant must restore camera seed");
				Assert::AreEqual(liveHeld, nvofCameraHeld());
			}
			Assert::AreEqual(baseHeld, nvofCameraHeld());
			Assert::AreEqual(baseDemand, nvofCameraDemandLevel0(), L"destructor withdraws kUserNvofCamera demand");
			AssertCleanLibplaceboLog(log, "CameraSeedHonoursGovernorShedEvenWhenFlowStopsAndPreservesDemandWithoutThrash");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SubTrustAndVectorOkClampTexturedBarsOutsideActivePictureRect)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SubTrustAndVectorOkClampTexturedBarsOutsideActivePictureRect)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			constexpr int kW = 256, kH = 128;
			constexpr int kBarH = 32;   // bars: y in [0, 32) and [96, 128)
			constexpr int kPanX = 8;

			// Textured bars move at a different pan (+12 px vs +8 px inside active picture) with local texture
			// so unguarded SUB_TRUST_BODY and VECTOR_OK_BODY genuinely mark bar sub-blocks / blocks trusted.
			const DejudderFrame fa = MakeDejudderFrame(kW, kH,
				[kBarH, kH](int x, int y) -> uint16_t {
					const bool bar = (y < kBarH || y >= kH - kBarH);
					return DejudderTexture(x, y, bar ? 31 : 0);
				},
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame fb = MakeDejudderFrame(kW, kH,
				[kBarH, kH, kPanX](int x, int y) -> uint16_t {
					const bool bar = (y < kBarH || y >= kH - kBarH);
					const int shift = bar ? 12 : kPanX;
					return DejudderTexture(x - shift, y, bar ? 31 : 0);
				},
				[kPanX](int x, int y, int c) { return DejudderTexture((x - kPanX / 2) * 2, y, 7 + c); });
			DejudderGpuPlanes a, b;
			UploadDejudderFrame(gpu, fa, a);
			UploadDejudderFrame(gpu, fb, b);

			auto countBarTrusted = [&](bool guardPicture, int& outBarSubTrusted, int& outBarVecOk, int& outActiveSubTrusted)
			{
				Dejudder::Settings s = DejudderTestSettings();
				s.hostReadable = true;
				s.pictureArea = guardPicture;
				s.estStillZero = false;
				s.estSplit = true;
				s.pixelTrust = true;
				s.pixelTrustedVectors = true;
				s.pixelOwnTexture = 0.1f;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, s);
				if (guardPicture)
					warp.SetPictureArea(0, kBarH, kW, kH - kBarH);
				Assert::IsTrue(warp.Estimate(a.planes, b.planes));
				pl_gpu_finish(gpu);

				pl_tex sf = warp.SubField();
				pl_tex vok = warp.VectorOk();
				Assert::IsNotNull(sf);
				Assert::IsNotNull(vok);

				std::vector<uint16_t> sfHalf(static_cast<size_t>(sf->params.w) * sf->params.h * 4u);
				pl_tex_transfer_params dlSf{};
				dlSf.tex = sf;
				dlSf.ptr = sfHalf.data();
				Assert::IsTrue(pl_tex_download(gpu, &dlSf));

				std::vector<uint16_t> okHalf(static_cast<size_t>(vok->params.w) * vok->params.h * 4u);
				pl_tex_transfer_params dlOk{};
				dlOk.tex = vok;
				dlOk.ptr = okHalf.data();
				Assert::IsTrue(pl_tex_download(gpu, &dlOk));

				outBarSubTrusted = 0;
				outActiveSubTrusted = 0;
				for (int sy = 0; sy < sf->params.h; ++sy)
				{
					const int cy = sy * 8 + 4;
					const bool inBar = (cy < kBarH || cy >= kH - kBarH);
					for (int sx = 2; sx + 2 < sf->params.w; ++sx)
					{
						const float trust = HalfBits(sfHalf[(static_cast<size_t>(sy) * sf->params.w + sx) * 4u + 2u]);
						if (trust > 0.5f)
						{
							if (inBar)
								++outBarSubTrusted;
							else
								++outActiveSubTrusted;
						}
					}
				}

				outBarVecOk = 0;
				for (int by = 0; by < vok->params.h; ++by)
				{
					const int cy = by * 16 + 8;
					if (cy >= kBarH && cy < kH - kBarH)
						continue;
					for (int bx = 1; bx + 1 < vok->params.w; ++bx)
					{
						const float okVal = HalfBits(okHalf[(static_cast<size_t>(by) * vok->params.w + bx) * 4u]);
						if (okVal > 0.5f)
							++outBarVecOk;
					}
				}
			};

			// Protected run with explicit active-picture rect [0, 32) .. [256, 96): zero bar sub-blocks or vectorOk blocks trusted.
			int guardedBarSub = -1, guardedBarOk = -1, guardedActiveSub = 0;
			countBarTrusted(true, guardedBarSub, guardedBarOk, guardedActiveSub);
			Assert::AreEqual(0, guardedBarSub, L"SUB_TRUST_BODY must clamp out-of-picture sub-blocks to trust = 0");
			Assert::AreEqual(0, guardedBarOk, L"VECTOR_OK_BODY must clamp out-of-picture 16x16 blocks to vector_ok = 0");
			Assert::IsTrue(guardedActiveSub > 0, L"active-picture sub-blocks must remain trusted");

			// Mandatory same-input negative control (pictureArea = false): textured moving bars ARE marked trusted.
			int unguardedBarSub = 0, unguardedBarOk = 0, unguardedActiveSub = 0;
			countBarTrusted(false, unguardedBarSub, unguardedBarOk, unguardedActiveSub);
			Assert::IsTrue(unguardedBarSub > 0,
				L"negative control: without pictureArea guard, textured moving bar sub-blocks are trusted");
			Assert::IsTrue(unguardedBarOk > 0,
				L"negative control: without pictureArea guard, textured moving bar blocks have vector_ok = 1");
			AssertCleanLibplaceboLog(log, "SubTrustAndVectorOkClampTexturedBarsOutsideActivePictureRect");
		}

		// GAP-11 (Batch 3): (1) letterboxed GapSeedHolds GS_PICTURE + active-window check accepts valid active-strip
		// seed into GlobalVector() when pictureArea=true (gy=6 > 0) while pictureArea=false negative control rejects
		// it due to high-contrast stationary bars; (2) objectStrength 0.5 -> 1.0 -> SetSettings(0.5) invalidates
		// Camera() & SnapCamera(); (3) SetPictureArea(0, 0, w, h) after letterboxed Estimate sets pictureDirty so a
		// direct Warp() without re-estimating bypasses the stale picture texture, plus 4-frame ping-pong verification.
		BEGIN_TEST_METHOD_ATTRIBUTE(LetterboxSearchSeedRespectsPictureAreaAndSettingsChangeInvalidatesCamera)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LetterboxSearchSeedRespectsPictureAreaAndSettingsChangeInvalidatesCamera)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();

			auto downloadGlobalVec = [&](const Dejudder::MotionWarp& warp) -> std::array<float, 4> {
				pl_tex gv = warp.GlobalVector();
				Assert::IsNotNull(gv, L"GlobalVector() texture must exist");
				Assert::IsTrue(gv->params.w == 1 && gv->params.h == 1);
				if (gv->params.format->component_depth[0] == 32)
				{
					std::array<float, 4> out{};
					pl_tex_transfer_params dl{};
					dl.tex = gv;
					dl.ptr = out.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl), L"GlobalVector f32 download");
					return out;
				}
				uint16_t halfs[4] = {};
				pl_tex_transfer_params dl{};
				dl.tex = gv;
				dl.ptr = halfs;
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"GlobalVector f16 download");
				return { HalfBits(halfs[0]), HalfBits(halfs[1]), HalfBits(halfs[2]), HalfBits(halfs[3]) };
			};

			// 1. kW=256, kH=256, kBar=48 -> half-res active y in [24, 104) (80 >= 40), b0.y=3, b1.y=13, nb.y=10, gy=6 > 0.
			//    Active strip pans +48 source px (+6.0 D1 cells = +24 half-res px); stationary bars have high-contrast
			//    period-96-source-px stripes so shifting by +48 source px flips 940 <-> 64 codes (maximal bar SAD).
			constexpr int kW = 256, kH = 256, kBar = 48, kSeedDx = 48;
			auto barStripe = [](int x) -> uint16_t { return (((x / 48) & 1) ? 940u : 64u) << 6; };
			auto activeTex = [](int x, int y) -> uint16_t {
				return static_cast<uint16_t>((256u << 6) + (DejudderTexture(x, y) >> 2));
			};
			const DejudderFrame lbA = MakeDejudderFrame(kW, kH,
				[&](int x, int y) -> uint16_t { return (y < kBar || y >= kH - kBar) ? barStripe(x) : activeTex(x, y); },
				[&](int x, int y, int c) -> uint16_t { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame lbB = MakeDejudderFrame(kW, kH,
				[&](int x, int y) -> uint16_t { return (y < kBar || y >= kH - kBar) ? barStripe(x) : activeTex(x - kSeedDx, y); },
				[&](int x, int y, int c) -> uint16_t { return DejudderTexture((x - kSeedDx / 2) * 2, y, 7 + c); });
			DejudderGpuPlanes gpLbA, gpLbB;
			UploadDejudderFrame(gpu, lbA, gpLbA);
			UploadDejudderFrame(gpu, lbB, gpLbB);
			gpLbA.planes.sequence = 1;
			gpLbB.planes.sequence = 2;

			const float seed48[2][4] = {
				{ static_cast<float>(kSeedDx) / 8.0f, 0.0f, 0.5f, 1.0f },
				{ -static_cast<float>(kSeedDx) / 8.0f, 0.0f, 0.5f, 1.0f }
			};

			// 1a. pictureArea = true: GS_PICTURE restricts SAD check to active strip -> GPU mux writes seed48 into GlobalVector().
			{
				Dejudder::Settings s = DejudderTestSettings();
				s.globalPrior = true;
				s.estCandidates = true;
				s.hostReadable = true;
				s.pictureArea = true;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, s);
				warp.SetPictureArea(0, kBar, kW, kH - kBar);
				warp.SetSearchSeed(seed48);
				Assert::IsTrue(warp.Estimate(gpLbA.planes, gpLbB.planes));
				Assert::IsTrue(warp.SearchSeedUsed(), L"seeded Estimate must dispatch GapSeedHolds");
				const std::array<float, 4> gvTrue = downloadGlobalVec(warp);
				Assert::AreEqual(6.0f, gvTrue[0], 1e-3f, L"pictureArea=true must accept +6.0 cell active-strip seed into GlobalVector().x");
				Assert::AreEqual(0.0f, gvTrue[1], 1e-3f);
				Assert::AreEqual(0.5f, gvTrue[2], 2e-3f, L"accepted gap seed writes seed ambiguity 0.5 into GlobalVector().z");
			}

			// 1b. Negative control (pictureArea = false): stationary striped bars fail gs_max_ratio -> GPU mux rejects seed48.
			{
				Dejudder::Settings s = DejudderTestSettings();
				s.globalPrior = true;
				s.estCandidates = true;
				s.hostReadable = true;
				s.pictureArea = false;

				Dejudder::MotionWarp unseeded(fixture.Log(), gpu, s);
				unseeded.SetPictureArea(0, kBar, kW, kH - kBar);
				Assert::IsTrue(unseeded.Estimate(gpLbA.planes, gpLbB.planes));
				const std::array<float, 4> gvUnseeded = downloadGlobalVec(unseeded);

				Dejudder::MotionWarp seeded(fixture.Log(), gpu, s);
				seeded.SetPictureArea(0, kBar, kW, kH - kBar);
				seeded.SetSearchSeed(seed48);
				Assert::IsTrue(seeded.Estimate(gpLbA.planes, gpLbB.planes));
				const std::array<float, 4> gvFalse = downloadGlobalVec(seeded);
				Assert::IsTrue(std::fabs(gvFalse[0] - 6.0f) > 3.0f,
					L"negative control: pictureArea=false must reject +6.0 cell seed due to stationary bar SAD");
				Assert::IsTrue(gvFalse == gvUnseeded,
					L"negative control: rejected seed leaves GlobalVector() bit-identical to unseeded D1");
			}

			// 2. objectStrength 0.5 -> 1.0 (Estimate + SnapshotForWarp) -> SetSettings(0.5) without re-estimating
			//    must invalidate both Camera() and SnapCamera(), and SetPictureArea(0, 0, kW, kH) before Warp()
			//    without re-estimating must bypass stale letterbox picture texture via !pictureDirty.
			{
				static constexpr int kPanDx = 12, kCropBar = 36;   // block row by=2 [32, 48) has centre y=40 >= 36 -> trusted pan (+12, 0)
				const DejudderFrame fullA = MakeDejudderFrame(kW, kH,
					[](int x, int y) { return DejudderTexture(x, y); },
					[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
				const DejudderFrame fullB = MakeDejudderFrame(kW, kH,
					[](int x, int y) { return DejudderTexture(x - kPanDx, y); },
					[](int x, int y, int c) { return DejudderTexture((x - kPanDx / 2) * 2, y, 7 + c); });
				const DejudderFrame fullC = MakeDejudderFrame(kW, kH,
					[](int x, int y) { return static_cast<uint16_t>(DejudderTexture(x - 2 * kPanDx, y) * 3 / 4); },
					[](int x, int y, int c) { return DejudderTexture((x - kPanDx) * 2, y, 7 + c); });
				const DejudderFrame fullD = MakeDejudderFrame(kW, kH,
					[](int x, int y) { return DejudderTexture(x - 3 * kPanDx, y); },
					[](int x, int y, int c) { return DejudderTexture((x - 3 * kPanDx / 2) * 2, y, 7 + c); });
				DejudderGpuPlanes pA, pB, pC, pD;
				UploadDejudderFrame(gpu, fullA, pA);
				UploadDejudderFrame(gpu, fullB, pB);
				UploadDejudderFrame(gpu, fullC, pC);
				UploadDejudderFrame(gpu, fullD, pD);
				pA.planes.sequence = 10; pB.planes.sequence = 11; pC.planes.sequence = 12; pD.planes.sequence = 13;

				Dejudder::Settings s = DejudderTestSettings();
				s.globalPrior = true;
				s.pictureArea = true;
				s.hostReadable = true;
				s.minTrustedShare = 0.0f;
				s.objectStrength = 0.5f;
				Dejudder::MotionWarp warp(fixture.Log(), gpu, s);
				warp.SetPictureArea(0, kCropBar, kW, kH - kCropBar);
				Assert::IsTrue(warp.Estimate(pA.planes, pB.planes));
				Assert::IsTrue(warp.Estimate(pA.planes, pB.planes));
				Assert::IsTrue(warp.SnapshotForWarp());
				Assert::IsNotNull(warp.Camera(), L"precondition: objectStrength=0.5 populates Camera()");
				Assert::IsNotNull(warp.SnapCamera(), L"precondition: objectStrength=0.5 populates SnapCamera()");

				// 3a. Direct Warp() BEFORE SetPictureArea(0, 0, kW, kH): row y=34 (< kCropBar=36) is held unwarped via PIC_TEX.
				Dejudder::Planes outBefore{};
				Assert::IsTrue(warp.Warp(pA.planes, 0.5f, outBefore));
				const std::vector<uint16_t> lumaBefore = DownloadPlane(gpu, outBefore.luma);

				// 3b. SetPictureArea(0, 0, kW, kH) sets pictureDirty=true; direct Warp() WITHOUT Estimate must use updated bounds!
				warp.SetPictureArea(0, 0, kW, kH);
				Dejudder::Planes outAfter{};
				Assert::IsTrue(warp.Warp(pA.planes, 0.5f, outAfter));
				const std::vector<uint16_t> lumaAfter = DownloadPlane(gpu, outAfter.luma);

				size_t sameBeforeAsSrc = 0, warpedAfterDiff = 0;
				constexpr int kProbeY = 34;   // inside block row by=2 [32, 48) (trusted), but < kCropBar=36
				for (int x = 32; x < kW - 32; ++x)
				{
					const size_t idx = static_cast<size_t>(kProbeY) * kW + x;
					if (lumaBefore[idx] == fullA.luma[idx])
						++sameBeforeAsSrc;
					if (lumaAfter[idx] != lumaBefore[idx])
						++warpedAfterDiff;
				}
				Assert::AreEqual<size_t>(static_cast<size_t>(kW - 64), sameBeforeAsSrc,
					L"control: before SetPictureArea(0,0,w,h), row y=34 (<36) is held unwarped");
				Assert::IsTrue(warpedAfterDiff > static_cast<size_t>((kW - 64) / 2),
					L"!pictureDirty must bypass stale letterbox picture texture on direct Warp() without Estimate");

				// 2b. objectStrength 1.0 Estimate + SnapshotForWarp -> SetSettings(0.5) must return nullptr Camera() & SnapCamera().
				s.objectStrength = 1.0f;
				warp.SetSettings(s);
				Assert::IsTrue(warp.Estimate(pA.planes, pB.planes));
				Assert::IsTrue(warp.SnapshotForWarp());
				s.objectStrength = 0.5f;
				warp.SetSettings(s);
				Assert::IsNull(warp.Camera(), L"SetSettings(0.5) after objectStrength=1.0 Estimate must not serve stale Camera()");
				Assert::IsNull(warp.SnapCamera(), L"SetSettings(0.5) after objectStrength=1.0 Snapshot must not serve stale SnapCamera()");

				// 3c. Multi-frame sequence exercising strengthState[2], fadeState[2], and cgCounts[2] ping-pong cleanly.
				auto guide = std::make_shared<CameraModel::GuidanceFrame>();
				guide->active = true;
				guide->useModelGlobal = true;
				guide->globalFwd[0] = static_cast<float>(kPanDx);
				guide->globalBwd[0] = -static_cast<float>(kPanDx);
				warp.SetCameraGuidance(guide);
				Assert::IsTrue(warp.Estimate(pA.planes, pB.planes));
				Assert::IsNotNull(warp.Camera());
				warp.SetCameraGuidance(guide);
				Assert::IsTrue(warp.Estimate(pB.planes, pC.planes));
				warp.SetCameraGuidance(guide);
				Assert::IsTrue(warp.Estimate(pC.planes, pD.planes));
				warp.SetCameraGuidance(nullptr);
				Assert::IsTrue(warp.Estimate(pA.planes, pB.planes));
			}

			AssertCleanLibplaceboLog(log, "LetterboxSearchSeedRespectsPictureAreaAndSettingsChangeInvalidatesCamera");
		}

		// RECIPROCAL_SAD + OF_TRUST regression and negative control:
		//   1. On a flat-band moving vertical edge where f.w = 0.0 (OF_TRUST penalty inflates decision_ > tolerance),
		//      RECIPROCAL_SAD gates on raw photoGood_ (f.z <= tolerance + extra_) and rescues trust == 1.0 when
		//      reciprocal SAD passes (eBack_ <= tolerance, eBack_ < g.z if bwdBad_, eZero_ > tolerance).
		//   2. Negative control: on a matched opposing vertical occluder (f = (0, +8), g = (0, +8) with
		//      g.z <= tolerance on periodic horizontal stripes where eBack_ <= tolerance and eZero_ > tolerance),
		//      bwdApertureOrBad_ must be FALSE so trust == 0.0 (no vacuous 0 + 0 <= consistency certification).
		//   3. costWeight veto vs fbWeight rescue under opticalFlowCostTrust = true && opticalFlowFbCheck = true:
		//      (3a) costWeight == 0.0 at (8, 4) with high fbError must keep trust == 0.0 (RECIPROCAL_SAD never bypasses
		//      hardware cost trust); (3b) costWeight == 1.0 at (8, 4) with high fbError (fbWeight == 0.0) must rescue trust == 1.0.
		//   4. Consistent 16x16 vectors (fwd = (+16, 0), bwd = (-16, 0) half-res) with fbWeight == 0.0 (so f.w == 0.0
		//      and good == false despite consistent == true) under opticalFlowCostTrust = true && opticalFlowFbCheck = true:
		//      (4a) costWeight == 1.0 (photoGood_ == true) must rescue trust > 0.5 with full-res (+32, 0) while keeping
		//      flat-interior block (2, 4) rejected via eZero_ > tolerance; (4b) costWeight == 0.0 (hardware cost veto)
		//      must fail closed with trust < 0.5.
		BEGIN_TEST_METHOD_ATTRIBUTE(ReciprocalSadRescuesFlatBandOfTrustPenaltyAndRejectsMatchedOpposingOccluder)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReciprocalSadRescuesFlatBandOfTrustPenaltyAndRejectsMatchedOpposingOccluder)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();

			constexpr int kTestW = 256, kTestH = 128;
			constexpr int kHalfW = kTestW / 2, kHalfH = kTestH / 2;
			constexpr int kGridW = (kHalfW + 3) / 4, kGridH = (kHalfH + 3) / 4;
			constexpr int kCells = kGridW * kGridH;

			auto makeSettings = []() {
				Dejudder::Settings s = DejudderTestSettings();
				s.opticalFlow = true;
				s.opticalFlowFbCheck = true;
				s.opticalFlowCostTrust = false;
				s.opticalFlowGlobal = false;
				s.estCandidates = false;
				s.blockTaper = false;
				s.estQpel = false;
				s.vectorSmooth = false;
				s.verifyPixels = false;
				s.estStillZero = false;
				s.estSplit = false;
				s.holdHysteresis = false;
				s.textureTolerance = 0.0f;
				s.matchTolerance = 3.0f;
				s.consistencyPixels = 1.0f;
				s.pictureArea = false;
				s.globalPrior = false;
				s.lowRes = false;
				s.generalRates = false;
				s.referenceHeight = 0.0f;
				s.hostReadable = true;
				return s;
			};

			auto makeFlow = [kHalfW, kHalfH, kGridW, kGridH, kCells](int16_t fx, int16_t fy, int16_t bx, int16_t by) {
				auto flow = std::make_shared<MotionAhead::Flow>();
				flow->halfW = kHalfW;
				flow->halfH = kHalfH;
				flow->gridW = kGridW;
				flow->gridH = kGridH;
				flow->forward.assign(static_cast<size_t>(kCells) * 2u, 0);
				flow->backward.assign(static_cast<size_t>(kCells) * 2u, 0);
				flow->forwardCost.assign(static_cast<size_t>(kCells), 10u);
				flow->backwardCost.assign(static_cast<size_t>(kCells), 10u);
				for (int i = 0; i < kCells; ++i)
				{
					flow->forward[static_cast<size_t>(i) * 2u] = fx;
					flow->forward[static_cast<size_t>(i) * 2u + 1u] = fy;
					flow->backward[static_cast<size_t>(i) * 2u] = bx;
					flow->backward[static_cast<size_t>(i) * 2u + 1u] = by;
				}
				MotionAhead::FlowExtras(*flow);
				return flow;
			};

			const Dejudder::Settings settings = makeSettings();

			// 1. Flat-band moving vertical edge (half-res edge x=66 -> x=74, +8.0 half-res px) with bwd collapsed to (0, 0).
			//    fbError from FlowExtras is 8.0 >= 2 * consistencyPixels, so f.w == 0.0 (OF_TRUST penalty active).
			{
				const DejudderFrame fa = MakeDejudderFrame(kTestW, kTestH,
					[](int x, int) -> uint16_t { return (x < 132) ? uint16_t(16384) : uint16_t(49152); },
					[](int, int, int) -> uint16_t { return uint16_t(32768); });
				const DejudderFrame fb = MakeDejudderFrame(kTestW, kTestH,
					[](int x, int) -> uint16_t { return (x < 148) ? uint16_t(16384) : uint16_t(49152); },
					[](int, int, int) -> uint16_t { return uint16_t(32768); });
				DejudderGpuPlanes a, b;
				UploadDejudderFrame(gpu, fa, a);
				UploadDejudderFrame(gpu, fb, b);

				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				warp.SetExternalFlow(makeFlow(static_cast<int16_t>(8 * 32), 0, 0, 0));
				Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"flat-band moving edge Estimate failed");
				pl_gpu_finish(gpu);
				Assert::IsTrue(warp.OpticalFlowUsed(), L"external flow must drive Forward/Backward directly");

				const DejudderField field = DownloadField(gpu, warp);
				const DejudderField fwd = DownloadField(gpu, warp, warp.Forward());
				const DejudderField bwd = DownloadField(gpu, warp, warp.Backward());
				const size_t idxF = (static_cast<size_t>(4) * static_cast<size_t>(fwd.blocksX) + 8u) * 4u;
				const size_t idxB = (static_cast<size_t>(4) * static_cast<size_t>(bwd.blocksX) + 9u) * 4u;
				Assert::AreEqual(8.0f, fwd.texels[idxF], 0.05f, L"precondition: f.x == +8.0");
				Assert::AreEqual(0.0f, fwd.texels[idxF + 1u], 0.05f, L"precondition: f.y == 0.0");
				Assert::IsTrue(fwd.texels[idxF + 2u] <= settings.matchTolerance,
					L"precondition: raw photometric f.z <= matchTolerance (photoGood_ holds)");
				Assert::AreEqual(0.0f, fwd.texels[idxF + 3u], 1e-4f,
					L"precondition: f.w == 0.0 so OF_TRUST penalty is active");
				Assert::AreEqual(0.0f, bwd.texels[idxB], 0.05f, L"precondition: g.x == 0.0 at landed block (9, 4)");
				Assert::AreEqual(0.0f, bwd.texels[idxB + 1u], 0.05f, L"precondition: g.y == 0.0 at landed block (9, 4)");
				Assert::IsTrue(field.trusted(8, 4),
					L"RECIPROCAL_SAD must rescue trust == 1.0 when photoGood_ holds despite f.w == 0.0 OF_TRUST penalty");
				Assert::IsFalse(field.trusted(2, 4),
					L"negative control: flat-interior block (2, 4) must remain untrusted (f.w == 0.0, eZero_ == 0)");
			}

			// 2. Negative control: matched opposing vertical occluder on period-16 half-res horizontal stripes shifted by +8.
			//    f = (0, +8) at b = (8, 3) lands on bt = (8, 4) where g = (0, +8) has g.z <= tolerance, eBack_ <= tolerance,
			//    and eZero_ >> tolerance. Only bwdApertureOrBad_ == false prevents vacuous 0 + 0 <= consistency certification.
			{
				const DejudderFrame fa = MakeDejudderFrame(kTestW, kTestH,
					[](int, int y) -> uint16_t { return ((y % 32) < 16) ? uint16_t(16384) : uint16_t(49152); },
					[](int, int, int) -> uint16_t { return uint16_t(32768); });
				const DejudderFrame fb = MakeDejudderFrame(kTestW, kTestH,
					[](int, int y) -> uint16_t { return (((y + 16) % 32) < 16) ? uint16_t(16384) : uint16_t(49152); },
					[](int, int, int) -> uint16_t { return uint16_t(32768); });
				DejudderGpuPlanes a, b;
				UploadDejudderFrame(gpu, fa, a);
				UploadDejudderFrame(gpu, fb, b);

				auto flowNeg = makeFlow(0, static_cast<int16_t>(8 * 32), 0, static_cast<int16_t>(8 * 32));
				flowNeg->fbError.assign(static_cast<size_t>(kCells), 0.0f);   // keep f.w == 1.0 so good == true independently

				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				warp.SetExternalFlow(flowNeg);
				Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"opposing vertical occluder Estimate failed");
				pl_gpu_finish(gpu);
				Assert::IsTrue(warp.OpticalFlowUsed(), L"external flow must drive Forward/Backward directly");

				const DejudderField field = DownloadField(gpu, warp);
				const DejudderField fwd = DownloadField(gpu, warp, warp.Forward());
				const DejudderField bwd = DownloadField(gpu, warp, warp.Backward());
				const size_t idxF = (static_cast<size_t>(3) * static_cast<size_t>(fwd.blocksX) + 8u) * 4u;
				const size_t idxB = (static_cast<size_t>(4) * static_cast<size_t>(bwd.blocksX) + 8u) * 4u;
				Assert::AreEqual(0.0f, fwd.texels[idxF], 0.05f, L"precondition: f.x == 0.0");
				Assert::AreEqual(8.0f, fwd.texels[idxF + 1u], 0.05f, L"precondition: f.y == +8.0");
				Assert::IsTrue(fwd.texels[idxF + 2u] <= settings.matchTolerance, L"precondition: f.z <= tolerance");
				Assert::AreEqual(1.0f, fwd.texels[idxF + 3u], 1e-4f, L"precondition: f.w == 1.0 (good == true)");
				Assert::AreEqual(0.0f, bwd.texels[idxB], 0.05f, L"precondition: g.x == 0.0 at landed block (8, 4)");
				Assert::AreEqual(8.0f, bwd.texels[idxB + 1u], 0.05f, L"precondition: g.y == +8.0 at landed block (8, 4)");
				Assert::IsTrue(bwd.texels[idxB + 2u] <= settings.matchTolerance,
					L"precondition: g.z <= tolerance (bwdBad_ == false)");
				Assert::IsFalse(field.trusted(8, 3),
					L"negative control: matched opposing vertical occluder must keep trust == 0.0 (no vacuous 0 + 0 <= consistency)");
			}

			// 3. costWeight veto vs fbWeight rescue under opticalFlowCostTrust = true && opticalFlowFbCheck = true.
			//    Same flat-band moving vertical edge as Subtest 1, with fbError high (fbWeight == 0.0 at (8, 4)).
			{
				const DejudderFrame fa = MakeDejudderFrame(kTestW, kTestH,
					[](int x, int) -> uint16_t { return (x < 132) ? uint16_t(16384) : uint16_t(49152); },
					[](int, int, int) -> uint16_t { return uint16_t(32768); });
				const DejudderFrame fb = MakeDejudderFrame(kTestW, kTestH,
					[](int x, int) -> uint16_t { return (x < 148) ? uint16_t(16384) : uint16_t(49152); },
					[](int, int, int) -> uint16_t { return uint16_t(32768); });
				DejudderGpuPlanes a, b;
				UploadDejudderFrame(gpu, fa, a);
				UploadDejudderFrame(gpu, fb, b);

				Dejudder::Settings sCost = makeSettings();
				sCost.opticalFlowCostTrust = true;
				sCost.opticalFlowFbCheck = true;

				auto runCostCase = [&](float costWeightAtEdge, bool expectTrusted, const wchar_t* msg) {
					auto flow = makeFlow(static_cast<int16_t>(8 * 32), 0, 0, 0);
					Assert::AreEqual(kHalfW / MotionAhead::Flow::kBlockPx, flow->blocksX, L"precondition: blocksX == 16");
					Assert::AreEqual(kHalfH / MotionAhead::Flow::kBlockPx, flow->blocksY, L"precondition: blocksY == 8");
					Assert::AreEqual(static_cast<size_t>(flow->blocksX) * static_cast<size_t>(flow->blocksY),
						flow->costWeight.size(), L"precondition: costWeight sized blocksX * blocksY");
					const size_t costIdx = static_cast<size_t>(4) * static_cast<size_t>(flow->blocksX) + 8u;
					flow->costWeight[costIdx] = costWeightAtEdge;

					Dejudder::MotionWarp warp(fixture.Log(), gpu, sCost);
					warp.SetExternalFlow(flow);
					Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"costWeight veto/rescue Estimate failed");
					pl_gpu_finish(gpu);
					Assert::IsTrue(warp.OpticalFlowUsed(), L"external flow must drive Forward/Backward directly");

					const DejudderField field = DownloadField(gpu, warp);
					const DejudderField fwd = DownloadField(gpu, warp, warp.Forward());
					const DejudderField bwd = DownloadField(gpu, warp, warp.Backward());
					const size_t idxF = (static_cast<size_t>(4) * static_cast<size_t>(fwd.blocksX) + 8u) * 4u;
					const size_t idxB = (static_cast<size_t>(4) * static_cast<size_t>(bwd.blocksX) + 9u) * 4u;
					Assert::AreEqual(8.0f, fwd.texels[idxF], 0.05f, L"precondition: f.x == +8.0");
					Assert::AreEqual(0.0f, fwd.texels[idxF + 1u], 0.05f, L"precondition: f.y == 0.0");
					Assert::IsTrue(fwd.texels[idxF + 2u] <= sCost.matchTolerance,
						L"precondition: raw photometric f.z <= matchTolerance");
					Assert::AreEqual(0.0f, fwd.texels[idxF + 3u], 1e-4f,
						L"precondition: f.w == 0.0 (OF_TRUST penalty active)");
					Assert::AreEqual(0.0f, bwd.texels[idxB], 0.05f, L"precondition: g.x == 0.0 at landed block (9, 4)");
					Assert::AreEqual(0.0f, bwd.texels[idxB + 1u], 0.05f, L"precondition: g.y == 0.0 at landed block (9, 4)");
					Assert::AreEqual(expectTrusted, field.trusted(8, 4), msg);
				};

				// 3a: hardware cost veto negative control (costWeight == 0.0, fbWeight == 0.0).
				runCostCase(0.0f, false,
					L"negative control: RECIPROCAL_SAD must never bypass opticalFlowCostTrust when costWeight == 0.0");
				// 3b: production-default rescue (costWeight == 1.0, fbWeight == 0.0).
				runCostCase(1.0f, true,
					L"RECIPROCAL_SAD must rescue trust == 1.0 when costWeight == 1.0 and only fbWeight == 0.0");
			}

			// 4. Consistent 16x16 vectors (fwd = (+16, 0), bwd = (-16, 0) half-res) with fbWeight == 0.0 (so f.w == 0.0
			//    and good == false despite consistent == true) under opticalFlowCostTrust = true && opticalFlowFbCheck = true.
			//    Uses edge x=132 -> x=164 (+16.0 half-res px) so both (+16, 0) and (-16, 0) match photometrically.
			//    (4a) costWeight == 1.0 -> photoGood_ == true: RECIPROCAL_SAD must rescue trust > 0.5 and keep (+32, 0) full-res.
			//    (4b) costWeight == 0.0 -> photoGood_ == false (hardware cost veto): must fail closed with trust < 0.5.
			{
				const DejudderFrame fa = MakeDejudderFrame(kTestW, kTestH,
					[](int x, int) -> uint16_t { return (x < 132) ? uint16_t(16384) : uint16_t(49152); },
					[](int, int, int) -> uint16_t { return uint16_t(32768); });
				const DejudderFrame fb = MakeDejudderFrame(kTestW, kTestH,
					[](int x, int) -> uint16_t { return (x < 164) ? uint16_t(16384) : uint16_t(49152); },
					[](int, int, int) -> uint16_t { return uint16_t(32768); });
				DejudderGpuPlanes a, b;
				UploadDejudderFrame(gpu, fa, a);
				UploadDejudderFrame(gpu, fb, b);

				Dejudder::Settings sCost = makeSettings();
				sCost.opticalFlowCostTrust = true;
				sCost.opticalFlowFbCheck = true;

				auto runConsistentCase = [&](float costWeightAtEdge, bool expectTrusted, const wchar_t* msg) {
					auto flow = makeFlow(static_cast<int16_t>(16 * 32), 0, static_cast<int16_t>(-16 * 32), 0);
					// Force fbWeight == 0.0 -> f.w == 0.0 (good == false) while 16x16 fwd/bwd stay mutually consistent.
					flow->fbError.assign(static_cast<size_t>(kCells), 8.0f);
					Assert::AreEqual(kHalfW / MotionAhead::Flow::kBlockPx, flow->blocksX, L"precondition: blocksX == 16");
					Assert::AreEqual(kHalfH / MotionAhead::Flow::kBlockPx, flow->blocksY, L"precondition: blocksY == 8");
					Assert::AreEqual(static_cast<size_t>(flow->blocksX) * static_cast<size_t>(flow->blocksY),
						flow->costWeight.size(), L"precondition: costWeight sized blocksX * blocksY");
					const size_t costIdx = static_cast<size_t>(4) * static_cast<size_t>(flow->blocksX) + 8u;
					flow->costWeight[costIdx] = costWeightAtEdge;

					Dejudder::MotionWarp warp(fixture.Log(), gpu, sCost);
					warp.SetExternalFlow(flow);
					Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"consistent fbWeight=0 Estimate failed");
					pl_gpu_finish(gpu);
					Assert::IsTrue(warp.OpticalFlowUsed(), L"external flow must drive Forward/Backward directly");

					const DejudderField field = DownloadField(gpu, warp);
					const DejudderField fwd = DownloadField(gpu, warp, warp.Forward());
					const DejudderField bwd = DownloadField(gpu, warp, warp.Backward());
					const size_t idxF = (static_cast<size_t>(4) * static_cast<size_t>(fwd.blocksX) + 8u) * 4u;
					const size_t idxB = (static_cast<size_t>(4) * static_cast<size_t>(bwd.blocksX) + 10u) * 4u;
					const size_t idxField = (static_cast<size_t>(4) * static_cast<size_t>(field.blocksX) + 8u) * 4u;
					Assert::AreEqual(16.0f, fwd.texels[idxF], 0.05f, L"precondition: f.x == +16.0");
					Assert::AreEqual(0.0f, fwd.texels[idxF + 1u], 0.05f, L"precondition: f.y == 0.0");
					Assert::IsTrue(fwd.texels[idxF + 2u] <= sCost.matchTolerance,
						L"precondition: raw photometric f.z <= matchTolerance");
					Assert::AreEqual(0.0f, fwd.texels[idxF + 3u], 1e-4f,
						L"precondition: f.w == 0.0 (OF_TRUST penalty active despite consistent 16x16 vectors)");
					Assert::AreEqual(-16.0f, bwd.texels[idxB], 0.05f, L"precondition: g.x == -16.0 at landed block (10, 4)");
					Assert::AreEqual(0.0f, bwd.texels[idxB + 1u], 0.05f, L"precondition: g.y == 0.0 at landed block (10, 4)");
					Assert::IsTrue(bwd.texels[idxB + 2u] <= sCost.matchTolerance,
						L"precondition: backward photometric g.z <= matchTolerance");
					if (expectTrusted)
					{
						Assert::IsTrue(field.texels[idxField + 2u] > 0.5f, msg);
						Assert::AreEqual(32.0f, field.vx(8, 4), 0.05f,
							L"rescued moving edge block must retain true full-res forward vx (+32.0)");
						Assert::AreEqual(0.0f, field.texels[idxField + 1u], 0.05f,
							L"rescued moving edge block must retain true full-res forward vy (0.0)");
						Assert::IsFalse(field.trusted(2, 4),
							L"negative control: flat-interior block (2, 4) must remain untrusted on consistent && !good && photoGood_ path (eZero_ <= tolerance)");
					}
					else
					{
						Assert::IsTrue(field.texels[idxField + 2u] < 0.5f, msg);
					}
				};

				// 4a: positive rescue (consistent == true, costWeight == 1.0, fbWeight == 0.0).
				runConsistentCase(1.0f, true,
					L"RECIPROCAL_SAD must rescue trust > 0.5 when consistent == true, costWeight == 1.0, and fbWeight == 0.0");
				// 4b: negative control (consistent == true, costWeight == 0.0, fbWeight == 0.0).
				runConsistentCase(0.0f, false,
					L"negative control: consistent == true with costWeight == 0.0 and fbWeight == 0.0 must fail closed (trust < 0.5)");
			}

			AssertCleanLibplaceboLog(log, "ReciprocalSadRescuesFlatBandOfTrustPenaltyAndRejectsMatchedOpposingOccluder");
		}

		// Red-green: when holdHysteresis == 2 and estStillZero == true, a block that starts StillZero (eff=1, v=(0,0)),
		// fast-drops to eff=0 on an untrusted pair (raw=0), and immediately sees a moving match (raw=1, v=(12, 6))
		// on the next pair must be admitted immediately (eff=1) instead of being suppressed by count=0.
		// Negative controls:
		//   Sequence 2: a sustained untrusted block (raw=0, raw=0) resets count=0 on the second untrusted pair,
		//               so the first matching pair (raw=1) must remain held (eff=0) and only the second admits (eff=1).
		//   Sequence 3: a scene cut (frame_trust < minTrustedShare) after the single untrusted drop clears the
		//               pre-armed count back to 0, so the first matching pair (raw=1) must remain held (eff=0)
		//               and only the second admits (eff=1).
		BEGIN_TEST_METHOD_ATTRIBUTE(HoldHysteresisStillZeroFastDropAdmitsNextFrameMovingEdgeAndPreservesSustainedHold)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HoldHysteresisStillZeroFastDropAdmitsNextFrameMovingEdgeAndPreservesSustainedHold)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();

			// Same proven textured geometry as HoldHysteresisNeedsTwoFrames: block (5, 3) matches cleanly in P
			// with moving displacement (dx=12, dy=6) and fails to match in Q (landing replaced).
			// Frame C matches P inside block (kBx, kBy), its landing block bt=(kBtX, kBtY) (both with 4-px margin),
			// and its moving landing neighborhood (contained in [76, 116) x [44, 74), touching at most 12/128 blocks,
			// ~9.4%, well below minTrustedShare = 0.25f) while setting the rest of the frame to flat 65535 luma
			// (>= 9535 codes above DejudderTexture's [8000, 56000) range) / 32768 chroma, so block (kBx, kBy) matches
			// with raw=1.0 while frame_trust < minTrustedShare triggers cut.
			constexpr int kWidth = 256, kHeight = 128;
			constexpr int kDx = 12, kDy = 6, kBx = 5, kBy = 3;
			constexpr int kBtX = (kBx * 16 + 8 + kDx) / 16; // 6: landing block for (5, 3) + (12, 6)
			constexpr int kBtY = (kBy * 16 + 8 + kDy) / 16; // 3
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame a = MakeDejudderFrame(kWidth, kHeight, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			auto landing = [kBx, kBy, kDx, kDy](int x, int y)
			{
				return x >= kBx * 16 + kDx - 4 && x < kBx * 16 + kDx + 20 &&
					y >= kBy * 16 + kDy - 4 && y < kBy * 16 + kDy + 20;
			};
			const DejudderFrame p = MakeDejudderFrame(kWidth, kHeight,
				[kDx, kDy](int x, int y) { return DejudderTexture(x - kDx, y - kDy); },
				[kDx, kDy](int x, int y, int c) { return DejudderTexture((x - kDx / 2) * 2, y - kDy, 7 + c); });
			const DejudderFrame q = MakeDejudderFrame(kWidth, kHeight,
				[&](int x, int y) { return landing(x, y) ? DejudderTexture(x, y, 33) : DejudderTexture(x - kDx, y - kDy); },
				[kDx, kDy](int x, int y, int c) { return DejudderTexture((x - kDx / 2) * 2, y - kDy, 7 + c); });
			auto inMatchRegion = [kBx, kBy, kBtX, kBtY, landing](int x, int y)
			{
				return (x >= kBx * 16 - 4 && x < (kBx + 1) * 16 + 4 &&
					y >= kBy * 16 - 4 && y < (kBy + 1) * 16 + 4) ||
					(x >= kBtX * 16 - 4 && x < (kBtX + 1) * 16 + 4 &&
						y >= kBtY * 16 - 4 && y < (kBtY + 1) * 16 + 4) ||
					landing(x, y);
			};
			const DejudderFrame c = MakeDejudderFrame(kWidth, kHeight,
				[kDx, kDy, inMatchRegion](int x, int y)
				{
					return inMatchRegion(x, y) ? DejudderTexture(x - kDx, y - kDy) : uint16_t(65535);
				},
				[kDx, kDy, inMatchRegion](int x, int y, int ch)
				{
					return inMatchRegion(x * 2, y) ? DejudderTexture((x - kDx / 2) * 2, y - kDy, 7 + ch) : uint16_t(32768);
				});

			DejudderGpuPlanes pa, pp, pq, pc;
			UploadDejudderFrame(gpu, a, pa);
			UploadDejudderFrame(gpu, p, pp);
			UploadDejudderFrame(gpu, q, pq);
			UploadDejudderFrame(gpu, c, pc);

			Dejudder::Settings settings = DejudderTestSettings();
			settings.holdHysteresis = 2;
			settings.estStillZero = true;
			settings.opticalFlow = false;
			settings.estSplit = false;
			settings.pictureArea = false;
			settings.hostReadable = true;

			auto runStep = [&](Dejudder::MotionWarp& w, const Dejudder::Planes& b) -> DejudderField {
				Assert::IsTrue(w.Estimate(pa.planes, b), ExtendedRangeGpuProbe::ToWide(w.LastError()).c_str());
				pl_gpu_finish(gpu);
				return DownloadField(gpu, w);
			};
			auto trustAt = [](const DejudderField& f, int bx, int by) -> float {
				return f.texels[(static_cast<size_t>(by) * static_cast<size_t>(f.blocksX) + static_cast<size_t>(bx)) * 4u + 2u];
			};

			// Sequence 1: StillZero (A,A -> eff=1, v=(0,0)) -> single untrusted drop (Q -> eff=0) -> moving match (P -> eff=1 immediately).
			{
				Dejudder::MotionWarp warp(fixture.Log(), gpu, settings);
				(void)runStep(warp, pa.planes);
				const DejudderField still = runStep(warp, pa.planes);
				Assert::IsTrue(trustAt(still, kBx, kBy) > 0.5f, L"precondition: block must enter StillZero trusted state after (A, A) x2");
				Assert::IsTrue(std::hypot(still.vx(kBx, kBy), still.vy(kBx, kBy)) < 0.0625f,
					L"precondition: StillZero block must carry zero vector (|v| < 1/16 px)");

				const DejudderField drop1 = runStep(warp, pq.planes);
				Assert::IsTrue(trustAt(drop1, kBx, kBy) < 0.5f,
					L"StillZero block must fast-drop eff to 0 immediately on untrusted pair Q");

				const DejudderField admit = runStep(warp, pp.planes);
				Assert::IsTrue(trustAt(admit, kBx, kBy) > 0.5f,
					L"after StillZero fast-drop, next-frame moving match P must be admitted immediately (eff=1, count=hysteresis-1)");
				Assert::IsTrue(
					std::fabs(admit.vx(kBx, kBy) - static_cast<float>(kDx)) <= 1.5f &&
					std::fabs(admit.vy(kBx, kBy) - static_cast<float>(kDy)) <= 1.5f,
					L"admitted moving block must track (12, 6) within 1.5 px");
			}

			// Sequence 2 (negative control): StillZero -> two consecutive untrusted pairs (Q, Q) -> P (held) -> P (admitted).
			{
				Dejudder::MotionWarp warpNeg(fixture.Log(), gpu, settings);
				(void)runStep(warpNeg, pa.planes);
				const DejudderField negStill = runStep(warpNeg, pa.planes);
				Assert::IsTrue(trustAt(negStill, kBx, kBy) > 0.5f, L"negative control precondition: StillZero trusted");
				Assert::IsTrue(std::hypot(negStill.vx(kBx, kBy), negStill.vy(kBx, kBy)) < 0.0625f,
					L"negative control precondition: StillZero vector");

				const DejudderField negDrop1 = runStep(warpNeg, pq.planes);
				Assert::IsTrue(trustAt(negDrop1, kBx, kBy) < 0.5f, L"negative control: first Q fast-drops eff to 0");
				const DejudderField negDrop2 = runStep(warpNeg, pq.planes);
				Assert::IsTrue(trustAt(negDrop2, kBx, kBy) < 0.5f,
					L"negative control: second consecutive Q keeps eff=0 and resets count=0");

				const DejudderField negMatch1 = runStep(warpNeg, pp.planes);
				Assert::IsTrue(trustAt(negMatch1, kBx, kBy) < 0.5f,
					L"negative control: after sustained untrusted (Q, Q), first match P must stay held (eff < 0.5)");
				const DejudderField negMatch2 = runStep(warpNeg, pp.planes);
				Assert::IsTrue(trustAt(negMatch2, kBx, kBy) > 0.5f,
					L"negative control: second consecutive match P must admit (eff=1)");
				Assert::IsTrue(
					std::fabs(negMatch2.vx(kBx, kBy) - static_cast<float>(kDx)) <= 1.5f &&
					std::fabs(negMatch2.vy(kBx, kBy) - static_cast<float>(kDy)) <= 1.5f,
					L"negative control: admitted moving block must track (12, 6) within 1.5 px");
			}

			// Sequence 3 (negative control): StillZero -> single untrusted drop (Q) -> cut (flat-different C) -> P (held) -> P (admitted).
			{
				// Precondition: with cut disabled (minTrustedShare = 0.0f) and hysteresis off, frame C must emit raw == 1.0 at (kBx, kBy).
				{
					Dejudder::Settings settingsNoCut = settings;
					settingsNoCut.holdHysteresis = 1;
					settingsNoCut.minTrustedShare = 0.0f;
					Dejudder::MotionWarp warpRawC(fixture.Log(), gpu, settingsNoCut);
					const DejudderField rawC = runStep(warpRawC, pc.planes);
					Assert::IsTrue(trustAt(rawC, kBx, kBy) > 0.5f,
						L"cut control precondition: frame C must produce raw == 1.0 at (kBx, kBy) when cut is disabled");
				}
				Dejudder::MotionWarp warpCut(fixture.Log(), gpu, settings);
				(void)runStep(warpCut, pa.planes);
				const DejudderField cutStill = runStep(warpCut, pa.planes);
				Assert::IsTrue(trustAt(cutStill, kBx, kBy) > 0.5f, L"cut control precondition: StillZero trusted");
				Assert::IsTrue(std::hypot(cutStill.vx(kBx, kBy), cutStill.vy(kBx, kBy)) < 0.0625f,
					L"cut control precondition: StillZero vector");

				const DejudderField cutDrop = runStep(warpCut, pq.planes);
				Assert::IsTrue(trustAt(cutDrop, kBx, kBy) < 0.5f, L"cut control: single Q fast-drops eff to 0");

				const DejudderField cutFrame = runStep(warpCut, pc.planes);
				Assert::IsTrue(trustAt(cutFrame, kBx, kBy) < 0.5f,
					L"cut control: frame C (matching at (kBx, kBy) with flat-different surround) must trigger cut and override raw=1.0 (eff < 0.5, count = 0)");

				const DejudderField cutMatch1 = runStep(warpCut, pp.planes);
				Assert::IsTrue(trustAt(cutMatch1, kBx, kBy) < 0.5f,
					L"cut control: cut must clear pre-armed count to 0 so first match P stays held (eff < 0.5)");
				const DejudderField cutMatch2 = runStep(warpCut, pp.planes);
				Assert::IsTrue(trustAt(cutMatch2, kBx, kBy) > 0.5f,
					L"cut control: second consecutive match P after cut must admit (eff=1)");
				Assert::IsTrue(
					std::fabs(cutMatch2.vx(kBx, kBy) - static_cast<float>(kDx)) <= 1.5f &&
					std::fabs(cutMatch2.vy(kBx, kBy) - static_cast<float>(kDy)) <= 1.5f,
					L"cut control: admitted moving block must track (12, 6) within 1.5 px");
			}

			AssertCleanLibplaceboLog(log, "HoldHysteresisStillZeroFastDropAdmitsNextFrameMovingEdgeAndPreservesSustainedHold");
		}

		// Red-green under opticalFlow + opticalFlowFbCheck + opticalFlowCostTrust + textureTolerance (0.25f):
		//   (ia) CONSISTENCY_BODY fails closed (trust < 0.5, sanitized vx == 0, vy == 0, finite stored SAD) on a block
		//        with +Inf luma in from_half (via R32F a.luma + out-of-reach forward vector emitting finite 1e4 SAD so
		//        only TEXTURE_TOL's extraFinite_ guard prevents extra_ = +Inf from wrongly certifying good == true),
		//        while a finite sibling stays trusted (> 0.5);
		//   (ib) On the same +Inf from_half input with an in-reach non-zero flow vector (fx = 4, fy = 0; bx = -4, by = 0),
		//        OF_TO_SEARCH_BODY emits non-zero f.xy and non-finite f.z (+Inf) entering CONSISTENCY_BODY, proving
		//        !fFinite_ sanitization fails closed (trust < 0.5, vx == 0, vy == 0, finite high fail SAD >= 100.0 in
		//        dst.w), while the finite sibling stays trusted (> 0.5);
		//   (ii) UploadEngineWeights CPU NaN sanitization clamps NaN flow.costWeight to 0.0f (fwd.w == 0.0f, before
		//        CONSISTENCY_BODY's fwOk_/cwOk_ shader check runs) and keeps low-texture block (4, 4) untrusted (< 0.5)
		//        even when TEXTURE_TOL is active and the block matches photometrically (SAD <= matchTolerance), while a
		//        finite costWeight == 1.0 sibling stays trusted (> 0.5).
		BEGIN_TEST_METHOD_ATTRIBUTE(ConsistencyPassFailsClosedOnNonFiniteOfWeightCostAndTextureTol)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ConsistencyPassFailsClosedOnNonFiniteOfWeightCostAndTextureTol)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			ScopedPlLogCapture logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();

			constexpr int kTestW = 256, kTestH = 128;
			constexpr int kHalfW = kTestW / 2, kHalfH = kTestH / 2;
			constexpr int kGridW = (kHalfW + 3) / 4, kGridH = (kHalfH + 3) / 4;
			constexpr int kCells = kGridW * kGridH;
			constexpr int kBadBx = 4, kBadBy = 4;
			constexpr int kSibBx = 10, kSibBy = 4;

			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(r32f, L"No sampleable R32F format");
			pl_fmt rg16 = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_LINEAR | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rg16, L"No storable RG16 format");

			const std::vector<uint16_t> neutralChroma(static_cast<size_t>(kTestW / 2) * static_cast<size_t>(kTestH) * 2u, uint16_t(32768));
			auto uploadFloatFrame = [&](const std::vector<float>& lumaData, DejudderGpuPlanes& out) {
				out.gpu = gpu;
				pl_tex_params lp{};
				lp.w = kTestW;
				lp.h = kTestH;
				lp.format = r32f;
				lp.sampleable = true;
				lp.initial_data = lumaData.data();
				out.planes.luma = pl_tex_create(gpu, &lp);
				pl_tex_params cp{};
				cp.w = kTestW / 2;
				cp.h = kTestH;
				cp.format = rg16;
				cp.sampleable = true;
				cp.host_readable = true;
				cp.initial_data = neutralChroma.data();
				out.planes.chroma = pl_tex_create(gpu, &cp);
				out.planes.chromaShiftX = 1;
				out.planes.chromaShiftY = 0;
				Assert::IsNotNull(out.planes.luma, L"failed to create R32F luma texture");
				Assert::IsNotNull(out.planes.chroma, L"failed to create RG16 chroma texture");
			};

			Dejudder::Settings s = DejudderTestSettings();
			s.opticalFlow = true;
			s.opticalFlowFbCheck = true;
			s.opticalFlowCostTrust = true;
			s.opticalFlowGlobal = false;
			s.estCandidates = false;
			s.blockTaper = false;
			s.estQpel = false;
			s.vectorSmooth = false;
			s.verifyPixels = false;
			s.estStillZero = false;
			s.estSplit = false;
			s.holdHysteresis = 1;
			s.textureTolerance = 0.25f;
			s.matchTolerance = 3.0f;
			s.consistencyPixels = 1.0f;
			s.pictureArea = false;
			s.globalPrior = false;
			s.lowRes = false;
			s.generalRates = false;
			s.referenceHeight = 0.0f;
			s.hostReadable = true;

			auto makeZeroFlow = [kHalfW, kHalfH, kGridW, kGridH, kCells]() {
				auto flow = std::make_shared<MotionAhead::Flow>();
				flow->halfW = kHalfW;
				flow->halfH = kHalfH;
				flow->gridW = kGridW;
				flow->gridH = kGridH;
				flow->forward.assign(static_cast<size_t>(kCells) * 2u, 0);
				flow->backward.assign(static_cast<size_t>(kCells) * 2u, 0);
				flow->forwardCost.assign(static_cast<size_t>(kCells), 10u);
				flow->backwardCost.assign(static_cast<size_t>(kCells), 10u);
				MotionAhead::FlowExtras(*flow);
				flow->fbError.assign(static_cast<size_t>(kCells), 0.0f);
				flow->costWeight.assign(static_cast<size_t>(flow->blocksX) * static_cast<size_t>(flow->blocksY), 1.0f);
				return flow;
			};
			auto trustAt = [](const DejudderField& f, int bx, int by) -> float {
				return f.texels[(static_cast<size_t>(by) * static_cast<size_t>(f.blocksX) + static_cast<size_t>(bx)) * 4u + 2u];
			};

			// (i) +Inf in from_half at block (4, 4) under TEXTURE_TOL.
			{
				std::vector<float> aLuma(static_cast<size_t>(kTestW) * static_cast<size_t>(kTestH), 0.5f);
				const std::vector<float> bLuma(static_cast<size_t>(kTestW) * static_cast<size_t>(kTestH), 0.5f);
				aLuma[static_cast<size_t>(kBadBy * 16 + 8) * static_cast<size_t>(kTestW) + static_cast<size_t>(kBadBx * 16 + 8)] =
					std::numeric_limits<float>::infinity();
				DejudderGpuPlanes a, b;
				uploadFloatFrame(aLuma, a);
				uploadFloatFrame(bLuma, b);

				const float flowReach = DejudderPolicy::OpticalFlowReach(
					DejudderPolicy::ScaledSearchRange(s.coarseRange, s.referenceHeight, kTestH));

				// (ia) Out-of-reach fwd vector emits finite 1e4 SAD sentinel so TEXTURE_TOL's extraFinite_ guard is exercised.
				{
					const int reachPx = static_cast<int>(std::ceil(flowReach)) + 16;
					Assert::IsTrue(reachPx > 0 && reachPx <= 1000, L"precondition: reachPx fits in S10.5 int16_t");
					auto flow = makeZeroFlow();
					for (int dy = 0; dy < 2; ++dy)
						for (int dx = 0; dx < 2; ++dx)
							flow->forward[(static_cast<size_t>(kBadBy * 2 + dy) * static_cast<size_t>(kGridW) + static_cast<size_t>(kBadBx * 2 + dx)) * 2u] =
								static_cast<int16_t>(reachPx * 32);

					Dejudder::MotionWarp warp(fixture.Log(), gpu, s);
					warp.SetExternalFlow(flow);
					Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"+Inf from_half Estimate failed");
					pl_gpu_finish(gpu);
					Assert::IsTrue(warp.OpticalFlowUsed(), L"external flow must drive Forward/Backward directly");

					const DejudderField field = DownloadField(gpu, warp);
					const DejudderField fwd = DownloadField(gpu, warp, warp.Forward());
					const size_t idxF = (static_cast<size_t>(kBadBy) * static_cast<size_t>(fwd.blocksX) + static_cast<size_t>(kBadBx)) * 4u;
					Assert::IsTrue(std::isfinite(fwd.texels[idxF + 2u]) && fwd.texels[idxF + 2u] > 9000.0f,
						L"precondition: out-of-reach forward vector emits finite 1e4 SAD so only TEXTURE_TOL extra_=+Inf can pass");
					Assert::IsTrue(trustAt(field, kBadBx, kBadBy) < 0.5f,
						L"+Inf luma in from_half under TEXTURE_TOL must fail closed (trust < 0.5)");
					const size_t idxOut = (static_cast<size_t>(kBadBy) * static_cast<size_t>(field.blocksX) + static_cast<size_t>(kBadBx)) * 4u;
					Assert::IsTrue(field.vx(kBadBx, kBadBy) == 0.0f && field.vy(kBadBx, kBadBy) == 0.0f,
						L"+Inf luma in from_half must emit sanitized zero vector (vx == 0.0, vy == 0.0)");
					Assert::IsTrue(std::isfinite(field.texels[idxOut + 3u]),
						L"+Inf luma in from_half must emit finite stored SAD in dst.w");
					Assert::IsTrue(trustAt(field, kSibBx, kSibBy) > 0.5f,
						L"negative control: clean finite sibling block must remain trusted (trust > 0.5)");
				}

				// (ib) In-reach non-zero flow vector (fx = 4, fy = 0; bx = -4, by = 0 at bt = (5, 4)) on the same +Inf from_half input:
				//      OF_TO_SEARCH_BODY emits non-zero f.xy and non-finite f.z (+Inf) entering CONSISTENCY_BODY,
				//      exercising !fFinite_ sanitization (zero vector + finite high fail SAD 1e4).
				{
					Assert::IsTrue(flowReach > 4.0f, L"precondition: in-reach vector (4, 0) must lie strictly inside OpticalFlowReach");
					auto flowSan = makeZeroFlow();
					// CONSISTENCY_BODY lands at bt = floor((b*8 + 4 + f.xy) / 8) = (kBadBx + 1, kBadBy) for f = (4, 0); write backward = (-4, 0) there so consistent == true isolates !fFinite_.
					constexpr int kBtX = kBadBx + 1, kBtY = kBadBy;
					Assert::IsTrue(kBtX < (kTestW / 16) && kBtY < (kTestH / 16), L"precondition: landing block bt is in bounds");
					for (int dy = 0; dy < 2; ++dy)
						for (int dx = 0; dx < 2; ++dx)
						{
							const size_t fwdIdx = (static_cast<size_t>(kBadBy * 2 + dy) * static_cast<size_t>(kGridW) + static_cast<size_t>(kBadBx * 2 + dx)) * 2u;
							flowSan->forward[fwdIdx] = static_cast<int16_t>(4 * 32);
							flowSan->forward[fwdIdx + 1u] = 0;
							const size_t bwdIdx = (static_cast<size_t>(kBtY * 2 + dy) * static_cast<size_t>(kGridW) + static_cast<size_t>(kBtX * 2 + dx)) * 2u;
							flowSan->backward[bwdIdx] = static_cast<int16_t>(-4 * 32);
							flowSan->backward[bwdIdx + 1u] = 0;
						}

					Dejudder::MotionWarp warpSan(fixture.Log(), gpu, s);
					warpSan.SetExternalFlow(flowSan);
					Assert::IsTrue(warpSan.Estimate(a.planes, b.planes), L"+Inf from_half in-reach Estimate failed");
					pl_gpu_finish(gpu);
					Assert::IsTrue(warpSan.OpticalFlowUsed(), L"external flow must drive Forward/Backward directly");

					const DejudderField fieldSan = DownloadField(gpu, warpSan);
					const DejudderField fwdSan = DownloadField(gpu, warpSan, warpSan.Forward());
					const size_t idxF = (static_cast<size_t>(kBadBy) * static_cast<size_t>(fwdSan.blocksX) + static_cast<size_t>(kBadBx)) * 4u;
					Assert::IsTrue(std::fabs(fwdSan.vx(kBadBx, kBadBy)) > 0.5f && !std::isfinite(fwdSan.texels[idxF + 2u]),
						L"precondition: in-reach vector with +Inf from_half emits non-zero f.xy and non-finite f.z entering CONSISTENCY_BODY");
					Assert::IsTrue(trustAt(fieldSan, kBadBx, kBadBy) < 0.5f,
						L"+Inf f.z with non-zero f.xy must fail closed in CONSISTENCY_BODY (trust < 0.5)");
					const size_t idxOut = (static_cast<size_t>(kBadBy) * static_cast<size_t>(fieldSan.blocksX) + static_cast<size_t>(kBadBx)) * 4u;
					Assert::IsTrue(fieldSan.vx(kBadBx, kBadBy) == 0.0f && fieldSan.vy(kBadBx, kBadBy) == 0.0f,
						L"CONSISTENCY_BODY !fFinite_ sanitization must emit zero vector (vx == 0.0, vy == 0.0)");
					Assert::IsTrue(std::isfinite(fieldSan.texels[idxOut + 3u]) && fieldSan.texels[idxOut + 3u] >= 100.0f,
						L"CONSISTENCY_BODY !fFinite_ sanitization must emit finite high fail SAD (>= 100.0, sentinel 1e4) in dst.w");
					Assert::IsTrue(trustAt(fieldSan, kSibBx, kSibBy) > 0.5f,
						L"negative control: clean finite sibling block must remain trusted (trust > 0.5)");
				}
			}

			// (ii) UploadEngineWeights CPU NaN sanitization clamps NaN flow.costWeight to 0.0f (fwd.w == 0.0f)
			//      before CONSISTENCY_BODY runs, keeping low-texture block (4, 4) untrusted even with TEXTURE_TOL
			//      active and photometric match (SAD <= matchTolerance).
			{
				std::vector<float> aLuma(static_cast<size_t>(kTestW) * static_cast<size_t>(kTestH), 0.5f);
				for (int y = 0; y < kTestH; ++y)
					for (int x = 0; x < kTestW; ++x)
						aLuma[static_cast<size_t>(y) * static_cast<size_t>(kTestW) + static_cast<size_t>(x)] =
							((x / 2) & 1) ? 0.51f : 0.50f;
				DejudderGpuPlanes a, b;
				uploadFloatFrame(aLuma, a);
				uploadFloatFrame(aLuma, b);

				auto flow = makeZeroFlow();
				flow->costWeight[static_cast<size_t>(kBadBy) * static_cast<size_t>(flow->blocksX) + static_cast<size_t>(kBadBx)] =
					std::numeric_limits<float>::quiet_NaN();

				Dejudder::MotionWarp warp(fixture.Log(), gpu, s);
				warp.SetExternalFlow(flow);
				Assert::IsTrue(warp.Estimate(a.planes, b.planes), L"NaN costWeight Estimate failed");
				pl_gpu_finish(gpu);
				Assert::IsTrue(warp.OpticalFlowUsed(), L"external flow must drive Forward/Backward directly");

				const DejudderField field = DownloadField(gpu, warp);
				const DejudderField fwd = DownloadField(gpu, warp, warp.Forward());
				const size_t idxF = (static_cast<size_t>(kBadBy) * static_cast<size_t>(fwd.blocksX) + static_cast<size_t>(kBadBx)) * 4u;
				Assert::IsTrue(fwd.texels[idxF + 2u] <= s.matchTolerance,
					L"precondition: block matches photometrically (raw SAD <= matchTolerance)");
				Assert::AreEqual(0.0f, fwd.texels[idxF + 3u], 1e-4f,
					L"UploadEngineWeights must clamp NaN flow.costWeight to 0.0f (fwd.w == 0.0f) on CPU upload");
				Assert::IsTrue(trustAt(field, kBadBx, kBadBy) < 0.5f,
					L"clamped NaN flow.costWeight (fwd.w == 0.0f) must keep low-texture block untrusted (trust < 0.5)");
				Assert::IsTrue(trustAt(field, kSibBx, kSibBy) > 0.5f,
					L"negative control: finite costWeight==1.0 sibling block must remain trusted (trust > 0.5)");
			}

			AssertCleanLibplaceboLog(log, "ConsistencyPassFailsClosedOnNonFiniteOfWeightCostAndTextureTol");
		}
	};
}
