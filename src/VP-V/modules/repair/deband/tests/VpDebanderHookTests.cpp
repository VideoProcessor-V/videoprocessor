// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V GPU hook tests (moved out of Bill's LibplaceboLutParserTests.cpp; test names unchanged).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/support/DispatchPassCensus.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/tests/support/DebandSharedProductsRig.h>
#include <VP-V/modules/colour/VpvRenderParameters.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/regions/BusyEdge.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/repair/grain_split/BandMemo.h>
#include <VP-V/modules/repair/grain_split/BandMemoFill.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/core/vprenderer/GrainPreserve.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

#include <cmath>
#include <cstring>
#include <random>
#include <thread>
#include <utility>
#include <vector>

namespace VideoProcessorTest
{
	// Pure-CPU strength snapping unit tests (moved out of GpuWarp VpDebanderHookTests per RP-12).
	TEST_CLASS(VpDebanderStrengthTests)
	{
	public:
		TEST_METHOD(VpDebanderStrengthSnapsOccupancyReadingToContentLevels)
		{
			// Hunt 2 sweep: the occupancy reading puts 8-bit-in-10 at ~8.8; the snapped step is the real 4 codes.
			Assert::AreEqual(6.0, VpDebander::Strength(8.8, 10, 1.0, true, true), 1e-9, L"8.8-bit reading: the 8-bit step (6 codes)");
			Assert::IsTrue(VpDebander::Strength(8.8, 10, 1.0, true, false) < 4.0, L"unsnapped, the threshold falls below the 4-code step (the fault)");
			Assert::AreEqual(6.0, VpDebander::Strength(8.0, 10, 1.0, true, true), 1e-9, L"exact 8-bit unchanged");
			Assert::AreEqual(0.0, VpDebander::Strength(9.6, 10, 1.0, true, true), L"true 10-bit with grain (9.6) is not debanded");
		}
		BEGIN_TEST_METHOD_ATTRIBUTE(DebandRejectsNonFiniteAndOutOfBoundsInputs)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DebandRejectsNonFiniteAndOutOfBoundsInputs)
		{
			const double qn = std::nan(""), inf = HUGE_VAL;
			for (double b : { qn, inf, -inf }) Assert::AreEqual(0.0, VpDebander::Strength(b, 10, 0.0, true, true));
			for (int d : { -8, 0, 17, 99 }) Assert::AreEqual(0.0, VpDebander::Strength(8.0, d, 0.0, true, false));
			Assert::AreEqual(0.0, VpDebander::Strength(10.0, 10, qn, true, false));
			Assert::AreEqual(6.0, VpDebander::Strength(8.0, 10, -inf, true, false), 1e-9);
			pl_gpu_t g{}; int dt = 0; pl_dispatch dp = reinterpret_cast<pl_dispatch>(&dt);
			pl_frame s{}, o{}; s.num_planes = 1; VpDebander::Module m; VpDebander::Params p;
			for (double t : { qn, inf, -inf, -1.0, 0.0 }) { p.thresholdCodes = t; Assert::IsFalse(m.Apply(&g, dp, s, p, o)); }
			Assert::AreEqual(0ull, m.Failures());
			p.thresholdCodes = 6.0; s.num_planes = PL_MAX_PLANES + 1;
			Assert::IsFalse(m.Apply(&g, dp, s, p, o));
			Assert::IsTrue(m.Failures() == 1ull && m.LastApplyFailed());
		}
	};

	TEST_CLASS(VpDebanderHookTests)
	{
	public:

		TEST_METHOD(VpDebanderSmoothsBandsKeepsTextureAndHoldsAlongTheVectors)
		{
			// Stage 12 §2b / §2d (owner 2026-10-15: any low-bitrate source,
			// vector-informed). 10-bit codes in a P010-style r16 plane.
			Assert::AreEqual(0.0, VpDebander::Strength(10.0, 10, 1.0, true), L"true 10-bit, clean: nothing to deband");
			Assert::AreEqual(6.0, VpDebander::Strength(8.0, 10, 1.0, true), 1e-9, L"8-bit in 10: 1.5 x the 4-code step");
			Assert::IsTrue(VpDebander::Strength(10.0, 10, 0.2, true) > 6.0, L"low bitrate quality raises it");
			Assert::AreEqual(0.0, VpDebander::Strength(10.0, 10, 0.2, false), L"low_bitrate_handling off: quality ignored");

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			const int W = 512, H = 256;
			auto upload = [&](const std::vector<int>& codes) {
				std::vector<uint16_t> data(codes.size());
				for (size_t i = 0; i < codes.size(); ++i) data[i] = static_cast<uint16_t>((std::min)(1023, (std::max)(0, codes[i])) << 6);
				pl_tex_params p{};
				p.w = W; p.h = H; p.format = pl_find_named_fmt(gpu, "r16"); p.sampleable = true; p.initial_data = data.data();
				return pl_tex_create(gpu, &p);
			};
			auto readback = [&](pl_tex tex) {
				pl_tex_params rp{};
				rp.w = W; rp.h = H; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				pl_tex readable = pl_tex_create(gpu, &rp);
				pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable;
				pl_tex_blit(gpu, &bp);
				std::vector<double> v(static_cast<size_t>(W) * H);
				if (readable->params.format->type == PL_FMT_FLOAT)
				{
					std::vector<uint16_t> half(v.size());
					pl_tex_transfer_params d{}; d.tex = readable; d.ptr = half.data();
					Assert::IsTrue(pl_tex_download(gpu, &d));
					for (size_t i = 0; i < v.size(); ++i) v[i] = HalfBits(half[i]) * 65535.0 / 64.0;
				}
				else
				{
					std::vector<uint16_t> raw(v.size());
					pl_tex_transfer_params d{}; d.tex = readable; d.ptr = raw.data();
					Assert::IsTrue(pl_tex_download(gpu, &d));
					for (size_t i = 0; i < v.size(); ++i) v[i] = raw[i] / 64.0;   // back to 10-bit codes
				}
				pl_tex_destroy(gpu, &readable);
				return v;
			};
			auto frameOf = [&](pl_tex tex) {
				pl_frame f{};
				f.num_planes = 1;
				f.planes[0].texture = tex; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709; f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16; f.repr.bits.color_depth = 10; f.repr.bits.bit_shift = 6;
				f.color = pl_color_space_bt709;
				return f;
			};
			// A shallow 8-bit ramp in the 10-bit signal (a sky): 4-code steps every 32 px.
			std::vector<int> ramp(static_cast<size_t>(W) * H), texture(ramp.size());
			std::mt19937 rng(9);
			std::normal_distribution<double> noise(0.0, 12.0);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					ramp[static_cast<size_t>(y) * W + x] = 4 * (100 + x / 32);
					texture[static_cast<size_t>(y) * W + x] = static_cast<int>(std::lround(500 + noise(rng)));
				}
			VpDebander::Params params;
			params.thresholdCodes = VpDebander::Strength(8.0, 10, 1.0, true);
			params.colorDepth = 10;
			params.radiusScale = 1080.0 / H;   // 16 px at this picture's 'height' scale
			params.grainGuard = false;   // written for the 2026-10-16 debander (the guard is the default since the integration)
			VpDebander::Module deband;
			pl_tex rampTex = upload(ramp), texTex = upload(texture);
			pl_frame out{};
			Assert::IsTrue(deband.Apply(gpu, dispatch, frameOf(rampTex), params, out), ExtendedRangeGpuProbe::ToWide(deband.LastError()).c_str());
			const std::vector<double> smoothed = readback(out.planes[0].texture);
			// Visible banding: how far the column means depart from a straight
			// ramp (least-squares line); a 4-code staircase is ~1.15 codes RMS.
			auto staircase = [&](auto at) {
				std::vector<double> col;
				for (int x = 80; x < W - 80; ++x)
				{
					double m = 0;
					for (int y = 40; y < H - 40; ++y) m += at(static_cast<size_t>(y) * W + x);
					col.push_back(m / (H - 80));
				}
				double sx = 0, sy = 0, sxx = 0, sxy = 0;
				const double k = static_cast<double>(col.size());
				for (size_t i = 0; i < col.size(); ++i) { sx += i; sy += col[i]; sxx += double(i) * i; sxy += i * col[i]; }
				const double b = (k * sxy - sx * sy) / (k * sxx - sx * sx), a = (sy - b * sx) / k;
				double e = 0;
				for (size_t i = 0; i < col.size(); ++i) e += (col[i] - a - b * i) * (col[i] - a - b * i);
				return std::sqrt(e / k);
			};
			const double stepIn = staircase([&](size_t i) { return static_cast<double>(ramp[i]); });
			const double stepOut = staircase([&](size_t i) { return smoothed[i]; });
			double meanIn = 0, meanOut = 0;
			for (int y = 40; y < H - 40; ++y)
				for (int x = 80; x < W - 80; ++x) { const size_t i = static_cast<size_t>(y) * W + x; meanIn += ramp[i]; meanOut += smoothed[i]; }
			const double n = static_cast<double>((H - 80) * (W - 160));
			// Texture: the same pass on noise keeps its variance.
			Assert::IsTrue(deband.Apply(gpu, dispatch, frameOf(texTex), params, out, 1));
			const std::vector<double> tex = readback(out.planes[0].texture);
			double varIn = 0, varOut = 0;
			for (size_t i = 0; i < tex.size(); ++i) { varIn += (texture[i] - 500.0) * (texture[i] - 500.0); varOut += (tex[i] - 500.0) * (tex[i] - 500.0); }
			char line[220];
			snprintf(line, sizeof(line), "deband: banding (RMS off a straight ramp) %.2f -> %.2f codes, mean %.3f -> %.3f; texture variance kept %.1f%%\n",
				stepIn, stepOut, meanIn / n, meanOut / n, 100.0 * varOut / varIn);
			Logger::WriteMessage(line);
			Assert::IsTrue(stepOut < 0.5 * stepIn, L"banding at least halved");
			Assert::AreEqual(meanIn / n, meanOut / n, 0.25, L"the level kept");
			Assert::IsTrue(varOut > 0.9 * varIn, L"texture kept");

			// Vectors: a field (one texel per 16 px block: vx, vy, trust, error)
			// moving the content 64 px right. Frame 1: left half banded (blurred,
			// w = 1), right half texture (w = 0). Frame 2: all texture. Held, the
			// columns the banded half moved into keep blurring partly; beyond the
			// motion, nothing is blurred.
			std::vector<float> fieldData(static_cast<size_t>(W / 16) * (H / 16) * 4);
			for (size_t i = 0; i < fieldData.size(); i += 4) { fieldData[i] = 64.0f; fieldData[i + 1] = 0.0f; fieldData[i + 2] = 1.0f; fieldData[i + 3] = 0.0f; }
			pl_tex_params fp{};
			fp.w = W / 16; fp.h = H / 16; fp.format = pl_find_named_fmt(gpu, "rgba32f"); fp.sampleable = true; fp.initial_data = fieldData.data();
			pl_tex field = pl_tex_create(gpu, &fp);
			Assert::IsNotNull(field, L"field texture");
			std::vector<int> half(ramp.size());
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					half[static_cast<size_t>(y) * W + x] = x < W / 2 ? ramp[static_cast<size_t>(y) * W + x] : texture[static_cast<size_t>(y) * W + x];
			pl_tex halfTex = upload(half);
			auto blurredShare = [&](const std::vector<double>& o, int x0, int x1) {
				double sum = 0; int count = 0;
				for (int y = 40; y < H - 40; ++y)
					for (int x = x0; x < x1; ++x) { const size_t i = static_cast<size_t>(y) * W + x; sum += std::fabs(o[i] - texture[i]); ++count; }
				return sum / count;
			};
			double heldMoved = 0, heldBeyond = 0, frameMoved = 0, frameBeyond = 0;
			for (int held = 0; held < 2; ++held)
			{
				VpDebander::Module m;
				VpDebander::Params p = params;
				p.field = held ? field : nullptr;
				p.sequence = 10;
				Assert::IsTrue(m.Apply(gpu, dispatch, frameOf(halfTex), p, out));
				p.sequence = 11;
				Assert::IsTrue(m.Apply(gpu, dispatch, frameOf(texTex), p, out));
				const std::vector<double> o = readback(out.planes[0].texture);
				// Columns whose previous position (64 px left) was the banded half's
				// interior (fully blurred there), and columns whose previous position
				// was texture.
				const double moved = blurredShare(o, 80, W / 2 - 80), beyond = blurredShare(o, W / 2 + 160, W - 16);
				std::string profile = held ? "held profile:" : "per-frame profile:";
				for (int x0 = 0; x0 < W; x0 += 32)
				{
					char cell[16];
					snprintf(cell, sizeof(cell), " %.2f", blurredShare(o, x0, x0 + 32));
					profile += cell;
				}
				Logger::WriteMessage((profile + "\n").c_str());
				snprintf(line, sizeof(line), "%s: change where the banded half was %.2f codes, where texture was %.2f; held frames %llu\n",
					held ? "held along the vectors" : "per frame (no vectors)", moved, beyond, m.HeldFrames());
				Logger::WriteMessage(line);
				if (held)
				{
					Assert::AreEqual(1ull, m.HeldFrames());
					heldMoved = moved;
					heldBeyond = beyond;
				}
				else
				{
					Assert::AreEqual(0ull, m.HeldFrames());
					Assert::IsTrue(moved < 1.0 && beyond < 1.0, L"without vectors: per-frame decisions (texture almost untouched)");
					frameMoved = moved;
					frameBeyond = beyond;
				}
				m.Release(gpu);
			}
			// Held, the weights follow the motion: more blur (inside this frame's
			// blur band) where the banded area was, less where texture was; never
			// more blur on texture than this frame's own decisions give.
			Assert::IsTrue(heldMoved > 1.5 * heldBeyond, L"the blur weight followed the motion");
			Assert::IsTrue(heldMoved > frameMoved, L"steadier blur where the banded area was");
			Assert::IsTrue(heldBeyond <= 1.05 * frameBeyond + 0.02, L"held never blurs texture more than this frame does");
			pl_tex_destroy(gpu, &rampTex); pl_tex_destroy(gpu, &texTex); pl_tex_destroy(gpu, &halfTex); pl_tex_destroy(gpu, &field);
			deband.Release(gpu);
			pl_dispatch_destroy(&dispatch);
		}

		TEST_METHOD(VpDebanderKeepsGrainWithoutVectors)
		{
			// deband_vp_grain_guard: without vectors, grain of 0.5 8-bit code (2 10-bit codes) and
			// more keeps 0.95x or more at the 8-bit-in-10 threshold (6 codes) and at the low-bitrate
			// maximum (12 codes); a banded ramp is debanded as before (within a code); off is the
			// never-switched module's output byte for byte (0.5-0.6x of the grain).
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			const int W = 256, H = 128, margin = 24;
			auto upload = [&](const std::vector<int>& codes) {
				std::vector<uint16_t> data(codes.size());
				for (size_t i = 0; i < codes.size(); ++i) data[i] = static_cast<uint16_t>((std::min)(1023, (std::max)(0, codes[i])) << 6);
				pl_tex_params p{};
				p.w = W; p.h = H; p.format = pl_find_named_fmt(gpu, "r16"); p.sampleable = true; p.initial_data = data.data();
				return pl_tex_create(gpu, &p);
			};
			auto readback = [&](pl_tex tex) {
				pl_tex_params rp{};
				rp.w = W; rp.h = H; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				pl_tex readable = pl_tex_create(gpu, &rp);
				pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable;
				pl_tex_blit(gpu, &bp);
				std::vector<uint16_t> raw(static_cast<size_t>(W) * H);
				pl_tex_transfer_params d{}; d.tex = readable; d.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				pl_tex_destroy(gpu, &readable);
				return raw;
			};
			auto toCodes = [&](const std::vector<uint16_t>& raw) {
				GrainModel::Image g(W, H);
				for (size_t i = 0; i < raw.size(); ++i) g.v[i] = raw[i] / 64.0;
				return g;
			};
			auto frameOf = [&](pl_tex tex) {
				pl_frame f{};
				f.num_planes = 1;
				f.planes[0].texture = tex; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709; f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16; f.repr.bits.color_depth = 10; f.repr.bits.bit_shift = 6;
				f.color = pl_color_space_bt709;
				return f;
			};
			GrainModel::Image ramp(W, H);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					ramp.at(x, y) = 400.0 + 0.28 * x + 0.12 * y;   // 10-bit codes
			for (double threshold : { VpDebander::Strength(8.0, 10, 1.0, true), VpDebander::Strength(8.0, 10, 0.0, true) })
				for (bool soft : { false, true })
					for (double sigma8 : { 0.5, 1.0, 2.0, 4.0 })
					{
						std::mt19937 rng(61u + static_cast<unsigned>(sigma8 * 4) + (soft ? 100u : 0u));
						const GrainModel::Image g = GrainModel::Grain(W, H, sigma8 * 4.0, soft, rng);   // 10-bit codes
						std::vector<int> codes(static_cast<size_t>(W) * H);
						for (size_t i = 0; i < codes.size(); ++i) codes[i] = static_cast<int>(std::lround(ramp.v[i] + g.v[i]));
						pl_tex tex = upload(codes);
						GrainModel::Image input(W, H);
						for (size_t i = 0; i < codes.size(); ++i) input.v[i] = codes[i];
						const double source = GrainModel::Rms(input - ramp, margin);
						VpDebander::Params params;
						params.thresholdCodes = threshold;
						params.colorDepth = 10;
						params.radiusScale = 1080.0 / H;
						params.grainGuard = false;   // "never": the 2026-10-16 debander (the guard is the struct default since the integration)
						VpDebander::Module never, guarded, legacy;
						pl_frame outNever{}, outGuard{}, outLegacy{};
						Assert::IsTrue(never.Apply(gpu, dispatch, frameOf(tex), params, outNever), ExtendedRangeGpuProbe::ToWide(never.LastError()).c_str());
						VpDebander::Params on = params;
						on.grainGuard = true;
						on.grainSplit = false;   // the spatial-share veto (VpDebanderGrainSplitDebandsNoisyBands: the split)
						Assert::IsTrue(guarded.Apply(gpu, dispatch, frameOf(tex), on, outGuard), ExtendedRangeGpuProbe::ToWide(guarded.LastError()).c_str());
						VpDebander::Params off = params;
						off.grainGuard = false;
						// DB-9 (P-REPAIR): "legacy" is SWITCHED - the guard on for a frame first, then off - so "off = the never-switched
						// module byte for byte" compares two different histories (it compared two identical configurations before).
						pl_frame outSwitchedOn{};
						Assert::IsTrue(legacy.Apply(gpu, dispatch, frameOf(tex), on, outSwitchedOn), ExtendedRangeGpuProbe::ToWide(legacy.LastError()).c_str());
						Assert::IsTrue(legacy.Apply(gpu, dispatch, frameOf(tex), off, outLegacy), ExtendedRangeGpuProbe::ToWide(legacy.LastError()).c_str());
						const std::vector<uint16_t> rawNever = readback(outNever.planes[0].texture);
						const std::vector<uint16_t> rawLegacy = readback(outLegacy.planes[0].texture);
						const std::vector<uint16_t> rawGuard = readback(outGuard.planes[0].texture);
						const double rg = GrainModel::Rms(toCodes(rawGuard) - ramp, margin) / source;
						const double rl = GrainModel::Rms(toCodes(rawLegacy) - ramp, margin) / source;
						char text[160];
						snprintf(text, sizeof(text), "%s grain %.1f codes, threshold %.0f: guard %.3f legacy %.3f", soft ? "soft" : "white", sigma8,
							threshold, rg, rl);
						Logger::WriteMessage(text);
						const std::wstring wtext(text, text + strlen(text));
						Assert::IsTrue(rawLegacy == rawNever, (L"off: the never-switched module byte for byte after a guarded frame; " + wtext).c_str());
						// Control: the byte-for-byte comparison can fail - the guarded output differs from the off reference where the
						// guard acts (0.5-code grain: the plain debander thins it, the guard keeps it).
						if (sigma8 == 0.5)
							Assert::IsFalse(rawGuard == rawNever, (L"control: guard on differs from the off reference; " + wtext).c_str());
						Assert::IsTrue(rg > 0.95 && rg < 1.05, wtext.c_str());
						if (sigma8 == 0.5) Assert::IsTrue(rl < 0.8, wtext.c_str());
						pl_tex_destroy(gpu, &tex);
						never.Release(gpu); guarded.Release(gpu); legacy.Release(gpu);
					}
			// A banded ramp (8-bit steps in the 10-bit signal): debanded with the guard as without.
			{
				std::vector<int> banded(static_cast<size_t>(W) * H);
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
						banded[static_cast<size_t>(y) * W + x] = 4 * (100 + x / 24);
				pl_tex tex = upload(banded);
				VpDebander::Params params;
				params.thresholdCodes = VpDebander::Strength(8.0, 10, 1.0, true);
				params.colorDepth = 10;
				params.radiusScale = 1080.0 / H;
				params.grainGuard = false;   // without the guard (the struct default since the integration is on)
				VpDebander::Params on = params;
				on.grainGuard = true;
				on.grainSplit = false;   // the spatial-share veto
				VpDebander::Module a, b;
				pl_frame oa{}, ob{};
				Assert::IsTrue(a.Apply(gpu, dispatch, frameOf(tex), params, oa));
				Assert::IsTrue(b.Apply(gpu, dispatch, frameOf(tex), on, ob));
				const std::vector<uint16_t> ra = readback(oa.planes[0].texture), rb = readback(ob.planes[0].texture);
				int worst = 0, changed = 0;
				for (size_t i = 0; i < ra.size(); ++i)
				{
					worst = (std::max)(worst, std::abs(int(ra[i]) - int(rb[i])) / 64);
					changed += ra[i] != static_cast<uint16_t>(banded[i] << 6);
				}
				Assert::IsTrue(worst <= 1, L"bands debanded with the guard as without (within a code)");
				Assert::IsTrue(changed > static_cast<int>(ra.size()) / 4, L"the bands are debanded");
				a.Release(gpu); b.Release(gpu);
				pl_tex_destroy(gpu, &tex);
			}
			pl_dispatch_destroy(&dispatch);
		}

		TEST_METHOD(VpDebanderGrainSplitDebandsNoisyBands)
		{
			// deband_vp_grain_guard on = the grain split (hunt 2 07-scaling H1): the shader follows
			// the CPU model (GrainModel::DebandSplit) within a code on 99 % of the pixels; grain of
			// 0.5-4 8-bit codes keeps 0.95-1.05x; 8-bit bands 16 px wide with 2 codes of noise
			// lose 70 % or more of their fundamental (the spatial-share veto: under 30 %) and
			// pass the noise at 0.95x or more. radiusScale 2 = a 2160-line source (grain scale 1,
			// radius 32 px).
			// CF-D A: the split runs on the SHARED products only. Each run supplies them (DebandSharedProductsRig.h): the low band from
			// the GPU kBandMemo owner (the same BandMemo taps the deleted SplitLowBand used, over the exact 2 x 2 half plane) and the
			// tensor from the P11 owner (full-plane sized key). The bars and the CPU model are unchanged (the split law is the subject).
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			const int W = 256, H = 128, margin = 24;
			const double radius = 32.0;
			auto upload = [&](const GrainModel::Image& codes) {
				std::vector<uint16_t> data(codes.v.size());
				for (size_t i = 0; i < codes.v.size(); ++i) data[i] = static_cast<uint16_t>((std::min)(1023L, (std::max)(0L, std::lround(codes.v[i]))) << 6);
				pl_tex_params p{};
				p.w = W; p.h = H; p.format = pl_find_named_fmt(gpu, "r16"); p.sampleable = true; p.initial_data = data.data();
				return pl_tex_create(gpu, &p);
			};
			auto readCodes = [&](pl_tex tex) {
				pl_tex_params rp{};
				rp.w = W; rp.h = H; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				pl_tex readable = pl_tex_create(gpu, &rp);
				pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable;
				pl_tex_blit(gpu, &bp);
				std::vector<uint16_t> raw(static_cast<size_t>(W) * H);
				pl_tex_transfer_params d{}; d.tex = readable; d.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				pl_tex_destroy(gpu, &readable);
				GrainModel::Image g(W, H);
				for (size_t i = 0; i < raw.size(); ++i) g.v[i] = raw[i] / 64.0;
				return g;
			};
			auto frameOf = [&](pl_tex tex) {
				pl_frame f{};
				f.num_planes = 1;
				f.planes[0].texture = tex; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709; f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16; f.repr.bits.color_depth = 10; f.repr.bits.bit_shift = 6;
				f.color = pl_color_space_bt709;
				return f;
			};
			auto run = [&](const GrainModel::Image& img, double threshold, bool split) {
				pl_tex tex = upload(img);
				std::vector<int> codes(img.v.size());
				for (size_t i = 0; i < codes.size(); ++i)
					codes[i] = static_cast<int>((std::min)(1023L, (std::max)(0L, std::lround(img.v[i]))));
				VpvTestSupport::DebandSharedProducts products(gpu, VpvTestSupport::DebandSharedProducts::kBandMemo
					| VpvTestSupport::DebandSharedProducts::kP11, W, H);
				products.Offer(1u, frameOf(tex), &codes);
				VpDebander::Params params;
				params.thresholdCodes = threshold;
				params.colorDepth = 10;
				params.radiusScale = 2.0;
				params.grainGuard = true;
				params.grainSplit = split;
				params.memo = products.Memo();
				params.sequence = 1u;
				VpDebander::Module module;
				pl_frame out{};
				Assert::IsTrue(module.Apply(gpu, dispatch, frameOf(tex), params, out), ExtendedRangeGpuProbe::ToWide(module.LastError()).c_str());
				if (split)
				{
					Assert::IsTrue(VpvTestSupport::PauseReason(module).empty(),
						ExtendedRangeGpuProbe::ToWide("the split ran on the shared products: " + VpvTestSupport::PauseReason(module)).c_str());
					Assert::AreEqual(1ull, module.BandMemoHits(), L"the low band is the shared kBandMemo");
				}
				const GrainModel::Image result = readCodes(out.planes[0].texture);
				module.Release(gpu);
				pl_tex_destroy(gpu, &tex);
				return result;
			};
			auto matchesModel = [&](const GrainModel::Image& gpuOut, const GrainModel::Image& img, double threshold, const char* label) {
				const GrainModel::Image cpu = GrainModel::DebandSplit(img, threshold, radius);
				int off = 0;
				for (size_t i = 0; i < cpu.v.size(); ++i)
					off += std::fabs(gpuOut.v[i] - cpu.v[i]) > 1.0 ? 1 : 0;
				char text[160];
				snprintf(text, sizeof(text), "%s: %d of %d pixels more than a code from the CPU model", label, off, static_cast<int>(cpu.v.size()));
				Logger::WriteMessage(text);
				Assert::IsTrue(off * 100 <= static_cast<int>(cpu.v.size()), std::wstring(text, text + strlen(text)).c_str());
			};
			GrainModel::Image ramp(W, H);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					ramp.at(x, y) = 400.0 + 0.28 * x + 0.12 * y;
			for (double threshold : { VpDebander::Strength(8.0, 10, 1.0, true), VpDebander::Strength(8.0, 10, 0.0, true) })
				for (bool soft : { false, true })
					for (double sigma8 : { 0.5, 1.0, 2.0, 4.0 })
					{
						std::mt19937 rng(61u + static_cast<unsigned>(sigma8 * 4) + (soft ? 100u : 0u));
						const GrainModel::Image g = GrainModel::Grain(W, H, sigma8 * 4.0, soft, rng);
						GrainModel::Image img(W, H);
						for (size_t i = 0; i < img.v.size(); ++i) img.v[i] = static_cast<double>(std::lround(ramp.v[i] + g.v[i]));
						const GrainModel::Image out = run(img, threshold, true);
						const double kept = GrainModel::Rms(out - ramp, margin) / GrainModel::Rms(img - ramp, margin);
						char text[160];
						snprintf(text, sizeof(text), "%s grain %.1f codes, threshold %.0f: split %.3f", soft ? "soft" : "white", sigma8, threshold, kept);
						Logger::WriteMessage(text);
						Assert::IsTrue(kept > 0.95 && kept < 1.05, std::wstring(text, text + strlen(text)).c_str());
						if (sigma8 == 1.0) matchesModel(out, img, threshold, text);
					}
			// Noisy bands: 8-bit steps every 16 px, white noise of 2 10-bit codes.
			{
				const double threshold = VpDebander::Strength(8.0, 10, 0.0, true);
				GrainModel::Image bandRamp(W, H), bands(W, H), noise(W, H);
				std::mt19937 rng(4242u);
				const GrainModel::Image g = GrainModel::Grain(W, H, 2.0, false, rng);
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						bandRamp.at(x, y) = 400.0 + 4.0 * x / 16.0;
						bands.at(x, y) = 4.0 * std::round(bandRamp.at(x, y) / 4.0);
						noise.at(x, y) = std::round(g.at(x, y));
					}
				const GrainModel::Image img = bands + noise;
				auto fundamental = [&](const GrainModel::Image& err) {
					double re = 0.0, im = 0.0;
					int n = 0;
					for (int y = margin; y < H - margin; ++y)
						for (int x = margin; x < W - margin; ++x)
						{
							re += err.at(x, y) * std::cos(6.283185307179586 * x / 16.0);
							im -= err.at(x, y) * std::sin(6.283185307179586 * x / 16.0);
							++n;
						}
					return 2.0 * std::hypot(re, im) / n;
				};
				const GrainModel::Image split = run(img, threshold, true), veto = run(img, threshold, false), clean = run(bands, threshold, true);
				const double before = fundamental(img - bandRamp);
				const double kept = fundamental(split - bandRamp) / before, vetoKept = fundamental(veto - bandRamp) / before;
				const double pass = GrainModel::Rms(split - clean, margin) / GrainModel::Rms(noise, margin);
				char text[200];
				snprintf(text, sizeof(text), "noisy bands: fundamental kept split %.3f veto %.3f; noise passed %.3f", kept, vetoKept, pass);
				Logger::WriteMessage(text);
				const std::wstring wtext(text, text + strlen(text));
				Assert::IsTrue(kept < 0.3, wtext.c_str());
				Assert::IsTrue(vetoKept > 0.7, wtext.c_str());
				Assert::IsTrue(pass > 0.95 && pass < 1.05, wtext.c_str());
				matchesModel(split, img, threshold, "noisy bands");
			}
			pl_dispatch_destroy(&dispatch);
		}

		// AUDIT-3-8-R3-B §2b (F117): faint 4-code thin straight lines (1 px and 2 px wide) on a flat
		// background at threshold 6 must keep >= 80% of their height through the GPU split path with F117,
		// while the same-input unprotected model without F117 collapses (< 25%, ~7-8%).
		BEGIN_TEST_METHOD_ATTRIBUTE(VpDebanderGrainSplitPreservesFaintThinLines)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpDebanderGrainSplitPreservesFaintThinLines)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			const int W = 256, H = 128, margin = 24;
			const double bg = 400.0, lineHeight = 4.0, threshold = 6.0, radius = 32.0;
			auto upload = [&](const GrainModel::Image& codes) {
				std::vector<uint16_t> data(codes.v.size());
				for (size_t i = 0; i < codes.v.size(); ++i)
					data[i] = static_cast<uint16_t>((std::min)(1023L, (std::max)(0L, std::lround(codes.v[i]))) << 6);
				pl_tex_params p{};
				p.w = W; p.h = H; p.format = pl_find_named_fmt(gpu, "r16"); p.sampleable = true; p.initial_data = data.data();
				return pl_tex_create(gpu, &p);
			};
			auto readCodes = [&](pl_tex tex) {
				pl_tex_params rp{};
				rp.w = W; rp.h = H; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				pl_tex readable = pl_tex_create(gpu, &rp);
				pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable;
				pl_tex_blit(gpu, &bp);
				std::vector<uint16_t> raw(static_cast<size_t>(W) * H);
				pl_tex_transfer_params d{}; d.tex = readable; d.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				pl_tex_destroy(gpu, &readable);
				GrainModel::Image g(W, H);
				for (size_t i = 0; i < raw.size(); ++i) g.v[i] = raw[i] / 64.0;
				return g;
			};
			auto frameOf = [&](pl_tex tex) {
				pl_frame f{};
				f.num_planes = 1;
				f.planes[0].texture = tex; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709; f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16; f.repr.bits.color_depth = 10; f.repr.bits.bit_shift = 6;
				f.color = pl_color_space_bt709;
				return f;
			};
			auto keptShare = [&](const GrainModel::Image& out, int lineW) {
				double sum = 0.0;
				int n = 0;
				for (int y = margin; y < H - margin; ++y)
					for (int x = 128; x < 128 + lineW; ++x)
					{
						sum += (out.at(x, y) - bg) / lineHeight;
						++n;
					}
				return sum / (std::max)(n, 1);
			};

			for (const int lineW : { 1, 2 })
			{
				GrainModel::Image img(W, H, bg);
				for (int y = 0; y < H; ++y)
					for (int x = 128; x < 128 + lineW; ++x)
						img.at(x, y) = bg + lineHeight;

				pl_tex tex = upload(img);
				std::vector<int> codes(img.v.size());
				for (size_t i = 0; i < codes.size(); ++i)
					codes[i] = static_cast<int>(std::lround(img.v[i]));
				VpvTestSupport::DebandSharedProducts products(gpu, VpvTestSupport::DebandSharedProducts::kBandMemo
					| VpvTestSupport::DebandSharedProducts::kP11, W, H);
				products.Offer(1u, frameOf(tex), &codes);
				VpDebander::Params params;
				params.thresholdCodes = threshold;
				params.colorDepth = 10;
				params.radiusScale = 2.0;
				params.grainGuard = true;
				params.grainSplit = true;
				params.memo = products.Memo();
				params.sequence = 1u;
				VpDebander::Module module;
				pl_frame out{};
				Assert::IsTrue(module.Apply(gpu, dispatch, frameOf(tex), params, out),
					ExtendedRangeGpuProbe::ToWide(module.LastError()).c_str());
				Assert::IsTrue(VpvTestSupport::PauseReason(module).empty(),
					ExtendedRangeGpuProbe::ToWide("faint line split ran on shared products: " + VpvTestSupport::PauseReason(module)).c_str());
				const GrainModel::Image gpuOut = readCodes(out.planes[0].texture);
				module.Release(gpu);
				pl_tex_destroy(gpu, &tex);

				const GrainModel::Image cpuWithF117 = GrainModel::DebandSplit(img, threshold, radius, 1.0, nullptr, true);
				const GrainModel::Image cpuNoF117 = GrainModel::DebandSplit(img, threshold, radius, 1.0, nullptr, false);
				const double gpuKept = keptShare(gpuOut, lineW);
				const double modelKept = keptShare(cpuWithF117, lineW);
				const double naiveKept = keptShare(cpuNoF117, lineW);

				char text[200];
				snprintf(text, sizeof(text),
					"F117 faint 4-code line %d px (thr %.0f): gpu=%.3f modelWithF117=%.3f naiveNoF117=%.3f\n",
					lineW, threshold, gpuKept, modelKept, naiveKept);
				Logger::WriteMessage(text);
				const std::wstring wtext(text, text + strlen(text));
				Assert::IsTrue(gpuKept >= 0.80, (L"GPU split must preserve faint 4-code line >= 80%: " + wtext).c_str());
				Assert::IsTrue(modelKept >= 0.80, (L"CPU model with F117 must preserve faint 4-code line >= 80%: " + wtext).c_str());
				Assert::IsTrue(naiveKept < 0.25, (L"Negative control without F117 must collapse faint 4-code line (< 25%): " + wtext).c_str());
			}
			pl_dispatch_destroy(&dispatch);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VpDebanderGuardMatchesTheBusyShareOracle)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpDebanderGuardMatchesTheBusyShareOracle)
		{
			// C7-6 U5 G1 parity: the debander's grain guard (the spatial-share veto) is the regions owner's busy-share kernel
			// (RegionEvidence::BusyShareBodyGlsl) with bz_scale 1 and the thresholds in the plane's normalised units. Its texture
			// must carry the CPU oracle's (BusyEdge::BusyShare) decisions on the same float taps, pixel for pixel: per cell the
			// share is within a quarter of one pixel's weight (one flipped decision moves a share by 1 / the cell's pixels).
			// Planes: a 1-component luma and a 2-component chroma (bz_ncomp 2), partial cells on both axes, integer codes on a
			// ramp (the absolute value varies the float rounding) plus small noise. Threshold edges: at 12 bits with thresholds
			// 12 and 24 the extremum level is exactly 1 and 2 codes, so a neighbour step of that many codes sits ON the comparison.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			struct Case { int depth; double threshold; };
			const Case cases[3] = { { 12, 12.0 }, { 12, 24.0 }, { 10, 6.0 } };
			for (const Case& cs : cases)
			{
				const int shift = 16 - cs.depth, maxCode = (1 << cs.depth) - 1;
				const int lw = 72, lh = 40, cw = 36, ch = 20;   // 4.5 x 2.5 and 2.25 x 1.25 cells
				std::mt19937 rng(7u + static_cast<unsigned>(cs.depth * 100 + cs.threshold));
				std::uniform_int_distribution<int> noise(-1, 2);
				auto code = [&](int x, int y, int k, int noisyBelowX) {
					// Top: near-flat steps (extremum edges); bottom: a steep ramp (Laplacian edges at varied absolute codes). Noise of
					// -1..2 codes of the signal left of noisyBelowX (neighbour steps of 1, 2, 3 codes: on and around the levels); the
					// clean part right of it keeps both decisions in the picture.
					const int base = y < 20 ? (maxCode / 3 + 3 * (x / 9) + 5 * k) : (maxCode / 8 + 37 * x + 11 * y + 101 * k);
					return (std::min)(maxCode, (std::max)(0, base + (x < noisyBelowX ? noise(rng) : 0)));
				};
				std::vector<uint16_t> luma(static_cast<size_t>(lw) * lh), chroma(static_cast<size_t>(cw) * ch * 2);
				for (int y = 0; y < lh; ++y)
					for (int x = 0; x < lw; ++x) luma[static_cast<size_t>(y) * lw + x] = static_cast<uint16_t>(code(x, y, 0, 48) << shift);
				for (int y = 0; y < ch; ++y)
					for (int x = 0; x < cw; ++x)
						for (int k = 0; k < 2; ++k)
							chroma[(static_cast<size_t>(y) * cw + x) * 2 + k] = static_cast<uint16_t>(code(x, y * 2, k + 1, 24) << shift);
				auto upload = [&](int w, int h, const char* fmt, const std::vector<uint16_t>& data) {
					pl_tex_params p{};
					p.w = w; p.h = h; p.format = pl_find_named_fmt(gpu, fmt); p.sampleable = true; p.initial_data = data.data();
					Assert::IsNotNull(p.format, L"no 16-bit unorm upload format");
					return pl_tex_create(gpu, &p);
				};
				pl_tex lt = upload(lw, lh, "r16", luma), ct = upload(cw, ch, "rg16", chroma);
				Assert::IsTrue(lt && ct, L"upload");
				pl_frame f{};
				f.num_planes = 2;
				f.planes[0].texture = lt; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.planes[1].texture = ct; f.planes[1].components = 2;
				f.planes[1].component_mapping[0] = PL_CHANNEL_CB; f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709; f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16; f.repr.bits.color_depth = cs.depth; f.repr.bits.bit_shift = shift;
				f.color = pl_color_space_bt709;
				VpDebander::Params params;
				params.thresholdCodes = cs.threshold;
				params.colorDepth = cs.depth;
				params.radiusScale = 1080.0 / lh;
				params.grainGuard = true;
				params.grainSplit = false;   // the spatial-share veto: the guard pass runs
				VpDebander::Module deband;
				pl_frame out{};
				Assert::IsTrue(deband.Apply(gpu, dispatch, f, params, out), ExtendedRangeGpuProbe::ToWide(deband.LastError()).c_str());
				pl_gpu_finish(gpu);
				// The thresholds exactly as the debander forms them (one code in normalised units, VpDebander.cpp).
				const double codeUnit = std::pow(2.0, shift) / 65535.0;
				const double extCodes = GrainPreserve::GuardExtremumCodes(cs.threshold, cs.depth);
				const float lapMin = static_cast<float>(GrainPreserve::GuardLaplacianCodes(cs.threshold, cs.depth) * codeUnit);
				const float extMin = static_cast<float>(extCodes * codeUnit);
				int flips = 0, edgeSteps = 0;
				for (int planeIndex = 0; planeIndex < 2; ++planeIndex)
				{
					const int w = planeIndex == 0 ? lw : cw, h = planeIndex == 0 ? lh : ch, n = planeIndex == 0 ? 1 : 2;
					const std::vector<uint16_t>& raw = planeIndex == 0 ? luma : chroma;
					// The oracle's taps: the GPU's unorm16 sample, raw / 65535 rounded to float.
					std::vector<float> comp[2];
					for (int k = 0; k < n; ++k)
					{
						comp[k].resize(static_cast<size_t>(w) * h);
						for (size_t i = 0; i < comp[k].size(); ++i) comp[k][i] = static_cast<float>(raw[i * n + k] / 65535.0);
					}
					RegionEvidence::BusyEdge::PlaneGroup g;
					g.w = w; g.h = h; g.n = n; g.comp[0] = comp[0].data(); g.comp[1] = n > 1 ? comp[1].data() : nullptr;
					const std::vector<float> want = RegionEvidence::BusyEdge::BusyShare(g, 16, lapMin, extMin);
					// Horizontal neighbour steps exactly on an integer extremum level: the threshold edges this case exercises.
					if (extCodes == std::floor(extCodes))
						for (int k = 0; k < n; ++k)
							for (int y = 0; y < h; ++y)
								for (int x = 1; x < w; ++x)
								{
									const int a = raw[(static_cast<size_t>(y) * w + x) * n + k] >> shift;
									const int b = raw[(static_cast<size_t>(y) * w + x - 1) * n + k] >> shift;
									edgeSteps += std::abs(a - b) == static_cast<int>(extCodes) ? 1 : 0;
								}
					pl_tex guard = deband.GuardTextureForTest(0, planeIndex);
					Assert::IsNotNull(guard, L"the guard texture exists (grainGuard on, grainSplit off)");
					const int gw = (w + 15) / 16, gh = (h + 15) / 16;
					Assert::AreEqual(gw, guard->params.w);
					Assert::AreEqual(gh, guard->params.h);
					Assert::IsTrue(guard->params.blit_src, L"the guard texture is blittable (its format lacks PL_FMT_CAP_BLITTABLE on this device)");
					const pl_fmt fmt = guard->params.format;
					pl_tex_params rp{};
					rp.w = gw; rp.h = gh; rp.format = fmt; rp.host_readable = true; rp.blit_dst = true;
					pl_tex readable = pl_tex_create(gpu, &rp);
					Assert::IsNotNull(readable, L"readback texture");
					pl_tex_blit_params bp{}; bp.src = guard; bp.dst = readable;
					pl_tex_blit(gpu, &bp);
					const size_t texel = fmt->texel_size;
					std::vector<uint8_t> bytes(static_cast<size_t>(gw) * gh * texel);
					pl_tex_transfer_params d{}; d.tex = readable; d.ptr = bytes.data();
					Assert::IsTrue(pl_tex_download(gpu, &d));
					pl_tex_destroy(gpu, &readable);
					auto share = [&](size_t i) -> float {
						const uint8_t* q = bytes.data() + i * texel;
						if (fmt->type == PL_FMT_FLOAT && fmt->component_depth[0] == 32) { float v; std::memcpy(&v, q, 4); return v; }
						uint16_t h16; std::memcpy(&h16, q, 2);
						if (fmt->type == PL_FMT_UNORM) return h16 / 65535.0f;
						const int e = (h16 >> 10) & 31, m = h16 & 1023;   // IEEE half (a 16-bit float fallback format)
						const float v = e == 0 ? std::ldexp(static_cast<float>(m), -24) : std::ldexp(static_cast<float>(m + 1024), e - 25);
						return (h16 & 0x8000) ? -v : v;
					};
					double worst = 0.0;
					bool anyBusy = false, anyClear = false;
					for (int by = 0; by < gh; ++by)
						for (int bx = 0; bx < gw; ++bx)
						{
							const size_t i = static_cast<size_t>(by) * gw + bx;
							const int cellPx = ((std::min)(w, (bx + 1) * 16) - bx * 16) * ((std::min)(h, (by + 1) * 16) - by * 16);
							const double delta = std::fabs(static_cast<double>(share(i)) - want[i]) * cellPx;   // in pixels
							worst = (std::max)(worst, delta);
							flips += static_cast<int>(std::lround(delta));
							anyBusy = anyBusy || want[i] > 0.0f;
							anyClear = anyClear || want[i] < 1.0f;
						}
					char text[220];
					snprintf(text, sizeof(text), "%d-bit threshold %.0f plane %d (%dx%d, %d comp): worst %.3f px of a cell, flips %d, edge steps so far %d",
						cs.depth, cs.threshold, planeIndex, w, h, n, worst, flips, edgeSteps);
					Logger::WriteMessage(text);
					const std::wstring wtext(text, text + strlen(text));
					Assert::IsTrue(anyBusy && anyClear, (L"the picture exercises both decisions; " + wtext).c_str());
					Assert::IsTrue(worst < 0.25, (L"guard = BusyShare oracle decision for decision (else register a FIX with this flip count); " + wtext).c_str());
				}
				if (cs.depth == 12)
					Assert::IsTrue(edgeSteps > 0, L"the 12-bit cases put neighbour steps exactly on the extremum level");
				deband.Release(gpu);
				pl_tex_destroy(gpu, &lt);
				pl_tex_destroy(gpu, &ct);
			}
			pl_dispatch_destroy(&dispatch);
		}

		TEST_METHOD(LibplaceboDebandAddsNoGrainWhenOff)
		{
			// deband_grain off: libplacebo's deband (default strength) on a flat picture adds no
			// noise - the output is flat; on adds its grain (about 0.29 8-bit code RMS); on is
			// libplacebo's own default parameters byte for byte (a fresh renderer each).
			auto render = [](const pl_deband_params* deband) {
				TargetLutGpuFixture fixture;
				Assert::IsTrue(fixture.Create());
				pl_gpu gpu = fixture.Gpu();
				const int w = 64, h = 64;
				std::vector<uint16_t> px(static_cast<size_t>(w) * h * 4, 0);
				for (size_t i = 0; i < px.size(); i += 4) { px[i] = px[i + 1] = px[i + 2] = 30000; px[i + 3] = 65535; }
				pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
				pl_fmt dstFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				pl_tex_params sp{}; sp.w = w; sp.h = h; sp.format = srcFmt; sp.sampleable = true; sp.initial_data = px.data();
				pl_tex src = pl_tex_create(gpu, &sp);
				pl_tex_params dp{}; dp.w = w; dp.h = h; dp.format = dstFmt; dp.renderable = true; dp.host_readable = true;
				pl_tex dst = pl_tex_create(gpu, &dp);
				Assert::IsTrue(src && dst);
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
				pl_frame target = TargetLutGpuFixture::MakeRgbFrame(dst);
				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.deband_params = deband;
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &target, &params));
				pl_gpu_finish(gpu);
				std::vector<uint16_t> out(static_cast<size_t>(w) * h * 4);
				pl_tex_transfer_params d{}; d.tex = dst; d.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				pl_tex_destroy(gpu, &src);
				pl_tex_destroy(gpu, &dst);
				return out;
			};
			auto rms = [](const std::vector<uint16_t>& o) {
				double mean = 0.0, sq = 0.0; size_t n = 0;
				for (size_t i = 0; i < o.size(); i += 4) { mean += o[i]; ++n; }
				mean /= n;
				for (size_t i = 0; i < o.size(); i += 4) sq += (o[i] - mean) * (o[i] - mean);
				return std::sqrt(sq / n) / 257.0;   // 8-bit codes
			};
			LibplaceboRenderParameters::Settings on, off;
			on.debandStrength = off.debandStrength = "default";
			LibplaceboRenderParameters::Projection pOn, pOff;
			std::string error;
			{
				Vpv::RenderParameters::Overrides ov;
				ov.active = true;
				ov.debandGrain = true;
				Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(on, false, ov, pOn, error));
			}
			{
				Vpv::RenderParameters::Overrides ov;
				ov.active = true;
				ov.debandGrain = false;
				Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(off, false, ov, pOff, error));
			}
			const std::vector<uint16_t> withGrain = render(pOn.renderParams.deband_params);
			const std::vector<uint16_t> without = render(pOff.renderParams.deband_params);
			const std::vector<uint16_t> native = render(&pl_deband_default_params);
			char text[120];
			snprintf(text, sizeof(text), "flat picture through libplacebo's deband: grain on %.3f, off %.3f 8-bit codes RMS", rms(withGrain), rms(without));
			Logger::WriteMessage(text);
			Assert::AreEqual(0.0, rms(without), 1e-9, L"off: no added noise");
			Assert::IsTrue(rms(withGrain) > 0.1, L"on: libplacebo's grain");
			Assert::IsTrue(withGrain == native, L"on: libplacebo's own default parameters byte for byte");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(BandMemoOneComputePerKey)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BandMemoOneComputePerKey)
		{
			namespace GB = Vpv::GrainBand;
			using Reg = VpSkeleton::SkeletonMemo::Registration;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();

			struct DispatchGuard
			{
				pl_dispatch dispatch = nullptr;
				explicit DispatchGuard(pl_dispatch d) : dispatch(d) {}
				~DispatchGuard() { if (dispatch) pl_dispatch_destroy(&dispatch); }
				DispatchGuard(const DispatchGuard&) = delete;
				DispatchGuard& operator=(const DispatchGuard&) = delete;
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
			struct DebandGuard
			{
				pl_gpu gpu = nullptr;
				VpDebander::Module mod;
				explicit DebandGuard(pl_gpu g) : gpu(g) {}
				~DebandGuard() { mod.Release(gpu); }
				DebandGuard(const DebandGuard&) = delete;
				DebandGuard& operator=(const DebandGuard&) = delete;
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

			DispatchGuard dispGuard(pl_dispatch_create(fixture.Log(), gpu));
			pl_dispatch dispatch = dispGuard.dispatch;
			Assert::IsNotNull(dispatch, L"pl_dispatch_create succeeded");

			const int W = 128, H = 96;
			const int HW = (W + 1) / 2, HH = (H + 1) / 2;

			// Synthetic structured + banded staircase + deterministic grain (10-bit codes in P010 r16 UNORM).
			std::vector<uint16_t> srcData(static_cast<size_t>(W) * H);
			uint32_t rng = 0x51a7c0deu;
			for (int y = 0; y < H; ++y)
			{
				for (int x = 0; x < W; ++x)
				{
					rng = rng * 1664525u + 1013904223u;
					const int grain = (y >= H / 2) ? (static_cast<int>((rng >> 20) % 5u) - 2) : 0;
					const int band = 4 * (96 + x / 16);
					const int edge = (y >= 64 && y < 80 && x >= 40 && x < 88) ? 32 : 0;
					const int code10 = (std::min)(1023, (std::max)(0, band + edge + grain));
					srcData[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(code10 << 6);
				}
			}

			// Exact 2x2 float box mean matching HalfLuma / SPLIT_HALF_BODY in normalised 0..1 units.
			std::vector<float> halfData(static_cast<size_t>(HW) * HH, 0.0f);
			for (int qy = 0; qy < HH; ++qy)
			{
				for (int qx = 0; qx < HW; ++qx)
				{
					const int x0 = (std::min)(2 * qx, W - 1), x1 = (std::min)(2 * qx + 1, W - 1);
					const int y0 = (std::min)(2 * qy, H - 1), y1 = (std::min)(2 * qy + 1, H - 1);
					const float a = static_cast<float>(srcData[static_cast<size_t>(y0) * W + x0]) / 65535.0f;
					const float b = static_cast<float>(srcData[static_cast<size_t>(y0) * W + x1]) / 65535.0f;
					const float c = static_cast<float>(srcData[static_cast<size_t>(y1) * W + x0]) / 65535.0f;
					const float d = static_cast<float>(srcData[static_cast<size_t>(y1) * W + x1]) / 65535.0f;
					halfData[static_cast<size_t>(qy) * HW + qx] = 0.25f * (a + b + c + d);
				}
			}
			const std::vector<float> zeroHalfData(static_cast<size_t>(HW) * HH, 0.0f);

			pl_tex_params sp{};
			sp.w = W; sp.h = H; sp.format = pl_find_named_fmt(gpu, "r16"); sp.sampleable = true; sp.initial_data = srcData.data();
			sp.blit_src = true;   // CF-D A: a paused plane IS the source (read back by the decline checks)
			TexGuard srcGuard(gpu, pl_tex_create(gpu, &sp));
			Assert::IsNotNull(srcGuard.tex, L"source r16 texture created");

			pl_tex_params hp{};
			hp.w = HW; hp.h = HH; hp.format = pl_find_named_fmt(gpu, "r32f"); hp.sampleable = true; hp.initial_data = halfData.data();
			TexGuard halfGuard(gpu, pl_tex_create(gpu, &hp));
			Assert::IsNotNull(halfGuard.tex, L"half-res r32f texture created");

			pl_tex_params zp = hp;
			zp.initial_data = zeroHalfData.data();
			TexGuard zeroGuard(gpu, pl_tex_create(gpu, &zp));
			Assert::IsNotNull(zeroGuard.tex, L"zero half-res r32f texture created");

			auto frameOf = [](pl_tex tex) {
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

			auto downloadR16 = [&](pl_tex tex) {
				pl_tex_params rp{};
				rp.w = W; rp.h = H; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				TexGuard readable(gpu, pl_tex_create(gpu, &rp));
				Assert::IsNotNull(readable.tex, L"readable blit target created");
				pl_tex_blit_params bp{};
				bp.src = tex;
				bp.dst = readable.tex;
				pl_tex_blit(gpu, &bp);
				std::vector<uint16_t> raw(static_cast<size_t>(W) * H);
				pl_tex_transfer_params dl{};
				dl.tex = readable.tex;
				dl.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"pl_tex_download succeeded");
				return raw;
			};

			// Wire real SkeletonMemo + OwnerGpuDevice + kP1HalfLuma view + kBandMemo GPU owner fill with Counters.
			MemoGpuGuard gpuMemo(gpu);
			int hostTag = 0;
			struct ForgetP13
			{
				const void* host;
				~ForgetP13() { Vpv::Capture::SourcePlanes::Forget(host); }
			} forgetP13{ &hostTag };
			gpuMemo.memo.SetHost(&hostTag);
			gpuMemo.memo.SetRenderThread(std::this_thread::get_id());
			gpuMemo.memo.SetGpuDispatcherPresent(true);
			gpuMemo.memo.SetGpuBudget(true, uint64_t(1) << 28);
			gpuMemo.memo.SetGpuDevice(&gpuMemo.ownerDev);

			const uint64_t kSeq = 101;
			// CF-D A: the split needs the shared P11 too (no private tensor): P13 + the P11 owner (full-plane sized key).
			VpvTestSupport::ServeP13AndP11(gpuMemo.memo);
			VpvTestSupport::OfferPlanes(&hostTag, kSeq, frameOf(srcGuard.tex));
			pl_tex halfTexPtr = halfGuard.tex;
			VpSkeleton::OwnerFill p1Fill;
			p1Fill.view = true;
			p1Fill.frameScoped = true;
			p1Fill.fill = [halfTexPtr, HW, HH, kSeq](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				if (req.seq != kSeq)
					return false;
				out.gpu.resource = const_cast<void*>(static_cast<const void*>(halfTexPtr));
				out.gpu.width = static_cast<uint32_t>(HW);
				out.gpu.height = static_cast<uint32_t>(HH);
				out.gpu.bytes = 0;
				return true;
			};
			Assert::IsTrue(gpuMemo.memo.RegisterOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Gpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP1HalfLuma), std::move(p1Fill)) == Reg::Registered,
				L"kP1HalfLuma GPU view fill registered");

			const std::shared_ptr<GB::Counters> counters = std::make_shared<GB::Counters>();
			const uint64_t reserve = GB::BandMemoReserveBytes(VpSkeleton::Dims{ static_cast<uint32_t>(W), static_cast<uint32_t>(H) });
			Assert::IsTrue(gpuMemo.memo.RegisterOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Gpu,
				GB::kBandMemoUnit, GB::MakeBandMemoOwnerFill(reserve, counters)) == Reg::Registered,
				L"kBandMemo GPU fill registered");

			VpDebander::Params params;
			params.thresholdCodes = 6.0;
			params.colorDepth = 10;
			params.radiusScale = 1.0;
			params.grainGuard = true;
			params.grainSplit = true;
			params.sequence = kSeq;
			params.memo = &gpuMemo.memo;

			// 1. Two independent VpDebander readers acquiring the exact same (seq, sigma=6.0) key compute BandMemo ONCE.
			DebandGuard debandA(gpu), debandB(gpu);
			pl_frame outA{}, outB{};
			Assert::IsTrue(debandA.mod.Apply(gpu, dispatch, frameOf(srcGuard.tex), params, outA),
				ExtendedRangeGpuProbe::ToWide(debandA.mod.LastError()).c_str());
			Assert::IsTrue(debandB.mod.Apply(gpu, dispatch, frameOf(srcGuard.tex), params, outB),
				ExtendedRangeGpuProbe::ToWide(debandB.mod.LastError()).c_str());
			Assert::AreEqual(uint64_t(1), counters->fills.load(), L"kBandMemo computed ONCE for two readers of the same (seq, BandKey)");
			Assert::AreEqual(1ull, debandA.mod.BandMemoHits(), L"debandA hit kBandMemo");
			Assert::AreEqual(1ull, debandB.mod.BandMemoHits(), L"debandB hit kBandMemo");
			Assert::AreEqual(0ull, debandA.mod.BandMemoFallbacks(), L"debandA had zero fallbacks");
			Assert::AreEqual(0ull, debandB.mod.BandMemoFallbacks(), L"debandB had zero fallbacks");
			Assert::IsTrue(gpuMemo.memo.CountersOf(VpSkeleton::kBandMemo).reusedMemo >= 1u, L"memo counter recorded reuse");

			const std::vector<uint16_t> rawMemoA = downloadR16(outA.planes[0].texture);
			const std::vector<uint16_t> rawMemoB = downloadR16(outB.planes[0].texture);
			const uint64_t hashMemoA = hashU16(rawMemoA);
			Assert::AreEqual(hashMemoA, hashU16(rawMemoB), L"second reader capture hash matches first reader");
			Assert::IsTrue(rawMemoA == rawMemoB, L"second reader output pixels match first reader bit-for-bit");

			// Confirm debander actually modified the banded staircase (not a vacuous no-op).
			int rawDiffCount = 0;
			for (size_t i = 0; i < rawMemoA.size(); ++i)
				if (rawMemoA[i] != srcData[i]) ++rawDiffCount;
			Assert::IsTrue(rawDiffCount > 100, L"debander actively smoothed the banded staircase");

			// 2. memo=nullptr: no shared products, so the plane is returned unchanged (CF-D A: the private split the old capture-hash
			//    identity compared against is deleted) + Rule 4 visible fallback accounting.
			VpDebander::Params fallbackParams = params;
			fallbackParams.memo = nullptr;
			DebandGuard debandFallback(gpu);
			pl_frame outFallback{};
			Assert::IsTrue(debandFallback.mod.Apply(gpu, dispatch, frameOf(srcGuard.tex), fallbackParams, outFallback),
				ExtendedRangeGpuProbe::ToWide(debandFallback.mod.LastError()).c_str());
			Assert::AreEqual(0ull, debandFallback.mod.BandMemoHits(), L"memo=nullptr has zero BandMemo hits");
			Assert::AreEqual(1ull, debandFallback.mod.BandMemoFallbacks(), L"memo=nullptr increments BandMemoFallbacks");
			Assert::IsFalse(debandFallback.mod.LastBandMemoFallback().empty(), L"memo=nullptr records visible fallback reason");
			Assert::IsFalse(VpvTestSupport::PauseReason(debandFallback.mod).empty(), L"memo=nullptr: the pause is shown");
			Assert::IsTrue(downloadR16(outFallback.planes[0].texture) == srcData, L"memo=nullptr: the plane is returned unchanged, bit for bit");

			// 3. Negative control (a): acquiring a DIFFERENT BandKey (sigmaPx=3.0 via FrameInterpolator vs 6.0 via VpDebander)
			//    on the exact same seq MUST trigger a second fill (fills == 2), and a second interpolator reader reuses it (fills stays 2).
			Dejudder::Planes lumaOnly{};
			lumaOnly.luma = srcGuard.tex;
			Dejudder::Planes interpOutA{}, interpOutB{};
			Interpolator::FrameInterpolator interpA(fixture.Log(), gpu, true);
			Interpolator::FrameInterpolator interpB(fixture.Log(), gpu, true);
			interpA.SetGrain(InterpolationPolicy::Grain::Preserve);
			interpB.SetGrain(InterpolationPolicy::Grain::Preserve);
			Assert::IsTrue(interpA.Run(lumaOnly, lumaOnly, Interpolator::Motion(), 0.5f,
				InterpolationPolicy::Fallback::Blend, interpOutA, 0, 0, &gpuMemo.memo, kSeq, kSeq),
				ExtendedRangeGpuProbe::ToWide(interpA.LastError()).c_str());
			Assert::AreEqual(uint64_t(2), counters->fills.load(),
				L"negative control: different sigmaPx (3.0 vs 6.0) on same seq triggers a second BandMemo fill");
			Assert::AreEqual(1ull, interpA.BandMemoHits(), L"interpA hit kBandMemo for sigmaPx=3.0");
			Assert::AreEqual(0ull, interpA.BandMemoFallbacks(), L"interpA had zero fallbacks");
			Assert::IsTrue(interpB.Run(lumaOnly, lumaOnly, Interpolator::Motion(), 0.5f,
				InterpolationPolicy::Fallback::Blend, interpOutB, 0, 0, &gpuMemo.memo, kSeq, kSeq),
				ExtendedRangeGpuProbe::ToWide(interpB.LastError()).c_str());
			Assert::AreEqual(uint64_t(2), counters->fills.load(),
				L"second interpolator reader of same (seq, sigmaPx=3.0) reuses memo without a third fill");
			Assert::AreEqual(1ull, interpB.BandMemoHits(), L"interpB hit kBandMemo");

			// 4. Negative control (b): an empty memo (no kBandMemo, no P11) visibly pauses the plane (unchanged, bit for bit).
			VpSkeleton::SkeletonMemo unregMemo;
			unregMemo.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			VpDebander::Params unregParams = params;
			unregParams.memo = &unregMemo;
			DebandGuard debandUnreg(gpu);
			pl_frame outUnreg{};
			Assert::IsTrue(debandUnreg.mod.Apply(gpu, dispatch, frameOf(srcGuard.tex), unregParams, outUnreg),
				ExtendedRangeGpuProbe::ToWide(debandUnreg.mod.LastError()).c_str());
			Assert::AreEqual(0ull, debandUnreg.mod.BandMemoHits(), L"unregistered memo has zero hits");
			Assert::AreEqual(1ull, debandUnreg.mod.BandMemoFallbacks(), L"unregistered memo increments fallbacks");
			Assert::IsFalse(debandUnreg.mod.LastBandMemoFallback().empty(), L"unregistered memo records visible fallback reason");
			Assert::IsTrue(downloadR16(outUnreg.planes[0].texture) == srcData, L"unregistered memo: the plane is returned unchanged");
			Assert::IsFalse(VpvTestSupport::PauseReason(debandUnreg.mod).empty(), L"unregistered memo: the pause is shown");

			// 5. Negative control (c): a tampered all-zero kBandMemo low band causes output to diverge substantially
			//    from the real kBandMemo output (proving VpDebander genuinely consumes the low band, not bypassing it).
			MemoGpuGuard zeroMemo(gpu);
			zeroMemo.memo.SetHost(&hostTag);
			zeroMemo.memo.SetRenderThread(std::this_thread::get_id());
			zeroMemo.memo.SetGpuDispatcherPresent(true);
			zeroMemo.memo.SetGpuBudget(true, uint64_t(1) << 28);
			zeroMemo.memo.SetGpuDevice(&zeroMemo.ownerDev);
			VpvTestSupport::ServeP13AndP11(zeroMemo.memo);   // the same host: P13 already offered for kSeq
			pl_tex zeroTexPtr = zeroGuard.tex;
			VpSkeleton::OwnerFill zeroFill;
			using VK = VpSkeleton::VariantKey;
			zeroFill.variantAxes = uint32_t(VK::kAxisPlane) | uint32_t(VK::kAxisSize) | uint32_t(VK::kAxisScale)
				| uint32_t(VK::kAxisSigma) | uint32_t(VK::kAxisStage) | uint32_t(VK::kAxisParam0) | uint32_t(VK::kAxisParam1);
			zeroFill.view = true;
			zeroFill.frameScoped = true;
			zeroFill.fill = [zeroTexPtr, HW, HH](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				out.gpu.resource = const_cast<void*>(static_cast<const void*>(zeroTexPtr));
				out.gpu.width = static_cast<uint32_t>(HW);
				out.gpu.height = static_cast<uint32_t>(HH);
				out.gpu.bytes = 0;
				return true;
			};
			Assert::IsTrue(zeroMemo.memo.RegisterOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Gpu,
				GB::kBandMemoUnit, std::move(zeroFill)) == Reg::Registered,
				L"tampered zero kBandMemo fill registered");

			VpDebander::Params zeroParams = params;
			zeroParams.memo = &zeroMemo.memo;
			DebandGuard debandZero(gpu);
			pl_frame outZero{};
			Assert::IsTrue(debandZero.mod.Apply(gpu, dispatch, frameOf(srcGuard.tex), zeroParams, outZero),
				ExtendedRangeGpuProbe::ToWide(debandZero.mod.LastError()).c_str());
			Assert::AreEqual(1ull, debandZero.mod.BandMemoHits(), L"debandZero consumed tampered kBandMemo");
			const std::vector<uint16_t> rawZero = downloadR16(outZero.planes[0].texture);
			Assert::AreNotEqual(hashMemoA, hashU16(rawZero), L"negative control: zeroed low band MUST alter capture hash");
			int zeroDiffPixels = 0;
			int maxZeroDiff = 0;
			for (size_t i = 0; i < rawZero.size(); ++i)
			{
				const int d = std::abs(static_cast<int>(rawZero[i]) - static_cast<int>(rawMemoA[i]));
				if (d > 0) ++zeroDiffPixels;
				if (d > maxZeroDiff) maxZeroDiff = d;
			}
			Assert::IsTrue(zeroDiffPixels > 100 && maxZeroDiff >= 64,
				L"negative control: zeroed low band diverges by >= 1 10-bit code across >100 pixels");
		}

		// W23-B3 M2#6 (15b A3): VpDebander grain guard acquires shared kP10GrainSplit (luma),
		// kP10cGrainSplitChroma (Cb/Cr), and kP11RegionBlockStats (re_s1 structure tensor); preserves
		// luma & chroma grain, smooths banding ramp, uses P11 directional contour tensor, preserves
		// unclamped BTB (< 0.0) and WTW (> 1.0) on float planes, and visibly reports fallbacks when
		// P10/P11 are absent.
		BEGIN_TEST_METHOD_ATTRIBUTE(VpDebanderGrainGuardReadsP10AndP11TensorAndPreservesBtbWtw)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpDebanderGrainGuardReadsP10AndP11TensorAndPreservesBtbWtw)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			namespace G = GrainSplit::Gpu;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();

			struct DispatchGuard
			{
				pl_dispatch dispatch = nullptr;
				explicit DispatchGuard(pl_dispatch d) : dispatch(d) {}
				~DispatchGuard() { if (dispatch) pl_dispatch_destroy(&dispatch); }
				DispatchGuard(const DispatchGuard&) = delete;
				DispatchGuard& operator=(const DispatchGuard&) = delete;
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
			struct DebandGuard
			{
				pl_gpu gpu = nullptr;
				VpDebander::Module mod;
				explicit DebandGuard(pl_gpu g) : gpu(g) {}
				~DebandGuard() { mod.Release(gpu); }
				DebandGuard(const DebandGuard&) = delete;
				DebandGuard& operator=(const DebandGuard&) = delete;
			};
			struct P10P11Rig
			{
				Vpv::Skeleton::OwnerGpuDevice ownerDev;
				VpSkeleton::SkeletonMemo memo;
				G::VariantOwner grainOwner;
				explicit P10P11Rig(pl_gpu g) : ownerDev(g)
				{
					memo.SetHost(this);
					memo.SetRenderThread(std::this_thread::get_id());
					memo.SetGpuDispatcherPresent(true);
					memo.SetGpuBudget(true, uint64_t(1) << 29);
					memo.SetGpuDevice(&ownerDev);
				}
				~P10P11Rig()
				{
					memo.ReleaseGpuSpots();
					Vpv::Capture::SourcePlanes::Forget(this);
					ownerDev.Release();
				}
				P10P11Rig(const P10P11Rig&) = delete;
				P10P11Rig& operator=(const P10P11Rig&) = delete;
			};

			DispatchGuard dispGuard(pl_dispatch_create(fixture.Log(), gpu));
			pl_dispatch dispatch = dispGuard.dispatch;
			Assert::IsNotNull(dispatch, L"pl_dispatch_create succeeded");

			const int W = 384, H = 128;
			const int CW = 192, CH = 64;
			const float kCodeUnit = 1.0f / 1023.0f;

			// Build independent synthetic 3-plane YCbCr float (r32f) picture with 4 distinct 96-px horizontal zones
			// (well beyond the 16-px luma / 8-px chroma deband radius so every interior ROI is cross-zone isolated):
			//   Zone 0 [0..96):     4-code banding ramp (every 16 px) -> must be smoothed by deband
			//   Zone 1 [96..192):   flat pedestal + sigma=3.0 codes grain -> must be preserved by P10/P10c grain guard
			//   Zone 2 [192..288):  sharp vertical contour step (+28 codes at x=240) -> protected by P11 re_s1 tensor
			//   Zone 3 [288..384):  BTB (-0.15f, top half) & WTW (+1.18f, bottom half) -> must stay unclamped
			std::vector<float> yData(static_cast<size_t>(W) * H, 0.0f);
			std::vector<float> cbData(static_cast<size_t>(CW) * CH, 0.0f);
			std::vector<float> crData(static_cast<size_t>(CW) * CH, 0.0f);

			std::mt19937 rngY(15031u), rngCb(15032u), rngCr(15033u);
			std::normal_distribution<float> grainDist(0.0f, 3.0f);

			for (int y = 0; y < H; ++y)
			{
				for (int x = 0; x < W; ++x)
				{
					float v = 0.0f;
					if (x < 96)
						v = (300.0f + 4.0f * static_cast<float>(x / 16)) * kCodeUnit;
					else if (x < 192)
						v = (500.0f + grainDist(rngY)) * kCodeUnit;
					else if (x < 288)
						v = (x < 240 ? 450.0f : 478.0f) * kCodeUnit;
					else
						v = (y < H / 2) ? -0.15f : 1.18f;
					yData[static_cast<size_t>(y) * W + x] = v;
				}
			}
			for (int y = 0; y < CH; ++y)
			{
				for (int x = 0; x < CW; ++x)
				{
					float cb = 0.0f, cr = 0.0f;
					if (x < 48)
					{
						cb = (480.0f + 4.0f * static_cast<float>(x / 8)) * kCodeUnit;
						cr = (520.0f + 4.0f * static_cast<float>(x / 8)) * kCodeUnit;
					}
					else if (x < 96)
					{
						cb = (512.0f + grainDist(rngCb)) * kCodeUnit;
						cr = (512.0f + grainDist(rngCr)) * kCodeUnit;
					}
					else if (x < 144)
					{
						cb = (x < 120 ? 480.0f : 508.0f) * kCodeUnit;
						cr = (x < 120 ? 500.0f : 528.0f) * kCodeUnit;
					}
					else
					{
						cb = (y < CH / 2) ? -0.12f : 1.15f;
						cr = (y < CH / 2) ? -0.11f : 1.14f;
					}
					cbData[static_cast<size_t>(y) * CW + x] = cb;
					crData[static_cast<size_t>(y) * CW + x] = cr;
				}
			}

			pl_fmt r32fFmt = pl_find_named_fmt(gpu, "r32f");
			pl_fmt rgba32fFmt = pl_find_named_fmt(gpu, "rgba32f");
			Assert::IsNotNull(r32fFmt, L"r32f format available");
			Assert::IsNotNull(rgba32fFmt, L"rgba32f format available");

			auto uploadR32f = [&](int w, int h, const std::vector<float>& data) {
				pl_tex_params p{};
				p.w = w; p.h = h; p.format = r32fFmt; p.sampleable = true; p.initial_data = data.data();
				pl_tex t = pl_tex_create(gpu, &p);
				Assert::IsNotNull(t, L"r32f upload texture created");
				return t;
			};
			auto downloadR32f = [&](pl_tex tex, int w, int h) {
				pl_tex_params rp{};
				rp.w = w; rp.h = h; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				TexGuard readable(gpu, pl_tex_create(gpu, &rp));
				Assert::IsNotNull(readable.tex, L"readable float blit target created");
				pl_tex_blit_params bp{};
				bp.src = tex;
				bp.dst = readable.tex;
				pl_tex_blit(gpu, &bp);
				pl_gpu_finish(gpu);
				std::vector<float> out(static_cast<size_t>(w) * h, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = readable.tex;
				dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"r32f download succeeded");
				return out;
			};

			TexGuard yTex(gpu, uploadR32f(W, H, yData));
			TexGuard cbTex(gpu, uploadR32f(CW, CH, cbData));
			TexGuard crTex(gpu, uploadR32f(CW, CH, crData));

			// Build two synthetic P11 re_s1 (jxx, jyy, jxy, lap_e) textures:
			//   (i)  strong vertical-contour tensor (jxx=1000, jyy=0, jxy=0, lap_e=100),
			//   (ii) zero tensor (0, 0, 0, 0) for same-input negative control proving P11 is genuinely consumed.
			const int p11Block = RegionEvidence::BlockSizeFor(H);
			const int p11W = (W + p11Block - 1) / p11Block;
			const int p11H = (H + p11Block - 1) / p11Block;
			std::vector<float> strongTensor(static_cast<size_t>(p11W) * p11H * 4u, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(p11W) * p11H; ++i)
			{
				strongTensor[i * 4u + 0u] = 1000.0f;   // jxx: strong horizontal gradient -> vertical contour (along = +/-y)
				strongTensor[i * 4u + 1u] = 0.0f;      // jyy
				strongTensor[i * 4u + 2u] = 0.0f;      // jxy
				strongTensor[i * 4u + 3u] = 100.0f;    // lap_e
			}
			const std::vector<float> zeroTensor(static_cast<size_t>(p11W) * p11H * 4u, 0.0f);
			auto uploadTensor = [&](const std::vector<float>& tdata) {
				pl_tex_params tp{};
				tp.w = p11W; tp.h = p11H; tp.format = rgba32fFmt; tp.sampleable = true; tp.initial_data = tdata.data();
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t, L"P11 re_s1 rgba32f texture created");
				return t;
			};
			TexGuard p11StrongTex(gpu, uploadTensor(strongTensor));
			TexGuard p11ZeroTex(gpu, uploadTensor(zeroTensor));

			pl_frame srcFrame{};
			srcFrame.num_planes = 3;
			srcFrame.planes[0].texture = yTex.tex;  srcFrame.planes[0].components = 1; srcFrame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			srcFrame.planes[1].texture = cbTex.tex; srcFrame.planes[1].components = 1; srcFrame.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			srcFrame.planes[2].texture = crTex.tex; srcFrame.planes[2].components = 1; srcFrame.planes[2].component_mapping[0] = PL_CHANNEL_CR;
			srcFrame.repr.sys = PL_COLOR_SYSTEM_BT_709;
			srcFrame.repr.levels = PL_COLOR_LEVELS_LIMITED;
			srcFrame.repr.bits.sample_depth = 32;
			srcFrame.repr.bits.color_depth = 10;
			srcFrame.repr.bits.bit_shift = 0;
			srcFrame.color = pl_color_space_bt709;

			auto setupRig = [&](P10P11Rig& rig, pl_tex p11Tex, uint64_t seq) {
				Assert::IsTrue(rig.memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == Reg::Registered,
					L"P13 registered");
				Assert::IsTrue(rig.grainOwner.Register(rig.memo, W, H) == Reg::Registered, L"P10 registered");
				Assert::IsTrue(rig.grainOwner.RegisterChroma(rig.memo, CW, CH) == Reg::Registered, L"P10c registered");
				VpSkeleton::OwnerFill p11Fill;
				p11Fill.view = true;
				p11Fill.frameScoped = true;
				p11Fill.fill = [p11Tex, p11W, p11H, seq](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					if (req.seq != seq) return false;
					out.gpu.resource = const_cast<void*>(static_cast<const void*>(p11Tex));
					out.gpu.width = static_cast<uint32_t>(p11W);
					out.gpu.height = static_cast<uint32_t>(p11H);
					out.gpu.bytes = 0;
					return true;
				};
				Assert::IsTrue(rig.memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(p11Fill)) == Reg::Registered,
					L"P11 registered");
				Vpv::Capture::SourcePlaneSet set;
				set.seq = seq;
				set.planes = 3;
				set.tex[0] = yTex.tex; set.components[0] = 1;
				set.tex[1] = cbTex.tex; set.components[1] = 1;
				set.tex[2] = crTex.tex; set.components[2] = 1;
				set.rgb = false;
				set.repr = srcFrame.repr;
				set.origin = "vpdebander p10/p10c/p11 test";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&rig, set), L"3-plane float P13 offered");
			};

			auto zoneRms = [](const std::vector<float>& img, int w, int x0, int x1, int y0, int y1, float pedestal) -> double {
				double sum = 0.0;
				int n = 0;
				for (int y = y0; y < y1; ++y)
					for (int x = x0; x < x1; ++x)
					{
						const double d = static_cast<double>(img[static_cast<size_t>(y) * w + x] - pedestal);
						sum += d * d;
						++n;
					}
				return std::sqrt(sum / static_cast<double>(n));
			};
			auto rampStaircaseRms = [&](const std::vector<float>& img) -> double {
				std::vector<double> col;
				for (int x = 20; x < 76; ++x)
				{
					double m = 0.0;
					for (int y = 20; y < H - 20; ++y)
						m += static_cast<double>(img[static_cast<size_t>(y) * W + x]) / kCodeUnit;
					col.push_back(m / static_cast<double>(H - 40));
				}
				double sx = 0, sy = 0, sxx = 0, sxy = 0;
				const double k = static_cast<double>(col.size());
				for (size_t i = 0; i < col.size(); ++i) { sx += i; sy += col[i]; sxx += double(i) * i; sxy += i * col[i]; }
				const double b = (k * sxy - sx * sy) / (k * sxx - sx * sx), a = (sy - b * sx) / k;
				double e = 0.0;
				for (size_t i = 0; i < col.size(); ++i) e += (col[i] - a - b * i) * (col[i] - a - b * i);
				return std::sqrt(e / k);
			};

			VpDebander::Params params;
			params.thresholdCodes = 12.0;
			params.colorDepth = 10;
			params.radiusScale = 1.0;   // 16-px luma / 8-px chroma radius; splitScale == 1.0 for all planes
			params.grainGuard = true;
			params.grainSplit = true;
			params.sequence = 201u;

			// 1. Protected path: P10 (luma) + P10c (Cb/Cr) + strong P11 tensor.
			P10P11Rig strongRig(gpu);
			setupRig(strongRig, p11StrongTex.tex, params.sequence);
			params.memo = &strongRig.memo;

			DebandGuard debandStrong(gpu);
			pl_frame outStrong{};
			Assert::IsTrue(debandStrong.mod.Apply(gpu, dispatch, srcFrame, params, outStrong),
				ExtendedRangeGpuProbe::ToWide(debandStrong.mod.LastError()).c_str());
			Assert::AreEqual(3ull, debandStrong.mod.GrainGuardHits(), L"all 3 planes (Y, Cb, Cr) hit shared P10/P10c + P11 grain guard");
			Assert::AreEqual(0ull, debandStrong.mod.GrainGuardFallbacks(), L"zero grain-guard fallbacks when P10/P10c/P11 registered");
			Assert::AreEqual(uint64_t(1), strongRig.grainOwner.Computes(), L"P10 luma computed once");
			Assert::AreEqual(uint64_t(2), strongRig.grainOwner.ChromaComputes(), L"P10c chroma computed once per plane (Cb, Cr)");

			const std::vector<float> yStrong = downloadR32f(outStrong.planes[0].texture, W, H);
			const std::vector<float> cbStrong = downloadR32f(outStrong.planes[1].texture, CW, CH);
			const std::vector<float> crStrong = downloadR32f(outStrong.planes[2].texture, CW, CH);

			// 1a. Banding ramp in Zone 0 is smoothed.
			const double rampInRms = rampStaircaseRms(yData);
			const double rampOutRms = rampStaircaseRms(yStrong);
			Assert::IsTrue(rampInRms > 0.8 && rampOutRms < 0.55 * rampInRms,
				L"Zone 0 banding staircase is smoothed by >45% under P10+P11 grain guard");

			// 1b. Grain in Zone 1 is preserved on BOTH luma (P10) and chroma (P10c).
			const double yGrainIn = zoneRms(yData, W, 116, 172, 20, 108, 500.0f * kCodeUnit);
			const double yGrainStrong = zoneRms(yStrong, W, 116, 172, 20, 108, 500.0f * kCodeUnit);
			const double cbGrainIn = zoneRms(cbData, CW, 58, 86, 12, 52, 512.0f * kCodeUnit);
			const double cbGrainStrong = zoneRms(cbStrong, CW, 58, 86, 12, 52, 512.0f * kCodeUnit);
			const double crGrainIn = zoneRms(crData, CW, 58, 86, 12, 52, 512.0f * kCodeUnit);
			const double crGrainStrong = zoneRms(crStrong, CW, 58, 86, 12, 52, 512.0f * kCodeUnit);
			// DB-9 (P-REPAIR): the bar is the private split's (VpDebanderKeepsGrainWithoutVectors: 0.95..1.05), not 0.90 / 0.88.
			// Physics: the split passes the high band through exactly and debands only the P10 base, and Zone 1 is a flat pedestal
			// (its base is flat), so the grain RMS may move only by the base's own residual grain (a 6 px Gaussian of sigma-3 grain:
			// < 0.05 of its RMS); the upper bound catches added grain (the debander synthesises none).
			char grainText[200];
			snprintf(grainText, sizeof(grainText), "grain RMS kept: Y %.4f, Cb %.4f, Cr %.4f", yGrainStrong / yGrainIn,
				cbGrainStrong / cbGrainIn, crGrainStrong / crGrainIn);
			Logger::WriteMessage(grainText);
			const std::wstring wGrain(grainText, grainText + strlen(grainText));
			Assert::IsTrue(yGrainStrong > 0.95 * yGrainIn && yGrainStrong < 1.05 * yGrainIn, (L"P10 luma grain RMS in [0.95, 1.05]; " + wGrain).c_str());
			Assert::IsTrue(cbGrainStrong > 0.95 * cbGrainIn && cbGrainStrong < 1.05 * cbGrainIn, (L"P10c Cb grain RMS in [0.95, 1.05]; " + wGrain).c_str());
			Assert::IsTrue(crGrainStrong > 0.95 * crGrainIn && crGrainStrong < 1.05 * crGrainIn, (L"P10c Cr grain RMS in [0.95, 1.05]; " + wGrain).c_str());

			// 1c. Extended-range BTB (< 0.0) and WTW (> 1.0) in Zone 3 stay strictly unclamped on luma and chroma!
			float maxBtbY = -1e9f, minWtwY = 1e9f;
			for (int y = 12; y < 44; ++y)
				for (int x = 308; x < 364; ++x)
					maxBtbY = (std::max)(maxBtbY, yStrong[static_cast<size_t>(y) * W + x]);
			for (int y = 84; y < 116; ++y)
				for (int x = 308; x < 364; ++x)
					minWtwY = (std::min)(minWtwY, yStrong[static_cast<size_t>(y) * W + x]);
			Assert::IsTrue(maxBtbY < -0.10f, L"luma BTB (-0.15) stays strictly below 0.0 (unclamped)");
			Assert::IsTrue(minWtwY > 1.12f, L"luma WTW (+1.18) stays strictly above 1.0 (unclamped)");
			// DB-9 (P-REPAIR): a FLAT BTB / WTW patch has nothing to deband (avg == base == c), so it may not drift at all; the
			// bar is 1 code (1/1023). Reach of a P10 base read at a ring tap: the v3 half-plane blur r = V3HalfRadius(2.5) = 5
			// half px, so 2r + 1 (odd edge) + 1 (V3LowAt bilinear) + 1 (p10_base_at bilinear) = 13 full px; plus the ring
			// (16 px luma / 8 px chroma) the split's taps see 29 / 21 px, past this patch's 20 / 10 px gaps to the other half
			// and to Zone 2. Without a stop the halo beside an edge taller than ~3 thr is max m w(m) = 0.622 thr = 7.47 codes
			// (measured 5.68 / 7.46 / 7.46); with the split's tap edge stop (feet above 0.75 thr dropped) the patch reads only
			// flat taps and the expected drift is ~0. The old bars let -0.15 drift to -0.10 (51 codes).
			auto flatDrift = [](const std::vector<float>& img, int w, int x0, int x1, int y0, int y1, float level) {
				float worst = 0.0f;
				for (int y = y0; y < y1; ++y)
					for (int x = x0; x < x1; ++x)
						worst = (std::max)(worst, std::fabs(img[static_cast<size_t>(y) * w + x] - level));
				return worst;
			};
			const float driftBtbY = flatDrift(yStrong, W, 308, 364, 12, 44, -0.15f);
			const float driftWtwY = flatDrift(yStrong, W, 308, 364, 84, 116, 1.18f);
			const float driftBtbCb = flatDrift(cbStrong, CW, 154, 182, 6, 22, -0.12f);
			const float driftWtwCb = flatDrift(cbStrong, CW, 154, 182, 42, 58, 1.15f);
			char driftText[200];
			snprintf(driftText, sizeof(driftText), "flat drift (codes): Y BTB %.4f WTW %.4f, Cb BTB %.4f WTW %.4f", driftBtbY / kCodeUnit,
				driftWtwY / kCodeUnit, driftBtbCb / kCodeUnit, driftWtwCb / kCodeUnit);
			Logger::WriteMessage(driftText);
			const std::wstring wDrift(driftText, driftText + strlen(driftText));
			Assert::IsTrue(driftBtbY <= kCodeUnit && driftWtwY <= kCodeUnit, (L"luma flat BTB / WTW within 1 code; " + wDrift).c_str());
			Assert::IsTrue(driftBtbCb <= kCodeUnit && driftWtwCb <= kCodeUnit, (L"Cb flat BTB / WTW within 1 code; " + wDrift).c_str());
			// Negative control: the old bar admitted a 51-code drift; the new one rejects a drift of 2 codes on the same patch.
			std::vector<float> drifted = yStrong;
			for (int y = 12; y < 44; ++y)
				for (int x = 308; x < 364; ++x)
					drifted[static_cast<size_t>(y) * W + x] += 2.0f * kCodeUnit;
			Assert::IsTrue(flatDrift(drifted, W, 308, 364, 12, 44, -0.15f) > kCodeUnit, L"control: a 2-code drift fails the bar");

			float maxBtbCb = -1e9f, minWtwCb = 1e9f;
			for (int y = 6; y < 22; ++y)
				for (int x = 154; x < 182; ++x)
					maxBtbCb = (std::max)(maxBtbCb, cbStrong[static_cast<size_t>(y) * CW + x]);
			for (int y = 42; y < 58; ++y)
				for (int x = 154; x < 182; ++x)
					minWtwCb = (std::min)(minWtwCb, cbStrong[static_cast<size_t>(y) * CW + x]);
			Assert::IsTrue(maxBtbCb < -0.08f, L"chroma Cb BTB (-0.12) stays strictly below 0.0 (unclamped)");
			Assert::IsTrue(minWtwCb > 1.10f, L"chroma Cb WTW (+1.15) stays strictly above 1.0 (unclamped)");

			// 2. Negative control (a1): zero-tensor P11 vs strong-tensor P11 on the EXACT SAME input & P10/P10c split
			//    proves P11 re_s1 tensor genuinely drives directional contour protection in Zone 2 (x = 238..241).
			//    Under the split's halo stop (P-REPAIR BTB/WTW, spec REVISION 2, foot bound 0.75 thr = 9 codes) all four
			//    columns stay open: the 5-point diagonal second differences of the P10 base across the +28-code step stay
			//    within the bound there. The strong tensor puts the along-contour residual back (base == c) and keeps the
			//    contour (modelled mean error 0.003 code); the zero tensor leaves base = lowc and moves it (modelled 0.34
			//    code, up to 6.2 codes at x = 238 / 241), so the control is unchanged in form.
			P10P11Rig zeroP11Rig(gpu);
			VpDebander::Params zeroP11Params = params;
			zeroP11Params.sequence = 202u;
			setupRig(zeroP11Rig, p11ZeroTex.tex, zeroP11Params.sequence);
			zeroP11Params.memo = &zeroP11Rig.memo;

			DebandGuard debandZeroP11(gpu);
			pl_frame outZeroP11{};
			Assert::IsTrue(debandZeroP11.mod.Apply(gpu, dispatch, srcFrame, zeroP11Params, outZeroP11),
				ExtendedRangeGpuProbe::ToWide(debandZeroP11.mod.LastError()).c_str());
			Assert::AreEqual(3ull, debandZeroP11.mod.GrainGuardHits(), L"zero-tensor P11 still hits P10+P11 path");
			Assert::AreEqual(0ull, debandZeroP11.mod.GrainGuardFallbacks(), L"zero-tensor P11 has zero fallbacks");

			const std::vector<float> yZeroP11 = downloadR32f(outZeroP11.planes[0].texture, W, H);
			double strongEdgeErr = 0.0, zeroEdgeErr = 0.0, maxP11Delta = 0.0;
			int edgeCount = 0;
			for (int y = 24; y < H - 24; ++y)
			{
				for (int x = 238; x <= 241; ++x)
				{
					const size_t idx = static_cast<size_t>(y) * W + x;
					const double orig = static_cast<double>(yData[idx]) / kCodeUnit;
					const double sVal = static_cast<double>(yStrong[idx]) / kCodeUnit;
					const double zVal = static_cast<double>(yZeroP11[idx]) / kCodeUnit;
					strongEdgeErr += std::fabs(sVal - orig);
					zeroEdgeErr += std::fabs(zVal - orig);
					maxP11Delta = (std::max)(maxP11Delta, std::fabs(sVal - zVal));
					++edgeCount;
				}
			}
			strongEdgeErr /= static_cast<double>(edgeCount);
			zeroEdgeErr /= static_cast<double>(edgeCount);
			char contourText[160];
			snprintf(contourText, sizeof(contourText), "Zone 2 (codes): x 238..241 err strong %.4f zero %.4f, max P11 delta %.4f",
				strongEdgeErr, zeroEdgeErr, maxP11Delta);
			Logger::WriteMessage(contourText);
			Assert::IsTrue(maxP11Delta > 0.5,
				L"negative control: changing P11 re_s1 tensor from strong contour to zero measurably shifts contour pixels (>0.5 code)");
			Assert::IsTrue(strongEdgeErr < zeroEdgeErr,
				L"strong P11 directional tensor preserves the vertical contour strictly tighter than zero P11 tensor");

			// 3. Negative control (a2): absent products (memo=nullptr and unregistered memo) increment GrainGuardFallbacks()
			//    and populate non-empty LastGrainGuardFallback() (Rule 4 visible fallback).
			{
				VpDebander::Params nullParams = params;
				nullParams.memo = nullptr;
				DebandGuard debandNull(gpu);
				pl_frame outNull{};
				Assert::IsTrue(debandNull.mod.Apply(gpu, dispatch, srcFrame, nullParams, outNull),
					ExtendedRangeGpuProbe::ToWide(debandNull.mod.LastError()).c_str());
				Assert::AreEqual(0ull, debandNull.mod.GrainGuardHits(), L"memo=nullptr has 0 grain-guard hits");
				Assert::AreEqual(3ull, debandNull.mod.GrainGuardFallbacks(), L"memo=nullptr records 3 grain-guard fallbacks (Y, Cb, Cr)");
				Assert::IsFalse(debandNull.mod.LastGrainGuardFallback().empty(), L"memo=nullptr records visible fallback reason");

				VpSkeleton::SkeletonMemo emptyMemo;
				emptyMemo.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
				VpDebander::Params emptyParams = params;
				emptyParams.memo = &emptyMemo;
				DebandGuard debandEmpty(gpu);
				pl_frame outEmpty{};
				Assert::IsTrue(debandEmpty.mod.Apply(gpu, dispatch, srcFrame, emptyParams, outEmpty),
					ExtendedRangeGpuProbe::ToWide(debandEmpty.mod.LastError()).c_str());
				Assert::AreEqual(0ull, debandEmpty.mod.GrainGuardHits(), L"unregistered P10/P11 memo has 0 hits");
				Assert::AreEqual(3ull, debandEmpty.mod.GrainGuardFallbacks(), L"unregistered P10/P11 memo records 3 fallbacks");
				Assert::IsFalse(debandEmpty.mod.LastGrainGuardFallback().empty(), L"unregistered memo records visible fallback reason");
			}

			// 4. Negative control (b): unguarded deband (grainGuard=false) on the EXACT SAME grainy input
			//    loses significantly more luma & chroma grain RMS than P10/P10c+P11 grain-guarded deband.
			{
				VpDebander::Params unguardedParams = params;
				unguardedParams.grainGuard = false;
				unguardedParams.memo = nullptr;
				DebandGuard debandUnguarded(gpu);
				pl_frame outUnguarded{};
				Assert::IsTrue(debandUnguarded.mod.Apply(gpu, dispatch, srcFrame, unguardedParams, outUnguarded),
					ExtendedRangeGpuProbe::ToWide(debandUnguarded.mod.LastError()).c_str());
				const std::vector<float> yUnguarded = downloadR32f(outUnguarded.planes[0].texture, W, H);
				const std::vector<float> cbUnguarded = downloadR32f(outUnguarded.planes[1].texture, CW, CH);
				const double yGrainUnguarded = zoneRms(yUnguarded, W, 116, 172, 20, 108, 500.0f * kCodeUnit);
				const double cbGrainUnguarded = zoneRms(cbUnguarded, CW, 58, 86, 12, 52, 512.0f * kCodeUnit);
				Assert::IsTrue(yGrainUnguarded < 0.75 * yGrainIn && yGrainStrong > yGrainUnguarded * 1.25,
					L"negative control: unguarded deband crushes luma grain (<75%) while P10 grain guard preserves it");
				Assert::IsTrue(cbGrainUnguarded < 0.78 * cbGrainIn && cbGrainStrong > cbGrainUnguarded * 1.15,
					L"negative control: unguarded deband crushes chroma grain (<78%) while P10c grain guard preserves it");
			}

			strongRig.memo.OnSeal(params.sequence);
			zeroP11Rig.memo.OnSeal(zeroP11Params.sequence);
		}

		// P-REPAIR BTB/WTW (prepair-btb-drift-spec): the grain split (P10/P10c + P11) leaves no halo on a flat field beside a
		// strong edge. Physics: the split output is c + w (avg - base) with avg the mean of the P10 base at the 4 ring taps.
		// A base read reaches 13 full px (V3HalfRadius(2.5) = 5 half px: 2r + 1 + 1 + 1), so with the 16 px luma / 8 px
		// chroma ring the taps see the step's base tail up to 29 / 21 px away, while the flat pixel's own base is the flat
		// level; without a tap edge stop m = |base - avg| rises through the threshold band and the output moves by up to
		// max m w(m) = 0.622 thr = 7.47 codes (thr 12; modelled 7.47 on luma and chroma at the base commit). With the stop (a
		// pixel or tap pair whose 13 px foot shows a step above 0.75 thr is not used) every flat pixel either reads only flat
		// taps (avg == base) or is left as it is, so the bar is 1 code (1/1023) everywhere but the step column +/- 1.
		// Positive control: a 4-code / 16-px staircase more than 29 px from the step (x 20..162, the strong contour tensor
		// as in Zone 0 of the test above) is still smoothed by > 45 % (modelled 96 %, unchanged by the stop: its feet span
		// at most one 4-code step). Negative control: a 2-code offset injected into the flat output fails the bar.
		BEGIN_TEST_METHOD_ATTRIBUTE(VpDebanderSplitNoHaloBesideStrongEdge)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpDebanderSplitNoHaloBesideStrongEdge)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			namespace G = GrainSplit::Gpu;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();

			struct DispatchGuard
			{
				pl_dispatch dispatch = nullptr;
				explicit DispatchGuard(pl_dispatch d) : dispatch(d) {}
				~DispatchGuard() { if (dispatch) pl_dispatch_destroy(&dispatch); }
				DispatchGuard(const DispatchGuard&) = delete;
				DispatchGuard& operator=(const DispatchGuard&) = delete;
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
			struct DebandGuard
			{
				pl_gpu gpu = nullptr;
				VpDebander::Module mod;
				explicit DebandGuard(pl_gpu g) : gpu(g) {}
				~DebandGuard() { mod.Release(gpu); }
				DebandGuard(const DebandGuard&) = delete;
				DebandGuard& operator=(const DebandGuard&) = delete;
			};
			struct P10P11Rig
			{
				Vpv::Skeleton::OwnerGpuDevice ownerDev;
				VpSkeleton::SkeletonMemo memo;
				G::VariantOwner grainOwner;
				explicit P10P11Rig(pl_gpu g) : ownerDev(g)
				{
					memo.SetHost(this);
					memo.SetRenderThread(std::this_thread::get_id());
					memo.SetGpuDispatcherPresent(true);
					memo.SetGpuBudget(true, uint64_t(1) << 29);
					memo.SetGpuDevice(&ownerDev);
				}
				~P10P11Rig()
				{
					memo.ReleaseGpuSpots();
					Vpv::Capture::SourcePlanes::Forget(this);
					ownerDev.Release();
				}
				P10P11Rig(const P10P11Rig&) = delete;
				P10P11Rig& operator=(const P10P11Rig&) = delete;
			};

			DispatchGuard dispGuard(pl_dispatch_create(fixture.Log(), gpu));
			pl_dispatch dispatch = dispGuard.dispatch;
			Assert::IsNotNull(dispatch, L"pl_dispatch_create succeeded");

			const int W = 384, H = 128;
			const int CW = 192, CH = 64;
			const int stepX = 192, stepCX = 96;
			const float kCodeUnit = 1.0f / 1023.0f;

			// Picture A: flat 300 codes left of the step, flat 700 codes from it (luma at x = 192, Cb / Cr at x = 96).
			// Picture B: the same step and chroma, with a 4-code / 16-px staircase on the left side of the luma.
			std::vector<float> yA(static_cast<size_t>(W) * H, 0.0f), yB(static_cast<size_t>(W) * H, 0.0f);
			std::vector<float> cA(static_cast<size_t>(CW) * CH, 0.0f);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					yA[static_cast<size_t>(y) * W + x] = (x < stepX ? 300.0f : 700.0f) * kCodeUnit;
					yB[static_cast<size_t>(y) * W + x] = (x < stepX ? 300.0f + 4.0f * static_cast<float>(x / 16) : 700.0f) * kCodeUnit;
				}
			for (int y = 0; y < CH; ++y)
				for (int x = 0; x < CW; ++x)
					cA[static_cast<size_t>(y) * CW + x] = (x < stepCX ? 300.0f : 700.0f) * kCodeUnit;

			pl_fmt r32fFmt = pl_find_named_fmt(gpu, "r32f");
			pl_fmt rgba32fFmt = pl_find_named_fmt(gpu, "rgba32f");
			Assert::IsNotNull(r32fFmt, L"r32f format available");
			Assert::IsNotNull(rgba32fFmt, L"rgba32f format available");
			auto uploadR32f = [&](int w, int h, const std::vector<float>& data) {
				pl_tex_params p{};
				p.w = w; p.h = h; p.format = r32fFmt; p.sampleable = true; p.initial_data = data.data();
				pl_tex t = pl_tex_create(gpu, &p);
				Assert::IsNotNull(t, L"r32f upload texture created");
				return t;
			};
			auto downloadR32f = [&](pl_tex tex, int w, int h) {
				pl_tex_params rp{};
				rp.w = w; rp.h = h; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				TexGuard readable(gpu, pl_tex_create(gpu, &rp));
				Assert::IsNotNull(readable.tex, L"readable float blit target created");
				pl_tex_blit_params bp{};
				bp.src = tex;
				bp.dst = readable.tex;
				pl_tex_blit(gpu, &bp);
				pl_gpu_finish(gpu);
				std::vector<float> out(static_cast<size_t>(w) * h, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = readable.tex;
				dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"r32f download succeeded");
				return out;
			};
			TexGuard yATex(gpu, uploadR32f(W, H, yA));
			TexGuard yBTex(gpu, uploadR32f(W, H, yB));
			TexGuard cbTex(gpu, uploadR32f(CW, CH, cA));
			TexGuard crTex(gpu, uploadR32f(CW, CH, cA));

			// P11 re_s1 (jxx, jyy, jxy, lap_e): zero tensor (the spec's rig) and the strong vertical-contour tensor of Zone 0.
			const int p11Block = RegionEvidence::BlockSizeFor(H);
			const int p11W = (W + p11Block - 1) / p11Block;
			const int p11H = (H + p11Block - 1) / p11Block;
			const std::vector<float> zeroTensor(static_cast<size_t>(p11W) * p11H * 4u, 0.0f);
			std::vector<float> strongTensor(static_cast<size_t>(p11W) * p11H * 4u, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(p11W) * p11H; ++i)
			{
				strongTensor[i * 4u + 0u] = 1000.0f;   // jxx: vertical contours (the staircase's bands)
				strongTensor[i * 4u + 3u] = 100.0f;    // lap_e: below the texture damp (thr_local stays thr)
			}
			auto uploadTensor = [&](const std::vector<float>& tdata) {
				pl_tex_params tp{};
				tp.w = p11W; tp.h = p11H; tp.format = rgba32fFmt; tp.sampleable = true; tp.initial_data = tdata.data();
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t, L"P11 re_s1 rgba32f texture created");
				return t;
			};
			TexGuard p11ZeroTex(gpu, uploadTensor(zeroTensor));
			TexGuard p11StrongTex(gpu, uploadTensor(strongTensor));

			auto frameOf = [&](pl_tex yTex) {
				pl_frame f{};
				f.num_planes = 3;
				f.planes[0].texture = yTex;      f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.planes[1].texture = cbTex.tex; f.planes[1].components = 1; f.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				f.planes[2].texture = crTex.tex; f.planes[2].components = 1; f.planes[2].component_mapping[0] = PL_CHANNEL_CR;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 32;
				f.repr.bits.color_depth = 10;
				f.repr.bits.bit_shift = 0;
				f.color = pl_color_space_bt709;
				return f;
			};
			auto setupRig = [&](P10P11Rig& rig, pl_tex p11Tex, const pl_frame& frame, uint64_t seq) {
				Assert::IsTrue(rig.memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == Reg::Registered,
					L"P13 registered");
				Assert::IsTrue(rig.grainOwner.Register(rig.memo, W, H) == Reg::Registered, L"P10 registered");
				Assert::IsTrue(rig.grainOwner.RegisterChroma(rig.memo, CW, CH) == Reg::Registered, L"P10c registered");
				VpSkeleton::OwnerFill p11Fill;
				p11Fill.view = true;
				p11Fill.frameScoped = true;
				p11Fill.fill = [p11Tex, p11W, p11H, seq](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					if (req.seq != seq) return false;
					out.gpu.resource = const_cast<void*>(static_cast<const void*>(p11Tex));
					out.gpu.width = static_cast<uint32_t>(p11W);
					out.gpu.height = static_cast<uint32_t>(p11H);
					out.gpu.bytes = 0;
					return true;
				};
				Assert::IsTrue(rig.memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(p11Fill)) == Reg::Registered,
					L"P11 registered");
				Vpv::Capture::SourcePlaneSet set;
				set.seq = seq;
				set.planes = 3;
				set.tex[0] = frame.planes[0].texture; set.components[0] = 1;
				set.tex[1] = frame.planes[1].texture; set.components[1] = 1;
				set.tex[2] = frame.planes[2].texture; set.components[2] = 1;
				set.rgb = false;
				set.repr = frame.repr;
				set.origin = "vpdebander split halo test";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&rig, set), L"3-plane float P13 offered");
			};

			// Largest |out - in| in codes over columns [x0, x1), every row, skipping the step column +/- 1.
			auto haloCodes = [](const std::vector<float>& out, const std::vector<float>& in, int w, int h, int x0, int x1, int step) {
				float worst = 0.0f;
				for (int y = 0; y < h; ++y)
					for (int x = x0; x < x1; ++x)
					{
						if (x >= step - 1 && x <= step + 1) continue;
						const size_t i = static_cast<size_t>(y) * w + x;
						worst = (std::max)(worst, std::fabs(out[i] - in[i]));
					}
				return static_cast<double>(worst) * 1023.0;
			};
			auto staircaseRms = [&](const std::vector<float>& img) -> double {
				std::vector<double> col;
				for (int x = 20; x < 163; ++x)
				{
					double m = 0.0;
					for (int y = 20; y < H - 20; ++y)
						m += static_cast<double>(img[static_cast<size_t>(y) * W + x]) / kCodeUnit;
					col.push_back(m / static_cast<double>(H - 40));
				}
				double sx = 0, sy = 0, sxx = 0, sxy = 0;
				const double k = static_cast<double>(col.size());
				for (size_t i = 0; i < col.size(); ++i) { sx += i; sy += col[i]; sxx += double(i) * i; sxy += i * col[i]; }
				const double b = (k * sxy - sx * sy) / (k * sxx - sx * sx), a = (sy - b * sx) / k;
				double e = 0.0;
				for (size_t i = 0; i < col.size(); ++i) e += (col[i] - a - b * i) * (col[i] - a - b * i);
				return std::sqrt(e / k);
			};

			VpDebander::Params params;
			params.thresholdCodes = 12.0;
			params.colorDepth = 10;
			params.radiusScale = 1.0;   // 16-px luma / 8-px chroma radius; splitScale == 1.0 for all planes
			params.grainGuard = true;
			params.grainSplit = true;

			// 1. Picture A, zero-tensor P11: no halo on either flat side, luma and chroma.
			const pl_frame frameA = frameOf(yATex.tex);
			P10P11Rig rigA(gpu);
			VpDebander::Params paramsA = params;
			paramsA.sequence = 301u;
			setupRig(rigA, p11ZeroTex.tex, frameA, paramsA.sequence);
			paramsA.memo = &rigA.memo;
			DebandGuard debandA(gpu);
			pl_frame outA{};
			Assert::IsTrue(debandA.mod.Apply(gpu, dispatch, frameA, paramsA, outA), ExtendedRangeGpuProbe::ToWide(debandA.mod.LastError()).c_str());
			Assert::AreEqual(3ull, debandA.mod.GrainGuardHits(), L"all 3 planes take the P10/P10c + P11 split (not the BBAND path)");
			Assert::AreEqual(0ull, debandA.mod.GrainGuardFallbacks(), L"zero grain-guard fallbacks");
			const std::vector<float> yOutA = downloadR32f(outA.planes[0].texture, W, H);
			const std::vector<float> cbOutA = downloadR32f(outA.planes[1].texture, CW, CH);
			const std::vector<float> crOutA = downloadR32f(outA.planes[2].texture, CW, CH);
			const double haloY = haloCodes(yOutA, yA, W, H, 0, W, stepX);
			const double haloCb = haloCodes(cbOutA, cA, CW, CH, 0, CW, stepCX);
			const double haloCr = haloCodes(crOutA, cA, CW, CH, 0, CW, stepCX);
			char haloText[200];
			snprintf(haloText, sizeof(haloText), "halo beside a 400-code step (codes): Y %.4f Cb %.4f Cr %.4f", haloY, haloCb, haloCr);
			Logger::WriteMessage(haloText);
			const std::wstring wHalo(haloText, haloText + strlen(haloText));
			Assert::IsTrue(haloY <= 1.0, (L"luma: no halo beside the step (<= 1 code); " + wHalo).c_str());
			Assert::IsTrue(haloCb <= 1.0, (L"Cb: no halo beside the step (<= 1 code); " + wHalo).c_str());
			Assert::IsTrue(haloCr <= 1.0, (L"Cr: no halo beside the step (<= 1 code); " + wHalo).c_str());

			// Negative control: a 2-code offset on part of the flat output fails the same bar.
			{
				std::vector<float> offset = yOutA;
				for (int y = 40; y < 80; ++y)
					for (int x = 100; x < 140; ++x)
						offset[static_cast<size_t>(y) * W + x] += 2.0f * kCodeUnit;
				Assert::IsTrue(haloCodes(offset, yA, W, H, 0, W, stepX) > 1.0, L"control: a 2-code offset fails the 1-code bar");
			}

			// 2. Picture B, strong contour tensor: the staircase > 29 px from the step is still debanded, and the flat side
			//    beyond the step has no halo under this tensor either.
			const pl_frame frameB = frameOf(yBTex.tex);
			P10P11Rig rigB(gpu);
			VpDebander::Params paramsB = params;
			paramsB.sequence = 302u;
			setupRig(rigB, p11StrongTex.tex, frameB, paramsB.sequence);
			paramsB.memo = &rigB.memo;
			DebandGuard debandB(gpu);
			pl_frame outB{};
			Assert::IsTrue(debandB.mod.Apply(gpu, dispatch, frameB, paramsB, outB), ExtendedRangeGpuProbe::ToWide(debandB.mod.LastError()).c_str());
			Assert::AreEqual(3ull, debandB.mod.GrainGuardHits(), L"picture B: all 3 planes take the P10/P10c + P11 split");
			Assert::AreEqual(0ull, debandB.mod.GrainGuardFallbacks(), L"picture B: zero grain-guard fallbacks");
			const std::vector<float> yOutB = downloadR32f(outB.planes[0].texture, W, H);
			const double stairIn = staircaseRms(yB);
			const double stairOut = staircaseRms(yOutB);
			const double haloB = haloCodes(yOutB, yB, W, H, stepX, W, stepX);
			char stairText[200];
			snprintf(stairText, sizeof(stairText), "staircase x 20..162 RMS (codes): in %.4f out %.4f; flat side halo %.4f", stairIn, stairOut, haloB);
			Logger::WriteMessage(stairText);
			const std::wstring wStair(stairText, stairText + strlen(stairText));
			Assert::IsTrue(stairIn > 0.8 && stairOut < 0.55 * stairIn, (L"positive control: the staircase is smoothed by > 45 %; " + wStair).c_str());
			Assert::IsTrue(haloB <= 1.0, (L"strong tensor: no halo on the flat side beyond the step; " + wStair).c_str());

			rigA.memo.OnSeal(paramsA.sequence);
			rigB.memo.OnSeal(paramsB.sequence);
		}

		// W23-Fix2 BLOCKER-1 & MED-2 regression, CF-D item 1 contract (cf-d-spec.md; the private split is deleted; OQ1 = option 1):
		// (1) Native RGB plane. Under CF-D D the shared P10 (per R, G, B component) and P11 (from Y') DO serve RGB; this pause case is
		//     valid only because it runs with NO memo (so no RGB owner is reachable): the plane is returned unchanged, bit for bit,
		//     and engages deband.grain_products_missing (was: the private coarse tensor prepass, checked through the deleted
		//     SplitTensorTextureForTest). Served control in the same part: the same RGB frame with the RGB owners registered (P13,
		//     P10 variant owner, P11 owner) changes pixels in its banded region and engages no row, so the pause is a real pause.
		// (2) P010/P210 2-component CbCr plane acquires BOTH Cb (plane 1, comp 0) and Cr (plane 2, comp 1)
		//     from kP10cGrainSplitChroma + P11 with ZERO private passes (pass census), while preserving grain and smoothing
		//     bands on both chroma components; same-input negative control without the memo: both planes unchanged, with the
		//     visible fallbacks, and still no private pass.
		BEGIN_TEST_METHOD_ATTRIBUTE(VpDebanderRgbPausesUnchangedAndP010CbCrDualP10cRunsNoPrivatePass)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpDebanderRgbPausesUnchangedAndP010CbCrDualP10cRunsNoPrivatePass)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			namespace G = GrainSplit::Gpu;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();

			struct DispatchGuard
			{
				pl_dispatch dispatch = nullptr;
				explicit DispatchGuard(pl_dispatch d) : dispatch(d) {}
				~DispatchGuard() { if (dispatch) pl_dispatch_destroy(&dispatch); }
				DispatchGuard(const DispatchGuard&) = delete;
				DispatchGuard& operator=(const DispatchGuard&) = delete;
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
			struct DebandGuard
			{
				pl_gpu gpu = nullptr;
				VpDebander::Module mod;
				explicit DebandGuard(pl_gpu g) : gpu(g) {}
				~DebandGuard() { mod.Release(gpu); }
				DebandGuard(const DebandGuard&) = delete;
				DebandGuard& operator=(const DebandGuard&) = delete;
			};
			struct Rig
			{
				Vpv::Skeleton::OwnerGpuDevice ownerDev;
				VpSkeleton::SkeletonMemo memo;
				G::VariantOwner grainOwner;
				explicit Rig(pl_gpu g) : ownerDev(g)
				{
					memo.SetHost(this);
					memo.SetRenderThread(std::this_thread::get_id());
					memo.SetGpuDispatcherPresent(true);
					memo.SetGpuBudget(true, uint64_t(1) << 29);
					memo.SetGpuDevice(&ownerDev);
				}
				~Rig()
				{
					memo.ReleaseGpuSpots();
					Vpv::Capture::SourcePlanes::Forget(this);
					ownerDev.Release();
				}
				Rig(const Rig&) = delete;
				Rig& operator=(const Rig&) = delete;
			};

			DispatchGuard dispGuard(pl_dispatch_create(fixture.Log(), gpu));
			pl_dispatch dispatch = dispGuard.dispatch;
			Assert::IsNotNull(dispatch, L"pl_dispatch_create succeeded");

			// --- Part 1: Native RGB plane (rgba16): no memo -> a visible pause, bit for bit; with the RGB owners -> debanded ---
			{
				const int W = 256, H = 128;
				const int hw = (W + 1) / 2, hh = (H + 1) / 2;
				const int tb = GrainPreserve::SplitTensorHalfBlock(1.0);
				const int expectedTw = (hw + tb - 1) / tb;
				const int expectedTh = (hh + tb - 1) / tb;

				GrainModel::Image gImg(W, H);
				std::mt19937 rng(9191u);
				const GrainModel::Image noise = GrainModel::Grain(W, H, 2.0, false, rng);
				std::vector<uint16_t> rgba(static_cast<size_t>(W) * H * 4u, 65535u);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						const double band = 4.0 * std::round((400.0 + 4.0 * x / 16.0) / 4.0);
						const double code10 = (std::min)(1023.0, (std::max)(0.0, std::round(band + noise.at(x, y))));
						gImg.at(x, y) = code10;
						const uint16_t u16 = static_cast<uint16_t>(static_cast<int>(code10) << 6);
						const size_t base = (static_cast<size_t>(y) * W + x) * 4u;
						rgba[base + 0] = u16;
						rgba[base + 1] = u16;
						rgba[base + 2] = u16;
						rgba[base + 3] = 65535u;
					}
				}
				pl_tex_params tp{};
				tp.w = W; tp.h = H;
				tp.format = pl_find_named_fmt(gpu, "rgba16");
				tp.blit_src = true;   // CF-D A: the paused RGB plane IS this texture (read back below)
				tp.sampleable = true;
				tp.initial_data = rgba.data();
				Assert::IsNotNull(tp.format, L"rgba16 format available");
				TexGuard rgbTex(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(rgbTex.tex, L"RGB source texture created");

				pl_frame rgbFrame{};
				rgbFrame.num_planes = 1;
				rgbFrame.planes[0].texture = rgbTex.tex;
				rgbFrame.planes[0].components = 3;
				rgbFrame.planes[0].component_mapping[0] = PL_CHANNEL_R;
				rgbFrame.planes[0].component_mapping[1] = PL_CHANNEL_G;
				rgbFrame.planes[0].component_mapping[2] = PL_CHANNEL_B;
				rgbFrame.repr.sys = PL_COLOR_SYSTEM_RGB;
				rgbFrame.repr.levels = PL_COLOR_LEVELS_FULL;
				rgbFrame.repr.bits.sample_depth = 16;
				rgbFrame.repr.bits.color_depth = 10;
				rgbFrame.repr.bits.bit_shift = 6;
				rgbFrame.color = pl_color_space_srgb;

				VpDebander::Params p;
				p.thresholdCodes = VpDebander::Strength(8.0, 10, 0.0, true);
				p.colorDepth = 10;
				p.radiusScale = 2.0;   // matches 2160-line grain scale 1.0, radius 32 px
				p.grainGuard = true;
				p.grainSplit = true;

				DebandGuard debandRgb(gpu);
				pl_frame outRgb{};
				{
					VpvTestSupport::PassCensus census(dispatch);
					Assert::IsTrue(debandRgb.mod.Apply(gpu, dispatch, rgbFrame, p, outRgb),
						ExtendedRangeGpuProbe::ToWide(debandRgb.mod.LastError()).c_str());
					Assert::AreEqual(0, census.PrivateSplitPasses(), L"RGB: no private low band / contour tensor pass");
				}
				Assert::IsFalse(debandRgb.mod.LastGrainGuardFallback().empty() && debandRgb.mod.LastBandMemoFallback().empty(),
					L"RGB: the pause is visible (a reason)");
				(void)expectedTw;
				(void)expectedTh;

				pl_tex_params rp{};
				rp.w = W; rp.h = H; rp.format = outRgb.planes[0].texture->params.format; rp.host_readable = true; rp.blit_dst = true;
				TexGuard readable(gpu, pl_tex_create(gpu, &rp));
				Assert::IsNotNull(readable.tex, L"RGB readable target created");
				pl_tex_blit_params bp{}; bp.src = outRgb.planes[0].texture; bp.dst = readable.tex;
				pl_tex_blit(gpu, &bp);
				pl_gpu_finish(gpu);
				std::vector<uint16_t> outRaw(static_cast<size_t>(W) * H * 4u, 0u);
				pl_tex_transfer_params dl{}; dl.tex = readable.tex; dl.ptr = outRaw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"RGB output download succeeded");

				// CF-D: the RGB plane is the input, bit for bit (rgba holds the uploaded texels), and the row the entrance segment syncs
				// from this reason (EntranceSegment::Deband: FallbackCatalog::DebandGrainProductsMissing) is engaged.
				Assert::IsTrue(outRaw == rgba, L"RGB: the plane is returned unchanged (never debanded without the shared grain split)");
				const FallbackCatalog::Decision pausedRow = FallbackCatalog::DebandGrainProductsMissing(debandRgb.mod.GrainProductsMissingReason());
				Assert::IsTrue(pausedRow.engaged && pausedRow.id == std::string("deband.grain_products_missing"),
					L"RGB pause: the deband.grain_products_missing row is engaged");

				// Served control: the same RGB frame on a memo with the RGB owners (CF-D D3): the plane is debanded in its banded region
				// (the whole picture is 4-code stairs), no reason, and the row is released.
				Rig rgbRig(gpu);
				Assert::IsTrue(rgbRig.memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == Reg::Registered, L"served RGB: P13");
				Assert::IsTrue(rgbRig.grainOwner.Register(rgbRig.memo, W, H) == Reg::Registered, L"served RGB: P10 variant owner");
				Assert::IsTrue(rgbRig.memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
					Vpv::Regions::kP11CropUnit, Vpv::Regions::MakeP11CropOwnerFill()) == Reg::Registered, L"served RGB: P11 owner");
				const uint64_t kRgbSeq = 7301u;
				Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&rgbRig, kRgbSeq, 0, rgbFrame), L"served RGB: P13 offer");
				VpDebander::Params pServed = p;
				pServed.memo = &rgbRig.memo;
				pServed.sequence = kRgbSeq;
				DebandGuard debandServed(gpu);
				pl_frame outServed{};
				{
					VpvTestSupport::PassCensus census(dispatch);
					Assert::IsTrue(debandServed.mod.Apply(gpu, dispatch, rgbFrame, pServed, outServed),
						ExtendedRangeGpuProbe::ToWide(debandServed.mod.LastError()).c_str());
					Assert::AreEqual(0, census.PrivateSplitPasses(), L"served RGB: no private pass");
				}
				Assert::IsTrue(debandServed.mod.LastGrainGuardFallback().empty() && debandServed.mod.LastBandMemoFallback().empty(),
					ExtendedRangeGpuProbe::ToWide("served RGB: the shared products were read: " + debandServed.mod.LastGrainGuardFallback()
						+ " / " + debandServed.mod.LastBandMemoFallback()).c_str());
				Assert::IsFalse(FallbackCatalog::DebandGrainProductsMissing(debandServed.mod.GrainProductsMissingReason()).engaged,
					L"served RGB: the row is released");
				pl_tex_params srp{};
				srp.w = W; srp.h = H; srp.format = outServed.planes[0].texture->params.format; srp.host_readable = true; srp.blit_dst = true;
				TexGuard servedReadable(gpu, pl_tex_create(gpu, &srp));
				Assert::IsNotNull(servedReadable.tex, L"served RGB readable target created");
				Assert::IsTrue(outServed.planes[0].texture->params.blit_src, L"served RGB: the debanded plane is blittable");
				pl_tex_blit_params sbp{}; sbp.src = outServed.planes[0].texture; sbp.dst = servedReadable.tex;
				pl_tex_blit(gpu, &sbp);
				pl_gpu_finish(gpu);
				Assert::AreEqual(static_cast<int>(sizeof(uint16_t) * 4u), static_cast<int>(srp.format->texel_size), L"served RGB: rgba16 output");
				std::vector<uint16_t> servedRaw(static_cast<size_t>(W) * H * 4u, 0u);
				pl_tex_transfer_params sdl{}; sdl.tex = servedReadable.tex; sdl.ptr = servedRaw.data();
				Assert::IsTrue(pl_tex_download(gpu, &sdl), L"served RGB output download succeeded");
				int changedRgb = 0;
				for (size_t i = 0; i < servedRaw.size(); ++i)
					changedRgb += (i % 4u != 3u && servedRaw[i] != rgba[i]) ? 1 : 0;
				Assert::IsTrue(changedRgb > 0, L"served RGB control: the banded RGB picture is debanded (the pause above is a real pause)");
				rgbRig.memo.OnSeal(kRgbSeq);
			}

			// --- Part 2: P010/P210 2-component CbCr hits dual kP10cGrainSplitChroma + P11 with ZERO private SplitLowBand passes ---
			{
				const int W = 256, H = 128;
				const int CW = 128, CH = 64;
				std::vector<uint16_t> yRaw(static_cast<size_t>(W) * H, 0u);
				std::vector<uint16_t> uvRaw(static_cast<size_t>(CW) * CH * 2u, 0u);
				std::mt19937 rngY(20261u), rngCb(20262u), rngCr(20263u);
				std::normal_distribution<double> grainDist(0.0, 3.0);

				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						const double code = (x < W / 2)
							? (320.0 + 4.0 * static_cast<double>(x / 16))
							: (500.0 + grainDist(rngY));
						const int c10 = (std::min)(1023, (std::max)(0, static_cast<int>(std::lround(code))));
						yRaw[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(c10 << 6);
					}
				for (int y = 0; y < CH; ++y)
					for (int x = 0; x < CW; ++x)
					{
						const double cb = (x < CW / 2)
							? (480.0 + 4.0 * static_cast<double>(x / 8))
							: (512.0 + grainDist(rngCb));
						const double cr = (x < CW / 2)
							? (520.0 + 4.0 * static_cast<double>(x / 8))
							: (512.0 + grainDist(rngCr));
						const int cb10 = (std::min)(1023, (std::max)(0, static_cast<int>(std::lround(cb))));
						const int cr10 = (std::min)(1023, (std::max)(0, static_cast<int>(std::lround(cr))));
						const size_t idx = (static_cast<size_t>(y) * CW + x) * 2u;
						uvRaw[idx + 0] = static_cast<uint16_t>(cb10 << 6);
						uvRaw[idx + 1] = static_cast<uint16_t>(cr10 << 6);
					}

				pl_tex_params yp{};
				yp.w = W; yp.h = H; yp.format = pl_find_named_fmt(gpu, "r16"); yp.sampleable = true; yp.initial_data = yRaw.data();
				pl_tex_params uvp{};
				uvp.w = CW; uvp.h = CH; uvp.format = pl_find_named_fmt(gpu, "rg16"); uvp.sampleable = true; uvp.initial_data = uvRaw.data();
				Assert::IsTrue(yp.format && uvp.format, L"r16/rg16 formats available");
				TexGuard yTex(gpu, pl_tex_create(gpu, &yp));
				TexGuard uvTex(gpu, pl_tex_create(gpu, &uvp));
				Assert::IsTrue(yTex.tex && uvTex.tex, L"P010 Y and CbCr textures created");

				const int p11Block = RegionEvidence::BlockSizeFor(H);
				const int p11W = (W + p11Block - 1) / p11Block;
				const int p11H = (H + p11Block - 1) / p11Block;
				std::vector<float> p11Data(static_cast<size_t>(p11W) * p11H * 4u, 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(p11W) * p11H; ++i)
					p11Data[i * 4u + 0u] = 100.0f;
				pl_tex_params p11p{};
				p11p.w = p11W; p11p.h = p11H; p11p.format = pl_find_named_fmt(gpu, "rgba32f"); p11p.sampleable = true; p11p.initial_data = p11Data.data();
				TexGuard p11Tex(gpu, pl_tex_create(gpu, &p11p));
				Assert::IsNotNull(p11Tex.tex, L"P11 texture created");

				pl_frame p010{};
				p010.num_planes = 2;
				p010.planes[0].texture = yTex.tex; p010.planes[0].components = 1; p010.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				p010.planes[1].texture = uvTex.tex; p010.planes[1].components = 2;
				p010.planes[1].component_mapping[0] = PL_CHANNEL_CB; p010.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				p010.repr.sys = PL_COLOR_SYSTEM_BT_709;
				p010.repr.levels = PL_COLOR_LEVELS_LIMITED;
				p010.repr.bits.sample_depth = 16;
				p010.repr.bits.color_depth = 10;
				p010.repr.bits.bit_shift = 6;
				p010.color = pl_color_space_bt709;

				const uint64_t kSeq = 301u;
				Rig rig(gpu);
				Assert::IsTrue(rig.memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == Reg::Registered);
				Assert::IsTrue(rig.grainOwner.Register(rig.memo, W, H) == Reg::Registered);
				Assert::IsTrue(rig.grainOwner.RegisterChroma(rig.memo, CW, CH) == Reg::Registered);
				VpSkeleton::OwnerFill p11Fill;
				p11Fill.view = true;
				p11Fill.frameScoped = true;
				pl_tex p11Ptr = p11Tex.tex;
				p11Fill.fill = [p11Ptr, p11W, p11H, kSeq](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					if (req.seq != kSeq) return false;
					out.gpu.resource = const_cast<void*>(static_cast<const void*>(p11Ptr));
					out.gpu.width = static_cast<uint32_t>(p11W);
					out.gpu.height = static_cast<uint32_t>(p11H);
					out.gpu.bytes = 0;
					return true;
				};
				Assert::IsTrue(rig.memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(p11Fill)) == Reg::Registered);

				Vpv::Capture::SourcePlaneSet set;
				set.seq = kSeq;
				set.planes = 2;
				set.tex[0] = yTex.tex; set.components[0] = 1;
				set.tex[1] = uvTex.tex; set.components[1] = 2;
				set.rgb = false;
				set.repr = p010.repr;
				set.origin = "vpdebander p010 dual-p10c test";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&rig, set), L"P010 P13 offered");

				VpDebander::Params p;
				p.thresholdCodes = 12.0;
				p.colorDepth = 10;
				p.radiusScale = 1.0;
				p.grainGuard = true;
				p.grainSplit = true;
				p.sequence = kSeq;
				p.memo = &rig.memo;

				DebandGuard debandP010(gpu);
				pl_frame outP010{};
				VpvTestSupport::PassCensus censusP010(dispatch);
				Assert::IsTrue(debandP010.mod.Apply(gpu, dispatch, p010, p, outP010),
					ExtendedRangeGpuProbe::ToWide(debandP010.mod.LastError()).c_str());

				// Protected path proofs: ZERO fallbacks, ZERO private SplitLowBand / splitTensor textures allocated!
				Assert::AreEqual(2ull, debandP010.mod.GrainGuardHits(), L"both Y and 2-component CbCr hit shared P10/P10c + P11");
				Assert::AreEqual(0ull, debandP010.mod.GrainGuardFallbacks(), L"zero grain-guard fallbacks on P010");
				Assert::AreEqual(0ull, debandP010.mod.BandMemoFallbacks(), L"zero BandMemo/SplitLowBand fallbacks on P010");
				Assert::AreEqual(0, censusP010.PrivateSplitPasses(), L"no private low band / contour tensor pass for Y or CbCr");
				Assert::AreEqual(2, censusP010.MainSplitPasses(), L"control: the census sees the Y and CbCr main passes");
				censusP010.Clear();
				Assert::AreEqual(uint64_t(1), rig.grainOwner.Computes(), L"P10 luma computed once");
				Assert::AreEqual(uint64_t(1), rig.grainOwner.ChromaPairComputes(), L"P10c fused CbCr pair computed once (P3-OPPORTUNITY-1c)");
				Assert::AreEqual(uint64_t(0), rig.grainOwner.ChromaComputes(), L"zero separate per-channel P10c computes when fused CbCr runs");

				// Download CbCr output and confirm grain preservation on BOTH Cb and Cr components.
				pl_tex_params urp{};
				urp.w = CW; urp.h = CH; urp.format = outP010.planes[1].texture->params.format; urp.host_readable = true; urp.blit_dst = true;
				TexGuard uvReadable(gpu, pl_tex_create(gpu, &urp));
				Assert::IsNotNull(uvReadable.tex, L"CbCr readable target created");
				pl_tex_blit_params ubp{}; ubp.src = outP010.planes[1].texture; ubp.dst = uvReadable.tex;
				pl_tex_blit(gpu, &ubp);
				pl_gpu_finish(gpu);
				std::vector<uint16_t> uvOut(static_cast<size_t>(CW) * CH * 2u, 0u);
				pl_tex_transfer_params udl{}; udl.tex = uvReadable.tex; udl.ptr = uvOut.data();
				Assert::IsTrue(pl_tex_download(gpu, &udl), L"CbCr output download succeeded");

				auto compRms = [&](const std::vector<uint16_t>& buf, int comp) {
					double sq = 0.0;
					int n = 0;
					for (int y = 12; y < CH - 12; ++y)
						for (int x = CW / 2 + 12; x < CW - 12; ++x)
						{
							const double c = static_cast<double>(buf[(static_cast<size_t>(y) * CW + x) * 2u + comp]) / 64.0 - 512.0;
							sq += c * c;
							++n;
						}
					return std::sqrt(sq / static_cast<double>(n));
				};
				Assert::IsTrue(compRms(uvOut, 0) > 0.88 * compRms(uvRaw, 0), L"dual P10c preserves >88% Cb grain RMS");
				Assert::IsTrue(compRms(uvOut, 1) > 0.88 * compRms(uvRaw, 1), L"dual P10c preserves >88% Cr grain RMS");

				// Negative control: same P010 frame with memo=nullptr: no shared products, so both planes are returned unchanged (CF-D),
				// the fallbacks are visible, and still no private pass runs.
				VpDebander::Params pFallback = p;
				pFallback.memo = nullptr;
				DebandGuard debandFb(gpu);
				pl_frame outFb{};
				Assert::IsTrue(debandFb.mod.Apply(gpu, dispatch, p010, pFallback, outFb),
					ExtendedRangeGpuProbe::ToWide(debandFb.mod.LastError()).c_str());
				Assert::AreEqual(0ull, debandFb.mod.GrainGuardHits(), L"negative control: memo=nullptr has 0 hits");
				Assert::AreEqual(2ull, debandFb.mod.GrainGuardFallbacks(), L"negative control: memo=nullptr trips 2 grain-guard fallbacks");
				Assert::AreEqual(2ull, debandFb.mod.BandMemoFallbacks(), L"negative control: memo=nullptr trips 2 low-band fallbacks");
				Assert::IsFalse(debandFb.mod.LastGrainGuardFallback().empty(), L"negative control: memo=nullptr shows its reason");
				Assert::AreEqual(0, censusP010.PrivateSplitPasses(), L"negative control: no private pass without the memo either");
				for (int pl = 0; pl < 2; ++pl)
				{
					const pl_tex inTex = p010.planes[pl].texture, outTex = outFb.planes[pl].texture;
					bool same = inTex == outTex;
					if (!same && outTex->params.format->texel_size == inTex->params.format->texel_size)
					{
						pl_tex_params cp{};
						cp.w = outTex->params.w;
						cp.h = outTex->params.h;
						cp.format = outTex->params.format;
						cp.host_readable = true;
						cp.blit_dst = true;
						TexGuard copy(gpu, pl_tex_create(gpu, &cp));
						pl_tex_blit_params cb{};
						cb.src = outTex;
						cb.dst = copy.tex;
						pl_tex_blit(gpu, &cb);
						std::vector<uint16_t> got(static_cast<size_t>(cp.w) * cp.h * outTex->params.format->num_components, 0u);
						pl_tex_transfer_params cd{};
						cd.tex = copy.tex;
						cd.ptr = got.data();
						Assert::IsTrue(pl_tex_download(gpu, &cd), L"fallback plane download");
						same = got == (pl == 0 ? yRaw : uvRaw);
					}
					Assert::IsTrue(same, L"negative control: memo=nullptr returns the plane unchanged, bit for bit");
				}

				rig.memo.OnSeal(kSeq);
			}
		}

		// W23-C2-S3-H2 + S3-M1 (bff541a87):
		// (1) On a re-based frame (e.g. 128x72 re-based with fieldScale = 3.0 from native 384x216 where nativeH >= 2160
		//     uses larger P11 block size: test 320x180 with fieldScale = 12.0 -> nativeH = 2160, p11Block = 32 vs
		//     BlockSizeFor(180) = 16!), VpDebander derives P11 block size & UV scale from nativeH and toField / span so
		//     UV [0,1] maps across the full P11 s1 grid; same-input pre-fix BlockSizeFor(luma->params.h) negative control
		//     scales UV by 2x and clamps the right/bottom half of the frame to edge grain energy!
		// (2) Hitting P10 + P11 clears stale LastGrainGuardFallback() and LastBandMemoFallback() strings.
		// (3) Float32 source planes preserve BTB (< 0.0) and WTW (> 1.0) values via PL_FMT_FLOAT StorableLike without UNORM clamping.
		BEGIN_TEST_METHOD_ATTRIBUTE(VpDebanderRebasedP11ScaleFallbackClearAndFloat32ExtendedRange)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpDebanderRebasedP11ScaleFallbackClearAndFloat32ExtendedRange)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			namespace G = GrainSplit::Gpu;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();

			struct DispatchGuard
			{
				pl_dispatch dispatch = nullptr;
				explicit DispatchGuard(pl_dispatch d) : dispatch(d) {}
				~DispatchGuard() { if (dispatch) pl_dispatch_destroy(&dispatch); }
			} dispGuard(pl_dispatch_create(fixture.Log(), gpu));
			pl_dispatch dispatch = dispGuard.dispatch;
			Assert::IsNotNull(dispatch);

			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			};
			struct DebandGuard
			{
				pl_gpu gpu = nullptr;
				VpDebander::Module mod;
				explicit DebandGuard(pl_gpu g) : gpu(g) {}
				~DebandGuard() { mod.Release(gpu); }
			};

			// Part 1 & 2: Re-based 320x180 luma frame with fieldScale = 12.0 -> native 3840x2160 (nativeH = 2160 -> p11Block = 32,
			// s1 grid 120x68, span = 3840x2176; whereas pre-fix BlockSizeFor(180) = 8 gave 33x23 / spanX = 960, 4x wrong!).
			// Put 0 grain energy in left half of P11 s1 (bands smoothed) and strong grain energy in right half of P11 s1 (grain preserved).
			// Under pre-fix formula, pixel x=255 sampled s1 at 255 / (8 * 120) = 0.266 -> bx = 31 < 60 (LEFT half of s1 = 0 grain!),
			// crushing right-half contour protection! Under S3-H2 fix, pixel x=255 samples s1 at 255 * 12 / 3840 = 0.797 (RIGHT half!),
			// preserving the right-half vertical contour!
			{
				const int W = 320, H = 180;
				const double kFieldScale = 12.0; // native 3840x2160 -> BlockSizeFor(2160) == 32, BlockSizeFor(180) == 8 (33x23)!
				const int nativeW = 3840, nativeH = 2160;
				const int p11Block = RegionEvidence::BlockSizeFor(nativeH);
				Assert::AreEqual(32, p11Block, L"native 2160p uses 32-px P11 blocks");
				Assert::AreEqual(8, RegionEvidence::BlockSizeFor(H), L"pre-fix bug used re-based 180p -> 8-px P11 blocks (4x wrong)");

				const int s1W = (nativeW + p11Block - 1) / p11Block; // 120
				const int s1H = (nativeH + p11Block - 1) / p11Block; // 68
				std::vector<float> s0Data(static_cast<size_t>(s1W) * s1H * 4u, 0.0f);
				std::vector<float> s1RightGrain(static_cast<size_t>(s1W) * s1H * 4u, 0.0f);
				std::vector<float> s1AllZero(static_cast<size_t>(s1W) * s1H * 4u, 0.0f);
				for (int by = 0; by < s1H; ++by)
					for (int bx = 0; bx < s1W; ++bx)
					{
						// Only native right half (bx >= 60, i.e. UV.x >= 0.5) has strong horizontal-gradient / vertical-ridge
						// structure tensor J = (jxx=500, jyy=0, jxy=0, 1) -> coh = 1.0, theta = 0 (along = vertical)!
						// Pre-fix UV.x at x = 255..256 was 255 / (8 * 120) = 0.266 -> bx = 31 < 60, missing bx >= 60 completely!
						if (bx >= 60)
						{
							const size_t base = (static_cast<size_t>(by) * s1W + bx) * 4u;
							s1RightGrain[base + 0] = 500.0f;
							s1RightGrain[base + 1] = 0.0f;
							s1RightGrain[base + 2] = 0.0f;
							s1RightGrain[base + 3] = 1.0f;
						}
					}

				// Right-half 28-code vertical contour at x = 256 (x < 256 ? 450 : 478; native x = 3072 -> bx = 96 >= 60).
				// With re-based P11 UV scale hitting bx >= 60 (J = (1000,0,0,100) -> coh = 1, theta = 0), base = lowc + ra = c,
				// so diff = |c - avg| > thr -> w = 0 preserves the crisp contour; with J = 0 (pre-fix UV under-scale at bx = 32 < 60),
				// coh = 0 leaves base = lowc (~464 near x = 256), blurring across the contour!
				std::vector<uint16_t> yRaw(static_cast<size_t>(W) * H, 0u);
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						const int c10 = (x < 256) ? 450 : 478;
						yRaw[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(c10 << 6);
					}

				pl_tex_params yp{};
				yp.w = W; yp.h = H; yp.format = pl_find_named_fmt(gpu, "r16"); yp.sampleable = true; yp.initial_data = yRaw.data();
				TexGuard yTex(gpu, pl_tex_create(gpu, &yp));
				pl_tex_params sp0{};
				sp0.w = s1W; sp0.h = s1H; sp0.format = pl_find_named_fmt(gpu, "rgba32f"); sp0.sampleable = true;
				sp0.initial_data = s0Data.data();
				TexGuard s0Tex(gpu, pl_tex_create(gpu, &sp0));
				sp0.initial_data = s1RightGrain.data();
				TexGuard s1Tex(gpu, pl_tex_create(gpu, &sp0));
				sp0.initial_data = s1AllZero.data();
				TexGuard s1ZeroTex(gpu, pl_tex_create(gpu, &sp0));
				Assert::IsTrue(yTex.tex && s0Tex.tex && s1Tex.tex && s1ZeroTex.tex);

				pl_frame frame{};
				frame.num_planes = 1;
				frame.planes[0].texture = yTex.tex; frame.planes[0].components = 1; frame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				frame.repr.sys = PL_COLOR_SYSTEM_BT_709;
				frame.repr.levels = PL_COLOR_LEVELS_LIMITED;
				frame.repr.bits.sample_depth = 16; frame.repr.bits.color_depth = 10; frame.repr.bits.bit_shift = 6;
				frame.color = pl_color_space_bt709;

				Vpv::Skeleton::OwnerGpuDevice ownerDev(gpu);
				VpSkeleton::SkeletonMemo memo;
				G::VariantOwner grainOwner;
				memo.SetHost(&memo);
				memo.SetRenderThread(std::this_thread::get_id());
				memo.SetGpuDispatcherPresent(true);
				memo.SetGpuBudget(true, uint64_t(1) << 29);
				memo.SetGpuDevice(&ownerDev);

				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == Reg::Registered);
				Assert::IsTrue(grainOwner.Register(memo, W, H) == Reg::Registered);

				pl_tex s0Ptr = s0Tex.tex;
				pl_tex activeS1 = s1Tex.tex;
				VpSkeleton::OwnerFill p11Fill;
				p11Fill.view = true;
				p11Fill.frameScoped = true;
				p11Fill.fill = [s0Ptr, &activeS1, s1W, s1H](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					out.gpu.resource = const_cast<void*>(static_cast<const void*>(s0Ptr));
					out.gpu.view = const_cast<void*>(static_cast<const void*>(activeS1));
					out.gpu.width = static_cast<uint32_t>(s1W);
					out.gpu.height = static_cast<uint32_t>(s1H);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(p11Fill)) == Reg::Registered);

				DebandGuard deband(gpu);
				VpDebander::Params p;
				p.thresholdCodes = 12.0;
				p.colorDepth = 10;
				p.radiusScale = 1.0;
				p.fieldScale = kFieldScale;
				p.grainGuard = true;
				p.grainSplit = true;

				// First call with memo == nullptr populates LastGrainGuardFallback / LastBandMemoFallback.
				p.sequence = 400u;
				p.memo = nullptr;
				pl_frame outFb{};
				Assert::IsTrue(deband.mod.Apply(gpu, dispatch, frame, p, outFb));
				Assert::IsFalse(deband.mod.LastGrainGuardFallback().empty(), L"precondition: fallback reason populated when memo=nullptr");
				Assert::IsFalse(deband.mod.LastBandMemoFallback().empty(), L"precondition: band_memo fallback populated when memo=nullptr");

				// Offer P13 and call with memo bound: hits P10+P11, clears both fallback strings, and maps right-half UV into bx >= 60!
				Vpv::Capture::SourcePlaneSet set;
				set.seq = 401u;
				set.planes = 1;
				set.tex[0] = yTex.tex; set.components[0] = 1;
				set.rgb = false;
				set.repr = frame.repr;
				set.origin = "rebased p11 scale test";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&memo, set));

				p.sequence = 401u;
				p.memo = &memo;
				pl_frame outRebased{};
				Assert::IsTrue(deband.mod.Apply(gpu, dispatch, frame, p, outRebased));
				Assert::IsTrue(deband.mod.LastGrainGuardFallback().empty(), L"S3-H2: P10+P11 hit clears stale LastGrainGuardFallback");
				Assert::IsTrue(deband.mod.LastBandMemoFallback().empty(), L"S3-H2: P10+P11 hit clears stale LastBandMemoFallback");

				auto downloadU16 = [&](pl_tex tex) {
					pl_tex_params rp{};
					rp.w = W; rp.h = H; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
					TexGuard rd(gpu, pl_tex_create(gpu, &rp));
					pl_tex_blit_params bp{}; bp.src = tex; bp.dst = rd.tex;
					pl_tex_blit(gpu, &bp);
					pl_gpu_finish(gpu);
					std::vector<uint16_t> raw(static_cast<size_t>(W) * H, 0u);
					pl_tex_transfer_params dl{}; dl.tex = rd.tex; dl.ptr = raw.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					return raw;
				};
				const std::vector<uint16_t> rawHit = downloadU16(outRebased.planes[0].texture);
				memo.OnSeal(401u);

				// Same-input negative control: when s1 has J = 0 (what the pre-fix UV scale 1/(8*120) sampled at bx = 32 < 60!),
				// coh == 0 drops directional contour preservation across x = 254..257!
				activeS1 = s1ZeroTex.tex;
				set.seq = 402u;
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&memo, set));
				p.sequence = 402u;
				pl_frame outZeroS1{};
				Assert::IsTrue(deband.mod.Apply(gpu, dispatch, frame, p, outZeroS1));
				const std::vector<uint16_t> rawMissed = downloadU16(outZeroS1.planes[0].texture);
				memo.OnSeal(402u);

				double hitEdgeErr = 0.0, missedEdgeErr = 0.0, maxDelta = 0.0;
				int edgeN = 0;
				for (int y = 24; y < H - 24; ++y)
					for (int x = 254; x <= 257; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * W + x;
						const double orig = static_cast<double>(yRaw[idx]) / 64.0;
						const double hv = static_cast<double>(rawHit[idx]) / 64.0;
						const double mv = static_cast<double>(rawMissed[idx]) / 64.0;
						hitEdgeErr += std::fabs(hv - orig);
						missedEdgeErr += std::fabs(mv - orig);
						maxDelta = (std::max)(maxDelta, std::fabs(hv - mv));
						++edgeN;
					}
				hitEdgeErr /= edgeN;
				missedEdgeErr /= edgeN;
				Assert::IsTrue(maxDelta > 0.5 && hitEdgeErr < missedEdgeErr,
					L"S3-H2: re-based P11 UV scale samples bx>=60 tensor J (preserves vertical contour) vs pre-fix UV under-scale (blurs contour)");

				memo.ReleaseGpuSpots();
				Vpv::Capture::SourcePlanes::Forget(&memo);
				ownerDev.Release();
			}

			// Part 3 (S3-M1 + S5-H1 + S5-L1): Float32 plane with a wide monotonic quantized 16-row staircase inside BTB
			// (-0.095..-0.067) and WTW (+1.105..+1.133) smooths banding while preserving extended range without UNORM [0,1]
			// clipping, paired with:
			//  (a) S5-L1 UNORM16 (r16) negative control proving UNORM16 clips BTB -> 0.0f and WTW -> 1.0f;
			//  (b) S5-H1 Compact-storage kP10GrainSplit rejection on PL_FMT_FLOAT surfacing visible fallback
			//      "Compact storage cannot represent float BTB/WTW".
			{
				const int W = 256, H = 128;
				std::vector<float> f32In(static_cast<size_t>(W) * H, 0.0f);
				std::vector<uint16_t> u16ClippedIn(static_cast<size_t>(W) * H, 0u);
				for (int y = 0; y < H; ++y)
				{
					const float bandStep = 0.004f * static_cast<float>(y / 16);
					for (int x = 0; x < W; ++x)
					{
						// Monotonic 16-row quantized staircase (~4.1 ten-bit codes per step) in BTB (left half) and WTW (right half);
						// probed at x=32 and x=224 (96 px clear of the x=128 midpoint, well outside split_low + 32-px radius):
						const float v = ((x < W / 2) ? -0.095f : 1.105f) + bandStep;
						f32In[static_cast<size_t>(y) * W + x] = v;
						const float clamped01 = (std::min)(1.0f, (std::max)(0.0f, v));
						u16ClippedIn[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(std::lround(clamped01 * 65535.0f));
					}
				}
				pl_tex_params fp{};
				fp.w = W; fp.h = H; fp.format = pl_find_named_fmt(gpu, "r32f"); fp.sampleable = true; fp.blit_src = true; fp.initial_data = f32In.data();
				TexGuard fTex(gpu, pl_tex_create(gpu, &fp));
				Assert::IsNotNull(fTex.tex);

				pl_frame fFrame{};
				fFrame.num_planes = 1;
				fFrame.planes[0].texture = fTex.tex; fFrame.planes[0].components = 1; fFrame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				fFrame.repr.sys = PL_COLOR_SYSTEM_BT_709;
				fFrame.repr.levels = PL_COLOR_LEVELS_LIMITED;
				fFrame.color = pl_color_space_bt709;

				// S5-H1: Register a Compact-storage kP10GrainSplit frame on memo and verify VpDebander rejects Compact
				// storage on PL_FMT_FLOAT with "Compact storage cannot represent float BTB/WTW" and falls back cleanly
				// to shared kBandMemo + P11 (CF-D shared-products-only split preserving unclamped float BTB/WTW):
				Vpv::Skeleton::OwnerGpuDevice compactDev(gpu);
				VpSkeleton::SkeletonMemo compactMemo;
				struct CompactMemoGuard
				{
					VpSkeleton::SkeletonMemo& m;
					Vpv::Skeleton::OwnerGpuDevice& d;
					~CompactMemoGuard() { m.ReleaseGpuSpots(); d.Release(); }
				} compactGuard{ compactMemo, compactDev };
				compactMemo.SetHost(&compactMemo);
				compactMemo.SetRenderThread(std::this_thread::get_id());
				compactMemo.SetGpuDispatcherPresent(true);
				compactMemo.SetGpuBudget(true, uint64_t(1) << 28);
				compactMemo.SetGpuDevice(&compactDev);

				// Shared kP1HalfLuma (float32 2x2 box mean of f32In preserving BTB < 0 and WTW > 1) -> kBandMemo + P11.
				const int fHW = (W + 1) / 2, fHH = (H + 1) / 2;
				std::vector<float> f32Half(static_cast<size_t>(fHW) * fHH, 0.0f);
				for (int qy = 0; qy < fHH; ++qy)
					for (int qx = 0; qx < fHW; ++qx)
					{
						const int x0 = (std::min)(2 * qx, W - 1), x1 = (std::min)(2 * qx + 1, W - 1);
						const int y0 = (std::min)(2 * qy, H - 1), y1 = (std::min)(2 * qy + 1, H - 1);
						f32Half[static_cast<size_t>(qy) * fHW + qx] = 0.25f * (
							f32In[static_cast<size_t>(y0) * W + x0] + f32In[static_cast<size_t>(y0) * W + x1] +
							f32In[static_cast<size_t>(y1) * W + x0] + f32In[static_cast<size_t>(y1) * W + x1]);
					}
				pl_tex_params fhp{};
				fhp.w = fHW; fhp.h = fHH; fhp.format = pl_find_named_fmt(gpu, "r32f"); fhp.sampleable = true; fhp.initial_data = f32Half.data();
				TexGuard fHalfTex(gpu, pl_tex_create(gpu, &fhp));
				TexGuard fP11Tex(gpu, VpvTestSupport::UploadZeroP11(gpu, W, H));
				Assert::IsTrue(fHalfTex.tex && fP11Tex.tex);
				{
					VpSkeleton::OwnerFill halfFill;
					halfFill.view = true;
					halfFill.frameScoped = true;
					pl_tex ht = fHalfTex.tex;
					halfFill.fill = [ht, fHW, fHH](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
						out.gpu.resource = const_cast<void*>(static_cast<const void*>(ht));
						out.gpu.view = out.gpu.resource;
						out.gpu.width = static_cast<uint32_t>(fHW);
						out.gpu.height = static_cast<uint32_t>(fHH);
						return true;
					};
					Assert::IsTrue(compactMemo.RegisterOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Gpu,
						VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP1HalfLuma), std::move(halfFill)) == Reg::Registered);
					const uint64_t bmRes = Vpv::GrainBand::BandMemoReserveBytes(VpSkeleton::Dims{ static_cast<uint32_t>(W), static_cast<uint32_t>(H) });
					Assert::IsTrue(compactMemo.RegisterOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Gpu,
						Vpv::GrainBand::kBandMemoUnit, Vpv::GrainBand::MakeBandMemoOwnerFill(bmRes)) == Reg::Registered);
					VpvTestSupport::ServePlainP11(compactMemo, fP11Tex.tex);
				}

				pl_tex_params dummyTp{};
				dummyTp.w = W; dummyTp.h = H; dummyTp.format = pl_find_named_fmt(gpu, "rg16f"); dummyTp.sampleable = true;
				TexGuard dummySplitA(gpu, pl_tex_create(gpu, &dummyTp));
				dummyTp.w = W; dummyTp.h = H; dummyTp.format = pl_find_named_fmt(gpu, "rg16"); dummyTp.sampleable = true;
				TexGuard dummySplitB(gpu, pl_tex_create(gpu, &dummyTp));
				dummyTp.w = (W + 15) / 16; dummyTp.h = (H + 15) / 16; dummyTp.format = pl_find_named_fmt(gpu, "rgba16f");
				TexGuard dummyBlocks(gpu, pl_tex_create(gpu, &dummyTp));
				Assert::IsTrue(dummySplitA.tex && dummySplitB.tex && dummyBlocks.tex);

				G::Frame compactFrame{};
				compactFrame.w = W;
				compactFrame.h = H;
				compactFrame.bw = (W + 15) / 16;
				compactFrame.bh = (H + 15) / 16;
				compactFrame.B = 16;
				compactFrame.component = 0;
				compactFrame.scale = 1.0;
				compactFrame.codeUnit = 1.0 / 1023.0;
				compactFrame.seq = 501u;
				compactFrame.version = GrainSplit::kUnitVersion;
				compactFrame.storage = GrainSplit::Storage::Compact;
				compactFrame.split = dummySplitA.tex;
				compactFrame.splitB = dummySplitB.tex;
				compactFrame.blocks = dummyBlocks.tex;

				VpSkeleton::OwnerFill compactP10Fill;
				compactP10Fill.view = true;
				compactP10Fill.frameScoped = true;
				compactP10Fill.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
				compactP10Fill.fill = [&compactFrame](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					out.gpu.resource = &compactFrame;
					out.gpu.width = static_cast<uint32_t>(compactFrame.w);
					out.gpu.height = static_cast<uint32_t>(compactFrame.h);
					return true;
				};
				Assert::IsTrue(compactMemo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(compactP10Fill)) == Reg::Registered);

				VpDebander::Params p;
				p.thresholdCodes = 10.0;
				p.radiusScale = 2.0;   // 32-px deband radius (grainScale 1.0, matching compactFrame.B=16) across 16-row steps
				p.colorDepth = 10;
				p.grainGuard = true;
				p.grainSplit = true;
				p.sequence = 501u;
				p.memo = &compactMemo;

				DebandGuard debF32(gpu);
				pl_frame outF32{};
				Assert::IsTrue(debF32.mod.Apply(gpu, dispatch, fFrame, p, outF32));
				Assert::AreEqual(1ull, debF32.mod.GrainGuardFallbacks());
				Assert::IsTrue(debF32.mod.LastGrainGuardFallback().find("Compact storage cannot represent float BTB/WTW") != std::string::npos,
					L"S5-H1: PL_FMT_FLOAT plane must reject Compact P10 storage visibly");
				Assert::IsTrue(outF32.planes[0].texture->params.format->type == PL_FMT_FLOAT,
					L"S3-M1: float32 source plane stays PL_FMT_FLOAT (never demoted to UNORM16)");

				pl_tex_params rp{};
				rp.w = W; rp.h = H; rp.format = outF32.planes[0].texture->params.format; rp.host_readable = true; rp.blit_dst = true;
				TexGuard rd(gpu, pl_tex_create(gpu, &rp));
				pl_tex_blit_params bp{}; bp.src = outF32.planes[0].texture; bp.dst = rd.tex;
				pl_tex_blit(gpu, &bp);
				pl_gpu_finish(gpu);
				std::vector<float> got(static_cast<size_t>(W) * H, 0.0f);
				pl_tex_transfer_params dl{}; dl.tex = rd.tex; dl.ptr = got.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));

				// Probe interior rows y in [32..96) at x=32 (BTB) and x=224 (WTW), 96 px clear of x=128:
				// both stay unclamped outside [0, 1] AND staircase RMS residual off the straight ramp drops < 0.65 * inRms.
				const int xBtb = 32, xWtw = 224;
				double btbInSq = 0.0, btbOutSq = 0.0, wtwInSq = 0.0, wtwOutSq = 0.0;
				int probeCount = 0;
				for (int y = 32; y < 96; ++y)
				{
					const float rampOff = 0.004f * ((static_cast<float>(y) - 7.5f) / 16.0f);
					const float btbRamp = -0.095f + rampOff;
					const float wtwRamp = 1.105f + rampOff;
					const float btbGot = got[static_cast<size_t>(y) * W + xBtb];
					const float wtwGot = got[static_cast<size_t>(y) * W + xWtw];
					Assert::IsTrue(btbGot < -0.07f, L"float32 BTB stays < -0.07f (unclamped)");
					Assert::IsTrue(wtwGot > 1.10f, L"float32 WTW stays > 1.10f (unclamped)");
					const double btbEi = static_cast<double>(f32In[static_cast<size_t>(y) * W + xBtb] - btbRamp);
					const double btbEo = static_cast<double>(btbGot - btbRamp);
					const double wtwEi = static_cast<double>(f32In[static_cast<size_t>(y) * W + xWtw] - wtwRamp);
					const double wtwEo = static_cast<double>(wtwGot - wtwRamp);
					btbInSq += btbEi * btbEi;
					btbOutSq += btbEo * btbEo;
					wtwInSq += wtwEi * wtwEi;
					wtwOutSq += wtwEo * wtwEo;
					++probeCount;
				}
				const double btbRmsIn = std::sqrt(btbInSq / probeCount), btbRmsOut = std::sqrt(btbOutSq / probeCount);
				const double wtwRmsIn = std::sqrt(wtwInSq / probeCount), wtwRmsOut = std::sqrt(wtwOutSq / probeCount);
				Assert::IsTrue(btbRmsOut < btbRmsIn * 0.65,
					L"S5-H1: non-flat BTB staircase banding must be actively smoothed by VpDebander");
				Assert::IsTrue(wtwRmsOut < wtwRmsIn * 0.65,
					L"S5-H1: non-flat WTW staircase banding must be actively smoothed by VpDebander");
				compactMemo.OnSeal(501u);

				// S5-L1 negative control: UNORM16 (r16) representation of the exact same BTB/WTW input clips to [0.0, 1.0]:
				pl_tex_params u16p{};
				u16p.w = W; u16p.h = H; u16p.format = pl_find_named_fmt(gpu, "r16"); u16p.sampleable = true; u16p.initial_data = u16ClippedIn.data();
				TexGuard u16Tex(gpu, pl_tex_create(gpu, &u16p));
				Assert::IsNotNull(u16Tex.tex);
				pl_frame u16Frame = fFrame;
				u16Frame.planes[0].texture = u16Tex.tex;
				u16Frame.repr.bits.sample_depth = 16; u16Frame.repr.bits.color_depth = 16; u16Frame.repr.bits.bit_shift = 0;
				VpDebander::Params pU16;
				pU16.thresholdCodes = 10.0;
				pU16.radiusScale = 2.0;
				pU16.colorDepth = 10;
				pU16.grainGuard = false;
				DebandGuard debU16(gpu);
				pl_frame outU16{};
				Assert::IsTrue(debU16.mod.Apply(gpu, dispatch, u16Frame, pU16, outU16));
				pl_tex_params r16p{};
				r16p.w = W; r16p.h = H; r16p.format = outU16.planes[0].texture->params.format; r16p.host_readable = true; r16p.blit_dst = true;
				TexGuard rd16(gpu, pl_tex_create(gpu, &r16p));
				pl_tex_blit_params bp16{}; bp16.src = outU16.planes[0].texture; bp16.dst = rd16.tex;
				pl_tex_blit(gpu, &bp16);
				pl_gpu_finish(gpu);
				std::vector<uint16_t> got16(static_cast<size_t>(W) * H, 0u);
				pl_tex_transfer_params dl16{}; dl16.tex = rd16.tex; dl16.ptr = got16.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl16));
				Assert::AreEqual(0.0, static_cast<double>(got16[48 * W + xBtb]) / 65535.0, 1e-4,
					L"S5-L1 negative control: UNORM16 clips BTB staircase to 0.0");
				Assert::AreEqual(1.0, static_cast<double>(got16[48 * W + xWtw]) / 65535.0, 1e-4,
					L"S5-L1 negative control: UNORM16 clips WTW staircase to 1.0");
			}
		}

		// S5-H1: Active-picture letterbox crop protection (source.crop = {0, 24, 320, 156}) on a 320x180 frame
		// with code-64 black bars (y < 24, y >= 156) adjacent to bright near-white active content (code 880 with
		// subtle 2-code banding), tested across BOTH the P10 grain-split path and the kBandMemo fallback path
		// (p10Frame == nullptr with uncropped kBandMemo + kP11RegionBlockStats registered in SkeletonMemo), paired
		// with an uncropped (source.crop = {0,0,0,0}) same-input negative control proving black-bar pull-down bleed.
		BEGIN_TEST_METHOD_ATTRIBUTE(VpDebanderLetterboxCropPreventsBarBleedAcrossP10AndBandMemoPaths)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpDebanderLetterboxCropPreventsBarBleedAcrossP10AndBandMemoPaths)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			namespace G = GrainSplit::Gpu;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);
			struct DispCleanup { pl_dispatch d; ~DispCleanup() { if (d) pl_dispatch_destroy(&d); } } dispCleanup{ dispatch };

			const int W = 320, H = 180, barH = 24;
			std::vector<uint16_t> rawIn(static_cast<size_t>(W) * H, 0u);
			for (int y = 0; y < H; ++y)
			{
				const bool inBar = (y < barH || y >= H - barH);
				const int code10 = inBar ? 64 : (((y / 3) % 2 == 0) ? 879 : 881);
				for (int x = 0; x < W; ++x)
					rawIn[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(code10 << 6);
			}

			pl_tex_params yp{};
			yp.w = W; yp.h = H; yp.format = pl_find_named_fmt(gpu, "r16"); yp.sampleable = true; yp.blit_src = true; yp.initial_data = rawIn.data();
			pl_tex yTex = pl_tex_create(gpu, &yp);
			Assert::IsNotNull(yTex);

			// Uncropped half-res kBandMemo texture (160x90) simulating an uncropped Gaussian blur across y=24 (hy=12):
			// half-rows near hy=12..14 carry heavy black-bar pull-down (~472 codes instead of ~880)!
			const int hw = W / 2, hh = H / 2;
			std::vector<float> uncroppedBandHalf(static_cast<size_t>(hw) * hh, 0.0f);
			for (int hy = 0; hy < hh; ++hy)
			{
				double c10 = 880.0;
				if (hy < barH / 2) c10 = 64.0;
				else if (hy >= (H - barH) / 2) c10 = 64.0;
				else if (hy <= barH / 2 + 2 || hy >= (H - barH) / 2 - 3) c10 = 472.0;   // uncropped bar blur bleed!
				const float norm16 = static_cast<float>((c10 * 64.0) / 65535.0);
				for (int hx = 0; hx < hw; ++hx)
					uncroppedBandHalf[static_cast<size_t>(hy) * hw + hx] = norm16;
			}
			pl_tex_params bp{};
			bp.w = hw; bp.h = hh; bp.format = pl_find_named_fmt(gpu, "r16f");
			if (!bp.format) bp.format = pl_find_named_fmt(gpu, "r32f");
			bp.sampleable = true; bp.initial_data = uncroppedBandHalf.data();
			pl_tex uncroppedBandTex = pl_tex_create(gpu, &bp);
			Assert::IsNotNull(uncroppedBandTex);

			// Uncropped P11 s1 texture (40x23) with strong horizontal-bar gradient artifact on the bar boundary:
			const int p11B = RegionEvidence::BlockSizeFor(H);
			const int s1W = (W + p11B - 1) / p11B, s1H = (H + p11B - 1) / p11B;
			std::vector<float> uncroppedS1(static_cast<size_t>(s1W) * s1H * 4u, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(s1W) * s1H; ++i)
			{
				uncroppedS1[i * 4u + 1] = 2000.0f;   // strong vertical gradient from black-bar edge
				uncroppedS1[i * 4u + 3] = 1.0f;
			}
			pl_tex_params s1p{};
			s1p.w = s1W; s1p.h = s1H; s1p.format = pl_find_named_fmt(gpu, "rgba32f"); s1p.sampleable = true; s1p.initial_data = uncroppedS1.data();
			pl_tex s1Tex = pl_tex_create(gpu, &s1p);
			Assert::IsNotNull(s1Tex);

			struct TexCleanup
			{
				pl_gpu g; pl_tex a; pl_tex b; pl_tex c;
				~TexCleanup() { pl_tex_destroy(g, &a); pl_tex_destroy(g, &b); pl_tex_destroy(g, &c); }
			} texCleanup{ gpu, yTex, uncroppedBandTex, s1Tex };

			auto downloadCodes = [&](pl_tex tex) -> std::vector<double>
			{
				pl_tex_params rp{};
				rp.w = W; rp.h = H; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				pl_tex rd = pl_tex_create(gpu, &rp);
				Assert::IsNotNull(rd);
				pl_tex_blit_params bl{}; bl.src = tex; bl.dst = rd;
				pl_tex_blit(gpu, &bl);
				pl_gpu_finish(gpu);
				std::vector<uint16_t> raw(static_cast<size_t>(W) * H, 0u);
				pl_tex_transfer_params dl{}; dl.tex = rd; dl.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				pl_tex_destroy(gpu, &rd);
				std::vector<double> codes(raw.size(), 0.0);
				for (size_t i = 0; i < raw.size(); ++i)
					codes[i] = static_cast<double>(raw[i]) / 64.0;
				return codes;
			};

			// SW-REPAIR S03 N18: the bar and border pins of this test looked at the single column x = W / 2, so a bleed anywhere
			// else on a row (edge columns, the shader's per-pixel tap offsets) passed. Every pin now takes the extreme over the FULL
			// rows, as TextureRestoreTests.cpp's letterbox test does (max over every bar pixel, maxBarDiffMain / maxBarDiffForeign):
			//   barDeviation(c)     = max |c - 64| over every pixel of both bars (rows [0, barH) and [H - barH, H)). Bar texels lie
			//                         outside the active rect, which the shader passes through (VpDebander.cpp POD2-H4: "skip texels
			//                         outside active picture rect"), and 64 << 6 survives the R16 round trip exactly: the bound is
			//                         0 with the existing 1e-3 code tolerance (below one R16 step, 1/64 code).
			//   borderMin(c, rows)  = min code over the `rows` active rows next to each bar (y in [barH, barH + rows) and
			//                         [H - barH - rows, H - barH)), every column. The input is constant along each row (active rows
			//                         879 / 881) and every deband tap is clamped into the active rect (ar_lo / ar_hi), so no column
			//                         has a reason to differ from x = W / 2; the floor stays the existing 878 (one code below the
			//                         lowest active code 879). A bar pull-down is > 15 codes (the negative controls below), so the
			//                         one-code margin cannot hide one.
			// Negative control of the checkers: part 1 (a) injects an off-centre bleed into a copy of its output; the full-row checks
			// must see it while the old single-column probe still passes.
			auto barDeviation = [&](const std::vector<double>& c) {
				double worst = 0.0;
				for (int y = 0; y < H; ++y)
				{
					if (y >= barH && y < H - barH)
						continue;
					for (int x = 0; x < W; ++x)
						worst = (std::max)(worst, std::fabs(c[static_cast<size_t>(y) * W + x] - 64.0));
				}
				return worst;
			};
			auto borderMin = [&](const std::vector<double>& c, int rows) {
				double lowest = 1.0e9;
				for (int r = 0; r < rows; ++r)
					for (int x = 0; x < W; ++x)
					{
						lowest = (std::min)(lowest, c[static_cast<size_t>(barH + r) * W + x]);
						lowest = (std::min)(lowest, c[static_cast<size_t>(H - barH - 1 - r) * W + x]);
					}
				return lowest;
			};

			pl_frame baseFrame{};
			baseFrame.num_planes = 1;
			baseFrame.planes[0].texture = yTex; baseFrame.planes[0].components = 1; baseFrame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			baseFrame.repr.sys = PL_COLOR_SYSTEM_BT_709;
			baseFrame.repr.levels = PL_COLOR_LEVELS_LIMITED;
			baseFrame.repr.bits.sample_depth = 16; baseFrame.repr.bits.color_depth = 10; baseFrame.repr.bits.bit_shift = 6;
			baseFrame.color = pl_color_space_bt709;

			// 1. kBandMemo + kP11 fallback path (P10 unregistered -> p10Frame == nullptr):
			{
				VpSkeleton::SkeletonMemo memo;
				memo.SetHost(&memo);
				memo.SetRenderThread(std::this_thread::get_id());
				memo.SetGpuDispatcherPresent(true);
				memo.SetGpuBudget(true, uint64_t(1) << 29);

				// P6-TR-TESTS (S03 N9, ruling OD-24 = prepair-spec.md E3b + prepair-e3b-api.md): a cropped frame no longer skips
				// P11 / kBandMemo outright; it asks for their CROP variants (key crop = the active rect) and keeps the skip only
				// as the visible fallback when the owner declines. These two fills therefore also serve the crop axis, COUNT the
				// crop-keyed requests and decline them (they only hold uncropped data), so the no-bleed pins below still hold.
				int bandCropAsks = 0, p11CropAsks = 0;
				VpSkeleton::VariantKey p11CropKey;
				VpSkeleton::OwnerFill bandFill;
				bandFill.view = true;
				bandFill.frameScoped = true;
				bandFill.variantAxes = VpSkeleton::VariantKey::kAxisPlane
					| VpSkeleton::VariantKey::kAxisSize
					| VpSkeleton::VariantKey::kAxisScale
					| VpSkeleton::VariantKey::kAxisSigma
					| VpSkeleton::VariantKey::kAxisStage
					| VpSkeleton::VariantKey::kAxisCrop
					| VpSkeleton::VariantKey::kAxisParam0
					| VpSkeleton::VariantKey::kAxisParam1;
				bandFill.fill = [uncroppedBandTex, hw, hh, &bandCropAsks](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&,
					VpSkeleton::OwnerFillOutput& out) {
					if (req.variant.HasCrop())
					{
						++bandCropAsks;
						return false;   // uncropped data only: decline the crop variant (the reader's visible fallback)
					}
					out.gpu.resource = const_cast<void*>(static_cast<const void*>(uncroppedBandTex));
					out.gpu.view = const_cast<void*>(static_cast<const void*>(uncroppedBandTex));
					out.gpu.width = static_cast<uint32_t>(hw);
					out.gpu.height = static_cast<uint32_t>(hh);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kBandMemo), std::move(bandFill)) == Reg::Registered);

				struct P11BandsGuard
				{
					const void* s2 = nullptr;
					explicit P11BandsGuard(const void* p) : s2(p) { if (s2) VpLaneProducts::RecordP11SlotBandsForTest(s2, true); }
					~P11BandsGuard() { if (s2) VpLaneProducts::ForgetP11SlotBandsForTest(s2); }
					P11BandsGuard(const P11BandsGuard&) = delete;
					P11BandsGuard& operator=(const P11BandsGuard&) = delete;
				} s1BandsGuard(s1Tex);
				const int regionB = RegionEvidence::BlockSizeFor(H);
				const int cropGW = (W + regionB - 1) / regionB;
				const int cropGH = ((H - 2 * barH) + regionB - 1) / regionB;
				std::vector<float> cropS1Zeros(static_cast<size_t>(cropGW) * cropGH * 4u, 0.0f);
				pl_tex_params cropS1Params{};
				cropS1Params.w = cropGW;
				cropS1Params.h = cropGH;
				cropS1Params.format = pl_find_named_fmt(gpu, "rgba32f");
				cropS1Params.sampleable = true;
				cropS1Params.initial_data = cropS1Zeros.data();
				struct ScopedPlTex
				{
					pl_gpu g = nullptr;
					pl_tex tex = nullptr;
					ScopedPlTex(pl_gpu gpu_, pl_tex t_) : g(gpu_), tex(t_) {}
					~ScopedPlTex() { if (g && tex) pl_tex_destroy(g, &tex); }
					ScopedPlTex(const ScopedPlTex&) = delete;
					ScopedPlTex& operator=(const ScopedPlTex&) = delete;
				} cropS1Tex(gpu, pl_tex_create(gpu, &cropS1Params));
				Assert::IsNotNull(cropS1Tex.tex, L"synthetic cropped P11 re_s1 texture created");
				Vpv::Regions::P11CropProduct cropP11Product{};
				cropP11Product.block = regionB;
				cropP11Product.gw = cropGW;
				cropP11Product.gh = cropGH;
				cropP11Product.terms[Vpv::Regions::kP11CropTensorTerm] = cropS1Tex.tex;
				cropP11Product.bands = true;
				cropP11Product.note = "synthetic cropped P11";
				bool serveCroppedP11 = true;

				VpSkeleton::OwnerFill p11Fill;
				p11Fill.view = true;
				p11Fill.frameScoped = true;
				// Every axis is served so that whatever key shape the reader builds reaches this fill (the E3b key shape is
				// "plane 0, size = luma w x h, crop"); uncropped requests are answered exactly as before.
				p11Fill.variantAxes = VpSkeleton::VariantKey::kAxisPlane | VpSkeleton::VariantKey::kAxisSize
					| VpSkeleton::VariantKey::kAxisScale | VpSkeleton::VariantKey::kAxisCodeUnit
					| VpSkeleton::VariantKey::kAxisSigma | VpSkeleton::VariantKey::kAxisPrecision
					| VpSkeleton::VariantKey::kAxisStage | VpSkeleton::VariantKey::kAxisCrop
					| VpSkeleton::VariantKey::kAxisParam0 | VpSkeleton::VariantKey::kAxisParam1;
				p11Fill.fill = [s1Tex, s1W, s1H, &p11CropAsks, &p11CropKey, &serveCroppedP11, &cropP11Product](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&,
					VpSkeleton::OwnerFillOutput& out) {
					if (req.variant.HasCrop())
					{
						++p11CropAsks;
						p11CropKey = req.variant;
						if (!serveCroppedP11)
							return false;   // declined-P11 sub-check: prove kBandMemo is skipped when cropped P11 declines
						cropP11Product.rect.x0 = static_cast<int>(req.variant.cropX);
						cropP11Product.rect.y0 = static_cast<int>(req.variant.cropY);
						cropP11Product.rect.x1 = static_cast<int>(req.variant.cropX + req.variant.cropW);
						cropP11Product.rect.y1 = static_cast<int>(req.variant.cropY + req.variant.cropH);
						out.gpu.resource = &cropP11Product;
						out.gpu.view = &cropP11Product;
						out.gpu.width = static_cast<uint32_t>(cropP11Product.gw);
						out.gpu.height = static_cast<uint32_t>(cropP11Product.gh);
						return true;
					}
					out.gpu.resource = const_cast<void*>(static_cast<const void*>(s1Tex));
					out.gpu.view = const_cast<void*>(static_cast<const void*>(s1Tex));
					out.gpu.width = static_cast<uint32_t>(s1W);
					out.gpu.height = static_cast<uint32_t>(s1H);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(p11Fill)) == Reg::Registered);

				VpDebander::Module mod;
				VpDebander::Params p;
				p.thresholdCodes = 24.0;
				p.colorDepth = 10;
				p.radiusScale = 1.0;
				p.grainGuard = true;
				p.grainSplit = true;
				p.memo = &memo;

				// (a) Cropped active picture {0, 24, 320, 156}: with cropped P11 served, the reader asks for the kBandMemo
				//     CROP variant (never using uncropped kBandMemo), declines visibly when kBandMemo lacks the crop variant,
				//     preserves bar rows == 64, and keeps active border row y = 24 free of black-bar pull-down!
				//     P6-TR-TESTS (OD-24 = E3b): P11's key rect is in its product plane's own pixels (luma W x H per
				//     prepair-e3b-api): {x 0, y barH, w W, h H - 2 barH}, the same rect as croppedFrame.crop.
				pl_frame croppedFrame = baseFrame;
				croppedFrame.crop = { 0.0f, static_cast<float>(barH), static_cast<float>(W), static_cast<float>(H - barH) };
				p.sequence = 601u;
				pl_frame outCropped{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, croppedFrame, p, outCropped));
				Assert::AreEqual(0ull, mod.BandMemoHits(), L"S5-H1: cropped frame must NOT acquire uncropped kBandMemo");
				Assert::AreEqual(1ull, mod.BandMemoFallbacks());
				Assert::IsFalse(mod.LastBandMemoFallback().empty(), L"S5-H1 + E3b: the kBandMemo decline on a cropped frame is visible");
				Assert::IsTrue(bandCropAsks >= 1, L"E3b: the cropped frame asks for the kBandMemo CROP variant (not a plain skip)");
				Assert::IsTrue(p11CropAsks >= 1, L"E3b: the cropped frame asks for the P11 CROP variant (not a plain skip)");
				Assert::IsTrue(p11CropKey.cropX == 0u && p11CropKey.cropY == static_cast<uint32_t>(barH)
					&& p11CropKey.cropW == static_cast<uint32_t>(W) && p11CropKey.cropH == static_cast<uint32_t>(H - 2 * barH),
					L"E3b: the P11 crop key is the active rect in luma pixels");
				const int bandAsksCropped = bandCropAsks, p11AsksCropped = p11CropAsks;

				const std::vector<double> croppedCodes = downloadCodes(outCropped.planes[0].texture);
				memo.OnSeal(601u);

				// Bar pixels remain exact 64.0 and active-border row y = 24..26 stays >= 878.0 (zero pull-down):
				// S03 N18: over every bar pixel and the full width of the two border rows at each bar (was: column W / 2 only).
				Assert::AreEqual(0.0, barDeviation(croppedCodes), 1e-3, L"S03 N18: every pixel of both black bars must stay exact code 64");
				Assert::IsTrue(borderMin(croppedCodes, 2) >= 878.0,
					L"S5-H1 + S03 N18: the two active border rows at each bar must suffer zero black-bar pull-down in every column");

				// S03 N18 negative control of the checkers: a bleed injected OFF-CENTRE into a copy of this output. The old probe
				// (column W / 2) still passes on it; the full-row checks must fail it. Values: 862 = the lowest active code 879
				// minus a 17-code pull-down (the controls measure > 15); 65 = one code of change inside the bar.
				{
					std::vector<double> bled = croppedCodes;
					bled[static_cast<size_t>(barH) * W + 5] = 862.0;
					bled[static_cast<size_t>(barH - 1) * W + (W - 3)] = 65.0;
					Assert::IsTrue(bled[barH * W + W / 2] >= 878.0 && bled[(barH - 1) * W + W / 2] == 64.0,
						L"S03 N18 control: the single-column probe is blind to the off-centre bleed");
					Assert::IsTrue(borderMin(bled, 2) < 878.0, L"S03 N18 control: the full-row border check catches an off-centre pull-down");
					Assert::IsTrue(barDeviation(bled) > 1e-3, L"S03 N18 control: the full-bar check catches an off-centre bar change");
				}

				// (b) Mandatory same-input negative control: exact same frame with source.crop = {0,0,0,0} (uncropped)
				//     acquires uncropped kBandMemo (BandMemoHits() == 1) and bleeds black-bar pull-down (> 15 codes darker) onto y = 24!
				pl_frame uncroppedFrame = baseFrame;
				uncroppedFrame.crop = { 0.0f, 0.0f, 0.0f, 0.0f };
				VpDebander::Params pUncropped = p;
				pUncropped.thresholdCodes = 900.0;   // wide threshold exposes uncropped bar-edge blur pull-down
				pUncropped.sequence = 602u;
				pl_frame outUncropped{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, uncroppedFrame, pUncropped, outUncropped));
				Assert::AreEqual(1ull, mod.BandMemoHits(),
					L"S5-H1 negative control: uncropped frame must genuinely acquire and sample registered kBandMemo");
				const std::vector<double> uncroppedCodes = downloadCodes(outUncropped.planes[0].texture);
				memo.OnSeal(602u);
				Assert::IsTrue(croppedCodes[barH * W + W / 2] - uncroppedCodes[barH * W + W / 2] > 15.0,
					L"S5-H1 negative control: uncropped frame must exhibit >15-code black-bar pull-down at y=24");
				Assert::IsTrue(bandCropAsks == bandAsksCropped && p11CropAsks == p11AsksCropped,
					L"E3b control: an uncropped frame asks for no crop variant (the counters count crop-keyed asks only)");

				// Re-verify cropped frame under the exact same wide threshold 900.0 STILL has zero bar pull-down!
				VpDebander::Params pCroppedWide = pUncropped;
				pCroppedWide.sequence = 603u;
				pl_frame outCroppedWide{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, croppedFrame, pCroppedWide, outCroppedWide));
				const std::vector<double> croppedWideCodes = downloadCodes(outCroppedWide.planes[0].texture);
				memo.OnSeal(603u);
				// S03 N18: full border rows and every bar pixel (was: column W / 2 of rows 24 and 23).
				Assert::IsTrue(borderMin(croppedWideCodes, 1) >= 878.0,
					L"S5-H1 + S03 N18: cropped frame even at threshold=900 must keep the border rows >= 878 in every column");
				Assert::AreEqual(0.0, barDeviation(croppedWideCodes), 1e-3,
					L"S5-H1 + S03 N18: every bar pixel outside the crop must remain untouched at code 64");

				// (c) Separate declined-P11 sub-check: when cropped P11 declines, VpDebander records the visible P11 decline
				//     and skips kBandMemo (bandCropAsks does not increment).
				{
					serveCroppedP11 = false;
					const int bandAsksBefore = bandCropAsks;
					const int p11AsksBefore = p11CropAsks;
					VpDebander::Params pDeclinedP11 = p;
					pDeclinedP11.sequence = 604u;
					pl_frame outDeclinedP11{};
					Assert::IsTrue(mod.Apply(gpu, dispatch, croppedFrame, pDeclinedP11, outDeclinedP11));
					Assert::IsTrue(p11CropAsks > p11AsksBefore, L"declined-P11 sub-check: asks for cropped P11");
					Assert::AreEqual(bandAsksBefore, bandCropAsks, L"declined-P11 sub-check: skips kBandMemo when cropped P11 declines");
					Assert::IsFalse(mod.LastGrainGuardFallback().empty(), L"declined-P11 sub-check: P11 decline is visible");
					memo.OnSeal(604u);
					serveCroppedP11 = true;
				}

				mod.Release(gpu);
			}

			// 2. Shared kP10GrainSplit path with active crop offered in SourcePlanes:
			//    (OD-24 = prepair-spec.md E3a: the owner takes the rect from the KEY only, never from these P13 crop facts; the
			//    cropped debander asks for the P10 crop variant. Its counters are prepair's R-E3-d; the bar pins here are unchanged.)
			{
				Vpv::Skeleton::OwnerGpuDevice ownerDev(gpu);
				VpSkeleton::SkeletonMemo memo;
				G::VariantOwner grainOwner;
				memo.SetHost(&memo);
				memo.SetRenderThread(std::this_thread::get_id());
				memo.SetGpuDispatcherPresent(true);
				memo.SetGpuBudget(true, uint64_t(1) << 29);
				memo.SetGpuDevice(&ownerDev);
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == Reg::Registered);
				Assert::IsTrue(grainOwner.Register(memo, W, H) == Reg::Registered);
				// CF-D A: the split needs the shared P11 too: the P11 owner serves the crop variant of the active rect.
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
					Vpv::Regions::kP11CropUnit, Vpv::Regions::MakeP11CropOwnerFill()) == Reg::Registered);

				Vpv::Capture::SourcePlaneSet set;
				set.seq = 610u;
				set.planes = 1;
				set.tex[0] = yTex; set.components[0] = 1;
				set.rgb = false;
				set.repr = baseFrame.repr;
				set.crop = { 0.0f, static_cast<float>(barH), static_cast<float>(W), static_cast<float>(H - barH) };
				set.origin = "debander p10 letterbox crop test";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&memo, set));

				VpDebander::Module mod;
				VpDebander::Params p;
				p.thresholdCodes = 24.0;
				p.colorDepth = 10;
				p.grainGuard = true;
				p.grainSplit = true;
				p.sequence = 610u;
				p.memo = &memo;

				pl_frame croppedFrame = baseFrame;
				croppedFrame.crop = { 0.0f, static_cast<float>(barH), static_cast<float>(W), static_cast<float>(H - barH) };
				pl_frame outP10{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, croppedFrame, p, outP10));
				Assert::IsTrue(VpvTestSupport::PauseReason(mod).empty(),
					ExtendedRangeGpuProbe::ToWide("P10 crop path served (P10 + P11 crop variants): " + VpvTestSupport::PauseReason(mod)).c_str());
				const std::vector<double> p10Codes = downloadCodes(outP10.planes[0].texture);
				// S03 N18: every bar pixel and the full border rows (was: column W / 2 of rows 23 and 24).
				Assert::AreEqual(0.0, barDeviation(p10Codes), 1e-3, L"P10 path preserves every bar pixel == 64 (S03 N18)");
				Assert::IsTrue(borderMin(p10Codes, 1) >= 878.0, L"P10 path preserves the active border rows >= 878 in every column (S03 N18)");

				memo.OnSeal(610u);
				mod.Release(gpu);
				memo.ReleaseGpuSpots();
				Vpv::Capture::SourcePlanes::Forget(&memo);
				ownerDev.Release();
			}

			// 3. HIGH-NEW-02: LaneBound() == true (shipping AnalysisLane default) serving uncropped LaneSlot kP10GrainSplit
			//    computed over the black-bar yTex. Cropped frame MUST skip uncropped P10/P10c (0 lane reads, 0 hits,
			//    visible fallback) and keep y = barH >= 878.0 at both thresholdCodes = 24 and 900, whereas the exact same
			//    frame uncropped (negative control) hits LaneSlot P10 and bleeds > 15 codes of black-bar pull-down onto y = barH!
			{
				const double cu = VpvGpu::CodeUnit(yTex, baseFrame.repr.bits, 10);
				// At radiusScale = 1.0, planeLines = 1080.0 so VpDebander luma splitScale = max(1.0, BlockSizeFor(H)/16.0) = 1.0 (B = 16).
				const double splitScale = 1.0;
				const int splitB = GrainSplit::Gpu::BlockFor(splitScale);
				const VpSkeleton::VariantKey laneKey = GrainSplit::Gpu::VariantFor(W, H, splitScale, 10);

				GrainSplit::Gpu::Splitter laneSplitter;
				struct SplitCleanup { pl_gpu g; GrainSplit::Gpu::Splitter& s; ~SplitCleanup() { s.Release(g); } } splitCleanup{ gpu, laneSplitter };
				GrainSplit::Gpu::Options sopt;
				sopt.seq = 620u;
				sopt.storage = GrainSplit::Storage::Full;   // uncropped full frame (activeX0..Y1 == 0), matching LaneGpuGrainKernel
				Assert::IsTrue(laneSplitter.Compute(gpu, dispatch, yTex, 0, cu, splitScale, splitB, GrainSplit::DefaultParams(), sopt),
					L"HIGH-NEW-02: uncropped LaneSlot P10 compute succeeds");
				const GrainSplit::Gpu::Frame baseLaneFrame = laneSplitter.Out();

				Vpv::Skeleton::OwnerGpuDevice ownerDev(gpu);
				VpSkeleton::SkeletonMemo memo;
				int laneToken = 0, laneP10Hits = 0, fakeTextureSetTag = 0x5202;
				struct LaneMemoCleanup {
					VpSkeleton::SkeletonMemo& m;
					Vpv::Skeleton::OwnerGpuDevice& d;
					const void* tok;
					~LaneMemoCleanup() { m.UnbindLane(tok); m.ReleaseGpuSpots(); d.Release(); }
				} memoCleanup{ memo, ownerDev, &laneToken };
				int hostTag = 0;
				memo.SetHost(&hostTag);
				memo.SetRenderThread(std::this_thread::get_id());
				memo.SetGpuDispatcherPresent(true);
				memo.SetGpuBudget(true, uint64_t(1) << 28);
				memo.SetGpuDevice(&ownerDev);

				VpSkeleton::LaneSlotSource laneSrc;
				laneSrc.token = &laneToken;
				laneSrc.read = [baseLaneFrame, &laneP10Hits, &fakeTextureSetTag, W, H](
					VpSkeleton::ProductId id, uint64_t seq, VpSkeleton::AcquireForm form, VpSkeleton::LaneSlotSource::Read* out) -> VpSkeleton::LaneSlotSource::State {
					if (id != VpSkeleton::kP10GrainSplit || form != VpSkeleton::AcquireForm::Gpu)
						return VpSkeleton::LaneSlotSource::State::NotLaneProduct;
					if (seq < 620u || seq > 622u)
						return VpSkeleton::LaneSlotSource::State::Absent;
					++laneP10Hits;
					auto stamped = std::make_shared<GrainSplit::Gpu::Frame>(baseLaneFrame);
					stamped->seq = seq;
					out->gpu.resource = static_cast<void*>(stamped.get());
					out->gpu.textureSet = &fakeTextureSetTag;
					out->gpu.keepAlive = stamped;
					out->gpu.width = static_cast<uint32_t>(W);
					out->gpu.height = static_cast<uint32_t>(H);
					out->gpu.seq = seq;
					return VpSkeleton::LaneSlotSource::State::Present;
				};
				laneSrc.matchesVariant = [laneKey](VpSkeleton::ProductId id, VpSkeleton::VariantKey v) -> bool {
					return id == VpSkeleton::kP10GrainSplit && v == laneKey;
				};
				memo.BindLane(std::move(laneSrc), {});
				Assert::IsTrue(memo.LaneBound(), L"HIGH-NEW-02 precondition: memo must have AnalysisLane bound");
				// CF-D A: the uncropped negative control needs the shared P11 too (no private tensor): the default-key P11 as the lane
				// hands it. It serves no crop key, so the cropped frames below have no P11 either and are paused (unchanged): the bar
				// and border pins hold for them a fortiori; the control (c) is the debanded, bleeding uncropped frame.
				struct P11Guard
				{
					pl_gpu g;
					pl_tex t;
					~P11Guard()
					{
						if (t)
							pl_tex_destroy(g, &t);
					}
				} p11Zero{ gpu, VpvTestSupport::UploadZeroP11(gpu, W, H) };
				VpvTestSupport::ServePlainP11(memo, p11Zero.t);

				// P6-TR-TESTS (S03 N9, ruling OD-24 = prepair-spec.md E3a): the cropped frame now asks for the P10 CROP variant
				// (key rect = the active rect) instead of skipping P10 outright. The lane slot only matches the uncropped key, so a
				// crop key goes to the owner. This stand-in owner serves the crop axis, COUNTS crop-keyed asks and declines every
				// ask (it holds nothing), so the reader's visible fallback and the no-bleed pins below are unchanged.
				int p10CropAsks = 0;
				VpSkeleton::VariantKey p10CropKey;
				VpSkeleton::OwnerFill declineP10;
				declineP10.view = true;
				declineP10.frameScoped = true;
				declineP10.variantAxes = G::VariantOwner::ServedAxes() | VpSkeleton::VariantKey::kAxisCrop;
				declineP10.fill = [&p10CropAsks, &p10CropKey](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&,
					VpSkeleton::OwnerFillOutput&) {
					if (req.variant.HasCrop())
					{
						++p10CropAsks;
						p10CropKey = req.variant;
					}
					return false;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(declineP10)) == Reg::Registered);

				VpDebander::Module mod;
				struct ModCleanup { pl_gpu g; VpDebander::Module& m; ~ModCleanup() { m.Release(g); } } modCleanup{ gpu, mod };

				pl_frame croppedFrame = baseFrame;
				croppedFrame.crop = { 0.0f, static_cast<float>(barH), static_cast<float>(W), static_cast<float>(H - barH) };

				// (a) Cropped at thresholdCodes = 24.0: skips uncropped LaneSlot P10 cleanly.
				VpDebander::Params p24;
				p24.thresholdCodes = 24.0;
				p24.colorDepth = 10;
				p24.radiusScale = 1.0;
				p24.grainGuard = true;
				p24.grainSplit = true;
				p24.sequence = 620u;
				p24.memo = &memo;
				pl_frame out24{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, croppedFrame, p24, out24),
					ExtendedRangeGpuProbe::ToWide(mod.LastError()).c_str());
				Assert::AreEqual(0, laneP10Hits, L"HIGH-NEW-02: cropped frame under LaneBound()==true must NOT acquire uncropped LaneSlot P10");
				Assert::AreEqual(0ull, mod.GrainGuardHits(), L"HIGH-NEW-02: cropped frame must report 0 GrainGuardHits");
				Assert::AreEqual(1ull, mod.GrainGuardFallbacks(), L"HIGH-NEW-02: cropped frame must record visible GrainGuardFallback");
				// E3a (superseded pin: the exact "uncropped P10/P10c skipped" reason): the reason must be visible, and the
				// crop-variant ask must reach the owner with the active rect {x 0, y barH, w W, h H - 2 barH} in luma pixels
				// (the debander's own active pixel rect of croppedFrame.crop). RED at c9a7edae8 (0 asks). GREEN with E3a.
				Assert::IsFalse(mod.LastGrainGuardFallback().empty(),
					ExtendedRangeGpuProbe::ToWide("HIGH-NEW-02 fallback reason: " + mod.LastGrainGuardFallback()).c_str());
				Assert::IsTrue(p10CropAsks >= 1, L"E3a: the cropped frame asks for the P10 CROP variant (not a plain skip)");
				Assert::IsTrue(p10CropKey.cropX == 0u && p10CropKey.cropY == static_cast<uint32_t>(barH)
					&& p10CropKey.cropW == static_cast<uint32_t>(W) && p10CropKey.cropH == static_cast<uint32_t>(H - 2 * barH),
					L"E3a: the P10 crop key is the active rect in luma pixels");
				const std::vector<double> codes24 = downloadCodes(out24.planes[0].texture);
				memo.OnSeal(620u);
				// S03 N18: every bar pixel and the full border rows (was: column W / 2 of rows barH - 1 and barH).
				Assert::AreEqual(0.0, barDeviation(codes24), 1e-3, L"HIGH-NEW-02 (thr=24): every bar pixel untouched at 64 (S03 N18)");
				Assert::IsTrue(borderMin(codes24, 1) >= 878.0, L"HIGH-NEW-02 (thr=24): border rows >= 878 in every column (zero bar bleed)");

				// (b) Cropped at wide thresholdCodes = 900.0: still rejects uncropped LaneSlot P10 and stays >= 878.0.
				VpDebander::Params p900 = p24;
				p900.thresholdCodes = 900.0;
				p900.sequence = 621u;
				pl_frame out900{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, croppedFrame, p900, out900),
					ExtendedRangeGpuProbe::ToWide(mod.LastError()).c_str());
				Assert::AreEqual(0, laneP10Hits, L"HIGH-NEW-02 (thr=900): cropped frame under LaneBound()==true must NOT acquire LaneSlot P10");
				Assert::AreEqual(0ull, mod.GrainGuardHits());
				Assert::AreEqual(2ull, mod.GrainGuardFallbacks());
				const std::vector<double> codes900 = downloadCodes(out900.planes[0].texture);
				memo.OnSeal(621u);
				// S03 N18: every bar pixel and the full border rows (was: column W / 2 of rows barH - 1 and barH).
				Assert::AreEqual(0.0, barDeviation(codes900), 1e-3, L"HIGH-NEW-02 (thr=900): every bar pixel untouched at 64 (S03 N18)");
				Assert::IsTrue(borderMin(codes900, 1) >= 878.0, L"HIGH-NEW-02 (thr=900): border rows >= 878 in every column (zero bar bleed)");

				// (c) Mandatory same-input negative control (uncropped crop = {0,0,0,0}, thr = 900.0):
				//     acquires uncropped LaneSlot P10 (laneP10Hits == 1) and bleeds > 15 codes of black-bar pull-down onto y = barH!
				const int p10AsksCropped = p10CropAsks;
				pl_frame uncroppedFrame = baseFrame;
				uncroppedFrame.crop = { 0.0f, 0.0f, 0.0f, 0.0f };
				VpDebander::Params pUncrop = p900;
				pUncrop.sequence = 622u;
				pl_frame outUncrop{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, uncroppedFrame, pUncrop, outUncrop),
					ExtendedRangeGpuProbe::ToWide(mod.LastError()).c_str());
				Assert::AreEqual(1, laneP10Hits,
					L"HIGH-NEW-02 negative control: uncropped frame under LaneBound()==true must genuinely hit LaneSlot P10");
				Assert::AreEqual(p10AsksCropped, p10CropAsks, L"E3a control: an uncropped frame asks for no P10 crop variant");
				const std::vector<double> uncropCodes = downloadCodes(outUncrop.planes[0].texture);
				memo.OnSeal(622u);
				Assert::IsTrue(codes900[barH * W + W / 2] - uncropCodes[barH * W + W / 2] > 15.0,
					L"HIGH-NEW-02 negative control: uncropped LaneSlot P10 must bleed >15 codes of black-bar pull-down onto y=barH");
			}
		}

		// W4-6.1 (T1#1) Red-Team behavioral verification:
		//  1. Symmetric opposite-pair BBAND cross check preserves a sharp thin dark step (< 0.1 code error) while
		//     smoothing an adjacent 1-code banded ramp (>= 60% staircase variance reduction, unbiased gradient mean),
		//     backed by a same-input GPU negative control running the pre-W4 unweighted 4-tap cross (> 1.5 codes bleed).
		//  2. P3 4-neighbor velocity-shear guard under temporal HOLD drops stale blur weights across a moving-object
		//     boundary (vs same-input uniform-field HOLD negative control leaking > 0.3 blur weight).
		//  3. BTB (< 0) and WTW (> 1) pass unclamped, P12/kEdgeMap absence increments visible fallback counters/reasons,
		//     registered P12 JND scales local threshold strictly within [0.5, 1.5] * thr, and thr <= 0 does zero work.
		BEGIN_TEST_METHOD_ATTRIBUTE(W4T1DebandBbandStepEdgeShearHoldBtbWtwAndJndFallbacks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(W4T1DebandBbandStepEdgeShearHoldBtbWtwAndJndFallbacks)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);

			const pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_LINEAR | PL_FMT_CAP_HOST_READABLE));
			const pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_LINEAR));
			Assert::IsNotNull(r32f, L"r32f format unavailable");
			Assert::IsNotNull(rgba32f, L"rgba32f format unavailable");

			const int W = 256, H = 128;
			constexpr double kMaxCode = 1023.0;
			auto uploadCodesF = [&](const std::vector<float>& codes) -> pl_tex
			{
				std::vector<float> norm(codes.size());
				for (size_t i = 0; i < codes.size(); ++i)
					norm[i] = static_cast<float>(static_cast<double>(codes[i]) / kMaxCode);
				pl_tex_params tp{};
				tp.w = W; tp.h = H; tp.format = r32f; tp.sampleable = true; tp.initial_data = norm.data();
				return pl_tex_create(gpu, &tp);
			};
			auto downloadCodesF = [&](pl_tex tex) -> std::vector<double>
			{
				pl_tex_params rp{};
				rp.w = W; rp.h = H; rp.format = r32f; rp.host_readable = true; rp.blit_dst = true;
				pl_tex readable = pl_tex_create(gpu, &rp);
				Assert::IsNotNull(readable);
				pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable;
				pl_tex_blit(gpu, &bp);
				std::vector<float> raw(static_cast<size_t>(W) * H, 0.0f);
				pl_tex_transfer_params dl{}; dl.tex = readable; dl.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				pl_tex_destroy(gpu, &readable);
				std::vector<double> out(raw.size());
				for (size_t i = 0; i < raw.size(); ++i)
					out[i] = static_cast<double>(raw[i]) * kMaxCode;
				return out;
			};
			auto makeYcbcrFrame = [&](pl_tex yPlane) -> pl_frame
			{
				pl_frame f{};
				f.num_planes = 1;
				f.planes[0].texture = yPlane;
				f.planes[0].components = 1;
				f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 32;
				f.repr.bits.color_depth = 10;
				f.color = pl_color_space_bt709;
				return f;
			};

			// Zero-work guard when thresholdCodes <= 0:
			{
				std::vector<float> dummy(static_cast<size_t>(W) * H, 200.0f);
				pl_tex dummyTex = uploadCodesF(dummy);
				VpDebander::Module zeroMod;
				VpDebander::Params zp;
				zp.thresholdCodes = 0.0;
				zp.colorDepth = 10;
				pl_frame zOut{};
				Assert::IsFalse(zeroMod.Apply(gpu, dispatch, makeYcbcrFrame(dummyTex), zp, zOut),
					L"thresholdCodes <= 0 must decline cleanly without dispatching work");
				Assert::AreEqual(0ull, zeroMod.Failures());
				zeroMod.Release(gpu);
				pl_tex_destroy(gpu, &dummyTex);
			}

			// 1. Sharp thin dark step (200 -> 216 codes at x = 64) next to a 1-code banded ramp (x in [112..255]):
			{
				std::vector<float> scene(static_cast<size_t>(W) * H, 200.0f);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						float code = 200.0f;
						if (x >= 64 && x < 112)
							code = 216.0f;
						else if (x >= 112)
							code = 216.0f + static_cast<float>((x - 112) / 8);   // 1-code steps every 8 px
						scene[static_cast<size_t>(y) * W + x] = code;
					}
				}
				pl_tex sceneTex = uploadCodesF(scene);

				VpDebander::Module bbandMod;
				VpDebander::Params p;
				p.thresholdCodes = 6.0;
				p.colorDepth = 10;
				p.radiusScale = 1080.0 / H;   // 16 px radius at plane height H
				p.grainGuard = false;
				pl_frame bbandOut{};
				Assert::IsTrue(bbandMod.Apply(gpu, dispatch, makeYcbcrFrame(sceneTex), p, bbandOut),
					ExtendedRangeGpuProbe::ToWide(bbandMod.LastError()).c_str());
				const std::vector<double> outBband = downloadCodesF(bbandOut.planes[0].texture);

				// Same-input GPU negative control: dispatch the pre-W4 unweighted 4-tap cross on the EXACT same sceneTex, thr, and radius.
				pl_tex_params ntp{};
				ntp.w = W; ntp.h = H; ntp.format = r32f; ntp.storable = true; ntp.blit_src = true;
				pl_tex naiveDst = pl_tex_create(gpu, &ntp);
				Assert::IsNotNull(naiveDst);
				const float thrNorm = static_cast<float>(p.thresholdCodes / kMaxCode);
				const float radPx = 16.0f;
				pl_shader_desc naiveDesc[2]{};
				naiveDesc[0].desc.name = "src";
				naiveDesc[0].desc.type = PL_DESC_SAMPLED_TEX;
				naiveDesc[0].binding.object = sceneTex;
				naiveDesc[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
				naiveDesc[0].binding.sample_mode = PL_TEX_SAMPLE_LINEAR;
				naiveDesc[1].desc.name = "dst";
				naiveDesc[1].desc.type = PL_DESC_STORAGE_IMG;
				naiveDesc[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
				naiveDesc[1].binding.object = naiveDst;
				const pl_shader_var naiveVars[2] = {
					{ pl_var_float("thr"), &thrNorm, true },
					{ pl_var_float("radius"), &radPx, true }
				};
				const char* const naiveBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(dst);
if (p.x < sz.x && p.y < sz.y) {
    vec2 inv = 1.0 / vec2(textureSize(src, 0));
    vec2 pos = vec2(p) + vec2(0.5);
    vec2 lo = vec2(0.5), hi = vec2(sz) - vec2(0.5);
    vec4 c = texture(src, pos * inv);
    uint h = uint(p.x) * 1973u + uint(p.y) * 9277u + 26699u;
    h = (h ^ (h >> 13u)) * 1540483477u;
    h ^= h >> 15u;
    float r1 = float(h & 65535u) / 65535.0;
    float r2 = float(h >> 16u) / 65535.0;
    float d = mix(1.0, radius, r1);
    vec2 o = vec2(cos(r2 * 6.2831853), sin(r2 * 6.2831853)) * d;
    vec2 q = vec2(-o.y, o.x);
    vec4 avg = 0.25 * (texture(src, clamp(pos + o, lo, hi) * inv) +
                       texture(src, clamp(pos - o, lo, hi) * inv) +
                       texture(src, clamp(pos + q, lo, hi) * inv) +
                       texture(src, clamp(pos - q, lo, hi) * inv));
    float m = abs(c.x - avg.x);
    float w = 1.0 - smoothstep(0.6 * thr, thr, m);
    imageStore(dst, p, mix(c, avg, w));
}
)GLSL";
				pl_custom_shader cs{};
				cs.description = "W4T1 naive 4-tap cross negative control";
				cs.header = "";
				cs.body = naiveBody;
				cs.descriptors = naiveDesc; cs.num_descriptors = 2;
				cs.variables = naiveVars; cs.num_variables = 2;
				cs.compute = true; cs.compute_group_size[0] = 16; cs.compute_group_size[1] = 16;
				pl_shader sh = pl_dispatch_begin(dispatch);
				Assert::IsTrue(pl_shader_custom(sh, &cs));
				pl_dispatch_compute_params cp{};
				cp.shader = &sh; cp.dispatch_size[0] = (W + 15) / 16; cp.dispatch_size[1] = (H + 15) / 16; cp.dispatch_size[2] = 1;
				Assert::IsTrue(pl_dispatch_compute(dispatch, &cp));
				const std::vector<double> outNaive = downloadCodesF(naiveDst);

				double maxBbandStepErr = 0.0, maxNaiveStepErr = 0.0;
				for (int y = 24; y < H - 24; ++y)
				{
					const size_t iL = static_cast<size_t>(y) * W + 63;
					const size_t iR = static_cast<size_t>(y) * W + 64;
					maxBbandStepErr = (std::max)(maxBbandStepErr, (std::max)(std::fabs(outBband[iL] - 200.0), std::fabs(outBband[iR] - 216.0)));
					maxNaiveStepErr = (std::max)(maxNaiveStepErr, (std::max)(std::fabs(outNaive[iL] - 200.0), std::fabs(outNaive[iR] - 216.0)));
				}
				Assert::IsTrue(maxNaiveStepErr > 1.5,
					(L"Negative control: naive unweighted 4-tap cross must bleed > 1.5 codes across 16-code step (got " +
						std::to_wstring(maxNaiveStepErr) + L")").c_str());
				Assert::IsTrue(maxBbandStepErr < 0.1,
					(L"W4-6.1 BBAND cross check must keep sharp step within < 0.1 code (got " +
						std::to_wstring(maxBbandStepErr) + L")").c_str());

				// Staircase variance off least-squares linear fit over interior ramp columns x in [128..239]:
				auto rampResidualVar = [&](auto sampleAt) -> std::pair<double, double>
				{
					std::vector<double> col;
					double mean = 0.0;
					for (int x = 128; x < 240; ++x)
					{
						double s = 0.0;
						for (int y = 24; y < H - 24; ++y)
							s += sampleAt(static_cast<size_t>(y) * W + x);
						const double c = s / static_cast<double>(H - 48);
						col.push_back(c);
						mean += c;
					}
					mean /= static_cast<double>(col.size());
					const double k = static_cast<double>(col.size());
					double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
					for (size_t i = 0; i < col.size(); ++i)
					{
						const double xi = static_cast<double>(i);
						sx += xi; sy += col[i]; sxx += xi * xi; sxy += xi * col[i];
					}
					const double b = (k * sxy - sx * sy) / (k * sxx - sx * sx);
					const double a = (sy - b * sx) / k;
					double var = 0.0;
					for (size_t i = 0; i < col.size(); ++i)
					{
						const double r = col[i] - (a + b * static_cast<double>(i));
						var += r * r;
					}
					return { var / k, mean };
				};
				const auto beforeRamp = rampResidualVar([&](size_t i) { return static_cast<double>(scene[i]); });
				const auto afterRamp = rampResidualVar([&](size_t i) { return outBband[i]; });
				Assert::IsTrue(afterRamp.first <= 0.40 * beforeRamp.first,
					(L"W4-6.1 BBAND must reduce 1-code ramp staircase variance by >= 60% (before=" +
						std::to_wstring(beforeRamp.first) + L", after=" + std::to_wstring(afterRamp.first) + L")").c_str());
				Assert::AreEqual(beforeRamp.second, afterRamp.second, 0.08,
					L"W4-6.1 symmetric pair drop must keep linear gradient mean unbiased");

				bbandMod.Release(gpu);
				pl_tex_destroy(gpu, &naiveDst);
				pl_tex_destroy(gpu, &sceneTex);
			}

			// 2. Moving foreground boundary under temporal HOLD (P3 4-neighbor shear guard vs uniform-pan negative control):
			{
				// Frame 1: flat 300.0 codes everywhere so prev_w stores w = 1.0 across the left half.
				std::vector<float> frame1(static_cast<size_t>(W) * H, 300.0f);
				// Frame 2: flat 300.0 background with a thin vertical detail ridge (+5.4 codes -> 305.4) at x = 104
				// (inside block bx = 6, columns 96..111). At thr = 6.0 and radius = 32 px, current-frame m = 5.4 < 6.0
				// yields w_cur ~ 0.156, while stale prev_w at x - 32 = 72 holds wp = 1.0!
				std::vector<float> frame2(static_cast<size_t>(W) * H, 300.0f);
				for (int y = 0; y < H; ++y)
					frame2[static_cast<size_t>(y) * W + 104] = 305.4f;

				pl_tex tex1 = uploadCodesF(frame1);
				pl_tex tex2 = uploadCodesF(frame2);

				const int fw = W / 16, fh = H / 16;
				// Uniform field (+32, 0) everywhere: shear == 0 -> naive HOLD leaks wp = 1.0 onto x = 104 (negative control).
				std::vector<float> uniformFieldData(static_cast<size_t>(fw) * fh * 4, 0.0f);
				// Sheared foreground-boundary field: foreground blocks bx >= 6 move (+32, 0) while background bx <= 5 is static (0, 0) -> shear = 32 >= 2.0 at bx = 6!
				std::vector<float> shearedFieldData(static_cast<size_t>(fw) * fh * 4, 0.0f);
				for (int by = 0; by < fh; ++by)
				{
					for (int bx = 0; bx < fw; ++bx)
					{
						const size_t idx = (static_cast<size_t>(by) * fw + bx) * 4u;
						uniformFieldData[idx + 0] = 32.0f; uniformFieldData[idx + 2] = 1.0f;
						shearedFieldData[idx + 0] = (bx >= 6) ? 32.0f : 0.0f;
						shearedFieldData[idx + 2] = 1.0f;
					}
				}
				pl_tex_params ftp{};
				ftp.w = fw; ftp.h = fh; ftp.format = rgba32f; ftp.sampleable = true;
				ftp.initial_data = uniformFieldData.data();
				pl_tex uniformField = pl_tex_create(gpu, &ftp);
				ftp.initial_data = shearedFieldData.data();
				pl_tex shearedField = pl_tex_create(gpu, &ftp);
				Assert::IsNotNull(uniformField);
				Assert::IsNotNull(shearedField);

				VpDebander::Params hp;
				hp.thresholdCodes = 6.0;
				hp.colorDepth = 10;
				hp.radiusScale = 2.0 * (1080.0 / H);   // 32 px radius so taps clear the 1-px ridge at x = 104
				hp.holdAlpha = 0.10;
				hp.grainGuard = false;

				auto runHoldPair = [&](pl_tex fieldTex) -> double
				{
					VpDebander::Module m;
					pl_frame out{};
					VpDebander::Params p1 = hp; p1.field = fieldTex; p1.sequence = 200u;
					Assert::IsTrue(m.Apply(gpu, dispatch, makeYcbcrFrame(tex1), p1, out));
					VpDebander::Params p2 = hp; p2.field = fieldTex; p2.sequence = 201u;
					Assert::IsTrue(m.Apply(gpu, dispatch, makeYcbcrFrame(tex2), p2, out));
					if (fieldTex != nullptr)
						Assert::AreEqual(1ull, m.HeldFrames());
					const std::vector<double> codes = downloadCodesF(out.planes[0].texture);
					m.Release(gpu);
					double sum = 0.0;
					for (int y = 32; y < H - 32; ++y)
						sum += codes[static_cast<size_t>(y) * W + 104];
					return sum / static_cast<double>(H - 64);
				};

				const double curNoHold = runHoldPair(nullptr);         // ground-truth current-frame decision (~304.5)
				const double uniformHeld = runHoldPair(uniformField);  // zero-shear negative control: leaks wp=1.0 -> crushes toward ~300.5
				const double shearedHeld = runHoldPair(shearedField);  // W4-6.1 shear guard: drops hold at boundary -> matches curNoHold!

				const double naiveWeightLeak = (curNoHold - uniformHeld) / 5.4;
				Assert::IsTrue(naiveWeightLeak > 0.30,
					(L"Negative control: zero-shear HOLD must leak > 0.30 blur weight onto ridge (leak=" +
						std::to_wstring(naiveWeightLeak) + L")").c_str());
				Assert::AreEqual(curNoHold, shearedHeld, 0.05,
					L"W4-6.1 P3 shear guard must drop stale HOLD weight at moving-object boundary (matching current-frame w)");

				pl_tex_destroy(gpu, &uniformField);
				pl_tex_destroy(gpu, &shearedField);
				pl_tex_destroy(gpu, &tex1);
				pl_tex_destroy(gpu, &tex2);
			}

			// 3. BTB/WTW unclamped preservation + P12/kEdgeMap absent fallback visibility + bounded [0.5, 1.5] * thr P12 JND:
			{
				std::vector<float> extCodes(static_cast<size_t>(W) * H, 500.0f);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						if (x < 64)
							extCodes[static_cast<size_t>(y) * W + x] = -45.0f;     // BTB (< 0)
						else if (x >= 192)
							extCodes[static_cast<size_t>(y) * W + x] = 1140.0f;    // WTW (> 1023)
						else if (x >= 128)
							extCodes[static_cast<size_t>(y) * W + x] = 508.0f;     // 8-code step at x = 128 (between 1.0x and 1.5x of thr=6)
					}
				}
				pl_tex extTex = uploadCodesF(extCodes);

				VpSkeleton::SkeletonMemo memo;
				memo.SetHost(&memo);
				memo.SetRenderThread(std::this_thread::get_id());

				VpDebander::Module mod;
				VpDebander::Params p;
				p.thresholdCodes = 6.0;
				p.colorDepth = 10;
				p.radiusScale = 1080.0 / H;
				p.grainGuard = false;
				p.memo = &memo;
				p.sequence = 301u;

				// (a) P12 and kEdgeMap absent on memo -> visible fallback counters & non-empty reasons; BTB/WTW unclamped:
				pl_frame outAbsent{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, makeYcbcrFrame(extTex), p, outAbsent));
				Assert::AreEqual(0ull, mod.JndHits());
				Assert::AreEqual(1ull, mod.JndFallbacks(), L"Absent P12 must increment JndFallbacks()");
				Assert::IsTrue(mod.LastJndFallback().find("P12 unavailable") != std::string::npos,
					L"LastJndFallback() must name P12 unavailability");
				Assert::AreEqual(0ull, mod.EdgeMapHits());
				Assert::AreEqual(1ull, mod.EdgeMapFallbacks(), L"Absent kEdgeMap must increment EdgeMapFallbacks()");
				Assert::IsTrue(mod.LastEdgeMapFallback().find("kEdgeMap unavailable") != std::string::npos,
					L"LastEdgeMapFallback() must name kEdgeMap unavailability");

				const std::vector<double> codesAbsent = downloadCodesF(outAbsent.planes[0].texture);
				Assert::AreEqual(-45.0, codesAbsent[64 * W + 20], 0.05, L"BTB (< 0) must pass unclamped");
				Assert::AreEqual(1140.0, codesAbsent[64 * W + 220], 0.05, L"WTW (> 1023) must pass unclamped");

				// (b) Register P12 with low visibility V = 0.05 vs high visibility V = 5.0 (conf = 1.0):
				//     F16 direct scaling with V: high V = 5.0 boosts to 1.5x (thr_local = 9.0, smoothing the 8-code step at x = 128),
				//     whereas low V = 0.05 damps to 0.5x (keeping the 8-code step exact!).
				const int rb = RegionEvidence::BlockSizeFor(H);
				const int gw = (W + rb - 1) / rb, gh = (H + rb - 1) / rb;
				std::vector<float> p12LoData(static_cast<size_t>(gw) * gh * 4, 0.0f);
				std::vector<float> p12HiData(static_cast<size_t>(gw) * gh * 4, 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(gw) * gh; ++i)
				{
					p12LoData[i * 4 + 2] = 0.05f; p12LoData[i * 4 + 3] = 1.0f;   // low V -> damped to 0.5x
					p12HiData[i * 4 + 2] = 5.0f;  p12HiData[i * 4 + 3] = 1.0f;   // high V -> boosted to 1.5x
				}
				pl_tex_params ltp{};
				ltp.w = gw; ltp.h = gh; ltp.format = rgba32f; ltp.sampleable = true;
				ltp.initial_data = p12LoData.data();
				pl_tex p12LoTex = pl_tex_create(gpu, &ltp);
				ltp.initial_data = p12HiData.data();
				pl_tex p12HiTex = pl_tex_create(gpu, &ltp);
				Assert::IsNotNull(p12LoTex);
				Assert::IsNotNull(p12HiTex);

				pl_tex activeP12 = p12LoTex;
				VpSkeleton::OwnerFill p12Fill;
				p12Fill.view = true;
				p12Fill.frameScoped = true;
				p12Fill.fill = [&](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out)
				{
					out.gpu.resource = const_cast<void*>(static_cast<const void*>(activeP12));
					out.gpu.width = static_cast<uint32_t>(gw);
					out.gpu.height = static_cast<uint32_t>(gh);
					out.gpu.bytes = 0;
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP12LightLevel, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP12LightLevel), std::move(p12Fill)) == Reg::Registered);

				p.sequence = 302u;
				pl_frame outP12Lo{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, makeYcbcrFrame(extTex), p, outP12Lo));
				Assert::AreEqual(1ull, mod.JndHits(), L"Registered P12 must increment JndHits()");
				Assert::IsTrue(mod.LastJndFallback().empty(), L"P12 hit must clear LastJndFallback()");
				const std::vector<double> codesP12Lo = downloadCodesF(outP12Lo.planes[0].texture);
				memo.OnSeal(302u);

				activeP12 = p12HiTex;
				p.sequence = 303u;
				pl_frame outP12Hi{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, makeYcbcrFrame(extTex), p, outP12Hi));
				Assert::AreEqual(2ull, mod.JndHits());
				const std::vector<double> codesP12Hi = downloadCodesF(outP12Hi.planes[0].texture);
				memo.OnSeal(303u);

				double diffLo = 0.0, diffHi = 0.0;
				for (int y = 24; y < H - 24; ++y)
				{
					diffLo += std::fabs(codesP12Lo[static_cast<size_t>(y) * W + 127] - 500.0);
					diffHi += std::fabs(codesP12Hi[static_cast<size_t>(y) * W + 127] - 500.0);
				}
				diffLo /= static_cast<double>(H - 48);
				diffHi /= static_cast<double>(H - 48);
				Assert::IsTrue(diffHi > 0.4, L"High visibility V = 5.0 (1.5x thr = 9.0) must smooth across the 8-code step");
				Assert::IsTrue(diffLo < 0.01, L"Low visibility V = 0.05 (0.5x thr) must preserve the 8-code step exact");

				mod.Release(gpu);
				pl_tex_destroy(gpu, &p12LoTex);
				pl_tex_destroy(gpu, &p12HiTex);
				pl_tex_destroy(gpu, &extTex);
			}

			pl_dispatch_destroy(&dispatch);
		}

		// Slice 4 HIGH-01: shipping-default LaneSlot kP10GrainSplit carries a non-null textureSet
		// (SkeletonAcquireLane Compact layout). VpDebander::Module::Apply must accept it via
		// GrainSplit::Gpu::FrameOf(slotRes) with zero fallbacks.
		BEGIN_TEST_METHOD_ATTRIBUTE(LaneSlotP10GrainSplitWithNonNullTextureSetIsAccepted)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LaneSlotP10GrainSplitWithNonNullTextureSetIsAccepted)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);
			struct DispatchCleanup { pl_dispatch d; ~DispatchCleanup() { if (d) pl_dispatch_destroy(&d); } } dispCleanup{ dispatch };
			struct TexGuard {
				pl_gpu gpu; pl_tex tex;
				TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			};
			struct MemoGpuGuard {
				Vpv::Skeleton::OwnerGpuDevice ownerDev;
				VpSkeleton::SkeletonMemo memo;
				explicit MemoGpuGuard(pl_gpu g) : ownerDev(g) {}
				~MemoGpuGuard() { memo.ReleaseGpuSpots(); ownerDev.Release(); }
			};

			const int W = 64, H = 64;
			std::vector<uint16_t> srcData(static_cast<size_t>(W) * H);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					srcData[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((400 + (x / 16) * 4) << 6);

			pl_tex_params sp{};
			sp.w = W; sp.h = H; sp.format = pl_find_named_fmt(gpu, "r16"); sp.sampleable = true; sp.initial_data = srcData.data();
			TexGuard srcGuard(gpu, pl_tex_create(gpu, &sp));
			Assert::IsNotNull(srcGuard.tex);

			// Compute real Compact GrainSplit::Gpu::Frame on WARP and expose it through a LaneSlot
			// (non-null textureSet, exact shipping SkeletonAcquireLane Compact layout).
			pl_frame f{};
			f.num_planes = 1;
			f.planes[0].texture = srcGuard.tex;
			f.planes[0].components = 1;
			f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			f.repr.sys = PL_COLOR_SYSTEM_BT_709;
			f.repr.levels = PL_COLOR_LEVELS_LIMITED;
			f.repr.bits.sample_depth = 16;
			f.repr.bits.color_depth = 10;
			f.repr.bits.bit_shift = 6;
			f.color = pl_color_space_bt709;

			GrainSplit::Gpu::Splitter splitter;
			struct SplitCleanup { pl_gpu g; GrainSplit::Gpu::Splitter& s; ~SplitCleanup() { s.Release(g); } } splitCleanup{ gpu, splitter };
			GrainSplit::Gpu::Options sopt;
			sopt.seq = 201u;
			sopt.storage = GrainSplit::Storage::Compact;
			const double cu = VpvGpu::CodeUnit(srcGuard.tex, f.repr.bits, 10);
			Assert::IsTrue(splitter.Compute(gpu, dispatch, srcGuard.tex, 0, cu, 1.0, GrainSplit::Gpu::BlockFor(1.0),
				GrainSplit::Params{}, sopt), L"real Compact GrainSplit::Gpu::Splitter::Compute must succeed");
			auto p10Frame = std::make_shared<GrainSplit::Gpu::Frame>(splitter.Out());
			int fakeTextureSetTag = 0x5107;

			MemoGpuGuard gpuMemo(gpu);
			int hostTag = 0;
			gpuMemo.memo.SetHost(&hostTag);
			gpuMemo.memo.SetRenderThread(std::this_thread::get_id());
			gpuMemo.memo.SetGpuDispatcherPresent(true);
			gpuMemo.memo.SetGpuBudget(true, uint64_t(1) << 28);
			gpuMemo.memo.SetGpuDevice(&gpuMemo.ownerDev);

			VpSkeleton::OwnerFill p10Fill;
			p10Fill.view = true;
			p10Fill.frameScoped = true;
			p10Fill.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
			p10Fill.fill = [p10Frame, &fakeTextureSetTag, W, H](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				out.gpu.resource = static_cast<void*>(p10Frame.get());
				out.gpu.textureSet = &fakeTextureSetTag;   // non-null LaneSlot Compact textureSet!
				out.gpu.keepAlive = p10Frame;
				out.gpu.width = static_cast<uint32_t>(W);
				out.gpu.height = static_cast<uint32_t>(H);
				return true;
			};
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			Assert::IsTrue(gpuMemo.memo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(p10Fill)) == Reg::Registered);

			// Register matching kP11RegionBlockStats structure tensor (re_s1) so both P10 (LaneSlot Compact) and P11 satisfy GrainGuardHits.
			const RegionEvidence::Grid p11Grid = RegionEvidence::MakeGrid(W, H, RegionEvidence::BlockSizeFor(H));
			std::vector<float> s1Data(static_cast<size_t>(p11Grid.gw) * static_cast<size_t>(p11Grid.gh) * 4u, 0.0f);
			pl_tex_params s1p{};
			s1p.w = p11Grid.gw;
			s1p.h = p11Grid.gh;
			s1p.format = pl_find_named_fmt(gpu, "rgba32f");
			s1p.sampleable = true;
			s1p.initial_data = s1Data.data();
			TexGuard s1Guard(gpu, pl_tex_create(gpu, &s1p));
			Assert::IsNotNull(s1Guard.tex);
			VpSkeleton::OwnerFill p11Fill;
			p11Fill.view = true;
			p11Fill.frameScoped = true;
			p11Fill.fill = [tex = s1Guard.tex, gw = p11Grid.gw, gh = p11Grid.gh](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				out.gpu.resource = const_cast<void*>(static_cast<const void*>(tex));
				out.gpu.view = const_cast<void*>(static_cast<const void*>(tex));
				out.gpu.width = static_cast<uint32_t>(gw);
				out.gpu.height = static_cast<uint32_t>(gh);
				return true;
			};
			Assert::IsTrue(gpuMemo.memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(p11Fill)) == Reg::Registered);

			VpDebander::Params params;
			params.thresholdCodes = 6.0;
			params.colorDepth = 10;
			params.radiusScale = 1.0;
			params.grainGuard = true;
			params.grainSplit = true;
			params.sequence = 201u;
			params.memo = &gpuMemo.memo;

			VpDebander::Module mod;
			struct ModCleanup { pl_gpu g; VpDebander::Module& m; ~ModCleanup() { m.Release(g); } } modCleanup{ gpu, mod };
			pl_frame out{};
			Assert::IsTrue(mod.Apply(gpu, dispatch, f, params, out),
				ExtendedRangeGpuProbe::ToWide(mod.LastError()).c_str());
			Assert::AreEqual(1ull, mod.GrainGuardHits(),
				L"HIGH-01: VpDebander must accept LaneSlot kP10GrainSplit with non-null textureSet");
			Assert::AreEqual(0ull, mod.GrainGuardFallbacks(),
				L"HIGH-01: LaneSlot kP10GrainSplit must incur zero fallbacks");

			// RP-19: download output pixels and verify bit-exact equality against textureSet == nullptr control!
			auto downloadR16 = [&](pl_tex tex) -> std::vector<uint16_t> {
				pl_tex_params rp{};
				rp.w = W; rp.h = H; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				TexGuard readable(gpu, pl_tex_create(gpu, &rp));
				Assert::IsNotNull(readable.tex);
				pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable.tex;
				pl_tex_blit(gpu, &bp);
				std::vector<uint16_t> buf(static_cast<size_t>(W) * H, 0);
				pl_tex_transfer_params tr{}; tr.tex = readable.tex; tr.ptr = buf.data();
				Assert::IsTrue(pl_tex_download(gpu, &tr));
				return buf;
			};
			const std::vector<uint16_t> lanePixels = downloadR16(out.planes[0].texture);

			// Control: identical P10 with textureSet == nullptr.
			MemoGpuGuard ctrlMemo(gpu);
			ctrlMemo.memo.SetHost(&hostTag);
			ctrlMemo.memo.SetRenderThread(std::this_thread::get_id());
			ctrlMemo.memo.SetGpuDispatcherPresent(true);
			ctrlMemo.memo.SetGpuBudget(true, uint64_t(1) << 28);
			ctrlMemo.memo.SetGpuDevice(&ctrlMemo.ownerDev);
			{
				VpSkeleton::OwnerFill ctrlP10;
				ctrlP10.view = true; ctrlP10.frameScoped = true;
				ctrlP10.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
				ctrlP10.fill = [p10Frame, W, H](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& o) {
					o.gpu.resource = static_cast<void*>(p10Frame.get());
					o.gpu.textureSet = nullptr;
					o.gpu.keepAlive = p10Frame;
					o.gpu.width = static_cast<uint32_t>(W); o.gpu.height = static_cast<uint32_t>(H);
					return true;
				};
				Assert::IsTrue(ctrlMemo.memo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(ctrlP10)) == Reg::Registered);
				VpSkeleton::OwnerFill ctrlP11;
				ctrlP11.view = true; ctrlP11.frameScoped = true;
				ctrlP11.fill = [tex = s1Guard.tex, gw = p11Grid.gw, gh = p11Grid.gh](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& o) {
					o.gpu.resource = const_cast<void*>(static_cast<const void*>(tex));
					o.gpu.view = const_cast<void*>(static_cast<const void*>(tex));
					o.gpu.width = static_cast<uint32_t>(gw); o.gpu.height = static_cast<uint32_t>(gh);
					return true;
				};
				Assert::IsTrue(ctrlMemo.memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(ctrlP11)) == Reg::Registered);
			}
			VpDebander::Module modCtrl;
			struct ModCtrlCleanup { pl_gpu g; VpDebander::Module& m; ~ModCtrlCleanup() { m.Release(g); } } modCtrlCleanup{ gpu, modCtrl };
			VpDebander::Params ctrlParams = params;
			ctrlParams.memo = &ctrlMemo.memo;
			pl_frame outCtrl{};
			Assert::IsTrue(modCtrl.Apply(gpu, dispatch, f, ctrlParams, outCtrl),
				ExtendedRangeGpuProbe::ToWide(modCtrl.LastError()).c_str());
			const std::vector<uint16_t> ctrlPixels = downloadR16(outCtrl.planes[0].texture);
			Assert::IsTrue(lanePixels.size() == ctrlPixels.size() &&
				std::memcmp(lanePixels.data(), ctrlPixels.data(), lanePixels.size() * sizeof(uint16_t)) == 0,
				L"RP-19: LaneSlot non-null textureSet output must be bit-identical to textureSet == nullptr control");

			// RP-19 Negative control: invalid Frame::version is rejected cleanly (0 hits, 1 fallback).
			{
				auto badFrame = std::make_shared<GrainSplit::Gpu::Frame>(*p10Frame);
				badFrame->version = 0u;
				MemoGpuGuard badMemo(gpu);
				badMemo.memo.SetHost(&hostTag);
				badMemo.memo.SetRenderThread(std::this_thread::get_id());
				badMemo.memo.SetGpuDispatcherPresent(true);
				badMemo.memo.SetGpuBudget(true, uint64_t(1) << 28);
				badMemo.memo.SetGpuDevice(&badMemo.ownerDev);
				VpSkeleton::OwnerFill badP10;
				badP10.view = true; badP10.frameScoped = true;
				badP10.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
				badP10.fill = [badFrame, &fakeTextureSetTag, W, H](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& o) {
					o.gpu.resource = static_cast<void*>(badFrame.get());
					o.gpu.textureSet = &fakeTextureSetTag;
					o.gpu.keepAlive = badFrame;
					o.gpu.width = static_cast<uint32_t>(W); o.gpu.height = static_cast<uint32_t>(H);
					return true;
				};
				Assert::IsTrue(badMemo.memo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(badP10)) == Reg::Registered);
				VpDebander::Module modBad;
				struct ModBadCleanup { pl_gpu g; VpDebander::Module& m; ~ModBadCleanup() { m.Release(g); } } modBadCleanup{ gpu, modBad };
				VpDebander::Params badParams = params;
				badParams.memo = &badMemo.memo;
				pl_frame outBad{};
				Assert::IsTrue(modBad.Apply(gpu, dispatch, f, badParams, outBad),
					ExtendedRangeGpuProbe::ToWide(modBad.LastError()).c_str());
				Assert::AreEqual(0ull, modBad.GrainGuardHits(), L"RP-19 negative control: stale/bad version must yield 0 P10 hits");
				Assert::AreEqual(1ull, modBad.GrainGuardFallbacks(), L"RP-19 negative control: stale/bad version must record 1 fallback");
			}
		}

		// B7 M-5 / PROD-BUG-10 + Audit HIGH #5: VpDebander uses one unified luma P10 scale at both 1080p (1.0)
		// and 4K (2.0 = BlockSizeFor(2160)/16.0), independent of LaneBound():
		//  - analysis_lane=on reuses the canonical lane P10 slot with 0 duplicate owner fills;
		//  - analysis_lane=off produces bit-identical output to analysis_lane=on at 720p, 1080p, and 4K;
		//  - negative control: mismatched 12-bit codeUnit misses the 10-bit lane slot and invokes owner fill.
		BEGIN_TEST_METHOD_ATTRIBUTE(LaneBoundDebanderMatchesLaneP10ScaleWithoutDuplicateOwnerFill)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LaneBoundDebanderMatchesLaneP10ScaleWithoutDuplicateOwnerFill)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);
			struct DispatchCleanup { pl_dispatch d; ~DispatchCleanup() { if (d) pl_dispatch_destroy(&d); } } dispCleanup{ dispatch };
			struct TexGuard {
				pl_gpu gpu; pl_tex tex;
				TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				TexGuard(const TexGuard&) = delete;
				TexGuard& operator=(const TexGuard&) = delete;
			};

			auto readbackU16 = [&](pl_tex tex, int w, int h) -> std::vector<uint16_t> {
				pl_tex_params rp{};
				rp.w = w; rp.h = h; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				TexGuard readable(gpu, pl_tex_create(gpu, &rp));
				Assert::IsNotNull(readable.tex);
				pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable.tex;
				pl_tex_blit(gpu, &bp);
				std::vector<uint16_t> raw(static_cast<size_t>(w) * h);
				pl_tex_transfer_params dl{}; dl.tex = readable.tex; dl.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				return raw;
			};

			struct ResCase { const char* name; int w, h; double radiusScale; double expectedScale; };
			const ResCase cases[] = {
				{ "720p",  64,  720, 720.0 / 1080.0, 0.5 },
				{ "1080p", 64, 1080, 1.0,            1.0 },
				{ "4K",    64, 2160, 2.0,            2.0 },
			};

			for (const ResCase& rc : cases)
			{
				const int W = rc.w, H = rc.h;
				const double laneScale = GrainSplit::Gpu::LumaSplitScaleForHeight(H);
				const int laneB = GrainSplit::Gpu::BlockFor(laneScale);
				Assert::AreEqual(GrainSplit::Gpu::LumaSplitScaleForHeight(rc.h), laneScale, 1e-9,
					ExtendedRangeGpuProbe::ToWide(std::string(rc.name) + ": canonical lane scale matches LumaSplitScaleForHeight(H)").c_str());

				// Non-trivial shallow banded gradient + mild grain so deband output is non-vacuous.
				std::mt19937 rng(static_cast<unsigned>(rc.h));
				std::uniform_int_distribution<int> jitter(-2, 2);
				std::vector<uint16_t> srcData(static_cast<size_t>(W) * H);
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						const int band = 4 * (100 + ((x / 16 + y / 32) % 32)) + jitter(rng);
						srcData[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((std::min)(1023, (std::max)(0, band)) << 6);
					}
				pl_tex_params sp{};
				sp.w = W; sp.h = H; sp.format = pl_find_named_fmt(gpu, "r16"); sp.sampleable = true; sp.initial_data = srcData.data();
				TexGuard srcGuard(gpu, pl_tex_create(gpu, &sp));
				Assert::IsNotNull(srcGuard.tex);

				pl_frame f{};
				f.num_planes = 1;
				f.planes[0].texture = srcGuard.tex;
				f.planes[0].components = 1;
				f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16; f.repr.bits.color_depth = 10; f.repr.bits.bit_shift = 6;
				f.color = pl_color_space_bt709;
				// CF-D A: the split needs the shared P11 too (no private tensor). Both memos get the SAME default-key P11 (the zero
				// tensor, as the lane slot hands it), so the on / off comparison below still isolates the P10 key and scale.
				TexGuard p11Zero(gpu, VpvTestSupport::UploadZeroP11(gpu, W, H));
				Assert::IsNotNull(p11Zero.tex, L"zero P11 grid");

				GrainSplit::Gpu::Splitter splitter;
				struct SplitCleanup { pl_gpu g; GrainSplit::Gpu::Splitter& s; ~SplitCleanup() { s.Release(g); } } splitCleanup{ gpu, splitter };
				GrainSplit::Gpu::Options sopt;
				sopt.seq = 301u;
				sopt.storage = GrainSplit::Storage::Full;
				const double cu = VpvGpu::CodeUnit(srcGuard.tex, f.repr.bits, 10);
				Assert::IsTrue(splitter.Compute(gpu, dispatch, srcGuard.tex, 0, cu, laneScale, laneB, GrainSplit::Params{}, sopt),
					L"lane-scale P10 compute succeeds");
				auto laneFrame = std::make_shared<GrainSplit::Gpu::Frame>(splitter.Out());
				const VpSkeleton::VariantKey laneKey = GrainSplit::Gpu::VariantFor(W, H, laneScale, 10);

				// 1. analysis_lane=on: lane bound at laneKey; counting owner fill detects any duplicate compute.
				std::vector<uint16_t> outLaneOn;
				{
					Vpv::Skeleton::OwnerGpuDevice ownerDev(gpu);
					VpSkeleton::SkeletonMemo memo;
					struct MemoCleanup {
						Vpv::Skeleton::OwnerGpuDevice& d; VpSkeleton::SkeletonMemo& m;
						~MemoCleanup() { m.ReleaseGpuSpots(); d.Release(); }
					} memoCleanup{ ownerDev, memo };
					int hostTag = 0;
					memo.SetHost(&hostTag);
					memo.SetRenderThread(std::this_thread::get_id());
					memo.SetGpuDispatcherPresent(true);
					memo.SetGpuBudget(true, uint64_t(1) << 28);
					memo.SetGpuDevice(&ownerDev);
					VpvTestSupport::ServePlainP11(memo, p11Zero.tex);

					int laneHits = 0, duplicateOwnerFills = 0, laneToken = 0, fakeTextureSetTag = 0x5108;
					VpSkeleton::LaneSlotSource laneSrc;
					laneSrc.token = &laneToken;
					laneSrc.read = [laneFrame, &laneHits, &fakeTextureSetTag, W, H](
						VpSkeleton::ProductId id, uint64_t seq, VpSkeleton::AcquireForm form, VpSkeleton::LaneSlotSource::Read* out) -> VpSkeleton::LaneSlotSource::State {
						if (id != VpSkeleton::kP10GrainSplit || form != VpSkeleton::AcquireForm::Gpu)
							return VpSkeleton::LaneSlotSource::State::NotLaneProduct;
						if (seq != 301u)
							return VpSkeleton::LaneSlotSource::State::Absent;
						++laneHits;
						out->gpu.resource = static_cast<void*>(laneFrame.get());
						out->gpu.textureSet = &fakeTextureSetTag;
						out->gpu.keepAlive = laneFrame;
						out->gpu.width = static_cast<uint32_t>(W);
						out->gpu.height = static_cast<uint32_t>(H);
						out->gpu.seq = seq;
						return VpSkeleton::LaneSlotSource::State::Present;
					};
					laneSrc.matchesVariant = [laneKey](VpSkeleton::ProductId id, VpSkeleton::VariantKey v) -> bool {
						return id == VpSkeleton::kP10GrainSplit && v == laneKey;
					};
					memo.BindLane(std::move(laneSrc), {});
					struct UnbindGuard {
						VpSkeleton::SkeletonMemo& m; const void* tok;
						~UnbindGuard() { m.UnbindLane(tok); }
					} unbindGuard{ memo, &laneToken };

					VpSkeleton::OwnerFill countFill;
					countFill.view = true; countFill.frameScoped = true;
					countFill.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
					countFill.fill = [&duplicateOwnerFills](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput&) {
						++duplicateOwnerFills;
						return false;
					};
					Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
						VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(countFill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

					VpDebander::Params params;
					params.thresholdCodes = 6.0; params.colorDepth = 10; params.radiusScale = rc.radiusScale;
					params.grainGuard = true; params.grainSplit = true; params.sequence = 301u;
					params.memo = &memo;
					VpDebander::Module mod;
					struct ModCleanup { pl_gpu g; VpDebander::Module& m; ~ModCleanup() { m.Release(g); } } mc{ gpu, mod };
					pl_frame out{};
					Assert::IsTrue(mod.Apply(gpu, dispatch, f, params, out), ExtendedRangeGpuProbe::ToWide(mod.LastError()).c_str());
					Assert::AreEqual(1, laneHits, ExtendedRangeGpuProbe::ToWide(std::string(rc.name) + ": lane-bound VpDebander hits lane P10 slot").c_str());
					Assert::AreEqual(0, duplicateOwnerFills, ExtendedRangeGpuProbe::ToWide(std::string(rc.name) + ": zero duplicate P10 owner fills").c_str());
					Assert::IsTrue(VpvTestSupport::PauseReason(mod).empty(),
						ExtendedRangeGpuProbe::ToWide(std::string(rc.name) + ": served (" + VpvTestSupport::PauseReason(mod) + ")").c_str());
					outLaneOn = readbackU16(out.planes[0].texture, W, H);

					// Negative control: 12-bit codeUnit mismatches 10-bit laneKey -> falls through to owner fill cleanly.
					VpDebander::Params params12;
					params12.thresholdCodes = 6.0; params12.colorDepth = 12; params12.radiusScale = rc.radiusScale;
					params12.grainGuard = true; params12.grainSplit = true; params12.sequence = 301u;
					params12.memo = &memo;
					VpDebander::Module mod12;
					struct ModCleanup12 { pl_gpu g; VpDebander::Module& m; ~ModCleanup12() { m.Release(g); } } mc12{ gpu, mod12 };
					pl_frame out12{};
					Assert::IsTrue(mod12.Apply(gpu, dispatch, f, params12, out12), ExtendedRangeGpuProbe::ToWide(mod12.LastError()).c_str());
					Assert::AreEqual(1, duplicateOwnerFills, ExtendedRangeGpuProbe::ToWide(std::string(rc.name) + ": negative control mismatched codeUnit invokes owner fill").c_str());
				}

				// 2. analysis_lane=off: unbound memo serving P10 via owner fill must request the EXACT same laneKey
				//    and produce bit-identical debanded output to analysis_lane=on!
				std::vector<uint16_t> outLaneOff;
				{
					Vpv::Skeleton::OwnerGpuDevice ownerDev(gpu);
					VpSkeleton::SkeletonMemo memoOff;
					struct MemoCleanup {
						Vpv::Skeleton::OwnerGpuDevice& d; VpSkeleton::SkeletonMemo& m;
						~MemoCleanup() { m.ReleaseGpuSpots(); d.Release(); }
					} memoCleanup{ ownerDev, memoOff };
					int hostTag = 0;
					memoOff.SetHost(&hostTag);
					memoOff.SetRenderThread(std::this_thread::get_id());
					memoOff.SetGpuDispatcherPresent(true);
					memoOff.SetGpuBudget(true, uint64_t(1) << 28);
					memoOff.SetGpuDevice(&ownerDev);
					VpvTestSupport::ServePlainP11(memoOff, p11Zero.tex);
					Assert::IsFalse(memoOff.LaneBound(), L"precondition: analysis_lane=off memo has no lane bound");

					VpSkeleton::VariantKey requestedKey{};
					int ownerFills = 0;
					VpSkeleton::OwnerFill serveFill;
					serveFill.view = true; serveFill.frameScoped = true;
					serveFill.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
					serveFill.fill = [laneFrame, laneKey, &requestedKey, &ownerFills, W, H](
						const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
						requestedKey = req.variant;
						++ownerFills;
						if (req.seq != 301u || !(req.variant == laneKey))
							return false;
						out.gpu.resource = static_cast<void*>(laneFrame.get());
						out.gpu.keepAlive = laneFrame;
						out.gpu.width = static_cast<uint32_t>(W);
						out.gpu.height = static_cast<uint32_t>(H);
						out.gpu.bytes = 0;
						return true;
					};
					Assert::IsTrue(memoOff.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
						VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(serveFill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

					VpDebander::Params paramsOff;
					paramsOff.thresholdCodes = 6.0; paramsOff.colorDepth = 10; paramsOff.radiusScale = rc.radiusScale;
					paramsOff.grainGuard = true; paramsOff.grainSplit = true; paramsOff.sequence = 301u;
					paramsOff.memo = &memoOff;
					VpDebander::Module modOff;
					struct ModCleanupOff { pl_gpu g; VpDebander::Module& m; ~ModCleanupOff() { m.Release(g); } } mcOff{ gpu, modOff };
					pl_frame out{};
					Assert::IsTrue(modOff.Apply(gpu, dispatch, f, paramsOff, out), ExtendedRangeGpuProbe::ToWide(modOff.LastError()).c_str());
					Assert::AreEqual(1, ownerFills, ExtendedRangeGpuProbe::ToWide(std::string(rc.name) + ": analysis_lane=off acquires via owner fill").c_str());
					Assert::IsTrue(requestedKey == laneKey,
						ExtendedRangeGpuProbe::ToWide(std::string(rc.name) + ": analysis_lane=off requests exact same P10 VariantKey/scale as analysis_lane=on").c_str());
					Assert::IsTrue(VpvTestSupport::PauseReason(modOff).empty(),
						ExtendedRangeGpuProbe::ToWide(std::string(rc.name) + ": served off (" + VpvTestSupport::PauseReason(modOff) + ")").c_str());
					outLaneOff = readbackU16(out.planes[0].texture, W, H);
				}

				Assert::AreEqual(outLaneOn.size(), outLaneOff.size());
				Assert::IsTrue(outLaneOn == outLaneOff,
					ExtendedRangeGpuProbe::ToWide(std::string(rc.name) + ": analysis_lane=on and analysis_lane=off produce bit-identical deband output").c_str());
			}
		}
		BEGIN_TEST_METHOD_ATTRIBUTE(DebandCroppedBandMemoHoldPingPongAndGrainVetoOrder)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DebandCroppedBandMemoHoldPingPongAndGrainVetoOrder)
		{
			TargetLutGpuFixture fx; Assert::IsTrue(fx.Create());
			pl_gpu g = fx.Gpu(); pl_dispatch dp = pl_dispatch_create(fx.Log(), g);
			struct DG { pl_dispatch d; ~DG() { if (d) pl_dispatch_destroy(&d); } } dg{ dp };
			struct TG { pl_gpu g; pl_tex t; ~TG() { if (g && t) pl_tex_destroy(g, &t); } };
			struct DebandGuard { pl_gpu g; VpDebander::Module& m; ~DebandGuard() { if (g) m.Release(g); } };
			const int W = 128, H = 64, B = 16, GW = W / 16, GH = H / 16;
			auto upSz = [&](const std::vector<int>& c, int w, int h) {
				std::vector<uint16_t> u(c.size()); for (size_t i = 0; i < c.size(); ++i) u[i] = uint16_t(c[i] << 6);
				pl_tex_params p{}; p.w = w; p.h = h; p.format = pl_find_named_fmt(g, "r16"); p.sampleable = true; p.initial_data = u.data();
				return pl_tex_create(g, &p);
			};
			auto up = [&](const std::vector<int>& c) { return upSz(c, W, H); };
			auto mfSz = [&](pl_tex t, int w, float y0 = 0.f, float y1 = 0.f) {
				pl_frame f{}; f.num_planes = 1; f.planes[0].texture = t; f.planes[0].components = 1;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709; f.repr.levels = PL_COLOR_LEVELS_LIMITED; f.repr.bits = { 16, 10, 6 };
				if (y1 > y0) f.crop = { 0.f, y0, float(w), y1 };
				return f;
			};
			auto mf = [&](pl_tex t, float y0 = 0.f, float y1 = 0.f) { return mfSz(t, W, y0, y1); };
			auto dlSz = [&](pl_tex t, int w, int h) {
				pl_tex_params p{}; p.w = w; p.h = h; p.format = t->params.format; p.host_readable = true; p.blit_dst = true;
				TG r{ g, pl_tex_create(g, &p) }; pl_tex_blit_params b{}; b.src = t; b.dst = r.t; pl_tex_blit(g, &b);
				std::vector<uint16_t> u(size_t(w) * h); pl_tex_transfer_params x{}; x.tex = r.t; x.ptr = u.data();
				Assert::IsTrue(pl_tex_download(g, &x)); return u;
			};
			auto dl = [&](pl_tex t) { return dlSz(t, W, H); };
			// AUD02-DEB-01: use H_crop = 128, B = 16 -> 96 active rows (> 2 * footR = 50 px) so split_foot cannot
			// vacuously force w = 0 everywhere; verify bright stairs (876/884), dark flat (84), and dark stairs (82/86)
			// smooth active banding by >= 50% with two-sided border bounds <= 2.35 codes and byte-exact bars.
			{
				const int CW = 128, CH = 128, CB = 16;
				auto runCase = [&](const std::vector<int>& img, int barCode, double mid, double thr, uint64_t seq, bool expectStairDrop) {
					TG t{ g, upSz(img, CW, CH) };
					pl_frame cf = mfSz(t.t, CW, float(CB), float(CH - CB)), o{};
					VpvTestSupport::DebandSharedProducts sp(g, VpvTestSupport::DebandSharedProducts::kBandMemo | VpvTestSupport::DebandSharedProducts::kP11, CW, CH);
					sp.Offer(seq, cf, &img);
					VpDebander::Params p; p.thresholdCodes = thr; p.sequence = seq; p.memo = sp.Memo();
					VpDebander::Module m; DebandGuard mg{ g, m };
					Assert::IsTrue(m.Apply(g, dp, cf, p, o) && m.BandMemoHits() == 1ull);
					const auto u = dlSz(o.planes[0].texture, CW, CH);
					for (int x = 0; x < CW; ++x) {
						Assert::AreEqual(double(barCode), u[size_t(CB - 1) * CW + x] / 64.0, 1e-3, L"top bar byte-exact");
						Assert::AreEqual(double(barCode), u[size_t(CH - CB) * CW + x] / 64.0, 1e-3, L"bottom bar byte-exact");
						const double topActive = u[size_t(CB) * CW + x] / 64.0;
						const double botActive = u[size_t(CH - CB - 1) * CW + x] / 64.0;
						Assert::IsTrue(std::fabs(topActive - mid) <= 2.35, L"top active border bounded without bar ring or w=0 freeze");
						Assert::IsTrue(std::fabs(botActive - mid) <= 2.35, L"bottom active border bounded without bar ring or w=0 freeze");
					}
					if (expectStairDrop) {
						double inSq = 0.0, outSq = 0.0;
						int cnt = 0;
						for (int y = CB + 8; y < CH - CB - 8; ++y)
							for (int x = 16; x < CW - 16; ++x) {
								const double di = img[size_t(y) * CW + x] - mid;
								const double do_ = u[size_t(y) * CW + x] / 64.0 - mid;
								inSq += di * di; outSq += do_ * do_; ++cnt;
							}
						Assert::IsTrue(std::sqrt(outSq / cnt) <= 0.50 * std::sqrt(inSq / cnt),
							L"DEB-02 active staircase RMS must drop by >= 50% (defeating w=0 vacuous pass)");
					}
				};
				std::vector<int> brightStair(size_t(CW) * CH, 64), darkFlat(size_t(CW) * CH, 0), darkStair(size_t(CW) * CH, 0);
				for (int y = CB; y < CH - CB; ++y)
					for (int x = 0; x < CW; ++x) {
						brightStair[size_t(y) * CW + x] = ((y / 3) % 2 == 0) ? 876 : 884;
						darkFlat[size_t(y) * CW + x] = 84;
						darkStair[size_t(y) * CW + x] = ((y / 3) % 2 == 0) ? 82 : 86;
					}
				runCase(brightStair, 64, 880.0, 16.0, 701u, true);
				runCase(darkFlat, 0, 84.0, 18.0, 702u, false);
				runCase(darkStair, 0, 84.0, 18.0, 703u, true);
			}
			std::vector<int> fc(size_t(W) * H, 300), rc = fc;
			for (int y = 0; y < H; ++y) rc[size_t(y) * W + 64] = 305;
			TG fT{ g, up(fc) }, rT{ g, up(rc) };
			std::vector<float> fv(GW * GH * 4, 0.f), g0(GW * GH, 0.f), g8(GW * GH, 8.f);
			for (int i = 0; i < GW * GH; ++i) fv[i * 4 + 2] = 1.f;
			auto mg = [&](const char* fm, const float* d) {
				pl_tex_params p{}; p.w = GW; p.h = GH; p.format = pl_find_named_fmt(g, fm); p.sampleable = true; p.initial_data = d;
				return pl_tex_create(g, &p);
			};
			TG vT{ g, mg("rgba32f", fv.data()) }, gz{ g, mg("r32f", g0.data()) }, gh{ g, mg("r32f", g8.data()) };
			VpDebander::Module pm, vm;
			DebandGuard pmg{ g, pm }, vmg{ g, vm };
			VpDebander::Params hp;
			hp.thresholdCodes = 6.0; hp.radiusScale = 16.0; hp.field = vT.t; hp.holdAlpha = 0.05; hp.grainGuard = false;
			pl_frame o{}; hp.sequence = 9u; Assert::IsTrue(pm.Apply(g, dp, mf(fT.t), hp, o));
			hp.sequence = 10u; Assert::IsTrue(pm.Apply(g, dp, mf(fT.t), hp, o));
			VpDebander::Params pp = hp; pp.sequence = 11u; pp.grainGuard = true; pp.grainSplit = true;
			Assert::IsTrue(pm.Apply(g, dp, mf(fT.t), pp, o));
			const auto hb = pm.HeldFrames();
			hp.sequence = 12u; Assert::IsTrue(pm.Apply(g, dp, mf(rT.t), hp, o));
			const uint16_t c1 = dl(o.planes[0].texture)[32 * W + 64];
			Assert::IsTrue(pm.Apply(g, dp, mf(rT.t), hp, o));
			Assert::IsTrue(pm.HeldFrames() == hb && dl(o.planes[0].texture)[32 * W + 64] == c1);
			VpDebander::Params vp = hp; vp.grainError = gz.t; vp.sequence = 20u;
			Assert::IsTrue(vm.Apply(g, dp, mf(fT.t), vp, o));
			vp.grainError = gh.t; vp.sequence = 21u;
			Assert::IsTrue(vm.Apply(g, dp, mf(rT.t), vp, o));
			Assert::AreEqual(305.0, dl(o.planes[0].texture)[32 * W + 64] / 64.0, 1e-3);
			// T4-F02: 4-neighbor velocity-shear NaN/+Inf guard must veto prev_w identically to a shear >= 2.0 disocclusion.
			{
				std::vector<float> fvNan = fv, fvDisocc = fv;
				const int blkC = 2 * GW + 4; // covers (64, 32)
				fvNan[(blkC - 1) * 4 + 0] = std::numeric_limits<float>::quiet_NaN();
				fvNan[(blkC + 1) * 4 + 2] = std::numeric_limits<float>::infinity();
				fvDisocc[(blkC - 1) * 4 + 0] = 4.0f;
				TG vNan{ g, mg("rgba32f", fvNan.data()) }, vDis{ g, mg("rgba32f", fvDisocc.data()) };
				VpDebander::Module mn, md; DebandGuard mng{ g, mn }, mdg{ g, md };
				VpDebander::Params pn = hp; pn.field = vT.t; pn.sequence = 30u;
				Assert::IsTrue(mn.Apply(g, dp, mf(fT.t), pn, o));
				Assert::IsTrue(md.Apply(g, dp, mf(fT.t), pn, o));
				pn.sequence = 31u; pn.field = vNan.t; Assert::IsTrue(mn.Apply(g, dp, mf(rT.t), pn, o));
				const uint16_t cNan = dl(o.planes[0].texture)[32 * W + 64];
				pn.field = vDis.t; Assert::IsTrue(md.Apply(g, dp, mf(rT.t), pn, o));
				const uint16_t cDis = dl(o.planes[0].texture)[32 * W + 64];
				Assert::AreEqual(cDis, cNan, L"T4-F02: NaN/+Inf neighbor velocity tap must veto prev_w identically to shear>=2.0 disocclusion");
			}
		}
		BEGIN_TEST_METHOD_ATTRIBUTE(DebandCroppedGuardMatchesCroppedBusyShareOracle)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DebandCroppedGuardMatchesCroppedBusyShareOracle)
		{
			TargetLutGpuFixture fx; Assert::IsTrue(fx.Create());
			pl_gpu g = fx.Gpu(); pl_dispatch dp = pl_dispatch_create(fx.Log(), g);
			struct DG { pl_dispatch d; ~DG() { if (d) pl_dispatch_destroy(&d); } } dg{ dp };
			const int W = 64, H = 64, x0 = 5, y0 = 11, x1 = 59, y1 = 49;
			std::vector<uint16_t> raw(size_t(W) * H, uint16_t(300 << 6));
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					if (x < x0 || x >= x1 || y < y0 || y >= y1)
						raw[size_t(y) * W + x] = uint16_t((((x + y) & 1) ? 940 : 64) << 6);
					else if (y < 16)
						raw[size_t(y) * W + x] = uint16_t(((x & 1) ? 312 : 300) << 6);
				}
			pl_tex_params tp{}; tp.w = W; tp.h = H; tp.format = pl_find_named_fmt(g, "r16"); tp.sampleable = true; tp.initial_data = raw.data();
			pl_tex lt = pl_tex_create(g, &tp); Assert::IsNotNull(lt);
			struct TG { pl_gpu g; pl_tex t; ~TG() { if (g && t) pl_tex_destroy(g, &t); } } tg{ g, lt };
			pl_frame f{}, out{}; f.num_planes = 1; f.planes[0].texture = lt; f.planes[0].components = 1;
			f.repr.sys = PL_COLOR_SYSTEM_BT_709; f.repr.levels = PL_COLOR_LEVELS_LIMITED; f.repr.bits = { 16, 10, 6 };
			f.crop = { float(x0), float(y0), float(x1), float(y1) };
			VpDebander::Params p; p.thresholdCodes = 16.0; p.colorDepth = 10; p.grainGuard = true; p.grainSplit = false;
			VpDebander::Module m;
			struct DebandGuard { pl_gpu g; VpDebander::Module& m; ~DebandGuard() { if (g) m.Release(g); } } mg{ g, m };
			Assert::IsTrue(m.Apply(g, dp, f, p, out));
			const double cu = 64.0 / 65535.0;
			const float lapMin = static_cast<float>(GrainPreserve::GuardLaplacianCodes(16.0, 10) * cu);
			const float extMin = static_cast<float>(GrainPreserve::GuardExtremumCodes(16.0, 10) * cu);
			std::vector<float> norm(raw.size());
			for (size_t i = 0; i < raw.size(); ++i) norm[i] = static_cast<float>(raw[i] / 65535.0);
			RegionEvidence::BusyEdge::PlaneGroup pg; pg.w = W; pg.h = H; pg.n = 1; pg.comp[0] = norm.data();
			const std::vector<float> want = RegionEvidence::BusyEdge::BusyShare(pg, 16, lapMin, extMin, x0, y0, x1, y1);
			pl_tex gt = m.GuardTextureForTest(0, 0); Assert::IsNotNull(gt);
			const int gw = W / 16, gh = H / 16;
			pl_tex_params rp{}; rp.w = gw; rp.h = gh; rp.format = gt->params.format; rp.host_readable = true; rp.blit_dst = true;
			TG rTex{ g, pl_tex_create(g, &rp) }; pl_tex_blit_params bp{}; bp.src = gt; bp.dst = rTex.t; pl_tex_blit(g, &bp);
			std::vector<uint8_t> bytes(size_t(gw) * gh * gt->params.format->texel_size);
			pl_tex_transfer_params dlp{}; dlp.tex = rTex.t; dlp.ptr = bytes.data(); Assert::IsTrue(pl_tex_download(g, &dlp));
			auto rd = [&](size_t i) -> float {
				const uint8_t* q = bytes.data() + i * gt->params.format->texel_size;
				if (gt->params.format->component_depth[0] == 32) { float v; std::memcpy(&v, q, 4); return v; }
				uint16_t h16; std::memcpy(&h16, q, 2);
				const int e = (h16 >> 10) & 31, mn = h16 & 1023;
				const float v = e == 0 ? std::ldexp(float(mn), -24) : std::ldexp(float(mn + 1024), e - 25);
				return (h16 & 0x8000) ? -v : v;
			};
			for (size_t i = 0; i < want.size(); ++i) Assert::AreEqual(want[i], rd(i), 2e-3f);
			Assert::AreEqual(1.0f, want[1], 1e-6f);
			Assert::AreEqual(0.0f, want[3 * gw + 1], 1e-6f);
			pl_tex_params op{}; op.w = W; op.h = H; op.format = out.planes[0].texture->params.format; op.host_readable = true; op.blit_dst = true;
			TG oTex{ g, pl_tex_create(g, &op) }; pl_tex_blit_params ob{}; ob.src = out.planes[0].texture; ob.dst = oTex.t; pl_tex_blit(g, &ob);
			std::vector<uint16_t> outU(size_t(W) * H); pl_tex_transfer_params ox{}; ox.tex = oTex.t; ox.ptr = outU.data(); Assert::IsTrue(pl_tex_download(g, &ox));
			Assert::AreEqual(312.0, outU[size_t(y0) * W + 21] / 64.0, 1e-3);
		}
	};
}
